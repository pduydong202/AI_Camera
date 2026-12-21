"""Maintain the launcher's local diagnostic history while its run.lock is held."""

import argparse
from pathlib import Path
import re
import shutil
import stat
import sys
import time


BUDGET_BYTES = 512 * 1024**2
RESERVE_BYTES = 5 * 1024**3
MAX_AGE = 7 * 86400
MARKER = ".managed-diagnostics-v1"
RUN_ID = re.compile(r"\d{8}T\d{6}_pid\d+")
SESSION = re.compile(r"\d{8}T\d{6}\.\d{6}Z_pid(\d+)")
CSV = re.compile(r"(?:events|frame_stats|layer3_events)\.csv(?:\.[123])?")
SEGMENT = re.compile(r".+\.[123]")
RUN_FILES = set("""
    .low_space .no_npu_sudo binary_sha256.txt camera_inventory.tsv clip_inventory.csv clip_probe_errors.txt
    config.yaml date.txt delivery_events.csv exits.txt layer3_model_sha256.txt layer3_reid_model_sha256.txt
    mpp_plugin.txt partial_clips.txt run_health.txt run.txt
    runtime_settings.tsv script_sha256.txt source_sha256.txt summary.txt supervisors.tsv
    system_summary.txt thermal_types.txt thread_affinity.txt worker_memory_summary.csv
""".split())
SNAPSHOT = re.compile(r"(?:system_cpu_ticks\.csv|system_metrics\.csv|process_memory\.csv|process_samples\.txt)(?:\.[123])?")


def directories(parent):
    if parent.is_dir() and not parent.is_symlink():
        for path in parent.iterdir():
            if not path.is_symlink() and path.is_dir():
                yield path


def log_files(root):
    # output_root may itself point into logs/. Only these paths are launcher-owned.
    for path in root.iterdir():
        if path.name in RUN_FILES or SNAPSHOT.fullmatch(path.name):
            yield path
    cameras = root / "cameras"
    if cameras.is_dir() and not cameras.is_symlink():
        for path in cameras.iterdir():
            if re.fullmatch(r".+\.log(?:\.[123])?", path.name):
                yield path
    decoder = root / "decoder_stack"
    if decoder.is_dir() and not decoder.is_symlink():
        for name in ("ldd.txt", "plugin_sha256.txt"):
            if (decoder / name).is_file():
                yield decoder / name


def output_tables(output, current):
    # Never descend into clip or mask directories, even in file-recording mode.
    for camera in directories(output):
        for session in directories(camera / "sessions"):
            match = SESSION.fullmatch(session.name)
            if match:
                active = current and Path("/proc", match[1]).exists()
                for table in session.iterdir():
                    if CSV.fullmatch(table.name):
                        yield table, not active or bool(SEGMENT.fullmatch(table.name))


