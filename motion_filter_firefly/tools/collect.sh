#!/usr/bin/env bash
set -euo pipefail
exec </dev/null
shopt -s nullglob
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
log_dir=${1:?log directory required}
run_output=${2:?run output directory required}
evidence=${3:-0}
[[ $evidence == 0 || $evidence == 1 ]] || { printf 'Expected evidence flag 0 or 1.\n' >&2; exit 1; }
source tools/log_segments.sh
declare -A settings=()
while IFS=$'\t' read -r key value; do settings[$key]=$value; done < "$log_dir/runtime_settings.tsv"
warmup=${settings[startup_warmup_sec]}
bash tools/summarize.sh "$log_dir" "$warmup" | tee "$log_dir/summary.txt"
: > "$log_dir/system_summary.txt"
retained_segments "$log_dir/system_cpu_ticks.csv"
if ((${#segments[@]})); then
    awk -F, 'FNR>1 {
        if (!seen++) first_elapsed=$1; last_elapsed=$1;
        cpu=$2; total=0; for(i=3;i<=10;++i) total+=$i
        if(!(cpu in first)){first[cpu]=total; idle[cpu]=$6; io[cpu]=$7}
        last[cpu]=total; last_idle[cpu]=$6; last_io[cpu]=$7
    } END {
        if (seen) printf "retained_cpu_elapsed_sec=%s..%s\n",first_elapsed,last_elapsed
        for(cpu in first){
            ticks=last[cpu]-first[cpu]
            if(ticks>0) printf "%s busy_pct=%.2f iowait_pct=%.2f\n",cpu,
                100*(ticks-(last_idle[cpu]-idle[cpu])-(last_io[cpu]-io[cpu]))/ticks,
                100*(last_io[cpu]-io[cpu])/ticks
        }
    }' "${segments[@]}" | sort -V >> "$log_dir/system_summary.txt"
fi
retained_segments "$log_dir/system_metrics.csv"
if ((${#segments[@]})); then
    awk -F, 'FNR>1 {
        if(!($2 in lo)||$3<lo[$2])lo[$2]=$3
        if(!($2 in hi)||$3>hi[$2])hi[$2]=$3
        if ($2 ~ /^npu_core[0-2]_pct$/) {
            npu_sum[$2]+=$3
            npu_samples[$2]++
        }
    } END {
        for(metric in lo) {
            printf "%s min=%.0f max=%.0f",metric,lo[metric],hi[metric]
            if(metric in npu_samples)
                printf " mean=%.2f samples=%d",npu_sum[metric]/npu_samples[metric],npu_samples[metric]
            printf "\n"
        }
    }' \
        "${segments[@]}" | sort >> "$log_dir/system_summary.txt"
fi
printf 'camera,session,file,size_bytes,codec,width,height,frames,duration,probe_ok\n' > "$log_dir/clip_inventory.csv"
partial_count=0
probe_failures=0
clip_count=0
while IFS= read -r -d '' path; do
    ((clip_count+=1))
    relative=${path#"$run_output"/}
    camera=${relative%%/*}
    rest=${relative#*/sessions/}; session=${rest%%/*}; file=${path##*/}
    size=$(stat -c '%s' "$path")
    codec=unknown; width=0; height=0; frames=unknown; duration=unknown; ok=SKIP
    if command -v ffprobe >/dev/null; then
        if fields=$(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,width,height,nb_frames:format=duration -of default=noprint_wrappers=1 "$path" 2>> "$log_dir/clip_probe_errors.txt"); then
            ok=YES
            while IFS='=' read -r key value; do
                case "$key" in codec_name) codec=$value;; width) width=$value;; height) height=$value;; nb_frames) frames=$value;; duration) duration=$value;; esac
            done <<< "$fields"
            if [[ $codec != h264 && $codec != hevc ]]; then ok=NO; ((probe_failures+=1)); fi
        else ok=NO; ((probe_failures+=1)); fi
    fi
    printf '%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n' "$camera" "$session" "$file" "$size" "$codec" "$width" "$height" "$frames" "$duration" "$ok" >> "$log_dir/clip_inventory.csv"
