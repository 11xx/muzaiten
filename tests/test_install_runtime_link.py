"""The installed runtime link sits beside the helpers and leads to the launcher."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CMAKE = sys.argv.pop(1) if len(sys.argv) > 1 else "cmake"


class InstallRuntimeLinkTest(unittest.TestCase):
    def install(self, root, *options):
        """Install stand-ins for the launcher and a helper and add the project's link."""
        source = root / "source"
        source.mkdir()
        (source / "muzaiten").write_text("launcher\n")
        (source / "helper").write_text("helper\n")
        (source / "CMakeLists.txt").write_text(
            "cmake_minimum_required(VERSION 4.0)\nproject(runtime_link NONE)\ninclude(GNUInstallDirs)\n"
            f'include("{ROOT}/cmake/RuntimeLink.cmake")\n'
            'install(PROGRAMS muzaiten DESTINATION "${CMAKE_INSTALL_BINDIR}")\n'
            'install(PROGRAMS helper DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}/muzaiten")\n'
            "muzaiten_install_runtime_link()\n")
        env = dict(os.environ, DESTDIR=str(root / "stage"))
        for step in ([CMAKE, "-S", source, "-B", root / "build", "-DCMAKE_INSTALL_PREFIX=/usr", *options],
                     [CMAKE, "--install", root / "build"]):
            result = subprocess.run(step, env=env, text=True, capture_output=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return root / "stage", (root / "build/install_manifest.txt").read_text().split()

    def check(self, *options, helpers, launcher="/usr/bin/muzaiten"):
        with tempfile.TemporaryDirectory(prefix="muzaiten-runtime-link-") as scratch:
            stage, manifest = self.install(Path(scratch), *options)
            link = stage / helpers[1:] / "muzaiten-runtime"
            self.assertTrue((link.parent / "helper").exists())
            self.assertTrue(link.is_symlink(), f"no link in {helpers}")
            self.assertFalse(os.readlink(link).startswith("/"))
            self.assertEqual(link.resolve(), (stage / launcher[1:]).resolve())
            self.assertIn(f"{helpers}/muzaiten-runtime", manifest)

    def test_default_directories(self):
        self.check(helpers="/usr/libexec/muzaiten")

    def test_relative_directory(self):
        self.check("-DCMAKE_INSTALL_LIBEXECDIR=lib", helpers="/usr/lib/muzaiten")

    def test_absolute_directories(self):
        self.check("-DCMAKE_INSTALL_LIBEXECDIR=/opt/player/libexec", helpers="/opt/player/libexec/muzaiten")
        self.check("-DCMAKE_INSTALL_BINDIR=/opt/player/bin", helpers="/usr/libexec/muzaiten",
                   launcher="/opt/player/bin/muzaiten")


if __name__ == "__main__":
    unittest.main()
