"""Create a library on Core in an empty profile, use it, restore it, and refuse a profile that holds anything."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, contextmanager
import fcntl
import hashlib
import http.server
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import subprocess
import sys
import threading
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "bridge"))
import check_playable_at_once as base

CALLER, FAULTS, HOLD = (Path(sys.argv.pop(1)).resolve() for _ in range(3))
until = base.until
ONE, TWO, THREE = "Morning Tide", "Harbour Lights", "Low Water"


@contextmanager
def scrobbler():
    listens = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            if body.get("listen_type") != "playing_now":
                listens.extend(row["track_metadata"]["track_name"] for row in body["payload"])
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b'{"status":"ok"}')

    with http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as service:
        threading.Thread(target=service.serve_forever, daemon=True).start()
        yield f"http://127.0.0.1:{service.server_port}/1", listens
        service.shutdown()


class Profile(unittest.TestCase):
    """An empty profile. `ordinary` keeps the four directories apart, as an installation has them."""
    ordinary = False

    def setUp(self):
        self.trial = Path(self.enterContext(base.tempfile.TemporaryDirectory(prefix="new-")))
        self.env, root, self.socket = base.isolated_env(self.trial)
        self.data, self.state = root / "data", root / "state"
        if self.ordinary:
            del self.env["MUZAITEN_STATE_ROOT"]
            self.data, self.state = self.trial / "xdg-data/muzaiten", self.trial / "xdg-state/muzaiten"
        else:
            root.chmod(0o700)
        self.socket = self.socket_of(self.state)
        self.root = root
        self.generations = self.data / "generations"
        self.media = self.trial / "music"

    def socket_of(self, state):
        return self.trial / "run" / f"muzaiten-{hashlib.sha1(str(state).encode()).hexdigest()[:8]}.sock"

    def run_tool(self, *command, expected=0, generation="core", **changes):
        env = dict(self.env, MUZAITEN_STORE_GENERATION=generation, **changes)
        if generation is None:
            del env["MUZAITEN_STORE_GENERATION"]
        result = subprocess.run([str(part) for part in command], env=env, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, expected, (command, result.stdout, result.stderr))
        return result.stdout + result.stderr

    def cli(self, *arguments, **options):
        return self.run_tool(base.CTL, *arguments, **options)

    def start(self, **options):
        """The player starts, opens its library and quits."""
        return self.run_tool(base.APP, "--startup-probe", **options)

    @contextmanager
    def runtime(self, generation="core", root=None):
        env, address = dict(self.env), self.socket
        if generation:
            env["MUZAITEN_STORE_GENERATION"] = generation
        if root:
            env["MUZAITEN_STATE_ROOT"], address = str(root), self.socket_of(root / "state")
        with (self.trial / "runtime.log").open("ab") as log:
            process = subprocess.Popen(base.wrap_dbus([str(base.APP)]), env=env, stdout=log, stderr=log)
            try:
                base.wait_for_runtime_ready(address, process, timeout=20)
                with base.UnixJsonClient(str(address), timeout=20) as client:
                    session = base.Session(self, client)
                    session.ask("hello", client_id="listener", actor_id="listener", access_tier="admin")
                    session.ask("subscribe", domains=["notices", "playback"])
                    yield session
                    session.ask("runtime-shutdown")
                self.assertEqual(process.wait(timeout=20), 0)
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=10)

    def created(self):
        """The one generation that a finished creation leaves, with nothing of its stage."""
        generation, = (path for path in self.generations.iterdir() if path.is_dir())
        self.assertEqual({path.name for path in self.generations.iterdir()},
                         {generation.name, generation.name + ".lock", "selected.cbor"})
        self.assertTrue((generation / "new-installation.cbor").is_file())
        return generation

    def tree(self):
        return {str(path.relative_to(self.trial)): path.is_file() and path.read_bytes()
                for path in self.trial.rglob("*") if "run" not in path.parts}


class NewLibrary(Profile):
    def told_once_about_failed_copies(self):
        """Copies failed while no window was open. The first window hears of it, the next one does not."""
        choice, = (path for path in self.trial.rglob("recovery-*.json") if "copies" not in path.parts)
        with self.runtime() as listener:
            version = listener.ask("runtime-info")["version"]
        saved = json.loads(choice.read_text())
        later = int(time.time() * 1000) + 1_800_000
        saved.update(wait=1_800_000, nextCopy=later,
                     failures=dict(count=3, version=version, reason="The folder is full.", lasting=False))
        choice.write_text(json.dumps(saved))
        failed = lambda event: "The automatic copy of your library failed." in json.dumps(event)
        with self.runtime() as listener:
            self.assertIsNotNone(listener.client.read_event(failed, timeout=10), listener.client.events)
        with self.runtime() as listener:
            self.assertIsNone(listener.client.read_event(failed, timeout=3))

    def test_listen_quit_and_start_again(self):
        self.assertIn("no Core library yet", self.cli("genre-alias", "list", expected=1))
        self.assertFalse(self.data.exists())
        shared = dict(artist="The Quay", album_artist="The Quay", album="Coastline", genre="Folk")
        paths = {}
        for number, title in enumerate((ONE, TWO, THREE), 1):
            paths[title] = self.media / f"{number}.flac"
            base.song(paths[title], 330 * number, title=title, track=number, **shared)
        folder = self.trial / "copies"
        folder.mkdir(mode=0o700)

        with scrobbler() as (endpoint, listens):
            with self.runtime() as listener:
                generation = self.created()
                self.assertEqual(listener.ask("status")["generation"], generation.name)
                status = listener.ask("legacy-adoption-status")
                self.assertEqual((status["adopted"], status["legacy_bridge"], status["legacy_detected"]), (True, False, False))
                self.assertEqual({row["from"]: row["to"] for row in listener.ask("genre-curation-status")["aliases"]},
                                 {"clássica": "classical", "classique": "classical"})
                listener.ask("library-roots-add", path=str(self.media))
                listener.scan(root=str(self.media))
                self.assertEqual(set(listener.tracks()), set(paths))
                self.assertEqual(listener.found("harbour"), {TWO})
                # A plain-text sign-in would leave with the settings, so this one is kept in memory.
                listener.ask("scrobbler-add", kind="custom", name="Loopback", endpoint=endpoint, token="fixture",
                             backend="memory", enabled=True)
                listener.ask("scrobblers-set-threshold", scrobble_percent=10, scrobble_min_secs=1)
                listener.ask("play-file", path=str(paths[ONE]))
                listener.playing(ONE)
                until(lambda: listens == [ONE], "the scrobble")
                listener.ask("rate", path=str(paths[TWO]), rating=80)
                until(lambda: listener.tracks()[TWO].get("rating") == 80, "the rating")
                key = {"core_id": listener.ask("playlist-create", name="Evening")["core_id"]}
                listener.ask("playlist-add-items", **key, paths=[str(paths[TWO]), str(paths[ONE])])
                until(lambda: len(listener.playlist()[1]) == 2, "the playlist")
                self.assertEqual(listener.ask("start-radio", path=str(paths[THREE]))["radio"], "started")
                listener.playing(THREE)
                listener.ask("stop-radio")
                listener.ask("radio-profile-edit", action="create", name="Late")
                listener.ask("scrobblers-set-offline", offline=True)
                listener.ask("queue-replace", paths=[str(paths[THREE]), str(paths[ONE])], play=False)
                listener.ask("recovery-folder-set", path=str(folder))
                until(lambda: listener.ask("checkpoints-list")["checkpoints"], "a recovery point")
            for path in (self.data, self.generations, *self.generations.rglob("*")):
                self.assertFalse(path.stat().st_mode & 0o077, path)

            # An ordinary profile opens what is selected. An explicit root still has to name it.
            for request in ("core", None if self.ordinary else "selected"):
                with self.runtime(request) as listener:
                    self.assertEqual(listener.ask("status")["generation"], generation.name)
                    self.assertEqual({title: row.get("rating") for title, row in listener.tracks().items()},
                                     {ONE: None, TWO: 80, THREE: None})
                    self.assertEqual([row["title"] for row in listener.playlist()[1]], [TWO, ONE])
                    self.assertEqual([row["title"] for row in listener.queue()][:2], [THREE, ONE])
                    self.assertEqual(listener.ask("radio-profiles-list")["active_profile"], "Late")
                    self.assertGreaterEqual(listener.ask("history-stats")["total_listens"], 1)
                    listener.ask("play-file", path=str(paths[TWO]))
                    listener.playing(TWO)
            self.assertEqual(self.created(), generation)
            self.assertEqual(listens.count(ONE), 1)
            self.told_once_about_failed_copies()

        for command in ("inspect", "go-back", "facts", "relink-preview", "reconcile-identities"):
            for request in ("core", "legacy"):
                self.assertIn("created new and never upgraded",
                              self.cli("--json", "legacy-bridge", command, generation=request, expected=2))
        self.assertIn("created new and never upgraded", self.cli("legacy-bridge", "go-back", "--preview", expected=2))

        self.restore(generation.name)

    def restore(self, generation):
        """A recovery point opens as a new profile, and in the profile that it came from."""
        archive = self.trial / "archive"
        archive.mkdir(mode=0o700)
        saved = json.loads(self.cli("checkpoint", "advance", archive))
        tip = saved["segments"][-1]
        choice = (archive, saved["installation"], saved["core_origin"], saved["history_origin"], tip["generation"], tip["sha256"])
        vault = self.trial / "restored"
        vault.mkdir(mode=0o700)
        copy = vault / "profile"
        self.cli("checkpoint", "restore", *choice, copy, "copy", "--own-library")
        self.cli("genre-alias", "set", "late", "folk")
        before = json.loads(self.cli("--json", "genre-alias", "list"))
        target = "--ordinary" if self.ordinary else self.root
        elsewhere = {} if self.ordinary else {"MUZAITEN_STATE_ROOT": str(self.trial / "elsewhere")}
        self.assertEqual(json.loads(self.cli("checkpoint", "preview", *choice, target, generation="legacy", **elsewhere))
                         ["prior_generation"], generation)
        successors = [generation]
        for operation in ("first", "second"):
            activated = json.loads(self.cli("checkpoint", "activate", *choice, target, successors[-1], operation,
                                            "--own-library", generation="legacy", **elsewhere))
            successors.append(activated["installed"]["installation"])
        for root, request in ((None, "core"), (copy, "selected")):
            with self.runtime(request, root) as listener:
                self.assertEqual(listener.ask("status")["generation"] == successors[-1], root is None)
                aliases = listener.ask("genre-curation-status")["aliases"]
                self.assertEqual(len(aliases), len(before) - 1)
                if root:
                    listener.ask("library-roots-add", path=str(self.media))
                # A recovery point does not say where the files are.
                listener.scan(root=str(self.media))
                self.assertEqual({title: row.get("rating") for title, row in listener.tracks().items()},
                                 {ONE: None, TWO: 80, THREE: None})
                self.assertEqual([row["title"] for row in listener.playlist()[1]], [TWO, ONE])
        self.assertIn("never upgraded", self.cli("legacy-bridge", "go-back", expected=2))
        self.assertNotIn("never upgraded", self.cli("legacy-bridge", "go-back", expected=2, generation="legacy",
                                                    MUZAITEN_STATE_ROOT=str(copy)))
        # The lineage ends at the receipt of the new installation.
        receipt = self.generations / generation / "new-installation.cbor"
        content = receipt.read_bytes()
        for damaged in (content[:-1], content.replace(b"new-", b"old-"), None):
            receipt.unlink() if damaged is None else receipt.write_bytes(damaged)
            self.start(expected=2)
        receipt.write_bytes(content)
        receipt.chmod(0o600)
        self.start()


class NewOrdinaryLibrary(NewLibrary):
    ordinary = True


class Refusals(Profile):
    def refuses(self, *named):
        before = self.tree()
        said = self.start(expected=2)
        for name in named:
            self.assertIn(str(name), said)
        after = self.tree()
        self.assertEqual([path for path in after if path not in before and not (self.trial / path).is_dir()], [])
        self.assertEqual({path: after[path] for path in before}, before)

    def test_nothing_is_created_beside_anything_that_could_be_a_library(self):
        places = {self.data: ("library.sqlite-wal", "playlists.sqlite-wal", "history.sqlite-journal", "legacy-return.json",
                              "go-back-20270101-000000", "legacy-upgrade", "generations/.legacy-adoption.json",
                              "generations/.legacy-rollback.cbor", "generations/unknown", "generations/.muzaiten-restore.owner"),
                  self.state: ("state.sqlite-shm", "scrobble-delivery.sqlite", "go-back-20270101-000000")}
        if not self.ordinary:
            places[self.root] = ("checkpoint-restore.cbor",)
        for directory, names in places.items():
            for name in names:
                with self.subTest(name):
                    found = directory / name
                    found.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                    found.write_bytes(b"")
                    found.chmod(0o600)
                    self.refuses(*() if name.endswith(".owner") else (found,))
                    found.unlink()
        with self.subTest("dangling link"):
            link = self.data / "library.sqlite"
            link.symlink_to(self.trial / "unplugged/library.sqlite")
            self.refuses(link)
            link.unlink()
        for directory in (self.data, self.state, self.generations):
            for mode in (0o000, 0o100):
                with self.subTest("unreadable", directory=directory.name, mode=mode):
                    directory.mkdir(exist_ok=True)
                    directory.chmod(mode)
                    self.start(expected=2)
                    directory.chmod(0o700)
        self.start()
        self.created()

    def test_an_upgrade_leaves_a_new_library_as_it_is(self):
        self.start()
        self.created()
        before = self.tree()
        for arguments in (("upgrade", "--check"), ("upgrade",)):
            for generation in ("core", None):
                with self.subTest(arguments, generation=generation):
                    said = json.loads(self.cli("--json", "legacy-bridge", *arguments, generation=generation))
                    self.assertEqual((said["status"], said.get("reason", "")), ("already-on-core", ""), said)
                    self.assertEqual(self.tree(), before)
        self.start()
        self.created()

    def test_a_lost_selection_is_not_an_empty_profile(self):
        self.start()
        (self.generations / "selected.cbor").unlink()
        self.refuses()
        before = self.tree()
        for arguments in (("upgrade", "--check"), ("upgrade",)):
            self.cli("--json", "legacy-bridge", *arguments, expected=1)
            self.assertEqual({path for path in self.tree() if path not in before}, set())
            self.assertEqual({path: self.tree()[path] for path in before}, before)
        self.start(expected=2, generation=None if self.ordinary else "selected")

    def test_the_default_stays_with_the_older_storage(self):
        self.start(generation=None)
        self.assertTrue((self.data / "playlists.sqlite").is_file())
        self.assertFalse(self.generations.exists())
        self.generations.mkdir(mode=0o700)
        (self.generations / "notes").write_text("no generation")
        self.start(generation=None)
        self.generations.chmod(0o100)
        self.start(generation=None, expected=2 if self.ordinary else 0)
        self.generations.chmod(0o700)
        self.refuses("needs an upgrade first")

    def test_an_unfinished_file_that_is_linked_stays_as_it_is(self):
        self.start()
        self.created()
        stores = self.data / "library.sqlite", self.state / "state.sqlite", self.state / "scrobble-delivery.sqlite"
        copy = self.trial / "copy.sqlite"

        def link(path):
            path.rename(copy)
            os.link(copy, path)

        def alias(path):
            path.rename(copy)
            path.symlink_to(copy)

        for store in stores:
            journal = store.with_name(store.name + "-journal")
            for name, linked, how in (("hard link", store, link), ("symbolic link", store, alias), ("journal", journal, link)):
                with self.subTest(store.name, linked=name):
                    kept = {path: path.read_bytes() for path in stores}
                    # A closed file in the mode that a first start leaves, with a journal beside it.
                    for path in stores:
                        path.unlink()
                        with closing(sqlite3.connect(path)) as written:
                            written.executescript("CREATE TABLE first(value); DROP TABLE first")
                        path.chmod(0o600)
                        path.with_name(path.name + "-journal").write_bytes(bytes(512))
                        path.with_name(path.name + "-journal").chmod(0o600)
                    how(linked)
                    before = self.tree()
                    self.start(expected=2)
                    self.start(expected=2, generation="selected")
                    self.assertEqual({path: self.tree()[path] for path in before}, before)
                    copy.unlink()
                    for path in stores:
                        path.unlink(missing_ok=True)
                        path.with_name(path.name + "-journal").unlink(missing_ok=True)
                        path.write_bytes(kept[path])
                        path.chmod(0o600)
        self.start()


class OrdinaryRefusals(Refusals):
    ordinary = True

    def stop(self, step):
        """A creation stopped at this step, in this profile."""
        for directory in (self.root, *(self.root / name for name in ("data", "state", "cache", "config")), self.data):
            directory.mkdir(mode=0o700, parents=True, exist_ok=True)
        killed = subprocess.run([CALLER, "create-phase", self.root, step], env=self.env, timeout=30)
        self.assertEqual(killed.returncode, -signal.SIGKILL)
        (self.root / "data/generations").rename(self.generations)

    def test_only_a_creation_that_was_never_published_makes_way_for_the_older_storage(self):
        for step in ("after-receipt-publish", "after-stage-promote"):
            with self.subTest(step):
                self.stop(step)
                self.start(generation=None)
                self.assertTrue((self.data / "playlists.sqlite").is_file())
                shutil.rmtree(self.data)
        # Quarantined by the creation after it, before the record says so and after.
        for step in ("after-reclaim-quarantine", "after-reclaim-owner-marked"):
            with self.subTest(step):
                self.stop("after-stage-promote")
                self.generations.rename(self.root / "data/generations")
                self.stop(step)
                self.start(generation=None)
                shutil.rmtree(self.data)

        self.stop("after-stage-promote")
        record, staged = self.generations / ".muzaiten-restore.owner", self.generations / ".selected.cbor.tmp"
        sound, pointer = record.read_bytes(), staged.read_bytes()
        other = pointer.replace(b"localgen_0", b"localgen_1")
        self.assertNotEqual(other, pointer)
        for name, owner, selection in (("published, then lost", sound, None), ("another library staged", sound, other),
                                       ("empty record", b"", pointer), ("damaged record", sound[:-1], pointer),
                                       ("no record", None, pointer)):
            with self.subTest(name):
                for path, content in ((record, owner), (staged, selection)):
                    path.unlink(missing_ok=True)
                    if content is not None:
                        path.write_bytes(content)
                        path.chmod(0o600)
                before = self.tree()
                self.assertIn("selection of this profile's library is missing", self.start(generation=None, expected=2))
                self.assertFalse((self.data / "playlists.sqlite").exists())
                self.assertEqual({path: self.tree()[path] for path in before}, before)


class Interrupted(Profile):
    def test_starts_at_the_same_time_share_one_library(self):
        env = dict(self.env, MUZAITEN_STORE_GENERATION="core")
        starts = [subprocess.Popen([str(base.APP), "--startup-probe"], env=env, stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE, text=True) for _ in range(5)]
        said = [start.communicate(timeout=40) for start in starts]
        codes = [start.returncode for start in starts]
        self.assertIn(0, codes, said)
        for code, (out, err) in zip(codes, said):
            if code:
                self.assertIn("Cannot own this profile", out + err)
        self.created()

    def test_a_start_that_looked_before_the_library_was_published_opens_it(self):
        mark = self.trial / "held"
        for listing in (1, 2):
            with self.subTest(listing=listing):
                env = dict(self.env, MUZAITEN_STORE_GENERATION="core", LD_PRELOAD=str(HOLD), HOLD_AT=str(listing),
                           HOLD_DIRECTORY=str(self.data), HOLD_MARK=str(mark))
                held = subprocess.Popen([str(base.APP), "--startup-probe"], env=env, stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, text=True)
                try:
                    until(mark.exists, "the held start")
                    if listing == 1:
                        # It has seen no selection, and finds the files of the library that another start made.
                        self.start()
                        self.assertTrue((self.data / "library.sqlite").is_file())
                    else:
                        # From its second look on it owns the profile.
                        self.assertIn("Cannot own this profile", self.start(expected=1))
                finally:
                    mark.unlink(missing_ok=True)
                    said = held.communicate(timeout=30)[0]
                self.assertEqual(held.returncode, 0, said)
                self.created()
                shutil.rmtree(self.root)
                self.root.mkdir(mode=0o700)

    def test_a_profile_in_use_is_refused_in_time(self):
        self.state.mkdir(mode=0o700)
        holder = os.open(self.state, os.O_RDONLY)
        try:
            fcntl.flock(holder, fcntl.LOCK_SH)
            begun = time.monotonic()
            self.assertIn("Another Muzaiten process is using this profile", self.start(expected=2))
            self.assertLess(time.monotonic() - begun, 20)
        finally:
            os.close(holder)
        self.start()
        self.created()

    def test_a_stop_at_any_step_leaves_nothing_or_everything(self):
        steps = ("before-verify-new-stage", "before-staged-cut-record", "before-receipt-publish", "after-receipt-publish",
                 "after-stage-promote")
        self.data.mkdir(mode=0o700)
        for name in ("state", "cache", "config"):
            (self.root / name).mkdir(mode=0o700, exist_ok=True)
        for step in steps:
            with self.subTest(step):
                killed = subprocess.run([CALLER, "create-phase", self.root, step], env=self.env, timeout=30)
                self.assertEqual(killed.returncode, -signal.SIGKILL)
                left = {path.name for path in self.generations.iterdir()}
                self.assertIn(".muzaiten-restore.owner", left)
                self.assertNotIn("selected.cbor", left)
                self.run_tool(base.APP, "--check-storage", generation="selected", expected=2)
        # Stopped again while the stage of the last one is removed.
        for step in ("before-reclaim-delete", "after-reclaim-owner-marked", "after-stage-promote", "after-reclaim-quarantine"):
            with self.subTest(step):
                killed = subprocess.run([CALLER, "create-phase", self.root, step], env=self.env, timeout=30)
                self.assertEqual(killed.returncode, -signal.SIGKILL)
        self.start()
        self.created()

    def test_a_library_that_was_never_published_is_no_used_one(self):
        for name in ("data", "state", "cache", "config"):
            (self.root / name).mkdir(mode=0o700, exist_ok=True)
        killed = subprocess.run([CALLER, "create-phase", self.root, "after-stage-promote"], env=self.env, timeout=30)
        self.assertEqual(killed.returncode, -signal.SIGKILL)
        self.start()
        self.created()

    def test_a_first_start_that_fails_anywhere_is_completed_by_the_next(self):
        def spoiled(kind, call):
            """A first start in its own profile, with one of its calls that change files spoiled."""
            with base.tempfile.TemporaryDirectory(prefix="new-") as place:
                env, root, _ = base.isolated_env(Path(place))
                root.chmod(0o700)
                env["MUZAITEN_STORE_GENERATION"], log = "core", Path(place) / "calls"
                faults = {"LD_PRELOAD": str(FAULTS), "UPGRADE_FAULT_ROOT": place, "UPGRADE_FAULT_LOG": str(log),
                          "UPGRADE_FAULT_AT": str(call), "UPGRADE_FAULT_KIND": kind}
                probe = [str(base.APP), "--startup-probe"]
                subprocess.run(probe, env={**env, **faults}, capture_output=True, timeout=60)
                calls = len(log.read_text())
                again = subprocess.run(probe, env=env, capture_output=True, text=True, timeout=60)
                generations = [path for path in (root / "data/generations").iterdir() if path.is_dir()]
                return calls, (again.returncode, len(generations), list(root.rglob("*-journal"))), again.stderr

        calls = spoiled("kill", 0)[0]
        self.assertGreater(calls, 300)
        with ThreadPoolExecutor(2) as pool:
            for kind, step in (("kill", 19), ("error", 41), ("full", 97)):
                numbers = range(1, calls + 1, step)
                for call, (_, left, said) in zip(numbers, pool.map(lambda call: spoiled(kind, call), numbers)):
                    with self.subTest(kind, call=call):
                        self.assertEqual(left, (0, 1, []), said)

    def test_a_stop_while_the_settings_are_first_written_is_finished(self):
        self.start()
        stopped = """
