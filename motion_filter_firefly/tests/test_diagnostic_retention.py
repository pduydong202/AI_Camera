import os
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from diagnostic_retention import maintain, register, MARKER, MAX_AGE


class RetentionTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.run, self.output = self.make_run("20261201T123456_pid100")

    def make_run(self, tag):
        run = self.root / "logs" / tag
        output = self.root / "media" / tag
        (run / "cameras").mkdir(parents=True)
        output.mkdir(parents=True)
        return run, output

    def put(self, path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"X" * 8192)
        return path

    def test_pressure_retires_only_closed_owned_diagnostics(self):
        closed = self.put(self.run / "cameras/cam.log.1")
        active = self.put(self.run / "cameras/cam.log")
        session = self.output / f"cam/sessions/20261201T130000.000000Z_pid{os.getpid()}"
        csv = self.put(session / "events.csv")
        l3_active = self.put(session / "layer3_events.csv")
        l3_closed = self.put(session / "layer3_events.csv.1")
        video = self.put(session / "clips/event_001.mp4")
        unrelated, _ = self.make_run("20261101T123456_pid90")
        old = self.put(unrelated / "cameras/cam.log")
        maintain(self.run, self.output, budget=1, reserve=0)
        self.assertFalse(closed.exists() or l3_closed.exists())
        self.assertTrue(all(path.exists() for path in (active, csv, l3_active, video, old)))
        self.assertTrue((self.run / ".low_space").exists())
        maintain(self.run, self.output, reserve=0)
        self.assertFalse((self.run / ".low_space").exists())

    def test_expire_old_run_and_abandoned_session(self):
        earlier, media = self.make_run("20261101T123456_pid90")
        register(earlier, media)
        log = self.put(earlier / "cameras/cam.log")
        archive = self.put(self.root / "evidence" / (earlier.name + ".tar.gz"))
        session = media / "cam/sessions/20261101T130000.000000Z_pid99"
        table = self.put(session / "events.csv")
        l3_table = self.put(session / "layer3_events.csv.2")
        model_hash = self.put(earlier / "layer3_model_sha256.txt")
        reid_hash = self.put(earlier / "layer3_reid_model_sha256.txt")
        clip = self.put(session / "clips/event_001.mp4")
        abandoned = self.put(self.output / "cam/sessions/20261201T130000.000000Z_pid99999999/events.csv")
        sudo_marker = self.put(earlier / ".no_npu_sudo")
        for path in (archive, log, table, l3_table, model_hash, reid_hash, abandoned, sudo_marker):
            os.utime(path, (100, 100))
        maintain(self.run, self.output, reserve=0, now=101 + MAX_AGE)
        self.assertFalse(any(path.exists() for path in (earlier, archive, table, l3_table, abandoned.parent)))
        self.assertTrue(clip.exists())
        self.assertFalse((media / MARKER).exists())

    def test_archive_room_read_only_and_no_symlink_escape(self):
        other = self.put(self.root / "external/events.csv.1")
        (self.run / "cameras" / "outside.log.1").symlink_to(other)
        (self.output / "external-camera").symlink_to(other.parent, target_is_directory=True)
        segment = self.put(self.run / "cameras/cam.log.1")
        self.assertEqual(maintain(self.run, self.output, True, budget=1, reserve=0), 0)
        self.assertFalse((self.run / MARKER).exists())
        self.assertTrue(segment.exists())
        maintain(self.run, self.output, budget=1, reserve=0)
        self.assertTrue(other.exists())

    def test_shared_log_and_output_root_preserves_video(self):
        earlier, _ = self.make_run("20261101T123456_pid90")
        register(earlier, earlier)
        session = earlier / "cam/sessions/20261101T130000.000000Z_pid99"
        clip = self.put(session / "clips/event_001.mp4")
        notes = self.put(earlier / "operator-notes.txt")
        csv = self.put(session / "events.csv")
        maintain(self.run, self.output, budget=1, reserve=0)
        self.assertFalse(csv.exists())
        self.assertTrue(clip.exists())
        self.assertTrue(notes.exists())


if __name__ == "__main__":
    unittest.main()
