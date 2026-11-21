"""Exercise the isolated native rating action and the durable file publication boundary."""

import base64
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import signal
import sqlite3
import stat
import struct
import subprocess
import sys
import tempfile
import time
import zlib

caller = Path(sys.argv[1]).resolve()


def run(*args, crash=None):
    result = subprocess.run([str(arg) for arg in args], capture_output=True, timeout=42)
    if crash:
        assert result.returncode == -signal.SIGKILL and crash.encode() in result.stdout, result
    else:
        assert result.returncode == 0, result
    return result.stdout


def create(path, codec, cover):
    source = "aevalsrc=0.4*sin(2*PI*459*t)|0.2*cos(2*PI*713*t):s=48000:d=0.25:c=stereo"
    args = ["-f", "lavfi", "-i", source, "-map", "0:a:0", "-c:a", codec]
    if path.suffix == ".opus":
        image = cover.read_bytes()
        picture = struct.pack("!II", 3, 9) + b"image/png" + struct.pack("!6I", 0, 2, 1, 24, 0, len(image))
        args += ["-metadata", "METADATA_BLOCK_PICTURE=" + base64.b64encode(picture + image).decode()]
    else:
        args[4:4] = ["-i", cover]
        args += ["-map", "1:v:0", "-c:v", "copy", "-disposition:v", "attached_pic"]
    run("ffmpeg", "-nostdin", "-v", "error", *args,
        "-metadata", "TITLE=Rating fixture", "-metadata", "RATING=85", "-metadata", "FMPS_RATING=0.85", path)
    path.chmod(0o640)
    os.setxattr(path, "user.music-test", b"survives publication")
    if path.suffix == ".flac":
        attributes = [(1, 6, 0xFFFFFFFF), (2, 4, os.getuid()), (4, 4, 0xFFFFFFFF),
                      (16, 4, 0xFFFFFFFF), (32, 0, 0xFFFFFFFF)]
        acl = struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *entry) for entry in attributes)
        os.setxattr(path, "system.posix_acl_access", acl)
    with path.open("rb") as generated:
        os.fsync(generated)


def tags(path):
    probe = json.loads(run("ffprobe", "-v", "error", "-show_entries", "stream_tags:format_tags", "-of", "json", path))
    values = {**probe.get("format", {}).get("tags", {}), **probe["streams"][0].get("tags", {})}
    return {key.upper(): value for key, value in values.items()}


def artwork(path):
    return run("ffmpeg", "-nostdin", "-v", "error", "-i", path, "-map", "0:v:0", "-c:v", "copy", "-f", "image2pipe", "-")


def audio(path):
    return run("ffmpeg", "-nostdin", "-v", "error", "-i", path, "-map", "0:a:0", "-f", "hash", "-")


def inspect(path):
    info = path.stat()
    attributes = tuple((key, os.getxattr(path, key)) for key in sorted(os.listxattr(path)))
    getflags = 0x80006601 | (struct.calcsize("l") << 16)
    with path.open("rb") as source:
        flags, = struct.unpack("=I", fcntl.ioctl(source, getflags, bytes(4)))
    return info.st_ino, stat.S_IMODE(info.st_mode), info.st_uid, info.st_gid, attributes, flags


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def rate(profile, generation, file, score, *fault, crash=None):
    report = run(caller, "--rating-publication-rate", profile, generation, file, score, *fault, crash=crash)
    matches = re.findall(rb"^edit (edit_\w+)$", report, re.M)
    assert len(matches) == 1, report
    return matches[0].decode(), report


def restart(profile, generation, edit, state):
    output = run(caller, "--rating-publication-restart", profile, generation, edit)
    assert f"state {state}\n".encode() in output, output


def row(profile, generation, edit):
    db = profile / "data" / "generations" / generation / "core.sqlite"
    with sqlite3.connect(db.as_uri() + "?mode=ro", uri=True) as core:
        return core.execute(
            "SELECT i.disposition,j.attempt,j.settled FROM ops_rating_intent i "
            "LEFT JOIN ops_rating_publication j ON j.intent=i.intent WHERE i.edit=?", (edit,)
        ).fetchone()


