# Source in Bash. Results are ordered oldest to newest, including legacy logs.
retained_segments() {
    local base=$1 file
    segments=()
    for file in "$base.3" "$base.2" "$base.1" "$base"; do
        if [[ -f $file ]]; then segments+=("$file"); fi
    done
}

# Append one complete snapshot, including a fresh CSV header after rotation.
append_snapshot() {
    local base=$1 header=$2 payload=$3
    local LC_ALL=C size=0 header_bytes=0 limit=$((4*1024*1024))
    [[ -n $payload ]] || return 0
    if [[ -f $base ]]; then size=$(stat -c %s -- "$base"); fi
    if [[ -n $header ]]; then header_bytes=$((${#header}+1)); fi
    if (( ${#payload}+1+header_bytes > limit )); then
        printf 'Skipped oversized sample for %s\n' "${base##*/}" >&2
        return 0
    fi
    if (( size > 0 && size+${#payload}+1 > limit )); then
        local i
        for i in 2 1; do
            if [[ -f $base.$i ]]; then mv -f -- "$base.$i" "$base.$((i+1))"; fi
        done
        mv -f -- "$base" "$base.1"
        size=0
    fi
    if (( size == 0 && header_bytes > 0 )); then printf '%s\n' "$header" >> "$base"; fi
    printf '%s\n' "$payload" >> "$base"
}
