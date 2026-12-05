"""Exercise managed releases against a selected synthetic desktop and private OpenPGP keys."""
import base64
from contextlib import closing, contextmanager
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tarfile
import tempfile
import threading
from urllib.parse import urlsplit

channels = "--channels" in sys.argv
shipping = "--shipping" in sys.argv
sys.argv = [arg for arg in sys.argv if arg not in ("--channels", "--shipping")]
sys.path.insert(0, str(Path.cwd() / "tests"))
from check_desktop_control import LegacyCutover, build, ctl, desktop, quit_and_verify, tests
from check_extension_update import wait_for


class Publisher:
    def __init__(self, home):
        home.mkdir(mode=0o700)
        self.home = home
        (home / "run").mkdir(mode=0o700)
        self.gpg("--quick-generate-key", "Fixture <fixture@example.invalid>", "ed25519", "sign", "0")
        rows = self.gpg("--with-colons", "--list-keys").decode().splitlines()
        self.fp = next(row.split(":")[9] for row in rows if row.startswith("fpr:"))
        self.key = home / "certificate"
        self.key.write_bytes(self.gpg("--export", self.fp))

    def gpg(self, *args):
        return subprocess.check_output(
            ["/usr/bin/gpg", "--no-options", "--homedir", str(self.home), "--batch", "--yes",
             "--pinentry-mode", "loopback", "--passphrase", "", *args],
            env={"PATH": "/usr/bin:/bin", "HOME": str(self.home), "GNUPGHOME": str(self.home),
                 "XDG_RUNTIME_DIR": str(self.home / "run")},
            stderr=subprocess.PIPE)

    def sign(self, path):
        sig = Path(str(path) + ".sig")
        self.gpg("--local-user", self.fp, "--output", str(sig), "--detach-sign", str(path))
        return sig


