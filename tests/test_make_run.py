"""The launch targets find a build directory given as an absolute path."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class MakeRunTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-make-run-")
        self.addCleanup(scratch.cleanup)
        self.checkout = Path(scratch.name) / "checkout"
        self.build = self.checkout / "out"
        self.build.mkdir(parents=True)
        shutil.copy(ROOT / "Makefile", self.checkout / "Makefile")
        for program, body in ((self.build / "muzaiten", 'echo "started $*"\n'),
                              (self.checkout / "cmake", "exit 0\n")):
            program.write_text("#!/bin/sh\n" + body)
            program.chmod(0o755)

    def launch(self, target, build):
        env = {key: value for key, value in os.environ.items() if key not in ("MAKEFLAGS", "MFLAGS")}
        return subprocess.run(["make", target, f"BUILD_DIR={build}", "COMPILER_CACHE=",
                               f"CMAKE={self.checkout / 'cmake'}"],
                              cwd=self.checkout, env=env, text=True, capture_output=True)

    def test_relative_and_absolute_build_directories(self):
        for target in ("run", "dev"):
            for build in ("out", self.build):
                with self.subTest(target=target, build=str(build)):
                    result = self.launch(target, build)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertIn("started gui --verbose", result.stdout)


if __name__ == "__main__":
    unittest.main()
