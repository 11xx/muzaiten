"""A start of the player with Core asked for upgrades an old library, tells how far it is, and opens the right one."""

from contextlib import contextmanager
import fcntl
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest

try:
    from Xlib import X, XK, display, error, protocol
    from Xlib.ext import xtest
except ImportError:
    display = None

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
        if slow or any(name.startswith("UPGRADE_FAULT_") for name in env):
            env.update(extra, LD_PRELOAD=str(FAULTS), UPGRADE_FAULT_ROOT=str(self.root))
        return env

    @contextmanager
    def player(self, generation="core", window=False, slow=0, arguments=(), **extra):
        env = self.environment(generation, slow, **extra)
        with (self.trial / "runtime.log").open("wb") as log:
            process = subprocess.Popen([str(base.APP), *(["--desktop-child"] if window else []), *map(str, arguments)], env=env, stdout=log, stderr=log)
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
            # Another start waits for the same player and answers once it is ready.
            start = subprocess.Popen([str(base.CTL), "--json", "runtime", "start"], env=self.environment(),
                                     stdout=subprocess.PIPE, text=True)
            seen = {}
            while (state := player.upgrade()).get("state") == "running":
                rows = seen.setdefault(state["phase"], [])
                rows.append((state["done"], state["total"]))
            self.assertLessEqual({"verify", "switch"}, set(seen))
            self.assertTrue(any(total for rows in seen.values() for _, total in rows), seen)
            for phase, rows in seen.items():
                self.assertEqual(rows, sorted(rows), phase)
                self.assertTrue(all(done <= total for done, total in rows), (phase, rows))
            generation = player.ready()["generation"]
            self.assertTrue(generation)
            started = json.loads(start.communicate(timeout=30)[0])
            self.assertEqual((start.returncode, started["generation"], started["already_running"], started["startup_complete"]),
                             (0, generation, True, True), started)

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
        # Nor is a player on the older library taken for the one that was asked for.
        with self.player("legacy") as player:
            player.ready()
            self.assertIn("different store generation", self.cli("runtime", "start", expected=1))
            self.assertIn("already running", self.cli("runtime", "start", generation="legacy"))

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

    def test_a_reason_that_was_read_stays_away_until_it_changes(self):
        self.seed()
        record = self.root / "data/legacy-upgrade/state.json"
        for state, faults in (("refused", {"UPGRADE_FAULT_FREE": str(1 << 20)}),
                              ("failed", {"UPGRADE_FAULT_AT": "150", "UPGRADE_FAULT_KIND": "error"})):
            with self.subTest(state):
                # Not read yet, or another reason than the one read last.
                self.assertFalse(self.opens(**faults))
                again = faults if state == "refused" else {}
                with self.player(**again) as player:
                    self.assertEqual(player.ready()["upgrade"]["state"], state)
                    self.assertTrue(player.once("library-notice-dismiss")["ok"])
                self.assertFalse(self.opens(**again))
                self.assertIsNone(self.upgrade)
                self.assertIn("was not upgraded", self.said())
        # Another version of the application says it once more.
        body = json.loads(record.read_text())
        body["dismissed"]["version"] = "older"
        record.write_text(json.dumps(body))
        self.assertFalse(self.opens())
        self.assertEqual(self.upgrade["state"], "failed")

    def test_a_command_beside_the_upgrade_writes_to_the_library_in_use(self):
        self.seed()
        waits = self.trial / "waits"
        with subprocess.Popen([str(base.CTL), "genre-alias", "set", "shoegazing", "shoegaze"],
                              env=self.environment(UPGRADE_FAULT_LEASE=str(waits))) as command:
            until(waits.exists, "the command")
            self.assertEqual(call(CALLER, self.root)["status"], "upgraded")
            waits.unlink()
            self.assertEqual(command.wait(timeout=20), 0)
        self.assertEqual(originals(self.root), self.before)
        self.assertIn("shoegaze", self.cli("genre-alias", "list"))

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
            # A stop that comes with the choice wins.
            with socket.socket(socket.AF_UNIX) as peer:
                peer.connect(str(self.socket))
                peer.sendall(b'{"command":"library-open-older","args":{}}\n{"command":"runtime-shutdown","args":{"wait":true}}\n')
                player.quits()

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
                    closed = player.closed()
                    self.assertFalse(closed["older_library"])
                    self.assertIn(closed["detail"], self.cli("runtime", "start", expected=1))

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

    def test_a_stop_between_the_library_and_the_player_is_not_lost(self):
        """The line about a missed upgrade is written after the last look for a stop."""
        self.seed()
        for how in ("signal", "window"):
            with self.subTest(how):
                reader, writer = os.pipe()
                size = fcntl.fcntl(writer, fcntl.F_SETPIPE_SZ, 4096)
                os.write(writer, b"x" * size)
                program = [str(base.APP), "--desktop-child"]
                # The desktop asks for a signal when it ends, as this parent does.
                parent = """
import ctypes, subprocess, sys
child = subprocess.Popen(sys.argv[1:],
                         preexec_fn=lambda: ctypes.CDLL(None).prctl(1, 15))
print(child.pid, flush=True)
child.wait()
"""
                command = program if how == "signal" else [sys.executable, "-IB", "-c", parent, *program]
                env = self.environment(UPGRADE_FAULT_FREE=str(1 << 20))
                with subprocess.Popen(command, env=env, stdout=subprocess.PIPE, stderr=writer) as process:
                    os.close(writer)
                    pid = process.pid if how == "signal" else int(process.stdout.readline())
                    until(lambda: "pipe" in Path(f"/proc/{pid}/wchan").read_text(), "the line")
                    process.terminate()
                    time.sleep(0.2)
                    with os.fdopen(reader, "rb") as said:
                        # Ends when the last process that can write has ended.
                        os.set_blocking(said.fileno(), False)
                        text = b""

                        def ended():
                            nonlocal text
                            text += said.read() or b""
                            return not Path(f"/proc/{pid}").exists() or "Z" in Path(f"/proc/{pid}/stat").read_text().split(")")[-1]
                        try:
                            until(ended, "the end of the player", 12)
                        finally:
                            if not ended():
                                os.kill(pid, 9)
                        text += said.read() or b""
                    self.assertIn(b"was not upgraded", text)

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


