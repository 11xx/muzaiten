"""What the recovery page is told about a folder of copies, and what it can restore from it."""

from contextlib import contextmanager
import json
from pathlib import Path
import shutil
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent / "bridge"))
import check_playable_at_once as base

CALLER, NO_WATCHES = (Path(sys.argv.pop(1)).resolve() for _ in range(2))
until = base.until


class RecoveryPage(unittest.TestCase):
    def setUp(self):
        self.trial = Path(self.enterContext(base.tempfile.TemporaryDirectory(prefix="recovery-page-")))
        self.env, self.root, self.socket = base.isolated_env(self.trial)
        self.env["MUZAITEN_STORE_GENERATION"] = "core"
        self.root.chmod(0o700)
        self.vault, self.archive = self.trial / "restored", self.trial / "archive"
        for folder in (self.vault, self.archive):
            folder.mkdir(mode=0o700)

    def cli(self, *arguments):
        result = subprocess.run([str(part) for part in (base.CTL, *arguments)], env=self.env,
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, (arguments, result.stdout, result.stderr))
        return json.loads(result.stdout) if result.stdout.startswith("{") else {}

    @contextmanager
    def runtime(self, **changes):
        with (self.trial / "runtime.log").open("ab") as log:
            process = subprocess.Popen(base.wrap_dbus([str(base.APP)]), env=dict(self.env, **changes), stdout=log, stderr=log)
            try:
                base.wait_for_runtime_ready(self.socket, process, timeout=20)
                with base.UnixJsonClient(str(self.socket), timeout=20) as client:
                    session = base.Session(self, client)
                    session.ask("hello", client_id="listener", actor_id="listener", access_tier="admin")
                    yield session
                    session.ask("runtime-shutdown")
                self.assertEqual(process.wait(timeout=20), 0)
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=10)

    def copies(self, count):
        """A chain of copies, each with a change of its own."""
        with self.runtime():
            pass
        saved = []
        for number in range(count):
            self.cli("genre-alias", "set", f"late {number}", "folk")
            saved.append(self.cli("checkpoint", "advance", self.archive))
        return saved

    def lineage(self, saved):
        return saved["installation"], saved["core_origin"], saved["history_origin"]

    def test_a_search_that_finds_damage_withdraws_the_claim(self):
        with self.runtime(LD_PRELOAD=str(NO_WATCHES)) as page:
            page.ask("recovery-folder-set", path=str(self.archive))
            status = lambda: page.ask("checkpoints-list")["recovery_status"]
            until(lambda: status()["current"], "the first copy")
            segment, = self.archive.rglob("*.mlb")
            segment.rename(self.trial / "lost.mlb")
            found = page.ask("checkpoints-list")
            self.assertEqual(found["checkpoints"], [])
            self.assertFalse(found["recovery_status"]["current"], found)
            self.assertIn("damaged, missing or changed", found["recovery_status"]["error"])
            until(lambda: status()["failures"] == 1, "the attempt to copy again")
            # Looking again does not start another attempt before its time.
            for _ in range(3):
                self.assertFalse(status()["busy"])
            self.assertEqual(status()["failures"], 1)
            self.assertIn("damaged, missing or changed", status()["error"])

    def test_a_folder_in_an_earlier_state_ends_the_claim(self):
        with self.runtime(LD_PRELOAD=str(NO_WATCHES)) as page:
            page.ask("recovery-folder-set", path=str(self.archive))
            status = lambda: page.ask("checkpoints-list")["recovery_status"]
            settled = lambda: (now := status())["current"] and not now["busy"] and now
            until(settled, "the first copy")
            folder, before = self.archive / "Muzaiten Recovery", self.trial / "before"
            # The writer takes its staging away whenever it likes.
            shutil.copytree(folder, before, ignore=shutil.ignore_patterns(".checkpoint-pending*"))
            first = status()["last"]["generation"]
            page.ask("genre-curation-set", action="hide", genre="jazz")
            last = until(lambda: (now := settled()) and now["last"]["generation"] != first and now["last"], "the next copy")
            self.assertTrue(status()["current"])
            folder.rename(self.trial / "after")
            shutil.copytree(before, folder)
            found = page.ask("checkpoints-list")
            self.assertEqual([point["generation"] for point in found["checkpoints"]], [first])
            self.assertFalse(found["recovery_status"]["current"], found)
            self.assertIn("no longer holds the last copy", found["recovery_status"]["error"])
            until(lambda: status()["current"], "a new copy")
            self.assertNotIn(status()["last"]["generation"], (first, last["generation"]))

    def test_a_folder_that_cannot_be_searched_ends_the_claim(self):
        with self.runtime(LD_PRELOAD=str(NO_WATCHES)) as page:
            page.ask("recovery-folder-set", path=str(self.archive))
            listed = lambda: page.ask("checkpoints-list")
            until(lambda: listed()["recovery_status"]["current"], "the first copy")
            folder = self.archive / "Muzaiten Recovery"
            folder.rename(self.trial / "elsewhere")
            status = listed()["recovery_status"]
            self.assertEqual((status["current"], status["unavailable"]), (False, True), status)
            (self.trial / "elsewhere").rename(folder)
            # Saving the folder that is back goes on with it.
            page.ask("recovery-folder-set", path=str(folder))
            until(lambda: listed()["recovery_status"]["current"], "the folder that is back")
            copies, = (path for path in folder.iterdir() if path.is_dir() and path.name != "ui-config")
            copies.chmod(0o770)
            found = listed()
            self.assertEqual(found["checkpoints"], [])
            self.assertFalse(found["recovery_status"]["current"], found)

    def test_consent_holds_for_the_parts_that_were_shown(self):
        saved = self.copies(3)
        tips = [copy["segments"][-1]["generation"] for copy in saved]
        with self.runtime() as page:
            points = {row["generation"]: row for row in page.ask("checkpoints-list", path=str(self.archive))["checkpoints"]}
            first = points[tips[0]]
            self.assertEqual((first["omitted_segments"], first.get("omitted_through")), (2, tips[2]))
            self.assertEqual(points[tips[2]]["omitted_through"], "")
            choice = dict(id=first["id"], path=first["path"], destination=str(self.vault / "copy"), accept_prefix=True)
            # The consent is from before the third copy.
            refused = page.ask("checkpoint-restore", ok=False, omitted_through=tips[1], **choice)
            self.assertFalse(refused["ok"], refused)
            self.assertIn("leaves out other parts", refused["error"])
            self.assertFalse((self.vault / "copy").exists())
            self.assertTrue(page.ask("checkpoint-restore", omitted_through=tips[2], **choice)["restored"])

    def test_a_warning_that_no_window_had_room_for_comes_later(self):
        with self.runtime() as page:
            page.ask("recovery-folder-set", path=str(self.archive))
            until(lambda: page.ask("checkpoints-list")["recovery_status"]["current"], "the first copy")
            with base.UnixJsonClient(str(self.socket), timeout=20) as client:
                window = base.Session(self, client)
                window.ask("hello", client_id="window", actor_id="window", access_tier="admin")
                window.ask("subscribe", domains=["notices", "library", "playback"])
                # The window falls behind. The status of the failed copy takes the last place in its queue.
                waiting = lambda: next(row["unacked_deltas"] for row in page.ask("ipc-diagnostics")["ipc"]["clients"]
                                       if row["client_id"] == "window")
                volume = 0
                while waiting() < 253:
                    volume = (volume + 1) % 100
                    page.ask("volume", percent=volume)
                self.assertEqual(waiting(), 253)
                segment, = self.archive.rglob("*.mlb")
                segment.unlink()
                until(lambda: page.ask("checkpoints-list")["recovery_status"]["failures"] == 1, "the failed copy")
                self.assertIsNotNone(client.read_event(lambda event: event.get("type") == "rebase-required"))
                failed = lambda event: "The automatic copy of your library failed." in json.dumps(event)
                self.assertFalse(any(map(failed, client.events)))
                window.ask("sync")
                self.assertIsNotNone(client.read_event(failed), "the warning is lost")
                window.ask("sync")
                self.assertIsNone(client.read_event(failed, timeout=1))

    def test_an_earlier_point_is_restored_without_a_damaged_later_part(self):
        saved = self.copies(3)
        tip = saved[-1]["segments"][-1]["generation"]
        segment, = self.archive.rglob(tip + ".mlb")
        segment.unlink()
        with self.runtime() as page:
            point, = page.ask("checkpoints-list", path=str(self.archive))["checkpoints"]
            self.assertEqual((point["kind"], point["generation"]), ("retained", saved[1]["segments"][-1]["generation"]))
            self.assertEqual(point.get("omitted_segments"), 1)
            choice = dict(id=point["id"], path=point["path"], destination=str(self.vault / "copy"))
            self.assertIn("omits", page.ask("checkpoint-restore", ok=False, **choice)["error"])
            self.assertFalse((self.vault / "copy").exists())
            self.assertTrue(page.ask("checkpoint-restore", accept_prefix=True, **choice)["restored"])
            self.assertTrue((self.vault / "copy/data/generations/selected.cbor").is_file())

    def test_a_point_without_a_listener_names_the_command_that_restores_it(self):
        saved, = self.copies(1)
        older = self.trial / "older"
        older.mkdir(mode=0o700)
        namespace, = (path for path in self.archive.iterdir() if path.is_dir())
        subprocess.run([CALLER, "strip-listener", namespace, older / namespace.name], env=self.env, check=True,
                       capture_output=True, timeout=30)
        with self.runtime() as page:
            known, = page.ask("checkpoints-list", path=str(self.archive))["checkpoints"]
            point, = page.ask("checkpoints-list", path=str(older))["checkpoints"]
            self.assertEqual((known.get("listener_known"), point.get("listener_known")), (True, False))
            choice = dict(id=point["id"], path=point["path"])
            self.assertTrue(page.ask("checkpoint-restore", **choice)["verified"])
            refused = page.ask("checkpoint-restore", ok=False, destination=str(self.vault / "copy"), **choice)
            self.assertFalse(refused["ok"])
            self.assertIn("muzaiten checkpoint restore", refused["error"])
            self.assertIn("--listener", refused["error"])
            self.assertFalse((self.vault / "copy").exists())
        # The steps of the guide.
        named = (older, *self.lineage(saved), point["generation"], point["digest"])
        seen = self.cli("checkpoint", "preview", *named, self.root)
        self.assertFalse(seen["source_listener_known"])
        self.assertIsInstance(seen["source_listeners"], list)
        listener = seen["local_listener"]
        restored = self.cli("checkpoint", "restore", *named, self.vault / "copy", "by-hand", "--own-library",
                            "--listener", listener)
        self.assertEqual(restored["local_listener"], listener)


if __name__ == "__main__":
    unittest.main()
