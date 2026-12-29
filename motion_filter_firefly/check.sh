#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")"
python3 -B tests/test_diagnostic_retention.py
python3 -B tests/test_collection.py
python3 -B tests/test_l4_forwarder.py
bash tools/check_l4_spool.sh
bash tools/check_l4_full.sh
for check in config resource_governor affinity recovery recorder http_sender event_manager vehicle_gate sparse_l3 algorithm_config l2_capture live_budget pts_diagnostics source_timeline startup_keyframe rtsp_tail stage_timing log_line launcher; do
    printf '\n[CHECK] %s\n' "$check"
    bash "tools/check_$check.sh"
done
