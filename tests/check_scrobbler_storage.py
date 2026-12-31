"""Scrobbler sign-ins against a disposable Secret Service, vault and server.

Usage: check_scrobbler_storage.py <muzaiten-runtime>

The runtime, keyring daemon and HTTP server live on a private bus and in a
private directory. Every credential is synthetic.
"""

from __future__ import annotations

from contextlib import closing, contextmanager
import http.server
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_umber_ipc import UnixJsonClient, isolated_env, wait_for_runtime_ready  # noqa: E402

SERVICE = "org.freedesktop.secrets"
DEFAULT = "/org/freedesktop/secrets/aliases/default"
PASSPHRASE = "synthetic-vault-passphrase"
FIRST = "synthetic-scrobble-first"
SECOND = "synthetic-scrobble-second"
LASTFM_SESSION = "synthetic-lastfm-session-key"
LASTFM_SECRET = "synthetic-lastfm-api-secret"
SECRETS = (PASSPHRASE, FIRST, SECOND, LASTFM_SESSION, LASTFM_SECRET)


def gdbus(dest: str, path: str, method: str, *args: str) -> str:
    return subprocess.run(["gdbus", "call", "--session", "--dest", dest, "--object-path", path, "--method", method, *args],
                          capture_output=True, text=True, timeout=5, check=True).stdout


def keyring_items() -> int:
    listed = gdbus(SERVICE, DEFAULT, "org.freedesktop.DBus.Properties.Get", "org.freedesktop.Secret.Collection", "Items")
    return listed.count("/org/freedesktop/secrets/collection/")


