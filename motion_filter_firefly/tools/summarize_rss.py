"""Join retained RSS samples to a worker lifetime, including old PID-only runs."""
import csv
import re
import sys
from collections import defaultdict
from pathlib import Path


def segments(path):
    for name in [path.with_name(f"{path.name}.{n}") for n in (3, 2, 1)] + [path]:
        if name.is_file():
            yield name


def summarize(root):
    starts = re.compile(r"\[WATCH\] start attempt=\d+ worker_pid=(\d+)(?: start_ticks=(\d+))?")
    workers = {}
    by_pid = defaultdict(list)
    for camera in sorted((root / "cameras").glob("*.log")):
        for path in segments(camera):
            with path.open(errors="replace") as log:
                for line in log:
                    match = starts.search(line)
                    if match:
                        pid, ticks = match.groups()
                        key = (camera.stem, pid, ticks or "")
                        workers.setdefault(key, [0, 0, 0, 0])
                        by_pid[pid].append(key)
    ambiguous = 0
    for path in segments(root / "process_memory.csv"):
        with path.open(newline="") as stream:
            for row in csv.DictReader(stream):
                if row.get("role") == "supervisor":
                    continue
                pid = row["pid"]
                if row.get("camera") and row.get("start_ticks"):
                    key = (row["camera"], pid, row["start_ticks"])
                else:
                    matches = by_pid.get(pid, ())
                    if len(matches) != 1:
                        if matches:
                            ambiguous += 1
                        continue
                    key = matches[0]
                stats = workers.setdefault(key, [0, 0, 0, 0])
                rss = int(row["rss_kib"])
                stats[1] = min(stats[1], rss) if stats[0] else rss
                stats[2] = max(stats[2], rss)
                stats[3] = rss
                stats[0] += 1
    with (root / "worker_memory_summary.csv").open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(("camera", "worker_pid", "samples", "min_rss_kib", "max_rss_kib",
                         "last_rss_kib", "start_ticks"))
        for (camera, pid, ticks), stats in sorted(workers.items()):
            writer.writerow((camera, pid, *stats, ticks))
    sampled = sum(stats[0] > 0 for stats in workers.values())
    print(f"RSS_CHECK sampled_workers={sampled} total_workers={len(workers)} "
          f"ambiguous_legacy_samples={ambiguous} scope=retained")


if __name__ == "__main__":
    summarize(Path(sys.argv[1]))
