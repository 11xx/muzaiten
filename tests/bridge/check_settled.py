"""Open a settled adoption wherever its profile lives and whatever became of the old databases."""

import contextlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_cutover

prep = check_cutover.prep
OLD = ("data/library.sqlite", "data/playlists.sqlite", "data/history.sqlite", "state/state.sqlite")
RECEIPT = "data/generations/.legacy-settled.json"
KEPT = ".legacy-scrobble-settings.cache"


def old_files(root):
    return [path for name in OLD for path in (root / name).parent.glob(Path(name).name + "*")]


def delete_old(root):
    for path in old_files(root):
        path.unlink()


def replace_old(root):
    for name in OLD:
        path = root / name
        path.unlink()
        path.write_bytes(b"not the database this adoption was made from")


@contextlib.contextmanager
def runtime(env):
    process = subprocess.Popen([prep.APP], env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    try:
        until = time.monotonic() + 15
        while True:
            assert process.poll() is None, process.communicate()
            status = subprocess.run([prep.CTL, "--json", "status"], env=env, capture_output=True, timeout=6)
            if status.returncode == 0:
                break
            assert time.monotonic() < until, status
            time.sleep(0.05)
        yield process
    finally:
        if process.poll() is None:
            process.terminate()
        process.communicate(timeout=18)


class SettledAdoption(unittest.TestCase):
    setUp = prep.PrepareLegacy.setUp
    run_cli = prep.PrepareLegacy.run_cli
    digest = prep.PrepareLegacy.digest
    prepare = check_cutover.LegacyCutover.prepare
    cutover = check_cutover.LegacyCutover.cutover
    selected = check_cutover.LegacyCutover.selected
    pair_ids = check_cutover.LegacyCutover.pair_ids

    def adopt(self, operation="settled"):
        self.generation = self.prepare(operation)["generation"]
        reply = self.cutover("confirm")
        self.assertTrue(reply["settled"])
        self.receipt_file = self.root / RECEIPT
        self.assertEqual(self.receipt_file.stat().st_mode & 0o777, 0o600)
        self.kept = self.data / "generations" / self.generation / "bridge-runtime/state" / KEPT
        self.known = self.facts(self.root)

    def unsettle(self):
        """Leave the receipts of an adoption that predates settling."""
        self.receipt_file.unlink()
        self.kept.unlink()

    def at(self, root, generation="selected"):
        return dict(self.selected(generation), MUZAITEN_STATE_ROOT=str(root))

    def storage(self, root, expected=0, generation="selected"):
        return json.loads(self.run_cli(prep.APP, "--check-storage", env=self.at(root, generation),
                                       expected=expected).stdout)

    def refused(self, root, text, generation="selected"):
        self.assertIn(text, self.storage(root, 2, generation)["issues"][0]["error"])

    def facts(self, root):
        return json.loads(self.run_cli(*self.command, "facts", env=self.at(root)).stdout)

    def copy(self, name, source=None):
        target = self.root.parent / name
        shutil.copytree(source or self.root, target)
        return target

    def opens(self, root, *, run=True):
        """The profile opens with everything it held, for readers, writers and the player."""
        self.assertTrue(self.storage(root)["ok"])
        self.assertEqual(self.facts(root)["facts"], self.known["facts"])
        self.assertEqual(self.pair_ids(root / "data"), self.pair_ids(self.data) if root != self.root else
                         self.pair_ids(root / "data"))
        self.run_cli(prep.CTL, "genre-alias", "set", "written", "here", env=self.at(root))
        if run:
            before = {path: path.stat().st_mtime_ns for path in old_files(root)}
            with runtime(self.at(root)):
                pass
            self.assertEqual({path: path.stat().st_mtime_ns for path in old_files(root)}, before)

    def test_opens_elsewhere_and_without_old_databases(self):
        self.adopt()
        self.opens(self.root)
        copied = self.copy("copied")
        self.opens(copied)
        moved = copied.rename(self.root.parent / "moved")
        self.opens(moved, run=False)
        deleted = self.copy("deleted")
        delete_old(deleted)
        self.opens(deleted)
        self.assertEqual(old_files(deleted), [])
        changed = self.copy("changed")
        replace_old(changed)
        self.opens(changed)
        # Copied again, moved, and with one old database gone and the others changed.
        both = self.copy("both", changed).rename(self.root.parent / "both-moved")
        (both / OLD[0]).unlink()
        self.opens(both)

        # In place: the old databases stop mattering where they were adopted, too.
        delete_old(self.root)
        self.opens(self.root)
        self.assertEqual(old_files(self.root), [])

    def test_earlier_adoption_is_settled_by_its_next_start(self):
        self.adopt()
        self.unsettle()
        copied = self.copy("before")
        self.refused(copied, "does not belong to this installation")
        with runtime(self.at(self.root)) as owner:
            self.assertTrue(self.receipt_file.is_file())
            self.assertTrue(self.kept.is_file())
            self.assertIsNone(owner.poll())
        self.opens(self.copy("after"))
        gone = self.copy("gone")
        delete_old(gone)
        self.opens(gone)

    def test_readers_and_second_player_write_no_receipt(self):
        self.adopt()
        self.unsettle()
        generations = self.data / "generations"
        before = prep.fingerprint(generations)
        self.storage(self.root)
        self.facts(self.root)
        self.run_cli(prep.CTL, "--json", "genre-alias", "list", env=self.at(self.root))
        self.run_cli(prep.CTL, "--json", "legacy-bridge", "relink-preview", env=self.at(self.root))
        self.digest()
        self.assertEqual(prep.fingerprint(generations), before)

        lock = self.state / "muzaiten.lock"
        holder = subprocess.Popen([sys.executable, "-c", "import fcntl,sys\nf=open(sys.argv[1],'w')\n"
                                   "fcntl.flock(f,fcntl.LOCK_EX)\nprint('held',flush=True)\nsys.stdin.read()", lock],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        try:
            self.assertEqual(holder.stdout.readline(), b"held\n")
            second = self.run_cli(prep.APP, env=self.at(self.root), expected=1)
            self.assertIn("Cannot own this profile", second.stderr)
        finally:
            holder.communicate(timeout=8)
            lock.unlink()
        self.assertEqual(prep.fingerprint(generations), before)

    def test_checkpoint_successors(self):
        def advance(root, operation):
            """Restore the profile's own checkpoint over it."""
            env = self.at(root)
            folder = root.parent / f"recovery-{operation}"
            folder.mkdir(mode=0o700)
            tip = json.loads(self.run_cli(prep.CTL, "checkpoint", "advance", folder, env=env).stdout)
            point = [folder, *(tip[key] for key in ("installation", "core_origin", "history_origin")),
                     tip["segments"][-1]["generation"], tip["segments"][-1]["sha256"], root]
            prior = json.loads(self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=env).stdout)
            self.assertEqual(prior["legacy_adoption"], self.generation)
            reply = json.loads(self.run_cli(
                prep.CTL, "checkpoint", "activate", *point, prior["prior_generation"], operation, "--own-library",
                "--bridge-successor", self.generation, env=env).stdout)
            return reply["installed"]["installation"]

        def holds(root, *aliases):
            self.assertTrue(self.storage(root)["ok"])
            self.assertEqual({row["alias"] for row in json.loads(self.run_cli(
                prep.CTL, "--json", "genre-alias", "list", env=self.at(root)).stdout)}, set(aliases))

        def note(root, alias):
            self.run_cli(prep.CTL, "genre-alias", "set", alias, "kept", env=self.at(root))

        self.adopt()
        note(self.root, "adopted")
        self.unsettle()
        first = advance(self.root, "first")
        note(self.root, "first")
        self.refused(self.copy("unsettled"), "does not belong to this installation")
        with runtime(self.at(self.root)):
            self.assertTrue(self.receipt_file.is_file())

        copied = self.copy("copied")
        delete_old(copied)
        holds(copied, "adopted", "first")
        second = advance(copied, "second")
        note(copied, "second")
        moved = copied.rename(self.root.parent / "moved")
        holds(moved, "adopted", "first", "second")
        self.assertEqual(len({self.generation, first, second}), 3)
        with runtime(self.at(moved)):
            pass
        self.assertEqual(old_files(moved), [])

        # The successor's own identity still counts.
        shutil.copy2(moved / "data/generations" / first / "core.sqlite", moved / "data/generations" / second)
        self.refused(moved, "does not match its activation receipt")

    def test_foreign_pair_and_damaged_receipts_refuse(self):
        self.adopt()
        with check_cutover.LegacyCutover().fixture() as other:
            foreign = other.prepare("settled")["generation"]
            other.cutover("confirm")
            pair = other.data / "generations" / foreign
            swapped = self.copy("swapped")
            for name in ("core.sqlite", "history.sqlite"):
                shutil.copy2(pair / name, swapped / "data/generations" / self.generation)
            # The databases alone: every reader, writer and player refuses to open them.
            self.run_cli(*self.command, "facts", env=self.at(swapped), expected=2)
            self.run_cli(prep.CTL, "genre-alias", "set", "written", "here", env=self.at(swapped), expected=1)
            self.run_cli(prep.APP, "--startup-probe", env=self.at(swapped), expected=2)
            for name in ("core.sqlite.accepted", "history.sqlite.accepted"):
                shutil.copy2(pair / name, swapped / "data/generations" / self.generation)
            self.refused(swapped, "does not match its adoption receipt")
            self.refused(swapped, "does not match its adoption receipt", self.generation)
            borrowed = self.copy("borrowed")
            shutil.copy2(other.data / "generations/.legacy-settled.json", borrowed / RECEIPT)
            self.refused(borrowed, "does not match the legacy adoption receipt")

        for name, text in ((".legacy-settled.json", "Invalid settled adoption receipt"),
                           (".legacy-adoption.json", "Invalid legacy adoption receipt")):
            path = self.data / "generations" / name
            valid = path.read_bytes()
            for damage in (b"", b"{", b"[]", valid[:-9]):
                with self.subTest(receipt=name, damage=damage[-20:]):
                    path.write_bytes(damage)
                    self.refused(self.root, text)
                    self.assertEqual(path.read_bytes(), damage)
            path.write_bytes(valid)
            path.chmod(0o644)
            self.refused(self.root, text)
            path.chmod(0o600)
        adoption = self.data / "generations/.legacy-adoption.json"
        valid = adoption.read_bytes()
        adoption.write_bytes(valid.replace(b'"operation":"settled"', b'"operation":"another"'))
        self.assertNotEqual(adoption.read_bytes(), valid)
        self.refused(self.root, "does not match the legacy adoption receipt")
        adoption.write_bytes(valid)
        self.opens(self.root, run=False)

    def test_interrupted_and_rolled_back_keep_their_place(self):
        self.adopt()
        copied = self.copy("interrupted")
        (copied / "data/generations/selected.cbor").unlink()
        for selector in ("selected", "legacy", self.generation):
            self.refused(copied, "does not belong to this installation", selector)
        selected = self.data / "generations/selected.cbor"
        pointer = selected.read_bytes()
        selected.unlink()
        self.refused(self.root, "Finish the interrupted legacy adoption")
        self.assertTrue(self.cutover("confirm")["settled"])
        self.assertEqual(selected.read_bytes(), pointer)

        self.assertFalse(self.cutover("rollback")["settled"])
        self.assertTrue(self.storage(self.root, generation="legacy")["ok"])
        self.refused(self.copy("rolled-back"), "does not belong to this installation", "legacy")
        self.assertTrue(self.cutover("resume")["settled"])
        self.opens(self.copy("resumed"), run=False)
        # Choosing the old storage by hand still checks it in place.
        self.refused(self.root.parent / "resumed", "does not belong to this installation", "legacy")

    def test_offline_steps_name_the_old_database(self):
        self.adopt()
        history, spare = self.data / "history.sqlite", self.workspace / "spare"
        verbs = ("rollback", "resume", "recover-matches", "confirm")
        shutil.copy2(history, spare)
        history.rename(self.workspace / "original")
        for verb in verbs:
            with self.subTest(missing=verb):
                issue = self.cutover(verb, 2)["issues"][0]
                self.assertEqual(issue["path"], str(history))
                self.assertIn("missing", issue["error"])
        shutil.copy2(spare, history)
        for verb in verbs:
            with self.subTest(replaced=verb):
                self.assertIn("original databases were moved, copied or replaced",
                              self.cutover(verb, 2)["issues"][0]["error"])
        (self.workspace / "original").rename(history)
        with prep.connect(history) as db, db:
            db.execute("UPDATE listens SET title='Edited later'")
        for verb in verbs[1:]:
            with self.subTest(changed=verb):
                self.assertIn("cut changed in history.sqlite", self.cutover(verb, 2)["issues"][0]["error"])
        self.opens(self.root, run=False)
        self.assertEqual(self.cutover("rollback")["selected"], "legacy")

    @unittest.skipUnless(shutil.which("strace"), "strace marks the points to stop at")
    def test_kill_at_any_point_leaves_a_profile_that_opens(self):
        self.adopt()
        self.unsettle()
        probe = [prep.APP, "--startup-probe"]
        points = []
        for call in ("fchmod", "write", "fsync", "rename", "renameat"):
            for point in range(1, 40):
                for leftover in (self.receipt_file, self.kept):
                    leftover.unlink(missing_ok=True)
                result = subprocess.run(["strace", "-f", "-qq", "-o", "/dev/null", "-e", f"trace={call}", "-e",
                                         f"inject={call}:signal=KILL:when={point}", *probe],
                                        env=self.at(self.root), capture_output=True, timeout=30)
                self.assertTrue(self.storage(self.root)["ok"], (call, point))
                if result.returncode == 0:
                    break
                self.assertEqual(result.returncode, -signal.SIGKILL, result.stderr)
                points.append((call, point, self.kept.exists(), self.receipt_file.exists()))
                if self.receipt_file.exists():
                    break
        # Both files and their directories are synced, before and after each appears.
        reached = {(kept, settled) for _, _, kept, settled in points}
        self.assertEqual(reached, {(False, False), (True, False), (True, True)}, points)
        self.assertGreaterEqual(len(points), 9, points)
        self.receipt_file.unlink(missing_ok=True)
        self.run_cli(*probe, env=self.at(self.root))
        self.assertTrue(self.receipt_file.is_file())
        self.opens(self.copy("copied"))


if __name__ == "__main__":
    os.umask(0o077)
    unittest.main()
