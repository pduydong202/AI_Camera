import csv
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import signal
import subprocess
import sys
import tarfile
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.path.insert(0, str(TOOLS))
from pack_evidence import sample_clips
from summarize_layer3 import summarize as summarize_layer3
from summarize_rss import summarize


class CollectionTest(unittest.TestCase):
    def test_failed_npu_sudo_only_once_per_run(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            script = root / "system_snapshot.sh"
            script.write_text((TOOLS / script.name).read_text().replace(
                "npu_path=/sys/kernel/debug/rknpu/load", 'npu_path="$log_dir/missing"'))
            (root / "log_segments.sh").symlink_to(TOOLS / "log_segments.sh")
            sudo = root / "sudo"
            sudo.write_text('#!/bin/sh\necho failed >> "$CALLS"\nexit 1\n')
            sudo.chmod(0o700)
            calls = root / "calls"
            env = dict(os.environ, PATH=f"{root}:{os.environ['PATH']}", CALLS=str(calls))
            for run in ("first", "second"):
                logs = root / run
                logs.mkdir()
                for elapsed in (0, 5):
                    subprocess.run(["bash", str(script), str(logs), str(elapsed)], check=True, env=env)
                self.assertEqual((logs / "system_metrics.csv").read_text().count("npu_read_ok,0"), 2)
                self.assertIn("5,cpu,", (logs / "system_cpu_ticks.csv").read_text())
            self.assertEqual(calls.read_text().splitlines(), ["failed", "failed"])

    def collect_with_open_stdin(self, logs, output):
        command = ["bash", str(TOOLS / "collect.sh"), str(logs), str(output)]
        with subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True, start_new_session=True) as proc:
            try:
                # Waiting before communicate deliberately leaves the parent's pipe open.
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                os.killpg(proc.pid, signal.SIGKILL)
                stdout, stderr = proc.communicate()
                self.fail(f"collector blocked with stdin open\n{stdout}{stderr}")
            stdout, stderr = proc.communicate()
            self.assertEqual(proc.returncode, 0, stdout + stderr)
        return (logs / "run_health.txt").read_text()

    def test_collect_cpu_only_with_open_stdin(self):
        with tempfile.TemporaryDirectory() as tmp:
            logs, output = Path(tmp) / "logs", Path(tmp) / "output"
            (logs / "cameras").mkdir(parents=True)
            output.mkdir()
            (logs / "runtime_settings.tsv").write_text("startup_warmup_sec\t2\n")
            (logs / "cameras/cam01.log").write_text("[WATCH] first_frame worker_pid=33\n")
            (logs / "system_cpu_ticks.csv").write_text(
                "elapsed_sec,cpu,user,nice,system,idle,iowait,irq,softirq,steal\n"
                "0,cpu,1,0,0,10,0,0,0,0\n60,cpu,4,0,0,17,0,0,0,0\n"
            )
            health = self.collect_with_open_stdin(logs, output)
            summary = (logs / "system_summary.txt").read_text()
            self.assertIn("retained_cpu_elapsed_sec=0..60", summary)
            self.assertIn("cpu busy_pct=30.00 iowait_pct=0.00", summary)
            self.assertIn("sessions_with_frames=1", health)
            self.assertIn("DELIVERY_CHECK events=0", health)

    def test_collect_governor_across_rotated_logs(self):
        with tempfile.TemporaryDirectory() as tmp:
            logs, output = Path(tmp) / "logs", Path(tmp) / "output"
            cameras = logs / "cameras"
            cameras.mkdir(parents=True)
            output.mkdir()
            (logs / "runtime_settings.tsv").write_text("startup_warmup_sec\t2\n")
            (cameras / "cam01.log.1").write_text(
                "[GOVERNOR] soc_c=nan ram_pct=92.50 cut_pct=65 analysis_target_fps=7.00 "
                "layer3_sample_fps=2.00 trim=released\n")
            (cameras / "cam01.log").write_text(
                "[GOVERNOR] soc_c=70.00 ram_pct=86.00 cut_pct=50 analysis_target_fps=10.00 "
                "layer3_sample_fps=2.50 trim=unchanged\n"
                "[GOVERNOR] soc_c=65.00 ram_pct=70.00 cut_pct=0 analysis_target_fps=20.00 "
                "layer3_sample_fps=5.00 trim=none\n")
            health = self.collect_with_open_stdin(logs, output)
            self.assertIn("cam01.log governor_max_cut_pct=65 min_analysis_target_fps=7.00 "
                          "min_layer3_sample_fps=2.00 trim_attempts=2 trim_released=1 "
                          "soc_missing=1 ram_missing=0", health)

    def test_collect_rotated_metrics_without_camera_logs(self):
        with tempfile.TemporaryDirectory() as tmp:
            logs, output = Path(tmp) / "logs", Path(tmp) / "output"
            logs.mkdir()
            output.mkdir()
            (logs / "runtime_settings.tsv").write_text("startup_warmup_sec\t2\n")
            (logs / "system_metrics.csv.2").write_text(
                "elapsed_sec,metric,value\n0,MemAvailable_kB,1000\n5,MemAvailable_kB,900\n"
                "0,npu_core0_pct,20\n0,npu_core1_pct,0\n0,npu_core2_pct,30\n0,npu_read_ok,1\n"
                "5,npu_read_ok,0\n"
            )
            (logs / "system_metrics.csv").write_text(
                "elapsed_sec,metric,value\n10,npu_core0_pct,80\n10,npu_core1_pct,0\n"
                "10,npu_core2_pct,50\n10,npu_read_ok,1\n"
            )
            health = self.collect_with_open_stdin(logs, output)
            summary = (logs / "system_summary.txt").read_text()
            self.assertIn("MemAvailable_kB min=900 max=1000", summary)
            self.assertIn("npu_core0_pct min=20 max=80 mean=50.00 samples=2", summary)
            self.assertIn("npu_core1_pct min=0 max=0 mean=0.00 samples=2", summary)
            self.assertIn("npu_core2_pct min=30 max=50 mean=40.00 samples=2", summary)
            self.assertIn("npu_read_ok min=0 max=1", summary)
            self.assertIn("No camera log files found", (logs / "summary.txt").read_text())
            self.assertIn("DELIVERY_CHECK events=0", health)

    def test_collect_delivery_outcomes_and_retained_event_tables(self):
        with tempfile.TemporaryDirectory() as tmp:
            logs, output = Path(tmp) / "logs", Path(tmp) / "output"
            cameras = logs / "cameras"
            cameras.mkdir(parents=True)
            settings = logs / "runtime_settings.tsv"
            http_settings = "startup_warmup_sec\t2\nrecord_enabled\t1\nrecord_destination\thttp\n"
            settings.write_text(http_settings)
            a = "20261208T024137.123456Z_pid42"
            b = "20261208T024200.123456Z_pid43"

            def record(event, status, reason, session=a, camera="cam01"):
                return (f"[DELIVERY] camera={camera} session={session} event={event} "
                        f"status={status} reason={reason}\n")

            (cameras / "cam01.log.3").write_text(record(1, "pending", "detected"))
            (cameras / "cam01.log").write_text(
                record(1, "ready", "receiver_201") * 2
                + record(2, "failed", "http_transfer")
                + record(3, "pending", "detected")
                + record(4, "unconfirmed", "receiver_ack_missing")
                + record(5, "ready", "receiver_201")
                + record(5, "failed", "http_transfer")
                + record(1, "ready", "receiver_201", session=b)
                + record(7, "ready", "receiver_201")
                + record(2**64, "ready", "receiver_201")
                + "[SEND READY] event=6 confirmed_by_server=1\n"
                + record(8, "ready", "receiver_201").rstrip("\n")
            )
            (cameras / "cam02.log.1").write_text(record(1, "failed", "queue_full", camera="cam02"))
            for cam, events in (("cam01", [1, 3, 6, 7]), ("cam03", [1])):
                session = output / cam / "sessions" / a
                session.mkdir(parents=True)
                (session / "events.csv.2").write_text("event,start_sec,stop_sec\n" +
                                                      "".join(f"{event},3,6\n" for event in events))

            health = self.collect_with_open_stdin(logs, output)
            with (logs / "delivery_events.csv").open(newline="") as stream:
                rows = {(r["camera"], r["session"], r["event"]): (r["status"], r["reason"])
                        for r in csv.DictReader(stream)}
            self.assertEqual(rows, {
                ("cam01", a, "1"): ("ready", "receiver_201"),
                ("cam01", a, "2"): ("failed", "http_transfer"),
                ("cam01", a, "3"): ("unconfirmed", "missing_terminal"),
                ("cam01", a, "4"): ("unconfirmed", "receiver_ack_missing"),
                ("cam01", a, "5"): ("unconfirmed", "conflicting_terminal"),
                ("cam01", a, "6"): ("unconfirmed", "missing_delivery_record"),
                ("cam01", a, "7"): ("ready", "receiver_201"),
                ("cam01", b, "1"): ("ready", "receiver_201"),
                ("cam02", a, "1"): ("failed", "queue_full"),
                ("cam03", a, "1"): ("unconfirmed", "missing_delivery_record"),
            })
            self.assertIn("DELIVERY_CAMERA camera=cam02 events=1 ready=0 failed=1 unconfirmed=0", health)
            self.assertIn("DELIVERY_CHECK events=10 ready=3 failed=2 unconfirmed=5", health)
            self.assertIn("malformed_records=2 legacy_style_records=1 table_only=2 scope=retained", health)

            settings.write_text(http_settings.replace("record_destination\thttp", "record_destination\tfile"))
            health = self.collect_with_open_stdin(logs, output)
            self.assertIn("DELIVERY_CHECK events=8 ready=3 failed=2 unconfirmed=3", health)
            self.assertIn("table_only=0 scope=retained", health)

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

    def test_layer3_checks_insufficient_clips_and_recovers_missing_csv_rows(self):
        with tempfile.TemporaryDirectory() as tmp:
            logs, output = Path(tmp) / "logs", Path(tmp) / "output"
            cameras = logs / "cameras"
            cameras.mkdir(parents=True)
            session_name = "20261208T024137.123456Z_pid42"
            session = output / "cam01" / "sessions" / session_name
            rejected = session / "layer3_rejected" / "clips"
            rejected.mkdir(parents=True)
            (session / "layer3_events.csv.1").write_text("event,result,reason,inferred\n1,rejected,no_match,3\n")
            (cameras / "cam01.log").write_text(
                f"[L3 CSV ERROR] camera=cam01 session={session_name} stage=append message=No space\n"
                f"[L3 DECISION] camera=cam01 session={session_name} event=2 result=insufficient "
                "reason=inference_timeout inferred=2\n"
            )
            (rejected / "event_000001.mp4").touch()
            with redirect_stdout(io.StringIO()) as report:
                self.assertTrue(summarize_layer3(logs, output, True, True, True))
            health = report.getvalue()
            self.assertIn("candidates=2 approved=0 rejected=1 insufficient=1", health)
            self.assertIn("csv_degraded_sessions=1 decisions_from_log=1", health)
            self.assertIn("insufficient_saved=0 insufficient_missing=1", health)
            with redirect_stdout(io.StringIO()):
                self.assertFalse(summarize_layer3(logs, output, True, True))
            (rejected / "event_000002.mp4").touch()
            with redirect_stdout(io.StringIO()) as report:
                self.assertFalse(summarize_layer3(logs, output, True, True, True))
            self.assertIn("insufficient_saved=1 insufficient_missing=0", report.getvalue())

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
            (session / "layer3_events.csv.2").write_text("event,result,reason,inferred\n1,insufficient,too_few,2\n")
            (session / "layer3_events.csv.unrelated").write_text("not an event table")
            command = [sys.executable, str(TOOLS / "pack_evidence.py"), str(logs),
                       str(root / "output"), "0", "0"]
            subprocess.run(command + ["8192"], cwd=root, check=True, stdout=subprocess.PIPE)
            archive = root / "evidence/run-id.tar.gz"
            original = archive.read_bytes()
            with tarfile.open(archive) as contents:
                self.assertIn("run-id/event_tables/cam/sessions/s1/events.csv.1", contents.getnames())
                self.assertIn("run-id/event_tables/cam/sessions/s1/layer3_events.csv.2", contents.getnames())
                self.assertNotIn("run-id/event_tables/cam/sessions/s1/layer3_events.csv.unrelated", contents.getnames())
            result = subprocess.run(command + ["1"], cwd=root, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(archive.read_bytes(), original)
            self.assertEqual(list(archive.parent.iterdir()), [archive])


if __name__ == "__main__":
    unittest.main()
