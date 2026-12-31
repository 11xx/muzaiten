"""Run with tools/test-session BUILD python3 -IB tests/check_backup_cli.py ABSOLUTE_CLI."""
from contextlib import closing
import json
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess as sp
import sys
import tempfile
import threading
import time
import unittest
import wave

if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR")) != (
        "/tmp/home", "/tmp/profile", "/tmp/run"):
    sys.exit("Run inside tools/test-session.")
CLI = Path(sys.argv.pop(1)).resolve()


def rows(root, store, sql):
    with closing(sqlite3.connect(f"file:{root}/{store}?mode=ro", uri=True)) as db:
        return db.execute(sql).fetchall()


class Backup(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="backup-cli-")
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.profile = self.home / "profile"
        self.folder = self.home / "backups"
        self.folder.mkdir()
        self.env = os.environ | {"MUZAITEN_STATE_ROOT": str(self.profile)}

    def cli(self, *args, root=None, code=0, env=None):
        env = self.env | (env or {}) | ({"MUZAITEN_STATE_ROOT": str(root)} if root else {})
        result = sp.run([CLI, "--json", *map(str, args)], env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, code, result)
        return json.loads(result.stdout) if result.stdout else {}

    def start(self):
        info = self.cli("runtime", "start")
        self.addCleanup(self.cli, "runtime", "stop")
        peer = socket.socket(socket.AF_UNIX)
        self.addCleanup(peer.close)
        peer.settimeout(20)
        peer.connect(info["runtime_socket"])
        stream = peer.makefile("rb")
        self.addCleanup(stream.close)
        serial = 0

        def send(command, **args):
            nonlocal serial
            serial += 1
            peer.sendall(json.dumps({"command": command, "args": args, "request_id": serial}).encode() + b"\n")
            while True:
                reply = json.loads(stream.readline())
                if reply.get("request_id") == serial:
                    return reply
        return send

    def make_library(self, send, songs=6):
        music = self.home / "music"
        music.mkdir()
        for number in range(songs):
            with wave.open(str(music / f"song {number}.wav"), "wb") as song:
                song.setparams((1, 2, 8000, 0, "NONE", ""))
                song.writeframes(bytes([number, 0]) * 8000)
        self.assertTrue(send("library-scan-start", root=str(music))["ok"])
        deadline = time.monotonic() + 15
        while not (self.profile / "data/library.sqlite").exists() or rows(
                self.profile, "data/library.sqlite", "SELECT COUNT(*) FROM tracks") != [(songs,)]:
            self.assertLess(time.monotonic(), deadline, "scan did not finish")
            time.sleep(.1)
        return sorted(str(p) for p in music.iterdir())

    def test_live_backup_and_restore(self):
        send = self.start()
        paths = self.make_library(send)
        self.assertTrue(send("rate", rating=90, path=paths[0])["ok"])
        self.assertTrue(send("playlist-create", name="Evening", paths=paths[:3])["ok"])
        (self.profile / "config").mkdir(exist_ok=True)
        (self.profile / "config/keybindings.dsl").write_text("# mine\n")
        made = self.cli("backup", "create", self.folder)
        backup = Path(made["folder"])
        self.assertEqual(os.stat(backup).st_mode & 0o777, 0o700)
        self.assertFalse([p for p in backup.rglob("*") if p.is_file() and p.stat().st_mode & 0o077])
        self.assertFalse([p for p in backup.rglob("*") if p.name.endswith(("-wal", "-shm", "-journal"))])
        self.assertIn("music files", made["not_included"])

        # The player still accepts changes, and they stay out of the finished backup.
        self.assertTrue(send("playlist-create", name="Later", paths=paths[:1])["ok"])
        self.assertTrue(self.cli("backup", "verify", backup)["ok"])

        other = self.home / "other"
        restored = self.cli("backup", "restore", backup, root=other)
        self.assertFalse(restored["sending_listens"])
        self.assertEqual(rows(other, "data/library.sqlite", "SELECT track_path, rating_0_100 FROM user_track_ratings"),
                         [(paths[0], 90)])
        for sql in ("SELECT path FROM tracks ORDER BY path",
                    "SELECT track_path, rating_0_100 FROM user_track_ratings ORDER BY track_path"):
            self.assertEqual(rows(other, "data/library.sqlite", sql), rows(backup, "data/library.sqlite", sql))
        self.assertEqual(rows(other, "data/playlists.sqlite", "SELECT name FROM playlists"), [("Evening",)])
        self.assertEqual(rows(other, "data/playlists.sqlite", "SELECT COUNT(*) FROM playlist_items"), [(3,)])
        self.assertEqual((other / "config/keybindings.dsl").read_text(), "# mine\n")
        self.assertEqual(rows(other, "data/library.sqlite",
                              "SELECT value FROM app_settings WHERE key = 'scrobble.offline'"), [("true",)])
        check = sp.run([CLI, "gui", "--check-storage"], env=self.env | {"MUZAITEN_STATE_ROOT": str(other)},
                       capture_output=True, text=True, timeout=15)
        self.assertEqual(json.loads(check.stdout)["code"], "ready", check)

        # A second run finds its own files. A changed profile is left alone.
        self.cli("backup", "restore", backup, root=other)
        (other / "config/keybindings.dsl").write_text("# changed\n")
        self.assertIn("exists", self.cli("backup", "restore", backup, root=other, code=1)["error"])
        self.assertEqual((other / "config/keybindings.dsl").read_text(), "# changed\n")
        self.assertFalse([p for p in other.rglob(".restore-*")])

    def test_daily_backup_into_the_chosen_folder(self):
        send = self.start()
        paths = self.make_library(send)
        self.assertTrue(send("rate", rating=70, path=paths[1])["ok"])
        mine = Path(self.cli("backup", "create", self.folder)["folder"])

        def status(ready):
            deadline = time.monotonic() + 20
            while True:
                found = send("checkpoints-list").get("recovery_status", {})
                if ready(found):
                    return found
                self.assertLess(time.monotonic(), deadline, found)
                time.sleep(.1)

        self.assertEqual(status(lambda s: True), {})
        self.assertTrue(send("recovery-folder-set", path=str(self.folder))["ok"])
        self.assertTrue(status(lambda s: s.get("backup_at"))["current"])
        self.assertNotIn("message", send("checkpoints-list"))
        own, = (self.folder / "Muzaiten Backups").iterdir()
        first, = own.iterdir()
        self.cli("backup", "verify", first)
        self.assertEqual(rows(first, "data/library.sqlite", "SELECT rating_0_100 FROM user_track_ratings"), [(70,)])

        # Choosing the folder again makes no second one on the same day.
        self.assertTrue(send("recovery-folder-set", path=str(self.folder))["ok"])
        status(lambda s: s.get("backup_at") and not s["busy"])
        self.assertEqual(list(own.iterdir()), [first])

        # Old ones go, but only from the directory of this profile, and only backups.
        for day in range(1, 29):
            shutil.copytree(first, own / f"muzaiten-backup-202402{day:02}-120000")
        foreign = self.folder / "Muzaiten Backups/other-12345678/muzaiten-backup-20240101-120000"
        shutil.copytree(first, foreign)
        (own / "notes").mkdir()
        (own / "muzaiten-backup-20240101-120000").mkdir()
        shutil.rmtree(first)
        self.assertTrue(send("recovery-folder-set", path=str(self.folder))["ok"])
        self.assertEqual(status(lambda s: s.get("backups"))["backups"], 9)
        names = sorted(p.name for p in own.iterdir())
        self.assertEqual(names[:2], ["muzaiten-backup-20240101-120000", "muzaiten-backup-20240211-120000"], names)
        self.assertEqual(names[2:9], ["muzaiten-backup-20240218-120000"]
                         + [f"muzaiten-backup-202402{day}-120000" for day in range(23, 29)], names)
        self.assertEqual(names[-1], "notes")
        self.assertTrue(foreign.exists() and mine.exists())

        # A folder that is gone is reported, and an empty choice switches it off.
        self.folder.rename(self.home / "unplugged")
        self.assertIn("not there", status(lambda s: s.get("unavailable") or self.look_again(send))["error"])
        self.assertTrue(send("recovery-folder-set", decline=True)["ok"])
        self.assertEqual(status(lambda s: True), {})

    def look_again(self, send):
        """A look runs once an hour, so choose a folder that exists for the choice only."""
        self.folder.mkdir()
        self.assertTrue(send("recovery-folder-set", path=str(self.folder))["ok"])
        self.folder.rmdir()
        time.sleep(1.5)

    def test_refusals_leave_nothing_behind(self):
        self.assertIn("no library", self.cli("backup", "create", self.folder, code=1)["error"])
        send = self.start()
        self.make_library(send, 2)
        self.assertIn("outside", self.cli("backup", "create", self.profile / "data", code=1)["error"])
        self.assertIn("existing folder", self.cli("backup", "create", self.home / "absent", code=1)["error"])
        self.assertEqual(list(self.folder.iterdir()), [])

        # A stage from a killed run is replaced.
        (self.folder / ".muzaiten-backup.partial/data").mkdir(parents=True)
        (self.folder / ".muzaiten-backup.partial/data/library.sqlite").write_bytes(b"half")
        backup = Path(self.cli("backup", "create", self.folder)["folder"])
        self.assertEqual(list(self.folder.iterdir()), [backup])

        for name, damage in {
                "changed": lambda d: (d / "data/library.sqlite").write_bytes(b"x"),
                "missing": lambda d: (d / "data/history.sqlite").unlink(),
                "unfinished": lambda d: (d / "manifest.json").unlink(),
                "escaping": lambda d: (d / "manifest.json").write_text(
                    (d / "manifest.json").read_text().replace("data/history.sqlite", "data/../../history.sqlite"))}.items():
            with self.subTest(name):
                copy = self.home / name
                shutil.copytree(backup, copy)
                damage(copy)
                self.cli("backup", "verify", copy, code=1)
                target = self.home / f"{name}-target"
                self.cli("backup", "restore", copy, root=target, code=1)
                self.assertFalse([p for p in target.rglob("*") if p.is_file()] if target.exists() else [])

    def test_backups_during_changes(self):
        send = self.start()
        paths = self.make_library(send)
        done = threading.Event()
        failures = []

        def change():
            number = 0
            while not done.is_set():
                number += 1
                reply = send("playlist-create", name=f"List {number}", paths=paths)
                if not reply.get("ok"):
                    failures.append(reply)
                    return
        writer = threading.Thread(target=change)
        writer.start()
        try:
            for _ in range(5):
                backup = Path(self.cli("backup", "create", self.folder)["folder"])
                self.cli("backup", "verify", backup)
                # The player adds the songs in a second commit, so a new list can be empty but never half full.
                partial = rows(backup, "data/playlists.sqlite",
                               "SELECT p.name FROM playlists p LEFT JOIN playlist_items i ON i.playlist_id = p.id "
                               "GROUP BY p.id HAVING COUNT(i.id) NOT IN (0, 6)")
                self.assertEqual(partial, [])
        finally:
            done.set()
            writer.join()
        self.assertEqual(failures, [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
