"""Check the public storage diagnostic without a display or running services."""
import fcntl
import gzip
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import unittest

CLI = Path(sys.argv.pop(1)).resolve()
FIXTURES = Path(__file__).resolve().parent / "domain/fixtures"


class StorageCheck(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="storage-cli-")
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name)
        self.profile = self.home / "profile"
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("MUZAITEN_", "XDG_", "DISPLAY", "WAYLAND_DISPLAY"))}
        self.env.update(HOME=str(self.home), MUZAITEN_STATE_ROOT=str(self.profile),
                        MUZAITEN_DEMO_SILENT_AUDIO="1", QT_QPA_PLATFORM="invalid-for-storage-check")

    def check(self, code, *args, phase="preflight", **env):
        result = subprocess.run([CLI, "gui", "--check-storage", *args], cwd=self.home,
                                env=self.env | env, capture_output=True, text=True, timeout=15)
        ok = code != "storage_unavailable"
        self.assertEqual(result.returncode, 0 if ok else 2, result)
        self.assertEqual(len(result.stdout.splitlines()), 1, result)
        report = json.loads(result.stdout)
        issues = report["issues"]
        self.assertEqual(report, {"schema": "muzaiten-storage-health/1", "phase": phase,
                                  "code": code, "ok": ok, "issues": issues})
        for issue in issues:
            self.assertEqual(set(issue), {"store", "path", "error", "required"})
            self.assertTrue(issue["error"])
        return issues

    def test_empty_profile_creates_only_directories(self):
        self.assertEqual(self.check("ready"), [])
        self.assertTrue((self.profile / "data").is_dir())
        self.assertFalse([p for p in self.profile.rglob("*") if not p.is_dir()])

    def test_runtime_start_follows_the_start_that_won(self):
        state = self.profile / "state"
        sockets = self.home / "run"
        for directory in (state, sockets):
            directory.mkdir(mode=0o700, parents=True)
        launched = self.home / "launched"
        pause = threading.Event().wait
        loser = self.home / "loser"
        loser.write_text('#!/bin/sh\n: > "$HOME/launched"\n')
        loser.chmod(0o700)
        name = hashlib.sha1(str(state).encode()).hexdigest()[:8]
        command = [CLI, "--json", "runtime", "start", "--timeout", "10000"]
        env = self.env | {"XDG_RUNTIME_DIR": str(sockets), "MUZAITEN_RUNTIME_BINARY": str(loser)}
        with (state / "muzaiten.lock").open("w") as lock, socket.socket(socket.AF_UNIX) as server:
            fcntl.flock(lock, fcntl.LOCK_EX)
            lock.write("1\nmuzaiten-runtime\nhost\nmachine\nboot\nruntime\n")
            lock.flush()
            start = subprocess.Popen(command, cwd=self.home, env=env, stdout=subprocess.PIPE, text=True)
            while start.poll() is None and not launched.exists():
                pause(0.01)
            pause(0.3)  # The other player opens its socket after the one started here is gone.
            server.bind(str(sockets / f"muzaiten-{name}.sock"))
            server.settimeout(5)
            server.listen()
            try:
                with server.accept()[0] as peer, peer.makefile("rb") as stream:
                    stream.readline()
                    peer.sendall(json.dumps({"ok": True, "pid": 1, "headless": True, "generation": "",
                                             "startup_complete": True}).encode() + b"\n")
            except TimeoutError:
                pass
            output = start.communicate(timeout=15)[0]
            reply = json.loads(output)
            self.assertEqual((start.returncode, reply.get("started"), reply.get("already_running")),
                             (0, False, True), output)
        (sockets / f"muzaiten-{name}.sock").unlink()
        alone = subprocess.run(command, cwd=self.home, env=env, capture_output=True, text=True, timeout=5)
        self.assertEqual((alone.returncode, json.loads(alone.stdout)["error"]),
                         (1, "muzaiten-runtime exited before becoming ready"))
        # Work on the closed library holds the same lock, and no player follows it.
        with (state / "muzaiten.lock").open("w") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            lock.write("1\nmuzaiten\nhost\nmachine\nboot\n")
            lock.flush()
            busy = subprocess.run(command, cwd=self.home, env=env, capture_output=True, text=True, timeout=5)
        self.assertEqual((busy.returncode, json.loads(busy.stdout)["error"]),
                         (1, "muzaiten-runtime exited before becoming ready"))

    def test_optional_cache_failure(self):
        artwork = self.profile / "cache/artwork.sqlite"
        artwork.parent.mkdir(parents=True)
        artwork.write_bytes(b"invalid artwork cache")
        issue, = self.check("degraded")
        self.assertEqual(issue["store"], "artwork")
        self.assertEqual(issue["path"], str(artwork))
        self.assertIs(issue["required"], False)
        self.assertEqual(artwork.read_bytes(), b"invalid artwork cache")

    def test_required_store_uses_command_line_profile(self):
        root = self.home / "explicit root"
        library = root / "custom data/library.sqlite"
        library.parent.mkdir(parents=True)
        library.write_bytes(b"invalid library")
        issue, = self.check("storage_unavailable", "--state-root", root, "--data-dir", library.parent)
        self.assertEqual(issue["store"], "library")
        self.assertEqual(issue["path"], str(library))
        self.assertIs(issue["required"], True)
        self.assertFalse(self.profile.exists())
        self.assertEqual(list(root.rglob("*.sqlite")), [library])
        self.assertEqual(library.read_bytes(), b"invalid library")

    def test_missing_selection_refuses_before_preflight(self):
        issue, = self.check("storage_unavailable", phase="selection", MUZAITEN_STORE_GENERATION="selected")
        self.assertEqual(issue["store"], "generation")
        self.assertEqual(issue["path"], str(self.profile))
        self.assertIn("No selected store generation", issue["error"])
        self.assertIs(issue["required"], True)
        self.assertFalse(self.profile.exists())

    def core_pair(self):
        generation = json.loads((FIXTURES / "pair-r5-v7.json").read_text())["sources"]["generation"]
        data = self.profile / "data"
        pair = data / "generations" / generation
        for directory in (self.profile, data, pair.parent, pair):
            directory.mkdir(mode=0o700)
        for name in ("core.sqlite", "history.sqlite"):
            (pair / name).write_bytes(gzip.decompress((FIXTURES / f"{name}.r5-v7-sources.gz").read_bytes()))
            (pair / name).chmod(0o600)
        return generation

    def test_runtime_start_refuses_a_player_on_the_other_storage(self):
        core = self.core_pair()
        sockets = self.home / "run"
        sockets.mkdir(mode=0o700)
        name = hashlib.sha1(str(self.profile / "state").encode()).hexdigest()[:8]
        for running, selected in ((core, core), ("", "legacy"), ("", core), (core, "legacy")):
            with self.subTest(running=running, selected=selected), socket.socket(socket.AF_UNIX) as server:
                endpoint = sockets / f"muzaiten-{name}.sock"
                endpoint.unlink(missing_ok=True)
                server.bind(str(endpoint))
                server.settimeout(10)
                server.listen()

                def answer():
                    with server.accept()[0] as peer, peer.makefile("rb") as stream:
                        stream.readline()
                        peer.sendall(json.dumps({"ok": True, "pid": 1, "headless": True,
                                                 "generation": running}).encode() + b"\n")

                player = threading.Thread(target=answer)
                player.start()
                result = subprocess.run([CLI, "--json", "runtime", "start"], cwd=self.home, capture_output=True,
                                        env=self.env | {"XDG_RUNTIME_DIR": str(sockets),
                                                        "MUZAITEN_STORE_GENERATION": selected},
                                        text=True, timeout=15)
                player.join()
                reply = json.loads(result.stdout)
                if running == ("" if selected == "legacy" else selected):
                    self.assertEqual((result.returncode, reply["already_running"]), (0, True), result)
                else:
                    self.assertEqual((result.returncode, reply["ok"]), (1, False), result)
                    self.assertIn("different store generation", reply["error"])

    def test_explicit_generation_skips_legacy_history_and_playlists(self):
        generation = self.core_pair()
        data = self.profile / "data"
        for name in ("playlists.sqlite", "history.sqlite"):
            (data / name).write_bytes(b"invalid legacy store")
        before = {p: p.read_bytes() for p in data.rglob("*.sqlite")}
        self.assertEqual(self.check("ready", MUZAITEN_STORE_GENERATION=generation), [])
        issues = self.check("storage_unavailable", MUZAITEN_STORE_GENERATION="legacy")
        self.assertEqual({i["store"] for i in issues if i["required"]}, {"playlists", "history"})
        self.assertEqual({p: p.read_bytes() for p in data.rglob("*.sqlite")}, before)


if __name__ == "__main__":
    unittest.main()