class Between:
    """Stands on the socket of a player and may change what a window hears from it."""

    def __init__(self, path, change):
        self.change, self.seen = change, []
        self.behind = path.with_suffix(".behind")
        path.rename(self.behind)
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(str(path))
        self.listener.listen()
        threading.Thread(target=self.accept, daemon=True).start()

    def accept(self):
        while True:
            window, player = self.listener.accept()[0], socket.socket(socket.AF_UNIX)
            player.connect(str(self.behind))
            asked = {}
            for source, target, look in ((window, player, self.request), (player, window, self.reply)):
                threading.Thread(target=self.carry, args=(source, target, look, asked), daemon=True).start()

    def carry(self, source, target, look, asked):
        try:
            for line in source.makefile("rb"):
                target.sendall(json.dumps(look(json.loads(line), asked)).encode() + b"\n")
            target.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass

    def request(self, message, asked):
        self.seen.append(message.get("command"))
        asked[message.get("request_id")] = message.get("command")
        return message

    def reply(self, message, asked):
        command = asked.pop(message.get("request_id"), None)
        return {**self.change(command, dict(message)), **({"request_id": message["request_id"]} if "request_id" in message else {})}


class Desktop(Profile):
    """The window, which starts the player as its child."""

    def setUp(self):
        if not (os.environ.get("DISPLAY") and display):
            self.skipTest("needs an X display and python-xlib")
        super().setUp()
        self.display = display.Display()
        self.addCleanup(self.display.close)
        self.env.pop("QT_QPA_PLATFORM", None)
        self.env.update({name: os.environ[name] for name in ("DISPLAY", "XAUTHORITY") if name in os.environ},
                        SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy", LIBGL_ALWAYS_SOFTWARE="1")
        digest = base.hashlib.sha256(str(self.root / "state").encode()).hexdigest()
        self.control = Path(self.env["XDG_RUNTIME_DIR"]) / f"mzt-ctl-{digest[:24]}"

    def shown(self):
        for window in self.display.screen().root.query_tree().children:
            try:
                if window.get_attributes().map_state == X.IsViewable and window.get_wm_name() == "Muzaiten":
                    return window
            except error.BadWindow:
                continue

    @contextmanager
    def desktop(self, *arguments, slow=0, **extra):
        with (self.trial / "runtime.log").open("wb") as log:
            process = subprocess.Popen([str(base.APP.with_name("muzaiten-umber")), "--backend", "cpu", "--no-tray", *arguments],
                                       env=self.environment(slow=slow, **extra), stdout=log, stderr=log)
        try:
            until(self.shown, "the window")
            yield Player(self, process)
        finally:
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=12)

    def card(self):
        return self.ask("ui-state")["overlay_active"]

    def ask(self, command):
        """Asks the window itself, which wants to hear which library it shows."""
        for _ in range(100):
            generation = Player(self, None).info().get("generation")
            named = {"store_generation": generation} if generation else {}
            reply = self.request(command, timeout_ms=3000, **named)
            # The window learns of a new player a moment later than the socket.
            if "error" not in reply:
                return reply
            time.sleep(0.05)
        self.fail((command, reply))

    def request(self, command, **args):
        with socket.socket(socket.AF_UNIX) as peer:
            peer.settimeout(5)
            peer.connect(str(self.control))
            peer.sendall(json.dumps({"command": command, "args": args}).encode() + b"\n")
            return json.loads(peer.makefile("rb").readline())

    def close(self, desktop):
        atom = self.display.intern_atom
        window = self.shown()
        window.send_event(protocol.event.ClientMessage(window=window, client_type=atom("WM_PROTOCOLS"),
                                                       data=(32, [atom("WM_DELETE_WINDOW"), X.CurrentTime, 0, 0, 0])))
        self.display.sync()
        return desktop.quits()

    def press(self, name, event=X.KeyPress if display else None):
        xtest.fake_input(self.display, event, self.display.keysym_to_keycode(XK.string_to_keysym(name)))
        self.display.sync()

    def release(self, name):
        self.press(name, X.KeyRelease)

    def key(self, name):
        self.shown().set_input_focus(X.RevertToParent, X.CurrentTime)
        self.press(name)
        self.release(name)

    def click(self, x, y, button=1):
        """In the coordinates of the window, which may lie partly outside the screen."""
        place = self.shown().translate_coords(self.display.screen().root, 0, 0)
        xtest.fake_input(self.display, X.MotionNotify, x=int(x) - place.x, y=int(y) - place.y)
        for event in (X.ButtonPress, X.ButtonRelease):
            xtest.fake_input(self.display, event, button)
        self.display.sync()


