"""Verify native move previews against private media, placement and History facts."""

from hashlib import sha256
import json
import os
from pathlib import Path
from struct import pack
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

RATE = 8000
FRAMES = 8000
WHEN = 1_700_000_000_123_456_789


def run(*args):
    result = subprocess.run(args, capture_output=True, timeout=90)
    assert result.returncode == 0, (args, result.stdout, result.stderr)
    return result.stdout


def chunk(name, body):
    return name + pack("<I", len(body)) + body + b"\0" * (len(body) % 2)


def audio(right=False):
    return b"".join(pack("<hh", *((0, sample) if right else (sample, 0)))
                    for sample in (2000 if index % 6 < 3 else -2000 for index in range(FRAMES)))


def write_wave(path, *, right=False, title=b"Fixture", album=b"Fixture Edition", comment=b"Original", extra=b"JUNK"):
    info = chunk(b"LIST", b"INFO" + chunk(b"INAM", title + b"\0")
                 + chunk(b"IART", b"Artist\0") + chunk(b"IPRD", album + b"\0")
                 + chunk(b"ICRD", b"2020\0") + chunk(b"ITRK", b"1\0") + chunk(b"ICMT", comment + b"\0"))
    payload = chunk(b"fmt ", pack("<HHIIHH", 1, 2, RATE, RATE * 4, 4, 16)) + chunk(extra, b"padding")
    path.write_bytes(chunk(b"RIFF", b"WAVE" + payload + info + chunk(b"data", audio(right))))
    os.utime(path, ns=(WHEN, WHEN))


def fact(path):
    stat = path.stat()
    return sha256(path.read_bytes()).hexdigest(), stat.st_mtime_ns, stat.st_size


