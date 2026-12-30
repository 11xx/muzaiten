"""Save a rating to a file whose filesystem has no inode flags."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile

caller, no_inode_flags = (Path(arg).resolve() for arg in sys.argv[1:3])
PUBLISHED = b"state 12\n"


def run(*args, env=None):
    result = subprocess.run([str(arg) for arg in args], capture_output=True, timeout=42, env=env)
    assert result.returncode == 0, result
    return result.stdout


with tempfile.TemporaryDirectory(prefix="rating-flagless-") as tmp:
    profile, media = Path(tmp, "profile"), Path(tmp, "media")
    media.mkdir()
    song = media / "song.flac"
    run("ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=440:duration=0.5",
        "-metadata", "TITLE=Amber", song)
    os.setxattr(song, "user.note", b"keep")
    with song.open("rb") as written:
        os.fsync(written)
    generation = run(caller, "--rating-publication-init", profile, media).decode().splitlines()[-1]

    report = run(caller, "--rating-publication-rate", profile, generation, song, 80,
                 env={**os.environ, "LD_PRELOAD": str(no_inode_flags)})

    assert PUBLISHED in report, report
    assert b"RATING=80" in song.read_bytes()
    assert os.getxattr(song, "user.note") == b"keep"
    assert not list(media.glob(".muzaiten-rating-*"))
