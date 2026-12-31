"""A start of the player with Core asked for upgrades an old library, tells how far it is, and opens the right one."""

from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
# It takes the command and the player from the arguments.
import check_playable_at_once as base

CALLER, FAULTS, RETURN = (Path(sys.argv.pop(1)).resolve() for _ in range(3))
import upgrade_profile as profile
from upgrade_profile import RELEASES, call, connect, content, originals, pairs, seed, store

NEWEST = RELEASES["2026.9.11"]
PHASES = ("check", "copy", "convert", "write", "verify", "switch")
OLDER = "MUZAITEN_STORE_GENERATION=legacy"
until = base.until


class Player:
    """A runtime from its first moment, and what it says about itself."""

    def __init__(self, case, process):
        self.case, self.process = case, process

    def once(self, command, **args):
        with base.UnixJsonClient(str(self.case.socket), timeout=5) as client:
            return client.request({"command": command, "args": args}, timeout=5)

    def info(self):
        try:
            return self.once("runtime-info")
        except (OSError, EOFError, ValueError):
            return {}

    def upgrade(self):
        return self.info().get("upgrade") or {}

    def reaches(self, phase):
        """Waits for a phase, or for a later one when it was too short to see."""
        def there():
            self.case.assertIsNone(self.process.poll())
            now = self.upgrade().get("phase")
            return now in PHASES and PHASES.index(now) >= PHASES.index(phase) and now
        return until(there, f"the phase {phase}")

    def ready(self):
        def there():
            self.case.assertIsNone(self.process.poll(), "the player ended")
            info = self.info()
            return info.get("startup_complete") and info
        return until(there, "the player", 40)

    def closed(self):
        until(lambda: self.upgrade().get("state") == "closed", "the explanation")
        return self.upgrade()

    def quits(self, expected=0, timeout=10):
        started = time.monotonic()
        self.case.assertEqual(self.process.wait(timeout=timeout), expected)
        return time.monotonic() - started


class Profile(unittest.TestCase):
    maxDiff = None

    def setUp(self):
        self.trial = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="upgrade-at-start-")))
        self.env, self.root, self.socket = base.isolated_env(self.trial)
        self.root.chmod(0o700)
        self.media = self.trial / "music"
        self.selected = self.root / "data/generations/selected.cbor"

    def seed(self):
        seed(self.root, NEWEST, self.media)
        self.before = originals(self.root)

    def environment(self, generation="core", slow=0, **extra):
        env = dict(self.env, **extra)
        if generation:
            env["MUZAITEN_STORE_GENERATION"] = generation
        if slow:
            # In microseconds for each change of a file, about a thousand of them.
            extra = {"UPGRADE_FAULT_DELAY_US": str(slow)}
        if slow or "UPGRADE_FAULT_FREE" in env or "UPGRADE_FAULT_AT" in env:
            env.update(extra, LD_PRELOAD=str(FAULTS), UPGRADE_FAULT_ROOT=str(self.root))
        return env

    @contextmanager
    def player(self, generation="core", window=False, slow=0, **extra):
        env = self.environment(generation, slow, **extra)
        with (self.trial / "runtime.log").open("wb") as log:
            process = subprocess.Popen([str(base.APP), *(["--desktop-child"] if window else [])], env=env, stdout=log, stderr=log)
        try:
            yield Player(self, process)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=12)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

    def said(self):
        return (self.trial / "runtime.log").read_text()

    def cli(self, *arguments, expected=0, generation="core", timeout=60, **extra):
        result = subprocess.run([str(base.CTL), *map(str, arguments)], env=self.environment(generation, **extra),
                                capture_output=True, text=True, timeout=timeout)
        self.assertEqual(result.returncode, expected, (arguments, result.stdout, result.stderr))
        return result.stdout + result.stderr

    def opens(self, generation="core", **options):
        """A start opens a complete library. Returns whether that is the new one."""
        with self.player(generation, **options) as player:
            info = player.ready()
            with base.UnixJsonClient(str(self.socket), timeout=20) as client:
                rows = base.Session(self, client).ask("library-tracks")["tracks"]
            self.assertEqual(sorted((row["title"], row.get("rating")) for row in rows),
                             [("Song 1", 80), ("Song 2", 55), ("Song 3", None), ("Song 4", None), ("Song 5", None)])
            player.process.terminate()
            player.quits()
        self.upgrade = info.get("upgrade")
        if info["generation"]:
            self.assertEqual([pair.name for pair in pairs(self.root)], [info["generation"]])
            self.assertEqual({name: digest for name, digest in originals(self.root).items() if name in self.before}, self.before)
        return bool(info["generation"])