def case(caller, scratch, name):
    area = scratch / name
    root = area / "root"
    root.mkdir(parents=True)
    (area / "other").mkdir()
    (root / "locked").mkdir()
    old = root / "old.wav"
    keep = root / "keep.wav"
    write_wave(old)
    write_wave(keep, right=True, title=b"Independent")
    original = fact(old)
    independent = fact(keep)
    staged = area / "staged.wav"
    if name == "retag":
        write_wave(staged, comment=b"Retagged without changing the mix")
    elif name == "fields":
        write_wave(staged, title=b"Another title")
    elif name == "stereo":
        write_wave(staged, right=True)
        assert fact(staged)[1:] == original[1:] and fact(staged)[0] != original[0]
        assert [a + b for a, b in struct.iter_unpack("<hh", audio())] == [
            a + b for a, b in struct.iter_unpack("<hh", audio(True))]
    elif name == "insufficient":
        write_wave(staged, extra=b"cue ")
        assert fact(staged)[1:] == original[1:]
    elif name == "restore-changed":
        write_wave(staged, comment=b"Changed!")
        assert fact(staged)[1:] == original[1:]
    elif name == "restore-wrong-edition":
        write_wave(staged, right=True, album=b"Foreign Edition")
        assert fact(staged)[1:] == original[1:]
    elif name == "read-limit":
        with staged.open("wb") as stream:
            stream.truncate(33 * 1024 * 1024)
        os.utime(staged, ns=(WHEN, WHEN))
    expected = fact(staged) if staged.exists() else original
    generation = run(caller, "mint").decode().strip()
    result = json.loads(run(caller, area / "profile", generation, "binding-scenario", area, name))
    assert result["restore"]["status"] == "already-bound" and "add" not in result["restore"], result
    assert result["restore"]["sha256"] == original[0], result
    if name.startswith("restore-"):
        outcome = result["after"]
        statuses = {"restore-changed": "conflicting-evidence", "restore-wrong-edition": "conflicting-evidence",
                    "restore-absent": "no-candidate", "restore-relinked": "source-unverified",
                    "restore-ambiguous": "ambiguous", "restore-cross-root": "incomplete"}
        assert outcome["status"] == statuses[name] and "add" not in outcome, (name, result)
        if name == "restore-ambiguous":
            assert len({x["placement"][1][0] for x in outcome["candidates"]}) == 2, outcome
        former = {"restore-cross-root": area / "detached" / "old.wav",
                  "restore-absent": area / "away.wav"}.get(name, old)
        assert fact(former) == expected and fact(former.with_name("keep.wav") if name == "restore-cross-root"
                                                 else keep) == independent
        return outcome
    plan = result["move"]
    if name == "unchanged":
        assert result["walkChanges"] == plan["bytes"] == 0 and "add" not in plan, result
        assert fact(old) == original and fact(keep) == independent
        return result
    assert result["old"][1][0] == result["oldBefore"][1][0] == plan["from"], result
    assert result["disabled"]["status"] == "disabled" and "add" not in result["disabled"], result
    assert result["limit"]["status"] == "change-limit" and "add" not in result["limit"], result
    if name in {"cross-root", "unavailable", "replacement", "empty"}:
        new = area / "other" / "new.wav"
    else:
        new = root / "new.wav"
    assert fact(new) == expected, ("media changed during preview", name, fact(new), expected)
    independent_path = area / "away.wav" if name == "empty" else (
        area / "detached" / "keep.wav" if name == "replacement" else keep)
    assert fact(independent_path) == independent

    if name in {"rename", "retag", "cross-root", "wide", "relinked"}:
        assert plan["status"] == "qualified" and plan["add"] != plan["from"], (name, result)
        assert {"title", "performer", "album"}.issubset(plan["fields"]), result
        assert plan["heads"] and plan["target"].startswith("track_") and plan["edition"].startswith("release_"), result
        selected = plan["candidates"][0]
        assert selected["placement"][0:2] == ["new.wav", [plan["add"], 1]], result
        assert result["old"][1][1] == result["oldBefore"][1][1] + 1 and not result["old"][3], result
        basis, digest = ("wave-stereo-pcm16le-sha256/1", sha256(audio()).hexdigest()) if name == "retag" else (
            "whole-file-sha256/1", original[0])
        assert (plan["basis"], plan["sha256"]) == (basis, digest), result
        if name == "retag":
            assert (plan["rate"], plan["frames"]) == (RATE, FRAMES) and expected[0] != original[0], result
        assert result["cancelled"]["status"] == "cancelled" and "add" not in result["cancelled"], result
        assert result["cancelled"]["bytes"] <= plan["bytes"], result
        assert 0 < result["placementReads"] <= 4 and 0 < result["placementSteps"] <= 500, result
        if name != "retag":
            assert plan["bytes"] == original[2], result
    else:
        status = {"ambiguous": "ambiguous", "fields": "conflicting-evidence",
                  "stereo": "conflicting-evidence", "insufficient": "insufficient-content",
                  "unavailable": "incomplete", "replacement": "incomplete", "partial": "incomplete",
                  "cancel": "incomplete", "empty": "incomplete", "read-limit": "read-limit",
                  "change-overflow": "read-limit"}[name]
        assert plan["status"] == status and "add" not in plan, (f"{name} must produce {status}", result)
        assert "basis" not in plan, result
        if name in {"unavailable", "replacement", "partial", "cancel", "empty", "change-overflow"}:
            assert plan["bytes"] == 0, result
    walk = result["walk"]
    if name == "cancel":
        assert walk["canceled"] and not walk["complete"], result
    elif name in {"unavailable", "empty", "partial"}:
        assert walk["incomplete"] and not walk["complete"] and not walk["canceled"], result
        assert (walk["found"] > 0) == (name == "partial"), result
    else:
        assert walk["complete"] and not walk["incomplete"] and not walk["canceled"], result
    if name == "ambiguous":
        assert sorted(candidate["placement"][0] for candidate in plan["candidates"]) == ["also.wav", "new.wav"]
    extra = result["extra"]
    if name == "unavailable":
        assert extra["recovered"]["status"] == "qualified", result
    if name == "relinked":
        assert extra["relinked"]["status"] == "conflicting-evidence" and "add" not in extra["relinked"], result
    if name == "rename":
        for key, status in (("reappeared", "source-still-present"), ("staleEpoch", "stale"), ("stale", "stale"), ("staleRestore", "stale")):
            assert extra[key]["status"] == status and "add" not in extra[key], (key, result)
    return result


def main():
    caller = Path(sys.argv[1]).resolve()
    with TemporaryDirectory(prefix="local-binding-", dir=caller.parent) as path:
        scratch = Path(path)
        metrics = {}
        for name in ("rename", "retag", "stereo", "fields", "insufficient", "ambiguous", "cross-root",
                     "unavailable", "replacement", "partial", "cancel", "empty", "relinked",
                     "unchanged", "read-limit", "change-overflow", "wide"):
            result = case(caller, scratch, name)
            metrics[name] = {"status": result["move"]["status"], "bytes": result["move"]["bytes"]}
            for key in ("placementReads", "placementSteps", "microseconds", "peakRssKiB"):
                if key in result:
                    metrics[name][key] = result[key]
        for name in ("restore-changed", "restore-wrong-edition", "restore-absent", "restore-relinked",
                     "restore-ambiguous", "restore-cross-root"):
            outcome = case(caller, scratch, name)
            metrics[name] = {"status": outcome["status"], "bytes": outcome["bytes"]}
        for field in ("placementReads", "placementSteps", "bytes"):
            assert metrics["rename"][field] == metrics["wide"][field], metrics
        print("Native local binding witnesses and metrics", json.dumps(metrics, sort_keys=True))


if __name__ == "__main__":
    main()
