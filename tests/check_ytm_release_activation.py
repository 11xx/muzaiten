#!/usr/bin/env python3
"""End-to-end witness for real muzaiten-ytm managed releases and activation checks.

Run inside tools/test-session against a -DMUZAITEN_RELEASE_FIXTURES=ON build:
  tools/test-session BUILD python3 -IB tests/check_ytm_release_activation.py BUILD \
    [--ytm-repo PATH] [--ytm-bin PATH]

Drives real staged org.muzaiten.ytm release tarballs (built via muzaiten-ytm's
tools/package-release.py and Muzaiten's tools/extension-release with ephemeral
OpenPGP keys) through Muzaiten's real host:
  1. --adopt-local cutover from a local org.muzaiten.ytm install.
  2. Stage 1 offline activation check (--allow-offline-activation and --offline-only)
     executing real Deno and muzaiten-ytm-po-minter.js in the scrubbed environment.
  3. Stage 1 loopback Phase 2 self-check over the online release feed (HTTP 200
     valid player -> activate, HTTP 503 -> exit 75 defer, unsupported player ->
     exit 1 fail without leaking untrusted upstream bodies).
  4. Stage 2 post-activation probation rollback on real protocol hello mismatch.
  5. Managed sibling integrity rejection on a 1-byte tamper of
     muzaiten-ytm-po-minter.js.
"""
import argparse
import base64
from contextlib import closing, contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import threading
from urllib.parse import urlsplit

sys.dont_write_bytecode = True

REPO_ROOT = Path(__file__).resolve().parents[1]
EXTENSION_ID = "org.muzaiten.ytm"
BINARY_NAME = "muzaiten-ytm"
MINTER_SCRIPT_NAME = "muzaiten-ytm-po-minter.js"
RELEASE_REPO = "11xx/muzaiten-ytm"
ENTRY_LIMIT = 32 << 20
CANARY_503 = "UNTRUSTED_UPSTREAM_BODY_CANARY_503"
CANARY_UNSUP = "UNTRUSTED_UPSTREAM_BODY_CANARY_UNSUP"


def discover_ytm_repo(explicit: Path | None) -> Path | None:
    candidates: list[Path] = []
    if explicit is not None:
        candidates.append(explicit)
    elif env_repo := os.getenv("MUZAITEN_YTM_REPO"):
        candidates.append(Path(env_repo))
    else:
        candidates.append(REPO_ROOT.parent / "muzaiten-ytm")
        git_common = subprocess.run(
            ["git", "-C", str(REPO_ROOT), "rev-parse", "--path-format=absolute", "--git-common-dir"],
            capture_output=True,
            text=True,
            check=False,
        )
        if git_common.returncode == 0:
            common = Path(git_common.stdout.strip()).resolve()
            candidates.append(common.parent.parent / "muzaiten-ytm")
    for candidate in candidates:
        resolved = candidate.resolve()
        if (resolved / "tools/package-release.py").is_file() and (
            resolved / f"manifest/{EXTENSION_ID}.extension.json"
        ).is_file():
            return resolved
    return None


def discover_ytm_bin(explicit: Path | None, ytm_repo: Path) -> Path | None:
    candidates: list[Path] = []
    if explicit is not None:
        candidates.append(explicit)
    elif env_bin := os.getenv("MUZAITEN_YTM_BIN"):
        candidates.append(Path(env_bin))
    else:
        candidates.extend([
            ytm_repo / "target/release" / BINARY_NAME,
            ytm_repo / "target/debug" / BINARY_NAME,
        ])
    for candidate in candidates:
        resolved = candidate.resolve()
        if resolved.is_file() and os.access(resolved, os.X_OK):
            return resolved
    return None


def binary_supports_self_check(binary: Path) -> bool:
    proc = subprocess.run(
        [str(binary), "self-check", "--help"],
        stdin=subprocess.DEVNULL,
        capture_output=True,
        text=True,
        timeout=5,
        check=False,
    )
    return proc.returncode == 0


def build_has_release_fixtures(build_dir: Path) -> bool | None:
    cache = build_dir / "CMakeCache.txt"
    if not cache.is_file():
        return None
    for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("MUZAITEN_RELEASE_FIXTURES:"):
            return line.rsplit("=", 1)[-1].strip().upper() in ("ON", "TRUE", "1", "YES")
    return False


def skip_or_fail(reason: str, required: bool, skip_exit_code: int) -> None:
    if required:
        sys.exit(f"FAIL: {reason}")
    print(f"SKIP: {reason}")
    raise SystemExit(skip_exit_code)