def check(root):
    profile = root / "profile"
    media = root / "media"
    media.mkdir()
    def chunk(kind, data):
        return struct.pack("!I", len(data)) + kind + data + struct.pack("!I", zlib.crc32(kind + data))

    picture = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack("!2I5B", 2, 1, 8, 2, 0, 0, 0))
               + chunk(b"IDAT", zlib.compress(bytes((0, 10, 20, 30, 60, 40, 11)))) + chunk(b"IEND", b""))
    cover = root / "cover.png"
    cover.write_bytes(picture)
    tracks = {media / f"fixture.{suffix}": codec for suffix, codec in
              (("flac", "flac"), ("mp3", "libmp3lame"), ("opus", "libopus"))}
    for path, codec in tracks.items():
        create(path, codec, cover)
    blocked = media / "locked.flac"
    create(blocked, "flac", cover)
    blocked.chmod(0o440)
    multi_a, multi_b, multi_locked = (media / f"group-{part}.flac" for part in ("a", "b", "locked"))
    for file in (multi_a, multi_b, multi_locked):
        create(file, "flac", cover)
    multi_locked.chmod(0o440)
    multi_saved = digest(multi_locked)
    saved = {file: (inspect(file), audio(file), digest(file)) for file in [*tracks, blocked]}
    generation = run(caller, "--rating-publication-init", profile, media).decode().splitlines()[-1]
    for file in tracks:
        started = time.monotonic()
        edit, report = rate(profile, generation, file, 87)
        assert b"state 12\n" in report, report
        assert row(profile, generation, edit)[::2] == (12, 1)
        assert tags(file)["RATING"] == "87" and tags(file)["FMPS_RATING"] == "0.87"
        assert tags(file)["TITLE"] == "Rating fixture" and audio(file) == saved[file][1]
        assert artwork(file) == picture
        assert inspect(file)[0] != saved[file][0][0] and inspect(file)[1:] == saved[file][0][1:]
        after = (inspect(file), digest(file))
        restart(profile, generation, edit, 12)
        assert (inspect(file), digest(file)) == after
        print(f"{file.suffix} published 87 and survived restart, {file.stat().st_size} bytes, "
              f"{time.monotonic() - started:.3f} s for action, independent reads and restart")
    flac = media / "fixture.flac"
    before = (inspect(flac), digest(flac))
    matching, report = rate(profile, generation, flac, 87)
    assert b"state 11\n" in report and row(profile, generation, matching)[::2] == (11, 1)
    assert (inspect(flac), digest(flac)) == before
    refused, report = rate(profile, generation, blocked, 87)
    assert b"state 14\n" in report and row(profile, generation, refused) == (14, None, None)
    assert inspect(blocked) == saved[blocked][0] and digest(blocked) == saved[blocked][2]
    blocked.chmod(0o640)
    restart(profile, generation, refused, 14)
    assert digest(blocked) == saved[blocked][2]
    report = run(caller, "--rating-publication-review", profile, generation, blocked, refused, "Apply")
    assert b"state 12\n" in report and tags(blocked)["RATING"] == "87"
    external = blocked.read_bytes().replace(b"RATING=87", b"RATING=73").replace(b"FMPS_RATING=0.87", b"FMPS_RATING=0.73")
    blocked.write_bytes(external)
    blocked.chmod(0o440)
    assert tags(blocked)["RATING"] == "73"
    run(caller, "--rating-publication-rescan", profile, generation, media)
    decline, report = rate(profile, generation, blocked, 99)
    assert b"state 6\n" in report, report
    original_kept = digest(blocked)
    report = run(caller, "--rating-publication-review", profile, generation, blocked, decline, "Keep file")
    assert b"state 9\n" in report and digest(blocked) == original_kept
    for score, fault, marker in (
        (0, "prepared", "Prepared journal committed"),
        (-1, "published", "File verified before durable completion"),
        (99, "acknowledged", "Verified publication committed"),
    ):
        before = (inspect(flac), digest(flac))
        edit, _ = rate(profile, generation, flac, score, fault, crash=marker)
        intermediate = (inspect(flac), digest(flac))
        assert (intermediate == before) == (fault == "prepared"), (fault, before, intermediate)
        restart(profile, generation, edit, 12)
        assert row(profile, generation, edit)[::2] == (12, 1)
        if fault != "prepared":
            assert (inspect(flac), digest(flac)) == intermediate
        held = tags(flac)
        if score == -1:
            assert "RATING" not in held and "FMPS_RATING" not in held
        else:
            assert held["RATING"] == str(score)
        assert audio(flac) == saved[flac][1]
        assert inspect(flac)[1:] == saved[flac][0][1:]
        print(f"{fault} SIGKILL reconciled without repeating a completed file effect")

    run(caller, "--rating-publication-group", profile, generation, multi_a, multi_b, multi_locked)
    edit, report = rate(profile, generation, multi_a, 87)
    assert b"state 12\n" in report and tags(multi_a)["RATING"] == tags(multi_b)["RATING"] == "87"
    assert digest(multi_locked) == multi_saved
    core = profile / "data" / "generations" / generation / "core.sqlite"
    with sqlite3.connect(core.as_uri() + "?mode=ro", uri=True) as db:
        states = db.execute("SELECT disposition FROM ops_rating_intent WHERE edit=? ORDER BY disposition", (edit,)).fetchall()
    assert states == [(1,), (12,), (12,), (14,)], states
    print("One recording edit published both accepted writable copies, blocked the read-only copy, and left the candidate unchanged")


with tempfile.TemporaryDirectory(prefix="rating-publish-", dir=os.getenv("MZT_TEST_PUBLICATION_ROOT")) as tmp:
    check(Path(tmp))
