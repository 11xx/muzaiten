"""Scrobbler addresses: consent for plain http, and redirects that keep the token.

Usage: check_scrobbler_addresses.py <muzaiten-runtime>

Every server listens on this computer. 0.0.0.0 reaches it by an address that is
not a loopback address, which stands in for a server on the network.
"""

from __future__ import annotations

from contextlib import closing
import http.server
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import ssl
import subprocess
import sys
import threading

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_scrobbler_storage import FIRST, Player, run_inside  # noqa: E402

BUNDLE = os.path.realpath("/etc/ssl/certs/ca-certificates.crt")
REFUSED = "unencrypted-confirmation-required"


class Server(http.server.ThreadingHTTPServer):
    """Accepts any token, or redirects to `target` when it is set."""

    def __init__(self, host: str = "127.0.0.1", certificate: Path | None = None) -> None:
        self.address_family = socket.AF_INET6 if ":" in host else socket.AF_INET
        super().__init__((host, 0), Handler)
        self.target = ""
        self.requests: list[tuple[str, str]] = []
        if certificate:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(certificate)
            self.socket = context.wrap_socket(self.socket, server_side=True)
        threading.Thread(target=self.serve_forever, daemon=True).start()


class Handler(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_args) -> None:
        pass

    def do_GET(self) -> None:
        self.server.requests.append((self.path, self.headers.get("Authorization", "")))
        body = b'{"valid":true,"user_name":"listener"}'
        redirect = self.server.target and not self.path.startswith("/landed")
        self.send_response(307 if redirect else 200)
        if redirect:
            self.send_header("Location", self.server.target)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def check(binary: str, root: Path) -> None:
    server = Server()
    port = server.server_port
    player = Player(binary, root)

    def add(endpoint: str, **extra) -> dict:
        return player.call("scrobbler-add", kind="custom", name="Server", endpoint=endpoint, token=FIRST,
                           backend="memory", **extra)

    def rows() -> list[dict]:
        return player.ok("scrobblers-status")["destinations"]

    def works(ident: str, to: Server = server) -> None:
        to.requests.clear()
        assert player.ok("scrobbler-test", id=ident)["passed"]
        assert [token for _path, token in to.requests] == ["Token " + FIRST]

    # This computer needs no consent, by IPv4, IPv6 or name.
    six = Server("::1")
    home = add(f"http://127.0.0.1:{port}")["id"]
    for ident, to in ((home, server), (add(f"http://localhost:{port}")["id"], server),
                      (add(f"http://[::1]:{six.server_port}")["id"], six)):
        assert not player.row(ident)["unencrypted"]
        works(ident, to)

    # Nor does https, whatever the address.
    assert not player.row(add("https://203.0.113.7")["id"])["unencrypted"]

    # Any other http address is refused before anything is stored.
    before = rows()
    for address in ("http://192.168.1.10:4110", "http://203.0.113.7", "http://koito.lan", "http://[fd00::10]",
                    "http://localhost.example.com", "http://127.0.0.1.example.com", "http://127.1",
                    "http://0177.0.0.1", "http://[::ffff:127.0.0.1]", f"http://0.0.0.0:{port}"):
        for reply in (add(address), add(address, allow_unencrypted=False),
                      player.call("scrobbler-credentials-set", id=home, endpoint=address, name="Renamed", username="new",
                                  token="synthetic-other")):
            assert not reply["ok"] and reply["code"] == REFUSED, (address, reply)
            assert reply["endpoint"] == address + "/1" and reply["endpoint"] in reply["error"], reply
            assert "not encrypted" in reply["error"] and "allow_unencrypted" in reply["error"], reply
    assert rows() == before
    works(home)
    # User info never gets as far as the question.
    assert add(f"http://127.0.0.1:{port}@203.0.113.7", allow_unencrypted=True)["code"] == "invalid-request"

    # Consent adds the server, which stays marked and usable.
    network = add(f"http://0.0.0.0:{port}", allow_unencrypted=True)
    assert network["ok"] and network["destination"]["unencrypted"], network
    assert player.row(network["id"])["unencrypted"]
    works(network["id"])

    # A change asks again. Other edits, and the same address, do not.
    player.ok("scrobbler-credentials-set", id=network["id"], name="Attic", endpoint=f"http://0.0.0.0:{port}/1")
    changed = player.refused("scrobbler-credentials-set", id=network["id"], endpoint="http://192.168.1.10")
    assert changed["code"] == REFUSED and changed["id"] == network["id"], changed
    assert player.row(network["id"])["endpoint"] == f"http://0.0.0.0:{port}/1"
    player.ok("scrobbler-credentials-set", id=network["id"], endpoint="http://192.168.1.10", allow_unencrypted=True)
    assert player.row(network["id"])["unencrypted"]
    player.ok("scrobbler-credentials-set", id=network["id"], endpoint=f"http://127.0.0.1:{port}")
    assert not player.row(network["id"])["unencrypted"]

    # A redirect inside the same server works. No other origin sees a request.
    secure = Server(certificate=root / "server.pem")
    secure_root = f"https://127.0.0.1:{secure.server_port}"
    safe = add(secure_root)["id"]
    works(safe, secure)
    other, other_secure = Server(), Server(certificate=root / "server.pem")
    for ident, origin, base in ((home, server, f"http://127.0.0.1:{port}"), (safe, secure, secure_root)):
        origin.requests.clear()
        origin.target = base + "/landed"
        assert player.ok("scrobbler-test", id=ident)["passed"]
        assert origin.requests == [("/1/validate-token", "Token " + FIRST), ("/landed", "Token " + FIRST)]
        origin.requests.clear()
        for target in (f"http://127.0.0.1:{other.server_port}/landed", f"http://localhost:{other.server_port}/landed",
                       f"https://127.0.0.1:{other_secure.server_port}/landed",
                       f"https://localhost:{secure.server_port}/landed", f"//localhost:{port}/landed"):
            origin.target = target
            reply = player.call("scrobbler-test", id=ident)
            assert not reply.get("passed"), (base, target, reply)
        assert [path for path, _token in origin.requests] == ["/1/validate-token"] * 5, origin.requests
        origin.target = ""
    assert not other.requests and not other_secure.requests

    # An address that is already stored keeps working and shows the mark.
    player.stop()
    library = next(player.state.rglob("library.sqlite"))
    with closing(sqlite3.connect(library)) as db, db:
        changed = db.execute("UPDATE app_settings SET value = replace(value, ?, ?) WHERE instr(value, ?)",
                             (f"127.0.0.1:{port}", f"0.0.0.0:{port}", f"127.0.0.1:{port}")).rowcount
    assert changed == 1
    player = Player(binary, root)
    assert player.row(home)["unencrypted"] and player.row(home)["endpoint"] == f"http://0.0.0.0:{port}/1"
    player.ok("scrobbler-credentials-set", id=home, token=FIRST, backend="memory", name="Renamed")
    works(home)
    player.stop()
    print("scrobbler addresses: PASS")


def trust(root: Path) -> list[str]:
    """Replaces the certificate bundle with a synthetic one, for the child only."""
    pem = root / "server.pem"
    subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-keyout", pem, "-out", root / "cert.pem"],
                   check=True, capture_output=True, timeout=30)
    with pem.open("a") as file:
        file.write((root / "cert.pem").read_text())
    return ["bwrap", "--dev-bind", "/", "/", "--ro-bind", str(root / "cert.pem"), BUNDLE]


def main() -> int:
    if sys.argv[1] == "--inside":
        root = Path(sys.argv[3])
        assert os.environ["DBUS_SESSION_BUS_ADDRESS"].startswith("unix:") and os.environ["HOME"].startswith(str(root))
        check(sys.argv[2], root)
        return 0
    if not shutil.which("openssl") or not shutil.which("bwrap") or not os.path.isfile(BUNDLE):
        print("openssl, bwrap and a system certificate bundle are required for the https server")
        return 77
    return run_inside(__file__, sys.argv[1], trust)


if __name__ == "__main__":
    sys.exit(main())
