"""tools/test-session reaches a checkout and build tree that live under /tmp."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


# The kernel may refuse one session inside another, as CTest would need.
NESTED = unittest.skipIf(
    subprocess.run(["bwrap", "--unshare-pid", "--ro-bind", "/", "/", "--proc", "/proc", "true"],
                   stderr=subprocess.DEVNULL).returncode, "sessions cannot be nested here")


class TestSessionTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-test-session-", dir="/tmp")
        self.addCleanup(scratch.cleanup)
        self.checkout = Path(scratch.name) / "checkout"
        (self.checkout / "tools").mkdir(parents=True)
        (self.checkout / "build").mkdir()
        (self.checkout / "source").write_text("source\n")
        (self.checkout / "build/artifact").write_text("artifact\n")
        shutil.copy(ROOT / "tools/test-session", self.checkout / "tools/test-session")

    def test_checkout_and_build_are_mounted_over_the_private_tmp(self):
        commands = self.checkout.parent / "commands"
        commands.mkdir()
        (commands / "bwrap").write_text('#!/bin/sh\nprintf "%s\\n" "$@"\n')
        (commands / "bwrap").chmod(0o755)
        env = dict(os.environ, PATH=f"{commands}:{os.environ['PATH']}")
        mounts = subprocess.check_output(["tools/test-session", "build", "true"], cwd=self.checkout,
                                         env=env, text=True)
        checkout = self.checkout.resolve()
        order = [mounts.find(mount) for mount in (
            "--tmpfs\n/tmp\n", f"--ro-bind\n{checkout}\n{checkout}\n",
            f"--bind\n{checkout}/build\n{checkout}/build\n")]
        self.assertNotIn(-1, order, mounts)
        self.assertEqual(order, sorted(order), mounts)

    def session(self, script):
        return subprocess.run(["tools/test-session", "build", "sh", "-c", script], cwd=self.checkout,
                              text=True, capture_output=True, timeout=30)

    @NESTED
    def test_checkout_is_readable_and_only_the_build_is_writable(self):
        result = self.session("cat source build/artifact && touch build/result && ! touch changed")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "source\nartifact\n")
        self.assertTrue((self.checkout / "build/result").exists())
        self.assertFalse((self.checkout / "changed").exists())

    @NESTED
    def test_other_temporary_files_stay_hidden(self):
        with tempfile.NamedTemporaryFile(dir="/tmp") as other:
            result = self.session(f'test ! -e "{other.name}" && test -z "$(ls -A /tmp/home)"')
        self.assertEqual(result.returncode, 0, result.stderr)


if __name__ == "__main__":
    unittest.main()