class EphemeralPublisher:
    """Isolated OpenPGP Ed25519 signing identity in a private temp GNUPGHOME."""

    def __init__(self, home: Path):
        home.mkdir(mode=0o700)
        self.home = home
        (home / "run").mkdir(mode=0o700)
        self.gpg("--quick-generate-key", "YTM E2E Fixture <fixture@example.invalid>", "ed25519", "sign", "0")
        rows = self.gpg("--with-colons", "--list-keys").decode("utf-8").splitlines()
        self.fp = next(row.split(":")[9] for row in rows if row.startswith("fpr:"))
        self.key = home / "certificate.gpg"
        self.key.write_bytes(self.gpg("--export", self.fp))

    def gpg(self, *args: str) -> bytes:
        return subprocess.check_output(
            [
                "/usr/bin/gpg",
                "--no-options",
                "--homedir",
                str(self.home),
                "--batch",
                "--yes",
                "--pinentry-mode",
                "loopback",
                "--passphrase",
                "",
                *args,
            ],
            env={
                "PATH": "/usr/bin:/bin",
                "HOME": str(self.home),
                "GNUPGHOME": str(self.home),
                "XDG_RUNTIME_DIR": str(self.home / "run"),
            },
            stderr=subprocess.PIPE,
        )

    def sign(self, path: Path) -> Path:
        sig = Path(f"{path}.sig")
        self.gpg("--local-user", self.fp, "--output", str(sig), "--detach-sign", str(path))
        return sig


@contextmanager
def release_feed_server(assets: Path):
    requests: list[tuple[str, dict[str, str]]] = []
    prefix = f"/{RELEASE_REPO}/releases/latest/download/"

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            parsed = urlsplit(self.path)
            requests.append((self.path, {k.lower(): v for k, v in self.headers.items()}))
            target = assets / Path(parsed.path).name
            if parsed.query or not parsed.path.startswith(prefix) or not target.is_file():
                self.send_error(404)
                return
            body = target.read_bytes()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Set-Cookie", "private=release-fixture")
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


@contextmanager
def mock_youtube_server(valid_player_js: str):
    state = {"mode": "ok", "revision": "e2eRev01"}
    requests: list[tuple[str, dict[str, str]]] = []

    class Handler(BaseHTTPRequestHandler):
        def do_GET(self):
            parsed = urlsplit(self.path)
            requests.append((self.path, {k.lower(): v for k, v in self.headers.items()}))
            mode = state["mode"]
            rev = state["revision"]
            if parsed.path == "/iframe_api":
                if mode == "503":
                    body = f"upstream unavailable {CANARY_503}".encode("utf-8")
                    self.send_response(503)
                    self.send_header("Content-Type", "text/plain")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                index = (
                    f"var scriptUrl = 'https:\\/\\/www.youtube.com\\/s\\/player\\/{rev}"
                    f"\\/www-widgetapi.vflset\\/www-widgetapi.js';"
                ).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/javascript")
                self.send_header("Content-Length", str(len(index)))
                self.end_headers()
                self.wfile.write(index)
                return
            if parsed.path == f"/s/player/{rev}/player_ias.vflset/en_US/base.js":
                if mode == "ok":
                    body = valid_player_js.encode("utf-8")
                elif mode == "unsupported":
                    body = f"var marker = '{CANARY_UNSUP}'; var _yt_player = {{}};".encode("utf-8")
                else:
                    self.send_error(503)
                    return
                self.send_response(200)
                self.send_header("Content-Type", "application/javascript")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
                return
            self.send_error(404)

        def log_message(self, *args):
            pass

    with ThreadingHTTPServer(("127.0.0.1", 0), Handler) as http:
        thread = threading.Thread(target=http.serve_forever, daemon=True)
        thread.start()
        try:
            yield f"http://127.0.0.1:{http.server_port}", state, requests
        finally:
            http.shutdown()
            thread.join()


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path, help="Prepared -DMUZAITEN_RELEASE_FIXTURES=ON build directory")
    parser.add_argument("--ytm-repo", type=Path, default=None, help="Path to sibling muzaiten-ytm checkout")
    parser.add_argument("--ytm-bin", type=Path, default=None, help="Path to built muzaiten-ytm executable")
    parser.add_argument(
        "--require",
        action="store_true",
        help="Fail instead of skipping if muzaiten-ytm or deno is unavailable",
    )
    parser.add_argument(
        "--skip-exit-code",
        type=int,
        default=0,
        help="Exit code returned when skipping due to unavailable muzaiten-ytm or deno (default: 0)",
    )
    return parser.parse_args(argv)


