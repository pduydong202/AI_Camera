#!/usr/bin/env python3
"""Forward durable Firefly items. One process owns a spool across all camera sessions."""

import argparse
from concurrent.futures import FIRST_COMPLETED, ThreadPoolExecutor, wait
from dataclasses import dataclass
from email.utils import parsedate_to_datetime
import fcntl
import hashlib
import http.client
import json
import math
import os
from pathlib import Path
import random
import re
import signal
import threading
import time
from urllib.parse import urlsplit


IDENTITY = ("device", "camera", "session", "event")
KEY = re.compile(r"[A-Za-z0-9_-]{1,100}/[A-Za-z0-9_-]{1,100}/"
                 r"[A-Za-z0-9][A-Za-z0-9_.-]{0,99}/[1-9][0-9]{0,19}")
IMAGE_HEADERS = {"X-Snapshot-Class", "X-Snapshot-Confidence", "X-Snapshot-Laplacian",
                 "X-Snapshot-Frame-Pts-Ns", "X-Snapshot-Bbox"}
REID_HEADERS = {"X-ReID-Model", "X-ReID-Embedding"}
MAX_JSON = 16384


class Invalid(Exception):
    """Permanent, item-specific error. Retain the complete item for inspection."""


class Retry(Exception):
    def __init__(self, reason, delay=0, offline=False):
        super().__init__(reason)
        self.delay = delay
        self.offline = offline


def sync_dir(folder):
    fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def bind_destination(root, url):
    """Do not silently route existing camera data to another archive."""
    marker = root / ".destination"
    target = hashlib.sha256(url.rstrip("/").encode()).hexdigest()
    if marker.exists():
        if marker.is_symlink() or marker.read_text(encoding="ascii").strip() != target:
            raise ValueError("Spool destination changed. Verify the receiver and use a separate spool.")
        return
    temp = root / ".destination.tmp"
    with open(temp, "w", encoding="ascii", opener=lambda p, f: os.open(p, f | os.O_NOFOLLOW, 0o600)) as out:
        out.write(target)
        out.flush()
        os.fsync(out.fileno())
    temp.replace(marker)
    sync_dir(root)


def load(path):
    if path.is_symlink():
        raise Invalid("invalid_path")
    with path.open("rb") as src:
        raw = src.read(MAX_JSON + 1)
    try:
        obj = json.loads(raw)
    except (ValueError, RecursionError):
        raise Invalid("invalid_json") from None
    if len(raw) > MAX_JSON or not isinstance(obj, dict):
        raise Invalid("invalid_json")
    return obj


def save_retry(folder, attempt, due):
    temp = folder / "retry.tmp"
    with open(temp, "w", encoding="ascii", opener=lambda p, flags: os.open(p, flags | os.O_NOFOLLOW, 0o600)) as out:
        json.dump({"attempt": attempt, "due": due}, out)
        out.flush()
        os.fsync(out.fileno())
    temp.replace(folder / "retry.json")
    sync_dir(folder)


def check_manifest(folder):
    item = load(folder / "manifest.json")
    if not all(isinstance(item.get(k), str) for k in IDENTITY) or not KEY.fullmatch(
            "/".join(item[k] for k in IDENTITY)):
        raise Invalid("invalid_key")
    if (item.get("version") != 1 or type(item.get("bytes")) is not int or item["bytes"] <= 0
            or not isinstance(item.get("sha256"), str) or not re.fullmatch("[a-f0-9]{64}", item["sha256"])):
        raise Invalid("invalid_manifest")
    captured = item.get("captured_utc")
    if captured is not None and (not isinstance(captured, str) or not re.fullmatch("[0-9:.+TZ-]{1,64}", captured)):
        raise Invalid("invalid_time")
    headers = item.get("headers")
    if not isinstance(headers, dict):
        raise Invalid("invalid_headers")
    if item.get("kind") == "video" and item.get("object_id") == 0 and not headers:
        return item
    if (item.get("kind") != "snapshot" or item.get("object_id") != 1
            or set(headers) not in (IMAGE_HEADERS, IMAGE_HEADERS | REID_HEADERS)
            or any(not isinstance(val, str) or not re.fullmatch("[!-~]{1,4096}", val)
                   for val in headers.values())):
        raise Invalid("invalid_snapshot")
    return item


def log(item, status, reason, extra=""):
    fields = " ".join(f"{k}={item.get(k, '-')}" for k in
                      ("camera", "session", "event", "kind", "object_id", "bytes"))
    print(f"[L4] {fields} status={status} reason={reason} device={item.get('device', '-')} {extra}",
          flush=True)


def retry_after(value):
    if not value:
        return 0
    try:
        if value.isdigit():
            return int(value)
        return max(0, parsedate_to_datetime(value).timestamp() - time.time())
    except (ValueError, TypeError, OverflowError):
        return 0


