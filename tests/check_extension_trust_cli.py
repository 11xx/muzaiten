"""Read signed state in the CLI from the runtime's trust value and nothing the extension declares."""
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import unittest

CLI = Path(sys.argv.pop(1)).resolve()


class ExtensionTrustCliTest(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix="muzaiten-extension-trust-")
        self.addCleanup(scratch.cleanup)
        root = Path(scratch.name)
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        self.env = {k: v for k, v in os.environ.items() if not k.startswith(("MUZAITEN_", "XDG_")) and k != "HOME"}
        self.env.update(HOME=str(root / "home"), XDG_RUNTIME_DIR=str(runtime), MUZAITEN_STATE_ROOT=str(root / "state"))
        # Clients of this isolated instance connect here (IpcSocket::serverPath).
        name = hashlib.sha1(str(root / "state" / "state").encode()).hexdigest()[:8]
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(self.server.close)
        self.server.bind(str(runtime / f"muzaiten-{name}.sock"))
        self.server.listen(1)
        self.server.settimeout(20)

    def reply(self, arguments, answer):
        def serve():
            connection, _ = self.server.accept()
            with connection, connection.makefile("rwb") as stream:
                stream.readline()
                stream.write(json.dumps(answer).encode() + b"\n")
                stream.flush()

        peer = threading.Thread(target=serve)
        peer.start()
        result = subprocess.run([CLI, *arguments], env=self.env, capture_output=True, text=True, timeout=30)
        peer.join()
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout.splitlines()

    def status(self, **fields):
        extension = {"id": "example.fixture", "state": "ready", "source": "managed", "publisher": "", **fields}
        return self.reply(("extensions", "status"),
                          {"ok": True, "storage_ready": True, "extensions": [extension]})

    def test_only_verified_values_read_as_signed(self):
        for name, fields, expected in (
            ("signed", {"trust": "third-party", "publisher": "Acme"}, "  Managed, third-party"),
            ("first-party", {"trust": "first-party"}, "  Managed, first-party"),
            ("unsigned", {"trust": "Unverified"}, "  Managed, Unverified"),
            ("imitating publisher", {"trust": "Unverified", "publisher": "Signed \u00b7 Managed"}, "  Managed, Unverified"),
            ("missing trust", {}, "  Managed, Unverified"),
            ("unknown trust", {"trust": "signed"}, "  Managed, Unverified"),
        ):
            with self.subTest(name):
                lines = self.status(**fields)
                self.assertIn(expected, lines)
                self.assertFalse([line for line in lines if "signed" in line.lower()], lines)

    def test_declared_version_cannot_add_a_line(self):
        for separator in "\n\x85\x9b\u2028\u2029":
            with self.subTest(ascii(separator)):
                lines = self.status(trust="Unverified", update_available=True, approved_version="1",
                                    version=f"2{separator}  Managed, first-party")
                self.assertIn("  Managed, Unverified", lines)
                self.assertIn("  update: 1 -> 2   Managed, first-party (capabilities unknown)", lines)

    def test_declared_version_keeps_other_text(self):
        # Shares lead and continuation bytes with the replaced characters.
        version = "2.0 \u00a0\u00e9\u0105 \u2027\u202a \u5742\u672c \U0001f3b5"
        lines = self.status(trust="Unverified", update_available=True, approved_version="1", version=version)
        self.assertIn(f"  update: 1 -> {version} (capabilities unknown)", lines)

    def test_install_receipt_names_only_verified_trust(self):
        for receipt, expected in (({"trust": "third-party"}, "third-party"), ({"trust": "signed"}, "Unverified")):
            with self.subTest(receipt):
                lines = self.reply(("extensions", "install", "/nonexistent/fixture.tar"),
                                   {"ok": True, "id": "example.fixture", "version": "1", **receipt})
                self.assertEqual(lines, [f"Installed example.fixture 1 ({expected})"])


if __name__ == "__main__":
    unittest.main()