def run_witness(build_dir: Path, ytm_repo: Path, ytm_bin: Path) -> None:
    # check_desktop_control parses sys.argv[1] at import time.
    sys.argv = [sys.argv[0], str(build_dir)]
    sys.path.insert(0, str(REPO_ROOT / "tests"))
    from check_desktop_control import LegacyCutover, ctl, desktop, quit_and_verify
    from check_extension_update import wait_for

    packager_script = ytm_repo / "tools/package-release.py"
    minter_script = ytm_repo / "crates/muzaiten-ytm-attest/minter/po-minter.js"
    real_manifest_path = ytm_repo / f"manifest/{EXTENSION_ID}.extension.json"
    synthetic_player_js = (ytm_repo / "crates/muzaiten-ytm-attest/tests/fixtures/synthetic-player.js").read_text(
        encoding="utf-8"
    )
    real_manifest = json.loads(real_manifest_path.read_text(encoding="utf-8"))
    assert real_manifest["id"] == EXTENSION_ID, real_manifest
    assert "activation-check" in real_manifest.get("optional_features", []), real_manifest
    assert real_manifest.get("activation_check") == {
        "mode": "command",
        "args": ["self-check", "--json"],
        "timeout_ms": 15000,
        "requires_network": True,
    }, real_manifest

    case = LegacyCutover()
    try:
        with tempfile.TemporaryDirectory(prefix="muzaiten-ytm-e2e-") as raw_root:
            root = Path(raw_root)
            case.setUp()
            case.prepare("measure")
            selected = case.cutover("confirm")["selected"]
            (case.state / f"recovery-{selected}.json").write_text('{"decision":"declined"}')
            state_db = case.data / "generations" / selected / "bridge-runtime/state/state.sqlite"
            with closing(sqlite3.connect(state_db)) as db, db:
                db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/secret-backend','session-memory',1)")

            signer = EphemeralPublisher(root / "publisher")
            assets = root / "assets"
            assets.mkdir()
            releases_dir = root / "releases"
            releases_dir.mkdir()
            manifests_dir = root / "manifests"
            manifests_dir.mkdir()

            # Stage an isolated local org.muzaiten.ytm v1.0.0 install for --adopt-local.
            local_bin_dir = root / "local-bin"
            local_bin_dir.mkdir()
            local_bin = local_bin_dir / BINARY_NAME
            shutil.copyfile(ytm_bin, local_bin)
            local_bin.chmod(0o755)
            shutil.copyfile(minter_script, local_bin_dir / MINTER_SCRIPT_NAME)

            local_manifests = root / "local-manifests"
            local_manifests.mkdir()
            local_manifest = dict(real_manifest)
            local_manifest["version"] = "1.0.0"
            local_manifest["executable"] = str(local_bin)
            local_manifest["args"] = ["--ext-version", "1.0.0"]
            local_manifest_path = local_manifests / f"{EXTENSION_ID}.extension.json"
            local_manifest_path.write_text(json.dumps(local_manifest, indent=2) + "\n", encoding="utf-8")

            def package_ytm(
                version: str,
                *,
                use_real_manifest: bool = False,
                args_override: list[str] | None = None,
                activation_check_override: dict | None = None,
            ) -> tuple[Path, Path, Path]:
                if use_real_manifest:
                    manifest_input = real_manifest_path
                else:
                    manifest_obj = dict(real_manifest)
                    manifest_obj["version"] = version
                    manifest_obj["args"] = (
                        list(args_override) if args_override is not None else ["--ext-version", version]
                    )
                    if activation_check_override is not None:
                        manifest_obj["activation_check"] = activation_check_override
                    manifest_input = manifests_dir / f"{version}.extension.json"
                    manifest_input.write_text(json.dumps(manifest_obj, indent=2) + "\n", encoding="utf-8")

                stage_dir = root / f"stage-{version}"
                proc = subprocess.run(
                    [
                        sys.executable,
                        "-IB",
                        str(packager_script),
                        "--binary",
                        str(ytm_bin),
                        "--minter-script",
                        str(minter_script),
                        "--manifest",
                        str(manifest_input),
                        "--stage-dir",
                        str(stage_dir),
                        "--release-repo",
                        RELEASE_REPO,
                        "--packager",
                        str(REPO_ROOT / "tools/extension-release"),
                        "--output",
                        str(assets),
                        "--minimum-muzaiten",
                        "1",
                        "--trust",
                        "first-party",
                        "--fingerprint",
                        signer.fp,
                        "--public-key",
                        str(signer.key),
                    ],
                    capture_output=True,
                    text=True,
                    timeout=30,
                    check=False,
                )
                assert proc.returncode == 0, (
                    f"package-release.py failed for {version}:\nstdout={proc.stdout}\nstderr={proc.stderr}"
                )
                lines = [line.strip() for line in proc.stdout.splitlines() if line.strip()]
                assert len(lines) >= 3, proc.stdout
                # package-release.py prints its JSON summary without flush=True before
                # spawning tools/extension-release, so piped stdout may flush JSON last.
                json_lines = [line for line in lines if line.startswith("{")]
                assert len(json_lines) == 1, proc.stdout
                summary = json.loads(json_lines[0])
                assert summary["version"] == version, summary
                assert summary["release_repository"] == RELEASE_REPO, summary
                smoke = summary["smoke_check"]
                assert smoke["status"] == "ok" and smoke["reason"] == "ok", smoke
                assert smoke["checks"] == {
                    "runtime": True,
                    "script": True,
                    "synthetic": True,
                    "live_player": False,
                }, smoke

                non_json = [line for line in lines if not line.startswith("{")]
                assert len(non_json) >= 2, proc.stdout
                feed_tar = Path(non_json[0])
                feed_meta = Path(non_json[1])
                assert feed_tar.is_file() and feed_tar.suffix == ".tar", (feed_tar, proc.stdout)
                assert feed_meta.is_file() and feed_meta.name.endswith(".tar.json"), (feed_meta, proc.stdout)
                feed_sig = signer.sign(feed_meta)

                # Snapshot immutable copy for direct local `extensions install` commands.
                snap_dir = releases_dir / version
                snap_dir.mkdir(parents=True, exist_ok=True)
                snap_tar = snap_dir / feed_tar.name
                snap_meta = snap_dir / feed_meta.name
                snap_sig = snap_dir / feed_sig.name
                shutil.copyfile(feed_tar, snap_tar)
                shutil.copyfile(feed_meta, snap_meta)
                shutil.copyfile(feed_sig, snap_sig)
                return snap_tar, snap_meta, snap_sig

            with release_feed_server(assets) as (feed_origin, feed_requests), mock_youtube_server(
                synthetic_player_js
            ) as (yt_origin, yt_state, yt_requests):
                env = dict(
                    case.selected(),
                    MUZAITEN_EXTENSIONS_PATH=str(local_manifests),
                    MUZAITEN_FIXTURE_RELEASE_ORIGIN=feed_origin,
                    MUZAITEN_FIXTURE_CERTIFICATE=base64.b64encode(signer.key.read_bytes()).decode("ascii"),
                    MUZAITEN_FIXTURE_FINGERPRINT=signer.fp,
                    MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL=yt_origin,
                )

                def status() -> dict:
                    return ctl(env, "extensions", "status", EXTENSION_ID)["extensions"][0]

                def active_connection() -> dict | None:
                    return next((c for c in status()["connections"] if c["connected"]), None)

                def install_local(tar: Path, sig: Path, *flags: str, problem: str | None = None) -> dict:
                    reply = ctl(
                        env,
                        "extensions",
                        "install",
                        str(tar),
                        "--signature",
                        str(sig),
                        *flags,
                        success=problem is None,
                    )
                    if problem is not None:
                        assert problem.lower() in reply["error"].lower(), reply
                    return reply

                def assert_no_cookies(reqs: list[tuple[str, dict[str, str]]]) -> None:
                    for path, headers in reqs:
                        assert "cookie" not in headers, (path, headers)
                        assert "authorization" not in headers, (path, headers)

                with desktop(env, root / "desktop.log") as host:
                    ctl(env, "startup", "--wait", "runtime_ready", "--timeout", "15000")

                    # ------------------------------------------------------------------
                    # Scenario 1: Local org.muzaiten.ytm -> --adopt-local cutover
                    # ------------------------------------------------------------------
                    initial = status()
                    assert initial["source"] == "local" and initial["version"] == "1.0.0", initial
                    ctl(env, "extensions", "enable", EXTENSION_ID, "--grant", "secrets")
                    ctl(env, "extensions", "connect", EXTENSION_ID)
                    first_conn = wait_for(active_connection)
                    assert first_conn["connected"], first_conn

                    # Real unmodified manifest (version 1.0.1, args: [], real activation_check).
                    v101_version = real_manifest["version"]
                    assert v101_version == "1.0.1", real_manifest
                    tar_101, _, sig_101 = package_ytm(v101_version, use_real_manifest=True)

                    # Refused while local manifest still exists on disk.
                    install_local(tar_101, sig_101, "--adopt-local", problem="locally managed")
                    assert status()["source"] == "local" and status()["version"] == "1.0.0"

                    # Remove local manifest; refused without --adopt-local, then cleanly adopted.
                    local_manifest_path.unlink()
                    install_local(tar_101, sig_101, problem="locally managed")

                    yt_state.update(mode="ok", revision="e2eAdopt01")
                    yt_requests.clear()
                    adopted_reply = install_local(tar_101, sig_101, "--adopt-local")
                    assert adopted_reply["trust"] == "first-party" and adopted_reply["version"] == "1.0.1", adopted_reply

                    adopted = status()
                    assert adopted["source"] == "managed" and adopted["trust"] == "first-party", adopted
                    assert adopted["version"] == "1.0.1" and adopted["approved_version"] == "1.0.1", adopted
                    assert adopted["publisher_fingerprint"] == signer.fp, adopted
                    assert any(p == "/iframe_api" for p, _ in yt_requests), yt_requests
                    assert any(p == "/s/player/e2eAdopt01/player_ias.vflset/en_US/base.js" for p, _ in yt_requests), (
                        yt_requests
                    )
                    assert_no_cookies(yt_requests)

                    adopted_conn = wait_for(
                        lambda: (
                            c
                            if (c := active_connection()) and c["generation"] > first_conn["generation"]
                            else None
                        )
                    )
                    assert adopted_conn["connection"] == first_conn["connection"], (first_conn, adopted_conn)

                    managed_root = case.data / "managed-extensions" / EXTENSION_ID
                    active_record = json.loads((managed_root / "active.json").read_bytes())
                    managed_dir = managed_root / active_record["directory"]
                    for expected_name in (BINARY_NAME, MINTER_SCRIPT_NAME, f"{EXTENSION_ID}.extension.json"):
                        assert (managed_dir / expected_name).is_file(), (managed_dir, expected_name)
                    assert (managed_dir / ".release/metadata.json").is_file()

                    # ------------------------------------------------------------------
                    # Scenario 2: Stage 1 offline activation checks
                    #   2a: Phase B HTTP 503 deferred -> --allow-offline-activation override
                    #       (Phase A still runs real Deno + sibling script)
                    #   2b: --offline-only manifest runs real Deno with zero HTTP requests
                    # ------------------------------------------------------------------
                    yt_state.update(mode="503", revision="e2eOff02")
                    yt_requests.clear()
                    tar_102, _, sig_102 = package_ytm("1.0.2")

                    defer_reply = install_local(tar_102, sig_102, problem="deferred")
                    assert CANARY_503 not in json.dumps(defer_reply), defer_reply
                    st_defer = status()
                    assert st_defer["version"] == "1.0.1" and st_defer["failed_version"] == "", st_defer
                    assert st_defer["auto_update_reason"].startswith("Deferred:"), st_defer
                    assert any(p == "/iframe_api" for p, _ in yt_requests), yt_requests

                    # --allow-offline-activation permits Deferred (exit 75) after real Deno Phase A passed.
                    yt_requests.clear()
                    install_local(tar_102, sig_102, "--allow-offline-activation")
                    st_102 = status()
                    assert st_102["version"] == "1.0.2" and st_102["approved_version"] == "1.0.2", st_102
                    assert any(p == "/iframe_api" for p, _ in yt_requests), yt_requests
                    conn_102 = wait_for(
                        lambda: (
                            c
                            if (c := active_connection()) and c["generation"] > adopted_conn["generation"]
                            else None
                        )
                    )
                    assert conn_102["connection"] == first_conn["connection"], (first_conn, conn_102)

                    # Offline-only activation_check executes `muzaiten-ytm self-check --json --offline-only`
                    # directly inside ExtensionActivationCheckRunner with zero network calls.
                    offline_only_check = {
                        "mode": "command",
                        "args": ["self-check", "--json", "--offline-only"],
                        "timeout_ms": 15000,
                        "requires_network": False,
                    }
                    tar_103, _, sig_103 = package_ytm("1.0.3", activation_check_override=offline_only_check)
                    yt_requests.clear()
                    install_local(tar_103, sig_103)
                    assert yt_requests == [], f"offline-only check unexpectedly hit mock YouTube: {yt_requests}"
                    st_103 = status()
                    assert st_103["version"] == "1.0.3" and st_103["approved_version"] == "1.0.3", st_103
                    conn_103 = wait_for(
                        lambda: (
                            c
                            if (c := active_connection()) and c["generation"] > conn_102["generation"]
                            else None
                        )
                    )
                    assert conn_103["connection"] == first_conn["connection"], (first_conn, conn_103)

                    # ------------------------------------------------------------------
                    # Scenario 2c: Real Phase A failure (corrupted muzaiten-ytm-po-minter.js)
                    #   - package-release.py refuses to stage it during smoke check
                    #   - even if packaged directly and signed, Muzaiten's runner executes
                    #     real Deno, gets exit 1 (challenge_solver_unavailable), and refuses
                    #     activation even with --allow-offline-activation.
                    # ------------------------------------------------------------------
                    broken_minter = root / "broken-po-minter.js"
                    broken_minter.write_text("throw new SyntaxError('broken-phase-a');\n", encoding="utf-8")
                    broken_manifest_path = manifests_dir / "1.0.4-broken.extension.json"
                    broken_manifest = dict(real_manifest)
                    broken_manifest["version"] = "1.0.4"
                    broken_manifest["args"] = ["--ext-version", "1.0.4"]
                    broken_manifest["executable"] = BINARY_NAME
                    broken_manifest["release_repository"] = RELEASE_REPO
                    broken_manifest_path.write_text(
                        json.dumps(broken_manifest, indent=2) + "\n", encoding="utf-8"
                    )
                    rejected_pkg = subprocess.run(
                        [
                            sys.executable,
                            "-IB",
                            str(packager_script),
                            "--binary",
                            str(ytm_bin),
                            "--minter-script",
                            str(broken_minter),
                            "--manifest",
                            str(broken_manifest_path),
                            "--stage-dir",
                            str(root / "stage-broken-reject"),
                            "--release-repo",
                            RELEASE_REPO,
                        ],
                        capture_output=True,
                        text=True,
                        timeout=30,
                        check=False,
                    )
                    assert rejected_pkg.returncode != 0, (rejected_pkg.stdout, rejected_pkg.stderr)

                    broken_stage = root / "stage-1.0.4-direct"
                    broken_stage.mkdir()
                    shutil.copyfile(ytm_bin, broken_stage / BINARY_NAME)
                    (broken_stage / BINARY_NAME).chmod(0o755)
                    shutil.copyfile(broken_minter, broken_stage / MINTER_SCRIPT_NAME)
                    shutil.copyfile(broken_manifest_path, broken_stage / f"{EXTENSION_ID}.extension.json")
                    broken_out = releases_dir / "1.0.4"
                    broken_out.mkdir(parents=True, exist_ok=True)
                    broken_pack = subprocess.check_output(
                        [
                            sys.executable,
                            "-IB",
                            str(REPO_ROOT / "tools/extension-release"),
                            str(broken_stage),
                            str(broken_out),
                            "--minimum-muzaiten",
                            "1",
                            "--trust",
                            "first-party",
                            "--fingerprint",
                            signer.fp,
                            "--public-key",
                            str(signer.key),
                        ],
                        text=True,
                    )
                    broken_tar, broken_meta = map(Path, broken_pack.splitlines()[:2])
                    broken_sig = signer.sign(broken_meta)
                    yt_requests.clear()
                    install_local(
                        broken_tar,
                        broken_sig,
                        "--allow-offline-activation",
                        problem="self_check_challenge_solver_unavailable",
                    )
                    assert yt_requests == [], f"Phase A failure should not reach Phase B: {yt_requests}"
                    st_broken = status()
                    assert st_broken["version"] == "1.0.3" and st_broken["failed_version"] == "1.0.4", st_broken
                    assert st_broken["rollback_reason"] == "self_check_challenge_solver_unavailable", st_broken

                    # ------------------------------------------------------------------
                    # Scenario 3: Stage 1 loopback Phase 2 self-check via online release feed
                    #   3a: Unsupported player JS -> exit 1 fail & refuse (even with offline override)
                    #   3b: HTTP 503 -> exit 75 defer & keep v1.0.3 without blacklisting v1.0.6
                    #   3c: HTTP 200 valid player JS -> exit 0 pass & activate v1.0.6
                    # ------------------------------------------------------------------
                    ctl(env, "extensions", "online-checks", "on")

                    yt_state.update(mode="unsupported", revision="e2eBad05")
                    yt_requests.clear()
                    tar_105, _, sig_105 = package_ytm("1.0.5")
                    fail_reply = ctl(env, "extensions", "install-update", EXTENSION_ID, success=False)
                    assert "self_check_player_js_unsupported" in fail_reply["error"], fail_reply
                    assert CANARY_UNSUP not in json.dumps(fail_reply), fail_reply
                    st_105 = status()
                    assert CANARY_UNSUP not in json.dumps(st_105), st_105
                    assert st_105["version"] == "1.0.3" and st_105["failed_version"] == "1.0.5", st_105
                    assert st_105["rollback_reason"] == "self_check_player_js_unsupported", st_105
                    assert any(p == "/s/player/e2eBad05/player_ias.vflset/en_US/base.js" for p, _ in yt_requests), (
                        yt_requests
                    )
                    assert_no_cookies(yt_requests)
                    # Rejected staged candidate directory must be cleaned up.
                    staged_dirs = [p.name for p in managed_root.iterdir() if p.is_dir()]
                    assert not any(name.startswith("1.0.5-") for name in staged_dirs), staged_dirs
                    # --allow-offline-activation must NEVER bypass a real exit-1 failure.
                    install_local(
                        tar_105,
                        sig_105,
                        "--allow-offline-activation",
                        problem="self_check_player_js_unsupported",
                    )

                    yt_state.update(mode="503", revision="e2eDefer06")
                    yt_requests.clear()
                    package_ytm("1.0.6")
                    defer_online = ctl(env, "extensions", "install-update", EXTENSION_ID, success=False)
                    assert "deferred" in defer_online["error"].lower(), defer_online
                    assert CANARY_503 not in json.dumps(defer_online), defer_online
                    st_106_defer = status()
                    assert st_106_defer["version"] == "1.0.3" and st_106_defer["failed_version"] == "1.0.5", (
                        st_106_defer
                    )
                    assert st_106_defer["auto_update_reason"].startswith("Deferred:"), st_106_defer

                    yt_state.update(mode="ok", revision="e2eGood06")
                    yt_requests.clear()
                    ctl(env, "extensions", "install-update", EXTENSION_ID)
                    st_106 = status()
                    assert st_106["version"] == "1.0.6" and st_106["approved_version"] == "1.0.6", st_106
                    assert st_106["failed_version"] == "", st_106
                    assert any(p == "/iframe_api" for p, _ in yt_requests), yt_requests
                    assert any(p == "/s/player/e2eGood06/player_ias.vflset/en_US/base.js" for p, _ in yt_requests), (
                        yt_requests
                    )
                    assert_no_cookies(yt_requests)
                    assert feed_requests, "expected loopback release feed requests"
                    assert all(
                        set(headers) <= {"host", "accept-encoding", "user-agent", "connection"} and "?" not in path
                        for path, headers in feed_requests
                    ), feed_requests
                    conn_106 = wait_for(
                        lambda: (
                            c
                            if (c := active_connection()) and c["generation"] > conn_103["generation"]
                            else None
                        )
                    )
                    assert conn_106["connection"] == first_conn["connection"], (first_conn, conn_106)

                    # ------------------------------------------------------------------
                    # Scenario 4: Stage 2 post-activation probation rollback
                    #   Stage 1 passes real Phase A + Phase B, then Stage 2 launches real
                    #   muzaiten-ytm whose compiled-in hello version (1.0.1) mismatches
                    #   manifest version 1.0.7 -> handshake_failed -> clean rollback to 1.0.6.
                    # ------------------------------------------------------------------
                    before_rb_record = json.loads((managed_root / "active.json").read_bytes())
                    yt_state.update(mode="ok", revision="e2eRb07")
                    yt_requests.clear()
                    package_ytm("1.0.7", args_override=[])
                    rb_reply = ctl(env, "extensions", "install-update", EXTENSION_ID, success=False)
                    assert "handshake_failed" in rb_reply["error"], rb_reply
                    assert any(p == "/s/player/e2eRb07/player_ias.vflset/en_US/base.js" for p, _ in yt_requests), (
                        yt_requests
                    )

                    after_rb = status()
                    assert after_rb["version"] == "1.0.6" and after_rb["approved_version"] == "1.0.6", after_rb
                    assert after_rb["failed_version"] == "1.0.7", after_rb
                    assert after_rb["rollback_reason"] == "handshake_failed", after_rb
                    after_rb_record = json.loads((managed_root / "active.json").read_bytes())
                    assert "probation" not in after_rb_record, after_rb_record
                    assert after_rb_record["directory"] == before_rb_record["directory"], (
                        before_rb_record,
                        after_rb_record,
                    )
                    assert after_rb_record["approved_files"] == before_rb_record["approved_files"], (
                        before_rb_record,
                        after_rb_record,
                    )
                    conn_rb = wait_for(
                        lambda: (
                            c
                            if (c := active_connection()) and c["generation"] > conn_106["generation"]
                            else None
                        )
                    )
                    assert conn_rb["connection"] == first_conn["connection"], (first_conn, conn_rb)

                    # ------------------------------------------------------------------
                    # Scenario 5: 1-byte and symlink sibling tamper rejection
                    # ------------------------------------------------------------------
                    active_dir = managed_root / after_rb_record["directory"]
                    sibling = active_dir / MINTER_SCRIPT_NAME
                    original_bytes = sibling.read_bytes()
                    assert len(original_bytes) > 0
                    tampered_bytes = bytearray(original_bytes)
                    tampered_bytes[-1] ^= 0x01
                    sibling.write_bytes(bytes(tampered_bytes))

                    tampered_status = status()
                    assert tampered_status["state"] == "needs-approval", tampered_status
                    assert "Managed files changed" in tampered_status["message"], tampered_status

                    ctl(env, "extensions", "disable", EXTENSION_ID)
                    blocked_enable = ctl(
                        env, "extensions", "enable", EXTENSION_ID, "--grant", "secrets", success=False
                    )
                    assert "Managed files changed" in blocked_enable["error"], blocked_enable

                    # Symlink to identical bytes must still be rejected via O_NOFOLLOW.
                    outside_copy = root / "outside-po-minter.js"
                    outside_copy.write_bytes(original_bytes)
                    sibling.unlink()
                    sibling.symlink_to(outside_copy)
                    symlink_enable = ctl(
                        env, "extensions", "enable", EXTENSION_ID, "--grant", "secrets", success=False
                    )
                    assert "Managed files changed" in symlink_enable["error"], symlink_enable

                    # Restoring the exact regular file clears the tamper refusal cleanly.
                    sibling.unlink()
                    sibling.write_bytes(original_bytes)
                    ctl(env, "extensions", "enable", EXTENSION_ID, "--grant", "secrets")
                    restored_status = status()
                    assert restored_status["version"] == "1.0.6" and restored_status["state"] != "needs-approval", (
                        restored_status
                    )

                    quit_and_verify(env, host)
    finally:
        case.doCleanups()

    print(
        "PASS: real muzaiten-ytm E2E activation witness verified "
        "(adopt-local, Stage 1 offline + --allow-offline-activation + Phase A broken-sibling refusal, "
        "Stage 1 loopback Phase 2 ok/503/unsupported, Stage 2 rollback, "
        "and 1-byte/symlink sibling tamper rejection)."
    )


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    required = args.require or args.ytm_repo is not None or args.ytm_bin is not None

    ytm_repo = discover_ytm_repo(args.ytm_repo)
    if ytm_repo is None:
        skip_or_fail(
            "muzaiten-ytm checkout not found (pass --ytm-repo or set MUZAITEN_YTM_REPO)",
            required,
            args.skip_exit_code,
        )
        return args.skip_exit_code

    ytm_bin = discover_ytm_bin(args.ytm_bin, ytm_repo)
    if ytm_bin is None:
        skip_or_fail(
            f"built muzaiten-ytm binary not found under {ytm_repo} (pass --ytm-bin or build release)",
            required,
            args.skip_exit_code,
        )
        return args.skip_exit_code

    if ytm_bin.stat().st_size > ENTRY_LIMIT:
        skip_or_fail(
            f"muzaiten-ytm binary ({ytm_bin.stat().st_size} bytes) exceeds 32 MiB release limit; build with --release",
            required,
            args.skip_exit_code,
        )
        return args.skip_exit_code

    if not binary_supports_self_check(ytm_bin):
        skip_or_fail(
            f"muzaiten-ytm binary at {ytm_bin} does not support `self-check` (rebuild from latest muzaiten-ytm)",
            required,
            args.skip_exit_code,
        )
        return args.skip_exit_code

    if not Path("/usr/bin/deno").is_file():
        skip_or_fail("trusted /usr/bin/deno runtime not installed", required, args.skip_exit_code)
        return args.skip_exit_code

    build_dir = args.build.resolve()
    has_fixtures = build_has_release_fixtures(build_dir)
    if has_fixtures is False:
        sys.exit(
            f"FAIL: build directory {build_dir} was configured without -DMUZAITEN_RELEASE_FIXTURES=ON"
        )

    if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("QT_QPA_PLATFORM")) != (
        "/tmp/home",
        "/tmp/profile",
        "offscreen",
    ):
        sys.exit("Run inside tools/test-session.")

    run_witness(build_dir, ytm_repo, ytm_bin)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
