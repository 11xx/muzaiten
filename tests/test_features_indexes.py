"""`muzaiten features indexes` adds a current store's missing indexes and nothing else.

It creates an index the store lacks and leaves every row, table and metadata
value as it was; it waits for no writer (exit 5 while another holds the
writer lock); it never creates a store (exit 4 for a missing path, which stays
missing); and it writes nothing to a store that already has every index.
`status` reports the indexes a store lacks.
"""
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import sys
import tempfile
import unittest

BINARY = Path(sys.argv.pop(1)).resolve()
INDEX = "idx_files_content_group"
GROUP_LOOKUP = "SELECT path FROM files WHERE content_group_id = 7"


def tree(root):
    """Every entry under root, with each file's digest."""
    return {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest() if p.is_file() else "dir"
            for p in sorted(root.rglob("*"))}


def tables(store):
    """Each table's definition and rows, in rowid order."""
    with closing(sqlite3.connect(f"file:{store}?mode=ro", uri=True)) as db:
        names = [name for (name,) in db.execute(
            "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name")]
        return {name: (db.execute("SELECT sql FROM sqlite_master WHERE name = ?", (name,)).fetchone(),
                       db.execute(f'SELECT * FROM "{name}" ORDER BY rowid').fetchall())
                for name in names}


def indexes(store):
    with closing(sqlite3.connect(f"file:{store}?mode=ro", uri=True)) as db:
        return dict(db.execute("SELECT name, sql FROM sqlite_master WHERE type = 'index' AND sql IS NOT NULL"))


def plan(store):
    with closing(sqlite3.connect(f"file:{store}?mode=ro", uri=True)) as db:
        return " ".join(row[-1] for row in db.execute("EXPLAIN QUERY PLAN " + GROUP_LOOKUP))


class FeaturesIndexesTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-feature-indexes-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("MUZAITEN_", "XDG_")) and k != "HOME"}
        self.env.update(HOME=str(self.root / "home"), MUZAITEN_STATE_ROOT=str(self.root / "state-root"),
                        PATH="/usr/bin:/bin")
        self.store = self.root / "data" / "features.sqlite"
        library = self.root / "library.sqlite"
        with closing(sqlite3.connect(library)) as db, db:
            db.execute("CREATE TABLE tracks(path TEXT, file_mtime INTEGER, file_size INTEGER,"
                       " missing INTEGER, scan_error TEXT)")
        self.store.parent.mkdir()
        # The writer's own schema, with rows, as a store last written before the
        # index shipped: identical but for the index.
        result = self.run_features("refresh", "--library", str(library), "--no-semantic")
        self.assertEqual(result.returncode, 0, result.stderr)
        with closing(sqlite3.connect(self.store)) as db, db:
            db.executemany("INSERT INTO content_groups(id) VALUES (?)", [(g,) for g in range(1, 41)])
            db.executemany("INSERT INTO files(path, mtime, size, analyzed_at, content_group_id)"
                           " VALUES (?, 1, 2, 3, ?)",
                           [(f"/synthetic/{n:03}.flac", n % 40 + 1) for n in range(200)])
            db.execute("INSERT INTO features(content_group_id, tempo_bpm, extractor, version)"
                       " VALUES (7, 120, 'cpp', 'dsp')")
            db.execute(f"DROP INDEX {INDEX}")
        self.assertNotIn(INDEX, indexes(self.store))

    def run_features(self, command, *args, store=None):
        return subprocess.run([str(BINARY), "features", command, "--features", str(store or self.store), *args],
                              env=self.env, capture_output=True, text=True, timeout=60)

    def status(self):
        result = subprocess.run([str(BINARY), "features", "status", "--features", str(self.store), "--state",
                                 str(self.root / "absent-state.sqlite"), "--provider",
                                 str(self.root / "absent-provider"), "--json"],
                                env=self.env, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        return json.loads(result.stdout)

    def test_creates_missing_index_and_changes_no_rows(self):
        before = tables(self.store)
        self.assertEqual(self.status()["missing_indexes"], [INDEX])
        self.assertNotIn(INDEX, plan(self.store))

        result = self.run_features("indexes", "--json")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(json.loads(result.stdout), {"created": [INDEX]})

        self.assertEqual(indexes(self.store)[INDEX],
                         f"CREATE INDEX {INDEX} ON files(content_group_id)")
        self.assertIn(INDEX, plan(self.store))
        self.assertEqual(tables(self.store), before)
        self.assertEqual(self.status()["missing_indexes"], [])
        self.assertFalse(Path(f"{self.store}.lock").exists())

    def test_busy_while_another_holder_has_the_lock(self):
        # A live process named in the lock file holds it, as QLockFile records one.
        lock = Path(f"{os.path.realpath(self.store)}.lock")
        lock.write_text(f"{os.getpid()}\n{Path('/proc/self/exe').resolve().name}\n{socket.gethostname()}\n")
        self.addCleanup(lock.unlink, missing_ok=True)
        before = tree(self.root)
        result = self.run_features("indexes")
        self.assertEqual(result.returncode, 5, result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertIn("feature store is busy", result.stderr)
        self.assertEqual(tree(self.root), before)
        self.assertNotIn(INDEX, indexes(self.store))

    def test_refuses_a_missing_store_and_leaves_it_missing(self):
        cases = (self.store.parent / "absent.sqlite", self.root / "absent-dir" / "nested" / "features.sqlite")
        for store in cases:
            with self.subTest(store=str(store.relative_to(self.root))):
                before = tree(self.root)
                result = self.run_features("indexes", store=store)
                self.assertEqual(result.returncode, 4, result.stderr)
                self.assertEqual(result.stdout, "")
                self.assertIn(f"feature store absent: {store} does not exist", result.stderr)
                self.assertEqual(tree(self.root), before)
                self.assertFalse(store.exists())

    def test_refuses_another_schema_unchanged(self):
        with closing(sqlite3.connect(self.store)) as db, db:
            db.execute("UPDATE meta SET value = '4' WHERE key = 'schema_version'")
        before = tree(self.root)
        result = self.run_features("indexes")
        self.assertEqual(result.returncode, 4, result.stderr)
        self.assertIn(f"feature store unsupported: {self.store} has schema version 4", result.stderr)
        self.assertEqual(tree(self.root), before)

    def test_no_op_on_a_store_with_every_index(self):
        self.assertEqual(self.run_features("indexes").returncode, 0)
        # The observer stays open across the run, so data_version reveals a
        # commit by any other connection.
        with closing(sqlite3.connect(f"file:{self.store}?mode=ro", uri=True)) as observer:
            version = observer.execute("PRAGMA data_version").fetchone()[0]
            dump = list(observer.iterdump())
            result = self.run_features("indexes")
            self.assertEqual((result.returncode, result.stderr), (0, ""))
            self.assertEqual(result.stdout, "indexes up to date\n")
            self.assertEqual(observer.execute("PRAGMA data_version").fetchone()[0], version)
            self.assertEqual(list(observer.iterdump()), dump)

    def test_checkpoints_nonempty_wal_when_indexes_up_to_date(self):
        self.assertEqual(self.run_features("indexes").returncode, 0)
        wal = Path(f"{self.store}-wal")
        # Hold a read-only connection open across writer close so SQLite cannot
        # auto-checkpoint on close, leaving a real non-empty WAL on disk.
        with closing(sqlite3.connect(f"file:{self.store}?mode=ro", uri=True)) as holder:
            holder.execute("SELECT count(*) FROM files").fetchone()
            with closing(sqlite3.connect(self.store)) as db:
                db.execute("PRAGMA journal_mode=WAL")
                db.execute("PRAGMA wal_autocheckpoint=0")
                with db:
                    db.execute("INSERT INTO content_groups(id) VALUES (999)")
        self.assertTrue(wal.exists() and wal.stat().st_size > 0)
        result = self.run_features("indexes")
        self.assertEqual((result.returncode, result.stderr), (0, ""))
        self.assertEqual(result.stdout, "indexes up to date\n")
        self.assertTrue(not wal.exists() or wal.stat().st_size == 0)


if __name__ == "__main__":
    unittest.main()