class Listening(Profile):
    def test_old_library_plays_after_the_start(self):
        paths = [self.media / f"{name}.flac" for name in "ab"]
        for number, (path, title) in enumerate(zip(paths, (base.FIRST, base.SECOND)), 1):
            base.song(path, 330 * number, title=title, artist="The Quay", album="Coastline", track=number)

        @contextmanager
        def session(**options):
            with self.player(**options) as player:
                player.ready()
                with base.UnixJsonClient(str(self.socket), timeout=20) as client:
                    asked = base.Session(self, client)
                    asked.hello = asked.ask("hello", client_id="listener", actor_id="listener", access_tier="admin")
                    asked.ask("subscribe", domains=["notices", "playback"])
                    yield asked
                    asked.ask("runtime-shutdown")
                player.quits()

        with session(generation=None) as listener:
            listener.ask("library-roots-add", path=str(self.media))
            listener.scan(root=str(self.media))
            listener.ask("rate", path=str(paths[1]), rating=80)
            until(lambda: listener.tracks()[base.SECOND].get("rating") == 80, "the rating")
        self.assertFalse(self.selected.exists())
        before = originals(self.root)
        with session() as listener:
            self.assertEqual(listener.hello["upgrade"]["state"], "upgraded")
            self.assertEqual(listener.tracks()[base.SECOND].get("rating"), 80)
            listener.ask("play-file", path=str(paths[0]))
            listener.playing(base.FIRST)
            listener.advances()
            # A window says it once.
            listener.ask("library-notice-dismiss")
            self.assertNotIn("upgrade", listener.ask("hello", client_id="other", actor_id="other", access_tier="admin"))
        self.assertEqual(originals(self.root), before)
        with session() as listener:
            self.assertNotIn("upgrade", listener.hello)
            self.assertEqual(set(listener.tracks()), {base.FIRST, base.SECOND})

    def test_socket_answers_during_the_upgrade(self):
        self.seed()
        with self.player(slow=2500) as player:
            player.reaches("copy")
            refused = player.once("status")
            self.assertEqual((refused["ok"], refused["code"]), (False, "library-upgrading"))
            self.assertIn("being upgraded", refused["error"])
            for command in ("library-tracks", "rate", "hello", "library-open-older"):
                self.assertEqual(player.once(command)["code"], "library-upgrading")
            self.assertIn("is being upgraded", self.cli("status", expected=1))
            self.assertIn("is being upgraded", self.cli("search", "song", expected=1))
            self.assertFalse(json.loads(self.cli("--json", "runtime", "status"))["startup_complete"])
            self.assertIn("already running", self.cli("runtime", "start"))
            seen = {}
            while (state := player.upgrade()).get("state") == "running":
                rows = seen.setdefault(state["phase"], [])
                rows.append((state["done"], state["total"]))
            self.assertLessEqual({"verify", "switch"}, set(seen))
            self.assertTrue(any(total for rows in seen.values() for _, total in rows), seen)
            for phase, rows in seen.items():
                self.assertEqual(rows, sorted(rows), phase)
                self.assertTrue(all(done <= total for done, total in rows), (phase, rows))
            self.assertTrue(player.ready()["generation"])

    def test_a_start_waits_as_long_as_the_upgrade_takes(self):
        self.seed()
        started = time.monotonic()
        info = json.loads(self.cli("--json", "runtime", "start", "--timeout", "1500", slow=2500))
        self.assertGreater(time.monotonic() - started, 1.5)
        self.assertTrue(info["ok"] and info["started"] and info["generation"], info)
        self.assertEqual(info["upgrade"]["state"], "upgraded")
        self.cli("runtime", "stop")

    def test_only_a_request_for_core_upgrades(self):
        self.seed()
        for generation in (None, "legacy"):
            self.assertFalse(self.opens(generation))
            self.assertIsNone(self.upgrade)
        # Nor does a measurement or a look.
        for arguments in (("--startup-probe",), ("--no-upgrade",), ("--no-upgrade", "--desktop-child")):
            result = subprocess.run([str(base.APP), *arguments], env=self.environment(), capture_output=True, text=True, timeout=20)
            self.assertEqual(result.returncode, 2, (arguments, result))
            self.assertIn("needs an upgrade first", result.stderr)
        self.cli("gui", "--startup-probe", expected=2)
        subprocess.run([str(base.APP), "--check-storage"], env=self.environment(), capture_output=True, timeout=20)
        # A command without the player finds the older library as it was.
        self.assertEqual(json.loads(self.cli("--json", "legacy-bridge", "upgrade", "--check"))["status"], "ready")
        self.assertIn("Song 1", self.cli("search", "Song 1"))
        self.assertFalse((self.root / "data/generations").exists() or (self.root / "data/legacy-upgrade").exists())
        self.before = originals(self.root)
        self.assertTrue(self.opens())
        self.assertFalse(self.opens("legacy"))

    def test_two_starts_at_once(self):
        self.seed()
        env = self.environment(slow=1000)
        starts = [subprocess.Popen([str(base.CTL), "--json", "runtime", "start"], env=env, stdout=subprocess.PIPE, text=True)
                  for _ in range(2)]
        replies = [json.loads(start.communicate(timeout=60)[0]) for start in starts]
        self.assertTrue(any(reply["ok"] for reply in replies), replies)
        self.assertEqual(len(pairs(self.root)), 1)
        self.assertTrue(json.loads(self.cli("--json", "runtime", "status"))["generation"])
        self.cli("runtime", "stop")
        content(self.root)


