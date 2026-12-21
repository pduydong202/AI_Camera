"""Report vehicle-gate decisions and correlate approved clips with HTTP deliveries."""

import argparse
from collections import Counter
import csv
from pathlib import Path
import re

from diagnostic_retention import directories
from summarize_delivery import CAMERA, EVENT, MAX_EVENT


DECISIONS = ("approved", "rejected", "insufficient", "error")
DELIVERIES = ("ready", "failed", "unconfirmed")
DECISION_HEADER = ["event", "result", "reason", "inferred"]
CSV_SEGMENTS = (".3", ".2", ".1", "")
SESSION_FIELD = r"(?P<session>[A-Za-z0-9._-]+)"
CSV_ERROR_LOG = re.compile(rf"\[L3 CSV ERROR\] camera=(?P<camera>{CAMERA.pattern}) session={SESSION_FIELD} ")
DECISION_LOG = re.compile(
    rf"\[L3 DECISION\] camera=(?P<camera>{CAMERA.pattern}) session={SESSION_FIELD} "
    rf"event=(?P<event>{EVENT.pattern}) result=(?P<result>{'|'.join(DECISIONS)}) "
    r"reason=\S+ inferred=(?P<inferred>[0-9]{1,20})"
)


def read_decisions(camera, counts):
    decisions = {}
    if camera.is_symlink():
        return decisions
    for session in directories(camera / "sessions"):
        for suffix in CSV_SEGMENTS:
            path = session / f"layer3_events.csv{suffix}"
            if path.is_symlink() or not path.is_file():
                continue
            with path.open(encoding="utf-8", errors="replace", newline="") as stream:
                rows = csv.DictReader(stream)
                if rows.fieldnames != DECISION_HEADER:
                    counts["malformed_records"] += 1
                    continue
                for row in rows:
                    event = row.get("event") or ""
                    result = row.get("result")
                    inferred = row.get("inferred") or ""
                    if (not EVENT.fullmatch(event) or int(event) > MAX_EVENT or
                            result not in DECISIONS or not row.get("reason") or None in row or
                            not inferred.isascii() or not inferred.isdecimal() or len(inferred) > 20):
                        counts["malformed_records"] += 1
                        continue
                    key = (camera.name, session.name, event)
                    decision = (result, int(inferred))
                    previous = decisions.get(key)
                    if previous is not None and previous != decision:
                        counts["conflicting_records"] += 1
                        decision = ("error", max(previous[1], decision[1]))
                    decisions[key] = decision
    return decisions


def recover_log_decisions(log_dir, camera, decisions, counts):
    failed_sessions = set()
    logged = {}
    for suffix in CSV_SEGMENTS:
        path = log_dir / "cameras" / f"{camera}.log{suffix}"
        if path.is_symlink() or not path.is_file():
            continue
        with path.open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                error = CSV_ERROR_LOG.match(line)
                if error and error["camera"] == camera:
                    failed_sessions.add(error["session"])
                match = DECISION_LOG.fullmatch(line.rstrip("\r\n"))
                if match and match["camera"] == camera and int(match["event"]) <= MAX_EVENT:
                    key = (camera, match["session"], match["event"])
                    if key not in decisions:
                        logged[key] = (match["result"], int(match["inferred"]))
    recovered = {key: decision for key, decision in logged.items() if key[1] in failed_sessions}
    decisions.update(recovered)
    counts["csv_degraded_sessions"] = len(failed_sessions)
    counts["decisions_from_log"] = len(recovered)
    return failed_sessions


def read_deliveries(path):
    with path.open(encoding="utf-8", errors="replace", newline="") as stream:
        return {(row["camera"], row["session"], row["event"]): row["status"]
                for row in csv.DictReader(stream)}


def read_rejected_clips(camera):
    clips = set()
    for session in directories(camera / "sessions"):
        for path in (session / "layer3_rejected" / "clips").glob("event_*.mp4"):
            event = path.stem.removeprefix("event_").lstrip("0")
            if (EVENT.fullmatch(event) and int(event) <= MAX_EVENT and
                    not path.is_symlink() and path.is_file()):
                clips.add((camera.name, session.name, event))
    return clips


