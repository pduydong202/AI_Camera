#!/usr/bin/env bash
set -euo pipefail
log_dir=${1:?log directory required}
elapsed=${2:?elapsed seconds required}
shift 2
source "$(dirname -- "${BASH_SOURCE[0]}")/log_segments.sh"
command -v pgrep >/dev/null || { printf 'pgrep is required for worker discovery.\n' >&2; exit 1; }
# Raw counters retain enough information to calculate utilization afterwards.
# Guest time is already included in user/nice and must not be counted twice.
ticks=$(awk -v elapsed="$elapsed" '/^cpu[0-9]* / {
    printf "%s,%s",elapsed,$1
    for(i=2;i<=9;++i) printf ",%.0f",$i
    printf "\n"
}' /proc/stat)
append_snapshot "$log_dir/system_cpu_ticks.csv" 'elapsed_sec,cpu,user,nice,system,idle,iowait,irq,softirq,steal' "$ticks"
metrics=$(
awk -v elapsed="$elapsed" '/^(MemAvailable|MemTotal|SwapFree):/ {
    gsub(":","",$1); printf "%s,%s_kB,%s\n",elapsed,$1,$2
}' /proc/meminfo
for zone in /sys/class/thermal/thermal_zone*; do
    if [[ -r $zone/temp ]]; then
        if read -r temperature < "$zone/temp" && [[ $temperature =~ ^-?[0-9]+$ ]]; then
            printf '%s,%s_mC,%s\n' "$elapsed" "${zone##*/}" "$temperature"
        fi
    fi
done
for cpu in /sys/devices/system/cpu/cpu[0-9]*; do
    if [[ -r $cpu/cpufreq/scaling_cur_freq ]]; then
        if read -r frequency < "$cpu/cpufreq/scaling_cur_freq" && [[ $frequency =~ ^[0-9]+$ ]]; then
            printf '%s,%s_kHz,%s\n' "$elapsed" "${cpu##*/}" "$frequency"
        fi
    fi
done
# Read the RK3588 driver's utilization for each NPU core. Missing or
# invalid data must not interrupt the run or look like an idle sample.
npu_path=/sys/kernel/debug/rknpu/load
npu_load=
if [[ -r $npu_path ]]; then
    npu_load=$(cat "$npu_path" 2>/dev/null) || npu_load=
elif [[ ! -e $log_dir/.no_npu_sudo ]]; then
    if ! npu_load=$(sudo -n cat "$npu_path" </dev/null 2>/dev/null); then
        npu_load=
        touch -- "$log_dir/.no_npu_sudo" || true
    fi
fi
npu_pattern='Core0:[[:space:]]*([0-9]{1,3})%,[[:space:]]*Core1:[[:space:]]*([0-9]{1,3})%,[[:space:]]*Core2:[[:space:]]*([0-9]{1,3})%'
if [[ $npu_load =~ $npu_pattern ]] &&
    (( 10#${BASH_REMATCH[1]} <= 100 && 10#${BASH_REMATCH[2]} <= 100 && 10#${BASH_REMATCH[3]} <= 100 )); then
    for core in 0 1 2; do
        printf '%s,npu_core%s_pct,%s\n' "$elapsed" "$core" "${BASH_REMATCH[core+1]}"
    done
    printf '%s,npu_read_ok,1\n' "$elapsed"
else
    printf '%s,npu_read_ok,0\n' "$elapsed"
fi
)
append_snapshot "$log_dir/system_metrics.csv" 'elapsed_sec,metric,value' "$metrics"
if [[ ! -e $log_dir/thermal_types.txt ]]; then
    for zone in /sys/class/thermal/thermal_zone*; do
        if [[ -r $zone/type ]]; then
            IFS= read -r type < "$zone/type" || continue
            printf '%s %s\n' "${zone##*/}" "$type"
        fi
    done > "$log_dir/thermal_types.txt"
fi
# Workers exec /proc/self/exe, so their Linux comm can be "exe". Select the
# supplied supervisor PIDs and their current children rather than matching names.
process_ids=()
declare -A cameras=() parent_of=()
if [[ -r $log_dir/supervisors.tsv ]]; then
    while IFS=$'\t' read -r pid camera; do cameras[$pid]=$camera; done < "$log_dir/supervisors.tsv"
fi
parent_role=supervisor
if [[ -r $log_dir/config.yaml ]] && grep -Eq '^rtsp_reconnect_enabled:[[:space:]]*0([[:space:]]|$)' "$log_dir/config.yaml"; then
    parent_role=worker
fi
for parent in "$@"; do
    [[ $parent =~ ^[0-9]+$ && -d /proc/$parent ]] || continue
    process_ids+=("$parent")
    parent_of[$parent]=$parent
    # The vendor kernel need not expose /proc/.../children. pgrep -P is
    # already used successfully by the launcher's native affinity snapshot.
    while IFS= read -r child; do
        if [[ $child =~ ^[0-9]+$ ]]; then
            process_ids+=("$child")
            parent_of[$child]=$parent
        fi
    done < <(pgrep -P "$parent" || true)
done
start_ticks() {
    local line
    IFS= read -r line 2>/dev/null < "/proc/$1/stat" || return 1
    # comm may contain spaces and parentheses. Field 3 follows the final ") ".
    local fields
    read -ra fields <<< "${line##*) }"
    [[ ${fields[19]:-} =~ ^[0-9]+$ ]] || return 1
    printf '%s' "${fields[19]}"
}
memory=$(
for process in "${process_ids[@]}"; do
    if [[ -r /proc/$process/status ]]; then
        start=$(start_ticks "$process") || continue
        parent=${parent_of[$process]}
        role=worker
        if [[ $parent == "$process" ]]; then role=$parent_role; fi
        row=$(awk -v elapsed="$elapsed" -v pid="$process" -v parent="$parent" '
            /^Name:/ {name=$2}
            /^PPid:/ {ppid=$2}
            /^VmRSS:/ {rss=$2; found=1}
            /^VmSize:/ {size=$2}
            /^RssAnon:/ {anon=$2}
            /^Threads:/ {threads=$2}
            END {if(found && (pid==parent || ppid==parent))printf "%s,%s,%s,%s,%s,%s,%s,%s",elapsed,pid,ppid,name,rss,size,anon,threads}
        ' "/proc/$process/status" 2>/dev/null) || continue
        if [[ -n $row && $(start_ticks "$process") == "$start" ]]; then
            printf '%s,%s,%s,%s\n' "$row" "${cameras[$parent]:-}" "$role" "$start"
        fi
    fi
done
)
append_snapshot "$log_dir/process_memory.csv" 'elapsed_sec,pid,ppid,name,rss_kib,vmsize_kib,rss_anon_kib,threads,camera,role,start_ticks' "$memory"
process_sample=$(
    printf '\nSNAPSHOT elapsed_sec=%s\n' "$elapsed"
    if ((${#process_ids[@]}>0)); then
        pid_list=$(IFS=,; printf '%s' "${process_ids[*]}")
        ps -p "$pid_list" -o pid,ppid,comm,psr,pcpu,rss,nlwp,etime 2>/dev/null || true
    fi
)
append_snapshot "$log_dir/process_samples.txt" '' "$process_sample"
