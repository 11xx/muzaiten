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

    def test_codegen_roundtrip_and_cpp26_compile(self) -> None:
        with tempfile.TemporaryDirectory(prefix="muzaiten-s2-codegen-") as tmp:
            tpath = Path(tmp)
            inc1 = tpath / "run1" / "ExtensionProtocolTables.inc"
            doc1 = tpath / "run1" / "reference.md"
            inc2 = tpath / "run2" / "ExtensionProtocolTables.inc"
            doc2 = tpath / "run2" / "reference.md"

            self.assertEqual(codegen.main(["--cpp-out", str(inc1), "--doc-out", str(doc1)]), 0)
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

            # Standalone C++26 compile witness with -fsyntax-only -Wall -Wextra -Werror.
            cxx = os.environ.get("CXX", "c++")
            proc = subprocess.run(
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
                    str(inc1.parent),
                    str(VERIFY_CPP),
                ],
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(proc.returncode, 0, f"C++26 witness failed:\n{proc.stderr}")
            self.assertEqual(proc.stderr, "")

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


if __name__ == "__main__":
    unittest.main()
