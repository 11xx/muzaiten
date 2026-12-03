"""Exercise the isolated native rating action and the durable file publication boundary."""

from contextlib import closing
import base64
import fcntl
import hashlib
import itertools
import json
import os
from pathlib import Path
import re
import random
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


def run(*args, crash=None, env=None):
    result = subprocess.run([str(arg) for arg in args], capture_output=True, timeout=42, env=env)
    if crash:
        assert result.returncode == -signal.SIGKILL and crash.encode() in result.stdout, result
    else:
        assert result.returncode == 0, result
    return result.stdout


def create(path, codec, cover, recording_id=None, raw_rating=("RATING=85", "FMPS_RATING=0.85"),
           *, title="Rating fixture", duration=0.25, frequency=459, positioned=False):
    source = f"aevalsrc=0.4*sin(2*PI*{frequency}*t)|0.2*cos(2*PI*713*t):s=48000:d={duration}:c=stereo"
    args = ["-f", "lavfi", "-i", source, "-map", "0:a:0", "-c:a", codec]
    if path.suffix == ".opus":
        image = cover.read_bytes()
        picture = struct.pack("!II", 3, 9) + b"image/png" + struct.pack("!6I", 0, 2, 1, 24, 0, len(image))
        args += ["-metadata", "METADATA_BLOCK_PICTURE=" + base64.b64encode(picture + image).decode()]
    else:
        args[4:4] = ["-i", cover]
        args += ["-map", "1:v:0", "-c:v", "copy", "-disposition:v", "attached_pic"]
    if recording_id is not None:
        args += ["-metadata", f"MUSICBRAINZ_TRACKID={recording_id}"]
    for field in raw_rating:
        args += ["-metadata", field]
    if positioned:
        args += ["-metadata", "TRACKNUMBER=1", "-metadata", "ARTIST=Fixture Artist",
                 "-metadata", "ALBUM=Fixture Album"]
    run("ffmpeg", "-nostdin", "-v", "error", *args, "-metadata", f"TITLE={title}", path)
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


def rate(profile, generation, file, score, *fault, crash=None, env=None):
    def durable_edits():
        path = profile / "data" / "generations" / generation / "core.sqlite"
        with closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)) as core:
            return {edit for edit, in core.execute("SELECT edit FROM ops_rating_act")}

    before = durable_edits() if crash else set()
    report = run(caller, "--rating-publication-rate", profile, generation, file, score, *fault, crash=crash, env=env)
    matches = re.findall(rb"^edit (edit_\w+)$", report, re.M)
    if crash:
        # A publication fault may kill the process before the frontend prints
        # its acknowledgement. The committed act identifies the edit in recovery.
        created = durable_edits() - before
        assert len(created) == 1, (created, report)
        edit = created.pop()
        assert not matches or matches == [edit.encode()], report
        return edit, report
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


def side_directories(media):
    return set(media.glob(".muzaiten-rating-edit_*"))


def followup(profile, generation, anchor, file, mode, action):
    return run(caller, "--rating-publication-followup", profile, generation, anchor, file, mode, action)


def change_rating(path, old, new):
    source = path.read_bytes()
    changed = source.replace(f"RATING={old}".encode(), f"RATING={new}".encode())
    changed = changed.replace(f"FMPS_RATING=0.{old}".encode(), f"FMPS_RATING=0.{new}".encode())
    assert changed != source and len(changed) == len(source)
    path.write_bytes(changed)


def check_large(root, profile, generation, media):
    file = media / "large.flac"
    raw = root / "stereo.pcm"
    raw.write_bytes(random.Random(73).randbytes(34_560_000))
    run("ffmpeg", "-nostdin", "-v", "error", "-f", "s16le", "-ar", "48000", "-ac", "2",
        "-i", raw, "-c:a", "flac", "-metadata", "TITLE=Large rating fixture", "-metadata", "RATING=85", file)
    raw.unlink()
    run(caller, "--rating-publication-rescan", profile, generation, media)
    assert file.stat().st_size > 30_000_000
    before = side_directories(media)
    signal = audio(file)
    for score in (87, 99, 0, -1):
        started = time.monotonic()
        edit, report = rate(profile, generation, file, score)
        elapsed = time.monotonic() - started
        assert b"state 12\n" in report and row(profile, generation, edit)[2] == 1
        assert side_directories(media) == before
        assert audio(file) == signal
        print(f"{file.stat().st_size} byte edit {score} and retirement in {elapsed:.3f} s, zero bytes retained in new side directories")


