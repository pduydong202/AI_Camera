import base64
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
from importlib.util import find_spec
import http.client
import json
from pathlib import Path
import struct
import tempfile
import threading
import unittest
from unittest.mock import patch

from server import Receiver
from reid import STALE_REBUILD_THRESHOLD
from test_receiver import JPEG, SNAPSHOT_HEADERS, TOKEN


def embedding(first=1.0, second=0.0, dims=512):
    return base64.b64encode(struct.pack(f"<{dims}f", first, second, *([0.0] * (dims - 2)))).decode()


def identity(camera="cam01", event="1"):
    return {"device": "firefly01", "camera": camera, "session": "20261027T010101.123456Z_pid1", "event": event}


class ReIdReceiverTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.server = None
        self.addCleanup(self.stop_receiver)
        validator = patch("server.validate_snapshot", autospec=True)
        validator.start()
        self.addCleanup(validator.stop)

    def start_receiver(self, enabled=False):
        self.stop_receiver()
        self.server = Receiver(("127.0.0.1", 0), self.root, TOKEN, timeout=2, reid_search=enabled)
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def stop_receiver(self):
        if self.server is not None:
            self.server.shutdown()
            self.server.server_close()
            self.thread.join()
            self.server = None

    def request(self, method, path, data, headers):
        with closing(http.client.HTTPConnection("127.0.0.1", self.server.server_port, timeout=10)) as connection:
            connection.request(method, path, data, headers)
            response = connection.getresponse()
            return response.status, json.loads(response.read())

    def put(self, key, model="osnet_x0_25-v1", encoded=None, label="person", headers=None):
        request = {**SNAPSHOT_HEADERS, "Authorization": "Bearer " + TOKEN, "X-Snapshot-Class": label}
        if model is not None:
            request["X-ReID-Model"] = model
            request["X-ReID-Embedding"] = embedding() if encoded is None else encoded
        request.update(headers or {})
        return self.request("PUT", "/v1/events/" + "/".join(key.values()) + ".jpg", JPEG, request)

    def search(self, key, token=TOKEN, **options):
        return self.request("POST", "/v1/reid/search", json.dumps({**key, **options}),
                            {"Content-Type": "application/json", "Authorization": "Bearer " + token})

    def test_stores_embedding_without_faiss_search_and_preserves_legacy(self):
        self.start_receiver()
        key = identity()
        self.assertEqual(self.put(key)[0], 201)
        self.assertEqual(self.put(key)[0], 200)
        self.assertEqual(self.put(key, encoded=embedding(0.0, 1.0))[0], 409)
        directory = self.root.joinpath("_snapshots", *key.values())
        metadata = json.loads((directory / "snapshot.json").read_bytes())
        self.assertEqual(metadata["reid"], {"model": "osnet_x0_25-v1", "embedding": embedding()})
        self.assertEqual((directory / "snapshot.jpg").read_bytes(), JPEG)
        self.assertEqual(self.put(identity(event="2"), model=None)[0], 201)
        self.assertNotIn("reid", json.loads((directory.parent / "2" / "snapshot.json").read_bytes()))
        self.assertEqual(self.search(key)[0], 503)
        self.assertEqual(self.search(key, token="wrong")[0], 401)

    def test_rejects_invalid_embedding_pairs_and_values(self):
        self.start_receiver()
        key = identity()
        invalid_headers = [
            {"X-ReID-Model": "../osnet"},
            {"X-ReID-Model": "a" * 65, "X-ReID-Embedding": embedding()},
            {"X-ReID-Embedding": embedding()},
        ]
        for headers in invalid_headers:
            with self.subTest(headers=list(headers)):
                self.assertEqual(self.put(key, model=None, headers=headers)[0], 400)
        invalid_vectors = ["/bad !", embedding(dims=8), embedding(dims=513),
                           embedding(0.0, 0.0), embedding(float("nan")), embedding(2.0)]
        for vector in invalid_vectors:
            with self.subTest(vector_len=len(vector)):
                self.assertEqual(self.put(key, encoded=vector)[0], 400)
        self.assertFalse(any(self.root.rglob("snapshot.json")))

    @unittest.skipUnless(find_spec("faiss"), "FAISS CPU wheel required")
    def test_deletions_hide_stale_rows_and_schedule_one_rebuild(self):
        self.start_receiver(enabled=True)
        key = identity()
        self.assertEqual(self.put(key)[0], 201)
        others = [identity("cam02", str(i + 1)) for i in range(STALE_REBUILD_THRESHOLD)]
        for other in others:
            self.assertEqual(self.put(other)[0], 201)
        self.assertTrue(self.search(key)[1]["results"])
        index = self.server.reid_index
        for i, other in enumerate(others):
            directory = self.root.joinpath("_snapshots", *other.values())
            (directory / ("snapshot.json" if i % 2 else "snapshot.jpg")).unlink()
            if i == 0:
                self.assertEqual(len(self.search(key)[1]["results"]), len(others) - 1)
                self.assertFalse(index.rebuild_pending)
        self.assertEqual(self.search(key)[1]["results"], [])
        self.assertTrue(index.rebuild_pending)
        self.assertEqual(self.search(key)[1]["results"], [])
        self.assertFalse(index.rebuild_pending)
        self.assertEqual(index.keys, {tuple(key.values())})

    @unittest.skipUnless(find_spec("faiss"), "FAISS CPU wheel required")
    def test_faiss_search_partition_incremental_uploads_and_restart(self):
        self.start_receiver(enabled=True)
        key = identity()
        self.assertEqual(self.search(key)[0], 404)
        self.assertEqual(self.put(key)[0], 201)
        self.assertEqual(self.put(identity(event="2"))[0], 201)
        self.assertEqual(self.put(identity("cam02"), encoded=embedding(0.8, 0.6))[0], 201)
        self.assertEqual(self.put(identity("cam02", "2"), encoded=embedding(0.0, 1.0))[0], 201)
        self.assertEqual(self.put(identity("cam02", "3"), model="osnet-other")[0], 201)
        self.assertEqual(self.put(identity("cam04"), label="car")[0], 201)
        self.assertEqual(self.put(identity("cam05"), encoded=embedding(dims=32))[0], 201)
        self.assertEqual(self.search(key, top_k=True)[0], 400)
        self.assertEqual(self.search(key, min_similarity=float("nan"))[0], 400)
        self.assertEqual(self.search(identity(camera="../cam01"))[0], 400)

        status, found = self.search(key, min_similarity=0.5, cross_camera=True)
        self.assertEqual(status, 200)
        self.assertEqual(found["model"], "osnet_x0_25-v1")
        self.assertEqual(found["class"], "person")
        self.assertEqual([(r["camera"], r["event"]) for r in found["results"]], [("cam02", "1")])
        self.assertAlmostEqual(found["results"][0]["similarity"], 0.8, places=6)

        newer = identity("cam03")
        with ThreadPoolExecutor(max_workers=2) as workers:
            dispositions = [status for status, _ in workers.map(lambda _: self.put(newer), range(2))]
        self.assertEqual(sorted(dispositions), [200, 201])
        status, updated = self.search(key, min_similarity=0.5)
        self.assertEqual(status, 200)
        self.assertEqual([(r["camera"], r["event"]) for r in updated["results"]],
                         [("cam01", "2"), ("cam03", "1"), ("cam02", "1")])
        self.assertNotIn("embedding", json.dumps(updated))

        self.start_receiver(enabled=True)
        self.assertEqual(self.search(key, min_similarity=0.5), (200, updated))
        self.assertEqual(self.search(key, top_k=1, cross_camera=True)[1]["results"],
                         [updated["results"][1]])


if __name__ == "__main__":
    unittest.main()