class Outcomes(Profile):
    def test_an_upgrade_that_cannot_start_opens_the_older_library(self):
        self.seed()
        with self.player(UPGRADE_FAULT_FREE=str(1 << 20)) as player:
            info = player.ready()
            self.assertEqual((info["generation"], info["upgrade"]["state"], info["upgrade"]["reason"]), ("", "refused", "space"))
            self.assertIn("free space", info["upgrade"]["detail"])
            self.assertEqual(player.once("hello", access_tier="admin")["upgrade"], info["upgrade"])
            self.assertTrue(player.once("library-notice-dismiss")["ok"])
            self.assertNotIn("upgrade", player.info())
            self.assertEqual(len(player.once("library-tracks")["tracks"]), 5)
        self.assertIn("was not upgraded", self.said())
        self.before = originals(self.root)
        self.assertTrue(self.opens())

    def test_a_failed_upgrade_opens_the_older_library(self):
        self.seed()
        self.assertFalse(self.opens(UPGRADE_FAULT_AT="150", UPGRADE_FAULT_KIND="error"))
        self.assertEqual(self.upgrade["state"], "failed")
        reason = self.upgrade["reason"]
        self.assertEqual(pairs(self.root), [])
        # The next start does not try again by itself, and still says why.
        self.assertFalse(self.opens())
        self.assertEqual((self.upgrade["state"], self.upgrade["reason"]), ("failed", reason))

    def test_a_choice_for_the_older_library_is_kept(self):
        self.seed()
        subprocess.run([CALLER, "--choose-old"], env=self.environment(None), check=True, timeout=20)
        self.assertFalse(self.opens())
        self.assertIsNone(self.upgrade)

    def test_a_short_look_does_not_end_the_upgrade(self):
        self.seed()
        lease = os.open(self.root / "state", os.O_RDONLY)
        fcntl.flock(lease, fcntl.LOCK_SH)
        with self.player() as player:
            until(lambda: player.upgrade().get("phase") == "check", "the start")
            time.sleep(0.5)
            self.assertEqual(player.upgrade().get("state"), "running")
            os.close(lease)
            self.assertTrue(player.ready()["generation"])

    def refuses(self, reason, older, named):
        """Nothing opens until somebody decides, and that decision counts once."""
        before = profile.fingerprint(self.root)
        for _ in range(2):
            with self.player() as player:
                player.quits(2)
            said = self.said()
            self.assertIn(str(named), said)
            self.assertEqual(OLDER in said, older, said)
            self.assertIn(str(named), self.cli("runtime", "start", expected=1))
            self.assertEqual(profile.fingerprint(self.root), before)
        for way in ("signal", "request"):
            with self.player(window=True) as player:
                state = player.closed()
                self.assertEqual((state["reason"], state["older_library"]), (reason, older))
                self.assertIn(str(named), state["detail"])
                self.assertEqual(player.once("status")["code"], "library-closed")
                if not older:
                    self.assertEqual(player.once("library-open-older")["code"], "library-closed")
                player.process.terminate() if way == "signal" else player.once("runtime-shutdown", wait=True)
                player.quits()
            self.assertEqual(profile.fingerprint(self.root), before)
        if not older:
            return
        with self.player(window=True) as player:
            player.closed()
            self.assertTrue(player.once("library-open-older")["ok"])
            info = player.ready()
            self.assertEqual((info["pid"], info["generation"]), (player.process.pid, ""))
            self.assertEqual(len(player.once("library-tracks")["tracks"]), 5)
        self.assertEqual(profile.fingerprint(self.root / "data/generations"), self.generations)
        with self.player(window=True) as player:
            self.assertEqual(player.closed()["reason"], reason)

    def used(self):
        self.seed()
        self.assertEqual(call(CALLER, self.root)["status"], "upgraded")
        pair, = pairs(self.root)
        with connect(pair / "bridge-runtime/data/library.sqlite") as db, db:
            db.execute("UPDATE app_settings SET value='mine' WHERE key='library.view'")
        return pair

    def test_a_used_library_without_its_selection_stays_closed(self):
        pair = self.used()
        generations = self.root / "data/generations"
        self.selected.unlink()
        with self.subTest("with its receipts"):
            # The older storage refuses an adoption that is not finished, so it cannot be offered.
            self.generations = profile.fingerprint(generations)
            self.refuses("unproven-switch", False, generations)
        for receipt in generations.glob(".legacy-*"):
            receipt.unlink()
        self.generations = profile.fingerprint(generations)
        self.assertIn(OLDER, self.cli("status", expected=1))
        self.refuses("unproven-switch", True, pair)

    def test_a_damaged_selection_stays_closed(self):
        self.used()
        self.selected.write_bytes(b"truncated")
        self.generations = profile.fingerprint(self.root / "data/generations")
        # The older storage does not open beside it either.
        self.refuses("damaged-selection", False, self.root / "data")

    def test_a_new_library_is_never_offered_as_an_older_one(self):
        subprocess.run([str(base.APP), "--startup-probe"], env=self.environment(), check=True, capture_output=True, timeout=30)
        for damage in ("missing", "damaged"):
            with self.subTest(damage):
                self.selected.unlink() if damage == "missing" else self.selected.write_bytes(b"truncated")
                with self.player() as player:
                    player.quits(2)
                self.assertNotIn(OLDER, self.said().replace("use " + OLDER, ""))
                with self.player(window=True) as player:
                    self.assertFalse(player.closed()["older_library"])

    def test_an_interrupted_return_stays_closed(self):
        self.used()
        stopped = subprocess.run([RETURN, "stopAt"], capture_output=True, text=True, timeout=60, env=self.environment(
            None, MUZAITEN_RETURN_STEP="library-set-aside", MUZAITEN_RETURN_ACTION="kill"))
        self.assertEqual(stopped.returncode, -9, stopped)
        self.refuses("interrupted-return", False, "go-back again")