done < <(find "$run_output" -type f -name '*.mp4' -print0 | sort -z)
while IFS= read -r -d '' path; do ((partial_count+=1)); printf '%s\n' "${path#"$run_output"/}" >> "$log_dir/partial_clips.txt"; done < <(find "$run_output" -type f -name '*.mp4.part' -print0)

{
    printf 'clips=%s partial_clips=%s media_check_failures=%s\n' "$clip_count" "$partial_count" "$probe_failures"
    declare -A seen_logs=()
    for segment in "$log_dir"/cameras/*.log{,.[123]}; do
        log=${segment%.log*}.log
        [[ ! ${seen_logs[$log]+listed} ]] || continue
        seen_logs[$log]=1
        retained_segments "$log"
        ((${#segments[@]})) || continue
        awk -v camera="${log##*/}" '
            /\[WATCH\] start / {attempts++}
            /\[WATCH\] first_frame / {sessions++}
            /\[WATCH\] forced_kill / {forced++}
            /\[ERROR\]/ {errors++}
            /mpp_frame_deinit/ {mpp++}
            /^\[GOVERNOR\] / {
                for (key in v) delete v[key]
                for (i=2; i<=NF; ++i) if (split($i,pair,"=")==2) v[pair[1]]=pair[2]
                if (!("cut_pct" in v) || !("analysis_target_fps" in v) || !("layer3_sample_fps" in v)) next
                if (!seen || v["analysis_target_fps"]+0 < min_fps) min_fps=v["analysis_target_fps"]+0
                if (!seen || v["layer3_sample_fps"]+0 < min_l3) min_l3=v["layer3_sample_fps"]+0
                seen=1
                if (v["cut_pct"]+0 > peak) peak=v["cut_pct"]+0
                if (v["trim"]=="released" || v["trim"]=="unchanged") trims++
                if (v["trim"]=="released") released++
                if (v["soc_c"]=="nan") soc_missing=1
                if (v["ram_pct"]=="nan") ram_missing=1
            }
            END {
                printf "%s attempts=%d sessions_with_frames=%d forced_kills=%d app_errors=%d mpp_deinit_lines=%d\n",camera,attempts,sessions,forced,errors,mpp
                if (seen)
                    printf "%s governor_max_cut_pct=%d min_analysis_target_fps=%.2f min_layer3_sample_fps=%.2f trim_attempts=%d trim_released=%d soc_missing=%d ram_missing=%d\n",camera,peak,min_fps,min_l3,trims,released,soc_missing,ram_missing
            }
        ' "${segments[@]}"
    done
} | tee "$log_dir/run_health.txt"
retained_segments "$log_dir/process_memory.csv"
if ((${#segments[@]})); then
    python3 tools/summarize_rss.py "$log_dir" | tee -a "$log_dir/run_health.txt"
fi
delivery_args=("$log_dir")
layer3_args=("$log_dir" "$run_output")
if [[ ${settings[record_enabled]:-0} == 1 && ${settings[record_destination]:-file} == http ]]; then
    # Without a gate, each recorded motion event is expected to reach L4. With
    # the gate, correlate only approved IDs in the Layer 3 report below.
    if [[ ${settings[layer3_vehicle_enabled]:-0} != 1 ]]; then
        delivery_args+=("$run_output")
    fi
else
    layer3_args+=(--skip-delivery)
fi
python3 -B tools/summarize_delivery.py "${delivery_args[@]}" | tee -a "$log_dir/run_health.txt"
if [[ ${settings[layer3_vehicle_enabled]:-0} == 1 ]]; then
    if [[ ${settings[layer3_save_rejected]:-0} == 1 ]]; then
        layer3_args+=(--check-rejected-clips)
        if [[ ${settings[layer3_archive_insufficient]:-0} == 1 ]]; then
            layer3_args+=(--check-insufficient-clips)
        fi
    fi
    python3 -B tools/summarize_layer3.py "${layer3_args[@]}" | tee -a "$log_dir/run_health.txt"
fi
if ((evidence)); then
    archive_room=$(python3 tools/diagnostic_retention.py --archive-room "$log_dir" "$run_output")
    python3 tools/pack_evidence.py "$log_dir" "$run_output" "${settings[evidence_sample_clip_count]}" \
        "$((settings[evidence_sample_max_mib]*1024*1024))" "$archive_room"
fi
if ((partial_count>0||probe_failures>0)); then exit 1; fi
