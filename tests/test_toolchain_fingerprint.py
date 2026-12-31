"""A library upgrade marks the objects built against its old headers as stale."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CMAKE = sys.argv.pop(1) if len(sys.argv) > 1 else "cmake"
MODULES = ("atspi-2", "freetype2", "gstreamer-1.0", "harfbuzz", "json-c", "libcurl", "libjxl",
           "libjxl_threads", "libpipewire-0.3", "libsecret-1", "libsystemd", "libtiff-4", "libwebp", "mimalloc",
           "sdl3", "taglib")


class ToolchainFingerprintTest(unittest.TestCase):
    def test_every_library_counts(self):
        with tempfile.TemporaryDirectory(prefix="muzaiten-fingerprint-") as scratch:
            root = Path(scratch)
            packages = root / "pkgconfig"
            packages.mkdir()
            versions = {}
            for index, module in enumerate(MODULES):
                query = subprocess.run(["pkg-config", "--variable=pcfiledir", module], text=True, capture_output=True)
                original = Path(query.stdout.strip()) / f"{module}.pc"
                if query.returncode:  # Some of the libraries are optional.
                    continue
                versions[module] = f"999.{index}.1"
                text = original.read_text().replace("${pcfiledir}", str(original.parent))
                (packages / original.name).write_text(
                    re.sub(r"^Version:.*$", f"Version: {versions[module]}", text, flags=re.M))
            env = dict(os.environ, PKG_CONFIG_PATH=str(packages))
            subprocess.run([CMAKE, "-S", ROOT, "-B", root / "build", "-DBUILD_TESTING=OFF"], env=env, check=True,
                           stdout=subprocess.DEVNULL)
            cache = (root / "build/CMakeCache.txt").read_text()
        fingerprint = re.search(r"^MUZAITEN_TOOLCHAIN_CONFIGURED:INTERNAL=(.*)$", cache, re.M).group(1)
        self.assertEqual([module for module, version in versions.items() if version not in fingerprint], [])


if __name__ == "__main__":
    unittest.main()