class Interrupted(Profile):
    def interrupt(self, phase, how):
        with self.player(window=how == "window", slow=1500) as player:
            player.reaches(phase)
            if how == "kill":
                player.process.kill()
                player.process.wait()
            else:
                player.process.terminate() if how == "window" else player.once("runtime-shutdown", wait=True)
                self.assertLess(player.quits(timeout=9), 8)
        self.assertEqual({name: digest for name, digest in originals(self.root).items() if name in self.before}, self.before)
        self.assertTrue(self.opens(), (phase, how))
        content(self.root)
        self.assertFalse((self.root / "data/legacy-upgrade/state.json").exists())

    def test_every_phase_can_be_stopped_or_killed(self):
        for phase in PHASES:
            for how in ("window", "request", "kill"):
                with self.subTest(phase=phase, how=how):
                    self.root = self.trial / phase / how
                    self.root.mkdir(parents=True, mode=0o700)
                    self.env["MUZAITEN_STATE_ROOT"] = str(self.root)
                    digest = base.hashlib.sha1(str(self.root / "state").encode()).hexdigest()
                    self.socket = self.socket.with_name(f"muzaiten-{digest[:8]}.sock")
                    self.seed()
                    self.interrupt(phase, how)

    def test_a_step_that_does_not_end_is_cut_off(self):
        """The last resort of a stop is as safe as a kill, also in the middle of the switch."""
        self.seed()
        copy = self.trial / "copy"
        shutil.copytree(self.root, copy)
        log = self.trial / "log"
        call(CALLER, copy, preload=FAULTS, UPGRADE_FAULT_ROOT=str(copy), UPGRADE_FAULT_LOG=str(log))
        # The last sync before the working files are removed belongs to the switch.
        operations = log.read_text().rstrip("u")
        stalled = operations.rindex("s", 0, operations.rindex("r")) + 1
        with self.player(window=True, UPGRADE_FAULT_AT=str(stalled), UPGRADE_FAULT_KIND="stall") as player:
            until(lambda: player.upgrade().get("phase") == "switch", "the switch")
            time.sleep(0.5)
            self.assertEqual(player.upgrade().get("phase"), "switch")
            player.process.terminate()
            self.assertGreater(player.quits(1), 7)
        self.assertTrue(self.opens())


if __name__ == "__main__":
    unittest.main()
