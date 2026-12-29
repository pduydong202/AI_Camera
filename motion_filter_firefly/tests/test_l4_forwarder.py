"""Run on Linux with python3 -B tests/test_l4_forwarder.py."""

from argparse import Namespace
from concurrent.futures import Future
import errno
import fcntl
import hashlib
import http.client
import io
import json
import os
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import l4_forwarder as l4


SAMPLE = b"durable-payload"
SHA = hashlib.sha256(SAMPLE).hexdigest()
KEY = dict(device="box01", camera="cam01", session="previous_session.01", event="42")
ACK = dict(status="ready", bytes=len(SAMPLE), sha256=SHA)
RECEIPT = dict(version=1, status="ready", upload_bytes=len(SAMPLE), upload_sha256=SHA, **KEY)
SNAPSHOT = {"X-Snapshot-Class": "car", "X-Snapshot-Confidence": "0.9", "X-Snapshot-Laplacian": "175",
            "X-Snapshot-Frame-Pts-Ns": "12000000", "X-Snapshot-Bbox": "10,20,40,60",
            "X-ReID-Model": "vehicle", "X-ReID-Embedding": "encoded-data"}


class StubHTTP:
    def __init__(self):
        self.requests = []
        self.responses = []

    def request(self, method, path, body=(), headers=None):
        self.requests.append((method, path, b"".join(body), headers))

    def getresponse(self):
        reply = self.responses.pop(0)
        if isinstance(reply, Exception):
            raise reply
        code, data, *headers = reply
        response = io.BytesIO(json.dumps(data).encode())
        response.status = code
        response.getheader = lambda name: headers[0].get(name) if headers else None
        return response

    def close(self):
        pass


class InlineExecutor:
    def submit(self, function, *args):
        future = Future()
        future.set_result(function(*args))
        return future


