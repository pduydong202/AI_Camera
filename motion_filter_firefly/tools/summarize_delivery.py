"""Report HTTP delivery outcomes observed in retained camera logs."""

import argparse
from collections import Counter
import csv
from pathlib import Path
import re

from diagnostic_retention import SESSION, directories


CAMERA = re.compile(r"[A-Za-z0-9_-]+")
LOG = re.compile(rf"({CAMERA.pattern})\.log(?:\.[123])?")
EVENT = re.compile(r"[1-9][0-9]{0,19}")
DELIVERY = re.compile(
    r"\[DELIVERY\] camera=([A-Za-z0-9_-]+) session=([A-Za-z0-9._-]+) "
    r"event=([1-9][0-9]{0,19}) status=(pending|queued|ready|failed|unconfirmed) "
    r"reason=([A-Za-z0-9_][A-Za-z0-9_.-]*)(?:[ \t]+[^\n]*)?\r?\n"
)
LEGACY = ("[SEND START] ", "[SEND READY] ", "[SEND FAILED] ")
MAX_EVENT = (1 << 64) - 1
MISSING = ("unconfirmed", "missing_terminal")
CONFLICT = ("unconfirmed", "conflicting_terminal")
TABLE_ONLY = ("unconfirmed", "missing_delivery_record")


def summarize_camera(log_dir, camera):
    # Stream the segments oldest-first and keep only one camera's outcomes at a time.
    outcomes = {}
    counts = Counter()
    for suffix in (".3", ".2", ".1", ""):
        path = log_dir / f"{camera}.log{suffix}"
        if not path.is_file():
            continue
        with path.open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                if line.startswith(LEGACY):
                    counts["legacy_style_records"] += 1
                    continue
                if not line.startswith("[DELIVERY]"):
                    continue
                match = DELIVERY.fullmatch(line)
                if match is None or match[1] != camera or int(match[3]) > MAX_EVENT:
                    counts["malformed_records"] += 1
                    continue
                counts["records"] += 1
                key = (match[2], int(match[3]))
                if match[4] == "pending":
                    outcomes.setdefault(key, None)
                    continue
                terminal = (match[4], match[5])
                previous = outcomes.get(key)
                outcomes[key] = terminal if previous in (None, terminal) else CONFLICT
    return outcomes, counts


def stats_text(counts):
    keys = ("events", "ready", "failed", "unconfirmed", "queued", "records", "malformed_records",
            "legacy_style_records", "table_only")
    return " ".join(f"{key}={counts[key]}" for key in keys)


def detected_events(camera):
    for session in directories(camera / "sessions"):
        if not SESSION.fullmatch(session.name):
            continue
        for suffix in (".3", ".2", ".1", ""):
            path = session / f"events.csv{suffix}"
            if not path.is_file() or path.is_symlink():
                continue
            with path.open(encoding="utf-8", errors="replace", newline="") as stream:
                for row in csv.DictReader(stream):
                    event = row.get("event") or ""
                    if EVENT.fullmatch(event) and int(event) <= MAX_EVENT and row.get("stop_sec"):
                        yield session.name, int(event)


def summarize(root, http_output=None):
    logs = root / "cameras"
    cameras = set()
    for path in logs.glob("*.log*"):
        match = LOG.fullmatch(path.name)
        if match is not None and path.is_file():
            cameras.add(match[1])
    output_cameras = {} if http_output is None else {
        path.name: path for path in directories(http_output) if CAMERA.fullmatch(path.name)
    }
    cameras.update(output_cameras)

    total = Counter()
    with (root / "delivery_events.csv").open("w", encoding="utf-8", newline="") as stream:
        rows = csv.writer(stream, lineterminator="\n")
        rows.writerow(("camera", "session", "event", "status", "reason"))
        for camera in sorted(cameras):
            outcomes, counts = summarize_camera(logs, camera)
            if camera in output_cameras:
                for key in detected_events(output_cameras[camera]):
                    if key not in outcomes:
                        outcomes[key] = TABLE_ONLY
                        counts["table_only"] += 1
            for (session, event), terminal in sorted(outcomes.items()):
                status, reason = terminal or MISSING
                rows.writerow((camera, session, event, status, reason))
                counts["events"] += 1
                counts[status] += 1
            print(f"DELIVERY_CAMERA camera={camera} {stats_text(counts)} scope=retained")
            total.update(counts)
    print(f"DELIVERY_CHECK {stats_text(total)} scope=retained")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log_dir", type=Path)
    parser.add_argument("http_run_output", type=Path, nargs="?")
    args = parser.parse_args()
    summarize(args.log_dir, args.http_run_output)