def write_cover(root):
    def chunk(kind, data):
        return struct.pack("!I", len(data)) + kind + data + struct.pack("!I", zlib.crc32(kind + data))

    picture = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack("!2I5B", 2, 1, 8, 2, 0, 0, 0))
               + chunk(b"IDAT", zlib.compress(bytes((0, 10, 20, 30, 60, 40, 11)))) + chunk(b"IEND", b""))
    cover = root / "cover.png"
    cover.write_bytes(picture)
    return cover


def check_publication_replay(root):
    profile, media = root / "profile", root / "media"
    media.mkdir()
    file = media / "rated.flac"
    create(file, "flac", write_cover(root))
    original_audio = audio(file)
    generation = run(caller, "--rating-publication-init", profile, media).decode().splitlines()[-1]
    edit, _ = rate(profile, generation, file, 87, "published", crash="File verified before durable completion")
    published = inspect(file), digest(file)
    restart(profile, generation, edit, 12)
    assert (inspect(file), digest(file)) == published, "Restart repeated the published file write"
    assert row(profile, generation, edit)[::2] == (12, 1)
    assert tags(file)["RATING"] == "87" and audio(file) == original_audio
    assert not side_directories(media)
    db = profile / "data" / "generations" / generation / "core.sqlite"
    with closing(sqlite3.connect(db.as_uri() + "?mode=ro", uri=True)) as core:
        proof = core.execute(
            "SELECT w.whole, w.root_device, w.root_inode FROM ops_binding_content w "
            "JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version "
            "JOIN ops_file_placement p ON p.file_rid=w.file_rid WHERE p.relative_path='rated.flac'"
        ).fetchone()
    root_stat = media.stat()
    assert proof == (digest(file), str(root_stat.st_dev), str(root_stat.st_ino)), proof


REVIEW_CASES = ("replacement", "move-replacement", "move-replacement-identical-tags",
                "pending-mbid", "pending-mbid-loss", "keep-late", "keep-external", "stamps")


