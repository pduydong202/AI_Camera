import csv
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
from pack_evidence import sample_clips
from summarize_rss import summarize


class CollectionTest(unittest.TestCase):
    def test_rss_pid_reused_across_cameras_and_attempts(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            cameras = root / "cameras"
            cameras.mkdir()
            for name, ticks in (("a.log.1", 22), ("a.log", 30), ("b.log", 11)):
                (cameras / name).write_text(f"[WATCH] start attempt=1 worker_pid=42 start_ticks={ticks}\n")
            header = "pid,rss_kib,camera,role,start_ticks\n"
            (root / "process_memory.csv.1").write_text(header + "42,400,b,worker,11\n42,100,a,worker,22\n")
            (root / "process_memory.csv").write_text(header + "42,150,a,worker,22\n42,900,a,worker,30\n")
            summarize(root)
            with (root / "worker_memory_summary.csv").open() as stream:
                rows = {(r["camera"], r["start_ticks"]): (r["samples"], r["last_rss_kib"])
                        for r in csv.DictReader(stream)}
            self.assertEqual(rows, {("b", "11"): ("1", "400"), ("a", "22"): ("2", "150"),
                                    ("a", "30"): ("1", "900")})

    def test_clip_selection_shares_budget(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for camera, sizes in (("a", [9, 2, 4]), ("b", [3, 3]), ("c", [4])):
                folder = root / camera
                folder.mkdir()
                for i, size in enumerate(sizes):
                    (folder / f"{i}.mp4").write_bytes(b"x" * size)
            selected = list(sample_clips(root, 3, 8))
            self.assertEqual([p.relative_to(root).as_posix() for p in selected],
                             ["a/1.mp4", "b/0.mp4", "b/1.mp4"])
            self.assertEqual([p.parent.name for p in sample_clips(root, 3, 20)], ["a", "b", "c"])

    def test_system_rotation_keeps_complete_samples_and_headers(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "system_metrics.csv"
            header = "elapsed_sec,metric,value"
            with path.open("wb") as stream:
                stream.write((header + "\n").encode())
                stream.truncate(4 * 1024**2)
            subprocess.run(["bash", "-c", 'source "$1"; append_snapshot "$2" "$3" "$4"',
                            "test", str(TOOLS / "log_segments.sh"), str(path), header,
                            "60,memory,1024"], check=True)
            self.assertEqual(path.read_text(), header + "\n60,memory,1024\n")
            self.assertEqual(Path(str(path) + ".1").stat().st_size, 4 * 1024**2)

    def test_archive_publishes_atomically_with_rotated_tables(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            logs = root / "logs/run-id"
            session = root / "output/cam/sessions/s1"
            logs.mkdir(parents=True)
            session.mkdir(parents=True)
            (logs / "summary.txt").write_text("summary")
            (session / "events.csv.1").write_text("event\n1\n")
            (session / "events.csv").write_text("event\n2\n")
            command = [sys.executable, str(TOOLS / "pack_evidence.py"), str(logs),
                       str(root / "output"), "0", "0"]
            subprocess.run(command + ["8192"], cwd=root, check=True, stdout=subprocess.PIPE)
            archive = root / "evidence/run-id.tar.gz"
            original = archive.read_bytes()
            with tarfile.open(archive) as contents:
                self.assertIn("run-id/event_tables/cam/sessions/s1/events.csv.1", contents.getnames())
            result = subprocess.run(command + ["1"], cwd=root, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(archive.read_bytes(), original)
            self.assertEqual(list(archive.parent.iterdir()), [archive])


if __name__ == "__main__":
    unittest.main()
