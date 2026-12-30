"""The packaging tool accepts the documented manifest and names what is wrong with others."""

import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class ExtensionReleaseTool(unittest.TestCase):
    def package(self, executable, manifests=("example.tool",)):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "package"
            (source / "bin").mkdir(parents=True)
            for name in ("extension", "bin/helper"):
                (source / name).write_text("#!/bin/sh\n")
            for name in manifests:
                (source / f"{name}.extension.json").write_text(json.dumps(
                    {"manifest_version": 1, "id": name, "version": "1", "executable": executable}))
            result = subprocess.run(
                [sys.executable, "-IB", ROOT / "tools/extension-release", source, Path(tmp) / "dist",
                 "--minimum-muzaiten", "1", "--trust", "unsigned"],
                capture_output=True, text=True, timeout=20)
            return result.returncode, result.stderr.strip()

    def test_documented_executable_can_be_packaged(self):
        guide = (ROOT / "docs/internals/extension-protocol.md").read_text()
        self.assertEqual(self.package(re.search(r'"executable": "([^"]+)"', guide).group(1)), (0, ""))
        self.assertEqual(self.package("bin/helper"), (0, ""))

    def test_errors_name_the_problem(self):
        for executable in ("./extension", "../extension"):
            code, error = self.package(executable)
            self.assertEqual(code, 1)
            self.assertIn("without ./", error)
            self.assertIn(executable, error)
        self.assertEqual(self.package("missing"), (1, "The package lacks its executable: missing"))
        for manifests in ((), ("example.one", "example.two")):
            code, error = self.package("extension", manifests)
            self.assertEqual(code, 1)
            self.assertIn("exactly one", error)


if __name__ == "__main__":
    unittest.main()