@contextmanager
def server(assets):
    requests = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            requests.append((self.path, dict(self.headers)))
            path = urlsplit(self.path)
            target = assets / Path(path.path).name
            if path.query or not path.path.startswith("/owner/fixture/releases/latest/download/") or not target.is_file():
                self.send_error(404)
                return
            body = target.read_bytes()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Set-Cookie", "private=fixture")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as http:
        thread = threading.Thread(target=http.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{http.server_port}", requests
        finally:
            http.shutdown()
            thread.join()


def check(case, root):
    case.setUp()
    case.prepare("measure")
    selected = case.cutover("confirm")["selected"]
    (case.state / f"recovery-{selected}.json").write_text('{"decision":"declined"}')
    state = case.data / "generations" / selected / "bridge-runtime/state/state.sqlite"
    with closing(sqlite3.connect(state)) as db, db:
        db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/secret-backend','session-memory',1)")
    src, assets = root / "package", root / "assets"
    src.mkdir()
    assets.mkdir()
    helper = src / "helper"
    shutil.copyfile(tests / "fixtures/extension_secrets_fixture.py", helper)
    trace = root / "trace"
    signer = Publisher(root / "publisher")
    other = Publisher(root / "successor")
    ext = "example.release"

    def package(v, trust, pub=None, minimum="1", rotation=None, repository="owner/fixture"):
        manifest = dict(manifest_version=1, protocol_versions=[1], id=ext, name="Release fixture",
                        version=v, publisher="Fixture", executable="helper", release_repository=repository,
                        args=[ext, v, "--bootstrap-slot", "credential", "--trace", str(trace)],
                        capabilities=["connections", "actions"], optional_capabilities=["secrets"],
                        secret_slots=["credential"], actions=[dict(id="fixture", label="Fixture",
                        placement="extensions-menu", input="text")])
        for file in src.glob("*.extension.json"):
            file.unlink()
        (src / (ext + ".extension.json")).write_text(json.dumps(manifest))
        args = ["tools/extension-release", str(src), str(assets), "--minimum-muzaiten", minimum, "--trust", trust]
        if pub:
            args += ["--fingerprint", pub.fp, "--public-key", str(pub.key)]
        if rotation:
            args += ["--rotation-signature", str(rotation)]
        result = subprocess.check_output(args, text=True)
        target, meta = map(Path, result.splitlines()[:2])
        sig = pub.sign(meta) if pub else None
        return target, meta, sig

    def install(target, sig, *flags, problem=None):
        args = ["extensions", "install", str(target)]
        if sig:
            args += ["--signature", str(sig)]
        result = ctl(env, *args, *flags, success=problem is None)
        if problem:
            assert problem.lower() in result["error"].lower(), result
        return result

    def status():
        return ctl(env, "extensions", "status", ext)["extensions"][0]

    def connection():
        return next((c for c in status()["connections"] if c["connected"]), None)

    def events():
        return [json.loads(line) for line in trace.read_text().splitlines()] if trace.exists() else []

    def secret(tag):
        args = dict(op="use-secret", expect="first", tag=tag)
        ctl(env, "extensions", "invoke", ext, "fixture", json.dumps(args))
        wait_for(lambda: any(e.get("tag") == tag and e.get("matches") for e in events()))

    with server(assets) as (origin, requests):
        directory = root / "local"
        directory.mkdir()
        local_manifest = dict(manifest_version=1, protocol_versions=[1], id="example.local", version="1",
                              name="Local fixture", executable=str(helper), capabilities=["actions"],
                              actions=[dict(id="fixture", label="Fixture", placement="extensions-menu", input="text")])
        helper.chmod(0o700)
        (directory / "example.local.extension.json").write_text(json.dumps(local_manifest))
        env = dict(case.selected(), MUZAITEN_EXTENSIONS_PATH=str(directory), MUZAITEN_FIXTURE_RELEASE_ORIGIN=origin,
                   MUZAITEN_FIXTURE_INTERRUPT_VERSION="60")
        if channels or shipping:
            env.update(MUZAITEN_FIXTURE_CERTIFICATE=base64.b64encode(signer.key.read_bytes()).decode(),
                       MUZAITEN_FIXTURE_FINGERPRINT=signer.fp)
        with desktop(env, root / "desktop.log") as host:
            ctl(env, "startup", "--wait", "runtime_ready", "--timeout", "15000")
            assert ctl(env, "extensions", "status")["online_checks"] is False
            assert not requests
            target, meta, sig = package("1", "first-party", signer)
            if channels:
                install(target, sig)
                assert status()["trust"] == "first-party"
            else:
                install(target, sig, problem="not configured")

            ext = "example.http"
            target, meta, sig = package("1", "third-party", signer, repository=origin)
            install(target, sig, "--confirm-key", signer.fp, problem="Invalid GitHub release repository")
            assert not requests
            ext = "example.local"
            assert status()["source"] == "local"
            target, meta, sig = package("2", "third-party", signer)
            install(target, sig, "--confirm-key", signer.fp, problem="locally managed")
            ext = "example.unverified"
            target, meta, sig = package("1", "unsigned")
            install(target, None, problem="confirmed local install")
            assert install(target, None, "--confirm-unsigned")["trust"] == "Unverified"
            assert status()["source"] == "managed" and status()["trust"] == "Unverified"
            plain = subprocess.check_output([build / "muzaiten", "extensions", "status", ext], env=env, text=True)
            assert "Managed, Unverified" in plain, plain

            ext = "example.publisher"
            target, meta, sig = package("1", "third-party", signer)
            install(target, sig, problem=signer.fp)
            install(target, sig, "--confirm-key", signer.fp)
            assert status()["publisher_fingerprint"] == signer.fp
            target, meta, sig = package("2", "third-party", signer)
            archive, metadata, signature = target.read_bytes(), meta.read_bytes(), sig.read_bytes()
            sig.write_bytes(b"invalid fixture signature")
            install(target, sig, problem="signature")
            sig.write_bytes(signature)
            with target.open("ab") as oversized:
                oversized.truncate((64 << 20) + 1)
            install(target, sig, problem="size limit")
            target.write_bytes(archive + b"fixture")
            install(target, sig, problem="Archive SHA-256")
            target.write_bytes(archive)
            obj = json.loads(metadata)
            obj["files"]["helper"] = "0" * 64
            meta.write_text(json.dumps(obj))
            signer.sign(meta)
            install(target, sig, problem="File SHA-256")

            def reject_entry(info, reason):
                data = info.tobuf(format=tarfile.USTAR_FORMAT) + bytes(1024)
                obj = json.loads(metadata)
                obj["sha256"] = hashlib.sha256(data).hexdigest()
                meta.write_text(json.dumps(obj))
                signer.sign(meta)
                target.write_bytes(data)
                install(target, sig, problem=reason)

            for name in ("../fixture", "/fixture"):
                reject_entry(tarfile.TarInfo(name), "unsafe archive path")
            link = tarfile.TarInfo("helper")
            for kind in (tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.CHRTYPE):
                link.type, link.linkname = kind, "../fixture"
                reject_entry(link, "regular archive files")
            large = tarfile.TarInfo("helper")
            large.size = (32 << 20) + 1
            reject_entry(large, "entry exceeds")
            assert status()["version"] == "1"

            target.write_bytes(archive)
            meta.write_bytes(metadata)
            sig.write_bytes(signature)
            install(target, sig)
            assert status()["version"] == "2"
            target, meta, sig = package("1", "third-party", signer)
            install(target, sig, problem="downgrade")
            target, meta, sig = package("3", "third-party", other)
            install(target, sig, "--confirm-key", other.fp, problem="without a signature")
            if channels:
                target, meta, sig = package("60", "third-party", signer)
                install(target, sig, problem="did not finish")
                assert status()["version"] == "2"
                ctl(env, "extensions", "enable", ext, "--grant", "secrets")
                ctl(env, "extensions", "connect", ext)
                first = wait_for(connection)
                wait_for(lambda: any(e["event"] == "secrets.get" for e in events()))
                ctl(env, "extensions", "invoke", ext, "fixture", json.dumps(dict(op="put", slot="credential", expect="first")))
                wait_for(lambda: any(e["event"] == "session-stored" for e in events()))
                secret("after-interruption")

                target, meta, sig = package("3", "third-party", signer)
                ctl(env, "extensions", "online-checks", "on")
                wait_for(lambda: status()["remote_version"] == "3")
                assert status()["version"] == "2" and connection()["generation"] == first["generation"]
                def checked():
                    result = subprocess.run([str(build / "muzaiten"), "--json", "extensions", "check-updates", ext],
                                            env=env, text=True, capture_output=True)
                    if result.returncode:
                        assert "busy" in result.stdout, result
                        return False
                    return True
                wait_for(checked)
                ctl(env, "extensions", "install-update", ext)
                updated = wait_for(lambda: (c if (c := connection()) and c["generation"] > first["generation"] else None))
                assert updated["connection"] == first["connection"]
                secret("remote")
                assert not any("example.unverified" in path for path, _ in requests)
                refused = ctl(env, "extensions", "check-updates", "example.unverified", success=False)
                assert "signed update channel" in refused["error"]
                assert all(set(map(str.lower, headers)) <= {"host", "accept-encoding", "user-agent", "connection"}
                           and "?" not in path for path, headers in requests), requests
                target, meta, sig = package("4", "third-party", other, rotation=signer.sign(other.key))
                rejected = ctl(env, "extensions", "check-updates", ext, success=False)
                assert "WARNING" in rejected["error"]
                install(target, sig, "--confirm-key", other.fp)
                assert status()["publisher_fingerprint"] == other.fp
                package("5", "third-party", other, minimum="9999")
                ctl(env, "extensions", "check-updates", ext)
                assert status()["release_hold"] == "Update Muzaiten to ≥ 9999 first"
                plain = subprocess.check_output([build / "muzaiten", "extensions", "status", ext], env=env, text=True)
                assert "Update available: 5" in plain and "Update Muzaiten to ≥ 9999 first" in plain, plain
                blocked = ctl(env, "extensions", "install-update", ext, success=False)
                assert "Update Muzaiten to ≥ 9999 first" in blocked["error"]
                assert status()["version"] == "4"
            quit_and_verify(env, host)
        before_restart = len(requests)
        with desktop(env, root / "restart.log") as host:
            ctl(env, "startup", "--wait", "runtime_ready", "--timeout", "15000")
            assert status()["publisher_fingerprint"] == (other.fp if channels else signer.fp)
            assert status()["version"] == ("4" if channels else "2")
            record_path = case.data / "managed-extensions" / ext / "active.json"
            record = json.loads(record_path.read_bytes())
            previous = record_path.parent / record["previous"]
            assert (previous / "helper").is_file()
            assert hashlib.sha256((previous / ".release/metadata.json").read_bytes()).hexdigest() == record["previous_digest"]
            assert record["highest"] == ("5" if channels else "2")
            if channels:
                wait_for(lambda: len(requests) > before_restart)
                ctl(env, "extensions", "online-checks", "off")
                target, meta, sig = package("4", "third-party", other)
                install(target, sig, problem="downgrade")
            quit_and_verify(env, host)


if __name__ == "__main__":
    case = LegacyCutover()
    try:
        with tempfile.TemporaryDirectory() as private:
            check(case, Path(private))
    finally:
        case.doCleanups()
