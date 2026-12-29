#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
temporary_dir=$(mktemp -d)
trap 'rm -rf -- "$temporary_dir"' EXIT
read -r -a flags <<< "$(pkg-config --cflags --libs gstreamer-1.0 gstreamer-app-1.0 libcurl)"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -pthread \
    -I include -I layer4/include -I layer4/src tests/test_l4_spool.cpp src/recorder.cpp \
    layer4/src/{video_delivery,http_upload,snapshot_delivery,spool}.cpp "${flags[@]}" \
    -o "$temporary_dir/test_l4_spool"
python3 -B - "$temporary_dir" <<'PY'
import base64
import hashlib
from pathlib import Path
import struct
import subprocess
import sys

sys.path.insert(0, "tools")
from l4_forwarder import check_manifest

temp = Path(sys.argv[1])
spool = temp / "spool"
# Synthetic single-color fixture from event_receiver/test_receiver.py.
jpeg = temp / "fixture.jpg"
jpeg.write_bytes(base64.b64decode(
    "/9j/4AAQSkZJRgABAgAAAQABAAD//gAQTGF2YzYyLjI4LjEwMQD/2wBDAAgEBAQEBAUFBQUFBQYGBg"
    "YGBgYGBgYGBgYHBwcICAgHBwcGBgcHCAgICAkJCQgICAgJCQoKCgwMCwsODg4RERT/xABNAAEBAAAA"
    "AAAAAAAAAAAAAAAABwEBAQEAAAAAAAAAAAAAAAAAAAUHEAEAAAAAAAAAAAAAAAAAAAAAEQEAAAAAAA"
    "AAAAAAAAAAAAAA/8AAEQgAGAAgAwEiAAIRAAMRAP/aAAwDAQACEQMRAD8AjgDf0oAAAAAB/9k="
))
subprocess.run([temp / "test_l4_spool", "tests/fixtures/recorder_h264.mp4", jpeg, spool],
               check=True, timeout=30)
jobs = list(spool.glob("*.ready"))
assert len(jobs) == 2
assert {check_manifest(path)["kind"] for path in jobs} == {"video", "snapshot"}
for job in jobs:
    item = check_manifest(job)
    assert b"must-not-be-in-manifest" not in (job / "manifest.json").read_bytes()
    assert item["session"] == "test_session.001" and item["event"] == "1"
    assert item["captured_utc"].endswith("Z")
    if item["kind"] == "video":
        raw = (job / "payload.mp4").read_bytes()
    else:
        raw = (job / "payload.jpg").read_bytes()
        assert raw == jpeg.read_bytes()
        assert item["headers"]["X-ReID-Model"] == "test_model"
        assert base64.b64decode(item["headers"]["X-ReID-Embedding"]) == struct.pack("<f", 0.25) * 16
    assert item["bytes"] == len(raw) and item["sha256"] == hashlib.sha256(raw).hexdigest()
print("PASS: video and snapshot manifests, payload hashes, Re-ID metadata, no HTTP token")
PY
