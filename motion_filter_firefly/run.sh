#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
project_dir=$PWD
binary=${MOTION_FILTER_BIN:-$project_dir/build/motion_filter}
config_file=${MOTION_CONFIG_FILE:-$project_dir/config.yaml}
env_file=${MOTION_ENV_FILE:-$project_dir/.env}
duration=0
replicas=0
dry_run=0
forward_only=0
evidence=0
while (($#)); do
    case "$1" in
        --seconds|--replicas)
            option=$1
            if (($#<2)) || [[ ! $2 =~ ^[0-9]+$ ]]; then printf 'Invalid %s\n' "$option" >&2; exit 1; fi
            if [[ $option == --seconds ]]; then duration=$((10#$2)); else
                replicas=$((10#$2)); ((replicas>0)) || { printf 'Replicas must be >0.\n' >&2; exit 1; }
            fi
            shift 2 ;;
        --dry-run) dry_run=1; shift ;;
        --forward-only) forward_only=1; shift ;;
        --evidence) evidence=1; shift ;;
        *) printf 'Usage: bash run.sh [--seconds N] [--replicas N] [--dry-run] [--evidence] | --forward-only\n' >&2; exit 1 ;;
    esac
done
[[ -x $binary && -f $config_file && -f $env_file ]] || { printf 'Run bash build.sh first; check config.yaml and .env.\n' >&2; exit 1; }

# Read .env as literal data. Do not source or eval credential values.
declare -A env_values=()
line_number=0
trim() { local text=$1; text="${text#"${text%%[![:space:]]*}"}"; text="${text%"${text##*[![:space:]]}"}"; REPLY=$text; }
while IFS= read -r line || [[ -n $line ]]; do
    ((line_number+=1)); line=${line%$'\r'}; trim "$line"; line=$REPLY
    [[ -z $line || $line == \#* ]] && continue
    if [[ ! $line =~ ^([A-Za-z_][A-Za-z0-9_]*)[[:space:]]*=(.*)$ ]]; then
        printf 'Invalid .env syntax at line %s\n' "$line_number" >&2; exit 1
    fi
    key=${BASH_REMATCH[1]}; value=${BASH_REMATCH[2]}; trim "$value"; value=$REPLY
    first=${value:0:1}; last=${value: -1}
    if [[ $first == '"' || $first == "'" ]]; then
        [[ ${#value} -ge 2 && $last == "$first" ]] || { printf 'Unclosed .env quote at line %s\n' "$line_number" >&2; exit 1; }
        value=${value:1:${#value}-2}
    fi
    [[ ! -v env_values[$key] ]] || { printf 'Duplicate .env key: %s\n' "$key" >&2; exit 1; }
    env_values[$key]=$value
done < "$env_file"

inventory=$("$binary" --camera-list "$config_file")
base_output=$("$binary" --output-root "$config_file")
runtime_settings=$("$binary" --runtime-settings "$config_file")
declare -A settings=()
while IFS=$'\t' read -r key value; do settings[$key]=$value; done <<< "$runtime_settings"
if ((forward_only)); then
    if ((dry_run || replicas || duration || evidence)) || [[ ${settings[l4_store_forward_enabled]:-0} != 1 ]]; then
        printf '%s\n' 'Use --forward-only alone with l4_store_forward_enabled: 1.' >&2
        exit 1
    fi
    export VIDEO_SERVER_URL="${env_values[${settings[record_server_url_env]}]:-}"
    export VIDEO_SERVER_TOKEN="${env_values[${settings[record_token_env]}]:-}"
    exec python3 -Bu tools/l4_forwarder.py --root "${settings[l4_spool_root]}" \
        --quota-mib "${settings[l4_spool_max_mib]}" --min-free-mib "${settings[l4_spool_min_free_mib]}" \
        --concurrency "${settings[l4_upload_concurrency]}" --limit-mbps "${settings[l4_upload_limit_mbps]}" \
        --retry-initial "${settings[l4_retry_initial_sec]}" --retry-max "${settings[l4_retry_max_sec]}"
fi
layer3_model=${settings[layer3_model_path]:-}
if [[ ${settings[layer3_vehicle_enabled]:-0} == 1 && ! -r $layer3_model ]]; then
    printf 'Layer 3 RKNN model is missing or unreadable. Check layer3_model_path.\n' >&2
    exit 1
fi
reid_model=${settings[layer3_reid_model_path]:-}
if [[ ${settings[layer3_reid_enabled]:-0} == 1 && ! -r $reid_model ]]; then
    printf 'Layer 3 Re-ID model is missing or unreadable. Check layer3_reid_model_path.\n' >&2
    exit 1
fi
if [[ ${settings[record_enabled]:-0} == 1 && ${settings[record_destination]:-file} == http ]]; then
    for name in "${settings[record_server_url_env]}" "${settings[record_token_env]}"; do
        [[ $name =~ ^[A-Za-z_][A-Za-z0-9_]*$ && -n ${env_values[$name]:-} ]] || {
            printf 'Missing video server setting in .env (check URL/token keys).\n' >&2; exit 1;
        }
        export "$name=${env_values[$name]}"
    done
fi
poll_seconds=$(awk -v ms="${settings[launcher_poll_ms]}" 'BEGIN {printf "%.3f",ms/1000}')
mapfile -t inventory_rows <<< "$inventory"
if ((replicas>0 && ${#inventory_rows[@]}!=1)); then printf '%s\n' '--replicas requires exactly one configured camera.' >&2; exit 1; fi
declare -a ids=() urls=() codecs=() gops=()
for row in "${inventory_rows[@]}"; do
    IFS=$'\t' read -r id url_key codec gop <<< "$row"
    [[ -n $id && -n $url_key && -n $codec && -n $gop ]] || { printf 'Invalid camera inventory.\n' >&2; exit 1; }
    url=${env_values[$url_key]:-}
    [[ -n $url ]] || { printf 'Missing URL key in .env: %s\n' "$url_key" >&2; exit 1; }
    [[ $url == rtsp://* ]] || { printf 'Expected rtsp:// URL for camera %s\n' "$id" >&2; exit 1; }
    count=$replicas; ((count>0)) || count=1
    for ((i=1;i<=count;++i)); do
        camera=$id
        if ((replicas>0)); then printf -v camera '%s_r%02d' "$id" "$i"; fi
        ids+=("$camera"); urls+=("$url"); codecs+=("$codec"); gops+=("$gop")
        if ((dry_run)); then printf '[PLAN] camera=%s source_key=%s codec=%s gop_hint=%s\n' "$camera" "$url_key" "$codec" "$gop"; fi
    done
done
if ((dry_run)); then printf '[PLAN] cameras=%s seconds=%s; no connections started\n' "${#ids[@]}" "$duration"; exit 0; fi

# Use the tested plugin only for this launcher and its children. The system
# GStreamer installation and applications outside this project are unchanged.
plugin_dir=${MOTION_GST_PLUGIN_DIR:-$project_dir/build_gst/prefix/lib/gstreamer-1.0}
if [[ -f $plugin_dir/libgstrockchipmpp.so ]]; then
    mkdir -p "$project_dir/build_gst"
    export GST_PLUGIN_PATH_1_0="$plugin_dir${GST_PLUGIN_PATH_1_0:+:$GST_PLUGIN_PATH_1_0}"
    export GST_REGISTRY_1_0="$project_dir/build_gst/registry.bin"
    selected_plugin=$(gst-inspect-1.0 mppvideodec | sed -n 's/^[[:space:]]*Filename[[:space:]]*//p')
    if [[ $(readlink -f -- "$selected_plugin") != $(readlink -f -- "$plugin_dir/libgstrockchipmpp.so") ]]; then
        printf 'GStreamer selected an unexpected MPP plugin.\n' >&2; exit 1
    fi
elif [[ -z ${MOTION_FILTER_BIN:-} ]]; then
    printf 'Fixed MPP plugin missing. Run python3 tools/build_rockchip_plugin.py first.\n' >&2; exit 1
fi

mkdir -p logs
exec 9>logs/run.lock
flock -n 9 || { printf 'Another launcher from this project is still running.\n' >&2; exit 1; }
if [[ -z ${MOTION_FILTER_BIN:-} ]] && pgrep -x motion_filter >/dev/null; then
    printf 'Another motion_filter test is still running; stop it first.\n' >&2; exit 1
fi
tag="$(date +%Y%m%dT%H%M%S)_pid$$"
log_dir="$project_dir/logs/$tag"
run_output="$base_output/$tag"
mkdir -p "$log_dir/cameras" "$run_output"
python3 tools/diagnostic_retention.py "$log_dir" "$run_output"
cp -- "$config_file" "$log_dir/config.yaml"
printf '%s\n' "$runtime_settings" > "$log_dir/runtime_settings.tsv"
printf '%s\n' "$inventory" > "$log_dir/camera_inventory.tsv"
printf 'run_id=%s\ncameras=%s\nseconds=%s\n' "$tag" "${#ids[@]}" "$duration" > "$log_dir/run.txt"
sha256sum src/*.cpp include/*.hpp layer4/src/*.cpp layer4/src/*.hpp layer4/include/layer4/*.hpp \
    > "$log_dir/source_sha256.txt"
if [[ ${settings[layer3_vehicle_enabled]:-0} == 1 ]]; then
    sha256sum layer3/src/*.cpp layer3/include/layer3/*.hpp >> "$log_dir/source_sha256.txt"
    sha256sum -- "$layer3_model" > "$log_dir/layer3_model_sha256.txt"
fi
if [[ ${settings[layer3_reid_enabled]:-0} == 1 ]]; then
    sha256sum -- "$reid_model" > "$log_dir/layer3_reid_model_sha256.txt"
fi
sha256sum run.sh tools/{system_snapshot,collect,summarize,log_segments}.sh \
    tools/{camera_logs,diagnostic_retention,summarize_rss,summarize_delivery,summarize_layer3,pack_evidence}.py \
    > "$log_dir/script_sha256.txt"
sha256sum -- "$binary" > "$log_dir/binary_sha256.txt"
date -Ins > "$log_dir/date.txt"
if command -v gst-inspect-1.0 >/dev/null; then
    gst-inspect-1.0 mppvideodec > "$log_dir/mpp_plugin.txt" 2>&1 || true
    plugin_file=$(awk '$1=="Filename" {print $2;exit}' "$log_dir/mpp_plugin.txt")
    if [[ -f $plugin_file ]]; then
        mkdir -p "$log_dir/decoder_stack"
        sha256sum -- "$plugin_file" > "$log_dir/decoder_stack/plugin_sha256.txt"
        ldd "$plugin_file" > "$log_dir/decoder_stack/ldd.txt" 2>&1 || true
    fi
fi

declare -a pids=() stop_sent=()
runtime_dir=$(mktemp -d)
logger_pid=
stopping=0
cleaned=0
failed=0
failed_cameras=0
active_cameras=0
stop_cameras() {
    local index
    for index in "${!pids[@]}"; do
        [[ ! -v stop_sent[$index] ]] || continue
        stop_sent[$index]=1
        kill -TERM "${pids[$index]}" 2>/dev/null || true
    done
}
on_signal() {
    stopping=1
    stop_cameras
}
reap_camera() {
    local index=$1 phase=$2 status=0 outcome=stopped
    local pid=${pids[$index]}
    wait "$pid" || status=$?
    unset "pids[$index]"
    active_cameras=$((active_cameras-1))
    if [[ $phase == unexpected ]] || ((status!=0)); then
        outcome=failed
        failed=1
        ((failed_cameras+=1))
        printf '[RUN] camera=%s failed exit=%s; inspect its log.\n' "${ids[$index]}" "$status" >&2
    fi
    printf 'camera=%s supervisor_pid=%s exit=%s status=%s\n' \
        "${ids[$index]}" "$pid" "$status" "$outcome" >> "$log_dir/exits.txt" || failed=1
}
cleanup() {
    ((cleaned==0)) || return 0
    cleaned=1
    trap - EXIT
    trap '' INT TERM
    stop_cameras
    for i in "${!pids[@]}"; do
        reap_camera "$i" shutdown
    done
    if [[ -n $logger_pid ]]; then
        # Writers have exited. Flush any queued bytes, including partial lines.
        if ! touch -- "$runtime_dir/stopped"; then
            failed=1
            kill -TERM "$logger_pid" 2>/dev/null || true
        fi
        wait "$logger_pid" || failed=1
    fi
    rm -f -- "$runtime_dir"/*.fifo "$runtime_dir/count" "$runtime_dir/count.tmp" "$runtime_dir/stopped" || failed=1
    rmdir -- "$runtime_dir" || failed=1
    trap - INT TERM
}
sample_system() {
    if [[ ! -e $log_dir/.low_space ]]; then
        bash tools/system_snapshot.sh "$log_dir" "$1" "${pids[@]}" ||
            printf '[RUN] Could not complete system snapshot at %ss.\n' "$1" >&2
    fi
}
trap on_signal INT TERM
trap cleanup EXIT
for id in "${ids[@]}"; do mkfifo -- "$runtime_dir/$id.fifo"; done
python3 tools/camera_logs.py "$log_dir" "$runtime_dir" "${settings[rtsp_stall_timeout_sec]}" "${ids[@]}" 9>&- &
logger_pid=$!
for i in "${!ids[@]}"; do
    ((stopping==0)) || break
    MOTION_RUN_ID="$tag" MOTION_LAUNCHER_PID="$$" MOTION_LOG_DIR="$log_dir" MOTION_L3_CORE_INDEX="$((i%3))" \
        stdbuf -oL -eL "$binary" "${urls[$i]}" "$config_file" "${ids[$i]}" "${codecs[$i]}" "${gops[$i]}" \
        > "$runtime_dir/${ids[$i]}.fifo" 2>&1 9>&- &
    pids+=("$!")
    ((active_cameras+=1))
    printf '%s\t%s\n' "$!" "${ids[$i]}" >> "$log_dir/supervisors.tsv"
done
started=$SECONDS
last_retention=0  # Already checked before starting the workers.
readonly retention_interval_sec=60
last_status=-${settings[status_interval_sec]}
last_sample=-${settings[system_sample_interval_sec]}
snapshot_done=0
printf '[RUN] cameras=%s duration=%ss logs=%s\n' "${#ids[@]}" "$duration" "$log_dir"
while ((stopping==0)); do
    elapsed=$((SECONDS-started))
    for i in "${!pids[@]}"; do
        if ! kill -0 "${pids[$i]}" 2>/dev/null; then
            ((stopping==0)) || break
            reap_camera "$i" unexpected
        fi
    done
    if ((stopping!=0)); then break; fi
    if ((active_cameras==0)); then
        printf '[RUN] All camera supervisors exited.\n' >&2
        failed=1; break
    fi
    if ! kill -0 "$logger_pid" 2>/dev/null; then
        printf '[RUN] Camera log reader exited early.\n' >&2
        failed=1; break
    fi
    if ((duration>0 && elapsed>=duration)); then break; fi
    if ((elapsed-last_retention>=retention_interval_sec)); then
        last_retention=$elapsed
        if ! python3 tools/diagnostic_retention.py "$log_dir" "$run_output"; then
            ((stopping==0)) || break
            printf '[RUN] Diagnostic storage check failed, retrying in 60s.\n' >&2
            touch -- "$log_dir/.low_space" || true
        fi
        ((stopping==0)) || break
    fi
    if ((elapsed-last_sample>=settings[system_sample_interval_sec])); then
        sample_system "$elapsed"
        last_sample=$elapsed
    fi
    ((stopping==0)) || break
    if ((elapsed-last_status>=settings[status_interval_sec])); then
        live=0
        if [[ -f $runtime_dir/count ]]; then read -r live < "$runtime_dir/count"; fi
        printf '[RUN] elapsed=%ss cameras_with_recent_frames=%s/%s active_supervisors=%s failed_cameras=%s\n' \
            "$elapsed" "$live" "${#ids[@]}" "$active_cameras" "$failed_cameras"
        last_status=$elapsed
    fi
    if ((elapsed>=settings[affinity_snapshot_after_sec] && snapshot_done==0)); then
        for pid in "${pids[@]}"; do
            for child in $(pgrep -P "$pid" || true); do
                for task in /proc/"$child"/task/*; do
                    if [[ -f $task/status ]]; then
                        awk -v pid="$child" -v task="${task##*/}" '/^Name:|^Cpus_allowed_list:/ {print "pid=" pid, "tid=" task, $0}' "$task/status" >> "$log_dir/thread_affinity.txt" || true
                    fi
                done
            done
        done
        snapshot_done=1
    fi
    # A signal can interrupt sleep. Let the loop observe stopping and run the
    # normal clip-finalization/evidence path instead of exiting via set -e.
    sleep "$poll_seconds" || true
done
printf '[RUN] stopping cameras and finalizing clips...\n'
stop_cameras
sample_system "$((SECONDS-started))"
cleanup
bash tools/collect.sh "$log_dir" "$run_output" "$evidence" || failed=1
python3 tools/diagnostic_retention.py "$log_dir" "$run_output" || failed=1
printf '[RUN] finished; process_failures=%s failed_cameras=%s\n' "$failed" "$failed_cameras"
exit "$failed"
