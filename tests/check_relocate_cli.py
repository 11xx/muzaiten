"""Run with tools/test-session BUILD python3 -IB tests/check_relocate_cli.py ABSOLUTE_CLI."""
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import struct
import subprocess as sp
import sys
import tempfile
import time
import unittest

if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR")) != (
        "/tmp/home", "/tmp/profile", "/tmp/run"):
    sys.exit("Run inside tools/test-session.")
CLI = Path(sys.argv.pop(1)).resolve()


def song(path, title="", artist="", album="Album", number=0, seconds=3, sound=0):
    def chunk(name, data):
        return name + struct.pack("<I", len(data)) + data + b"\0" * (len(data) % 2)
    texts = ((b"TIT2", title), (b"TPE1", artist), (b"TALB", album), (b"TRCK", str(number or ""))) if title else ()
    frames = b"".join(name + struct.pack(">IH", len(text) + 1, 0) + b"\0" + text.encode()
                      for name, text in texts if text)
    tags = b"ID3\3\0\0\0\0" + bytes([len(frames) >> 7, len(frames) & 127]) + frames
    body = b"WAVE" + chunk(b"fmt ", struct.pack("<HHIIHH", 1, 1, 8000, 16000, 2, 16)) + chunk(
        b"data", bytes([sound, 0]) * 8000 * seconds)
    if frames:
        body += chunk(b"id3 ", tags)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def rows(profile, store, sql):
    with closing(sqlite3.connect(f"file:{profile}/{store}?mode=ro", uri=True)) as db:
        return db.execute(sql).fetchall()


class Computer:
    """One profile with its own player."""

    def __init__(self, test, name):
        self.test, self.profile = test, test.home / name / "profile"
        self.env = os.environ | {"MUZAITEN_STATE_ROOT": str(self.profile)}
        self.peer = None

    def cli(self, *args, code=0):
        result = sp.run([CLI, *map(str, args)], env=self.env, capture_output=True, text=True, timeout=60)
        self.test.assertEqual(result.returncode, code, result)
        return result.stdout

    def json(self, *args, code=0):
        return json.loads(self.cli("--json", *args, code=code))

    def start(self):
        info = self.json("runtime", "start")
        self.peer = socket.socket(socket.AF_UNIX)
        self.peer.settimeout(20)
        self.peer.connect(info["runtime_socket"])
        self.stream = self.peer.makefile("rb")
        self.test.addCleanup(self.stop)

    def stop(self):
        if self.peer:
            self.stream.close()
            self.peer.close()
            self.peer = None
            self.cli("runtime", "stop")

    def send(self, command, **args):
        self.peer.sendall(json.dumps({"command": command, "args": args, "request_id": command}).encode() + b"\n")
        while (reply := json.loads(self.stream.readline())).get("request_id") != command:
            pass
        self.test.assertTrue(reply.get("ok"), reply)
        return reply

    def scan(self, folder, songs):
        if not any(folder.is_relative_to(root) for root, in self.library("SELECT path FROM scan_roots")):
            self.send("library-roots-add", path=str(folder))
        self.send("library-scan-start", root=str(folder))
        self.wait(lambda: self.library("SELECT COUNT(*) FROM tracks WHERE metadata_scanned = 1") == [(songs,)])
        self.wait(lambda: not self.send("status")["active_jobs"]["scan_running"])

    def wait(self, ready):
        deadline = time.monotonic() + 20
        while not ready():
            self.test.assertLess(time.monotonic(), deadline, "no result in time")
            time.sleep(.1)

    def library(self, sql):
        path = self.profile / "data/library.sqlite"
        return rows(self.profile, "data/library.sqlite", sql) if path.exists() else []

    def digest(self):
        """The content of all stores, whatever their files look like."""
        dump = hashlib.sha256()
        for store in ("data/library.sqlite", "data/playlists.sqlite", "data/history.sqlite", "state/state.sqlite"):
            with closing(sqlite3.connect(f"file:{self.profile}/{store}?mode=ro", uri=True)) as db:
                for line in db.iterdump():
                    dump.update(line.encode())
        return dump.hexdigest()