class Destination:
    def __init__(self, url, token, args):
        self.url = urlsplit(url)
        if (self.url.scheme not in ("http", "https") or not self.url.hostname or
                self.url.username is not None or self.url.query or self.url.fragment or
                self.url.port == 0 or
                not token or not token.isascii() or "\r" in token or "\n" in token):
            raise ValueError("invalid destination settings")
        self.token, self.timeout = token, args.timeout
        self.rate = args.limit_mbps * 1_000_000 / 8
        self.next_send = 0
        self.lock = threading.Lock()

    def chunks(self, src):
        # Reserve transmission time on one clock for all concurrent workers.
        while chunk := src.read(min(65536, max(1, int(self.rate / 20)))):
            with self.lock:
                now = time.monotonic()
                start = max(now, self.next_send)
                self.next_send = start + len(chunk) / self.rate
            if start > now:
                time.sleep(start - now)
            yield chunk

    def request(self, item, src=None):
        cls = http.client.HTTPSConnection if self.url.scheme == "https" else http.client.HTTPConnection
        conn = cls(self.url.hostname, self.url.port, timeout=self.timeout)
        video = item["kind"] == "video"
        key = "/".join(item[k] for k in IDENTITY)
        path = self.url.path.rstrip("/") + "/v1/events/" + key + (".mp4" if video else ".jpg")
        headers = {"Authorization": "Bearer " + self.token, "Connection": "close"}
        try:
            if src is None:
                conn.request("GET", path + "/receipt", headers=headers)
            else:
                headers.update(item["headers"])
                headers["Content-Length"] = str(item["bytes"])
                headers["Content-Type"] = "video/mp4" if video else "image/jpeg"
                if item.get("captured_utc"):
                    headers["X-Captured-Utc"] = item["captured_utc"]
                try:
                    conn.request("PUT", path, body=self.chunks(src), headers=headers)
                except (BrokenPipeError, ConnectionResetError):
                    # An early rejection can close the write side before the body is sent.
                    # Retrieve its HTTP status if it has already arrived.
                    pass
            response = conn.getresponse()
            code = response.status
            delay = retry_after(response.getheader("Retry-After"))
            raw = response.read(MAX_JSON + 1)
        except (OSError, http.client.HTTPException) as exc:
            raise Retry("transport_" + type(exc).__name__, offline=True) from None
        finally:
            conn.close()
        if code in (401, 403):
            raise Retry(f"http_{code}", max(60, delay), offline=True)
        if code == 429 or code >= 500:
            raise Retry(f"http_{code}", delay, offline=True)
        if src is not None and code in (400, 413, 415, 422):
            raise Invalid(f"http_{code}")
        if src is not None and code == 409:
            if not video:
                raise Invalid("snapshot_conflict")
            return self.request(item)
        if code not in (200, 201, 404, 409):
            raise Retry(f"http_{code}", delay)
        try:
            data = json.loads(raw)
        except (ValueError, RecursionError):
            raise Retry("invalid_reply") from None
        if not isinstance(data, dict) or len(raw) > MAX_JSON:
            raise Retry("invalid_reply")
        if src is None:
            if code == 404 and data.get("error") == "event_missing":
                return False
            if code == 409 and data.get("error") == "event_corrupt":
                raise Invalid("receiver_corrupt")
            if code != 200 or data.get("version") != 1:
                raise Retry("receipt_unavailable")
            if any(item[k] != data.get(k) for k in IDENTITY):
                raise Invalid("receipt_key_mismatch")
        elif code != 201 and (video or code != 200):
            raise Retry(f"http_{code}")
        prefix = "upload_" if src is None else ""
        size, digest = data.get(prefix + "bytes"), data.get(prefix + "sha256")
        if data.get("status") != "ready" or type(size) is not int or not isinstance(digest, str):
            raise Retry("incomplete_ack")
        if size != item["bytes"] or digest != item["sha256"]:
            raise Invalid("ack_mismatch")
        return True


def clean(folder):
    # Only directories atomically renamed after a validated server ACK are disposable.
    sync_dir(folder.parent)
    for name in ("payload.mp4", "payload.jpg", "retry.tmp", "retry.json", "manifest.json"):
        (folder / name).unlink(missing_ok=True)
    folder.rmdir()
    sync_dir(folder.parent)


