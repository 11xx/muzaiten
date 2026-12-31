"""The toolchain installer replaces only a toolchain, never other files."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class CloudSetupTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-cloud-setup-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        commands = self.root / "commands"
        commands.mkdir()
        # The machine passes every requirement, and any download is refused.
        for name, body in {
            "curl": 'echo "curl $*" >> "$COMMAND_LOG"\nexit 7\n',
            "unshare": "exit 0\n",
            "df": 'printf "x x x 9999999 x x\\n"\n',
        }.items():
            (commands / name).write_text("#!/bin/sh\n" + body)
            (commands / name).chmod(0o755)
        self.log = self.root / "log"
        self.env = dict(os.environ, PATH=f"{commands}:{os.environ['PATH']}", COMMAND_LOG=str(self.log))

    def run_setup(self, target):
        result = subprocess.run([ROOT / "tools/cloud/setup.sh"], cwd=self.root, text=True, capture_output=True,
                                env=dict(self.env, MUZAITEN_TOOLCHAIN=str(target)))
        downloads = self.log.read_text().count("--remote-name-all")
        self.log.unlink()
        self.assertNotEqual(result.returncode, 0)
        return result.stderr, downloads

    def test_a_directory_with_other_files_is_refused(self):
        target = self.root / "documents"
        target.mkdir()
        (target / "notes").write_text("keep\n")
        errors, downloads = self.run_setup(target)
        self.assertEqual(downloads, 0, "the installation went ahead")
        self.assertIn("not a toolchain", errors)
        self.assertEqual((target / "notes").read_text(), "keep\n")

    def test_an_empty_directory_and_an_old_toolchain_are_replaced(self):
        target = self.root / "toolchain"
        target.mkdir()
        self.assertEqual(self.run_setup(target)[1], 1)
        (target / "stamp").write_text("older\n")
        self.assertEqual(self.run_setup(target)[1], 1)


if __name__ == "__main__":
    unittest.main()
