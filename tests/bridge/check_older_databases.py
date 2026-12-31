"""Removing the databases that an upgrade left behind takes exactly those, and only when nothing is uncertain."""

from contextlib import contextmanager
import json
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import subprocess
import sys
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
# It takes the programs from the arguments.
import check_upgrade_at_start as start
from check_upgrade_at_start import base, call, content, originals, pairs, profile, until

MAIN = ("data/library.sqlite", "data/playlists.sqlite", "data/history.sqlite", "state/state.sqlite")


class Upgraded(start.Profile):
    def upgrade(self, open_files=False):
        self.seed()
        if open_files:
            # As a killed player leaves them: the last changes are only in the WAL.
            subprocess.run([sys.executable, "-IB", "-c", """
import os, sqlite3, sys
for path in sys.argv[1:]:
    db = sqlite3.connect(path)
    db.execute("PRAGMA journal_mode=WAL")
    db.execute("PRAGMA wal_autocheckpoint=0")
    db.execute("CREATE TABLE IF NOT EXISTS settings(key TEXT PRIMARY KEY, value TEXT, updated_at INTEGER)")
    db.execute("CREATE INDEX probe ON settings(value)")
    db.execute("DROP INDEX probe")
    db.commit()
os._exit(0)
""", str(self.root / MAIN[3])], check=True)
            self.assertTrue((self.root / (MAIN[3] + "-wal")).stat().st_size)
        self.assertEqual(call(start.CALLER, self.root)["status"], "upgraded")
        self.before = originals(self.root)

    def folders(self, files):
        return sorted({str((self.root / name).parent) for name in files})

    def left(self):
        return sorted(str(path.relative_to(self.root)) for main in MAIN
                      for path in (self.root / main).parent.glob(Path(main).name + "*"))

    def names(self):
        return {str(path.relative_to(self.root)) for path in self.root.rglob("*") if "generations" not in path.parts}

    @contextmanager
    def running(self, generation="core", **extra):
        with self.player(generation, **extra) as player:
            player.ready()
            yield player

    def status(self, player):
        return player.once("older-library-status")

    def remove(self, player):
        with base.UnixJsonClient(str(self.socket), timeout=30) as client:
            return client.request({"command": "older-library-remove", "args": {}}, timeout=30)

    def refuses(self, player, said, look=None):
        look = look or self.held
        held = look()
        reply = self.remove(player)
        self.assertEqual((reply["ok"], reply.get("code")), (False, "refused"), reply)
        self.assertIn(said, reply["error"])
        self.assertEqual(look(), held)

    def held(self):
        """What stands under the names of the old databases, without following links."""
        found = {}
        for name in self.left():
            path = self.root / name
            found[name] = os.readlink(path) if path.is_symlink() else "directory" if path.is_dir() else path.read_bytes()
        return found


