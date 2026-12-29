#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."
temporary_dir=$(mktemp -d)
trap 'rm -rf -- "$temporary_dir"' EXIT
read -r -a flags <<< "$(pkg-config --cflags --libs opencv4 gstreamer-1.0 gstreamer-app-1.0 libcurl)"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -pthread -DMOTION_LAYER3_RKNN \
    -I include -I layer3/include -I layer4/include tests/test_vehicle_gate.cpp \
    layer3/src/vehicle_gate.cpp src/recorder.cpp layer4/src/video_delivery.cpp layer4/src/spool.cpp \
    layer4/src/http_upload.cpp layer4/src/snapshot_delivery.cpp "${flags[@]}" \
    -o "$temporary_dir/test_vehicle_gate"
timeout 15s "$temporary_dir/test_vehicle_gate" "$temporary_dir"