def check_review(root, case):
    profile, media = root / "profile", root / "media"
    media.mkdir(parents=True)
    cover = write_cover(root)
    anchor, copy = media / "a.flac", media / "b.flac"
    mbid = "00000000-0000-4000-8000-000000000471" if case.startswith("pending-mbid") else None
    moved_copy = case.startswith("move-replacement")
    create(anchor, "flac", cover, mbid, frequency=617)
    if case not in ("keep-late", "stamps"):
        create(copy, "flac", cover, mbid, positioned=case == "replacement")
    generation = run(caller, "--rating-publication-init", profile, media).decode().splitlines()[-1]
    core = profile / "data" / "generations" / generation / "core.sqlite"

    def query(sql, *parameters):
        with sqlite3.connect(core.as_uri() + "?mode=ro", uri=True) as db:
            return db.execute(sql, parameters).fetchall()

    def publication(op, *args, env=None):
        return run(caller, f"--rating-publication-{op}", profile, generation, *args, env=env)

    def rescan():
        publication("rescan", media)

    if case == "stamps":
        traces = os.environ | {"MZT_CHECK_RATING_STAMPS": "1"}
        edit, journal = rate(profile, generation, anchor, 87, "published",
                             crash="File verified before durable completion", env=traces)
        accepted = Path(f"{core}.accepted")
        serial, token = query("SELECT serial,token FROM ops_stamp ORDER BY serial DESC LIMIT 1")[0]
        assert accepted.read_text().splitlines()[1:3] == [str(serial), token]
        older = root / "before-settlement.sqlite"
        with closing(sqlite3.connect(core)) as source, closing(sqlite3.connect(older)) as target:
            source.backup(target)
        completion = publication("restart", edit, env=traces)
        assert b"state 12\n" in completion, completion
        latest, stamp = query("SELECT serial,token FROM ops_stamp ORDER BY serial DESC LIMIT 1")[0]
        assert latest >= serial + 2, "Rating settlement and retirement did not each stamp their write"
        assert b"publication stamp journal 1\n" in journal, journal
        assert b"publication stamp settlement 1\n" in completion, completion
        assert b"publication stamp retirement 1\n" in completion, completion
        assert accepted.read_text().splitlines()[1:3] == [str(latest), stamp]
        assert publication("stamp").decode().strip() == stamp
        for suffix in ("-wal", "-shm"):
            Path(f"{core}{suffix}").unlink(missing_ok=True)
        core.write_bytes(older.read_bytes())
        rejected = subprocess.run([caller, "--rating-publication-stamp", profile, generation],
                                  capture_output=True, timeout=15)
        assert rejected.returncode == 1 and b"acknowledged write witness" in rejected.stderr, rejected
        return

    if case == "keep-late":
        rate(profile, generation, anchor, 87)
        create(copy, "flac", cover)
        rescan()
    if case.startswith("pending-mbid"):
        key = f"musicbrainz-recording:{mbid}"
        publication("authority", key)
        rescan()
        assert query("SELECT count(*) FROM ops_binding_revision WHERE rule=? AND subject=?",
                     "org.muzaiten.recording-mbid-bucket/1", key)[0][0] >= 2
        content = copy.read_bytes()
        changed = (content.replace(mbid.encode(), mbid[:-1].encode() + b"2") if case == "pending-mbid"
                   else content.replace(b"MUSICBRAINZ_TRACKID=", b"XUSICBRAINZ_TRACKID="))
        assert changed != copy.read_bytes()
        copy.write_bytes(changed)
        publication("capture-only", copy)
        assert query("SELECT pending FROM ops_binding_work WHERE scope='recording' AND subject=?", key)[0][0] != 0
    else:
        publication("pair", anchor, copy)

    if case == "replacement" or moved_copy:
        copy_rid, old_recording, old_track = query(
            "SELECT c.file_rid,c.recording,c.track FROM ops_file_capture c JOIN ops_file_placement p"
            " USING(file_rid) WHERE p.relative_path='b.flac'")[0]

        def accepted_link(target):
            return query("SELECT state FROM link_key WHERE from_rid=? AND relation='file-of' AND to_term=?",
                         copy_rid, target) == [(3,)]

        if moved_copy:
            moved = media / "moved.flac"
            copy.rename(moved)
            rescan()
            assert not accepted_link(old_recording), "The verified move did not retract its scanner association"
        staged = root / "replacement.flac"
        if case == "move-replacement-identical-tags":
            create(staged, "flac", cover, frequency=997)
            assert tags(staged) == tags(moved) and audio(staged) != audio(moved)
        else:
            create(staged, "flac", cover, raw_rating=("RATING=20", "FMPS_RATING=0.20"),
                   title="Completely Unrelated Song Z", duration=0.5, frequency=997)
        staged.replace(copy)
        rescan()
        if moved_copy:
            assert not accepted_link(old_recording), "The replacement reactivated a move-retracted association"
            publication("pair", anchor, moved)
            anchor = moved
        before = copy.read_bytes()
        rate(profile, generation, anchor, 99)
        expected = "85" if case == "move-replacement-identical-tags" else "20"
        assert copy.read_bytes() == before and tags(copy)["RATING"] == expected, "Rating wrote the replacement file"
        assert not accepted_link(old_recording) and not accepted_link(old_track)
        return

    def copy_state(edit):
        return query("SELECT i.disposition FROM ops_rating_intent i JOIN ops_file_placement p USING(file_rid)"
                     " WHERE i.edit=? AND p.relative_path='b.flac'", edit)

    if case == "keep-external":
        rate(profile, generation, anchor, 87)
        assert tags(copy)["RATING"] == "87"
        change_rating(copy, 87, 73)
        rescan()
        edit, _ = rate(profile, generation, anchor, 93)
        assert copy_state(edit) == [(6,)]
        publication("review", copy, edit, "Keep file")
        assert copy_state(edit) == [(9,)]
    if case == "keep-late":
        followup(profile, generation, anchor, copy, "copies", "Keep file")
        followup(profile, generation, anchor, copy, "copies", "No differences")

    before = copy.read_bytes()
    edit, _ = rate(profile, generation, anchor, 99)
    states = copy_state(edit)
    assert copy.read_bytes() == before, (case, "Rating wrote a copy without fresh authority")
    if case.startswith("keep-") or case == "pending-mbid-loss":
        assert states == [(6,)], (case, states)
    else:
        assert states in ([], [(6,)]), (case, states)