class Removal(Upgraded):
    def test_the_files_go_and_nothing_else(self):
        for open_files in (False, True):
            with self.subTest(open_files=open_files):
                if open_files:
                    shutil.rmtree(self.root)
                    self.root.mkdir(mode=0o700)
                self.upgrade(open_files)
                with self.running() as player:
                    names, files = self.names(), self.left()
                    self.assertEqual(len(files), 6 if open_files else 4)
                    status = self.status(player)
                    self.assertEqual((status["present"], status["removable"], status["files"]), (True, True, len(files)))
                    self.assertEqual(status["bytes"], sum((self.root / name).stat().st_size for name in files))
                    self.assertIn("legacy-bridge go-back", status["go_back"])
                    self.assertEqual(sorted(status["folders"]), [str(self.root / "data"), str(self.root / "state")])
                    reply = self.remove(player)
                    self.assertEqual((reply.get("removed"), reply.get("bytes")), (len(files), status["bytes"]), reply)
                    self.assertEqual(self.left(), [])
                    self.assertLessEqual(names - self.names() - set(files), {name for name in names if name.endswith(("-wal", "-shm"))})
                    self.assertFalse(self.status(player)["present"])
                    self.refuses(player, "gone already")
                    # The library goes on working and makes none of the files again.
                    made = player.once("playlist-create", name="Made later")
                    self.assertTrue(made["ok"], made)
                for _ in range(2):
                    with self.running() as player:
                        self.assertEqual(len(player.once("library-tracks")["tracks"]), 5)
                        self.assertIn("Made later", str(player.once("playlists-list")))
                        self.assertEqual(player.once("runtime-info")["generation"], pairs(self.root)[0].name)
                        self.assertNotIn("upgrade", player.info())
                    self.assertEqual(self.left(), [])
                self.assertIn("older library is gone", self.cli("legacy-bridge", "go-back", expected=2, generation="legacy"))
                with self.player("legacy") as player:
                    self.assertNotEqual(player.process.wait(timeout=20), 0)
                self.assertEqual(self.left(), [])

    def test_the_shown_command_goes_back(self):
        self.upgrade()
        with self.running() as player:
            command = self.status(player)["go_back"]
        self.assertIn(f"--state-root '{self.root}'", command)
        for arguments in (" --preview", ""):
            done = subprocess.run(command.replace("muzaiten ", f"'{base.CTL}' ", 1) + arguments, shell=True, text=True,
                                  env=self.environment(), capture_output=True, timeout=60)
            self.assertEqual(done.returncode, 0, (command, done))
        self.assertFalse(self.opens())

    def test_a_kill_before_any_file_can_be_repeated(self):
        self.upgrade(open_files=True)
        whole = self.trial / "whole"
        shutil.copytree(self.root, whole, copy_function=shutil.copy2)
        files = [name + suffix for name in MAIN for suffix in ("", "-wal", "-shm") if (self.root / (name + suffix)).exists()]
        self.assertEqual(len(files), 6)
        for position, name in enumerate(files):
            with self.subTest(name):
                # The copy lies elsewhere on the disk, as a restored backup does.
                shutil.rmtree(self.root)
                shutil.copytree(whole, self.root, copy_function=shutil.copy2)
                with self.running(UPGRADE_FAULT_UNLINK="/" + name) as player:
                    with self.assertRaises((OSError, EOFError, ValueError)):
                        self.remove(player)
                    self.assertEqual(player.process.wait(timeout=10), -signal.SIGKILL)
                self.assertEqual(self.left(), sorted(files[position:]))
                if position:
                    with self.player("legacy") as player:
                        self.assertNotEqual(player.process.wait(timeout=20), 0)
                    self.assertEqual(self.left(), sorted(files[position:]))
                with self.running() as player:
                    self.assertTrue(player.info()["generation"])
                    status = self.status(player)
                    self.assertEqual(status["files"], len(files) - position)
                    self.assertEqual(sorted(status["folders"]), self.folders(self.left()))
                    self.assertEqual(self.remove(player).get("removed"), len(files) - position)
                    self.assertEqual(self.left(), [])

    def test_a_stop_during_the_removal_leaves_it_repeatable(self):
        self.upgrade()
        with self.running(slow=2000) as player:
            with base.UnixJsonClient(str(self.socket), timeout=20) as client:
                client.sock.sendall(b'{"command":"older-library-remove","args":{}}\n')
                time.sleep(0.02)
                player.process.terminate()
                player.quits()
        with self.running() as player:
            if self.left():
                self.assertTrue(self.remove(player)["ok"])
        self.assertEqual(self.left(), [])