class TestForwarder(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.args = Namespace(root=self.root, once=True, concurrency=1, timeout=2, limit_mbps=20,
                              retry_initial=.01, retry_max=.1)
        self.http = StubHTTP()
        stub = patch.object(http.client, "HTTPConnection", return_value=self.http)
        stub.start()
        self.addCleanup(stub.stop)

    def create(self, name="item", snapshot=False, **changes):
        path = self.root / (name + ".ready")
        path.mkdir()
        payload = path / ("payload.jpg" if snapshot else "payload.mp4")
        payload.write_bytes(SAMPLE)
        item = dict(version=1, bytes=len(SAMPLE), sha256=SHA, captured_utc="2026-12-29T06:35:04Z",
                    kind="snapshot" if snapshot else "video", object_id=int(snapshot),
                    headers=SNAPSHOT if snapshot else {}, **KEY)
        item.update(changes)
        (path / "manifest.json").write_text(json.dumps(item), encoding="utf-8")
        return path

    def drain(self, *responses):
        self.http.responses.extend(responses)
        dest = l4.Destination("http://localhost:8080", "example-only", self.args)
        result = l4.Forwarder(self.args, dest).run()
        self.assertEqual(self.http.responses, [])
        return result

    def daemon(self):
        # Drive the real scheduler one completion batch at a time with a fixed
        # wall and monotonic clock. No sleeping or hardware timing assumptions.
        self.now = 1_000_000
        for clock in ("time", "monotonic"):
            stub = patch.object(l4.time, clock, side_effect=lambda: self.now)
            stub.start()
            self.addCleanup(stub.stop)
        jitter = patch.object(l4.random, "uniform", return_value=1.0)
        jitter.start()
        self.addCleanup(jitter.stop)
        self.args.once = False
        self.args.retry_initial = 2
        self.args.retry_max = 300
        self.args.concurrency = 2
        self.restart()

    def restart(self):
        dest = l4.Destination("http://localhost:8080", "example-only", self.args)
        self.worker = l4.Forwarder(self.args, dest)
        self.worker.scan()

    def tick(self, seconds, *responses):
        self.now += seconds
        self.http.responses.extend(responses)
        self.worker.scan()
        self.worker.schedule(InlineExecutor(), set())
        for task in list(self.worker.active):
            self.worker.complete(task)
        self.assertEqual(self.http.responses, [])

    def test_long_disconnect_single_probe_then_quickly_release_all(self):
        self.create("a", snapshot=True)
        self.create("b", snapshot=True, event="43")
        self.daemon()
        self.tick(0, ConnectionRefusedError(), ConnectionRefusedError())
        self.create("fresh", snapshot=True, event="44")
        self.tick(1)
        self.tick(1, TimeoutError())
        self.tick(4, TimeoutError())
        for _ in range(50):
            self.tick(5, ConnectionRefusedError())
        self.assertEqual([r[1] for r in self.http.requests[2:]], ["/health"] * 52)
        self.tick(4)
        self.tick(1, (200, {"status": "ok"}), (201, ACK))
        self.assertEqual(len(self.worker.jobs), 2)
        self.tick(0, (201, ACK), (201, ACK))
        self.assertFalse(self.worker.jobs)

    def test_reachable_health_failing_upload_stays_single_and_backed_off(self):
        self.create("a", snapshot=True)
        self.daemon()
        self.tick(0, ConnectionResetError())
        self.create("b", snapshot=True, event="43")
        self.create("c", snapshot=True, event="44")
        for wait in (2, 4, 5, 5):
            self.tick(wait - 1)
            self.tick(1, (200, {"status": "ok"}), ConnectionResetError())
        self.assertEqual([r[0] for r in self.http.requests], ["PUT"] + ["GET", "PUT"] * 4)

    def test_restart_old_transport_deadline_and_http_backoff(self):
        self.daemon()
        old = self.create("legacy")
        os.utime(old / "manifest.json", (1, 1))
        (old / "retry.json").write_text(json.dumps({"attempt": 12, "due": self.now + 225}))
        current = self.create("current", snapshot=True, event="43")
        l4.save_retry(current, 8, self.now + 5, "network")
        busy = self.create("busy", snapshot=True, event="44")
        l4.save_retry(busy, 6, self.now + 180, "item")
        self.restart()
        self.tick(0, (200, {"status": "ok"}), (200, RECEIPT))
        self.tick(0, (201, ACK))
        self.assertEqual(list(self.worker.jobs), [busy])
        self.tick(179)
        self.tick(1, (201, ACK))
        self.assertFalse(self.worker.jobs)

    def test_retry_after_and_auth_on_probe_are_not_capped(self):
        self.create(snapshot=True)
        self.daemon()
        self.tick(0, ConnectionResetError())
        self.tick(2, (429, {}, {"Retry-After": "90"}))
        self.tick(89)
        self.tick(1, (401, {}))
        self.tick(59)
        self.tick(1, (200, {"status": "ok"}), (201, ACK))
        self.assertFalse(self.worker.jobs)

    def test_persistent_server_pause_survives_restart_and_fresh_data(self):
        self.create("a", snapshot=True)
        self.daemon()
        self.tick(0, (503, {}, {"Retry-After": "400"}))
        self.create("b", snapshot=True, event="43")
        self.restart()
        self.tick(399)
        self.tick(1, (403, {}), (201, ACK))
        self.tick(59)
        self.tick(1, (201, ACK))
        self.assertFalse(self.worker.jobs)

    def test_storage_full_still_checks_receipt_and_sends_when_missing(self):
        self.create()
        with patch.object(l4, "save_retry", side_effect=OSError(errno.ENOSPC, "full")):
            self.assertEqual(self.drain((404, {"error": "event_missing"}), (201, ACK)), 0)
        self.assertEqual([r[0] for r in self.http.requests], ["GET", "PUT"])

    def test_storage_quota_keeps_in_memory_retry_without_duplicate_put(self):
        self.create()
        self.daemon()
        with patch.object(l4, "save_retry", side_effect=OSError(errno.EDQUOT, "quota")):
            self.tick(0, (404, {"error": "event_missing"}), http.client.RemoteDisconnected())
            self.tick(1)
            self.tick(1, (200, {"status": "ok"}), (200, RECEIPT))
        self.assertEqual([r[0] for r in self.http.requests], ["GET", "PUT", "GET", "GET"])
        self.assertFalse(self.worker.jobs)

    def test_unexpected_file_in_acked_does_not_block_other_jobs(self):
        stale = self.root / "old.acked"
        stale.mkdir()
        (stale / "extra").write_text("keep")
        path = self.create()
        self.assertEqual(self.drain((201, ACK)), 1)
        self.assertFalse(path.exists())
        self.assertTrue((stale / "extra").exists())

    def test_early_rejection_is_not_an_outage(self):
        self.create()
        with patch.object(self.http, "request", side_effect=BrokenPipeError()):
            self.assertEqual(self.drain((413, {})), 1)
        self.assertTrue((self.root / "item.quarantine/payload.mp4").exists())

    def test_endpoint_pin(self):
        l4.bind_destination(self.root, "http://archive:8080")
        l4.bind_destination(self.root, "http://archive:8080/")
        with self.assertRaises(ValueError):
            l4.bind_destination(self.root, "http://other:8080")

    def test_lost_ack_restarts_with_get_before_resend(self):
        path = self.create()
        self.assertEqual(self.drain(http.client.RemoteDisconnected()), 1)
        self.assertEqual((path / "payload.mp4").read_bytes(), SAMPLE)
        self.assertTrue((path / "retry.json").exists())
        time.sleep(.02)
        self.assertEqual(self.drain((200, RECEIPT)), 0)
        self.assertEqual([request[0] for request in self.http.requests], ["PUT", "GET"])
        self.assertEqual(self.http.requests[1][1], "/v1/events/box01/cam01/previous_session.01/42.mp4/receipt")
        self.assertFalse(path.exists())

    def test_crash_before_ack_and_receiver_missing(self):
        path = self.create()
        l4.save_retry(path, 0, 0)
        self.assertEqual(self.drain((404, {"error": "event_missing"}), (201, ACK)), 0)
        self.assertEqual(self.http.requests[1][2], SAMPLE)
        self.assertEqual(self.http.requests[1][3]["X-Captured-Utc"], "2026-12-29T06:35:04Z")

    def test_conflict_pending_then_different_record(self):
        self.create()
        self.assertEqual(self.drain((409, {}), (202, {"status": "pending"})), 1)
        time.sleep(.02)
        self.assertEqual(self.drain((200, dict(RECEIPT, upload_sha256="0" * 64))), 1)
        self.assertTrue((self.root / "item.quarantine/payload.mp4").exists())
        self.assertEqual([request[0] for request in self.http.requests], ["PUT", "GET", "GET"])

    def test_receipt_key_is_mandatory(self):
        self.create()
        self.assertEqual(self.drain((409, {}), (200, dict(RECEIPT, session="unrelated"))), 1)
        self.assertTrue((self.root / "item.quarantine/payload.mp4").exists())

    def test_old_receiver_cannot_confirm_ambiguous_upload(self):
        self.create()
        self.assertEqual(self.drain((409, {}), (404, {"error": "not found"})), 1)
        self.assertTrue((self.root / "item.ready/payload.mp4").exists())

    def test_corrupt_publication_keeps_source_for_review(self):
        self.create()
        self.assertEqual(self.drain((409, {}), (409, {"error": "event_corrupt"})), 1)
        self.assertTrue((self.root / "item.quarantine/payload.mp4").exists())

    def test_even_camera_count_does_not_starve_older_items(self):
        for camera in ("cam01", "cam02"):
            for event in ("1", "2", "3"):
                folder = self.create(camera + event, camera=camera, event=event)
                os.utime(folder / "manifest.json", (int(event), int(event)))
        self.assertEqual(self.drain(*[(201, ACK)] * 6), 0)
        self.assertEqual([Path(request[1]).stem for request in self.http.requests],
                         ["1", "1", "3", "3", "2", "2"])

    def test_image_metadata_replayed_exactly(self):
        self.create(snapshot=True)
        self.assertEqual(self.drain((503, {})), 1)
        time.sleep(.02)
        self.assertEqual(self.drain((200, ACK)), 0)
        self.assertEqual(self.http.requests[0], self.http.requests[1])
        self.assertEqual({k: self.http.requests[1][3][k] for k in SNAPSHOT}, SNAPSHOT)

    def test_corruption_quarantined_before_network_use(self):
        self.create("bad_hash", sha256="0" * 64)
        self.create("bad_headers", snapshot=True, headers=dict(SNAPSHOT, Authorization="unexpected"))
        self.create("bad_length", bytes=2)
        self.create("bad_key", device="../")
        self.assertEqual(self.drain(), 1)
        self.assertEqual(len(list(self.root.glob("*.quarantine"))), 4)
        self.assertEqual(self.http.requests, [])

    def test_bad_reply_never_cleans_video(self):
        self.create()
        self.assertEqual(self.drain((201, {"status": "ready"})), 1)
        self.assertTrue((self.root / "item.ready/payload.mp4").exists())

    def test_after_ack_recovery_only_cleans_acked(self):
        self.create().rename(self.root / "item.acked")
        (self.root / "open.part").mkdir()
        self.assertEqual(self.drain(), 0)
        self.assertEqual(list(self.root.iterdir()), [self.root / "open.part"])
        self.assertEqual(self.http.requests, [])

    def test_old_partial_requires_writer_lock_before_quarantine(self):
        path = self.root / "open.part"
        path.mkdir()
        os.utime(path, (1, 1))
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            self.assertEqual(self.drain(), 0)
            self.assertTrue(path.exists())
        finally:
            os.close(fd)
        self.assertEqual(self.drain(), 1)
        self.assertTrue((self.root / "open.quarantine").is_dir())


if __name__ == "__main__":
    unittest.main()