@dataclass
class Job:
    path: Path
    camera: str
    age_key: float
    size: int = 0
    attempt: int = 0
    due: float = 0
    probe: bool = False

    @classmethod
    def discover(cls, path, now, retry_max):
        try:
            item = check_manifest(path)
            job = cls(path, item["camera"], (path / "manifest.json").stat().st_mtime, item["bytes"])
            if (path / "retry.json").exists():
                job.probe = True
                state = load(path / "retry.json")
                job.attempt = min(1000, max(0, int(state["attempt"])))
                job.due = min(now + retry_max, float(state["due"]))
            return job
        except (Invalid, KeyError, TypeError, ValueError, OverflowError, FileNotFoundError):
            # Re-validate in worker. Never trust a damaged retry file to imply delivery.
            return cls(path, "", now, probe=True)

    def transfer(self, dest, item):
        video = item["kind"] == "video"
        path = self.path / ("payload.mp4" if video else "payload.jpg")
        if path.is_symlink() or not path.is_file() or path.stat().st_size != item["bytes"]:
            raise Invalid("size_mismatch")
        with path.open("rb") as src:
            sha = hashlib.sha256()
            while block := src.read(128 * 1024):
                sha.update(block)
            if sha.hexdigest() != item["sha256"]:
                raise Invalid("payload_corrupt")
            src.seek(0)
            if video and self.probe and dest.request(item):
                return "receipt"
            # Crash after the last request byte but before an ACK must lead to a GET on restart.
            if video and not self.probe:
                save_retry(self.path, self.attempt, 0)
                self.probe = True
            if not dest.request(item, src):
                raise Retry("receipt_missing")
            return "confirmed"

    def run(self, dest, args):
        item = {}
        try:
            try:
                item = check_manifest(self.path)
            except FileNotFoundError:
                raise Invalid("missing_manifest") from None
            reason = self.transfer(dest, item)
        except Invalid as exc:
            self.path.rename(self.path.with_suffix(".quarantine"))
            sync_dir(self.path.parent)
            log(item, "quarantine", str(exc))
            return 0
        except Retry as exc:
            self.attempt += 1
            wait_sec = min(args.retry_max, args.retry_initial * 2**min(self.attempt - 1, 24))
            delay = max(wait_sec * random.uniform(.85, 1), min(exc.delay, 86400))
            self.due = time.time() + delay
            save_retry(self.path, self.attempt, self.due)
            log(item, "retry", str(exc), f"attempt={self.attempt} next_sec={delay:.2f}")
            return self.due if exc.offline else 0
        done = self.path.with_suffix(".acked")
        self.path.rename(done)
        sync_dir(self.path.parent)
        log(item, "ready", reason, f"sha256={item['sha256']}")
        clean(done)
        return 0


