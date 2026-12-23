"""Report the local build identity from the installed CLIs without state or IPC."""
import hashlib
import os
import re
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import unittest

CMAKE, BUILD = sys.argv.pop(1), Path(sys.argv.pop(1)).resolve()
EXPECTED_VERSION = sys.argv.pop(1)


class CliVersionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.prefix_dir = tempfile.TemporaryDirectory(prefix="muzaiten-cli-prefix-")
        prefix = Path(cls.prefix_dir.name)
        # Local-only install rules into a private prefix: the binaries as packaged,
        # never an account's live prefix and never the build's install_manifest.txt.
        subprocess.run([CMAKE, "-DCMAKE_INSTALL_LOCAL_ONLY=1", f"-DCMAKE_INSTALL_PREFIX={prefix}",
                        "-P", str(BUILD / "cmake_install.cmake")], check=True, capture_output=True)
        (BUILD / "install_local_manifest.txt").unlink(missing_ok=True)
        cls.bin = prefix / "bin"
        cls.libexec = prefix / "libexec" / "muzaiten"
        expected_bins = ["muzaiten", "muzaiten-import"]
        assert sorted(path.name for path in cls.bin.iterdir()) == sorted(expected_bins)
        expected_helpers = [
            "libmuzaiten-audio-verify.so",
            "muzaiten-artwork-signer",
            "muzaiten-runtime",
            "muzaiten-umber",
        ]
        assert sorted(path.name for path in cls.libexec.iterdir()) == sorted(expected_helpers)
        runtime_link = cls.libexec / "muzaiten-runtime"
        assert runtime_link.is_symlink(), f"Expected symlink: {runtime_link}"
        assert os.readlink(runtime_link) == "../../bin/muzaiten", os.readlink(runtime_link)
        assert runtime_link.resolve() == (cls.bin / "muzaiten").resolve()

    @classmethod
    def tearDownClass(cls):
        cls.prefix_dir.cleanup()

    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-cli-version-")
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.runtime = self.root / "runtime"
        self.runtime.mkdir(mode=0o700)
        self.env = {k: v for k, v in os.environ.items()
                    if not k.startswith(("MUZAITEN_", "XDG_")) and k != "HOME"}
        self.env.update(HOME=str(self.root / "home"), XDG_RUNTIME_DIR=str(self.runtime),
                        MUZAITEN_STATE_ROOT=str(self.root / "state"), QT_QPA_PLATFORM="offscreen")
        # Clients of this isolated instance connect here (IpcSocket::serverPath).
        identity = str(self.root / "state" / "state").encode()
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(self.server.close)
        self.server.bind(str(self.runtime / f"muzaiten-{hashlib.sha1(identity).hexdigest()[:8]}.sock"))
        self.server.listen(4)
        self.server.setblocking(False)

    def run_binary(self, name, *args):
        path = self.bin / name if (self.bin / name).exists() else self.libexec / name
        return subprocess.run([str(path), *args], env=self.env, capture_output=True,
                              text=True, timeout=30)

    def accepted(self):
        count = 0
        while True:
            try:
                connection, _ = self.server.accept()
            except BlockingIOError:
                return count
            connection.close()
            count += 1

    def entries(self):
        return sorted(p.relative_to(self.root).as_posix() for p in self.root.rglob("*"))

    def test_installed_binaries_exclude_widget_dependencies(self):
        checks = (
            (self.bin / "muzaiten",
             r"(libQt[0-9]*|libavformat|libavcodec|libavutil|libchromaprint|libicudata)"),
            (self.libexec / "muzaiten-umber", r"(libQt|libvulkan)"),
            (self.libexec / "muzaiten-artwork-signer", r"libQt"),
            (self.libexec / "libmuzaiten-audio-verify.so", r"libQt"),
        )
        for path, forbidden in checks:
            info = subprocess.check_output(["readelf", "-d", path], text=True, env=self.env)
            libraries = re.findall(r"\(NEEDED\).*?\[(.*?)\]", info)
            self.assertTrue(libraries, path.name)
            self.assertFalse([lib for lib in libraries if re.match(forbidden, lib)], path.name)

        # Also assert the full transitive ldd closure of bin/muzaiten carries
        # no Qt, FFmpeg (libav*), Chromaprint, or ICU data libraries.
        ldd_out = subprocess.check_output(["ldd", str(self.bin / "muzaiten")], text=True, env=self.env)
        ldd_libs = [line.strip().split()[0] for line in ldd_out.splitlines() if line.strip()]
        self.assertTrue(ldd_libs, "muzaiten ldd")
        forbidden_transitive = r"(libQt|libavformat|libavcodec|libavutil|libchromaprint|libicudata)"
        self.assertFalse([lib for lib in ldd_libs if re.match(forbidden_transitive, lib)],
                         f"unexpected transitive dependencies in muzaiten: {ldd_libs}")

    def test_version_is_local_and_matches_application(self):
        before = self.entries()
        app = self.run_binary("muzaiten", "--version")
        self.assertEqual(app.returncode, 0, app.stderr)
        name, version = app.stdout.split()
        self.assertEqual((name, version), ("muzaiten", EXPECTED_VERSION))
        for arguments, label in ((("--version",), "muzaiten"),
                                 (("features", "--version"), "muzaiten features"),
                                 (("runtime", "--version"), "muzaiten-runtime")):
            with self.subTest(arguments=arguments):
                result = self.run_binary("muzaiten", *arguments)
                self.assertEqual((result.returncode, result.stdout, result.stderr),
                                 (0, f"{label} {version}\n", ""))
                self.assertEqual(self.accepted(), 0)
                self.assertEqual(self.entries(), before)
        runtime = self.run_binary("muzaiten-runtime", "--version")
        self.assertEqual((runtime.returncode, runtime.stdout, runtime.stderr),
                         (0, f"muzaiten-runtime {version}\n", ""))
        self.assertEqual(self.accepted(), 0)
        self.assertEqual(self.entries(), before)
        umber = self.run_binary("muzaiten-umber", "--version")
        self.assertEqual((umber.returncode, umber.stdout, umber.stderr),
                         (0, f"muzaiten-umber {version}\n", ""))
        self.assertEqual(self.accepted(), 0)
        self.assertEqual(self.entries(), before)

    def test_ordinary_commands_are_unchanged(self):
        result = self.run_binary("muzaiten", "--help")
        self.assertEqual(result.returncode, 0)
        self.assertIn("--version", result.stderr)
        self.assertEqual(self.run_binary("muzaiten").returncode, 0)
        result = self.run_binary("muzaiten", "features", "--help")
        self.assertEqual(result.returncode, 0)
        self.assertIn("muzaiten features --version", result.stderr)
        self.assertEqual(self.run_binary("muzaiten", "features").returncode, 2)
        result = self.run_binary("muzaiten", "features", "--versions")
        self.assertEqual((result.returncode, result.stderr),
                         (2, 'muzaiten features: unknown command "--versions"\n'))
        self.assertEqual(self.accepted(), 0)
        # Version is the only argument: anything else keeps the ordinary command path,
        # which is what reaches the instance socket (the listener is live).
        result = self.run_binary("muzaiten", "--version", "status")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(self.accepted(), 1)

    def test_numeric_arguments_reject_non_finite_values(self):
        for args in (
            ("rate", "nan"),
            ("rate", "inf"),
            ("rate", "raw", "nan"),
            ("volume", "nan"),
            ("volume", "inf"),
            ("seek", "nan"),
            ("seek", "inf"),
            ("seek", "+1:-30"),
            ("seek", "1:75"),
        ):
            with self.subTest(args=args):
                result = self.run_binary("muzaiten", *args)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(self.accepted(), 0)


if __name__ == "__main__":
    unittest.main()