class Refusals(Upgraded):
    def test_anything_else_in_the_place_of_a_file_stays(self):
        self.upgrade()
        aside = self.trial / "aside"
        with self.running() as player:
            for name in MAIN:
                path = self.root / name

                def link():
                    path.symlink_to(aside)

                def twice():
                    os.link(aside, path)

                def other():
                    shutil.copy2(self.root / MAIN[(MAIN.index(name) + 1) % 4], path)

                def empty():
                    path.touch()

                for change in (link, twice, path.mkdir, other, empty):
                    with self.subTest(name, change=change.__name__):
                        path.rename(aside)
                        change()
                        self.refuses(player, name)
                        self.assertTrue(aside.stat().st_size)
                        path.rmdir() if path.is_dir() and not path.is_symlink() else path.unlink()
                        aside.rename(path)
                for suffix, change in (("-wal", "bytes"), ("-journal", "bytes"), ("-shm", "directory"), ("-wal", "link")):
                    with self.subTest(name, suffix=suffix, change=change):
                        extra = Path(str(path) + suffix)
                        {"bytes": lambda: extra.write_bytes(b"later"), "directory": extra.mkdir,
                         "link": lambda: extra.symlink_to(path)}[change]()
                        self.refuses(player, Path(name).name)
                        extra.rmdir() if change == "directory" else extra.unlink()
            self.assertEqual(originals(self.root), self.before)
            self.assertEqual(self.remove(player).get("removed"), 4)

    def test_a_later_change_in_the_older_library_keeps_it(self):
        self.upgrade()
        with start.connect(self.root / MAIN[2]) as db, db:
            db.execute("DELETE FROM listens")
        with self.running() as player:
            self.refuses(player, "changed after the upgrade")
            reply = self.remove(player)["error"]
            self.assertIn("Both libraries stay", reply)
            self.assertIn(str(self.root / MAIN[2]), reply)
        said = self.cli("legacy-bridge", "go-back", expected=2, generation="legacy")
        self.assertIn("changed after the upgrade (history.sqlite)", said)
        self.assertIn("Both libraries stay", said)

    def test_sign_ins_that_are_not_kept_keep_them(self):
        self.seed()
        with start.connect(self.root / MAIN[0]) as db, db:
            # Of a destination that does not exist, so nothing is ever sent.
            db.execute("INSERT INTO app_settings(key,value,updated_at) VALUES('scrobble.destination.none.token','synthetic','2026')")
        self.assertEqual(call(start.CALLER, self.root)["status"], "upgraded")
        with self.running() as player:
            pair, = pairs(self.root)
            kept = pair / "bridge-runtime/state/.legacy-scrobble-settings.cache"
            whole = kept.read_bytes()
            self.assertIn(b"synthetic", whole)
            for damage in (whole.replace(b"synthetic", b"other"), whole[:-9], None):
                with self.subTest(damage=damage):
                    kept.unlink() if damage is None else kept.write_bytes(damage)
                    self.refuses(player, "scrobbler sign-ins")
                    if damage is None:
                        kept.touch(mode=0o600)
            player.process.terminate()
            player.quits()
        # The next start takes them from the older library again.
        with self.running() as player:
            self.assertIn(b"synthetic", kept.read_bytes())
            self.assertTrue(self.remove(player)["ok"])

    def test_an_upgrade_that_kept_no_sign_ins_keeps_them(self):
        self.upgrade()
        generations = self.root / "data/generations"
        receipt = generations / ".legacy-adoption.json"
        body = json.loads(receipt.read_text())
        self.assertTrue(body.pop("delivery_continuity"))
        receipt.write_text(json.dumps(body))
        with self.running() as player:
            self.assertIn("sign-ins and waiting listens", self.status(player)["reason"])
            self.refuses(player, "sign-ins and waiting listens")

    def test_a_folder_that_another_library_may_use_keeps_them(self):
        home, own = self.trial / "account", self.trial / "own"
        usual = {"data": home / ".local/share/muzaiten", "state": home / ".local/state/muzaiten"}
        shared = {name: value for name, value in self.env.items() if not name.startswith(("XDG_", "MUZAITEN_STATE_ROOT"))}
        shared |= {"HOME": str(home), "XDG_RUNTIME_DIR": self.env["XDG_RUNTIME_DIR"]}
        moved = {"data": own / "share/muzaiten", "state": own / "local/muzaiten"}
        variables = {"data": {"XDG_DATA_HOME": str(own / "share")}, "state": {"XDG_STATE_HOME": str(own / "local")}}

        def config(*names):
            path = home / ".config/muzaiten/muzaiten.conf"
            path.parent.mkdir(mode=0o700, parents=True)
            path.write_text("[paths]\n" + "".join(f"{name}={moved[name]}\n" for name in names))

        cases = (("the variable of the data folder", ("data",), variables["data"], (), True),
                 ("the variable of the state folder", ("state",), variables["state"], (), True),
                 ("the configured data folder", ("data",), {}, (), True),
                 ("both variables", ("data", "state"), variables["data"] | variables["state"], (), True),
                 ("both configured", ("data", "state"), {}, (), True),
                 ("the usual folders", (), {}, (), False),
                 # A start with these does not open an upgraded library at all.
                 ("the data option", ("data",), {}, ("--data-dir", moved["data"]), None),
                 ("the state option", ("state",), {}, ("--state-dir", moved["state"]), None))
        for case, away, extra, arguments, refused in cases:
            with self.subTest(case):
                for old in (home, own, self.root):
                    shutil.rmtree(old, ignore_errors=True)
                self.root.mkdir(mode=0o700)
                self.seed()
                places = {name: moved[name] if name in away else usual[name] for name in usual}
                for name, place in places.items():
                    place.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
                    (self.root / name).rename(place)
                if "configured" in case:
                    config(*away)
                files = [places[Path(name).parent.name] / Path(name).name for name in MAIN]
                before = [path.read_bytes() for path in files]
                self.env = shared | extra
                digest = base.hashlib.sha1(str(places["state"]).encode()).hexdigest()
                self.socket = Path(self.env["XDG_RUNTIME_DIR"]) / f"muzaiten-{digest[:8]}.sock"
                with self.player(arguments=arguments) as player:
                    if refused is None:
                        self.assertNotEqual(player.process.wait(timeout=20), 0)
                        self.assertIn("configured installation paths", self.said())
                    else:
                        self.assertTrue(player.ready()["generation"])
                        status = self.status(player)
                        self.assertEqual((status["removable"], "go_back" in status), (not refused, not refused), status)
                        reply = self.remove(player)
                        self.assertEqual(reply["ok"], not refused, reply)
                    if refused:
                        for said in (reply["error"], status["reason"]):
                            self.assertIn("Another library may use the settings", said)
                            self.assertIn(str(places["data" if away == ("state",) else "state"]), said)
                if refused:
                    for preview in ((), ("--preview",)):
                        said = self.cli("legacy-bridge", "go-back", *preview, expected=2, generation="legacy")
                        self.assertIn("Another library may use the settings", said)
                if refused is False:
                    self.assertFalse(any(path.exists() for path in files))
                else:
                    self.assertEqual([path.read_bytes() for path in files], before)

    def test_a_library_in_use_or_not_settled_keeps_them(self):
        self.upgrade()
        with self.running() as player:
            # In a process of its own, because closing any descriptor drops the locks of a process.
            with subprocess.Popen([sys.executable, "-IB", "-c", """
import sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("BEGIN")
db.execute("SELECT count(*) FROM listens").fetchone()
print("reading", flush=True)
sys.stdin.read()
""", str(self.root / MAIN[2])], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as reader:
                self.assertEqual(reader.stdout.readline(), b"reading\n")
                self.refuses(player, "Another program uses the older library")
                reader.stdin.close()
            settled = self.root / "data/generations/.legacy-settled.json"
            text = settled.read_bytes()
            settled.unlink()
            self.assertFalse(self.status(player)["removable"])
            self.assertNotIn("go_back", self.status(player))
            self.assertIn("has to start once more", self.status(player)["reason"])
            self.refuses(player, "has to start once more")
            settled.write_bytes(b"{}")
            self.refuses(player, "has to start once more")
            settled.write_bytes(text)
            settled.chmod(0o600)
            self.assertTrue(self.remove(player)["ok"])

    def test_a_damaged_library_keeps_them(self):
        self.upgrade()
        with self.running() as player:
            pair, = pairs(self.root)
            store = pair / "bridge-runtime/data/library.sqlite"
            with start.connect(store) as db:
                page = db.execute("PRAGMA page_size").fetchone()[0]
                root = db.execute("SELECT rootpage FROM sqlite_schema WHERE name='tracks'").fetchone()[0]
                db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
            whole = store.read_bytes()
            with store.open("r+b") as file:
                file.seek((root - 1) * page)
                file.write(b"\xff" * page)
            self.refuses(player, "did not pass its check")
            store.write_bytes(whole)

    def test_a_library_without_an_upgrade_has_nothing_to_remove(self):
        # The player has these databases open and writes to them, so only their presence can be compared.
        def databases():
            return {name: (self.root / name).stat().st_ino for name in MAIN if (self.root / name).exists()}
        with self.subTest("new"):
            with self.running() as player:
                self.assertTrue((self.root / MAIN[3]).exists())
                self.assertEqual(self.status(player)["present"], False)
                self.refuses(player, "no older one beside it", databases)
        with self.subTest("older"):
            shutil.rmtree(self.root)
            self.root.mkdir(mode=0o700)
            self.seed()
            with self.running(None) as player:
                self.assertEqual(self.status(player)["present"], False)
                self.refuses(player, "no older one beside it", databases)


class Settings(Upgraded, start.Desktop):
    def recovery(self, before=lambda: None):
        """Settings, the Recovery page and its button, in a window of the size below."""
        until(lambda: self.ask("instance").get("runtime_state") == "ready" and not self.card(), "the window")
        self.shown().set_input_focus(start.X.RevertToParent, start.X.CurrentTime)
        for name, event in (("Control_L", start.X.KeyPress), ("comma", start.X.KeyPress), ("comma", start.X.KeyRelease),
                            ("Control_L", start.X.KeyRelease)):
            start.xtest.fake_input(self.display, event, self.display.keysym_to_keycode(start.XK.string_to_keysym(name)))
        self.display.sync()
        until(self.card, "the settings")
        self.click(360, 590)
        time.sleep(0.6)
        self.copied = before()
        self.click(1106, 552)
        time.sleep(0.4)

    def copies(self, x=1040):
        """Whether a button that copies the command is on the card, left of the other buttons."""
        clipboard = self.display.intern_atom("CLIPBOARD")
        owner = self.display.screen().root.create_window(0, 0, 1, 1, 0, start.X.CopyFromParent)
        owner.set_selection_owner(clipboard, start.X.CurrentTime)
        self.display.sync()
        for y in range(540, 716, 12):
            self.click(x, y)
        time.sleep(0.4)
        return self.display.get_selection_owner(clipboard) != owner

    @contextmanager
    def changed(self):
        """A window beside a player whose words about the older library a test can change."""
        self.upgrade()
        self.words = {}
        with self.running() as player:
            between = start.Between(self.socket, lambda command, reply: {**reply, **self.words}
                                    if command == "older-library-status" else reply)
            with self.desktop("--size", "1440x900") as desktop:
                yield between
                self.close(desktop)

    def confirms(self):
        self.key("Tab")
        self.key("Return")
        time.sleep(0.5)

    def test_names_that_do_not_fit_are_not_shown_in_part(self):
        with self.changed() as between:
            self.words = {"go_back": "muzaiten " + "x" * 1100}
            self.recovery(self.copies)
            self.assertFalse(self.copied)
            self.key("Escape")
            until(lambda: not self.card(), "the end of the question")
            self.words = {"folders": ["/" + "a" * 510, "/" + "b" * 510]}
            self.recovery()
            self.confirms()
            self.assertNotIn("older-library-remove", between.seen)
            self.key("Escape")

    def test_a_removal_elsewhere_and_an_unknown_state(self):
        with self.changed() as between:
            asked = lambda: between.seen.count("older-library-status")
            self.recovery(lambda: self.assertEqual(asked(), 1))
            self.key("Escape")
            until(lambda: not self.card(), "the end of the question")
            # The state is unknown now, whatever it was before.
            self.words = {"ok": False, "error": "Cannot look at this file"}
            self.recovery()
            self.confirms()
            self.assertNotIn("older-library-remove", between.seen)
            self.key("Escape")
            until(lambda: not self.card(), "the end of the settings")
            self.words = {"removing": True}
            self.recovery()
            before = asked()
            until(lambda: asked() >= before + 2, "another question", 6)
            self.words = {"present": False, "removing": False}
            time.sleep(1.5)
            before = asked()
            time.sleep(1.5)
            self.assertEqual(asked(), before)
            self.key("Escape")

    def test_the_button_asks_first_and_then_removes(self):
        self.upgrade()
        with self.desktop("--size", "1440x900") as desktop:
            desktop.ready()
            self.recovery()
            # Cancel is what Enter chooses.
            self.key("Return")
            until(lambda: not self.card(), "the end of the question")
            self.assertEqual(originals(self.root), self.before)
            self.recovery()
            self.key("Tab")
            self.key("Return")
            until(lambda: not self.left(), "the removal")
            self.assertFalse(self.status(desktop)["present"])
            self.close(desktop)
        self.assertEqual(self.left(), [])

    def test_a_held_key_decides_nothing(self):
        self.upgrade()
        with self.desktop("--size", "1440x900") as desktop:
            desktop.ready()
            # The display repeats the key that was pressed last until it is released.
            for held, then in (("Return", ("Tab",)), ("Tab", ())):
                with self.subTest(held):
                    self.recovery(lambda: self.press(held))
                    for name in then:
                        self.key(name)
                        self.press(held)
                    time.sleep(1.2)
                    self.assertTrue(self.card())
                    self.release(held)
                    if held == "Tab":
                        # Cancel is still what a fresh Enter chooses.
                        self.key("Return")
                    else:
                        self.key("Escape")
                    until(lambda: not self.card(), "the end of the question")
                    time.sleep(0.5)
                    self.assertEqual(originals(self.root), self.before)
            self.close(desktop)

    def test_a_failed_removal_shows_what_is_left(self):
        self.upgrade()
        with self.desktop("--size", "1440x900", UPGRADE_FAULT_UNLINK="/" + MAIN[1], UPGRADE_FAULT_KIND="error") as desktop:
            desktop.ready()

            self.recovery(self.copies)
            self.assertTrue(self.copied)
            self.key("Tab")
            self.key("Return")
            until(lambda: self.left() == sorted(MAIN[1:]), "the failed removal")
            self.assertNotIn("go_back", self.status(desktop))
            time.sleep(0.6)
            self.assertTrue(self.card())
            for _ in range(12):
                self.click(720, 450, button=5)
            time.sleep(0.4)
            self.assertFalse(self.copies(970))
            self.close(desktop)


if __name__ == "__main__":
    unittest.main()