def check(root):
    profile, media = root / "profile", root / "media"
    media.mkdir()
    cover = write_cover(root)
    next_freq = itertools.count(401, 13)
    tracks = {media / f"fixture.{suffix}": codec for suffix, codec in
              (("flac", "flac"), ("mp3", "libmp3lame"), ("opus", "libopus"))}
    for path, codec in tracks.items():
        create(path, codec, cover, frequency=next(next_freq))
    blocked = media / "locked.flac"
    create(blocked, "flac", cover, frequency=next(next_freq))
    blocked.chmod(0o440)
    multi_a, multi_b, multi_locked = (media / f"group-{part}.flac" for part in ("a", "b", "locked"))
    for file in (multi_a, multi_b, multi_locked):
        create(file, "flac", cover, frequency=next(next_freq))
    multi_locked.chmod(0o440)
    multi_saved = digest(multi_locked)
    saved = {file: (inspect(file), audio(file), digest(file)) for file in [*tracks, blocked]}
    generation = run(caller, "--rating-publication-init", profile, media).decode().splitlines()[-1]
    for file in tracks:
        started = time.monotonic()
        edit, report = rate(profile, generation, file, 87)
        assert b"state 12\n" in report, report
        assert row(profile, generation, edit)[::2] == (12, 1)
        assert not side_directories(media), "A verified publication retained a full original"
        assert tags(file)["RATING"] == "87" and tags(file)["FMPS_RATING"] == "0.87"
        assert tags(file)["TITLE"] == "Rating fixture" and audio(file) == saved[file][1]
        assert artwork(file) == cover.read_bytes()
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
        (87, "retiring", "Recovery original retired before retirement acknowledgement"),
    ):
        before = (inspect(flac), digest(flac))
        edit, _ = rate(profile, generation, flac, score, fault, crash=marker)
        intermediate = (inspect(flac), digest(flac))
        assert bool(side_directories(media)) == (fault != "retiring"), fault
        assert (intermediate == before) == (fault == "prepared"), (fault, before, intermediate)
        restart(profile, generation, edit, 12)
        assert row(profile, generation, edit)[::2] == (12, 1)
        assert not side_directories(media), f"Permanent original after {fault}"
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

    late_anchor = media / "late-anchor.flac"
    create(late_anchor, "flac", cover, frequency=next(next_freq))
    run(caller, "--rating-publication-rescan", profile, generation, media)
    edit, report = rate(profile, generation, late_anchor, 87)
    assert b"state 12\n" in report
    late = media / "late-arrival.flac"
    create(late, "flac", cover, frequency=next(next_freq))
    untouched = digest(late)
    run(caller, "--rating-publication-rescan", profile, generation, media)
    run(caller, "--rating-publication-pair", profile, generation, late_anchor, late)
    followup(profile, generation, late_anchor, late, "copies", "Preview")
    assert digest(late) == untouched
    followup(profile, generation, late_anchor, late, "copies", "Keep file")
    followup(profile, generation, late_anchor, late, "copies", "No differences")
    assert digest(late) == untouched
    change_rating(late, 85, 73)
    run(caller, "--rating-publication-rescan", profile, generation, media)
    followup(profile, generation, late_anchor, late, "copies", "Apply")
    assert tags(late)["RATING"] == "87" and tags(late)["FMPS_RATING"] == "0.87"
    print("A late binding proposed only a fresh per-file choice and retained a decline until the facts changed")

    for resolution in ("Apply correction", "Keep file", "Refuse stale correction"):
        slug = resolution.split(" ")[0].lower()
        anchor, target = (media / f"split-{slug}-{name}.flac" for name in ("anchor", "target"))
        create(anchor, "flac", cover, frequency=next(next_freq))
        if resolution == "Apply correction":
            create(target, "flac", cover, raw_rating=("FMPS_RATING=0.8500",), frequency=next(next_freq))
        else:
            create(target, "flac", cover, frequency=next(next_freq))
        saved_target = (inspect(target), audio(target))
        run(caller, "--rating-publication-rescan", profile, generation, media)
        run(caller, "--rating-publication-pair", profile, generation, anchor, target)
        _, report = rate(profile, generation, anchor, 87)
        assert b"state 12\n" in report and tags(target)["RATING"] == "87"
        held = digest(anchor), digest(target)
        assert not side_directories(media)
        followup(profile, generation, anchor, target, "split", "Preview")
        assert (digest(anchor), digest(target)) == held and not side_directories(media)
        followup(profile, generation, anchor, target, "earlier", resolution)
        assert digest(anchor) == held[0] and inspect(target)[1:] == saved_target[0][1:]
        assert audio(target) == saved_target[1] and not side_directories(media)
        if resolution == "Apply correction":
            assert "RATING" not in tags(target) and tags(target)["FMPS_RATING"] == "0.8500"
        elif resolution == "Keep file":
            assert digest(target) == held[1]
        else:
            assert tags(target)["TITLE"] == "Edited fixture" and tags(target)["RATING"] == "87"
            run(caller, "--rating-publication-rescan", profile, generation, media)
        followup(profile, generation, anchor, target, "earlier", "No differences")
        print(f"Native split preserved both files, with a separate {resolution.lower()} after restart")

    anchor, target = (media / f"later-rating-{name}.flac" for name in ("anchor", "target"))
    for file in (anchor, target):
        create(file, "flac", cover, frequency=next(next_freq))
    run(caller, "--rating-publication-rescan", profile, generation, media)
    run(caller, "--rating-publication-pair", profile, generation, anchor, target)
    _, report = rate(profile, generation, anchor, 87)
    assert b"state 12\n" in report and tags(target)["RATING"] == "87"
    followup(profile, generation, anchor, target, "split", "Preview")
    _, report = rate(profile, generation, target, 99)
    assert b"state 12\n" in report and tags(target)["RATING"] == "99"
    followup(profile, generation, anchor, target, "earlier", "No differences")
    assert tags(target)["RATING"] == "99"

    supported = [media / f"independent-{part}.flac" for part in ("a", "b", "c")]
    for file in supported:
        create(file, "flac", cover, frequency=next(next_freq))
    run(caller, "--rating-publication-rescan", profile, generation, media)
    for first, second in ((0, 1), (0, 2), (1, 2)):
        run(caller, "--rating-publication-pair", profile, generation, supported[first], supported[second])
    _, report = rate(profile, generation, supported[0], 87)
    assert b"state 12\n" in report and all(tags(file)["RATING"] == "87" for file in supported)
    held = [digest(file) for file in supported]
    followup(profile, generation, supported[0], supported[1], "split", "No differences")
    assert [digest(file) for file in supported] == held
    print("A subsequent local re-rating and a remaining independent matching path each withheld correction")

    for marker in ("before-scan", "rescan"):
        selected, replacement = media / f"held-{marker}.flac", root / f"replacement-{marker}.flac"
        held_freq = next(next_freq)
        create(selected, "flac", cover, "00000000-0000-4000-8000-000000000441", frequency=held_freq)
        create(replacement, "flac", cover, "00000000-0000-4000-8000-000000000442", frequency=held_freq)
        stat_selected = selected.stat()
        assert replacement.stat().st_size == stat_selected.st_size
        os.utime(replacement, ns=(stat_selected.st_atime_ns, stat_selected.st_mtime_ns))
        replacement_hash = digest(replacement)
        run(caller, "--rating-publication-rescan", profile, generation, media)
        run(caller, "--rating-publication-stale-selection", profile, generation, selected, replacement, marker)
        assert digest(selected) == replacement_hash and tags(selected)["RATING"] == "85"
    print("A held rating selection refused the same-size, same-title, same-mtime substitute before and after scanning")

    # Only the tracked original may be retired. A sibling remains visible,
    # including across the retry that finishes retirement after it is removed.
    edit, _ = rate(profile, generation, flac, 73, "acknowledged", crash="Verified publication committed")
    side, = side_directories(media)
    sibling = side / "unrecognized"
    sibling.write_bytes(b"private sibling")
    restart(profile, generation, edit, 12)
    assert sibling.read_bytes() == b"private sibling" and not (side / "original").exists()
    sibling.unlink()
    restart(profile, generation, edit, 12)
    assert not side_directories(media)

    edit, _ = rate(profile, generation, flac, 42, "acknowledged", crash="Verified publication committed")
    side, = side_directories(media)
    original = side / "original"
    original.chmod(0o440)
    restart(profile, generation, edit, 12)
    assert original.is_file()
    original.chmod(0o640)
    preserved = side / "moved-original"
    original.rename(preserved)
    original.write_bytes(b"third party replacement")
    restart(profile, generation, edit, 12)
    assert original.read_bytes() == b"third party replacement" and tags(preserved)["RATING"] == "73"
    assert tags(flac)["RATING"] == "42"
    print("Retirement interrupted by access, an unfamiliar sibling and a replaced original preserved all unproved objects")

    if os.getenv("MZT_TEST_RATING_LARGE"):
        check_large(root, profile, generation, media)


with tempfile.TemporaryDirectory(prefix="rating-publish-", dir=os.getenv("MZT_TEST_PUBLICATION_ROOT")) as tmp:
    if sys.argv[2:] == ["--landing"]:
        check_publication_replay(Path(tmp))
    elif len(sys.argv) == 2:
        case = os.getenv("MZT_RATING_REVIEW_CASE")
        if case:
            check_review(Path(tmp) / case, case)
        else:
            check(Path(tmp))
            for review in REVIEW_CASES:
                check_review(Path(tmp) / review, review)
    else:
        sys.exit("unexpected publication case")
