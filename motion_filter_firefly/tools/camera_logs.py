"""Drain the launcher's camera FIFOs and publish the number of fresh frame pulses."""
import os
from pathlib import Path
import selectors
import sys
import time


SEGMENT_BYTES = 4 * 1024 * 1024
SEGMENT_COUNT = 4
READ_BYTES = 64 * 1024
PERIODIC = (b"[PERF]", b"[STAT]", b"[BANDWIDTH]", b"[PTS]", b"[PTS_SAMPLE]", b"[STAGE]")
PULSE = b"[FRAME_HEARTBEAT] monotonic_ms="


class CameraLog:
    def __init__(self, path):
        self.path = path
        self.file = None
        self.partial = b""
        self.last_frame = float("-inf")
        self.retry_at = 0.0
        self.lost = 0

    def close(self):
        if self.file is not None:
            self.file.close()
            self.file = None

    def rotate(self):
        self.close()
        for index in range(SEGMENT_COUNT - 1, 0, -1):
            source = self.path if index == 1 else Path(f"{self.path}.{index - 1}")
            try:
                source.replace(f"{self.path}.{index}")
            except FileNotFoundError:
                pass

    def record(self, line, low_space):
        if line.startswith(PULSE):
            try:
                self.last_frame = int(line[len(PULSE):]) / 1000
            except ValueError:
                pass
            return
        if line.startswith((b"[WATCH] start ", b"[WATCH] stop ", b"[WATCH] reaped ")):
            self.last_frame = float("-inf")
        if low_space and line.startswith(PERIODIC):
            return
        now = time.monotonic()
        if now < self.retry_at:
            self.lost += 1
            return
        try:
            if self.file is None:
                self.file = self.path.open("ab", buffering=0)
            if self.file.tell() + len(line) > SEGMENT_BYTES:
                self.rotate()
                self.file = self.path.open("ab", buffering=0)
            if self.file.write(line) != len(line):
                raise OSError("short camera log write")
            if self.lost:
                print(f"[LOG] {self.path.name} resumed, dropped {self.lost} records", file=sys.stderr)
                self.lost = 0
        except OSError as error:
            if not self.lost:
                print(f"[LOG] {self.path.name} write failed: {error}", file=sys.stderr)
            self.close()
            self.lost += 1
            self.retry_at = now + 5

    def drain(self, data, low_space):
        # A third-party diagnostic may have no line ending. Bound pending memory
        # and preserve its bytes without splitting ordinary log records.
        lines = (self.partial + data).split(b"\n")
        self.partial = lines.pop()
        for line in lines:
            self.record(line + b"\n", low_space)
        if len(self.partial) >= READ_BYTES or (not data and self.partial):
            self.record(self.partial, low_space)
            self.partial = b""


def main(log_dir, runtime, stall_seconds, ids):
    cameras = []
    stopped_file = runtime / "stopped"
    low_space_file = log_dir / ".low_space"
    with selectors.DefaultSelector() as poll:
        for camera_id in ids:
            camera = CameraLog(log_dir / "cameras" / f"{camera_id}.log")
            camera.record(b"", low_space=False)
            fd = os.open(runtime / f"{camera_id}.fifo", os.O_RDONLY | os.O_NONBLOCK)
            poll.register(fd, selectors.EVENT_READ, camera)
            cameras.append(camera)
        last_count = None
        next_check = 0.0
        low_space = False
        while poll.get_map():
            now = time.monotonic()
            if now >= next_check:
                low_space = low_space_file.exists()
                next_check = now + 0.25
            stopping = stopped_file.exists()
            ready = poll.select(0 if stopping else 0.25)
            if stopping and not ready:
                break
            for key, _ in ready:
                data = os.read(key.fd, READ_BYTES)
                key.data.drain(data, low_space)
                if not data:
                    poll.unregister(key.fd)
                    os.close(key.fd)
                    key.data.last_frame = float("-inf")
                    key.data.close()
            now = time.monotonic()
            count = sum(0 <= now - camera.last_frame < stall_seconds for camera in cameras)
            if count != last_count:
                temporary = runtime / "count.tmp"
                temporary.write_text(f"{count}\n", encoding="ascii")
                temporary.replace(runtime / "count")
                last_count = count


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]), float(sys.argv[3]), sys.argv[4:])
