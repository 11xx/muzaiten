"""Goals given in one make call each get the configuration they need."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

# Reports the current configuration at each step.
CMAKE = """#!/bin/sh
case "$1" in
    --build) echo "build testing=$(cat state) $4" ;;
    *) for argument; do case "$argument" in -DBUILD_TESTING=*) echo "${argument#*=}" > state ;; esac; done ;;
esac
"""
SESSION = """#!/bin/sh
echo "check testing=$(cat state)"
"""


class MakeGoalsTest(unittest.TestCase):
    def run_goals(self, *goals):
        with tempfile.TemporaryDirectory(prefix="muzaiten-make-goals-") as scratch:
            root = Path(scratch)
            shutil.copy(ROOT / "Makefile", root / "Makefile")
            (root / "tools").mkdir()
            (root / "out").mkdir()
            for path, body in ((root / "cmake", CMAKE), (root / "tools/test-session", SESSION)):
                path.write_text(body)
                path.chmod(0o755)
            env = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS")}
            output = subprocess.check_output(["make", *goals, "BUILD_DIR=out", "COMPILER_CACHE=",
                                              f"CMAKE={root / 'cmake'}"], cwd=root, env=env, text=True)
        return [line.strip() for line in output.splitlines() if line.startswith(("build testing", "check testing"))]

    def test_checks_after_a_build_use_a_test_build(self):
        for goal, sessions in (("test-all", 2), ("test-release", 1)):
            with self.subTest(goal):
                self.assertEqual(self.run_goals("build", goal),
                                 ["build testing=OFF", "build testing=ON"] + ["check testing=ON"] * sessions)
        self.assertEqual(self.run_goals("build", "test"),
                         ["build testing=OFF", "build testing=ON landing-inputs", "check testing=ON"])

    def test_a_build_after_the_checks_is_an_ordinary_build(self):
        self.assertEqual(self.run_goals("test", "build")[-1], "build testing=OFF")


if __name__ == "__main__":
    unittest.main()