def allocated(info):
    return getattr(info, "st_blocks", (info.st_size + 511) // 512) * 512


def register(run, output):
    # Paired ownership markers keep old/unrelated diagnostics and media out of cleanup.
    if not RUN_ID.fullmatch(run.name) or output.name != run.name or run.parent.name != "logs":
        raise ValueError("Unexpected run directory")
    for path, partner in ((run, output), (output, run)):
        marker = path / MARKER
        if marker.is_symlink():
            raise ValueError("Unexpected diagnostic marker")
        if marker.exists():
            if marker.read_text() != str(partner):
                raise ValueError("Conflicting diagnostic directories")
        else:
            with marker.open("x") as stream:
                stream.write(str(partner))


def remove_empty(path):
    try:
        path.rmdir()
    except OSError:
        pass  # A session may still contain clips or other user data.


def maintain(run, output, archive_room=False, *, budget=BUDGET_BYTES, reserve=RESERVE_BYTES,
             now=None):
    now = time.time() if now is None else now
    history = run.parent
    evidence = history.parent / "evidence"
    if output.samefile(run):
        output = run
    if not archive_room:
        register(run, output)
    free = {}
    total = 0
    candidates = []
    previous = []

    def account(path, removable):
        nonlocal total
        try:
            info = path.lstat()
        except FileNotFoundError:
            return
        if not stat.S_ISREG(info.st_mode):
            return
        if info.st_dev not in free:
            free[info.st_dev] = shutil.disk_usage(path).free
        size = allocated(info)
        total += size
        if removable:
            candidates.append((info.st_mtime, path, size, info.st_dev, info.st_ino))

    # The operator may place the logs/ root on a dedicated disk using a symlink.
    for folder in history.iterdir():
        if folder.is_symlink() or not folder.is_dir():
            continue
        current = folder == run
        marker = folder / MARKER
        if current:
            peer = output
        else:
            if not RUN_ID.fullmatch(folder.name) or marker.is_symlink() or not marker.is_file():
                continue
            peer = Path(marker.read_text())
            if not peer.is_absolute() or peer.name != folder.name:
                continue
            # A previous output volume may be offline. Keep its ownership record.
            peer_marker = peer / MARKER
            paired = ((peer == folder or peer.resolve() == peer) and not peer_marker.is_symlink()
                      and peer_marker.is_file() and peer_marker.read_text() == str(folder))
            if not paired:
                continue
        for path in log_files(folder):
            account(path, not current or bool(SEGMENT.fullmatch(path.name)))
        for table, removable in output_tables(peer, current):
            account(table, removable)
        archive = evidence / (folder.name + ".tar.gz")
        account(archive, True)
        partials = list(evidence.glob(f".{folder.name}.*.part"))
        for partial in partials:
            account(partial, not current)
        if not current:
            previous.append((folder, peer, [archive] + partials))

    for volume in (history, output, evidence if evidence.exists() else history.parent):
        dev = volume.stat().st_dev
        if dev not in free:
            free[dev] = shutil.disk_usage(volume).free
    if archive_room:
        device = (evidence if evidence.exists() else history.parent).stat().st_dev
        return max(0, min(budget - total, free[device] - reserve))

    for modified, path, size, dev, inode in sorted(candidates):
        if modified >= now - MAX_AGE and total <= budget and free[dev] >= reserve:
            continue
        try:
            # Writers can rotate another segment into this name during inventory.
            info = path.lstat()
            if (info.st_dev, info.st_ino) != (dev, inode):
                continue
            path.unlink()
        except FileNotFoundError:
            continue
        total -= size
        free[dev] += size
        session = SESSION.fullmatch(path.parent.name)
        if CSV.fullmatch(path.name) and session and not Path("/proc", session[1]).exists():
            remove_empty(path.parent)
            remove_empty(path.parent.parent)
            remove_empty(path.parent.parent.parent)

    # Remove directories left after expiry, retaining a run marker until its last
    # archive, log and output table have been considered on subsequent sweeps.
    for folder, peer, archives in previous:
        if any(a.exists() for a in archives) or next(output_tables(peer, False), None):
            continue
        if next(log_files(folder), None):
            continue
        if peer != folder:
            (peer / MARKER).unlink(missing_ok=True)
            remove_empty(peer)
        (folder / MARKER).unlink()
        for path in (folder / "cameras", folder / "decoder_stack", folder):
            remove_empty(path)

    pressure = run / ".low_space"
    low = total >= budget or any(available < reserve for available in free.values())
    if low and not pressure.exists():
        print("[RUN] Diagnostic storage low, reducing periodic telemetry", file=sys.stderr)
        pressure.touch()
    elif not low and pressure.exists():
        pressure.unlink()
        print("[RUN] Diagnostic storage recovered", file=sys.stderr)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--archive-room", action="store_true")
    parser.add_argument("run", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    result = maintain(args.run.absolute(), args.output.resolve(), args.archive_room)
    if args.archive_room:
        print(result)
