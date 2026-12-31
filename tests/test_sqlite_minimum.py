"""Configuring refuses a SQLite that the sources cannot be compiled or run with."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CMAKE = sys.argv.pop(1) if len(sys.argv) > 1 else "cmake"


class SqliteMinimumTest(unittest.TestCase):
    def configure(self, version):
        lookup = re.search(r"^find_package\(SQLite3 .*\)$", (ROOT / "CMakeLists.txt").read_text(), re.M)
        with tempfile.TemporaryDirectory(prefix="muzaiten-sqlite-minimum-") as scratch:
            root = Path(scratch)
            (root / "CMakeLists.txt").write_text(
                f"cmake_minimum_required(VERSION 4.0)\nproject(sqlite_minimum NONE)\n{lookup.group()}\n")
            (root / "sqlite3.h").write_text(f'#define SQLITE_VERSION "{version}"\n')
            (root / "libsqlite3.so").touch()
            return subprocess.run([CMAKE, "-S", root, "-B", root / "build", f"-DSQLite3_INCLUDE_DIR={root}",
                                   f"-DSQLite3_LIBRARY={root / 'libsqlite3.so'}"],
                                  text=True, capture_output=True)

    def test_version_without_extended_open_codes_is_refused(self):
        # SqliteDb opens every store with SQLITE_OPEN_EXRESCODE, new in 3.37.
        # RETURNING needs 3.35 and sqlite_schema needs 3.33.
        for version in ("3.31.1", "3.34.1", "3.36.0"):
            with self.subTest(version):
                result = self.configure(version)
                self.assertNotEqual(result.returncode, 0, f"SQLite {version} was accepted")
                self.assertIn(version, result.stderr)

    def test_oldest_supported_version_is_accepted(self):
        result = self.configure("3.37.0")
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