def stale_partial(folder, now):
    if now - folder.stat().st_mtime <= 60:
        return
    fd = os.open(folder, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return
        if now - os.fstat(fd).st_mtime > 60 and os.path.samestat(os.fstat(fd), folder.stat()):
            folder.rename(folder.with_suffix(".quarantine"))
            sync_dir(folder.parent)
            log({}, "quarantine", "orphan_partial")
    finally:
        os.close(fd)


class Forwarder:
    def __init__(self, args, dest):
        self.args, self.dest = args, dest
        self.jobs = {}
        self.active = {}
        self.paused_until = 0
        self.stop = threading.Event()
        self.last_camera = ""
        self.newest_next = set()
        self.quarantined = 0
        self.scan_errors = 0

    def scan(self):
        now = time.time()
        quarantined = 0
        errors = 0
        with os.scandir(self.args.root) as entries:
            for entry in entries:
                path = Path(entry.path)
                try:
                    if not entry.is_dir(follow_symlinks=False):
                        continue
                    if path.suffix == ".ready" and path not in self.jobs:
                        self.jobs[path] = Job.discover(path, now, self.args.retry_max)
                    elif path.suffix == ".part":
                        stale_partial(path, now)
                    elif path.suffix == ".acked" and path.with_suffix(".ready") not in self.jobs:
                        clean(path)
                    elif path.suffix == ".quarantine":
                        quarantined += 1
                except FileNotFoundError:
                    # A writer may finish publishing while this directory is being scanned.
                    continue
                except OSError as exc:
                    # Keep other cameras moving even when one entry cannot be read or cleaned.
                    errors += 1
                    if self.scan_errors == 0 and errors == 1:
                        log({}, "retry", f"scan_storage_{exc.errno}")
        self.scan_errors = errors
        self.quarantined = quarantined

    def schedule(self, pool, attempted):
        now = time.time()
        if not self.args.once and now < self.paused_until:
            return
        busy = {task.path for task in self.active.values()}
        due = [job for path, job in self.jobs.items()
               if path not in busy and path not in attempted and job.due <= now]
        while due and len(self.active) < self.args.concurrency and not self.stop.is_set():
            # Alternate within each camera. A single global toggle can starve
            # old items forever when there is an even number of busy cameras.
            cameras = sorted({j.camera for j in due})
            self.last_camera = next((c for c in cameras if c > self.last_camera), cameras[0])
            choose = max if self.last_camera in self.newest_next else min
            job = choose((j for j in due if j.camera == self.last_camera), key=lambda j: j.age_key)
            self.newest_next.symmetric_difference_update({self.last_camera})
            due.remove(job)
            if self.args.once:
                attempted.add(job.path)
            self.active[pool.submit(job.run, self.dest, self.args)] = job

    def run(self):
        attempted = set()
        next_scan = next_summary = 0
        with ThreadPoolExecutor(max_workers=self.args.concurrency) as pool:
            while not self.stop.is_set() or self.active:
                if not self.stop.is_set():
                    if time.monotonic() >= next_scan:
                        self.scan()
                        next_scan = math.inf if self.args.once else time.monotonic() + 1
                    self.schedule(pool, attempted)
                    if not self.args.once and time.monotonic() >= next_summary:
                        self.report()
                        next_summary = time.monotonic() + 30
                if not self.active:
                    if self.args.once:
                        break
                    self.stop.wait(.5)
                    continue
                finished, _ = wait(self.active, timeout=.5, return_when=FIRST_COMPLETED)
                for task in finished:
                    job = self.active.pop(task)
                    try:
                        pause = task.result()
                        self.paused_until = max(self.paused_until, pause)
                    except OSError as exc:
                        log({}, "retry", f"storage_{exc.errno}")
                        job.due = time.time() + max(2, self.args.retry_initial)
                    if not job.path.exists():
                        self.jobs.pop(job.path)
        self.scan()
        self.report()
        return int(self.args.once and bool(self.jobs or self.quarantined or self.scan_errors))

    def report(self):
        oldest = min((j.age_key for j in self.jobs.values()), default=time.time())
        pending_bytes = sum(j.size for j in self.jobs.values())
        disk = os.statvfs(self.args.root)
        free = disk.f_bavail * disk.f_frsize
        used = 0
        for entry in self.args.root.iterdir():
            if entry.suffix not in (".ready", ".part", ".quarantine", ".acked") or entry.is_symlink():
                continue
            used += 8192
            for name in ("payload.mp4", "payload.jpg"):
                try:
                    used += (entry / name).lstat().st_size
                except FileNotFoundError:
                    pass
                except OSError:
                    self.scan_errors += 1
        pct = used * 100 / (getattr(self.args, "quota_mib", 8192) * 1048576)
        low_space = free <= getattr(self.args, "min_free_mib", 0) * 1048576
        alert = "critical" if pct >= 90 or low_space else "warning" if (
            pct >= 70 or self.quarantined or self.scan_errors) else "ok"
        print(f"[L4 SUMMARY] pending={len(self.jobs)} in_flight={len(self.active)} scan_errors={self.scan_errors}"
              f" quarantine={self.quarantined} pending_bytes={pending_bytes}"
              f" used_pct={pct:.2f} free_mib={free // 1048576} alert={alert}"
              f" oldest_sec={max(0, int(time.time() - oldest))}", flush=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, required=True)
    parser.add_argument("--concurrency", type=int, default=2)
    parser.add_argument("--limit-mbps", type=float, default=20)
    parser.add_argument("--quota-mib", type=int, default=8192)
    parser.add_argument("--min-free-mib", type=int, default=0)
    parser.add_argument("--retry-initial", type=float, default=2)
    parser.add_argument("--retry-max", type=float, default=300)
    parser.add_argument("--timeout", type=float, default=15)
    parser.add_argument("--once", action="store_true", help="attempt due items once and return 1 if undelivered")
    args = parser.parse_args(argv)
    if not args.root.is_absolute() or not args.root.is_dir() or args.root.is_symlink():
        parser.error("--root must be an existing absolute spool directory")
    if not (args.quota_mib > 0 and args.min_free_mib >= 0 and
            1 <= args.concurrency <= 16 and .1 <= args.limit_mbps <= 100000
            and 0 < args.retry_initial <= args.retry_max <= 86400 and 0 < args.timeout <= 3600):
        parser.error("invalid concurrency, bandwidth, retry or timeout")
    try:
        dest = Destination(os.environ["VIDEO_SERVER_URL"], os.environ["VIDEO_SERVER_TOKEN"], args)
    except (ValueError, KeyError):
        parser.error("configure VIDEO_SERVER_URL and VIDEO_SERVER_TOKEN")
    with open(args.root / ".forwarder.lock", "a", opener=lambda p, f: os.open(p, f | os.O_NOFOLLOW, 0o600)) as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            parser.error("spool already owned by another forwarder")
        try:
            bind_destination(args.root, os.environ["VIDEO_SERVER_URL"])
        except ValueError as exc:
            parser.error(str(exc))
        forwarder = Forwarder(args, dest)
        for sig in (signal.SIGTERM, signal.SIGINT):
            signal.signal(sig, lambda *_: forwarder.stop.set())
        return forwarder.run()


if __name__ == "__main__":
    raise SystemExit(main())