import os, sqlite3, sys
os.umask(0o077)
store = sqlite3.connect(sys.argv[1], isolation_level=None)
store.execute("PRAGMA cache_size=1")
store.execute("BEGIN")
store.execute("CREATE TABLE unfinished(value)")
store.executemany("INSERT INTO unfinished VALUES(?)", [("x" * 4000,)] * 50)
os._exit(0)
"""
        stores = self.data / "library.sqlite", self.state / "state.sqlite", self.state / "scrobble-delivery.sqlite"
        for generation, zeroed in (("core", False), ("selected", False), ("core", True)):
            for store in stores:
                with self.subTest(store.name, generation=generation, zeroed=zeroed):
                    for unwritten in stores:
                        unwritten.unlink()
                    subprocess.run([sys.executable, "-c", stopped, store], check=True)
                    journal = store.with_name(store.name + "-journal")
                    self.assertTrue(journal.is_file())
                    if zeroed:  # A journal that never got its header, which reading alone leaves in place.
                        journal.unlink()
                        store.write_bytes(b"")
                        with closing(sqlite3.connect(store)) as written:
                            written.executescript("CREATE TABLE first(value); DROP TABLE first")
                        journal.write_bytes(bytes(512))
                    self.start(generation=generation)
                    self.assertFalse(journal.exists())


if __name__ == "__main__":
    unittest.main()