class Relocate(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="relocate-")
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.backups = self.home / "backups"
        self.backups.mkdir()

    def verdicts(self, plan):
        return {Path(one["from"]).name: one["verdict"] for one in plan["songs"]}

    def test_library_moves_to_another_computer(self):
        old, new = self.home / "anna/Music", self.home / "newpc/Musik"
        song(old / "A/1 same.wav", "Same", "Anna", number=1)
        song(old / "A/2 touched.wav", "Touched", "Anna", number=2)
        song(old / "A/3 renamed.wav", "Renamed", "Anna", number=3)
        song(old / "A/4 replaced.wav", "Replaced", "Anna", number=4)
        song(old / "A/5 lost.wav", "Lost", "Anna", number=5)
        song(old / "B/untagged.wav", sound=6)
        song(old / "B/twin.wav", "Twin", "Anna", number=7)
        first = Computer(self, "first")
        first.start()
        first.scan(old, 7)
        files = {path.name: str(path) for path in old.rglob("*.wav")}
        for number, path in enumerate(sorted(files.values())):
            first.send("rate", path=path, rating=10 * (number + 1))
        ratings = dict(first.library("SELECT track_path, rating_0_100 FROM user_track_ratings"))
        first.send("track-flags-set", paths=[files["1 same.wav"]], flag="never_radio", on=True)
        first.send("playlist-create", name="Evening",
                   paths=[files[name] for name in ("3 renamed.wav", "1 same.wav", "5 lost.wav", "untagged.wav")])
        first.send("play-file", path=files["1 same.wav"])
        first.wait(lambda: rows(first.profile, "data/history.sqlite", "SELECT 1 FROM play_events"))
        backup = first.json("backup", "create", self.backups)["folder"]
        first.stop()

        # The files as another computer has them: copied, copied without times, sorted
        # into another folder, replaced by another song, lost, and sorted twice.
        (new / "A").mkdir(parents=True)
        shutil.copy2(files["1 same.wav"], new / "A")
        shutil.copy(files["2 touched.wav"], new / "A")
        os.utime(new / "A/2 touched.wav", (1, 1))
        shutil.copy2(files["3 renamed.wav"], new / "03.wav")
        song(new / "A/4 replaced.wav", "Another", "Anna", number=4)
        shutil.copytree(old / "B", new / "B")
        (new / "B/twin.wav").rename(new / "B/twin a.wav")
        shutil.copy2(new / "B/twin a.wav", new / "B/twin b.wav")

        second = Computer(self, "second")
        second.cli("backup", "restore", backup)
        shutil.move(self.home / "anna", self.home / "gone")
        before = second.digest()
        plan = second.json("relocate", old, new)
        self.assertEqual(second.digest(), before, "a preview changed something")
        self.assertEqual(self.verdicts(plan), {
            "1 same.wav": "same_place", "2 touched.wav": "same_place", "untagged.wav": "same_place",
            "3 renamed.wav": "renamed", "4 replaced.wav": "doubtful", "twin.wav": "doubtful", "5 lost.wav": "missing"})
        text = second.cli("relocate", old, new)
        self.assertIn("3 songs found at the same place", text)
        self.assertIn("A/4 replaced.wav: the file has other tags, rated", text)
        self.assertIn("B/twin.wav: several files have the same tags, rated", text)
        self.assertIn("--apply " + plan["code"], text)

        # Nothing is written with another code, without a backup or while the player runs.
        folder = self.home / "before"
        folder.mkdir()
        second.json("relocate", old, new, "--apply", "0" * 12, "--backup", folder, code=1)
        second.cli("relocate", old, new, "--apply", plan["code"], code=2)
        second.json("relocate", old, new, "--apply", plan["code"], "--backup", self.home / "absent", code=1)
        self.assertEqual(second.digest(), before)
        second.start()
        self.assertIn("close the player", second.json(
            "relocate", old, new, "--apply", plan["code"], "--backup", folder, code=1)["error"])
        second.stop()
        self.assertEqual(list(folder.iterdir()), [])

        # The player may have marked songs as missing. That does not change the plan.
        done = second.json("relocate", old, new, "--apply", second.json("relocate", old, new)["code"], "--backup", folder)
        second.cli("backup", "verify", done["backup"])
        moved = {one["from"]: one["to"] for one in done["songs"] if "to" in one}
        self.assertEqual(moved[files["3 renamed.wav"]], str(new / "03.wav"))
        now = dict(second.library("SELECT track_path, rating_0_100 FROM user_track_ratings"))
        self.assertEqual(now, {moved.get(path, path): rating for path, rating in ratings.items()})
        self.assertEqual(second.library("SELECT track_path, never_radio FROM user_track_flags"),
                         [(str(new / "A/1 same.wav"), 1)])
        self.assertEqual(rows(second.profile, "data/playlists.sqlite", "SELECT track_path FROM playlist_items ORDER BY ordinal"),
                         [(str(new / "03.wav"),), (str(new / "A/1 same.wav"),), (files["5 lost.wav"],), (str(new / "B/untagged.wav"),)])
        for path, track in rows(second.profile, "data/history.sqlite", "SELECT track_path, track_json FROM play_events"):
            self.assertEqual((path, json.loads(track)["path"]), (str(new / "A/1 same.wav"),) * 2)
        self.assertEqual(second.library("SELECT path FROM scan_roots"), [(str(new),)])
        (queue,), = rows(second.profile, "state/state.sqlite", "SELECT value FROM settings WHERE key = 'queue.state'")
        track, = json.loads(queue)["tracks"]
        self.assertEqual((track["path"], track["parentDir"]), (str(new / "A/1 same.wav"), str(new / "A")))
        self.assertEqual(sorted(second.library("SELECT path FROM tracks WHERE missing = 1")),
                         sorted((files[name],) for name in ("4 replaced.wav", "5 lost.wav", "twin.wav")))

        # A scan adds the files that were in doubt as new songs and doubles nothing.
        second.start()
        second.scan(new, 10)
        self.assertEqual(sorted(second.library("SELECT path FROM tracks WHERE missing = 0")),
                         sorted((str(path),) for path in new.rglob("*.wav")))
        self.assertEqual(dict(second.library("SELECT track_path, rating_0_100 FROM user_track_ratings")), now)
        second.stop()
        self.assertEqual(self.verdicts(second.json("relocate", old, new)),
                         {"4 replaced.wav": "doubtful", "twin.wav": "doubtful", "5 lost.wav": "missing"})

    def test_folder_that_was_scanned_again(self):
        """What most listeners do first: move the folder, scan it, and find their ratings gone."""
        old, new = self.home / "Music/Old name", self.home / "Music/New name"
        for number, title in enumerate(("One", "Two", "Three", "Four"), 1):
            song(old / f"{title}.wav", title, "Anna", number=number)
        song(self.home / "Music/Other/Five.wav", "Five", "Anna", number=5)
        computer = Computer(self, "only")
        computer.start()
        computer.scan(self.home / "Music", 5)
        for title, rating in (("One", 90), ("Two", 80), ("Three", 70)):
            computer.send("rate", path=str(old / f"{title}.wav"), rating=rating)
        computer.send("playlist-create", name="List", paths=[str(old / "Four.wav")])
        old.rename(new)
        computer.scan(self.home / "Music", 9)
        # One new copy has the same rating again, one has another.
        computer.send("rate", path=str(new / "One.wav"), rating=90)
        computer.send("rate", path=str(new / "Two.wav"), rating=20)
        # The listener cleared the songs that were gone. Their ratings are still there.
        computer.send("library-remove-missing")
        computer.wait(lambda: computer.library("SELECT COUNT(*) FROM tracks") == [(5,)])
        computer.stop()

        plan = computer.json("relocate", old, new)
        self.assertEqual(self.verdicts(plan), {"One.wav": "same_place", "Two.wav": "doubtful",
                                               "Three.wav": "same_place", "Four.wav": "same_place"})
        computer.json("relocate", old, new, "--apply", plan["code"], "--backup", self.backups)
        self.assertEqual(dict(computer.library("SELECT track_path, rating_0_100 FROM user_track_ratings")), {
            str(new / "One.wav"): 90, str(new / "Two.wav"): 20, str(old / "Two.wav"): 80, str(new / "Three.wav"): 70})
        self.assertEqual(computer.library("SELECT COUNT(*), SUM(missing) FROM tracks"), [(5, 0)])
        self.assertEqual(rows(computer.profile, "data/playlists.sqlite", "SELECT track_path FROM playlist_items"),
                         [(str(new / "Four.wav"),)])
        self.assertEqual(computer.library("SELECT path FROM scan_roots"), [(str(self.home / "Music"),)])

    def test_failure_halfway_is_finished_by_a_second_run(self):
        """A folder leaves its source, and the last store refuses the change once."""
        old, new = self.home / "Music/Live", self.home / "Concerts"
        for number in range(1, 4):
            song(old / f"{number}.wav", f"Song {number}", "Anna", number=number)
        song(self.home / "Music/Five.wav", "Five", "Anna", number=5)
        computer = Computer(self, "only")
        computer.start()
        computer.scan(self.home / "Music", 4)
        computer.send("rate", path=str(old / "1.wav"), rating=90)
        computer.send("playlist-create", name="List", paths=[str(old / f"{number}.wav") for number in (3, 1)])
        computer.stop()
        old.rename(new)

        def library(sql):
            with closing(sqlite3.connect(computer.profile / "data/library.sqlite")) as db, db:
                db.execute(sql)
        library("CREATE TRIGGER refuse BEFORE UPDATE OF path ON tracks BEGIN SELECT RAISE(ABORT, 'refused here'); END")
        code = computer.json("relocate", old, new)["code"]
        failed = computer.json("relocate", old, new, "--apply", code, "--backup", self.backups, code=1)
        self.assertIn("refused here", failed["error"])
        self.assertEqual(computer.library("SELECT track_path FROM user_track_ratings"), [(str(old / "1.wav"),)])
        library("DROP TRIGGER refuse")
        plan = computer.json("relocate", old, new)
        self.assertEqual((plan["code"], plan["same_place"]), (code, 3))
        computer.json("relocate", old, new, "--apply", code, "--backup", self.backups)
        self.assertEqual(computer.library("SELECT track_path FROM user_track_ratings"), [(str(new / "1.wav"),)])
        self.assertEqual(rows(computer.profile, "data/playlists.sqlite", "SELECT track_path FROM playlist_items ORDER BY ordinal"),
                         [(str(new / "3.wav"),), (str(new / "1.wav"),)])
        self.assertEqual(computer.library("SELECT path FROM scan_roots ORDER BY path"),
                         [(str(new),), (str(self.home / "Music"),)])
        self.assertIn("no songs", computer.json("relocate", old, new, code=1)["error"])

    def test_refusals(self):
        music = self.home / "Music"
        song(music / "One.wav", "One", "Anna")
        computer = Computer(self, "only")
        computer.json("relocate", music, self.home, code=1)
        computer.start()
        computer.scan(music, 1)
        computer.stop()
        before = computer.digest()
        for arguments, message in (((music, music), "same"), ((music, self.home / "absent"), "not a folder"),
                                   ((self.home / "absent", music), "no songs")):
            self.assertIn(message, computer.json("relocate", *arguments, code=1)["error"])
        self.assertEqual(computer.digest(), before)


if __name__ == "__main__":
    unittest.main(verbosity=2)
