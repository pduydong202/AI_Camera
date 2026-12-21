"""Integration harness: production C++ writer -> real HTTP -> receiver -> full decode."""
import argparse
import json
import sys
from pathlib import Path
import re
import subprocess
import shutil
import tempfile
import threading
import time
from unittest import mock

from server import Handler, Receiver, Rejected
from recheck_failed import verify_sample


def check_deliveries(log, mode):
    records = {}
    for event, status, reason in re.findall(
        r"^\[DELIVERY\] camera=cam01 session=test_session\.001 event=(\d+) "
        r"status=(\S+) reason=(\S+)$", log, re.MULTILINE
    ):
        records.setdefault(int(event), []).append((status, reason))
    ready = ("ready", "receiver_201")
    rejected = ("failed", "http_rejected")
    overflow = ("failed", "writer_queue_bytes")
    expected = {
        "remux_reject": {1: rejected}, "recheck": {1: rejected},
        "recovery": {1: rejected, 2: ready}, "budget": {1: overflow, 2: ready},
        "backlog": {1: ("failed", "backlog_discarded"), 2: overflow, 3: ready},
        "no_keyframe": {1: ("failed", "no_keyframe"), 2: ready},
        "abort": {1: ("failed", "session_abort")},
        "ack_lost": {1: ("unconfirmed", "receiver_ack_missing")},
        "conflict": {1: ("unconfirmed", "receiver_conflict")},
        "ack_race": {1: ready, 2: overflow},
    }
    if mode == "reject":
        # An early 401 may race the sender writing request data. Some runs
        # observe a disconnect or mux error before curl receives the status.
        assert set(records) == {1} and len(records[1]) == 2, records
        assert records[1][0] == ("pending", "detected") and records[1][1][0] == "failed", records
        assert records[1][1][1] in ("http_rejected", "muxer", "upload", "http_transfer"), records
    elif mode == "stall":
        assert set(records) == {1} and len(records[1]) == 2, records
        assert records[1][0] == ("pending", "detected") and records[1][1][0] in ("failed", "unconfirmed"), records
    else:
        assert records == {event: [("pending", "detected"), outcome]
                           for event, outcome in expected.get(mode, {1: ready}).items()}, records


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("binary")
    parser.add_argument("fixture")
    parser.add_argument("--keep-failed", type=Path)
    parser.add_argument("--fixture", dest="fixture_override", type=Path, help="override the 80-frame 20-fps test fixture")
    cases = ("good", "unicode", "event", "late_approval", "jitter", "tiny", "reject", "remux_reject", "recovery", "budget", "stall",
             "recheck", "no_keyframe", "backlog", "abort", "ack_lost", "conflict", "ack_race")
    parser.add_argument("--case", choices=cases, action="append", help="run selected integration case(s)")
    args = parser.parse_args()
    binary, fixture = str(Path(args.binary).resolve()), Path(args.fixture).resolve()
    if args.fixture_override:
        fixture = args.fixture_override.resolve()
    for mode in args.case or cases:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            remote = root / ('máy nhận "café"' if mode == "unicode" else "remote")
            server = Receiver(("127.0.0.1", 0), remote, "test-secret")
            patcher = None
            if mode == "recheck":
                server.keep_failed_count = 1
                patcher = mock.patch("server.finalize_mp4", side_effect=Rejected(422, "retain raw upload for offline regression"))
                patcher.start()

            class FaultHandler(Handler):
                def do_PUT(self):
                    if mode == "recovery" and self.path.endswith("/1.mp4"):
                        with tempfile.TemporaryFile() as body:
                            self.copy_body(body)
                        self.reply(503, {"error": "injected outage token=test-secret"})
                    elif mode == "remux_reject":
                        with tempfile.TemporaryFile() as body:
                            self.copy_body(body)
                        self.reply(422, {"error": "fragmented MP4 remux failed",
                                         "detail": "exit=1 stderr=injected not-negotiated"})
                    elif mode == "stall":
                        time.sleep(5)
                        self.close_connection = True
                    elif mode == "conflict":
                        with tempfile.TemporaryFile() as body:
                            self.copy_body(body)
                        self.reply(409, {"error": "event already exists or is uploading"})
                    else:
                        super().do_PUT()

                def reply(self, status, payload):
                    if status == 201 and mode == "ack_lost":
                        self.close_connection = True
                        return
                    if status == 201 and mode == "ack_race":
                        (root / "ack-wait").touch()
                        deadline = time.monotonic() + 3
                        while not (root / "release-ack").exists() and time.monotonic() < deadline:
                            time.sleep(0.01)
                    super().reply(status, payload)

            server.RequestHandlerClass = FaultHandler
            worker = threading.Thread(target=server.serve_forever, daemon=True)
            worker.start()
            try:
                sender_mode = {"unicode": "good", "remux_reject": "reject", "recheck": "reject"}.get(mode, mode)
                command = [binary, str(fixture), str(root / "local"),
                           f"http://127.0.0.1:{server.server_port}",
                           "wrong-token" if mode == "reject" else "test-secret",
                           sender_mode]
                result = subprocess.run(command, capture_output=True, text=True, timeout=20)
                print(result.stdout, end="", flush=True)
                print(result.stderr, end="", file=sys.stderr, flush=True)
                result.check_returncode()
                check_deliveries(result.stdout, mode)
                if mode in ("remux_reject", "recovery"):
                    expected = {"remux_reject": "422", "recovery": "503"}[mode]
                    assert "HTTP " + expected in result.stderr, "missing HTTP status diagnostic"
                if mode in ("reject", "remux_reject", "recovery"):
                    assert "test-secret" not in result.stderr, "receiver response leaked token"
                if mode == "remux_reject":
                    assert "injected not-negotiated" in result.stderr, "missing receiver diagnostic"
                if mode == "abort":
                    deadline = time.monotonic() + 2
                    while True:
                        with server.connection_lock:
                            active = server.connection_count
                        if not active:
                            break
                        assert time.monotonic() < deadline, "receiver did not clean up cancelled upload"
                        time.sleep(0.01)
                clips = list(remote.rglob("clip.mp4"))
                assert len(clips) == (0 if mode in ("reject", "remux_reject", "stall", "recheck", "abort", "conflict") else 1), (mode, clips)
                if mode == "recheck":
                    patcher.stop()
                    patcher = None
                    samples = list((remote / "_failed").glob("*/upload.mp4.part"))
                    assert len(samples) == 1
                    report = verify_sample(samples[0], root / "offline")
                    assert report["packets"] == 80
                    assert samples[0].exists(), "offline verification modified original sample"
                    clips.append(root / "offline/clip.mp4")
                for clip in clips:
                    if mode == "jitter":
                        metadata = json.loads(clip.with_name("event.json").read_text())
                        assert metadata["probe"]["fragment_defaults"]["duration_defaults_restored"] > 0
                        assert metadata["probe"]["timing"]["unique_pts"]
                    subprocess.run(["ffmpeg", "-v", "error", "-xerror", "-i", str(clip),
                                    "-vsync", "0", "-enc_time_base", "-1", "-f", "null", "-"], check=True, timeout=15)
                    subprocess.run([binary, "--verify-event" if mode == "event" else "--verify-jitter" if mode == "jitter" else "--verify-tiny" if mode == "tiny" else "--verify",
                                    str(fixture), str(clip)], check=True, timeout=10)
                if mode != "recheck":
                    assert not list(remote.rglob("*.part")), "incomplete upload published"
            except BaseException:
                if args.keep_failed:
                    shutil.copytree(root, args.keep_failed / mode, dirs_exist_ok=True)
                raise
            finally:
                if patcher is not None:
                    patcher.stop()
                server.shutdown()
                server.server_close()
                worker.join()
            print(f"PASS: sender/receiver {mode}, full decode and compressed packet parity", flush=True)


if __name__ == "__main__":
    main()
