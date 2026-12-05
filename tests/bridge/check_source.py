"""Production source inspection and refusal through muzaiten and startup."""

from contextlib import closing
import hashlib
import json
import os
import select
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import legacy_fixture

CTL, APP, CONTRACT = (Path(sys.argv.pop(1)).resolve() for _ in range(3))


def connect(path):
    return closing(sqlite3.connect(path.as_uri() + "?mode=rw", uri=True))


def fingerprint(root):
    protected = {}
    for path in sorted(root.rglob("*")):
        if path.is_file() and ("sqlite" in path.name or "media" in path.parts or path.name == "selected.cbor"):
            with path.open("rb") as stream:
                protected[str(path.relative_to(root))] = (hashlib.file_digest(stream, "sha256").hexdigest(),
                                                         path.stat().st_mtime_ns)
    return protected


class ClosedSourceTest(unittest.TestCase):
    def setUp(self):
        trial = self.enterContext(tempfile.TemporaryDirectory(prefix="legacy-source-"))
        self.root = Path(trial) / "profile"
        self.root.mkdir(mode=0o700)
        self.data = self.root / "data"
        legacy_fixture.seed(CONTRACT, self.data)
        (self.data / ".synthetic-legacy-bridge").unlink()
        state = self.root / "state"
        state.mkdir(mode=0o700)
        shutil.move(self.data / "state.sqlite", state / "state.sqlite")
        self.library = self.data / "library.sqlite"
        self.playlists = self.data / "playlists.sqlite"
        self.command = [CTL, "--json", "legacy-bridge", "inspect"]
        self.env = dict(os.environ, MUZAITEN_STATE_ROOT=str(self.root), MUZAITEN_STORE_GENERATION="legacy")

    def run_cmd(self, command):
        return subprocess.run(command, env=self.env, capture_output=True, text=True, timeout=15)

    def inspect(self, status=0):
        before = fingerprint(self.root)
        result = self.run_cmd(self.command)
        self.assertEqual(result.returncode, status, (result.stdout, result.stderr))
        self.assertEqual(fingerprint(self.root), before)
        self.assertFalse((self.root / "cache/legacy-bridge/cut").exists())
        document = json.loads(result.stdout)
        self.assertEqual(document["schema"], "muzaiten-legacy-source/1")
        self.assertEqual(document["ok"], status == 0)
        self.assertNotIn(legacy_fixture.SCROBBLE_TOKEN, result.stdout + result.stderr)
        self.assertNotIn(legacy_fixture.PRIVATE_ACCOUNT, result.stdout + result.stderr)
        return document

    def test_historical_profile_with_committed_wal_row(self):
        # The writer exits without a checkpoint. The immutable main file
        # still contains the pre-commit value.
        code = """import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute('PRAGMA journal_mode=WAL')
db.execute('PRAGMA wal_autocheckpoint=0')
db.execute("INSERT INTO tracks(id,path,parent_dir,filename,title,file_size,file_mtime,scanned_at,missing) "
           "VALUES(99,'/wal-only','/','wal-only','WAL only',1,1,'2026-01-01',1)")
db.commit()
os._exit(0)
"""
        subprocess.run([sys.executable, "-c", code, self.library], check=True)
        with closing(sqlite3.connect(self.library.as_uri() + "?immutable=1", uri=True)) as main:
            self.assertIsNone(main.execute("SELECT id FROM tracks WHERE id=99").fetchone())
        inspection = self.inspect()
        self.assertEqual(inspection["stores"], dict(library=19, playlists=4, history=8, state=1))
        self.assertEqual(inspection["rows"]["library"]["local_tracks"], 12)
        self.assertEqual(inspection["rows"]["library"]["missing_local_tracks"], 1)
        self.assertEqual(inspection["rows"]["playlists"]["missing_without_scan_mark"], 1)
        self.assertNotIn("scan_marked_missing", inspection["rows"]["playlists"])
        self.assertEqual(inspection["rows"]["history"]["listens"], 2)
        self.assertEqual(inspection["rows"]["history"]["play_events"], 1)
        self.assertEqual(inspection["rows"]["state"]["queue_settings"], 3)
        self.assertEqual(len(inspection["copies"]["library"]["wal_sha256"]), 64)
        self.assertEqual(self.inspect()["source_digest"], inspection["source_digest"])

    def test_native_upgrade_and_mpd_publication(self):
        migration = self.run_cmd([CTL, "--json", "genre-alias", "list"])
        self.assertEqual(migration.returncode, 0, migration.stderr)
        with connect(self.library) as db, db:
            # Exercise real migrations and publication objects with modelled
            # batches for a single URI.
            db.execute("DELETE FROM app_settings WHERE key='lastfm.sessionKey'")
            db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            db.executemany("INSERT INTO mpd_import_batches VALUES(?)", [("published",), ("unpublished",)])
            db.executemany("INSERT INTO mpd_import_tracks(batch,uri,title,payload_bytes) VALUES(?,'01.flac',?,24)",
                           [("published", "Published title"), ("unpublished", "Unpublished title")])
            db.execute("INSERT INTO mpd_catalogues(source,batch,music_directory,config_path)"
                       " VALUES('synthetic','published','/synthetic','/synthetic/config')")
            self.assertEqual(db.execute("SELECT title FROM published_mpd_catalogue").fetchall(), [("Published title",)])
        partial = self.inspect()
        self.assertEqual(partial["stores"], dict(library=20, playlists=4, history=8, state=1))
        self.assertEqual(partial["rows"]["library"]["mpd_published_tracks"], 1)
        self.assertEqual(partial["rows"]["library"]["mpd_unpublished_tracks"], 1)
        image_dir = self.root.parent / "images"
        startup = self.run_cmd([APP, "--demo-screens", image_dir, "--demo-size", "640x480",
                                "--demo-file-explorer-system-path", self.root])
        self.assertEqual(startup.returncode, 0, startup.stderr)
        with connect(self.playlists) as db, db:
            db.execute("UPDATE playlist_items SET status='missing', scan_missing=1 WHERE ordinal=0")
        inspection = self.inspect()
        self.assertEqual(inspection["stores"], dict(library=20, playlists=5, history=9, state=1))
        library = inspection["rows"]["library"]
        self.assertEqual(library["local_tracks"], 11)
        self.assertEqual(library["mpd_published_tracks"], 1)
        self.assertEqual(library["mpd_unpublished_tracks"], 1)
        self.assertEqual(library["mpd_legacy_fallback_tracks"], 0)
        self.assertEqual(inspection["rows"]["playlists"]["scan_marked_missing"], 1)
        self.assertEqual(inspection["rows"]["playlists"]["missing_without_scan_mark"], 1)
        self.assertNotIn("Unpublished title", json.dumps(inspection))

    def test_shape_refusal_before_startup_writes(self):
        with connect(self.playlists) as db, db:
            db.execute("ALTER TABLE playlist_items DROP COLUMN source_text")
        report = self.inspect(2)
        self.assertEqual(report["issues"][0]["store"], "playlists")
        before = fingerprint(self.root)
        startup = self.run_cmd([APP, "--check-storage"])
        self.assertEqual(startup.returncode, 2, startup.stderr)
        self.assertEqual(json.loads(startup.stdout)["issues"][0]["store"], "playlists")
        self.assertEqual(fingerprint(self.root), before)
        self.assertEqual(self.run_cmd([APP]).returncode, 2)
        self.assertEqual(fingerprint(self.root), before)

    def test_future_version_is_refused(self):
        with connect(self.library) as db, db:
            db.execute("CREATE TABLE unsupported_future_shape(id INTEGER PRIMARY KEY)")
            db.execute("INSERT INTO schema_migrations VALUES(21,'2026-01-01')")
        report = self.inspect(2)
        self.assertEqual(report["issues"][0]["store"], "library")
        self.assertIn("Unsupported schema version 21", report["issues"][0]["error"])

    def test_busy_sqlite_writer(self):
        # An unrelated file close would drop SQLite's POSIX locks if this
        # process both held the connection and fingerprinted the database.
        code = """import sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute('PRAGMA journal_mode=' + sys.argv[2])
db.execute('BEGIN IMMEDIATE')
db.execute("UPDATE playlist_items SET status='missing'")
print('locked', flush=True)
sys.stdin.readline()
db.rollback()
db.close()
"""
        for journal in ("DELETE", "WAL"):
            with self.subTest(journal=journal), subprocess.Popen(
                [sys.executable, "-c", code, self.playlists, journal],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True,
            ) as writer:
                try:
                    self.assertTrue(select.select([writer.stdout], [], [], 5)[0])
                    self.assertEqual(writer.stdout.readline().strip(), "locked")
                    report = self.inspect(2)
                    self.assertIn("active SQLite connection", report["issues"][0]["error"])
                finally:
                    writer.communicate("\n", timeout=5)

    def test_existing_unowned_scratch_is_preserved(self):
        scratch = self.root.parent / "scratch"
        cut = scratch / "legacy-bridge" / "cut"
        cut.parent.mkdir(mode=0o700, parents=True)
        cut.mkdir(mode=0o700)
        unrelated = cut / "library.sqlite"
        shutil.copyfile(self.library, unrelated)
        before = fingerprint(cut)
        result = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("ownership marker", json.loads(result.stdout)["issues"][0]["error"])
        self.assertEqual(fingerprint(cut), before)

    def test_legacy_playback_stage_cut_reclaimed_and_foreign_file_refused(self):
        scratch = self.root.parent / "scratch-playback"
        cut = scratch / "legacy-bridge" / "cut"

        def make_owned_cut():
            cut.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            cut.mkdir(mode=0o700)
            info = cut.stat()
            marker = cut / f".muzaiten-legacy-cut-v1-{info.st_dev}-{info.st_ino}"
            marker.write_bytes(b"")
            marker.chmod(0o600)
            return marker

        make_owned_cut()
        for name in ("playback.Ab12Cd", "playback.Ab12Cd-journal"):
            staged = cut / name
            staged.write_bytes(b"interrupted")
            staged.chmod(0o600)
        result = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(result.returncode, 0, (result.stdout, result.stderr))
        self.assertFalse(cut.exists())

        make_owned_cut()
        for name in ("playback.Ab12Cd", "playback.Ab12Cd-journal"):
            staged = cut / name
            staged.write_bytes(b"interrupted")
            staged.chmod(0o600)
        backup = cut / "playback.backup"
        backup.write_bytes(b"user-backup")
        backup.chmod(0o644)
        refused_backup = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(refused_backup.returncode, 2, (refused_backup.stdout, refused_backup.stderr))
        self.assertIn("Unexpected files in the scratch cut directory",
                      json.loads(refused_backup.stdout)["issues"][0]["error"])
        self.assertEqual(backup.read_bytes(), b"user-backup")
        self.assertEqual((cut / "playback.Ab12Cd").read_bytes(), b"interrupted")
        self.assertEqual((cut / "playback.Ab12Cd-journal").read_bytes(), b"interrupted")
        shutil.rmtree(cut)

        make_owned_cut()
        bad_journal = cut / "playback.Ab12Cd-journal"
        bad_journal.write_bytes(b"non-private-journal")
        bad_journal.chmod(0o644)
        refused_journal = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(refused_journal.returncode, 2, (refused_journal.stdout, refused_journal.stderr))
        self.assertIn("Unexpected files in the scratch cut directory",
                      json.loads(refused_journal.stdout)["issues"][0]["error"])
        self.assertEqual(bad_journal.read_bytes(), b"non-private-journal")
        shutil.rmtree(cut)

        make_owned_cut()
        foreign = cut / "unrelated.txt"
        foreign.write_bytes(b"keep")
        foreign.chmod(0o600)
        refused = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(refused.returncode, 2, (refused.stdout, refused.stderr))
        self.assertIn("Unexpected files in the scratch cut directory", json.loads(refused.stdout)["issues"][0]["error"])
        self.assertEqual(foreign.read_bytes(), b"keep")
        shutil.rmtree(cut)

        external = self.root.parent / "external-target"
        external.write_bytes(b"outside")
        external.chmod(0o600)
        make_owned_cut()
        link = cut / "playback.Ab12Cd"
        link.symlink_to(external)
        refused_link = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(refused_link.returncode, 2, (refused_link.stdout, refused_link.stderr))
        self.assertIn("Unexpected files in the scratch cut directory", json.loads(refused_link.stdout)["issues"][0]["error"])
        self.assertTrue(link.is_symlink())
        self.assertEqual(external.read_bytes(), b"outside")
        shutil.rmtree(cut)

        make_owned_cut()
        hardlink = cut / "playback.Xy90Za"
        os.link(external, hardlink)
        refused_hardlink = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(refused_hardlink.returncode, 2, (refused_hardlink.stdout, refused_hardlink.stderr))
        self.assertIn("Unexpected files in the scratch cut directory", json.loads(refused_hardlink.stdout)["issues"][0]["error"])
        self.assertTrue(hardlink.exists())
        self.assertEqual(external.read_bytes(), b"outside")
        shutil.rmtree(cut)

        # Non-private (0644), read-only (0400), executable (0700), symlinked, or hardlinked
        # scrobble-delivery.sqlite* files inside an owned cut dir must be refused and preserved
        # untouched, while exact mode-0600 single-link regular copies are reclaimed cleanly.
        delivery_names = (
            "scrobble-delivery.sqlite",
            "scrobble-delivery.sqlite-wal",
            "scrobble-delivery.sqlite-shm",
            "scrobble-delivery.sqlite-journal",
        )
        for name in delivery_names:
            for bad_mode in (0o644, 0o400, 0o700):
                make_owned_cut()
                staged_delivery = cut / name
                staged_delivery.write_bytes(b"preserve-delivery-scratch")
                staged_delivery.chmod(bad_mode)
                refused_delivery = self.run_cmd([*self.command, "--scratch", scratch])
                self.assertEqual(refused_delivery.returncode, 2, (name, oct(bad_mode), refused_delivery.stdout, refused_delivery.stderr))
                self.assertIn("Unexpected files in the scratch cut directory",
                              json.loads(refused_delivery.stdout)["issues"][0]["error"])
                self.assertEqual(staged_delivery.read_bytes(), b"preserve-delivery-scratch")
                self.assertEqual(staged_delivery.stat().st_mode & 0o777, bad_mode)
                shutil.rmtree(cut)

            make_owned_cut()
            link_delivery = cut / name
            link_delivery.symlink_to(external)
            refused_del_link = self.run_cmd([*self.command, "--scratch", scratch])
            self.assertEqual(refused_del_link.returncode, 2, (name, refused_del_link.stdout, refused_del_link.stderr))
            self.assertTrue(link_delivery.is_symlink())
            self.assertEqual(external.read_bytes(), b"outside")
            shutil.rmtree(cut)

            make_owned_cut()
            hardlink_delivery = cut / name
            os.link(external, hardlink_delivery)
            refused_del_hl = self.run_cmd([*self.command, "--scratch", scratch])
            self.assertEqual(refused_del_hl.returncode, 2, (name, refused_del_hl.stdout, refused_del_hl.stderr))
            self.assertTrue(hardlink_delivery.exists())
            self.assertEqual(external.read_bytes(), b"outside")
            shutil.rmtree(cut)

        make_owned_cut()
        for name in delivery_names:
            valid_delivery = cut / name
            valid_delivery.write_bytes(b"owned-private-delivery-copy")
            valid_delivery.chmod(0o600)
        reclaimed_delivery = self.run_cmd([*self.command, "--scratch", scratch])
        self.assertEqual(reclaimed_delivery.returncode, 0, (reclaimed_delivery.stdout, reclaimed_delivery.stderr))
        self.assertFalse(cut.exists())

    def test_live_native_owner(self):
        # Keep the real runtime open and wait for its IPC owner to publish.
        with connect(self.library) as db, db:
            db.execute("DELETE FROM app_settings WHERE key='lastfm.sessionKey'")
            db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
        with subprocess.Popen([APP], env=self.env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as app:
            try:
                lock = self.root / "state/muzaiten.lock"
                deadline = time.monotonic() + 10
                while not lock.is_file() and app.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.02)
                self.assertTrue(lock.is_file())
                result = self.run_cmd(self.command)
                self.assertEqual(result.returncode, 2, result.stderr)
                self.assertIn("profile lease", json.loads(result.stdout)["issues"][0]["error"])
            finally:
                app.terminate()
                try:
                    app.wait(timeout=20)
                except subprocess.TimeoutExpired:
                    app.kill()
                    app.wait(timeout=5)
                    raise


if __name__ == "__main__":
    unittest.main()
