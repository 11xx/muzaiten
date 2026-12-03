"""Appendix A completeness, schema validation, codegen round-trip, and C++26 compile tests."""

from __future__ import annotations

import contextlib
import copy
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from extension_protocol import codegen, schema_check, wire  # noqa: E402

SCENARIO_PATH = Path(__file__).resolve().parent / "cases" / "scenario_minimal.json"
VERIFY_CPP = Path(__file__).resolve().parent / "verify_table.cpp"


class RegistryAndCodegenTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls._codegen_tmpdir = tempfile.TemporaryDirectory(prefix="muzaiten-s2-codegen-")
        cls._codegen_root = Path(cls._codegen_tmpdir.name)
        cls._inc1 = cls._codegen_root / "run1" / "ExtensionProtocolTables.inc"
        cls._doc1 = cls._codegen_root / "run1" / "reference.md"
        cls._codegen_rc = codegen.main(["--cpp-out", str(cls._inc1), "--doc-out", str(cls._doc1)])
        cxx = os.environ.get("CXX", "c++")
        cls._cxx_proc: subprocess.Popen[str] | None = None
        cls._cxx_result: tuple[int, str] | None = None
        if cls._codegen_rc == 0:
            cls._cxx_proc = subprocess.Popen(
                [
                    cxx,
                    "-std=c++26",
                    "-fsyntax-only",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    str(REPO_ROOT / "src"),
                    "-I",
                    str(cls._inc1.parent),
                    str(VERIFY_CPP),
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )

    @classmethod
    def tearDownClass(cls) -> None:
        if cls._cxx_proc is not None:
            if cls._cxx_proc.poll() is None:
                cls._cxx_proc.kill()
                cls._cxx_proc.wait(timeout=2)
            for stream in (cls._cxx_proc.stdout, cls._cxx_proc.stderr):
                if stream is not None and not stream.closed:
                    stream.close()
        cls._codegen_tmpdir.cleanup()

    def test_appendix_a_completeness_and_schema(self) -> None:
        reg = schema_check.validate_registry_file(schema_check.REGISTRY_PATH)

        # Exact 28 Appendix A.1 RPC rows (21 H->E + 7 E->H).
        expected_h2e = {
            "accounts.list",
            "accounts.switch",
            "actions.invoke",
            "auth.answer",
            "auth.begin",
            "catalogue.detail",
            "catalogue.hydrate",
            "catalogue.page",
            "catalogue.search",
            "lease.check",
            "lease.release",
            "media.resolve",
            "playlists.apply_diff",
            "playlists.list",
            "playlists.read",
            "radio.next",
            "radio.start",
            "radio.tune",
            "resource.consumed",
            "resource.fetch",
            "track.feedback",
        }
        expected_e2h = {
            "auth.interaction",
            "connections.open",
            "library.command",
            "library.read",
            "secrets.delete",
            "secrets.get",
            "secrets.put",
        }
        methods = {m["name"]: m for m in reg["methods"]}
        self.assertEqual(len(methods), 28)
        self.assertEqual({n for n, m in methods.items() if m["direction"] == "host_to_extension"}, expected_h2e)
        self.assertEqual({n for n, m in methods.items() if m["direction"] == "extension_to_host"}, expected_e2h)

        # Bulk, strict-param, optional method, and per-ref error checks.
        self.assertEqual({n for n, m in methods.items() if m["reply_line_limit"] == "bulk"}, {"actions.invoke", "playlists.read"})
        self.assertEqual(
            {n for n, m in methods.items() if m["unknown_param_policy"] == "reject"},
            {"secrets.delete", "secrets.get", "secrets.put"},
        )
        self.assertEqual({n for n, m in methods.items() if m["optional_in_capability"]}, {"radio.tune"})
        self.assertIn("removed", methods["catalogue.hydrate"]["per_ref_errors"])
        self.assertIn("unsupported", methods["catalogue.hydrate"]["per_ref_errors"])
        self.assertIn("credential_expired", methods["secrets.get"]["extra_errors"])

        # Exact 10 non-RPC frame rows.
        expected_frames = {
            "ack",
            "cancel",
            "event:playback.session",
            "hello",
            "log",
            "notify:connection.retired",
            "notify:credential.changed",
            "notify:lease.invalidated",
            "notify:status",
            "notify:work.status",
        }
        frames = {f["name"]: f for f in reg["frames"]}
        self.assertEqual(set(frames.keys()), expected_frames)
        self.assertIn("needs-credential", frames["notify:status"]["payload_schema"]["capability_states"])
        self.assertEqual(
            frames["notify:credential.changed"]["payload_schema"]["changes"],
            ["deleted", "expired", "revoked", "updated"],
        )

        # Exact 18 active + 2 reserved capabilities.
        caps = {c["name"]: c for c in reg["capabilities"]}
        self.assertEqual(len(caps), 20)
        self.assertEqual({n for n, c in caps.items() if c["status"] == "reserved"}, {"operations", "ui.surface"})
        self.assertEqual({n for n, c in caps.items() if c["optional_only"]}, {"library.files", "secrets"})
        self.assertFalse(caps["catalogue.hydrate"]["optional_only"])
        self.assertEqual(caps["secrets"]["requires_connections_when"], "account_credential_declared")

        # Exact 52 canonical + 10 retired v1 error codes.
        errors = {e["code"]: e for e in reg["errors"]}
        retired = {e["code"]: e for e in reg["retired_v1_errors"]}
        self.assertEqual(len(errors), 52)
        self.assertEqual(len(retired), 10)
        self.assertFalse(set(errors.keys()) & set(retired.keys()))
        self.assertEqual(errors["rate_limited"]["detail_schema"]["fields"]["retry_after_ms"]["max"], 300000)
        self.assertIn("credential", errors["credential_invalid"]["detail_schema"]["fields"])
        self.assertIn("revision", errors["credential_expired"]["detail_schema"]["fields"])

        # Negative controls on schema_check.validate_registry.
        def assert_invalid(mutator, expected_code: str) -> None:
            mutated = copy.deepcopy(reg)
            mutator(mutated)
            with self.assertRaises(schema_check.RegistryValidationError) as ctx:
                schema_check.validate_registry(mutated)
            self.assertEqual(ctx.exception.code, expected_code)

        assert_invalid(lambda d: d["methods"].pop(), "CAPABILITY_METHOD_MISMATCH")
        assert_invalid(lambda d: d["methods"].reverse(), "UNSORTED_TABLE")
        assert_invalid(lambda d: d["methods"][0].__setitem__("capability", "nonexistent"), "BROKEN_CAPABILITY_REF")
        assert_invalid(lambda d: d["methods"][0]["extra_errors"].append("nonexistent_err"), "BROKEN_ERROR_REF")
        assert_invalid(
            lambda d: d["retired_v1_errors"].append(copy.deepcopy(d["retired_v1_errors"][0])),
            "DUPLICATE_ENTRY",
        )
        assert_invalid(
            lambda d: d["retired_v1_errors"].__setitem__(0, {"code": "auth_expired", "disposition": "x", "replacements": ["busy"]}),
            "RETIRED_ERROR_COLLISION",
        )
        assert_invalid(
            lambda d: next(m for m in d["methods"] if m["name"] == "secrets.get").__setitem__("unknown_param_policy", "ignore"),
            "SECRETS_STRICT_KEYS_REQUIRED",
        )

        # Bundle manifest digest pinning ignores caches and covers all 7 bundle files.
        files, manifest_text, digest = schema_check.compute_bundle_manifest()
        self.assertEqual(
            sorted(files.keys()),
            ["__init__.py", "codegen.py", "fake_host.py", "registry.json", "runner.py", "schema_check.py", "wire.py"],
        )
        self.assertEqual(len(digest), 64)
        self.assertIn("registry.json", manifest_text)
        self.assertEqual(digest, schema_check.bundle_digest())

    def test_codegen_roundtrip(self) -> None:
        self.assertEqual(self._codegen_rc, 0)
        tpath = self._codegen_root
        inc1 = self._inc1
        doc1 = self._doc1
        inc2 = tpath / "run2" / "ExtensionProtocolTables.inc"
        doc2 = tpath / "run2" / "reference.md"

        self.assertEqual(codegen.main(["--cpp-out", str(inc2), "--doc-out", str(doc2)]), 0)

        # Byte-identical deterministic outputs with zero absolute checkout paths.
        inc_bytes = inc1.read_bytes()
        doc_bytes = doc1.read_bytes()
        self.assertEqual(inc_bytes, inc2.read_bytes())
        self.assertEqual(doc_bytes, doc2.read_bytes())
        self.assertNotIn(str(REPO_ROOT).encode("utf-8"), inc_bytes)
        self.assertNotIn(str(REPO_ROOT).encode("utf-8"), doc_bytes)
        self.assertNotIn(b"/home/", inc_bytes)
        self.assertNotIn(b"/home/", doc_bytes)

        # Drift-check passes on exact match and fails on 1-byte mutation.
        self.assertEqual(codegen.main(["--check-cpp", str(inc1), "--check-doc", str(doc1)]), 0)

        mutated_inc = tpath / "mutated.inc"
        mutated_inc.write_bytes(inc_bytes[:-1] + b"X")
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertNotEqual(codegen.main(["--check-cpp", str(mutated_inc)]), 0)

        mutated_doc = tpath / "mutated.md"
        mutated_doc.write_bytes(doc_bytes[:-1] + b"X")
        with contextlib.redirect_stderr(io.StringIO()):
            self.assertNotEqual(codegen.main(["--check-doc", str(mutated_doc)]), 0)

        # Embedded marker update and drift check.
        host_doc = tpath / "host.md"
        host_doc.write_text(
            "# Preamble\n\n"
            f"{codegen.DOC_BEGIN_MARKER}\nstale\n{codegen.DOC_END_MARKER}\n\n# Footer\n",
            encoding="utf-8",
        )
        self.assertEqual(codegen.main(["--update-doc", str(host_doc)]), 0)
        self.assertEqual(codegen.main(["--check-doc", str(host_doc)]), 0)
        updated_text = host_doc.read_text(encoding="utf-8")
        self.assertTrue(updated_text.startswith("# Preamble\n\n"))
        self.assertTrue(updated_text.endswith("\n# Footer\n"))

    def test_verify_cpp26_compile(self) -> None:
        # Standalone C++26 compile witness with -fsyntax-only -Wall -Wextra -Werror (started in setUpClass).
        self.assertEqual(self._codegen_rc, 0)
        assert self._cxx_proc is not None
        if self._cxx_result is None:
            _, stderr = self._cxx_proc.communicate(timeout=10)
            type(self)._cxx_result = (self._cxx_proc.returncode, stderr)
        returncode, stderr = self._cxx_result
        self.assertEqual(returncode, 0, f"C++26 witness failed:\n{stderr}")
        self.assertEqual(stderr, "")

    def test_manifest_validation_rules(self) -> None:
        reg = schema_check.load_registry()
        scenario = json.loads(SCENARIO_PATH.read_text(encoding="utf-8"))
        base = scenario["manifest"]
        wire.validate_manifest(base, reg)

        def assert_bad_manifest(mutator, expected_code: str) -> None:
            m = copy.deepcopy(base)
            mutator(m)
            with self.assertRaises(wire.WireViolation) as ctx:
                wire.validate_manifest(m, reg)
            self.assertEqual(ctx.exception.code, expected_code)

        assert_bad_manifest(lambda m: m.__setitem__("secret_slots", ["legacy"]), "MANIFEST_RETIRED_SECRET_SLOTS")
        assert_bad_manifest(lambda m: m["credentials"][0].__setitem__("provision", "flow"), "MANIFEST_INVALID_CREDENTIALS")
        assert_bad_manifest(lambda m: m["credentials"][0].__setitem__("access", "sign"), "MANIFEST_INVALID_CREDENTIALS")
        assert_bad_manifest(
            lambda m: m["credentials"][0].__setitem__("purpose", "Visit https://phish.invalid"),
            "MANIFEST_INVALID_CREDENTIALS",
        )
        assert_bad_manifest(lambda m: m["capabilities"].append("operations"), "MANIFEST_UNSUPPORTED_REQUIRED_CAPABILITY")
        assert_bad_manifest(lambda m: m["capabilities"].append("secrets"), "MANIFEST_UNSUPPORTED_REQUIRED_CAPABILITY")

    def test_fix_schema_witness(self) -> None:
        reg = schema_check.load_registry()
        edited = copy.deepcopy(reg)

        # Negative, zero, boolean, and over-ceiling method limits must fail validation.
        def assert_mutated_invalid(container: dict, key: str, bad_value, expected_code: str) -> None:
            saved = container[key]
            container[key] = bad_value
            try:
                with self.assertRaises(schema_check.RegistryValidationError) as ctx:
                    schema_check.validate_registry(edited)
                self.assertEqual(ctx.exception.code, expected_code)
            finally:
                container[key] = saved

        def assert_deleted_invalid(container: dict, key: str, expected_code: str) -> None:
            saved = container.pop(key)
            try:
                with self.assertRaises(schema_check.RegistryValidationError, msg=f"deleting {key} must fail") as ctx:
                    schema_check.validate_registry(edited)
                self.assertEqual(ctx.exception.code, expected_code)
            finally:
                container[key] = saved

        methods_by_name = {m["name"]: m for m in edited["methods"]}
        frames_by_name = {f["name"]: f for f in edited["frames"]}
        errors_by_code = {e["code"]: e for e in edited["errors"]}

        assert_mutated_invalid(methods_by_name["radio.next"]["limits"], "max_tracks", -1, "INVALID_LIMITS")
        assert_mutated_invalid(methods_by_name["radio.next"]["limits"], "max_tracks", 0, "INVALID_LIMITS")
        assert_mutated_invalid(methods_by_name["radio.next"]["limits"], "max_tracks", True, "INVALID_LIMITS")
        assert_mutated_invalid(methods_by_name["catalogue.page"]["limits"], "max_items", 201, "INVALID_LIMITS")
        assert_mutated_invalid(edited["manifest"]["limits"]["catalogue.page"], "max_items_ceiling", 199, "LIMIT_CEILING_MISMATCH")
        assert_mutated_invalid(methods_by_name["secrets.get"]["limits"], "max_value_bytes", 1024, "LIMIT_CEILING_MISMATCH")
        assert_mutated_invalid(methods_by_name["catalogue.page"]["paging"], "cursor_max_bytes", 256, "INVALID_PAGING")

        # Deleting any required method limit or paging key must fail schema validation rather than crashing at runtime.
        for method in edited["methods"]:
            for lkey in list(method["limits"].keys()):
                assert_deleted_invalid(method["limits"], lkey, "MISSING_REQUIRED_LIMIT")
            for pkey in list(method["paging"].keys()):
                assert_deleted_invalid(method["paging"], pkey, "INVALID_PAGING")

        # Sibling required manifest, frame, and error schema fields indexed at runtime must also fail validation if deleted.
        for container, key, expected_code in (
            (edited["manifest"], "id_pattern", "INVALID_MANIFEST"),
            (edited["manifest"], "service_token_pattern", "INVALID_MANIFEST"),
            (edited["manifest"], "item_token_pattern", "INVALID_MANIFEST"),
            (edited["manifest"]["credentials"], "kinds", "INVALID_CREDENTIALS_SCHEMA"),
            (edited["manifest"]["credentials"], "provisions", "INVALID_CREDENTIALS_SCHEMA"),
            (edited["manifest"]["credentials"], "required_fields", "INVALID_CREDENTIALS_SCHEMA"),
            (edited["manifest"]["credentials"], "unmaskable_kinds", "INVALID_CREDENTIALS_SCHEMA"),
            (edited["manifest"]["application_config"], "key_pattern", "INVALID_APP_CONFIG_SCHEMA"),
            (edited["manifest"]["destinations"], "roles", "INVALID_MANIFEST"),
            (edited["manifest"]["destinations"], "pagination_modes", "INVALID_MANIFEST"),
            (edited["manifest"]["actions"], "placements", "INVALID_MANIFEST"),
            (edited["manifest"]["actions"], "inputs", "INVALID_MANIFEST"),
            (edited["manifest"]["actions"], "roles", "INVALID_MANIFEST"),
            (edited["manifest"]["actions"], "catalogue_outcomes", "INVALID_MANIFEST"),
            (edited["manifest"]["item_url"], "schemes", "INVALID_MANIFEST"),
            (frames_by_name["notify:status"]["payload_schema"], "root_states", "INVALID_FRAME_SCHEMA"),
            (frames_by_name["notify:status"]["payload_schema"], "capability_states", "INVALID_FRAME_SCHEMA"),
            (frames_by_name["notify:credential.changed"]["payload_schema"], "changes", "INVALID_FRAME_SCHEMA"),
            (frames_by_name["notify:credential.changed"]["payload_schema"], "revision_on_changes", "INVALID_FRAME_SCHEMA"),
            (errors_by_code["rate_limited"]["detail_schema"]["fields"]["retry_after_ms"], "min", "INVALID_DETAIL_SCHEMA"),
            (errors_by_code["rate_limited"]["detail_schema"]["fields"]["retry_after_ms"], "max", "INVALID_DETAIL_SCHEMA"),
        ):
            assert_deleted_invalid(container, key, expected_code)

        # Pin contractual Appendix A.1 method contracts and bounds separately from schema structure.
        methods = {m["name"]: m for m in reg["methods"]}
        expected_rows: dict[str, tuple[str, str, int, str, str, str, dict[str, int]]] = {
            "accounts.list": ("host_to_extension", "accounts", 15000, "default", "required", "ignore", {"max_accounts": 500, "max_account_id_bytes": 512, "max_display_chars": 120}),
            "accounts.switch": ("host_to_extension", "accounts", 15000, "default", "required", "ignore", {"max_account_id_bytes": 512, "max_switch_id_bytes": 128}),
            "actions.invoke": ("host_to_extension", "actions", 30000, "bulk", "conditional_menu_or_catalogue", "ignore", {"max_items": 5000, "max_message_bytes": 1024, "max_input_bytes": 16384}),
            "auth.answer": ("host_to_extension", "auth.interaction", 8000, "default", "required", "ignore", {"min_input_bytes": 1, "max_input_bytes": 1024, "max_callback_code_bytes": 2048}),
            "auth.begin": ("host_to_extension", "auth.interaction", 8000, "default", "required", "ignore", {"max_flow_ms": 300000, "max_tickets": 16}),
            "auth.interaction": ("extension_to_host", "auth.interaction", 8000, "default", "required", "ignore", {"max_tickets": 16, "max_purpose_bytes": 512, "max_prompt_ms": 120000, "max_flow_ms": 300000}),
            "catalogue.detail": ("host_to_extension", "catalogue", 8000, "default", "required", "ignore", {"max_items": 200, "default_items": 50}),
            "catalogue.hydrate": ("host_to_extension", "catalogue.hydrate", 8000, "default", "required", "ignore", {"max_refs": 200, "max_refs_bytes_ceiling": 65536}),
            "catalogue.page": ("host_to_extension", "catalogue", 8000, "default", "required", "ignore", {"max_items": 200}),
            "catalogue.search": ("host_to_extension", "catalogue", 8000, "default", "required", "ignore", {"max_items": 200}),
            "connections.open": ("extension_to_host", "connections", 8000, "default", "none", "ignore", {"max_account_bytes": 512, "max_name_chars": 80}),
            "lease.check": ("host_to_extension", "lease", 4000, "default", "when_connections_granted", "ignore", {"max_lease_token_bytes": 512}),
            "lease.release": ("host_to_extension", "lease", 2000, "default", "when_connections_granted", "ignore", {"max_lease_token_bytes": 512}),
            "library.command": ("extension_to_host", "library.command", 8000, "default", "when_connections_granted", "ignore", {"max_enqueue_entries": 200, "max_args_depth": 8}),
            "library.read": ("extension_to_host", "library.read", 8000, "default", "when_connections_granted", "ignore", {"core_read_deadline_ms": 750, "max_rows": 64, "max_row_bytes": 65536, "max_page_bytes": 524288, "max_expanded_rows": 256}),
            "media.resolve": ("host_to_extension", "media.resolve", 8000, "default", "when_connections_granted", "ignore", {"max_item_url_bytes": 4096, "max_report_context_bytes": 4096}),
            "playlists.apply_diff": ("host_to_extension", "playlists.write", 30000, "default", "when_connections_granted", "ignore", {}),
            "playlists.list": ("host_to_extension", "playlists.write", 8000, "default", "when_connections_granted", "ignore", {"max_summaries": 500}),
            "playlists.read": ("host_to_extension", "playlists.write", 30000, "bulk", "when_connections_granted", "ignore", {"max_occurrences": 5000}),
            "radio.next": ("host_to_extension", "radio", 8000, "default", "when_connections_granted", "ignore", {"max_tracks": 500, "max_chips": 32}),
            "radio.start": ("host_to_extension", "radio", 8000, "default", "when_connections_granted", "ignore", {"max_tracks": 500, "max_chips": 32}),
            "radio.tune": ("host_to_extension", "radio", 8000, "default", "when_connections_granted", "ignore", {"max_tracks": 500, "max_chips": 32}),
            "resource.consumed": ("host_to_extension", "resource.fetch", 8000, "default", "required", "ignore", {}),
            "resource.fetch": ("host_to_extension", "resource.fetch", 8000, "default", "required", "ignore", {"max_encoded_bytes": 8388608}),
            "secrets.delete": ("extension_to_host", "secrets", 8000, "default", "account_only", "reject", {}),
            "secrets.get": ("extension_to_host", "secrets", 8000, "default", "per_credential_declaration", "reject", {"max_value_bytes": 16384}),
            "secrets.put": ("extension_to_host", "secrets", 8000, "default", "account_only", "reject", {"min_value_bytes": 1, "max_value_bytes": 16384}),
            "track.feedback": ("host_to_extension", "feedback", 8000, "default", "when_connections_granted", "ignore", {}),
        }
        self.assertEqual(set(methods.keys()), set(expected_rows.keys()))
        for mname, (direction, cap, deadline, line_lim, scope_pol, unk_pol, req_limits) in expected_rows.items():
            row = methods[mname]
            self.assertEqual(row["direction"], direction, mname)
            self.assertEqual(row["capability"], cap, mname)
            self.assertEqual(row["deadline_ms"], deadline, mname)
            self.assertEqual(row["reply_line_limit"], line_lim, mname)
            self.assertEqual(row["scope_policy"], scope_pol, mname)
            self.assertEqual(row["unknown_param_policy"], unk_pol, mname)
            for lkey, lval in req_limits.items():
                self.assertEqual(row["limits"].get(lkey), lval, f"{mname}.limits.{lkey}")

    def test_fix_drift_limits(self) -> None:
        reg = copy.deepcopy(schema_check.load_registry())
        baseline_doc = codegen.render_doc(reg)

        # Direct reproducer: mutating radio.next.limits.max_tracks must change generated Markdown.
        radio_next = next(m for m in reg["methods"] if m["name"] == "radio.next")
        orig_tracks = radio_next["limits"]["max_tracks"]
        try:
            radio_next["limits"]["max_tracks"] = 499
            self.assertNotEqual(baseline_doc, codegen.render_doc(reg))
        finally:
            radio_next["limits"]["max_tracks"] = orig_tracks

        # Every numeric limit across every method, paging field, and manifest limit must affect Markdown output.
        for method in reg["methods"]:
            for lkey, lval in list(method["limits"].items()):
                if isinstance(lval, int) and not isinstance(lval, bool):
                    method["limits"][lkey] = lval - 1 if lval > 1 else lval + 1
                    try:
                        self.assertNotEqual(
                            baseline_doc,
                            codegen.render_doc(reg),
                            f"render_doc ignored drift in methods[{method['name']}].limits.{lkey}",
                        )
                    finally:
                        method["limits"][lkey] = lval
            for pkey, pval in list(method["paging"].items()):
                method["paging"][pkey] = (pval - 1 if isinstance(pval, int) else f"{pval}_mut")
                try:
                    self.assertNotEqual(
                        baseline_doc,
                        codegen.render_doc(reg),
                        f"render_doc ignored drift in methods[{method['name']}].paging.{pkey}",
                    )
                finally:
                    method["paging"][pkey] = pval

        for cat_key, lims in reg["manifest"]["limits"].items():
            for lkey, lval in list(lims.items()):
                lims[lkey] = lval - 1
                try:
                    self.assertNotEqual(
                        baseline_doc,
                        codegen.render_doc(reg),
                        f"render_doc ignored drift in manifest.limits[{cat_key}].{lkey}",
                    )
                finally:
                    lims[lkey] = lval


if __name__ == "__main__":
    unittest.main()