@contextmanager
def keyring(env: dict[str, str]):
    """An unlocked gnome-keyring that owns the Secret Service name on this bus."""
    daemon = subprocess.Popen(
        ["gnome-keyring-daemon", "--foreground", "--unlock", "--components=secrets",
         "--control-directory", env["XDG_RUNTIME_DIR"] + "/keyring"],
        env=env, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        daemon.stdin.write(b"synthetic-disposable-collection\n")
        daemon.stdin.close()
        deadline = time.monotonic() + 5
        while "true" not in gdbus("org.freedesktop.DBus", "/org/freedesktop/DBus",
                                  "org.freedesktop.DBus.NameHasOwner", SERVICE):
            assert daemon.poll() is None and time.monotonic() < deadline, "the disposable Secret Service did not start"
            time.sleep(0.02)
        yield
    finally:
        daemon.terminate()
        daemon.wait(timeout=5)


class Handler(http.server.BaseHTTPRequestHandler):
    tokens: list[str] = []

    def log_message(self, *_args) -> None:
        pass

    def do_GET(self) -> None:
        self.tokens.append(self.headers.get("Authorization", "").removeprefix("Token "))
        body = b'{"valid":true,"user_name":"listener"}'
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Player:
    """A running player whose every reply and event is checked for secrets."""

    def __init__(self, binary: str, root: Path) -> None:
        self.env, self.state, self.socket = isolated_env(root)
        self.env["DBUS_SESSION_BUS_ADDRESS"] = os.environ["DBUS_SESSION_BUS_ADDRESS"]
        self.env["MUZAITEN_LOG"] = "*=true"
        self.log = root / "runtime.log"
        self.log_file = self.log.open("ab")
        self.process = subprocess.Popen([binary, "--verbose"], env=self.env, stdout=self.log_file, stderr=self.log_file)
        try:
            wait_for_runtime_ready(self.socket, self.process, timeout=15.0)
        except RuntimeError:
            print(self.log.read_text()[-2000:])
            raise
        self.client = UnixJsonClient(str(self.socket))
        assert self.call("hello", client_id="storage", actor_id="storage", access_tier="admin")["ok"]
        assert self.call("subscribe", domains=["scrobble", "extensions", "notices"])["ok"]

    def call(self, command: str, **args) -> dict:
        reply = self.client.request({"command": command, "args": args}, timeout=15.0)
        seen = json.dumps([reply, self.client.events])
        assert not any(secret in seen for secret in SECRETS), f"{command} exposed a secret"
        return reply

    def ok(self, command: str, **args) -> dict:
        reply = self.call(command, **args)
        assert reply["ok"], (command, reply)
        return reply

    def refused(self, command: str, **args) -> dict:
        reply = self.call(command, **args)
        assert not reply["ok"] and reply["error"], (command, reply)
        return reply

    def row(self, ident: str) -> dict:
        return next(row for row in self.ok("scrobblers-status")["destinations"] if row["id"] == ident)

    def vault(self, unlocked: bool, create: bool = False) -> None:
        if unlocked:
            self.ok("extension-vault-open", create=create, passphrase=PASSPHRASE)
        else:
            self.ok("extension-vault-lock")
        deadline = time.monotonic() + 10
        while self.ok("extension-vault-status")["vault_unlocked"] != unlocked:
            assert time.monotonic() < deadline, "the vault did not change state"
            time.sleep(0.05)

    def works(self, ident: str, token: str) -> None:
        Handler.tokens.clear()
        reply = self.ok("scrobbler-test", id=ident)
        assert reply["passed"] and Handler.tokens == [token], (reply, len(Handler.tokens))

    def stop(self) -> None:
        self.client.close()
        self.process.terminate()
        self.process.wait(timeout=20)
        self.log_file.close()


def run_inside(script: str, binary: str, wrapper=lambda root: []) -> int:
    """Rerun a check with --inside on its own bus and in its own directory."""
    with tempfile.TemporaryDirectory(prefix="muzaiten-scrobbler-") as directory:
        env = isolated_env(Path(directory))[0]
        # A fresh bus and environment keep the desktop session's keyring out of reach.
        env = {key: env[key] for key in ("HOME", "XDG_RUNTIME_DIR", "XDG_DATA_HOME", "XDG_STATE_HOME",
                                         "XDG_CACHE_HOME", "XDG_CONFIG_HOME")} | {"PATH": "/usr/bin:/bin", "LANG": "C.UTF-8"}
        return subprocess.run([*wrapper(Path(directory)), "dbus-run-session", "--", sys.executable, "-B", script,
                               "--inside", os.path.abspath(binary), directory], env=env, timeout=150).returncode


def check(binary: str, root: Path) -> None:
    server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    player = Player(binary, root)
    ident = player.ok("scrobbler-add", kind="custom", name="Home", endpoint=f"http://127.0.0.1:{server.server_port}",
                      token=FIRST, backend="keyring")["id"]
    move = {"id": ident, "action": "move", "backend": "passphrase"}
    assert player.row(ident)["storage_backend"] == "keyring" and keyring_items() == 1
    player.works(ident, FIRST)

    # A locked vault refuses the new token and the move. The old sign-in stays.
    saved = player.refused("scrobbler-credentials-set", id=ident, token=SECOND, backend="passphrase")
    assert saved["error"] == "Not saved in Passphrase vault. Credential storage is locked.", saved
    moved = player.refused("scrobbler-credential-action", **move)
    assert moved["error"] == "Not moved to Passphrase vault. Credential storage is locked.", moved
    assert player.row(ident)["storage_backend"] == "keyring" and not player.row(ident)["storage_leftover"]
    player.works(ident, FIRST)

    # A new token goes to the chosen storage and leaves nothing in the old one.
    player.vault(unlocked=True, create=True)
    saved = player.ok("scrobbler-credentials-set", id=ident, token=SECOND, backend="passphrase")
    assert saved["storage_backend"] == "passphrase" and saved["token_set"], saved
    assert player.row(ident)["storage_backend"] == "passphrase" and keyring_items() == 0
    player.works(ident, SECOND)
    assert player.ok("extension-vault-status")["backend"] == "keyring", "the shared default changed"

    # A move that cannot delete the old copy says so, and a repeat finishes it.
    vault_dir = next(player.state.rglob("extension-credentials"))
    back = {**move, "backend": "keyring"}
    vault_dir.chmod(0o500)
    for _ in range(2):
        half = player.refused("scrobbler-credential-action", **back)
        assert half["code"] == "credential-cleanup-incomplete" and half["storage_backend"] == "keyring", half
        assert half["storage_leftover"] == "passphrase" == player.row(ident)["storage_leftover"], half
    player.works(ident, SECOND)
    vault_dir.chmod(0o700)
    player.ok("scrobbler-credential-action", **back)
    assert player.row(ident)["storage_backend"] == "keyring" and not player.row(ident)["storage_leftover"]
    player.works(ident, SECOND)

    # Moving without a new token empties the keyring.
    moved = player.ok("scrobbler-credential-action", **move)
    assert moved["storage_backend"] == "passphrase" and keyring_items() == 0, moved
    player.works(ident, SECOND)

    # Without a named storage a refused write stays an error for a saved sign-in.
    player.vault(unlocked=False)
    player.refused("scrobbler-credentials-set", id=ident, token=FIRST)
    assert player.row(ident)["storage_backend"] == "passphrase"
    player.vault(unlocked=True)
    player.works(ident, SECOND)

    # A first sign-in may fall back, and the reply names the storage in use.
    gdbus(SERVICE, "/org/freedesktop/secrets", "org.freedesktop.Secret.Service.Lock", f"['{DEFAULT}']")
    player.vault(unlocked=False)
    other = player.ok("scrobbler-add", kind="custom", name="Other", endpoint=f"http://127.0.0.1:{server.server_port}/b",
                      token=FIRST)
    assert other["storage_backend"] == "memory" == player.row(other["id"])["storage_backend"], other

    # Last.fm keeps its API secret in the settings and shares the sign-in path.
    player.ok("scrobbler-credentials-set", id="lastfm", api_key="synthetic-key", api_secret=LASTFM_SECRET)
    refused = player.refused("scrobbler-lastfm-auth-begin", backend="passphrase")
    assert refused["code"] == "auth-failed", refused
    player.stop()
    library = next(player.state.rglob("library.sqlite"))
    with closing(sqlite3.connect(library)) as db, db:
        db.execute("INSERT OR REPLACE INTO app_settings(key, value, updated_at) VALUES('lastfm.sessionKey', ?, '')",
                   (LASTFM_SESSION,))
    player = Player(binary, root)
    lastfm = {**move, "id": "lastfm"}
    assert player.row("lastfm")["storage_backend"] == "legacy"
    player.refused("scrobbler-credential-action", **lastfm)
    assert player.row("lastfm")["storage_backend"] == "legacy"
    player.vault(unlocked=True)
    player.ok("scrobbler-credential-action", **lastfm)
    assert player.row("lastfm")["storage_backend"] == "passphrase"
    player.works(ident, SECOND)
    player.stop()
    with closing(sqlite3.connect(library)) as db:
        assert not db.execute("SELECT 1 FROM app_settings WHERE key='lastfm.sessionKey'").fetchone()
        assert not db.execute("SELECT 1 FROM scrobbler_session_retired").fetchone()

    # Settings hold the Last.fm API secret. No other file holds any secret, the
    # complete player log included.
    for path in root.rglob("*"):
        if path.is_file() and not path.name.startswith("library.sqlite"):
            data = path.read_bytes()
            assert not any(secret.encode() in data for secret in SECRETS), f"a secret is in {path.relative_to(root)}"
    print("scrobbler storage: PASS")


def main() -> int:
    if sys.argv[1] == "--inside":
        root = Path(sys.argv[3])
        assert os.environ["DBUS_SESSION_BUS_ADDRESS"].startswith("unix:") and os.environ["HOME"].startswith(str(root))
        with keyring(dict(os.environ)):
            check(sys.argv[2], root)
        return 0
    if not shutil.which("gnome-keyring-daemon"):
        print("gnome-keyring-daemon is required for the disposable keyring")
        return 77
    return run_inside(__file__, sys.argv[1])


if __name__ == "__main__":
    sys.exit(main())
