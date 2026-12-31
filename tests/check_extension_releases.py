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
import time
from urllib.parse import urlsplit

automatic = "--automatic" in sys.argv
slow_download = "--slow-download" in sys.argv
channels = automatic or slow_download or "--channels" in sys.argv
shipping = "--shipping" in sys.argv
sys.argv = [arg for arg in sys.argv if arg not in ("--channels", "--shipping", "--automatic", "--slow-download")]
sys.path.insert(0, str(Path.cwd() / "tests"))
from check_desktop_control import (
    LegacyCutover,
    build,
    ctl,
    desktop,
    quit_and_verify,
    tests,
    wait_runtime_ready,
)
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
    self_check = {"mode": "ok", "reason": "ok"}
    self_check_requests = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            path = urlsplit(self.path)
            if path.path == "/self-check":
                self_check_requests.append((self.path, dict(self.headers)))
                if self_check["mode"] == "offline":
                    self.send_error(503)
                    return
                payload = json.dumps({
                    "status": "failed" if self_check["mode"] == "fail" else "ok",
                    "reason": self_check["reason"],
                    "player_revision": "fixture01",
                }).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)
                return
            requests.append((self.path, dict(self.headers)))
            target = assets / Path(path.path).name
            if path.query or not path.path.startswith("/owner/fixture/releases/latest/download/") or not target.is_file():
                self.send_error(404)
                return
            body = target.read_bytes()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Set-Cookie", "private=fixture")
            self.end_headers()
            if slow_download and target.suffix == ".tar":
                # Steady progress that stays well inside the read timeout but needs more than a minute overall.
                step = len(body) // 65 + 1
                for start in range(0, len(body), step):
                    try:
                        self.wfile.write(body[start:start + step])
                    except ConnectionError:
                        return
                    time.sleep(1)
                return
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as http:
        thread = threading.Thread(target=http.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{http.server_port}", requests, self_check, self_check_requests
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
    (src / "solver.js").write_text("export const solver = true;\n")
    trace = root / "trace"
    adopt_trace = root / "adopt-trace"
    signer = Publisher(root / "publisher")
    other = Publisher(root / "successor")
    ext = "example.release"

    def package(v, trust, pub=None, minimum="1", rotation=None, repository="owner/fixture", extra=(),
                protocol=1, bad_hello=False, hold_hello=False, activation_check=None,
                include_media=None, trace_file=None, ext_id=None, publisher="Fixture"):
        target_id = ext_id or ext
        use_media = automatic if include_media is None else include_media
        target_trace = trace_file or trace
        manifest = dict(manifest_version=1, protocol_versions=[protocol], id=target_id, name="Release fixture",
                        version=v, publisher=publisher, trust="first-party", executable="helper", release_repository=repository,
                        args=[target_id, v, "--bootstrap-slot", "credential", "--trace", str(target_trace)],
                        capabilities=["connections", "actions"], optional_capabilities=["secrets"],
                        secret_slots=["credential"], actions=[dict(id="fixture", label="Fixture",
                        placement="extensions-menu", input="text")])
        if use_media:
            manifest["args"] += ["--audio-seconds", "30"]
            manifest["capabilities"].append("media.resolve")
        if hold_hello:
            manifest["args"].append("--hold-hello")
        if bad_hello:
            manifest["optional_capabilities"] = []
            del manifest["secret_slots"]
            manifest["args"][1] = "wrong-version"
        if activation_check is not None:
            manifest["optional_features"] = ["activation-check"]
            manifest["activation_check"] = activation_check
        manifest["optional_capabilities"].extend(extra)
        for file in src.glob("*.extension.json"):
            file.unlink()
        (src / (target_id + ".extension.json")).write_text(json.dumps(manifest))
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

    def status_for(identifier):
        return ctl(env, "extensions", "status", identifier)["extensions"][0]

    def status():
        return status_for(ext)

    def connection_for(identifier):
        return next((c for c in status_for(identifier)["connections"] if c["connected"]), None)

    def connection():
        return connection_for(ext)

    def events_for(path):
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []

    def events():
        return events_for(trace)

    def secret_for(identifier, path, tag):
        args = dict(op="use-secret", expect="first", tag=tag)
        ctl(env, "extensions", "invoke", identifier, "fixture", json.dumps(args))
        wait_for(lambda: any(e.get("tag") == tag and e.get("matches") for e in events_for(path)))

    def secret(tag):
        secret_for(ext, trace, tag)

    def checked():
        result = subprocess.run([str(build / "muzaiten"), "--json", "extensions", "check-updates", ext],
                                env=env, text=True, capture_output=True)
        if result.returncode:
            assert "busy" in result.stdout, result
            return False
        return True

    def check_automatic(host):
        nonlocal ext
        package("4", "third-party", signer, extra=["work.status"])
        wait_for(checked)
        wait_for(lambda: "work.status" in status()["auto_update_reason"])
        assert status()["version"] == "3"
        target, meta, sig = package("5", "third-party", other, rotation=signer.sign(other.key))
        refused = ctl(env, "extensions", "check-updates", ext, success=False)
        assert "WARNING" in refused["error"] and "WARNING" in status()["auto_update_reason"]
        assert status()["publisher_fingerprint"] == signer.fp
        package("6", "third-party", signer, minimum="9999")
        wait_for(checked)
        assert status()["release_hold"] == "Update Muzaiten to ≥ 9999 first" and status()["version"] == "3"
        package("7", "third-party", signer, protocol=2)
        wait_for(checked)
        wait_for(lambda: bool(status()["auto_update_reason"]))
        assert status()["version"] == "3"
        attempt = ctl(env, "play-extension", ext, "test-audio")["correlation"]
        timing = ctl(env, "playback-timing", "--correlation", attempt, "--wait", "first-audio-rendered", "--timeout", "10000")
        assert any(row["ok"] and row["stage"] == "first-audio-rendered" for row in timing["plays"][0]["rows"]), timing
        package("8", "third-party", signer)
        wait_for(checked)
        assert status()["version"] == "3" and "Deferred" in status()["auto_update_reason"]
        ctl(env, "stop")
        wait_for(lambda: status()["version"] == "8" and connection())
        secret("after-idle")
        before = status()
        active = case.data / "managed-extensions" / ext / "active.json"
        before_record = json.loads(active.read_bytes())
        package("9", "third-party", signer, bad_hello=True)
        wait_for(checked)
        wait_for(lambda: status()["failed_version"] == "9" and connection())
        rolled = status()
        assert rolled["version"] == "8" and rolled["rollback_reason"] == "handshake_failed", rolled
        after_record = json.loads(active.read_bytes())
        assert after_record["approved_files"] == before_record["approved_files"]
        assert after_record["directory"] == before_record["directory"] and rolled["approved_version"] == "8"
        assert rolled["granted"] == before["granted"] and connection()["connection"] == first["connection"]
        secret("after-rollback")
        downloads = sum(path.endswith(".tar") for path, _ in requests)
        wait_for(checked)
        assert sum(path.endswith(".tar") for path, _ in requests) == downloads

        remote_check = dict(mode="command", args=["self-check", "--json", "--mode", "remote", "--sibling", "solver.js"],
                            timeout_ms=5000, requires_network=True)
        live_gen = connection()["generation"]
        self_check.update(mode="fail", reason="player_js_unsupported")
        package("10", "third-party", signer, activation_check=remote_check)
        wait_for(checked)
        wait_for(lambda: status()["failed_version"] == "10")
        assert status()["version"] == "8" and status()["rollback_reason"] == "self_check_player_js_unsupported", status()
        assert connection()["generation"] == live_gen
        secret("auto-after-selfcheck-fail")
        downloads_after_fail = sum(path.endswith(".tar") for path, _ in requests)
        wait_for(checked)
        assert sum(path.endswith(".tar") for path, _ in requests) == downloads_after_fail

        self_check.update(mode="offline", reason="offline")
        package("11", "third-party", signer, activation_check=remote_check)
        wait_for(checked)
        wait_for(lambda: status()["auto_update_reason"].startswith("Deferred:"))
        assert status()["version"] == "8" and status()["failed_version"] == "10", status()
        assert connection()["generation"] == live_gen
        secret("auto-after-selfcheck-defer")

        self_check.update(mode="ok", reason="ok")
        wait_for(checked)
        wait_for(lambda: status()["version"] == "11" and status()["approved_version"] == "11"
                 and (c := connection()) and c["generation"] > live_gen)
        assert status()["failed_version"] == "" and connection()["connection"] == first["connection"]
        secret("auto-after-selfcheck-retry")

        self_check.update(mode="fail", reason="player_js_unsupported")
        package("12", "third-party", signer, activation_check=remote_check)
        wait_for(checked)
        wait_for(lambda: status()["failed_version"] == "12")
        assert status()["version"] == "11" and status()["rollback_reason"] == "self_check_player_js_unsupported"
        before = status()
        before_record = json.loads(active.read_bytes())
        downloads_at_v12 = sum(path.endswith(".tar") for path, _ in requests)

        quit_and_verify(env, host)
        with desktop(env, root / "rollback-restart.log") as restarted:
            wait_runtime_ready(env, restarted)
            wait_for(checked)
            assert status()["auto_update"] and status()["failed_version"] == "12" and status()["version"] == "11"
            assert sum(path.endswith(".tar") for path, _ in requests) == downloads_at_v12
            ext = "example.release"
            ctl(env, "extensions", "enable", ext, "--grant", "secrets")
            ctl(env, "extensions", "auto-update", ext, "on")
            wait_for(checked)
            release_dir = case.data / "managed-extensions" / ext
            record = json.loads((release_dir / "active.json").read_bytes())
            manifest_path = release_dir / record["directory"] / (ext + ".extension.json")
            old_manifest = json.loads(manifest_path.read_bytes())
            old_manifest["protocol_versions"] = [2]
            manifest_path.write_text(json.dumps(old_manifest))
            package("2", "first-party", signer)
            refusal = ctl(env, "extensions", "update", ext, success=False)
            assert "unsupported_protocol" in refusal["error"]
            wait_for(lambda: status()["version"] == "2" and status()["approved_version"] == "2")
            assert status()["trust"] == "first-party" and status()["state"] != "needs-update"

            ext = "example.publisher"
            package("13", "third-party", signer, hold_hello=True)
            wait_for(checked)
            wait_for(lambda: any(e["event"] == "hello" and e["version"] == "13" for e in events()))
            assert json.loads(active.read_bytes())["probation"]["record"]["version"] == "11"
            restarted.kill()
            restarted.wait(5)
        with desktop(env, root / "interrupted-launch.log") as recovered:
            wait_runtime_ready(env, recovered)
            wait_for(lambda: status()["failed_version"] == "13" and connection())
            assert status()["rollback_reason"] == "launch_interrupted" and status()["approved_version"] == "11"
            assert connection()["connection"] == first["connection"] and status()["granted"] == before["granted"]
            assert json.loads(active.read_bytes())["approved_files"] == before_record["approved_files"]
            quit_and_verify(env, recovered)

    with server(assets) as (origin, requests, self_check, self_check_requests):
        directory = root / "local"
        directory.mkdir()
        local_manifest = dict(manifest_version=1, protocol_versions=[1], id="example.local", version="1",
                              name="Local fixture", executable=str(helper), capabilities=["actions"],
                              actions=[dict(id="fixture", label="Fixture", placement="extensions-menu", input="text")])
        adopt_manifest = dict(manifest_version=1, protocol_versions=[1], id="example.adopt", version="1",
                              name="Adopt fixture", executable=str(helper),
                              args=["example.adopt", "1", "--bootstrap-slot", "credential", "--trace", str(adopt_trace)],
                              capabilities=["connections", "actions"], optional_capabilities=["secrets"],
                              secret_slots=["credential"],
                              actions=[dict(id="fixture", label="Fixture", placement="extensions-menu", input="text")])
        helper.chmod(0o700)
        (directory / "example.local.extension.json").write_text(json.dumps(local_manifest))
        (directory / "example.adopt.extension.json").write_text(json.dumps(adopt_manifest))
        env = dict(case.selected(), MUZAITEN_EXTENSIONS_PATH=str(directory), MUZAITEN_FIXTURE_RELEASE_ORIGIN=origin,
                   MUZAITEN_FIXTURE_INTERRUPT_VERSION="60")
        if automatic:
            env["MUZAITEN_AUDIO_SINK"] = "fakesink"
            env.pop("MUZAITEN_DEMO_SILENT_AUDIO", None)
        if channels or shipping:
            env.update(MUZAITEN_FIXTURE_CERTIFICATE=base64.b64encode(signer.key.read_bytes()).decode(),
                       MUZAITEN_FIXTURE_FINGERPRINT=signer.fp)
        if channels:
            env["MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL"] = origin

        def run_adopt_and_local_selfcheck():
            adopt_id = "example.adopt"
            assert status_for(adopt_id)["source"] == "local"
            ctl(env, "extensions", "enable", adopt_id, "--grant", "secrets")
            ctl(env, "extensions", "connect", adopt_id)
            adopt_first = wait_for(lambda: connection_for(adopt_id))
            wait_for(lambda: any(e["event"] == "secrets.get" for e in events_for(adopt_trace)))
            ctl(env, "extensions", "invoke", adopt_id, "fixture", json.dumps(dict(op="put", slot="credential", expect="first")))
            wait_for(lambda: any(e["event"] == "session-stored" for e in events_for(adopt_trace)))
            secret_for(adopt_id, adopt_trace, "adopt-before")

            pass_check = dict(mode="command", args=["self-check", "--json", "--mode", "ok", "--sibling", "solver.js"],
                              timeout_ms=5000, requires_network=False)
            target, meta, sig = package("2", "third-party", signer, activation_check=pass_check,
                                        include_media=False, trace_file=adopt_trace, ext_id=adopt_id)
            install(target, sig, "--confirm-key", signer.fp, "--adopt-local", problem="locally managed")
            (directory / "example.adopt.extension.json").unlink()
            install(target, sig, "--confirm-key", signer.fp, problem="locally managed")
            install(target, sig, "--confirm-key", signer.fp, "--adopt-local")
            adopted = status_for(adopt_id)
            assert adopted["source"] == "managed" and adopted["version"] == "2" and adopted["trust"] == "third-party", adopted
            adopt_conn = wait_for(lambda: (c if (c := connection_for(adopt_id)) and c["generation"] > adopt_first["generation"] else None))
            assert adopt_conn["connection"] == adopt_first["connection"]
            secret_for(adopt_id, adopt_trace, "adopt-after")

            fail_check = dict(mode="command", args=["self-check", "--json", "--mode", "fail", "--reason", "player_js_unsupported", "--sibling", "solver.js"],
                              timeout_ms=5000, requires_network=False)
            target, meta, sig = package("3", "third-party", signer, activation_check=fail_check,
                                        include_media=False, trace_file=adopt_trace, ext_id=adopt_id)
            install(target, sig, problem="self_check_player_js_unsupported")
            after_fail = status_for(adopt_id)
            assert after_fail["version"] == "2" and after_fail["failed_version"] == "3"
            assert after_fail["rollback_reason"] == "self_check_player_js_unsupported", after_fail
            secret_for(adopt_id, adopt_trace, "adopt-after-fail")

            defer_check = dict(mode="command", args=["self-check", "--json", "--mode", "defer", "--sibling", "solver.js"],
                               timeout_ms=5000, requires_network=True)
            target, meta, sig = package("4", "third-party", signer, activation_check=defer_check,
                                        include_media=False, trace_file=adopt_trace, ext_id=adopt_id)
            install(target, sig, problem="deferred")
            after_defer = status_for(adopt_id)
            assert after_defer["version"] == "2" and after_defer["failed_version"] == "3", after_defer
            assert after_defer["auto_update_reason"].startswith("Deferred:"), after_defer
            install(target, sig, "--allow-offline-activation")
            assert status_for(adopt_id)["version"] == "4"
            wait_for(lambda: connection_for(adopt_id))
            secret_for(adopt_id, adopt_trace, "adopt-after-offline-override")

            target, meta, sig = package("5", "third-party", signer, activation_check=pass_check,
                                        bad_hello=True, include_media=False, trace_file=adopt_trace, ext_id=adopt_id)
            install(target, sig, problem="handshake_failed")
            after_rb = status_for(adopt_id)
            assert after_rb["version"] == "4" and after_rb["approved_version"] == "4"
            assert after_rb["failed_version"] == "5" and after_rb["rollback_reason"] == "handshake_failed", after_rb
            wait_for(lambda: connection_for(adopt_id))
            secret_for(adopt_id, adopt_trace, "adopt-after-manual-rollback")

        def run_adopt_online_and_tamper():
            adopt_id = "example.adopt"
            if channels and not automatic:
                remote_check = dict(mode="command", args=["self-check", "--json", "--mode", "remote", "--sibling", "solver.js"],
                                    timeout_ms=5000, requires_network=True)
                self_check.update(mode="fail", reason="player_js_unsupported")
                package("6", "third-party", signer, activation_check=remote_check,
                        include_media=False, trace_file=adopt_trace, ext_id=adopt_id)
                failed_remote = ctl(env, "extensions", "install-update", adopt_id, success=False)
                assert "self_check_player_js_unsupported" in failed_remote["error"], failed_remote
                st6 = status_for(adopt_id)
                assert st6["version"] == "4" and st6["failed_version"] == "6"
                assert st6["rollback_reason"] == "self_check_player_js_unsupported", st6
                secret_for(adopt_id, adopt_trace, "adopt-online-after-fail")

                self_check.update(mode="offline", reason="offline")
                package("7", "third-party", signer, activation_check=remote_check,
                        include_media=False, trace_file=adopt_trace, ext_id=adopt_id)
                deferred_remote = ctl(env, "extensions", "install-update", adopt_id, success=False)
                assert "deferred" in deferred_remote["error"].lower(), deferred_remote
                st7_defer = status_for(adopt_id)
                assert st7_defer["version"] == "4" and st7_defer["failed_version"] == "6", st7_defer
                assert st7_defer["auto_update_reason"].startswith("Deferred:"), st7_defer

                self_check.update(mode="ok", reason="ok")
                ctl(env, "extensions", "install-update", adopt_id)
                assert status_for(adopt_id)["version"] == "7"
                wait_for(lambda: connection_for(adopt_id))
                secret_for(adopt_id, adopt_trace, "adopt-online-retry")

                package("8", "third-party", signer, activation_check=remote_check, bad_hello=True,
                        include_media=False, trace_file=adopt_trace, ext_id=adopt_id)
                rolled_remote = ctl(env, "extensions", "install-update", adopt_id, success=False)
                assert "handshake_failed" in rolled_remote["error"], rolled_remote
                st8 = status_for(adopt_id)
                assert st8["version"] == "7" and st8["failed_version"] == "8"
                assert st8["rollback_reason"] == "handshake_failed", st8
                wait_for(lambda: connection_for(adopt_id))
                secret_for(adopt_id, adopt_trace, "adopt-online-rollback")

            adopt_dir = case.data / "managed-extensions" / adopt_id
            adopt_record = json.loads((adopt_dir / "active.json").read_bytes())
            sibling = adopt_dir / adopt_record["directory"] / "solver.js"
            sibling.write_text("export const solver = false;\n")
            tampered = status_for(adopt_id)
            assert tampered["state"] == "needs-approval" and "Managed files changed" in tampered["message"], tampered
            assert tampered["trust"] == "Unverified", tampered
            ctl(env, "extensions", "disable", adopt_id)
            blocked_enable = ctl(env, "extensions", "enable", adopt_id, success=False)
            assert "Managed files changed" in blocked_enable["error"], blocked_enable
        with desktop(env, root / "desktop.log") as host:
            wait_runtime_ready(env, host)
            assert ctl(env, "extensions", "status")["online_checks"] is False
            assert not requests
            target, meta, sig = package("1", "first-party", signer)
            if channels:
                install(target, sig)
                assert status()["trust"] == "first-party"
            elif shipping:
                install(target, sig, problem="without a signature from the trusted key")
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
            target, meta, sig = package("1", "unsigned", publisher="Signed \u00b7 Managed")
            install(target, None, problem="confirmed local install")
            assert install(target, None, "--confirm-unsigned")["trust"] == "Unverified"
            assert status()["source"] == "managed" and status()["trust"] == "Unverified"
            plain = subprocess.check_output([build / "muzaiten", "extensions", "status", ext], env=env, text=True)
            assert "Managed, Unverified" in plain, plain

            if automatic:
                for identifier, reason in (("example.unverified", "signed update channel"), ("example.local", "locally managed")):
                    refused = ctl(env, "extensions", "auto-update", identifier, "on", success=False)
                    assert reason in refused["error"], refused
                    assert not ctl(env, "extensions", "status", identifier)["extensions"][0]["auto_update"]

            run_adopt_and_local_selfcheck()
            if not channels or automatic:
                run_adopt_online_and_tamper()

            ext = "example.publisher"
            target, meta, sig = package("1", "third-party", signer)
            install(target, sig, problem=signer.fp)
            install(target, sig, "--confirm-key", signer.fp)
            assert status()["publisher_fingerprint"] == signer.fp
            if automatic:
                ctl(env, "extensions", "auto-update", ext, "on")
                assert status()["auto_update"] and not ctl(env, "extensions", "status")["online_checks"]
                ctl(env, "extensions", "check-updates", ext, success=False)
                assert not requests and status()["version"] == "1"
                ctl(env, "extensions", "auto-update", ext, "off")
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
                wait_for(checked)
                if slow_download:
                    started = time.monotonic()
                    ctl(env, "extensions", "install-update", ext, timeout=110)
                    assert time.monotonic() - started > 60
                    assert status()["version"] == "3"
                    return
                if automatic:
                    assert status()["auto_update"] is False
                    ctl(env, "extensions", "auto-update", ext, "on")
                    wait_for(lambda: status()["version"] == "3" and not status()["update_available"])
                else:
                    ctl(env, "extensions", "install-update", ext)
                updated = wait_for(lambda: (c if (c := connection()) and c["generation"] > first["generation"] else None))
                assert updated["connection"] == first["connection"]
                secret("remote")
                assert not any("example.unverified" in path for path, _ in requests)
                refused = ctl(env, "extensions", "check-updates", "example.unverified", success=False)
                assert "signed update channel" in refused["error"]
                assert all(set(map(str.lower, headers)) <= {"host", "accept-encoding", "user-agent", "connection"}
                           and "?" not in path for path, headers in requests), requests
                if automatic:
                    check_automatic(host)
                    return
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
                run_adopt_online_and_tamper()
            quit_and_verify(env, host)
        before_restart = len(requests)
        with desktop(env, root / "restart.log") as host:
            wait_runtime_ready(env, host)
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
