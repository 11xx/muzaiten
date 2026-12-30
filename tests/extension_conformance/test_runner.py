"""Isolated positive and negative self-tests for the protocol-2 conformance runner."""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import copy
import io
import json
import os
from pathlib import Path
import resource
import subprocess
import sys
import tempfile
import threading
import time
from types import SimpleNamespace
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from extension_protocol import fake_host, runner, schema_check, wire  # noqa: E402

CASES_DIR = Path(__file__).resolve().parent / "cases"
EXEMPLARS_PATH = CASES_DIR / "exemplars.jsonl"
NEGATIVES_PATH = CASES_DIR / "negatives.jsonl"
SCENARIO_PATH = CASES_DIR / "scenario_minimal.json"
FAKE_HELPER_PATH = Path(__file__).resolve().parent / "fake_helper.py"


class RunnerSelfTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.registry = schema_check.load_registry()
        cls.scenario = json.loads(SCENARIO_PATH.read_text(encoding="utf-8"))

        omit_manifest = copy.deepcopy(cls.scenario["manifest"])
        omit_manifest["capabilities"] = ["actions", "connections", "library.read"]
        omit_manifest["optional_capabilities"] = ["library.files"]
        for drop_key in ("credentials", "destinations", "feedback", "limits"):
            omit_manifest.pop(drop_key, None)
        omit_manifest["actions"] = [a for a in omit_manifest["actions"] if a["placement"] == "extensions-menu"]

        auth_scenario = copy.deepcopy(cls.scenario)
        auth_scenario["auth"]["continue_timeout_ms"] = 60
        auth_default_scenario = copy.deepcopy(cls.scenario)
        auth_default_scenario["auth"].pop("continue_timeout_ms", None)
        auth_manifest = copy.deepcopy(auth_scenario["manifest"])
        auth_manifest["capabilities"] = ["auth.interaction", "connections"]
        auth_manifest["optional_capabilities"] = []
        for drop_key in ("actions", "credentials", "destinations", "feedback", "limits"):
            auth_manifest.pop(drop_key, None)

        short_auth_reg = copy.deepcopy(cls.registry)
        for m in short_auth_reg["methods"]:
            if m["name"] == "auth.answer":
                m["deadline_ms"] = 60

        specs: list[tuple[str, str | None, str, dict, dict, bool, dict | None]] = [
            ("wrong-error-code", "wrong-error-code", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("oversized-line", "oversized-line", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("id-backwards", "id-backwards", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("retired-v1-error", "retired-v1-error", "catalogue", cls.scenario["manifest"], cls.scenario, False, None),
            ("bad-scope-echo", "bad-scope-echo", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("extra-secret-param", "extra-secret-param", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("v1-hello", "v1-hello", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("leak-log", "leak-log", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("leak-stderr", "leak-stderr", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("oversized-page", "oversized-page", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("wrong-switch", "wrong-switch", "connections", cls.scenario["manifest"], cls.scenario, False, None),
            ("leak-stderr-split", "leak-stderr-split", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("leak-stderr-post-cap", "leak-stderr-post-cap", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("leak-invalid-v", "leak-invalid-v", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("eof-crash", "eof-crash", "smoke", cls.scenario["manifest"], cls.scenario, False, None),
            ("reverse-noop", "reverse-noop", "auth_secrets_library", cls.scenario["manifest"], cls.scenario, False, None),
            ("omit-locator-noop", "omit-locator-noop", "auth_secrets_library", omit_manifest, cls.scenario, False, None),
            ("auth-continue-noop", "auth-continue-noop", "auth_secrets_library", auth_manifest, auth_scenario, False, None),
            ("auth-continue-noop-registry-default", "auth-continue-noop", "auth_secrets_library", auth_manifest, auth_default_scenario, False, short_auth_reg),
            ("auth-continue-no-loopback", "auth-continue-no-loopback", "auth_secrets_library", auth_manifest, auth_scenario, False, None),
            ("auth-missing-loopback-handle", None, "auth_secrets_library", auth_manifest, auth_scenario, True, None),
        ]

        def run_spec(spec: tuple[str, str | None, str, dict, dict, bool, dict | None]) -> tuple[str, runner.RunReport]:
            key, fault, phase, manifest, scenario, drop_lb, custom_reg = spec
            argv = [sys.executable, "-IB", str(FAKE_HELPER_PATH)]
            if fault is not None:
                argv.extend(["--fault", fault])
            eng = runner.ConformanceRunner(
                registry=cls.registry if custom_reg is None else custom_reg,
                manifest=manifest,
                argv=argv,
                scenario=scenario,
                net_sandbox="none",
            )
            if drop_lb:
                orig_spawn = eng._spawn

                def spawn_without_loopback(*args, **kwargs):
                    host = orig_spawn(*args, **kwargs)
                    host.get_loopback = lambda _ticket: None  # type: ignore[method-assign]
                    return host

                eng._spawn = spawn_without_loopback  # type: ignore[method-assign]
            mode = "smoke" if phase == "smoke" else "full"
            return key, eng.run(mode=mode, phase_filter=phase)

        def run_minimal_full() -> runner.RunReport:
            eng = runner.ConformanceRunner(
                registry=cls.registry,
                manifest=cls.scenario["manifest"],
                argv=[sys.executable, "-IB", str(FAKE_HELPER_PATH)],
                scenario=cls.scenario,
                net_sandbox="none",
            )
            return eng.run(mode="full", workers=7)

        def run_shutdown_checks() -> tuple[tuple[bool, bool, list[Exception]], tuple[bool, list[Exception]]]:
            scope = {"connection": "conn-0001", "generation": 1}
            fast_reg = copy.deepcopy(cls.registry)
            fast_reg["transport"]["eof_shutdown_grace_ms"] = 60

            def build_ready(*grants: str) -> wire.WireSession:
                m = cls.scenario["manifest"]
                g = list(grants)
                sess = wire.WireSession(cls.registry, manifest=m, granted=g)
                hello = sess.build_host_hello(granted=g)
                sess.feed_frame("host_to_extension", hello)
                sess.feed_frame(
                    "extension_to_host",
                    {
                        "v": 2,
                        "type": "hello",
                        "protocol_version": 2,
                        "extension": {"id": m["id"], "version": m["version"]},
                        "capabilities": g,
                        "methods": hello["methods"],
                    },
                )
                return sess

            def run_shutdown_during_blocked_reverse_reply() -> tuple[bool, bool, list[Exception]]:
                host = fake_host.FakeHost(
                    fast_reg,
                    cls.scenario["manifest"],
                    [],
                    granted=["connections", "library.read"],
                    scenario=cls.scenario,
                )
                host.session = build_ready("connections", "library.read")
                host.session.feed_frame(
                    "extension_to_host",
                    {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}},
                )
                host.session.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope})
                host.active_connection = (scope["connection"], scope["generation"])
                host.library_sources = [{"additive": "x" * 50000} for _ in range(4)]
                req = host.session.feed_frame(
                    "extension_to_host",
                    {"v": 2, "type": "request", "id": 2, "method": "library.read", "deadline_ms": 4000, "params": {**scope, "query": "sources"}},
                )
                host._proc = subprocess.Popen(
                    [sys.executable, "-IB", "-c", "import threading; threading.Event().wait()"],
                    stdin=subprocess.PIPE,
                    bufsize=0,
                )
                entered = threading.Event()
                actual = host._proc.stdin
                assert actual is not None

                class _SlowReaderPipe:
                    def __getattr__(self, key: str):
                        return getattr(actual, key)

                    def write(self, raw: bytes):
                        entered.set()
                        return actual.write(raw)

                host._proc.stdin = _SlowReaderPipe()  # type: ignore[assignment]
                finished = threading.Event()
                shutdown_error: list[Exception] = []

                def writer_fn() -> None:
                    try:
                        host._handle_reverse_rpc(req)
                    except OSError:
                        pass

                def shutdown_fn() -> None:
                    try:
                        host.shutdown()
                    except Exception as exc:  # noqa: BLE001
                        shutdown_error.append(exc)
                    finally:
                        finished.set()

                writer = threading.Thread(target=writer_fn, daemon=True)
                stop = threading.Thread(target=shutdown_fn, daemon=True)
                try:
                    writer.start()
                    entered_ok = entered.wait(1.0)
                    finished_ok = False
                    if entered_ok:
                        stop.start()
                        finished_ok = finished.wait(0.6)
                    return entered_ok, finished_ok, shutdown_error
                finally:
                    if host._proc.poll() is None:
                        host._proc.kill()
                    host._proc.wait(timeout=2.0)
                    writer.join(timeout=1.0)
                    if stop.ident is not None:
                        stop.join(timeout=1.0)
                    host.cleanup()

            def run_bounded_request_write_timeout() -> tuple[bool, list[Exception]]:
                host = fake_host.FakeHost(
                    fast_reg,
                    cls.scenario["manifest"],
                    [],
                    granted=["connections", "actions"],
                    scenario=cls.scenario,
                )
                host.session = build_ready("connections", "actions")
                host._proc = subprocess.Popen(
                    [sys.executable, "-IB", "-c", "import threading; threading.Event().wait()"],
                    stdin=subprocess.PIPE,
                    bufsize=0,
                )
                done = threading.Event()
                req_error: list[Exception] = []

                def send_fn() -> None:
                    try:
                        big_params = {"action": "menu-ping", "input": {}, "x_pad": "x" * 200000}
                        host.send_request("actions.invoke", big_params, deadline_ms=60)
                    except Exception as exc:  # noqa: BLE001
                        req_error.append(exc)
                    finally:
                        done.set()

                sender = threading.Thread(target=send_fn, daemon=True)
                try:
                    sender.start()
                    done_ok = done.wait(0.6)
                    return done_ok, req_error
                finally:
                    if host._proc.poll() is None:
                        host._proc.kill()
                    host._proc.wait(timeout=2.0)
                    sender.join(timeout=1.0)
                    host.cleanup()

            with ThreadPoolExecutor(max_workers=2) as subpool:
                f1 = subpool.submit(run_shutdown_during_blocked_reverse_reply)
                f2 = subpool.submit(run_bounded_request_write_timeout)
                return f1.result(), f2.result()

        with ThreadPoolExecutor(max_workers=16) as pool:
            full_future = pool.submit(run_minimal_full)
            shutdown_future = pool.submit(run_shutdown_checks)
            cls.fault_reports: dict[str, runner.RunReport] = dict(pool.map(run_spec, specs))
            cls.minimal_full_report: runner.RunReport = full_future.result()
            cls._shutdown_write_results = shutdown_future.result()

    def test_exemplars_replay_cleanly_and_cover_registry(self) -> None:
        lines = [line for line in EXEMPLARS_PATH.read_text(encoding="utf-8").splitlines() if line.strip()]
        self.assertGreaterEqual(len(lines), 1)
        seen_methods: set[str] = set()
        seen_frames: set[str] = set()
        for line in lines:
            case = json.loads(line)
            with self.subTest(exemplar=case["name"]):
                wire.replay_transcript(self.registry, case)
                for step in case["steps"]:
                    frame = step.get("frame")
                    if not frame:
                        continue
                    ftype = frame["type"]
                    if ftype == "request":
                        seen_methods.add(frame["method"])
                    elif ftype == "notify":
                        seen_frames.add(f"notify:{frame['name']}")
                    elif ftype == "event":
                        seen_frames.add(f"event:{frame['name']}")
                    elif ftype in ("hello", "cancel", "ack", "log"):
                        seen_frames.add(ftype)

        self.assertEqual(seen_methods, {m["name"] for m in self.registry["methods"]})
        self.assertEqual(seen_frames, {f["name"] for f in self.registry["frames"]})

    def test_negatives_rejected_with_expected_codes(self) -> None:
        lines = [line for line in NEGATIVES_PATH.read_text(encoding="utf-8").splitlines() if line.strip()]
        self.assertGreaterEqual(len(lines), 30)
        for line in lines:
            case = json.loads(line)
            with self.subTest(negative=case["name"]):
                with self.assertRaises(wire.WireViolation) as ctx:
                    wire.replay_transcript(self.registry, case)
                self.assertEqual(
                    ctx.exception.code,
                    case["expected_code"],
                    f"{case['name']}: got {ctx.exception.code} ({ctx.exception.message}), expected {case['expected_code']}",
                )
                for secret_val in (case.get("leak_sentinels") or {}).values():
                    self.assertNotIn(secret_val, ctx.exception.message)

    def test_runner_minimal_scenario_passes(self) -> None:
        # Verify filtered environment drops arbitrary parent secrets and isolates private dirs.
        with tempfile.TemporaryDirectory(prefix="muzaiten-s2-env-") as tmp:
            env, _ = fake_host.build_filtered_env(
                Path(tmp),
                base_env={"PATH": "/usr/bin", "LANG": "C.UTF-8", "UNRELATED_API_SECRET": "must-not-leak"},
            )
            self.assertNotIn("UNRELATED_API_SECRET", env)
            self.assertTrue(env["HOME"].startswith(tmp))
            self.assertTrue(env["MUZAITEN_EXTENSION_CACHE_DIR"].startswith(tmp))

        # Full conformance run against clean fake_helper.py (executed concurrently in setUpClass).
        report = self.minimal_full_report
        self.assertEqual(report.coverage_errors, [])
        failed = [c for c in report.cases if not c.passed]
        self.assertTrue(report.passed, f"unexpected runner failures: {failed}")
        self.assertEqual(len(report.cases), 7)

        # Missing capability scenario fails full-mode coverage check.
        incomplete = copy.deepcopy(self.scenario)
        incomplete.pop("radio", None)
        eng_missing = runner.ConformanceRunner(
            registry=self.registry,
            manifest=incomplete["manifest"],
            argv=[sys.executable, "-IB", str(FAKE_HELPER_PATH)],
            scenario=incomplete,
        )
        self.assertIn("SCENARIO_MISSING_CAPABILITY_COVERAGE:radio", eng_missing.check_full_coverage())

    def test_mutated_fake_helper_fails(self) -> None:
        # Exercise at least the three required mutations (wrong error code, oversized line,
        # backwards ID) plus key protocol-2 failure modes.
        mutations: list[tuple[str, str]] = [
            ("wrong-error-code", "WIRE_DISALLOWED_METHOD_ERROR"),
            ("oversized-line", "WIRE_OVERSIZED_DEFAULT_LINE"),
            ("id-backwards", "WIRE_ID_NOT_INCREASING"),
            ("retired-v1-error", "WIRE_RETIRED_V1_ERROR"),
            ("bad-scope-echo", "WIRE_BAD_SCOPE_ECHO"),
            ("extra-secret-param", "WIRE_UNKNOWN_PARAM_REJECTED"),
            ("v1-hello", "WIRE_BAD_PROTOCOL_VERSION"),
            ("leak-log", "WIRE_SECRET_LEAK"),
            ("leak-stderr", "WIRE_SECRET_LEAK"),
        ]
        sentinel_val = self.scenario["leak_sentinels"]["synthetic_secret"]

        for fault, expected in mutations:
            report = self.fault_reports[fault]
            with self.subTest(fault=fault):
                self.assertFalse(report.passed, f"mutated helper --fault {fault} unexpectedly passed")
                failed = [c for c in report.cases if not c.passed]
                self.assertGreaterEqual(len(failed), 1)
                self.assertEqual(
                    failed[0].diagnostic_code,
                    expected,
                    f"--fault {fault}: got {failed[0].diagnostic_code} ({failed[0].detail}), expected {expected}",
                )
                if failed[0].detail:
                    self.assertNotIn(sentinel_val, failed[0].detail)

    def _ready_session(
        self,
        *grants: str,
        manifest: dict | None = None,
    ) -> wire.WireSession:
        m = self.scenario["manifest"] if manifest is None else manifest
        g = list(grants)
        sess = wire.WireSession(self.registry, manifest=m, granted=g)
        hello = sess.build_host_hello(granted=g)
        sess.feed_frame("host_to_extension", hello)
        sess.feed_frame(
            "extension_to_host",
            {
                "v": 2,
                "type": "hello",
                "protocol_version": 2,
                "extension": {"id": m["id"], "version": m["version"]},
                "capabilities": g,
                "methods": hello["methods"],
            },
        )
        return sess

    def test_fix_credential_contract(self) -> None:
        # Registry pins mandatory credential name on needs-credential and mandatory detail on credential_expired.
        status_frame = next(f for f in self.registry["frames"] if f["name"] == "notify:status")
        self.assertNotIn("credential", status_frame["payload_schema"].get("optional_fields", []))
        self.assertIn("credential", status_frame["payload_schema"]["required_fields_for_state"]["needs-credential"])
        expired_err = next(e for e in self.registry["errors"] if e["code"] == "credential_expired")
        self.assertFalse(expired_err["detail_schema"].get("optional_on_secrets_get"))

        manifest = copy.deepcopy(self.scenario["manifest"])
        manifest["credentials"].append({
            "access": "disclose",
            "id": "acct-user-secret",
            "kind": "password",
            "label": "Account user password",
            "max_bytes": 64,
            "provision": "user",
            "purpose": "User-entered account secret",
            "required_for": [],
            "scope": "account",
            "service": "example-music",
        })
        manifest["credentials"].append({
            "access": "disclose",
            "id": "svc-active-key",
            "kind": "api-key",
            "label": "Active service key",
            "max_bytes": 32,
            "provision": "user",
            "purpose": "Pre-connection service credential",
            "required_for": [],
            "scope": "service",
            "service": "example-meta",
        })
        scope = {"connection": "conn-0001", "generation": 1}

        # Pre-connection reads succeed for both application and service credentials before connections.open.
        w_pre = self._ready_session("connections", "catalogue", "secrets", manifest=manifest)
        w_pre.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "app-api-key"}})
        w_pre.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": {"value": "ok-app", "revision": "r1"}})
        w_pre.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "svc-active-key"}})
        w_pre.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": {"value": "ok-svc", "revision": "r2"}})

        def assert_rejected(action, expected_code: str | None = None) -> None:
            with self.assertRaises(wire.WireViolation) as ctx:
                action()
            if expected_code is not None:
                self.assertEqual(ctx.exception.code, expected_code)

        # Unnamed and undeclared needs-credential status notifications fail.
        w = self._ready_session("connections", "catalogue", "secrets", manifest=manifest)
        assert_rejected(
            lambda: w.feed_frame("extension_to_host", {"v": 2, "type": "notify", "name": "status", "data": {**scope, "capability": "catalogue", "state": "needs-credential"}}),
            "WIRE_BAD_NOTIFY_SHAPE",
        )
        assert_rejected(
            lambda: w.feed_frame("extension_to_host", {"v": 2, "type": "notify", "name": "status", "data": {**scope, "capability": "catalogue", "state": "needs-credential", "credential": "undeclared-id"}}),
            "WIRE_BAD_NOTIFY_SHAPE",
        )
        assert_rejected(
            lambda: w.feed_frame("host_to_extension", {"v": 2, "type": "notify", "name": "credential.changed", "data": {"credential": "undeclared-id", "change": "revoked"}}),
            "WIRE_BAD_NOTIFY_SHAPE",
        )

        # Unscoped account secrets.get success fails.
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "session-token"}})
        assert_rejected(
            lambda: w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": {"value": "synthetic", "revision": "r1"}}),
            "WIRE_BAD_SCOPE_ECHO",
        )

        # Undeclared credential success and oversized/empty values fail.
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "no-such-cred"}})
        assert_rejected(
            lambda: w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": {"value": "x", "revision": "r1"}}),
            "WIRE_INVALID_CREDENTIAL_CONTRACT",
        )
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 3, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "svc-active-key"}})
        assert_rejected(
            lambda: w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 3, "result": {"value": "x" * 33, "revision": "r1"}}),
            "WIRE_BAD_PAYLOAD_SHAPE",
        )

        # credential_expired on secrets.get must carry both credential and revision and name the requested credential.
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 4, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "expired-token"}})
        assert_rejected(
            lambda: w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 4, "error": {"code": "credential_expired"}}),
            "WIRE_INVALID_ERROR_DETAIL",
        )
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 5, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "expired-token"}})
        assert_rejected(
            lambda: w.feed_frame(
                "host_to_extension",
                {"v": 2, "type": "reply", "id": 5, "error": {"code": "credential_expired", "credential": "app-api-key", "revision": "rev-1"}},
            ),
            "WIRE_INVALID_ERROR_DETAIL",
        )
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 6, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "expired-token"}})
        w.feed_frame(
            "host_to_extension",
            {"v": 2, "type": "reply", "id": 6, "error": {"code": "credential_expired", "credential": "expired-token", "revision": "rev-exp-1"}},
        )
        # Unscoped secrets.get for an account credential cannot fail with credential_expired.
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 7, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "session-token"}})
        assert_rejected(
            lambda: w.feed_frame(
                "host_to_extension",
                {"v": 2, "type": "reply", "id": 7, "error": {"code": "credential_expired", "credential": "session-token", "revision": "rev-1"}},
            ),
            "WIRE_BAD_SCOPE_ECHO",
        )

        # Sibling: service RPC and catalogue.hydrate per-ref credential errors bind to disclosed revisions and scope/grant.
        w_svc = self._ready_session("connections", "catalogue", "catalogue.hydrate", "actions", "secrets", manifest=manifest)
        w_svc.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "secrets.get", "deadline_ms": 4000, "params": {"credential": "app-api-key"}})
        w_svc.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": {"value": "ok-app", "revision": "rev-1"}})
        w_svc.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        assert_rejected(
            lambda: w_svc.feed_frame(
                "extension_to_host",
                {"v": 2, "type": "reply", "id": 1, "error": {"code": "credential_invalid", "credential": "app-api-key", "revision": "rev-unknown"}},
            ),
            "WIRE_INVALID_ERROR_DETAIL",
        )
        w_svc.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 2, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        w_svc.feed_frame(
            "extension_to_host",
            {"v": 2, "type": "reply", "id": 2, "error": {"code": "credential_invalid", "credential": "app-api-key", "revision": "rev-1"}},
        )
        ref1 = {"service": "example", "item": "recording", "key": "trk-1"}
        w_svc.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 3, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope, "refs": [ref1]}})
        assert_rejected(
            lambda: w_svc.feed_frame(
                "extension_to_host",
                {"v": 2, "type": "reply", "id": 3, "result": {**scope, "entries": [{"ref": ref1, "error": {"code": "credential_expired", "credential": "app-api-key", "revision": "rev-unknown"}}]}},
            ),
            "WIRE_INVALID_ERROR_DETAIL",
        )
        w_svc.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 4, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope, "refs": [ref1]}})
        w_svc.feed_frame(
            "extension_to_host",
            {"v": 2, "type": "reply", "id": 4, "result": {**scope, "entries": [{"ref": ref1, "error": {"code": "credential_expired", "credential": "app-api-key", "revision": "rev-1"}}]}},
        )
        w_svc.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 5, "method": "actions.invoke", "deadline_ms": 30000, "params": {"action": "menu-ping", "input": {}}})
        assert_rejected(
            lambda: w_svc.feed_frame(
                "extension_to_host",
                {"v": 2, "type": "reply", "id": 5, "error": {"code": "credential_invalid", "credential": "session-token", "revision": "rev-1"}},
            ),
            "WIRE_INVALID_ERROR_DETAIL",
        )
        w_nosec = self._ready_session("connections", "catalogue", manifest=manifest)
        w_nosec.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        assert_rejected(
            lambda: w_nosec.feed_frame(
                "extension_to_host",
                {"v": 2, "type": "reply", "id": 1, "error": {"code": "credential_invalid", "credential": "app-api-key", "revision": "rev-1"}},
            ),
            "WIRE_INVALID_ERROR_DETAIL",
        )

        # Helper writes (put and delete) to application, service, or user-provisioned account credentials cannot succeed.
        next_id = 8
        for method_name in ("secrets.put", "secrets.delete"):
            for cid, extra in (
                ("app-api-key", {}),
                ("svc-active-key", {}),
                ("acct-user-secret", scope),
            ):
                params = {"credential": cid, **extra}
                if method_name == "secrets.put":
                    params["value"] = "fake"
                w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": next_id, "method": method_name, "deadline_ms": 4000, "params": params})
                reply_res = {"revision": "r2", **extra} if method_name == "secrets.put" else {**extra}
                assert_rejected(
                    lambda rid=next_id, res=reply_res: w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": rid, "result": res}),
                    "WIRE_CREDENTIAL_WRITE_FORBIDDEN",
                )
                next_id += 1

        # Empty or oversized value on account+flow secrets.put cannot succeed.
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": next_id, "method": "secrets.put", "deadline_ms": 4000, "params": {**scope, "credential": "session-token", "value": ""}})
        assert_rejected(
            lambda rid=next_id: w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": rid, "result": {**scope, "revision": "r3"}}),
            "WIRE_BAD_PAYLOAD_SHAPE",
        )

    def test_fix_late_scope(self) -> None:
        scope1 = {"connection": "conn-0001", "generation": 1}
        scope2 = {"connection": "conn-0002", "generation": 1}

        # Direct reproducer: ordinary catalogue.page reply cannot succeed after connection.retired.
        w = self._ready_session("connections", "catalogue", "secrets", "accounts")
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope1})
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope1, "destination": "discover"}})
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 2, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope1, "destination": "discover"}})
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "secrets.get", "deadline_ms": 4000, "params": {**scope1, "credential": "session-token"}})
        w.feed_frame("host_to_extension", {"v": 2, "type": "notify", "name": "connection.retired", "data": scope1})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope1, "items": [], "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_RETIRED_SCOPE_REPLY")

        # Sibling: in-flight account secrets.get cannot succeed after retirement either.
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": {**scope1, "value": "late", "revision": "r1"}})
        self.assertEqual(ctx.exception.code, "WIRE_RETIRED_SCOPE_REPLY")

        # Stale error reply on the retired scope remains valid.
        w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 2, "error": {"code": "stale_connection"}})

        # Correlated accounts.switch receipt on retired scope is preserved once replacement connections.open succeeds.
        w2 = self._ready_session("connections", "catalogue", "accounts")
        w2.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w2.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope1})
        w2.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "accounts.switch", "deadline_ms": 15000, "params": {**scope1, "account_id": "acct-b", "switch_id": "sw-1"}})
        w2.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b", "switch_id": "sw-1"}})
        w2.feed_frame("host_to_extension", {"v": 2, "type": "notify", "name": "connection.retired", "data": scope1})
        w2.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": scope2})
        w2.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope1, "account_id": "acct-b", "switch_id": "sw-1"}})

        # Uncorrelated accounts.switch receipt (no replacement open) on retired scope is rejected.
        w3 = self._ready_session("connections", "accounts")
        w3.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w3.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope1})
        w3.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "accounts.switch", "deadline_ms": 15000, "params": {**scope1, "account_id": "acct-b", "switch_id": "sw-uncorr"}})
        w3.feed_frame("host_to_extension", {"v": 2, "type": "notify", "name": "connection.retired", "data": scope1})
        with self.assertRaises(wire.WireViolation) as ctx:
            w3.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope1, "account_id": "acct-b", "switch_id": "sw-uncorr"}})
        self.assertEqual(ctx.exception.code, "WIRE_SWITCH_CORRELATION")

    def test_fix_oversized_page(self) -> None:
        # Live smoke run rejects a page exceeding the declared manifest limit (100 < ceiling 200).
        report = self.fault_reports["oversized-page"]
        self.assertFalse(report.passed)
        self.assertEqual(report.cases[0].diagnostic_code, "WIRE_LIMIT_EXCEEDED")

        scope = {"connection": "conn-0001", "generation": 1}
        sample_item = {
            "ref": {"service": "example", "item": "recording", "key": "trk-1"},
            "subject_kind": "recording",
            "fields": {"title": "Song"},
        }

        # Sibling sweep: catalogue.{page,search,detail,hydrate}, playlists.{list,read}, actions, accounts, radio, library.
        w = self._ready_session(
            "connections", "catalogue", "catalogue.hydrate", "playlists.write",
            "actions", "accounts", "radio", "library.read",
        )
        # 1. catalogue.page > declared 100 fails; without manifest limit, > ceiling 200 fails.
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope, "items": [sample_item] * 101, "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        no_lim_manifest = copy.deepcopy(self.scenario["manifest"])
        no_lim_manifest.pop("limits", None)
        w_ceil = self._ready_session("connections", "catalogue", manifest=no_lim_manifest)
        w_ceil.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_ceil.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope, "items": [sample_item] * 201, "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        # 2. catalogue.search > declared 80 fails.
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 2, "method": "catalogue.search", "deadline_ms": 8000, "params": {**scope, "query": "a"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 2, "result": {**scope, "items": [sample_item] * 81, "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        # 3. catalogue.detail > declared 50 children and mismatched item ref fail.
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 3, "method": "catalogue.detail", "deadline_ms": 8000, "params": {**scope, "ref": sample_item["ref"]}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 3, "result": {**scope, "item": sample_item, "items": [sample_item] * 51, "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        wrong_ref_item = copy.deepcopy(sample_item)
        wrong_ref_item["ref"]["key"] = "other-key"
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 4, "method": "catalogue.detail", "deadline_ms": 8000, "params": {**scope, "ref": sample_item["ref"]}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 4, "result": {**scope, "item": wrong_ref_item, "items": [], "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_PAYLOAD_SHAPE")

        # 4. catalogue.hydrate count > declared 40, encoded refs bytes > declared 16384, and mismatched item.ref fail.
        too_many_refs = [{"service": "example", "item": "recording", "key": f"k-{i}"} for i in range(41)]
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 5, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope, "refs": too_many_refs}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        oversized_refs = [{"service": "example", "item": "recording", "key": f"{i}-" + ("a" * 500)} for i in range(35)]
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 6, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope, "refs": oversized_refs}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 7, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope, "refs": [sample_item["ref"]]}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 7, "result": {**scope, "entries": [{"ref": sample_item["ref"], "item": wrong_ref_item}]}})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_PAYLOAD_SHAPE")

        # 5. playlists.list (>500), playlists.read (>5000), actions.invoke (>5000 items or >1 KiB message), accounts.list (>500), radio.start (>500 tracks / >32 chips).
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 8, "method": "playlists.list", "deadline_ms": 8000, "params": dict(scope)})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 8, "result": {**scope, "playlists": [{"id": "p"}] * 501, "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 9, "method": "playlists.read", "deadline_ms": 30000, "params": {**scope, "playlist_id": "pl-1"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 9, "result": {**scope, "items": [{"item": "t", "occurrence_key": "k"}] * 5001, "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 10, "method": "actions.invoke", "deadline_ms": 30000, "params": {**scope, "action": "queue-collection", "input": {}}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 10, "result": {**scope, "kind": "enqueue", "items": [{"item": "t"}] * 5001, "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 11, "method": "actions.invoke", "deadline_ms": 30000, "params": {"action": "menu-ping", "input": {}}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 11, "result": {"kind": "message", "text": "m" * 1025}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 12, "method": "accounts.list", "deadline_ms": 15000, "params": dict(scope)})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 12, "result": {**scope, "accounts": [{"id": "a", "label": "A"}] * 501}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 13, "method": "radio.start", "deadline_ms": 8000, "params": {**scope, "seed": {"kind": "item", "id": "trk-1"}}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 13, "result": {**scope, "session_id": "s1", "tracks": [{"item": "t"}] * 501, "chips": []}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 14, "method": "radio.next", "deadline_ms": 8000, "params": {**scope, "session_id": "s1", "cursor": "c1"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 14, "result": {**scope, "session_id": "s1", "tracks": [], "chips": [{"id": "c"}] * 33}})
        self.assertEqual(ctx.exception.code, "WIRE_LIMIT_EXCEEDED")

    def test_fix_envelope_deadline_json(self) -> None:
        scope = {"connection": "conn-0001", "generation": 1}

        # 1. Non-standard JSON constants (NaN, Infinity, -Infinity) fail on raw lines and in-memory frames.
        w = self._ready_session("connections", "catalogue")
        for raw_bad in (
            b'{"v":2,"type":"log","extra":NaN}\n',
            b'{"v":2,"type":"log","extra":Infinity}\n',
            b'{"v":2,"type":"log","extra":-Infinity}\n',
        ):
            with self.assertRaises(wire.WireViolation) as ctx:
                w.feed_raw_line("extension_to_host", raw_bad)
            self.assertEqual(ctx.exception.code, "WIRE_INVALID_JSON")
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "log", "extra": float("nan")})
        self.assertEqual(ctx.exception.code, "WIRE_INVALID_JSON")

        # Strict integer check rejects float 2.0 or bool in v / protocol_version.
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2.0, "type": "log"})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_PROTOCOL_VERSION")

        # 2. Exact row deadlines enforced across H->E and E->H methods (8001 > 8000, 4001 > 4000, 2001 > 2000).
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8001, "params": {**scope, "destination": "discover"}})
        self.assertEqual(ctx.exception.code, "WIRE_INVALID_DEADLINE")

        w_lease = self._ready_session("connections", "media.resolve", "lease")
        with self.assertRaises(wire.WireViolation) as ctx:
            w_lease.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "lease.check", "deadline_ms": 4001, "params": {**scope, "lease": "l1", "occurrence": "o1"}})
        self.assertEqual(ctx.exception.code, "WIRE_INVALID_DEADLINE")
        with self.assertRaises(wire.WireViolation) as ctx:
            w_lease.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "lease.release", "deadline_ms": 2001, "params": {**scope, "lease": "l1", "occurrence": "o1"}})
        self.assertEqual(ctx.exception.code, "WIRE_INVALID_DEADLINE")

        # FakeHost.send_request also enforces row deadlines.
        fh = fake_host.FakeHost(self.registry, self.scenario["manifest"], [], granted=["connections", "catalogue"], scenario=self.scenario)
        try:
            with self.assertRaises(wire.WireViolation) as ctx:
                fh.send_request("catalogue.page", {**scope, "destination": "discover"}, deadline_ms=8001)
            self.assertEqual(ctx.exception.code, "WIRE_INVALID_DEADLINE")
        finally:
            fh.cleanup()

        # 3. Conditional scopes: when_connections_granted requires scope iff connections is granted.
        w_radio = self._ready_session("connections", "radio")
        with self.assertRaises(wire.WireViolation) as ctx:
            w_radio.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "radio.start", "deadline_ms": 8000, "params": {}})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_SCOPE_ECHO")

        w_radio_noconn = self._ready_session("radio")
        with self.assertRaises(wire.WireViolation) as ctx:
            w_radio_noconn.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "radio.start", "deadline_ms": 8000, "params": dict(scope)})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_SCOPE_ECHO")

        # Conditional actions.invoke: catalogue-placed action requires scope and catalogue+connections grants.
        w_act = self._ready_session("connections", "catalogue", "actions")
        with self.assertRaises(wire.WireViolation) as ctx:
            w_act.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "actions.invoke", "deadline_ms": 30000, "params": {"action": "queue-collection", "input": {}}})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_SCOPE_ECHO")

        # 4. Live capability prerequisite checks on hello (e.g., catalogue without connections, lease without media.resolve).
        for bad_grants in (["catalogue"], ["lease"], ["catalogue.hydrate", "connections"], ["library.files"]):
            ws_bad = wire.WireSession(self.registry, manifest=self.scenario["manifest"], granted=bad_grants)
            with self.assertRaises(wire.WireViolation) as ctx:
                ws_bad.feed_frame("host_to_extension", ws_bad.build_host_hello(granted=bad_grants))
            self.assertEqual(ctx.exception.code, "WIRE_HELLO_MISMATCH")

        # Root status forbids scope; library.read without library.files rejects locator disclosure.
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "notify", "name": "status", "data": {**scope, "state": "ready"}})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_SCOPE_ECHO")

        w_lib = self._ready_session("connections", "library.read")
        w_lib.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "library.read", "deadline_ms": 4000, "params": {**scope, "query": "sources", "include_file_locators": True}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_lib.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": {**scope, "revision": "r1", "items": [{"locator": "/a"}], "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_METHOD_NOT_NEGOTIATED")

    def test_fix_account_credentials(self) -> None:
        host = fake_host.FakeHost(
            self.registry,
            self.scenario["manifest"],
            [],
            granted=["connections", "secrets"],
            scenario=self.scenario,
        )
        try:
            host._send_frame = lambda msg: None  # type: ignore[method-assign]
            _, a = host._serve_connections_open({"account": "acct-a"})
            assert a is not None
            host.active_connection = a
            a_params = {"credential": "session-token", "connection": a[0], "generation": a[1]}
            put_a = host._serve_secrets_put({**a_params, "value": "only-account-a"})
            self.assertIn("result", put_a)

            _, b = host._serve_connections_open({"account": "acct-b"})
            assert b is not None
            host.active_connection = b
            b_params = {"credential": "session-token", "connection": b[0], "generation": b[1]}
            # Account B must not inherit A's value or any shared default fallback.
            get_b_initial = host._serve_secrets_get(b_params)
            self.assertEqual(get_b_initial.get("error", {}).get("code"), "secret_missing")
            # Deleting on B when B has no record fails with secret_missing and leaves A untouched.
            del_b_empty = host._serve_secrets_delete(b_params)
            self.assertEqual(del_b_empty.get("error", {}).get("code"), "secret_missing")

            # Account B stores its own isolated value.
            put_b = host._serve_secrets_put({**b_params, "value": "only-account-b"})
            self.assertIn("result", put_b)
            self.assertEqual(host._serve_secrets_get(b_params)["result"]["value"], "only-account-b")

            # Reopening account A yields gen 2, retains A's own value, and deletes only A's record.
            _, a2 = host._serve_connections_open({"account": "acct-a"})
            assert a2 is not None
            host.active_connection = a2
            a2_params = {"credential": "session-token", "connection": a2[0], "generation": a2[1]}
            self.assertEqual(host._serve_secrets_get(a_params).get("error", {}).get("code"), "stale_connection")
            self.assertEqual(host._serve_secrets_get(a2_params)["result"]["value"], "only-account-a")
            self.assertIn("result", host._serve_secrets_delete(a2_params))
            self.assertEqual(host._serve_secrets_get(a2_params).get("error", {}).get("code"), "secret_missing")

            # Account B still holds its own value after A deleted its record.
            _, b2 = host._serve_connections_open({"account": "acct-b"})
            assert b2 is not None
            host.active_connection = b2
            b2_params = {"credential": "session-token", "connection": b2[0], "generation": b2[1]}
            self.assertEqual(host._serve_secrets_get(b2_params)["result"]["value"], "only-account-b")
        finally:
            host.cleanup()

    def test_fix_wrong_switch(self) -> None:
        # Live connections phase rejects a helper opening the wrong account / switch_id.
        report = self.fault_reports["wrong-switch"]
        self.assertFalse(report.passed)

        # Wire-level correlation rejects wrong account or wrong switch_id on replacement open and switch receipt.
        scope1 = {"connection": "conn-0001", "generation": 1}
        scope2 = {"connection": "conn-0002", "generation": 1}
        w = self._ready_session("connections", "accounts")
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope1})
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "accounts.switch", "deadline_ms": 15000, "params": {**scope1, "account_id": "acct-b", "switch_id": "sw-expected"}})
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "wrong-account", "switch_id": "sw-expected"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": scope2})
        self.assertEqual(ctx.exception.code, "WIRE_SWITCH_CORRELATION")

        # Correlated open succeeds, then mismatched account_id in switch receipt is rejected.
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 3, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b", "switch_id": "sw-expected"}})
        w.feed_frame("host_to_extension", {"v": 2, "type": "notify", "name": "connection.retired", "data": scope1})
        w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 3, "result": scope2})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope1, "account_id": "wrong-account", "switch_id": "sw-expected"}})
        self.assertEqual(ctx.exception.code, "WIRE_SWITCH_CORRELATION")

        # Switch replacement cannot reuse account A's live scope or connection id, and valid switch retires old pin.
        w_reuse = self._ready_session("connections", "accounts")
        w_reuse.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w_reuse.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope1})
        w_reuse.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "accounts.switch", "deadline_ms": 15000, "params": {**scope1, "account_id": "acct-b", "switch_id": "sw-reuse"}})
        w_reuse.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b", "switch_id": "sw-reuse"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_reuse.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": scope1})
        self.assertIn(ctx.exception.code, ("WIRE_RETIRED_SCOPE_REPLY", "WIRE_SWITCH_CORRELATION"))

        # Reusing account A's connection id with a higher generation for account B during a switch is also rejected.
        w_reuse.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 3, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b", "switch_id": "sw-reuse"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_reuse.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 3, "result": {"connection": "conn-0001", "generation": 2}})
        self.assertEqual(ctx.exception.code, "WIRE_SWITCH_CORRELATION")

        # Valid replacement retires A's old pin even without an intervening connection.retired frame.
        w_retire = self._ready_session("connections", "accounts", "catalogue")
        w_retire.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w_retire.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope1})
        w_retire.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope1, "destination": "discover"}})
        w_retire.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 2, "method": "accounts.switch", "deadline_ms": 15000, "params": {**scope1, "account_id": "acct-b", "switch_id": "sw-retire"}})
        w_retire.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b", "switch_id": "sw-retire"}})
        w_retire.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": scope2})
        w_retire.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 2, "result": {**scope1, "account_id": "acct-b", "switch_id": "sw-retire"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_retire.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope1, "items": [], "next": None}})
        self.assertEqual(ctx.exception.code, "WIRE_RETIRED_SCOPE_REPLY")

        # Sibling ordinary reopen path: reusing active scope or binding another account to an existing connection fails.
        w_reopen = self._ready_session("connections")
        w_reopen.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w_reopen.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope1})
        w_reopen.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_reopen.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": scope1})
        self.assertEqual(ctx.exception.code, "WIRE_RETIRED_SCOPE_REPLY")
        w_reopen.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 3, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
        w_reopen.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 3, "result": {"connection": "conn-0001", "generation": 2}})
        w_reopen.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 4, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_reopen.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 4, "result": {"connection": "conn-0001", "generation": 3}})
        self.assertEqual(ctx.exception.code, "WIRE_BAD_SCOPE_ECHO")

    def test_fix_stderr_split(self) -> None:
        # Sentinel spanning the 4096-byte read boundary AND after the 64 KiB diagnostic buffer fills.
        rep_split = self.fault_reports["leak-stderr-split"]
        rep_post_cap = self.fault_reports["leak-stderr-post-cap"]

        for label, rep in (("split", rep_split), ("post_cap", rep_post_cap)):
            with self.subTest(case=label):
                self.assertFalse(rep.passed)
                self.assertEqual(rep.cases[0].diagnostic_code, "WIRE_SECRET_LEAK")

    def test_fix_report_leak(self) -> None:
        sentinel = self.scenario["leak_sentinels"]["synthetic_secret"]
        report = self.fault_reports["leak-invalid-v"]
        self.assertFalse(report.passed)
        serialized = json.dumps([
            {"code": v.diagnostic_code, "method": v.method, "detail": v.detail}
            for v in report.cases
        ])
        self.assertNotIn(sentinel, serialized)
        self.assertEqual(report.cases[0].detail, report.cases[0].diagnostic_code)

        # Sweep diagnostic paths in WireSession: helper-controlled fields must never echo into WireViolation.message.
        scope = {"connection": "conn-0001", "generation": 1}
        w = self._ready_session("connections", "catalogue", "media.resolve")
        probes = [
            lambda: w.feed_frame("extension_to_host", {"v": sentinel, "type": "log"}),
            lambda: w.feed_frame("extension_to_host", {"v": 2, "type": sentinel}),
            lambda: w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": sentinel, "method": "connections.open", "deadline_ms": 4000, "params": {}}),
            lambda: w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": sentinel, "deadline_ms": 4000, "params": {}}),
            lambda: w.feed_frame("extension_to_host", {"v": 2, "type": "notify", "name": sentinel, "data": {}}),
        ]
        for idx, probe in enumerate(probes):
            with self.subTest(probe=idx):
                with self.assertRaises(wire.WireViolation) as ctx:
                    probe()
                self.assertNotIn(sentinel, ctx.exception.message)

        # Error replies with sentinel in code, connection, or retry_after_ms must not echo sentinel.
        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "error": {"code": sentinel}})
        self.assertNotIn(sentinel, ctx.exception.message)

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 2, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 2, "error": {"code": "rate_limited", "retry_after_ms": sentinel}})
        self.assertNotIn(sentinel, ctx.exception.message)

        w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 3, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope, "destination": "discover"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 3, "error": {"code": "busy", "connection": sentinel, "generation": 1}})
        self.assertNotIn(sentinel, ctx.exception.message)

    def test_fix_reverse_noop(self) -> None:
        # Both a no-op reverse suite and a no-op library.files omission trigger must fail auth_secrets_library.
        rep_suite = self.fault_reports["reverse-noop"]
        rep_omit = self.fault_reports["omit-locator-noop"]

        self.assertFalse(rep_suite.passed)
        self.assertEqual(rep_suite.cases[0].diagnostic_code, "CASE_REVERSE_COVERAGE")
        self.assertFalse(rep_omit.passed)
        self.assertEqual(rep_omit.cases[0].diagnostic_code, "CASE_OMIT_LIB_FILES_UNOBSERVED")

    def test_fix_zero_cases(self) -> None:
        eng = runner.ConformanceRunner(
            registry=self.registry,
            manifest=self.scenario["manifest"],
            argv=[sys.executable, "-IB", str(FAKE_HELPER_PATH)],
            scenario=self.scenario,
            net_sandbox="none",
        )
        rep_phase = eng.run(mode="full", phase_filter="no-such-phase")
        self.assertFalse(rep_phase.passed)
        self.assertIn("RUNNER_UNKNOWN_PHASE", rep_phase.coverage_errors)

        rep_case = eng.run(mode="full", case_filter="no-such-case")
        self.assertFalse(rep_case.passed)
        self.assertIn("RUNNER_UNKNOWN_CASE", rep_case.coverage_errors)

        rep_empty = eng.run(mode="full", phase_filter="smoke", case_filter="connections_and_accounts")
        self.assertFalse(rep_empty.passed)
        self.assertIn("RUNNER_ZERO_CASES_SELECTED", rep_empty.coverage_errors)

        rep_smoke_mismatch = eng.run(mode="smoke", phase_filter="connections")
        self.assertFalse(rep_smoke_mismatch.passed)
        self.assertIn("RUNNER_UNKNOWN_PHASE", rep_smoke_mismatch.coverage_errors)

    def test_fix_eof_crash(self) -> None:
        # Live smoke run must fail when helper exits nonzero on stdin EOF.
        report = self.fault_reports["eof-crash"]
        self.assertFalse(report.passed)
        self.assertEqual(report.cases[0].diagnostic_code, "HOST_NONZERO_EXIT")

        # Unexpected exception in async stderr reader propagates to violations.
        host = fake_host.FakeHost(
            self.registry,
            self.scenario["manifest"],
            [],
            granted=["connections"],
            scenario=self.scenario,
        )
        try:
            class _BrokenPipe:
                def read(self, _n: int) -> bytes:
                    raise RuntimeError("synthetic reader failure")

            class _FakeProc:
                stderr = _BrokenPipe()

            host._proc = _FakeProc()  # type: ignore[assignment]
            host._read_stderr_loop()
            self.assertEqual(len(host.violations), 1)
            self.assertEqual(host.violations[0].code, "HOST_READER_FAILURE")
        finally:
            host._proc = None
            host.cleanup()

    def test_fix_environment(self) -> None:
        with tempfile.TemporaryDirectory(prefix="muzaiten-s2-env-parity-") as tmp:
            env, paths = fake_host.build_filtered_env(
                Path(tmp),
                base_env={
                    "HOME": "/forbidden-home",
                    "PATH": "/usr/bin",
                    "LANG": "C.UTF-8",
                    "LC_ALL": "C.UTF-8",
                    "DISPLAY": ":99",
                    "WAYLAND_DISPLAY": "wayland-9",
                    "XDG_CURRENT_DESKTOP": "synthetic-desktop",
                    "XDG_SESSION_TYPE": "wayland",
                    "XDG_CONFIG_DIRS": "/synthetic/config",
                    "XDG_CONFIG_HOME": "/forbidden-config",
                    "XDG_DATA_HOME": "/forbidden-data",
                    "XDG_STATE_HOME": "/forbidden-state",
                    "XDG_CACHE_HOME": "/forbidden-cache",
                    "XDG_RUNTIME_DIR": "/forbidden-runtime",
                    "FAKE_TOKEN": "synthetic",
                    "MUZAITEN_STATE_ROOT": "/forbidden-state-root",
                },
            )
            self.assertEqual(env.get("XDG_CURRENT_DESKTOP"), "synthetic-desktop")
            self.assertEqual(env.get("XDG_SESSION_TYPE"), "wayland")
            self.assertEqual(env.get("XDG_CONFIG_DIRS"), "/synthetic/config")
            self.assertEqual(env.get("LC_ALL"), "C.UTF-8")
            self.assertEqual(env.get("DISPLAY"), ":99")
            self.assertEqual(env.get("WAYLAND_DISPLAY"), "wayland-9")
            self.assertEqual(env["HOME"], str(paths["home"]))
            self.assertEqual(env["XDG_CONFIG_HOME"], str(paths["xdg_config"]))
            self.assertEqual(env["XDG_DATA_HOME"], str(paths["xdg_data"]))
            self.assertEqual(env["XDG_STATE_HOME"], str(paths["xdg_state"]))
            self.assertEqual(env["XDG_CACHE_HOME"], str(paths["xdg_cache"]))
            self.assertEqual(env["XDG_RUNTIME_DIR"], str(paths["xdg_runtime"]))
            self.assertNotIn("FAKE_TOKEN", env)
            self.assertNotIn("MUZAITEN_STATE_ROOT", env)

    def test_fix_shutdown_write(self) -> None:
        (entered_ok, finished_ok, shutdown_error), (done_ok, req_error) = self._shutdown_write_results
        self.assertTrue(entered_ok, "reverse reply writer did not enter stdin.write")
        self.assertTrue(
            finished_ok,
            "shutdown did not arm the EOF timer while a pipe write was blocked",
        )
        self.assertEqual(len(shutdown_error), 1)
        self.assertIsInstance(shutdown_error[0], wire.WireViolation)
        assert isinstance(shutdown_error[0], wire.WireViolation)
        self.assertEqual(shutdown_error[0].code, "HOST_EOF_SHUTDOWN_TIMEOUT")

        self.assertTrue(done_ok, "send_request hung on a non-reading helper pipe")
        self.assertEqual(len(req_error), 1)
        self.assertIsInstance(req_error[0], wire.WireViolation)
        assert isinstance(req_error[0], wire.WireViolation)
        self.assertEqual(req_error[0].code, "HOST_WRITE_TIMEOUT")

    def test_undelivered_connection_reply_is_not_kept(self) -> None:
        old_scope = ("conn-0001", 1)
        host = fake_host.FakeHost(
            self.registry,
            self.scenario["manifest"],
            [],
            granted=["connections"],
            scenario=self.scenario,
        )
        host.session = self._ready_session("connections")
        session = host.session
        process = subprocess.Popen([sys.executable, "-IB", "-c", ""], stdin=subprocess.PIPE, bufsize=0)
        host._proc = process
        try:
            process.wait(timeout=10)
            session.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}})
            session.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": {"connection": old_scope[0], "generation": old_scope[1]}})
            session.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b"}})

            with self.assertRaises(BrokenPipeError):
                host._send_frame({"v": 2, "type": "reply", "id": 2, "result": {"connection": "conn-0002", "generation": 1}})

            self.assertEqual(session.active_scope, old_scope)
            self.assertEqual(session.retired_scopes, set())
            self.assertEqual(session.connection_accounts, {"conn-0001": "acct-a"})
            self.assertEqual(session.connection_generations, {"conn-0001": 1})
        finally:
            host._proc = None
            process.stdin.close()
            host.cleanup()

    def test_fix_auth_continuation(self) -> None:
        rep_noop = self.fault_reports["auth-continue-noop"]
        rep_no_lb = self.fault_reports["auth-continue-no-loopback"]
        rep_missing_handle = self.fault_reports["auth-missing-loopback-handle"]

        self.assertFalse(rep_noop.passed, "continuing auth.answer without a next interaction must fail")
        self.assertEqual(rep_noop.cases[0].diagnostic_code, "CASE_AUTH_CONTINUATION_MISSING")
        self.assertFalse(rep_no_lb.passed, "second interaction without loopback form must fail form coverage")
        self.assertEqual(rep_no_lb.cases[0].diagnostic_code, "CASE_AUTH_FORMS_COVERAGE")
        self.assertFalse(rep_missing_handle.passed, "loopback-wait without loopback handle must fail")
        self.assertEqual(rep_missing_handle.cases[0].diagnostic_code, "CASE_LOOPBACK_MISSING")

    def _require_open_descriptor_limit(self, needed: int) -> None:
        # The witness holds descriptors past 1050; raise the soft limit to the hard limit's allowance for this test only.
        soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
        if soft == resource.RLIM_INFINITY or soft >= needed:
            return
        if hard != resource.RLIM_INFINITY and hard < needed:
            self.skipTest(f"RLIMIT_NOFILE hard limit {hard} is below the {needed} descriptors this witness holds")
        resource.setrlimit(resource.RLIMIT_NOFILE, (needed, hard))
        self.addCleanup(resource.setrlimit, resource.RLIMIT_NOFILE, (soft, hard))

    def test_fix_high_fd(self) -> None:
        # Launch the real helper while the parent holds descriptors above 1024 (both wakeup pipe and stdin > 1024).
        self._require_open_descriptor_limit(1200)
        host: fake_host.FakeHost | None = None
        held: list[int] = []
        with open(os.devnull, "rb") as source:
            try:
                while not held or held[-1] < 1050:
                    held.append(os.dup(source.fileno()))
                host = fake_host.FakeHost(
                    self.registry,
                    self.scenario["manifest"],
                    [sys.executable, "-IB", str(FAKE_HELPER_PATH)],
                    granted=[],
                    scenario=self.scenario,
                )
                hello = host.start()
                self.assertEqual(hello["protocol_version"], 2)
                assert host._proc is not None and host._proc.stdin is not None
                self.assertGreater(host._proc.stdin.fileno(), 1024)
                assert host._wake_r is not None and host._wake_r > 1024
                host.shutdown()
            finally:
                if host is not None:
                    host.cleanup()
                for fd in held:
                    os.close(fd)

        # Isolate stdin_high (low wake_r, high stdin) and wake_high (high wake_r, low stdin) on real pipes.
        for mode in ("stdin_high", "wake_high"):
            with self.subTest(mode=mode):
                ihost: fake_host.FakeHost | None = None
                iheld: list[int] = []
                r_fd = w_fd = -1
                with open(os.devnull, "rb") as source:
                    try:
                        if mode == "stdin_high":
                            ihost = fake_host.FakeHost(
                                self.registry,
                                self.scenario["manifest"],
                                [],
                                granted=[],
                                scenario=self.scenario,
                            )
                        while not iheld or iheld[-1] < 1050:
                            iheld.append(os.dup(source.fileno()))
                        if ihost is None:
                            ihost = fake_host.FakeHost(
                                self.registry,
                                self.scenario["manifest"],
                                [],
                                granted=[],
                                scenario=self.scenario,
                            )
                        if mode == "wake_high":
                            for fd in iheld:
                                os.close(fd)
                            iheld.clear()
                        r_fd, w_fd = os.pipe()
                        assert ihost._wake_r is not None
                        if mode == "stdin_high":
                            self.assertGreater(w_fd, 1024)
                            self.assertLess(ihost._wake_r, 1024)
                        else:
                            self.assertGreater(ihost._wake_r, 1024)
                            self.assertLess(w_fd, 1024)
                        writer = os.fdopen(w_fd, "wb", buffering=0)
                        w_fd = -1
                        try:
                            ihost._write_all_bounded(writer, b"isolated-high-fd\n", time.monotonic() + 2.0)
                        finally:
                            writer.close()
                        self.assertEqual(os.read(r_fd, 64), b"isolated-high-fd\n")
                    finally:
                        if w_fd >= 0:
                            os.close(w_fd)
                        if r_fd >= 0:
                            os.close(r_fd)
                        if ihost is not None:
                            ihost.cleanup()
                        for fd in iheld:
                            os.close(fd)

        # Buffered flush path also works when both wakeup pipe and write pipe exceed FD_SETSIZE.
        held: list[int] = []
        host = None
        r_fd = w_fd = -1
        with open(os.devnull, "rb") as source:
            try:
                while not held or held[-1] < 1050:
                    held.append(os.dup(source.fileno()))
                host = fake_host.FakeHost(
                    self.registry,
                    self.scenario["manifest"],
                    [],
                    granted=[],
                    scenario=self.scenario,
                )
                r_fd, w_fd = os.pipe()
                self.assertGreater(w_fd, 1024)
                assert host._wake_r is not None and host._wake_r > 1024
                os.set_blocking(w_fd, False)
                flush_blocked = threading.Event()
                drained = bytearray()

                class _FillingBufferedWriter(io.BufferedWriter):
                    def write(self, b):  # type: ignore[override]
                        written = super().write(b)
                        # Fill the OS pipe before flush() so flush() deterministically hits BlockingIOError.
                        while True:
                            try:
                                os.write(w_fd, b"x" * 65536)
                            except BlockingIOError:
                                break
                        return written

                    def flush(self) -> None:
                        try:
                            super().flush()
                        except BlockingIOError:
                            flush_blocked.set()
                            raise

                def reader_fn() -> None:
                    if flush_blocked.wait(timeout=2.0):
                        while True:
                            chunk = os.read(r_fd, 65536)
                            if not chunk:
                                break
                            drained.extend(chunk)

                reader = threading.Thread(target=reader_fn, daemon=True)
                reader.start()
                raw_writer = io.FileIO(w_fd, mode="wb", closefd=False)
                buf_writer = _FillingBufferedWriter(raw_writer, buffer_size=8192)
                payload = b"buffered-high-fd\n"
                try:
                    host._write_all_bounded(buf_writer, payload, time.monotonic() + 2.0)
                finally:
                    buf_writer.close()
                    os.close(w_fd)
                    w_fd = -1
                reader.join(timeout=2.0)
                self.assertTrue(flush_blocked.is_set(), "buffered flush path did not exercise BlockingIOError wait")
                self.assertTrue(drained.endswith(payload))
            finally:
                if w_fd >= 0:
                    os.close(w_fd)
                if r_fd >= 0:
                    os.close(r_fd)
                if host is not None:
                    host.cleanup()
                for fd in held:
                    os.close(fd)

    def test_fix_timeout_reply(self) -> None:
        # Direct reproducer: connections.open held past its reverse deadline must deliver typed timeout on a writable pipe.
        host = fake_host.FakeHost(
            self.registry,
            self.scenario["manifest"],
            [],
            granted=["connections"],
            scenario=self.scenario,
        )
        r_fd, w_fd = os.pipe()
        reader = os.fdopen(r_fd, "rb")
        host._proc = SimpleNamespace(stdin=os.fdopen(w_fd, "wb", buffering=0))  # type: ignore[assignment]
        try:
            host.session = self._ready_session("connections")
            req = {
                "v": 2,
                "type": "request",
                "id": 1,
                "deadline_ms": 10,
                "method": "connections.open",
                "params": {"account": "acct-a", "name": "A"},
            }
            host.session.feed_frame("extension_to_host", req)
            host.connections_open_gate = threading.Event()
            host._handle_reverse_rpc(req)
            host._proc.stdin.close()
            data = reader.read()
            self.assertTrue(data, "expected timeout reply frame on writable pipe")
            self.assertEqual(json.loads(data)["error"]["code"], "timeout")
            self.assertEqual(host.violations, [])
        finally:
            reader.close()
            host._proc = None
            host.cleanup()

        # Sibling sweep: every reverse method sharing _handle_reverse_rpc delivers typed timeout after rev_deadline expires.
        scope = {"connection": "conn-0001", "generation": 1}
        reverse_cases: list[tuple[str, str, dict]] = [
            ("secrets.get", "_serve_secrets_get", {"credential": "app-api-key"}),
            ("secrets.put", "_serve_secrets_put", {**scope, "credential": "session-token", "value": "tok"}),
            ("secrets.delete", "_serve_secrets_delete", {**scope, "credential": "session-token"}),
            ("auth.interaction", "_serve_auth_interaction", {**scope, "flow": "fl-1", "kind": "confirm", "purpose": "Confirm"}),
            ("library.read", "_serve_library_read", {**scope, "query": "sources"}),
            ("library.command", "_serve_library_command", {**scope, "operation_id": "op-1", "command": "enqueue", "expected_revision": "lib-rev-1", "args": {"items": ["trk-1"]}}),
        ]
        grants = ["connections", "secrets", "auth.interaction", "library.read", "library.command"]
        real_monotonic = fake_host.time.monotonic
        offset = 0.0

        def fake_monotonic() -> float:
            return real_monotonic() + offset

        fake_host.time.monotonic = fake_monotonic  # type: ignore[assignment]
        try:
            for method, handler_attr, params in reverse_cases:
                with self.subTest(method=method):
                    shost = fake_host.FakeHost(
                        self.registry,
                        self.scenario["manifest"],
                        [],
                        granted=grants,
                        scenario=self.scenario,
                    )
                    sr_fd, sw_fd = os.pipe()
                    sreader = os.fdopen(sr_fd, "rb")
                    shost._proc = SimpleNamespace(stdin=os.fdopen(sw_fd, "wb", buffering=0))  # type: ignore[assignment]
                    try:
                        shost.session = self._ready_session(*grants)
                        shost.session.feed_frame(
                            "extension_to_host",
                            {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a"}},
                        )
                        shost.session.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope})
                        shost.active_connection = (scope["connection"], scope["generation"])
                        shost._conn_to_account[scope["connection"]] = "acct-a"
                        shost.active_flow = "fl-1"

                        orig_handler = getattr(shost, handler_attr)

                        def slow_handler(p, _orig=orig_handler):
                            nonlocal offset
                            offset += 0.05
                            return _orig(p)

                        setattr(shost, handler_attr, slow_handler)
                        req = {
                            "v": 2,
                            "type": "request",
                            "id": 2,
                            "deadline_ms": 10,
                            "method": method,
                            "params": params,
                        }
                        shost.session.feed_frame("extension_to_host", req)
                        shost._handle_reverse_rpc(req)
                        shost._proc.stdin.close()
                        raw = sreader.read()
                        self.assertTrue(raw, f"{method} dropped timeout reply on writable pipe")
                        parsed = json.loads(raw)
                        self.assertEqual(parsed["id"], 2)
                        self.assertEqual(parsed["error"]["code"], "timeout")
                        self.assertEqual(shost.violations, [])
                    finally:
                        sreader.close()
                        shost._proc = None
                        shost.cleanup()
        finally:
            fake_host.time.monotonic = real_monotonic  # type: ignore[assignment]

    def test_fix_auth_delay(self) -> None:
        # Default continuation bound is derived from the registry's auth deadlines (8 s within 300 s flow), not hardcoded 500 ms.
        eng = runner.ConformanceRunner(
            registry=self.registry,
            manifest=self.scenario["manifest"],
            argv=[sys.executable, "-IB", str(FAKE_HELPER_PATH)],
            scenario=self.scenario,
            net_sandbox="none",
        )
        self.assertEqual(eng._auth_continuation_bounds({}), (8.0, 300.0, 16))
        self.assertEqual(eng._auth_continuation_bounds({"continue_timeout_ms": None}), (8.0, 300.0, 16))
        self.assertEqual(eng._auth_continuation_bounds({"continue_timeout_ms": 2000}), (2.0, 300.0, 16))
        self.assertEqual(eng._auth_continuation_bounds({"continue_timeout_ms": 500000}), (300.0, 300.0, 16))

        # With no scenario override and a cloned registry declaring 60 ms auth deadline, a non-continuing helper fails within that bound.
        rep_reg_default = self.fault_reports["auth-continue-noop-registry-default"]
        self.assertFalse(rep_reg_default.passed)
        self.assertEqual(rep_reg_default.cases[0].diagnostic_code, "CASE_AUTH_CONTINUATION_MISSING")
        self.assertLess(rep_reg_default.cases[0].duration_ms, 500.0)

        # FakeHost.wait_next_auth_interaction defaults to the registry bound: tolerates >750 ms delay and fails past 8 s.
        host = fake_host.FakeHost(
            self.registry,
            self.scenario["manifest"],
            [],
            granted=["connections", "auth.interaction"],
            scenario=self.scenario,
        )
        try:
            self.assertEqual(host._default_auth_continuation_timeout_s(), 8.0)
            clock = [100.0]
            real_monotonic = fake_host.time.monotonic
            fake_host.time.monotonic = lambda: clock[0]  # type: ignore[assignment]
            try:
                orig_wait = host._cond.wait
                step = [0]

                def advance_then_deliver(timeout=None):
                    step[0] += 1
                    if step[0] == 1:
                        # Advance 750 ms past continue=true; must not expire under the 8 s registry default.
                        clock[0] += 0.75
                        host.auth_interactions.append(
                            {"flow": "fl-1", "kind": "loopback-wait", "params": {}, "reply": {"ticket": "tkt-2"}}
                        )
                    return True

                host._cond.wait = advance_then_deliver  # type: ignore[method-assign]
                try:
                    item = host.wait_next_auth_interaction({"tkt-1"}, flow="fl-1")
                    self.assertEqual(item["reply"]["ticket"], "tkt-2")

                    # Without another ticket, advancing past the declared 8 s bound raises CASE_AUTH_CONTINUATION_MISSING.
                    def advance_past_bound(timeout=None):
                        clock[0] += 8.5
                        return False

                    host._cond.wait = advance_past_bound  # type: ignore[method-assign]
                    with self.assertRaises(wire.WireViolation) as ctx:
                        host.wait_next_auth_interaction({"tkt-1", "tkt-2"}, flow="fl-1")
                    self.assertEqual(ctx.exception.code, "CASE_AUTH_CONTINUATION_MISSING")
                finally:
                    host._cond.wait = orig_wait  # type: ignore[method-assign]
            finally:
                fake_host.time.monotonic = real_monotonic  # type: ignore[assignment]
        finally:
            host.cleanup()

    def test_fix_phantom_credential_revision(self) -> None:
        scope_a1 = {"connection": "conn-0001", "generation": 1}
        scope_b1 = {"connection": "conn-0002", "generation": 1}
        scope_a2 = {"connection": "conn-0001", "generation": 2}
        ref1 = {"service": "example", "item": "recording", "key": "trk-1"}

        # 1. Undisclosed account and application revisions fail on both service RPC and catalogue.hydrate per-ref errors.
        w = self._ready_session("connections", "catalogue", "catalogue.hydrate", "secrets")
        w.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a", "name": "A"}})
        w.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope_a1})

        req_id = 1
        for cred, code in (
            ("session-token", "credential_invalid"),
            ("session-token", "credential_expired"),
            ("app-api-key", "credential_invalid"),
            ("app-api-key", "credential_expired"),
        ):
            with self.subTest(surface="service_rpc", cred=cred, code=code):
                w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": req_id, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope_a1, "destination": "discover"}})
                with self.assertRaises(wire.WireViolation) as ctx:
                    w.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": req_id, "error": {"code": code, "credential": cred, "revision": "never-disclosed"}})
                self.assertEqual(ctx.exception.code, "WIRE_INVALID_ERROR_DETAIL")
                req_id += 1

            with self.subTest(surface="hydrate_per_ref", cred=cred, code=code):
                w.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": req_id, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope_a1, "refs": [ref1]}})
                with self.assertRaises(wire.WireViolation) as ctx:
                    w.feed_frame(
                        "extension_to_host",
                        {"v": 2, "type": "reply", "id": req_id, "result": {**scope_a1, "entries": [{"ref": ref1, "error": {"code": code, "credential": cred, "revision": "never-disclosed"}}]}},
                    )
                self.assertEqual(ctx.exception.code, "WIRE_INVALID_ERROR_DETAIL")
                req_id += 1

        # 2. Disclosing on A via secrets.get, secrets.put, and notify:credential.changed authorizes only that (credential, connection).
        # Cross-connection reuse on B is rejected; legal A -> B -> A switch preserves A's disclosed revisions.
        w_sw = self._ready_session("connections", "accounts", "catalogue", "catalogue.hydrate", "secrets")
        w_sw.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 1, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a", "name": "A"}})
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 1, "result": scope_a1})
        w_sw.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 2, "method": "secrets.get", "deadline_ms": 4000, "params": {**scope_a1, "credential": "session-token"}})
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 2, "result": {**scope_a1, "value": "synthetic", "revision": "rA-get"}})
        w_sw.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 3, "method": "secrets.put", "deadline_ms": 4000, "params": {**scope_a1, "credential": "session-token", "value": "synthetic-2"}})
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 3, "result": {**scope_a1, "revision": "rA-put"}})
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "notify", "name": "credential.changed", "data": {**scope_a1, "credential": "session-token", "change": "updated", "revision": "rA-notify"}})

        # Switch A -> B
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 1, "method": "accounts.switch", "deadline_ms": 15000, "params": {**scope_a1, "account_id": "acct-b", "switch_id": "sw1"}})
        w_sw.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 4, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-b", "name": "B", "switch_id": "sw1"}})
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 4, "result": scope_b1})
        w_sw.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 1, "result": {**scope_a1, "account_id": "acct-b", "switch_id": "sw1"}})

        # B has no disclosed revision for session-token, so A's revision cannot be claimed on B.
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 2, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope_b1, "destination": "discover"}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_sw.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 2, "error": {"code": "credential_invalid", "credential": "session-token", "revision": "rA-get"}})
        self.assertEqual(ctx.exception.code, "WIRE_INVALID_ERROR_DETAIL")

        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 3, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope_b1, "refs": [ref1]}})
        with self.assertRaises(wire.WireViolation) as ctx:
            w_sw.feed_frame(
                "extension_to_host",
                {"v": 2, "type": "reply", "id": 3, "result": {**scope_b1, "entries": [{"ref": ref1, "error": {"code": "credential_invalid", "credential": "session-token", "revision": "rA-get"}}]}},
            )
        self.assertEqual(ctx.exception.code, "WIRE_INVALID_ERROR_DETAIL")

        # Switch B -> A (same connection conn-0001, generation 2): A's disclosed revisions from all three sources remain valid.
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": 4, "method": "accounts.switch", "deadline_ms": 15000, "params": {**scope_b1, "account_id": "acct-a", "switch_id": "sw2"}})
        w_sw.feed_frame("extension_to_host", {"v": 2, "type": "request", "id": 5, "method": "connections.open", "deadline_ms": 4000, "params": {"account": "acct-a", "name": "A", "switch_id": "sw2"}})
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "reply", "id": 5, "result": scope_a2})
        w_sw.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": 4, "result": {**scope_b1, "account_id": "acct-a", "switch_id": "sw2"}})

        next_id = 5
        for rev in ("rA-get", "rA-put", "rA-notify"):
            w_sw.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": next_id, "method": "catalogue.page", "deadline_ms": 8000, "params": {**scope_a2, "destination": "discover"}})
            w_sw.feed_frame("extension_to_host", {"v": 2, "type": "reply", "id": next_id, "error": {"code": "credential_invalid", "credential": "session-token", "revision": rev}})
            next_id += 1
        w_sw.feed_frame("host_to_extension", {"v": 2, "type": "request", "id": next_id, "method": "catalogue.hydrate", "deadline_ms": 8000, "params": {**scope_a2, "refs": [ref1]}})
        w_sw.feed_frame(
            "extension_to_host",
            {"v": 2, "type": "reply", "id": next_id, "result": {**scope_a2, "entries": [{"ref": ref1, "error": {"code": "credential_expired", "credential": "session-token", "revision": "rA-get"}}]}},
        )


if __name__ == "__main__":
    unittest.main()
