"""Launch the selected runtime on private History databases with retained WAL sidecars."""

from contextlib import closing
import fcntl
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_cutover as cutover
from check_source import APP, CTL


class HistoryStartup(unittest.TestCase):
    def setUp(self):
        case = self.enterContext(cutover.LegacyCutover().fixture())
        self.generation = case.prepare("history-startup")["generation"]
        self.assertEqual(case.cutover("confirm")["selected"], self.generation)
        self.env = case.selected()
        self.folder = case.data / "generations" / self.generation
        self.db = self.folder / "history.sqlite"
        self.wal = self.folder / "history.sqlite-wal"
        self.shm = self.folder / "history.sqlite-shm"
        self.rows = self.listen_rows()
        self.assertTrue(self.rows)
        witnesses = [self.folder / name for name in ("core.sqlite.accepted", "history.sqlite.accepted")]
        self.witnesses = {p: p.read_bytes() for p in witnesses}
        self.assertTrue(all(self.witnesses.values()))

    def listen_rows(self):
        with closing(sqlite3.connect(self.db.as_uri() + "?mode=ro", uri=True)) as db:
            return db.execute("SELECT * FROM history_listen ORDER BY rid").fetchall()

    def leave_header(self):
        with closing(sqlite3.connect(self.db)) as db:
            version, = db.execute("PRAGMA user_version").fetchone()
            db.execute(f"PRAGMA user_version={version}")
            busy, frames, checkpointed = db.execute("PRAGMA wal_checkpoint(FULL)").fetchone()
            self.assertEqual((busy, checkpointed), (0, frames))
            self.assertGreater(frames, 0)
            header = self.wal.read_bytes()[:32]
            index = self.shm.read_bytes()
        self.assertEqual(len(header), 32)
        self.assertEqual(len(index), 32768)
        self.wal.write_bytes(header)
        self.shm.write_bytes(index)

    def launch(self):
        with subprocess.Popen([APP], env=self.env, stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, text=True) as app:
            status = {}
            try:
                deadline = time.monotonic() + 30
                while app.poll() is None and time.monotonic() < deadline:
                    reply = subprocess.run([CTL, "--json", "status"], env=self.env,
                                           capture_output=True, timeout=6)
                    if reply.returncode == 0:
                        status = json.loads(reply.stdout)
                        break
                    time.sleep(0.1)
            finally:
                if app.poll() is None:
                    app.terminate()
                _, errors = app.communicate(timeout=20)
        self.assertEqual(app.returncode, 0, errors)
        self.assertEqual(status.get("generation"), self.generation, (errors, status))
        self.assertEqual(self.listen_rows(), self.rows)
        for file, expected in self.witnesses.items():
            self.assertEqual(file.read_bytes(), expected, file.name)

    def leave_frames(self, statement, parameters=()):
        # Capture a committed WAL without a second process pinning its frames at launch.
        with closing(sqlite3.connect(self.db)) as db:
            db.execute("PRAGMA wal_autocheckpoint=0")
            db.execute(statement, parameters)
            db.commit()
            files = {p: p.read_bytes() for p in (self.db, self.wal, self.shm)}
        self.assertGreater(len(files[self.wal]), 32)
        for path, contents in files.items():
            path.write_bytes(contents)

    def refuse(self, reason):
        protected = [self.db, self.wal, self.shm, *self.witnesses]
        before = {p: p.read_bytes() if p.exists() else None for p in protected}
        reply = subprocess.run([APP], env=self.env, capture_output=True, text=True, timeout=30)
        self.assertEqual(reply.returncode, 2, reply.stderr)
        issues = [issue for line in reply.stderr.splitlines() if line.startswith("{")
                  for issue in json.loads(line).get("issues", [])]
        self.assertEqual(len(issues), 1, reply.stderr)
        self.assertIn(reason, issues[0]["error"])
        for p in protected:
            self.assertEqual(p.read_bytes() if p.exists() else None, before[p], p.name)
        return issues[0]

    def test_header_and_stale_index(self):
        self.leave_header()
        self.launch()

    def test_zero_byte_wal(self):
        with closing(sqlite3.connect(self.db)) as db:
            self.assertEqual(db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone(), (0, 0, 0))
            index = self.shm.read_bytes()
        self.wal.write_bytes(b"")
        self.shm.write_bytes(index)
        self.launch()

    def test_header_without_index(self):
        self.leave_header()
        self.shm.unlink()
        self.launch()

    def leave_pair_repair_in_wal(self):
        with closing(sqlite3.connect(self.db)) as db, db:
            listener, = db.execute("SELECT listener_id FROM history_meta").fetchone()
            db.execute("UPDATE history_meta SET listener_id='other-listener'")
        self.leave_frames("UPDATE history_meta SET listener_id=?", (listener,))
        with closing(sqlite3.connect(self.db.as_uri() + "?immutable=1", uri=True)) as main:
            self.assertEqual(main.execute("SELECT listener_id FROM history_meta").fetchone(), ("other-listener",))

    def test_committed_wal_repairs_pair(self):
        self.leave_pair_repair_in_wal()
        self.launch()

    def test_valid_frames_without_index(self):
        self.leave_pair_repair_in_wal()
        self.shm.unlink()
        self.launch()

    def test_wal_only_future_version(self):
        self.leave_frames("PRAGMA user_version=1000")
        self.assert_future_version_refused()

    def assert_future_version_refused(self):
        self.assertLess(int.from_bytes(self.db.read_bytes()[60:64], "big"), 1000)
        issue = self.refuse("Unsupported History schema")
        self.assertIn("Inspect existing database", issue["error"])
        self.assertEqual((issue["store"], issue["path"]), ("History", str(self.db)))

    def test_mismatched_pair(self):
        with closing(sqlite3.connect(self.db)) as db, db:
            db.execute("UPDATE history_meta SET listener_id='other-listener'")
        self.leave_header()
        self.refuse("installation identities differ")

    def test_unsafe_index(self):
        self.leave_header()
        target = self.folder.parent / "index-sentinel"
        self.shm.rename(target)
        self.shm.symlink_to(target)
        self.refuse("alias")

    def test_contended_lease(self):
        self.leave_header()
        with (self.folder.parent / (self.generation + ".lock")).open() as lease:
            fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.refuse("exclusive generation lease")

    def test_core_open_diagnostic(self):
        core = self.folder / "core.sqlite"
        with closing(sqlite3.connect(core)) as db:
            db.execute("PRAGMA user_version=1000")
        issue = self.refuse("Unsupported Core schema")
        self.assertIn("Open database", issue["error"])
        self.assertEqual((issue["store"], issue["path"]), ("Core", str(core)))

    def test_invalid_header_checksum(self):
        self.leave_header()
        header = bytearray(self.wal.read_bytes())
        header[24] ^= 1
        self.wal.write_bytes(header)
        self.refuse("Invalid History WAL header")

    def test_wal_only_future_version_without_index(self):
        self.leave_frames("PRAGMA user_version=1000")
        self.shm.unlink()
        self.assert_future_version_refused()

    def test_wal_only_pair_mismatch_without_index(self):
        self.leave_frames("UPDATE history_meta SET listener_id='other-listener'")
        self.shm.unlink()
        issue = self.refuse("installation identities differ")
        self.assertIn("Inspect existing database", issue["error"])

    def test_wal_only_witness_mismatch_without_index(self):
        serial = int((self.folder / "history.sqlite.accepted").read_bytes().splitlines()[1])
        self.assertGreater(serial, 0)
        self.leave_frames("UPDATE ops_stamp SET token=token || '-other' WHERE serial=?", (serial,))
        self.shm.unlink()
        issue = self.refuse("acknowledged write witness")
        self.assertIn("Inspect existing database", issue["error"])

    def test_header_with_rollback_journal(self):
        self.leave_header()
        journal = self.folder / "history.sqlite-journal"
        journal.touch()
        self.refuse("rollback journal and a nonempty WAL")
        self.assertEqual(journal.read_bytes(), b"")

    def test_header_with_stale_witness(self):
        self.leave_header()
        witness = self.folder / "history.sqlite.accepted"
        fields = witness.read_bytes().splitlines()
        fields[2] += b"-other"
        witness.write_bytes(b"\n".join(fields) + b"\n")
        self.refuse("acknowledged write witness")

    def test_failed_sqlite_inspection(self):
        with closing(sqlite3.connect(self.db)) as db:
            page, = db.execute("SELECT rootpage FROM sqlite_schema WHERE name='ops_stamp'").fetchone()
            page_size, = db.execute("PRAGMA page_size").fetchone()
        self.leave_header()
        self.assertGreater(page, 1)
        with self.db.open("r+b") as main:
            main.seek((page - 1) * page_size)
            main.write(b"\x00")
        issue = self.refuse(f"SQLite result {sqlite3.SQLITE_CORRUPT}")
        self.assertIn("Inspect existing database", issue["error"])
        self.assertEqual((issue["store"], issue["path"]), ("History", str(self.db)))


if __name__ == "__main__":
    os.umask(0o077)
    unittest.main()
