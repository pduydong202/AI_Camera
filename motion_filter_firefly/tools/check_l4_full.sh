#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")/.."
if (( $# > 1 )) || [[ $# == 1 && ( $1 != /* || ! -d $1 ) ]]; then
    printf 'Usage: bash tools/check_l4_full.sh [absolute-test-parent]\n' >&2
    exit 2
fi
build=$(mktemp -d)
trap 'rm -rf -- "$build"' EXIT
read -r -a flags <<< "$(pkg-config --cflags --libs glib-2.0)"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Wpedantic -Werror -pthread -I layer4/include -I layer4/src \
    tests/test_l4_full.cpp layer4/src/spool.cpp "${flags[@]}" -o "$build/test_l4_full"
python3 -B -u - "$build/test_l4_full" "$@" <<'PY'
import hashlib
import io
import json
from argparse import Namespace
from contextlib import redirect_stdout
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, "tools")
from l4_forwarder import Forwarder

MiB = 1024 * 1024
quota = 64 * MiB
overhead = 8192   # production accounting per job, separate from filesystem block allocation
block = MiB - overhead
image = 32 * 1024
expected = {}
committed = {}


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


def command(event, size, kind, mode):
    return [sys.argv[1], str(root), str(event), kind, str(size), mode]


def record(event, size, kind):
    if size == "fixture":
        data = Path("tests/fixtures/recorder_h264.mp4").read_bytes()
    else:
        data = bytes([event % 251 + 1]) * size
    expected[event] = (kind, len(data), hashlib.sha256(data).hexdigest())


def write(event, size, kind="video", mode="normal", blocked=False):
    result = subprocess.run(command(event, size, kind, mode), stdout=subprocess.PIPE, timeout=20)
    wanted = (42, b"spool_quota\n") if blocked else (0, b"queued\n")
    check((result.returncode, result.stdout) == wanted, f"unexpected result for event {event}: {result}")
    if not blocked:
        record(event, size, kind)


def verify(stage, target=None):
    found = {}
    used = 0
    for folder in root.iterdir():
        if folder.name == ".quota.lock":
            continue
        check(folder.suffix == ".ready", f"unexpected or leaked spool entry {folder.name}")
        manifest = (folder / "manifest.json").read_bytes()
        item = json.loads(manifest)
        event = int(item["event"])
        check(event not in found and event in expected, f"duplicate/unexpected event {event}")
        identity = (folder, manifest)
        check(committed.setdefault(event, identity) == identity, f"original job changed: {event}")
        kind, size, digest = expected[event]
        check((item["kind"], item["bytes"], item["sha256"]) == expected[event], f"bad manifest {event}")
        check(item["camera"] == f"cam{event % 7}", f"camera mismatch for {event}")
        payload = folder / ("payload.jpg" if kind == "snapshot" else "payload.mp4")
        sha = hashlib.sha256()
        with payload.open("rb") as src:
            while chunk := src.read(65536):
                sha.update(chunk)
        check(payload.stat().st_size == size and sha.hexdigest() == digest, f"bad payload {event}")
        found[event] = folder
        used += size + overhead
    check(found.keys() == expected.keys(), f"{stage}: a committed job disappeared")
    check(used <= quota and (target is None or used == target), f"{stage}: quota accounting {used}")
    monitor = Forwarder(Namespace(root=root, quota_mib=64, min_free_mib=0, retry_max=300), None)
    monitor.scan()
    summary = io.StringIO()
    with redirect_stdout(summary):
        monitor.report()
    alert = "critical" if used >= quota * .90 else "warning" if used >= quota * .70 else "ok"
    check(f"alert={alert}" in summary.getvalue() and f"used_pct={used*100/quota:.2f}" in summary.getvalue(),
          f"bad occupancy alert: {summary.getvalue()}")
    print(f"PASS {stage}: jobs={len(found)} accounted={used}/{quota} ({used/quota:.2%}) "
          f"sha256_verified={len(found)} alert={alert}")
    return found


def race():
    # Hold all seven children at the barrier with separate .part jobs.
    workers = {}
    try:
        for event in range(70, 77):
            workers[event] = subprocess.Popen(command(event, block, "video", "race"),
                                              stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        for proc in workers.values():
            check(select.select([proc.stdout], [], [], 15)[0] and proc.stdout.readline() == b"staged\n",
                  "camera did not reach start barrier")
        check(len(list(root.glob("*.part"))) == 7, "expected seven overlapping jobs")
        for proc in workers.values():
            proc.stdin.write(b"G")
            proc.stdin.flush()
        winners = 0
        for event, proc in workers.items():
            stdout, _ = proc.communicate(timeout=20)
            if (proc.returncode, stdout) == (0, b"queued\n"):
                record(event, block, "video")
                winners += 1
            else:
                check((proc.returncode, stdout) == (42, b"spool_quota\n"), f"camera {event} failed")
        check(winners == 6, f"unexpected admissions: {winners}/7")
    finally:
        for proc in workers.values():
            if proc.poll() is None:
                proc.kill()
            proc.wait()


parent = sys.argv[2] if len(sys.argv) == 3 else None
with tempfile.TemporaryDirectory(prefix="idal-l4-full-", dir=parent) as tmp:
    root = Path(tmp).resolve() / "spool"
    root.mkdir(mode=0o700)
    (root.parent / ".l4-full-test").touch()
    check(shutil.disk_usage(root).free >= 128 * MiB, "need 128 MiB free for isolated test")
    print("test_root =", root)
    # Quota-only filler uses deterministic synthetic bytes, never sent to a receiver.
    write(1, image, "snapshot")
    write(2, MiB - image - 2 * overhead)
    verify("low occupancy", MiB)
    for event in range(3, 47):
        write(event, block)
    verify("70 percent", 45 * MiB)
    for event in range(47, 59):
        write(event, block)
    write(59, 3 * MiB // 4 - overhead)
    verify("90 percent", 57 * MiB + 3 * MiB // 4)
    race()
    verify("7 concurrent writers, 6 committed, 1 blocked", 63 * MiB + 3 * MiB // 4)
    write(77, MiB // 4 - overhead)
    verify("full", quota)
    write(78, block, blocked=True)
    write(79, image, "snapshot", blocked=True)
    full = verify("video and snapshot blocked without eviction", quota)
    # Simulate a confirmed ACK. Renaming alone must not release storage.
    acked = full[3].with_suffix(".acked")
    full[3].rename(acked)
    write(80, image, "snapshot", blocked=True)
    for name in ("payload.mp4", "manifest.json"):
        (acked / name).unlink()
    acked.rmdir()
    del expected[3]
    verify("one acknowledged clip removed", quota - MiB)
    write(81, "fixture", mode="floor", blocked=True)
    verify("min free floor blocks even with quota available", quota - MiB)
    write(82, "fixture")
    write(83, image, "snapshot")
    verify("new H.264 fixture and snapshot accepted after freeing space")
PY