def stats_text(counts, check_delivery, check_rejected_clips):
    keys = ("candidates", *DECISIONS, "inferred_frames", "malformed_records", "conflicting_records",
            "csv_degraded_sessions", "decisions_from_log")
    if check_delivery:
        keys += ("l4_ready", "l4_failed", "l4_unconfirmed", "l4_missing", "l4_unexpected", "l4_unverified")
    if check_rejected_clips:
        keys += ("rejected_saved", "rejected_missing", "rejected_unexpected", "rejected_unverified",
                 "insufficient_saved", "insufficient_missing")
    return " ".join(f"{key}={counts[key]}" for key in keys)


def summarize(log_dir, run_output, skip_delivery, check_rejected_clips, check_insufficient_clips=False):
    cameras = {path.name for path in directories(run_output) if CAMERA.fullmatch(path.name)}
    inventory = log_dir / "camera_inventory.tsv"
    if inventory.is_file():
        with inventory.open(encoding="utf-8", errors="replace") as stream:
            for line in stream:
                camera = line.rstrip("\r\n").split("\t", 1)[0]
                if CAMERA.fullmatch(camera):
                    cameras.add(camera)

    delivery_path = log_dir / "delivery_events.csv"
    compare = not skip_delivery and delivery_path.is_file()
    deliveries_by_camera = {}
    if compare:
        for key, status in read_deliveries(delivery_path).items():
            deliveries_by_camera.setdefault(key[0], {})[key] = status
        cameras.update(deliveries_by_camera)

    total = Counter()
    for camera in sorted(cameras):
        counts = Counter()
        decisions = read_decisions(run_output / camera, counts)
        failed_sessions = recover_log_decisions(log_dir, camera, decisions, counts)
        counts["candidates"] = len(decisions)
        approved = set()
        for key, (result, inferred) in decisions.items():
            counts[result] += 1
            counts["inferred_frames"] += inferred
            if result == "approved":
                approved.add(key)
        if compare:
            delivered = deliveries_by_camera.get(camera, {})
            for key in approved:
                status = delivered.get(key)
                counts[f"l4_{status if status in DELIVERIES else 'missing'}"] += 1
            unexpected = set(delivered) - approved
            unverified = {key for key in unexpected if key[1] in failed_sessions and key not in decisions}
            counts["l4_unverified"] = len(unverified)
            counts["l4_unexpected"] = len(unexpected - unverified)
        if check_rejected_clips:
            expected = {key for key, (result, _) in decisions.items() if result == "rejected"}
            insufficient = {key for key, (result, _) in decisions.items() if result == "insufficient"}
            saved = read_rejected_clips(run_output / camera)
            unexpected = saved - expected - insufficient
            unverified = {key for key in unexpected if key[1] in failed_sessions and key not in decisions}
            counts["rejected_saved"] = len(saved & expected)
            counts["rejected_missing"] = len(expected - saved)
            counts["rejected_unverified"] = len(unverified)
            counts["rejected_unexpected"] = len(unexpected - unverified)
            counts["insufficient_saved"] = len(saved & insufficient)
            if check_insufficient_clips:
                counts["insufficient_missing"] = len(insufficient - saved)
        print(f"L3_CAMERA camera={camera} {stats_text(counts, compare, check_rejected_clips)} scope=retained")
        total.update(counts)
    mode = "checked" if compare else "disabled" if skip_delivery else "missing_table"
    print(f"L3_CHECK {stats_text(total, compare, check_rejected_clips)} delivery={mode} scope=retained")
    return bool(total["rejected_missing"] or total["rejected_unexpected"] or total["insufficient_missing"])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log_dir", type=Path)
    parser.add_argument("run_output", type=Path)
    parser.add_argument("--skip-delivery", action="store_true")
    parser.add_argument("--check-rejected-clips", action="store_true")
    parser.add_argument("--check-insufficient-clips", action="store_true")
    args = parser.parse_args()
    raise SystemExit(summarize(args.log_dir, args.run_output, args.skip_delivery,
                               args.check_rejected_clips or args.check_insufficient_clips,
                               args.check_insufficient_clips))
