"""Validate snapshot embeddings and search the received event archive."""

import base64
import binascii
import json
import math
import re
import struct
import threading


MAX_SNAPSHOT_METADATA_BYTES = 4096
MAX_EMBEDDING_HEADER = 4 * ((512 * 4 + 2) // 3)
MODEL_ID = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,63}")
CLASS_NAME = re.compile(r"[a-z][a-z0-9_-]{0,31}")
IDENTITY_FIELDS = ("device", "camera", "session", "event")
STALE_REBUILD_THRESHOLD = 8


def decode_embedding(model, encoded):
    if not isinstance(model, str) or not MODEL_ID.fullmatch(model):
        raise ValueError("invalid Re-ID model identifier")
    if not isinstance(encoded, str) or not 0 < len(encoded) <= MAX_EMBEDDING_HEADER:
        raise ValueError("invalid Re-ID embedding size")
    try:
        payload = base64.b64decode(encoded, validate=True)
    except (binascii.Error, ValueError) as exc:
        raise ValueError("invalid Re-ID embedding encoding") from exc
    if len(payload) % 4 or not 16 <= len(payload) // 4 <= 512:
        raise ValueError("invalid Re-ID embedding dimensions")
    if base64.b64encode(payload).decode("ascii") != encoded:
        raise ValueError("invalid Re-ID embedding encoding")
    vector = struct.unpack(f"<{len(payload) // 4}f", payload)
    if not all(math.isfinite(value) for value in vector):
        raise ValueError("Re-ID embedding values must be finite")
    length = math.sqrt(math.fsum(value * value for value in vector))
    if not 0.99 <= length <= 1.01:
        raise ValueError("Re-ID embedding must have unit L2 norm")
    return vector


class ArchiveIndex:
    """Rebuild HNSW from published snapshots and index new uploads as they arrive."""

    def __init__(self, root, event_key):
        try:
            import numpy
            from faiss import IndexHNSWFlat, METRIC_INNER_PRODUCT, normalize_L2
        except ImportError as exc:
            raise RuntimeError("install faiss-cpu to enable Re-ID search") from exc
        self.np = numpy
        self.index_factory, self.metric = IndexHNSWFlat, METRIC_INNER_PRODUCT
        self.normalize = normalize_L2
        self.root = root / "_snapshots"
        self.event_key = event_key
        self.lock = threading.Lock()
        self.pending_lock = threading.Lock()
        self.pending = {}
        self.rebuild_pending = False
        self.groups = None

    def _record(self, path, key):
        with path.open("rb") as stream:
            raw = stream.read(MAX_SNAPSHOT_METADATA_BYTES + 1)
        if len(raw) > MAX_SNAPSHOT_METADATA_BYTES:
            raise ValueError("snapshot metadata exceeds size limit")
        record = json.loads(raw)
        if tuple(record[field] for field in IDENTITY_FIELDS) != key or record["status"] != "ready":
            raise ValueError("snapshot metadata does not match its event")
        if "reid" not in record or not path.with_name("snapshot.jpg").is_file():
            return None
        label, model, received_utc = record["class"], record["reid"]["model"], record["received_utc"]
        if not CLASS_NAME.fullmatch(label):
            raise ValueError("invalid class in snapshot metadata")
        if not isinstance(received_utc, str) or not 0 < len(received_utc) <= 64:
            raise ValueError("invalid receipt time in snapshot metadata")
        vector = decode_embedding(model, record["reid"]["embedding"])
        row = self.np.array([vector], dtype="float32")
        self.normalize(row)
        return (model, label, len(vector)), row, received_utc

    def _add(self, key, record):
        group, row, received_utc = record
        # Search each matching camera's graph so a large same-camera archive
        # cannot fill the approximate result set before cross-camera filtering.
        cameras = self.groups.setdefault(group, {})
        camera = key[:2]
        if camera not in cameras:
            graph = self.index_factory(group[2], 32, self.metric)
            graph.hnsw.efConstruction = 80
            graph.hnsw.efSearch = 64
            cameras[camera] = (graph, [])
        graph, events = cameras[camera]
        graph.add(row)
        events.append((key, received_utc))
        self.keys.add(key)

    def _rebuild(self):
        self.groups, self.keys = {}, set()
        for path in sorted(self.root.glob("*/*/*/*/snapshot.json")):
            key = path.relative_to(self.root).parts[:-1]
            if not self.event_key.fullmatch("/".join(key)):
                continue
            try:
                record = self._record(path, key)
            except (OSError, ValueError, TypeError, KeyError):
                # Partial and damaged entries remain outside the index.
                continue
            if record is not None:
                self._add(key, record)

    def notify_snapshot(self, key, created):
        # Avoid delaying the uploader's ACK while a search is rebuilding or
        # querying HNSW. A quiet receiver has no index work until first search.
        with self.pending_lock:
            if self.groups is not None and not self.rebuild_pending:
                self.pending[key] = created or self.pending.get(key, False)
                if len(self.pending) > 4096:
                    self.pending.clear()
                    self.rebuild_pending = True

    def _refresh(self, query_key):
        with self.pending_lock:
            pending, self.pending = self.pending, {}
            rebuild, self.rebuild_pending = self.rebuild_pending, False
        # A deleted event folder can be recreated. HNSW cannot remove the
        # stale row in place, so rebuild from published metadata in that case.
        if (self.groups is None or rebuild or any(created and key in self.keys
                                                  for key, created in pending.items())):
            self._rebuild()
            return
        for key in set(pending) | {query_key}:
            if key in self.keys:
                continue
            try:
                record = self._record(self.root.joinpath(*key, "snapshot.json"), key)
            except (OSError, ValueError, TypeError, KeyError):
                continue
            if record is not None:
                self._add(key, record)

    def search(self, key, top_k, cross_camera, min_similarity):
        with self.lock:
            try:
                record = self._record(self.root.joinpath(*key, "snapshot.json"), key)
            except (OSError, ValueError, TypeError, KeyError):
                return None
            if record is None:
                return None
            try:
                self._refresh(key)
            except (OSError, RuntimeError, MemoryError):
                self.groups = None
                raise

            group, query, _ = record
            matches = []
            stale = 0
            for camera, (graph, events) in self.groups.get(group, {}).items():
                if cross_camera and camera == key[:2]:
                    continue
                # Overfetch so a few archived/deleted rows and the query itself
                # do not consume the requested result set.
                scores, indices = graph.search(query, min(len(events), max(2 * top_k, 64)))
                for score, index in zip(scores[0], indices[0]):
                    if index < 0:
                        continue
                    candidate, received_utc = events[index]
                    similarity = max(-1.0, min(1.0, float(score)))
                    if candidate == key or similarity < min_similarity:
                        continue
                    directory = self.root.joinpath(*candidate)
                    if not (directory / "snapshot.json").is_file() or not (directory / "snapshot.jpg").is_file():
                        stale += 1
                        continue
                    matches.append((similarity, candidate, received_utc))
            # Coalesce deletions. The next search refreshes the graph once,
            # without making the upload path scan the archive.
            if stale >= STALE_REBUILD_THRESHOLD:
                with self.pending_lock:
                    self.rebuild_pending = True
            matches.sort(key=lambda item: (-item[0], item[1]))
            results = [dict(zip(IDENTITY_FIELDS, candidate), received_utc=received_utc,
                            similarity=similarity) for similarity, candidate, received_utc in matches[:top_k]]
            return {"model": group[0], "class": group[1], "results": results}
