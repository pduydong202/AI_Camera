"""Package retained logs, event tables and a bounded sample of local video."""
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from collections import defaultdict, deque
from pathlib import Path


EVENT_TABLE = re.compile(r"(?:events|layer3_events)\.csv(?:\.[123])?")


def sample_clips(output, count, budget):
    if not count or not budget:
        return
    cameras = defaultdict(deque)
    for clip in sorted(output.rglob("*.mp4")):
        cameras[clip.relative_to(output).parts[0]].append(clip)
    # Take one clip per camera per round. Alternate earliest/latest within a camera.
    queues = deque((clips, True) for clips in cameras.values())
    while queues and count and budget:
        clips, earliest = queues.popleft()
        while clips:
            clip = clips.popleft() if earliest else clips.pop()
            size = clip.stat().st_size
            if size <= budget:
                yield clip
                count -= 1
                budget -= size
                break
        if clips:
            queues.append((clips, not earliest))


class LimitedWriter:
    def __init__(self, stream, limit):
        self.stream = stream
        self.remaining = limit

    def write(self, data):
        if len(data) > self.remaining:
            raise OSError("evidence exceeds available diagnostic budget")
        self.remaining -= len(data)
        return self.stream.write(data)


def add_text(archive, name, text):
    data = text.encode()
    member = tarfile.TarInfo(name)
    member.size = len(data)
    archive.addfile(member, io.BytesIO(data))


def package(log_dir, output, count, budget, room):
    if room <= 0:
        raise OSError("insufficient free space or diagnostic budget for evidence")
    destination = Path("evidence") / f"{log_dir.name}.tar.gz"
    destination.parent.mkdir(exist_ok=True)
    failures = 0
    with tempfile.NamedTemporaryFile(dir=destination.parent, prefix=f".{log_dir.name}.",
                                     suffix=".part", delete=False) as stream:
        temporary = Path(stream.name)
        try:
            with tarfile.open(mode="w|gz", fileobj=LimitedWriter(stream, room)) as archive:
                # Legacy collection left copies in these directories. Add originals once.
                prefix = log_dir.name + "/"
                source = log_dir.resolve()
                media = output.resolve()
                def retained(member):
                    rel = member.name.removeprefix(prefix)
                    parts = rel.split("/")
                    if parts[0] in ("event_tables", "clip_samples", "sample_decode.txt",
                                    ".managed-diagnostics-v1", ".low_space"):
                        return None
                    if (media != source and source / rel == media or
                            media == source and parts[1:2] == ["sessions"]):
                        return None
                    return member
                archive.add(log_dir, arcname=log_dir.name, filter=retained)
                for event in sorted(output.rglob("*events.csv*")):
                    if EVENT_TABLE.fullmatch(event.name) and not event.is_symlink() and event.is_file():
                        archive.add(event, arcname=prefix + "event_tables/" +
                                    event.relative_to(output).as_posix(), recursive=False)
                index, decodes = [], []
                for i, clip in enumerate(sample_clips(output, count, budget), 1):
                    filename = f"sample_{i}.mp4"
                    name = prefix + "clip_samples/" + filename
                    archive.add(clip, arcname=name, recursive=False)
                    index.append(f"{filename}\t{clip.relative_to(output).as_posix()}\n")
                    if shutil.which("ffmpeg"):
                        result = subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-i",
                                                 str(clip), "-map", "0:v:0", "-vsync", "0",
                                                 "-enc_time_base", "-1", "-f", "null", "-"],
                                                stderr=subprocess.PIPE)
                        status = "FAIL" if result.returncode else "0"
                        failures += int(bool(result.returncode))
                        decodes.append(f"sample_{i} decode_exit={status}\n")
                        add_text(archive, name + ".decode.txt", result.stderr.decode(errors="replace"))
                if index:
                    add_text(archive, prefix + "clip_samples/index.tsv", "".join(index))
                if decodes:
                    add_text(archive, prefix + "sample_decode.txt", "".join(decodes))
            stream.flush()
            os.fsync(stream.fileno())
            stream.close()
            os.replace(temporary, destination)
        finally:
            temporary.unlink(missing_ok=True)
    print(f"[EVIDENCE] {destination.resolve()}")
    return int(bool(failures))


if __name__ == "__main__":
    try:
        sys.exit(package(Path(sys.argv[1]), Path(sys.argv[2]), *map(int, sys.argv[3:])))
    except OSError as error:
        sys.exit(f"Cannot create evidence: {error}")