class Window(Desktop):
    def test_the_window_shows_the_upgrade_and_then_the_library(self):
        self.seed()
        with self.desktop(slow=2000) as desktop:
            self.assertEqual(desktop.upgrade().get("state", "running"), "running")
            desktop.reaches("copy")
            until(self.card, "the card")
            for name in ("Escape", "Return"):
                self.key(name)
            time.sleep(0.3)
            self.assertTrue(self.card())
            # Another launch finds this window.
            self.assertTrue(self.ask("raise")["ok"])
            self.assertEqual(desktop.upgrade()["state"], "running")
            self.assertTrue(desktop.ready()["generation"])
            until(lambda: not self.card(), "the end of the card")
            # The line about it counts as read after some seconds, not before.
            self.assertEqual(desktop.upgrade()["state"], "upgraded")
            until(lambda: not desktop.upgrade(), "the line about the upgrade", 20)
            self.close(desktop)
        self.assertTrue(self.opens())

    def test_closing_the_window_stops_the_upgrade(self):
        self.seed()
        for phase in ("copy", "convert", "switch"):
            with self.subTest(phase), self.desktop(slow=1500) as desktop:
                desktop.reaches(phase)
                until(self.card, "the card")
                self.assertLess(self.close(desktop), 9)
        self.assertTrue(self.opens())
        content(self.root)

    def test_the_reason_is_shown_until_it_is_closed(self):
        self.seed()
        with self.desktop(UPGRADE_FAULT_FREE=str(1 << 20)) as desktop:
            self.assertEqual(desktop.ready()["upgrade"]["reason"], "space")
            until(self.card, "the reason")
            time.sleep(1)
            self.assertTrue(self.card())
            self.key("Escape")
            until(lambda: not self.card() and not desktop.upgrade(), "the end of the reason")
            self.close(desktop)

    def test_the_older_library_opens_with_the_button_only(self):
        self.seed()
        self.assertEqual(call(CALLER, self.root)["status"], "upgraded")
        self.selected.unlink()
        for receipt in (self.root / "data/generations").glob(".legacy-*"):
            receipt.unlink()
        with self.desktop() as desktop:
            desktop.closed()
            until(self.card, "the reason")
            for name in ("Escape", "Return"):
                self.key(name)
            time.sleep(0.3)
            self.assertEqual(desktop.closed()["state"], "closed")
            # The button is at the lower right of the card, which is in the middle.
            size = self.shown().get_geometry()
            for below in range(40, 180, 10):
                self.click(size.width // 2 + 170, size.height // 2 + below)
                time.sleep(0.1)
                if desktop.upgrade().get("state") != "closed":
                    break
            self.assertEqual(desktop.ready()["generation"], "")
            until(lambda: not self.card(), "the end of the card")
            self.close(desktop)
        for name in ("Return", "space"):
            with self.subTest(name), self.desktop() as desktop:
                desktop.closed()
                until(self.card, "the reason")
                # The page can still tell of the phase before.
                time.sleep(0.4)
                self.key("Tab")
                self.key(name)
                self.assertEqual(desktop.ready()["generation"], "")
                until(lambda: not self.card(), "the end of the page")
                self.close(desktop)
        with self.desktop() as desktop:
            desktop.closed()
            self.close(desktop)

    def test_an_end_before_the_connection_is_said_once(self):
        self.seed()
        ends = {"upgraded": {"state": "upgraded", "reason": "", "detail": ""},
                "refused": {"state": "refused", "reason": "space", "detail": "The disk is full."}}
        for state, end in ends.items():
            with self.subTest(state), self.player("legacy") as player:
                player.ready()
                now, open_ = {"state": "running", "phase": "convert", "done": 1, "total": 2}, False

                def change(command, reply):
                    if command == "hello" and not open_:
                        return {"ok": False, "error": "wait", "code": "library-upgrading", "upgrade": now}
                    if command in ("hello", "runtime-info"):
                        reply.update({"upgrade": now} if now else {})
                        reply["startup_complete"] = open_
                    return reply

                between = Between(self.socket, change)
                with self.desktop() as desktop:
                    until(self.card, "the progress")
                    now = end
                    if state == "refused":
                        time.sleep(0.5)
                        self.assertTrue(self.card())
                        self.key("Escape")
                        time.sleep(0.5)
                    else:
                        until(lambda: not self.card(), "the end of the progress", 5)
                    self.assertNotIn("library-notice-dismiss", between.seen)
                    open_ = True
                    if state == "refused":
                        until(lambda: "library-notice-dismiss" in between.seen, "the answer to the player")
                    time.sleep(1)
                    self.assertFalse(self.card())
                    self.close(desktop)

    def test_a_window_joins_a_player_that_upgrades(self):
        self.seed()
        with self.player(slow=2500) as player:
            player.reaches("copy")
            with self.desktop() as desktop:
                until(self.card, "the card")
                self.assertTrue(self.ask("raise")["ok"])
                self.assertTrue(player.ready()["generation"])
                until(lambda: not self.card(), "the end of the card")
                self.close(desktop)
            self.assertIsNone(player.process.poll())

    def test_a_measurement_does_not_upgrade(self):
        self.seed()
        result = subprocess.run([str(base.APP.with_name("muzaiten-umber")), "--backend", "cpu", "--startup-probe"],
                                env=self.environment(), capture_output=True, text=True, timeout=40)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("needs an upgrade first", result.stderr)
        self.assertFalse((self.root / "data/generations").exists() or (self.root / "data/legacy-upgrade").exists())


if __name__ == "__main__":
    unittest.main()
