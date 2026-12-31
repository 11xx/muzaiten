"""A parallel rebuild finishes cleaning before it builds."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MakeRebuildTest(unittest.TestCase):
    def test_parallel_goals_keep_the_new_build(self):
        for goals in (["rebuild"], ["clean", "build"]):
            with self.subTest(goals):
                self.check(goals)

    def check(self, goals):
        with tempfile.TemporaryDirectory(prefix="muzaiten-rebuild-") as scratch:
            root = Path(scratch)
            shutil.copy(ROOT / "Makefile", root / "Makefile")
            commands = root / "commands"
            commands.mkdir()
            # Removing a large tree takes a while. The stand-in for CMake writes
            # one file when it configures and one when it builds.
            for name, body in {
                "rm": f'sleep 0.5\nexec {shutil.which("rm")} "$@"\n',
                "cmake": 'mkdir -p out\ncase "$1" in --build) touch out/built ;; *) touch out/configured ;; esac\n',
            }.items():
                (commands / name).write_text("#!/bin/sh\n" + body)
                (commands / name).chmod(0o755)
            (root / "out").mkdir()
            (root / "out/stale").touch()
            env = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS")}
            env["PATH"] = f"{commands}:{env['PATH']}"
            result = subprocess.run(["make", "-j2", *goals, "BUILD_DIR=out", "COMPILER_CACHE="],
                                    cwd=root, env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertEqual({path.name for path in (root / "out").glob("*")}, {"configured", "built"})


if __name__ == "__main__":
    unittest.main()
