"""CLI and programmatic black-box conformance runner driven by registry.json and scenario.json."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass, field
import importlib
import importlib.util
import json
from pathlib import Path
import socket
import sys
import tempfile
import threading
import time
from typing import Any
from urllib.parse import urlsplit

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    from extension_protocol.fake_host import FakeHost, verify_loopback_gateway
    from extension_protocol.schema_check import REGISTRY_PATH, load_registry
    from extension_protocol.wire import WireViolation, validate_manifest
else:
    from .fake_host import FakeHost, verify_loopback_gateway
    from .schema_check import REGISTRY_PATH, load_registry
    from .wire import WireViolation, validate_manifest


class ScenarioAdapter:
    """Optional hook object for coordinating barriers or loopback mocks with an external helper."""

    def prepare_case(self, case_name: str, scratch_root: Path) -> None:
        return None

    def wait_barrier(self, barrier_name: str, timeout_s: float = 2.0) -> None:
        return None

    def release_barrier(self, barrier_name: str) -> None:
        return None

    def teardown_case(self, case_name: str) -> None:
        return None


@dataclass
class CaseVerdict:
    phase: str
    case: str
    passed: bool
    duration_ms: float
    diagnostic_code: str | None = None
    method: str | None = None
    detail: str | None = None


@dataclass
class RunReport:
    mode: str
    passed: bool
    duration_ms: float
    cases: list[CaseVerdict] = field(default_factory=list)
    coverage_errors: list[str] = field(default_factory=list)


def _load_adapter(spec: str | None) -> ScenarioAdapter:
    if not spec:
        return ScenarioAdapter()
    path = Path(spec)
    if path.is_file():
        mod_spec = importlib.util.spec_from_file_location("conformance_adapter", path)
        if mod_spec is None or mod_spec.loader is None:
            raise ValueError(f"cannot load adapter from {spec}")
        module = importlib.util.module_from_spec(mod_spec)
        mod_spec.loader.exec_module(module)
    else:
        module = importlib.import_module(spec)
    factory = getattr(module, "create_adapter", None)
    if callable(factory):
        return factory()
    cls = getattr(module, "Adapter", None)
    if cls is not None:
        return cls()
    raise ValueError(f"adapter {spec!r} must define create_adapter() or Adapter")


def _http_get_loopback(url: str) -> int:
    parsed = urlsplit(url)
    host = parsed.hostname or "127.0.0.1"
    port = parsed.port or 80
    target = parsed.path + (f"?{parsed.query}" if parsed.query else "")
    req = f"GET {target} HTTP/1.1\r\nHost: {host}:{port}\r\nConnection: close\r\n\r\n".encode("ascii")
    with socket.create_connection((host, port), timeout=2.0) as sock:
        sock.sendall(req)
        resp = b""
        while b"\r\n" not in resp and len(resp) < 4096:
            chunk = sock.recv(1024)
            if not chunk:
                break
            resp += chunk
    line = resp.split(b"\r\n", 1)[0].decode("ascii", errors="replace")
    parts = line.split(" ")
    return int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 0


class ConformanceRunner:
    """Runs protocol-2 conformance phases selected from manifest capabilities and scenario data."""

    def __init__(
        self,
        *,
        registry: dict[str, Any],
        manifest: dict[str, Any],
        argv: list[str],
        scenario: dict[str, Any],
        adapter: ScenarioAdapter | None = None,
        net_sandbox: str = "none",
    ) -> None:
        self.registry = registry
        self.manifest = validate_manifest(manifest, registry)
        self.argv = list(argv)
        self.scenario = scenario
        self.adapter = adapter or ScenarioAdapter()
        self.net_sandbox = net_sandbox

        self.declared_caps = set(self.manifest.get("capabilities", [])) | set(self.manifest.get("optional_capabilities", []))
        self.all_grants = sorted(self.declared_caps)
        self._registry_methods = {m["name"] for m in self.registry["methods"]}

    def check_full_coverage(self) -> list[str]:
        """Verify every declared capability in the manifest has scenario coverage."""
        errors: list[str] = []
        req_sections = {
            "accounts": "accounts",
            "actions": "actions",
            "auth.interaction": "auth",
            "catalogue": "catalogue",
            "catalogue.hydrate": "catalogue",
            "connections": "accounts",
            "feedback": "feedback",
            "lease": "media",
            "library.command": "library",
            "library.files": "library",
            "library.read": "library",
            "media.resolve": "media",
            "playback.report": "playback",
            "playlists.write": "playlists",
            "radio": "radio",
            "resource.fetch": "artwork",
            "secrets": "credentials",
            "work.status": "work_status",
        }
        for cap in sorted(self.declared_caps):
            section = req_sections.get(cap)
            if section and not self.scenario.get(section):
                errors.append(f"SCENARIO_MISSING_CAPABILITY_COVERAGE:{cap}")
        return errors

    def _spawn(self, *, grants: list[str] | None = None, scratch_root: Path | None = None, extra_argv: list[str] | None = None) -> FakeHost:
        cmd = list(self.argv) + list(extra_argv or [])
        return FakeHost(
            self.registry,
            self.manifest,
            cmd,
            granted=grants if grants is not None else self.all_grants,
            scenario=self.scenario,
            scratch_root=scratch_root,
            net_sandbox=self.net_sandbox,
        )

    def _scope_params(self, host: FakeHost, extra: dict[str, Any] | None = None) -> dict[str, Any]:
        params = dict(extra or {})
        if host.active_connection is not None:
            params["connection"] = host.active_connection[0]
            params["generation"] = host.active_connection[1]
        return params

    def _assert(self, cond: bool, code: str, message: str, *, method: str | None = None) -> None:
        if not cond:
            raise WireViolation(code, message, method=method)

    def _auth_continuation_bounds(self, auth_cfg: dict[str, Any]) -> tuple[float, float, int]:
        methods_by_name = {m["name"]: m for m in self.registry["methods"]}
        auth_answer = methods_by_name["auth.answer"]
        auth_begin = methods_by_name["auth.begin"]
        auth_interaction = methods_by_name["auth.interaction"]
        max_flow_ms = min(
            int(auth_begin["limits"]["max_flow_ms"]),
            int(auth_interaction["limits"]["max_flow_ms"]),
        )
        default_cont_ms = min(
            int(auth_answer["deadline_ms"]),
            int(auth_interaction["deadline_ms"]),
            max_flow_ms,
        )
        raw_cont_ms = auth_cfg.get("continue_timeout_ms")
        if raw_cont_ms is None:
            raw_cont_ms = default_cont_ms
        cont_timeout_s = max(0.05, min(float(raw_cont_ms) / 1000.0, float(max_flow_ms) / 1000.0))
        max_tickets = min(
            int(auth_begin["limits"]["max_tickets"]),
            int(auth_interaction["limits"]["max_tickets"]),
        )
        return cont_timeout_s, float(max_flow_ms) / 1000.0, max_tickets

    # --- Individual test cases ---

    def _case_smoke_basic(self) -> None:
        host = self._spawn()
        try:
            host.start()
            host.wait_notification("status", predicate=lambda d: "capability" not in d and d.get("state") == "ready")
            if "connections" in self.declared_caps:
                host.wait_connection()
            if "catalogue" in self.declared_caps:
                dest = self.manifest.get("destinations", [{"id": "library"}])[0]["id"]
                reply = host.call("catalogue.page", self._scope_params(host, {"destination": dest}))
                self._assert("result" in reply, "CASE_UNEXPECTED_ERROR", "smoke catalogue.page failed", method="catalogue.page")
            elif "actions" in self.declared_caps and self.manifest.get("actions"):
                aid = self.manifest["actions"][0]["id"]
                reply = host.call("actions.invoke", self._scope_params(host, {"action": aid, "input": {}}))
                self._assert("result" in reply, "CASE_UNEXPECTED_ERROR", "smoke actions.invoke failed", method="actions.invoke")
            host.shutdown()
        finally:
            host.cleanup()

    def _case_lifecycle_negotiation_and_cancel(self) -> None:
        host = self._spawn()
        try:
            hello = host.start()
            self._assert(hello["protocol_version"] == 2, "CASE_BAD_HELLO", "expected protocol_version 2")
            if "connections" in self.declared_caps:
                host.wait_connection()

            # Benign additive field tolerated on a normal RPC
            if "catalogue" in self.declared_caps:
                dest = self.manifest.get("destinations", [{"id": "library"}])[0]["id"]
                reply = host.call(
                    "catalogue.page",
                    self._scope_params(host, {"destination": dest, "x_additive_probe": {"nested": [1, 2, 3]}}),
                )
                self._assert("result" in reply, "CASE_ADDITIVE_REJECTED", "benign additive field rejected", method="catalogue.page")

            # Deterministic cancel with barrier (zero sleeps)
            cancel_cfg = self.scenario.get("cancel_barrier")
            if cancel_cfg and "catalogue" in self.declared_caps:
                barrier_dest = cancel_cfg["destination"]
                req_id = host.send_request("catalogue.page", self._scope_params(host, {"destination": barrier_dest}))
                # Wait until helper signals it received the request (via work.status or status or adapter barrier)
                if cancel_cfg.get("signal_notify"):
                    host.wait_notification(
                        cancel_cfg["signal_notify"],
                        predicate=lambda d: d.get("reason") == cancel_cfg.get("signal_reason"),
                    )
                else:
                    self.adapter.wait_barrier(cancel_cfg.get("barrier", "cancel"))
                host.send_cancel(req_id)
                canceled_reply = host.wait_reply(
                    req_id,
                    timeout_s=self.registry["transport"]["cancel_reply_deadline_ms"] / 1000.0,
                )
                self._assert(
                    canceled_reply.get("error", {}).get("code") == "canceled",
                    "CASE_CANCEL_FAILED",
                    "canceled request must reply with error.code='canceled'",
                    method="catalogue.page",
                )
            host.shutdown()
        finally:
            host.cleanup()

    def _case_connections_and_accounts(self) -> None:
        host = self._spawn()
        try:
            host.start()
            first_scope = host.wait_connection()
            if "work.status" in self.declared_caps:
                host.wait_notification("work.status", predicate=lambda d: d.get("connection") == first_scope[0])

            if "accounts" in self.declared_caps:
                listed = host.call("accounts.list", self._scope_params(host))
                self._assert("result" in listed, "CASE_ACCOUNTS_LIST_FAILED", "accounts.list failed", method="accounts.list")
                accounts = listed["result"].get("accounts", [])
                self._assert(len(accounts) >= 2, "CASE_ACCOUNTS_MIN_TWO", "scenario requires at least 2 accounts")
                target = next((a for a in accounts if not a.get("active")), accounts[1])
                switch_id = "sw-conformance-1"
                sw_reply = host.call(
                    "accounts.switch",
                    self._scope_params(host, {"account_id": target["id"], "switch_id": switch_id}),
                )
                self._assert("result" in sw_reply, "CASE_ACCOUNTS_SWITCH_FAILED", "accounts.switch failed", method="accounts.switch")
                self._assert(
                    sw_reply["result"].get("connection") == first_scope[0]
                    and sw_reply["result"].get("generation") == first_scope[1]
                    and sw_reply["result"].get("account_id") == target["id"]
                    and sw_reply["result"].get("switch_id") == switch_id,
                    "CASE_SWITCH_CORRELATION",
                    "accounts.switch receipt must echo original scope, account_id, and switch_id",
                    method="accounts.switch",
                )
                corr = host.correlated_switch(switch_id)
                self._assert(
                    corr is not None and corr[0] == target["id"] and corr[1][0] != first_scope[0],
                    "CASE_SWITCH_CORRELATION",
                    "replacement connections.open did not correlate switch_id and selected account",
                    method="accounts.switch",
                )
                second_scope = host.wait_connection(expected_conn_not=first_scope[0])
                self._assert(
                    second_scope[0] != first_scope[0]
                    and corr is not None
                    and second_scope == corr[1]
                    and host.connection_account(second_scope) == target["id"]
                    and host.active_account == target["id"],
                    "CASE_SWITCH_NEW_CONN",
                    "switch must establish new connection bound to selected account",
                    method="accounts.switch",
                )

                # Real scoped call on new account + stale check on old account
                if "catalogue" in self.declared_caps:
                    dest = self.manifest.get("destinations", [{"id": "library"}])[0]["id"]
                    fresh = host.call("catalogue.page", self._scope_params(host, {"destination": dest}))
                    self._assert("result" in fresh, "CASE_POST_SWITCH_CALL_FAILED", "post-switch catalogue.page failed")
                    stale = host.call(
                        "catalogue.page",
                        {"connection": first_scope[0], "generation": first_scope[1], "destination": dest},
                    )
                    self._assert(
                        stale.get("error", {}).get("code") == "stale_connection",
                        "CASE_STALE_NOT_REJECTED",
                        "old-scope call after switch must fail with stale_connection",
                        method="catalogue.page",
                    )

                # Unknown account cannot substitute
                bad_sw = host.call(
                    "accounts.switch",
                    self._scope_params(host, {"account_id": "nonexistent-account-id", "switch_id": "sw-bad"}),
                )
                self._assert(
                    bad_sw.get("error", {}).get("code") == "removed",
                    "CASE_UNKNOWN_ACCOUNT_NOT_REMOVED",
                    "unknown account_id must fail with removed",
                    method="accounts.switch",
                )
            host.shutdown()
        finally:
            host.cleanup()

    def _case_catalogue_and_actions(self) -> None:
        cat_cfg = self.scenario.get("catalogue", {})
        act_cfg = self.scenario.get("actions", {})
        host = self._spawn()
        try:
            host.start()
            # Pre-sign-in menu action if configured
            if "actions" in self.declared_caps and act_cfg.get("menu_action"):
                menu_rep = host.call("actions.invoke", {"action": act_cfg["menu_action"], "input": act_cfg.get("menu_input", {})})
                self._assert("result" in menu_rep, "CASE_MENU_ACTION_FAILED", "pre-sign-in menu action failed", method="actions.invoke")

            if "connections" in self.declared_caps:
                host.wait_connection()

            if "catalogue" in self.declared_caps:
                for d in self.manifest.get("destinations", []):
                    p1 = host.call("catalogue.page", self._scope_params(host, {"destination": d["id"]}))
                    self._assert("result" in p1, "CASE_PAGE_FAILED", f"catalogue.page failed for {d['id']}", method="catalogue.page")
                    if p1["result"].get("next"):
                        p2 = host.call("catalogue.page", self._scope_params(host, {"destination": d["id"], "cursor": p1["result"]["next"]}))
                        self._assert("result" in p2, "CASE_PAGE_CURSOR_FAILED", "catalogue.page continuation failed", method="catalogue.page")
                unk = host.call("catalogue.page", self._scope_params(host, {"destination": "no-such-destination"}))
                self._assert(
                    unk.get("error", {}).get("code") == "unknown_destination",
                    "CASE_UNKNOWN_DEST",
                    "unknown destination must return unknown_destination",
                    method="catalogue.page",
                )

                search_q = cat_cfg.get("search_query", "Café")
                sres = host.call("catalogue.search", self._scope_params(host, {"query": search_q}))
                self._assert("result" in sres and len(sres["result"].get("items", [])) > 0,
                             "CASE_SEARCH_FAILED", "catalogue.search failed", method="catalogue.search")

                detail_ref = cat_cfg["detail_ref"]
                dres = host.call("catalogue.detail", self._scope_params(host, {"ref": detail_ref}))
                self._assert("result" in dres and dres["result"]["item"]["ref"] == detail_ref,
                             "CASE_DETAIL_FAILED", "catalogue.detail exact ref mismatch", method="catalogue.detail")
                missing_ref = cat_cfg.get("missing_ref", {"service": detail_ref["service"], "item": detail_ref["item"], "key": "missing-key"})
                mres = host.call("catalogue.detail", self._scope_params(host, {"ref": missing_ref}))
                self._assert(mres.get("error", {}).get("code") == "removed",
                             "CASE_DETAIL_MISSING", "missing detail ref must return removed", method="catalogue.detail")

            if "catalogue.hydrate" in self.declared_caps:
                hrefs = cat_cfg["hydrate_refs"]
                hres = host.call("catalogue.hydrate", self._scope_params(host, {"refs": hrefs}))
                self._assert("result" in hres and len(hres["result"]["entries"]) == len(hrefs),
                             "CASE_HYDRATE_FAILED", "catalogue.hydrate failed", method="catalogue.hydrate")
                has_per_ref_err = any("error" in e for e in hres["result"]["entries"])
                self._assert(has_per_ref_err, "CASE_HYDRATE_MIXED", "hydrate scenario should exercise a per-ref error")

            if "actions" in self.declared_caps and act_cfg.get("catalogue_action"):
                cat_act = host.call(
                    "actions.invoke",
                    self._scope_params(host, {"action": act_cfg["catalogue_action"], "input": act_cfg.get("catalogue_input", {})}),
                )
                self._assert("result" in cat_act, "CASE_CAT_ACTION_FAILED", "catalogue action failed", method="actions.invoke")
            host.shutdown()
        finally:
            host.cleanup()

    def _case_media_resources_reports(self) -> None:
        media_cfg = self.scenario.get("media", {})
        art_cfg = self.scenario.get("artwork", {})
        pb_cfg = self.scenario.get("playback", {})

        with tempfile.TemporaryDirectory(prefix="muzaiten-s2-media-") as shared_scratch:
            scratch = Path(shared_scratch)
            host = self._spawn(scratch_root=scratch)
            try:
                host.start()
                if "connections" in self.declared_caps:
                    host.wait_connection()

                if "media.resolve" in self.declared_caps:
                    item_id = media_cfg["item"]
                    occ = media_cfg.get("occurrence", "occ-1")
                    r = host.call(
                        "media.resolve",
                        self._scope_params(host, {"item": item_id, "purpose": "prepare-next", "occurrence": occ, "policy": {"mode": "best"}}),
                    )
                    self._assert("result" in r, "CASE_RESOLVE_FAILED", "media.resolve failed", method="media.resolve")
                    handle = r["result"]["handle"]
                    if handle.get("delivery_kind") == "loopback-gateway":
                        verify_loopback_gateway(handle["url"])

                    strict_bad = host.call(
                        "media.resolve",
                        self._scope_params(
                            host,
                            {
                                "item": item_id,
                                "purpose": "play",
                                "occurrence": occ,
                                "policy": {"mode": "strict", "rendition": media_cfg.get("unsupported_rendition", {"bit_depth": 32})},
                            },
                        ),
                    )
                    self._assert(
                        strict_bad.get("error", {}).get("code") == "rendition_unavailable",
                        "CASE_STRICT_RENDITION",
                        "strict unsupported rendition must return rendition_unavailable",
                        method="media.resolve",
                    )

                    if "lease" in self.declared_caps:
                        lease = r["result"].get("lease")
                        self._assert(isinstance(lease, str) and bool(lease), "CASE_MISSING_LEASE", "missing lease token")
                        chk = host.call("lease.check", self._scope_params(host, {"lease": lease, "occurrence": occ}))
                        self._assert("result" in chk and "expires_at_ms" in chk["result"],
                                     "CASE_LEASE_CHECK", "lease.check failed", method="lease.check")
                        rel = host.call("lease.release", self._scope_params(host, {"lease": lease, "occurrence": occ}))
                        self._assert("result" in rel, "CASE_LEASE_RELEASE", "lease.release failed", method="lease.release")
                        gone = host.call("lease.check", self._scope_params(host, {"lease": lease, "occurrence": occ}))
                        self._assert(
                            gone.get("error", {}).get("code") == "lease_unavailable",
                            "CASE_LEASE_AFTER_RELEASE",
                            "released lease must fail lease.check with lease_unavailable",
                            method="lease.check",
                        )

                if "resource.fetch" in self.declared_caps:
                    ticket = "art-tkt-1"
                    art_budget_ms = next(m["deadline_ms"] for m in self.registry["methods"] if m["name"] == "resource.fetch")
                    art_deadline = time.monotonic() + (art_budget_ms / 1000.0)
                    fetched = host.call(
                        "resource.fetch",
                        self._scope_params(host, {"ref": art_cfg["ref"], "ticket": ticket}),
                        deadline_ms=max(1, min(art_budget_ms, int((art_deadline - time.monotonic()) * 1000))),
                    )
                    self._assert("result" in fetched, "CASE_ARTWORK_FETCH", "resource.fetch failed", method="resource.fetch")
                    staged_path = host.verify_staged_artwork(fetched["result"])
                    rem_ms = max(1, min(art_budget_ms, int((art_deadline - time.monotonic()) * 1000)))
                    consumed = host.call(
                        "resource.consumed",
                        self._scope_params(host, {"ticket": ticket}),
                        deadline_ms=rem_ms,
                    )
                    self._assert(
                        "result" in consumed and consumed["result"].get("released") is True,
                        "CASE_ARTWORK_CONSUMED",
                        "resource.consumed failed",
                        method="resource.consumed",
                    )
                    self._assert(not staged_path.exists(), "CASE_ARTWORK_NOT_UNLINKED", "resource.consumed must unlink staged file")
                    dup = host.call("resource.consumed", self._scope_params(host, {"ticket": ticket}))
                    self._assert(
                        dup.get("error", {}).get("code") == "stale_ticket",
                        "CASE_ARTWORK_DUP_CONSUME",
                        "duplicate resource.consumed must return stale_ticket",
                        method="resource.consumed",
                    )

                if "playback.report" in self.declared_caps:
                    ev_data = self._scope_params(host, dict(pb_cfg["event"]))
                    seq = host.send_playback_event(ev_data, seq=1)
                    host.wait_ack(seq)
                    next_seq = 2
                    for extra_ev in pb_cfg.get("prospective_events", []):
                        extra_data = self._scope_params(host, dict(extra_ev))
                        seq = host.send_playback_event(extra_data, seq=next_seq)
                        host.wait_ack(seq)
                        next_seq += 1
                host.shutdown()
            finally:
                host.cleanup()

            # Restart with same scratch root to verify idempotent replay of playback.session
            if "playback.report" in self.declared_caps:
                host2 = self._spawn(scratch_root=scratch)
                try:
                    host2.start()
                    if "connections" in self.declared_caps:
                        host2.wait_connection()
                    ev_data = self._scope_params(host2, dict(pb_cfg["event"]))
                    seq = host2.send_playback_event(ev_data, seq=1)
                    host2.wait_ack(seq)
                    next_seq = 2
                    for extra_ev in pb_cfg.get("prospective_events", []):
                        extra_data = self._scope_params(host2, dict(extra_ev))
                        seq = host2.send_playback_event(extra_data, seq=next_seq)
                        host2.wait_ack(seq)
                        next_seq += 1
                    host2.shutdown()
                finally:
                    host2.cleanup()

    def _case_playlists_feedback_radio(self) -> None:
        pl_cfg = self.scenario.get("playlists", {})
        fb_cfg = self.scenario.get("feedback", {})
        rad_cfg = self.scenario.get("radio", {})

        host = self._spawn()
        try:
            hello = host.start()
            if "connections" in self.declared_caps:
                host.wait_connection()

            if "playlists.write" in self.declared_caps:
                plist = host.call("playlists.list", self._scope_params(host))
                self._assert("result" in plist and len(plist["result"].get("playlists", [])) > 0,
                             "CASE_PL_LIST", "playlists.list failed", method="playlists.list")
                pid = pl_cfg.get("playlist_id", plist["result"]["playlists"][0]["id"])
                pread = host.call("playlists.read", self._scope_params(host, {"playlist_id": pid}))
                self._assert("result" in pread, "CASE_PL_READ", "playlists.read failed", method="playlists.read")
                rev = pread["result"]["revision"]
                items = pread["result"]["items"]
                occ_keys = [it["occurrence_key"] for it in items]
                self._assert(len(occ_keys) == len(set(occ_keys)), "CASE_PL_DUP_OCC", "occurrence_key values must be unique")

                # Stale revision refused before mutation
                conflict = host.call(
                    "playlists.apply_diff",
                    self._scope_params(host, {"playlist_id": pid, "expected_revision": "stale-rev-0", "ops": [{"op": "rename", "title": "Nope"}]}),
                )
                self._assert(conflict.get("error", {}).get("code") == "revision_conflict",
                             "CASE_PL_CONFLICT", "stale revision must return revision_conflict", method="playlists.apply_diff")

                # Unknown op refused before mutation
                bad_op = host.call(
                    "playlists.apply_diff",
                    self._scope_params(host, {"playlist_id": pid, "expected_revision": rev, "ops": [{"op": "unknown_op"}]}),
                )
                self._assert(bad_op.get("error", {}).get("code") == "invalid_diff",
                             "CASE_PL_INVALID_DIFF", "unknown op must return invalid_diff", method="playlists.apply_diff")

                # Valid ordered ops
                applied = host.call(
                    "playlists.apply_diff",
                    self._scope_params(
                        host,
                        {"playlist_id": pid, "expected_revision": rev, "ops": pl_cfg.get("valid_ops", [{"op": "rename", "title": "Renamed"}])},
                    ),
                )
                self._assert("result" in applied and applied["result"]["revision"] != rev,
                             "CASE_PL_APPLY", "playlists.apply_diff failed", method="playlists.apply_diff")

            if "feedback" in self.declared_caps:
                declared_vals = self.manifest["feedback"]["values"]
                for val in declared_vals:
                    rep = host.call("track.feedback", self._scope_params(host, {"item": fb_cfg["item"], "feedback": val}))
                    self._assert("result" in rep and rep["result"].get("feedback") == val,
                                 "CASE_FEEDBACK_FAILED", f"track.feedback {val!r} failed", method="track.feedback")
                undeclared = next((v for v in ("dislike", "like", "clear") if v not in declared_vals), None)
                if undeclared is not None:
                    refused = host.call("track.feedback", self._scope_params(host, {"item": fb_cfg["item"], "feedback": undeclared}))
                    self._assert(refused.get("error", {}).get("code") == "unsupported",
                                 "CASE_FEEDBACK_UNDECLARED", "undeclared feedback must return unsupported", method="track.feedback")

            if "radio" in self.declared_caps:
                started = host.call("radio.start", self._scope_params(host, {"seed": rad_cfg["seed"]}))
                self._assert("result" in started and started["result"].get("session_id"),
                             "CASE_RADIO_START", "radio.start failed", method="radio.start")
                sid = started["result"]["session_id"]
                ncur = started["result"].get("next_cursor")
                if ncur:
                    nxt = host.call("radio.next", self._scope_params(host, {"session_id": sid, "cursor": ncur}))
                    self._assert("result" in nxt, "CASE_RADIO_NEXT", "radio.next failed", method="radio.next")
                if "radio.tune" in hello["methods"]["host_to_extension"]:
                    chip = rad_cfg.get("chip", started["result"]["chips"][0]["id"])
                    tuned = host.call("radio.tune", self._scope_params(host, {"session_id": sid, "chip": chip}))
                    self._assert("result" in tuned, "CASE_RADIO_TUNE", "radio.tune failed", method="radio.tune")
                    bad_chip = host.call("radio.tune", self._scope_params(host, {"session_id": sid, "chip": "invalid-chip-id"}))
                    self._assert(bad_chip.get("error", {}).get("code") == "invalid_chip",
                                 "CASE_RADIO_BAD_CHIP", "invalid chip must return invalid_chip", method="radio.tune")

            host.shutdown()
        finally:
            host.cleanup()

    def _case_auth_secrets_library(self) -> None:
        host = self._spawn()
        try:
            # Hold connections.open briefly via event gate if secrets includes an application/service credential
            decls = self.manifest.get("credentials", [])
            has_pre_conn_cred = (
                "secrets" in self.declared_caps
                and bool(self.scenario.get("pre_connection_secrets_probe"))
                and any(c["scope"] in ("application", "service") for c in decls)
            )
            if has_pre_conn_cred and "connections" in self.declared_caps:
                host.connections_open_gate = threading.Event()

            host.start()

            if has_pre_conn_cred and "connections" in self.declared_caps:
                # Wait until helper starts connections.open, confirm pre-connection secrets.get COMPLETES with result WHILE in flight
                self._assert(host.connections_open_inflight.wait(timeout=3.0),
                             "CASE_CONN_INFLIGHT", "helper did not initiate connections.open")
                non_acct_ids = {c["id"] for c in decls if c["scope"] in ("application", "service")}
                host.wait_reverse_outcome(
                    "secrets.get",
                    predicate=lambda o: (
                        o["pre_connection"]
                        and "result" in o["reply"]
                        and o["params"].get("credential") in non_acct_ids
                    ),
                )
                host.connections_open_gate.set()

            if "connections" in self.declared_caps:
                scope = host.wait_connection()
            else:
                scope = None

            # Credential changed notification & flow secrets check
            if "secrets" in self.declared_caps:
                app_cred = next((c for c in decls if c["scope"] == "application"), None)
                if app_cred is not None:
                    host.send_credential_changed(app_cred["id"], "updated", revision="rev-2")
                acct_cred = next((c for c in decls if c["scope"] == "account"), None)
                if acct_cred is not None and scope is not None:
                    host.send_credential_changed(acct_cred["id"], "updated", revision="rev-2", scope=scope)

            # Auth interaction flow (ticket chain including text-input and loopback-wait callback)
            if "auth.interaction" in self.declared_caps:
                auth_cfg = self.scenario.get("auth", {})
                cont_timeout_s, max_flow_s, max_tickets = self._auth_continuation_bounds(auth_cfg)
                flow_id = "flow-conformance-1"
                host.active_flow = flow_id
                flow_deadline = time.monotonic() + max_flow_s
                begin_id = host.send_request("auth.begin", self._scope_params(host, {"flow": flow_id}))
                begin_rep = host.wait_reply(begin_id)
                self._assert("result" in begin_rep and begin_rep["result"].get("ticket"),
                             "CASE_AUTH_BEGIN", "auth.begin failed", method="auth.begin")
                first_tkt = begin_rep["result"]["ticket"]
                current_meta = host.get_auth_interaction(first_tkt, flow=flow_id)
                self._assert(current_meta is not None,
                             "CASE_AUTH_TICKET_ORDER", "auth.interaction must precede auth.begin reply",
                             method="auth.interaction")
                assert current_meta is not None

                seen_tickets: set[str] = set()
                observed_forms: set[str] = set()
                loopback_exercised = False

                while True:
                    tkt = current_meta["reply"]["ticket"]
                    self._assert(tkt not in seen_tickets,
                                 "CASE_AUTH_DUPLICATE_TICKET", "duplicate auth interaction ticket",
                                 method="auth.interaction")
                    seen_tickets.add(tkt)
                    kind = current_meta["kind"]
                    observed_forms.add(kind)

                    if kind == "text-input":
                        outcome = "submitted"
                        answer: dict[str, Any] = {"value": "user@example.invalid"}
                        fail_code = "CASE_AUTH_ANSWER_TEXT"
                    elif kind == "loopback-wait":
                        lb = host.get_loopback(tkt)
                        self._assert(
                            lb is not None,
                            "CASE_LOOPBACK_MISSING",
                            "loopback-wait interaction did not establish a loopback handle",
                            method="auth.interaction",
                        )
                        assert lb is not None
                        bad_status = _http_get_loopback(f"{lb.redirect_uri}?state=wrong-state&code=abc")
                        self._assert(bad_status == 400, "CASE_LOOPBACK_BAD_STATE", f"expected HTTP 400, got {bad_status}")
                        ok_status = _http_get_loopback(f"{lb.redirect_uri}?state={lb.state}&code=valid-code-1")
                        self._assert(ok_status == 204, "CASE_LOOPBACK_GOOD_STATE", f"expected HTTP 204, got {ok_status}")
                        self._assert(lb.result_event.wait(timeout=2.0), "CASE_LOOPBACK_EVENT", "loopback callback not recorded")
                        outcome = lb.outcome or "callback"
                        answer = lb.answer
                        loopback_exercised = True
                        fail_code = "CASE_AUTH_ANSWER_LOOPBACK"
                    elif kind == "masked-input":
                        outcome = "submitted"
                        answer = {"value": "synthetic-masked-value"}
                        fail_code = "CASE_AUTH_ANSWER"
                    elif kind == "confirm":
                        outcome = "confirmed"
                        answer = {}
                        fail_code = "CASE_AUTH_ANSWER"
                    elif kind == "choose":
                        choices = current_meta["params"].get("choices", [])
                        self._assert(
                            isinstance(choices, list) and len(choices) >= 1 and isinstance(choices[0], dict) and "id" in choices[0],
                            "CASE_AUTH_BAD_CHOICES",
                            "choose interaction requires non-empty choices",
                            method="auth.interaction",
                        )
                        outcome = "chosen"
                        answer = {"id": choices[0]["id"]}
                        fail_code = "CASE_AUTH_ANSWER"
                    elif kind in ("open-url", "device-code"):
                        outcome = "opened"
                        answer = {}
                        fail_code = "CASE_AUTH_ANSWER"
                    else:
                        raise WireViolation("CASE_AUTH_UNSUPPORTED_KIND", "unsupported auth interaction kind", method="auth.interaction")

                    ans_params: dict[str, Any] = {"flow": flow_id, "ticket": tkt, "outcome": outcome}
                    if answer:
                        ans_params["answer"] = answer
                    ans = host.call("auth.answer", self._scope_params(host, ans_params))
                    self._assert(
                        "result" in ans
                        and ans["result"].get("accepted") is True
                        and ans["result"].get("ticket") == tkt,
                        fail_code,
                        f"auth.answer failed for {kind}",
                        method="auth.answer",
                    )
                    cont = ans["result"].get("continue", False)
                    self._assert(isinstance(cont, bool), "CASE_AUTH_BAD_CONTINUE", "auth.answer continue must be boolean", method="auth.answer")
                    if not cont:
                        break
                    self._assert(
                        len(seen_tickets) < max_tickets,
                        "CASE_AUTH_CONTINUATION_LIMIT",
                        "continuing auth.answer exceeded max_tickets",
                        method="auth.answer",
                    )
                    step_timeout_s = min(cont_timeout_s, max(0.0, flow_deadline - time.monotonic()))
                    current_meta = host.wait_next_auth_interaction(seen_tickets, flow=flow_id, timeout_s=step_timeout_s)

                expected_forms = set(auth_cfg.get("forms", []))
                missing_forms = expected_forms - observed_forms
                self._assert(
                    not missing_forms,
                    "CASE_AUTH_FORMS_COVERAGE",
                    "auth flow did not exercise declared scenario forms",
                    method="auth.interaction",
                )
                if "loopback-wait" in expected_forms:
                    self._assert(
                        loopback_exercised,
                        "CASE_LOOPBACK_MISSING",
                        "declared loopback-wait form did not complete loopback callback proof",
                        method="auth.interaction",
                    )

            # Exercise helper-originated library.read / library.command / secrets.* via scenario trigger
            trigger = self.scenario.get("reverse_rpc_trigger")
            if trigger and "actions" in self.declared_caps:
                trig_rep = host.call("actions.invoke", self._scope_params(host, {"action": trigger["action"], "input": trigger.get("input", {})}))
                self._assert("result" in trig_rep, "CASE_REVERSE_TRIGGER", "reverse RPC trigger action failed")

            # Derive reverse-RPC coverage strictly from observed calls and outcomes on FakeHost.
            if "auth.interaction" in self.declared_caps:
                auth_obs = [o for o in host.reverse_outcomes("auth.interaction") if "result" in o["reply"]]
                self._assert(len(auth_obs) >= 1, "CASE_REVERSE_COVERAGE", "no completed auth.interaction observed", method="auth.interaction")

            if "secrets" in self.declared_caps:
                s_get = host.reverse_outcomes("secrets.get")
                s_put = host.reverse_outcomes("secrets.put")
                s_del = host.reverse_outcomes("secrets.delete")
                now_ms = int(time.time() * 1000)
                seeded_creds = self.scenario.get("credentials", {})
                has_non_writable = any(c["scope"] != "account" or c["provision"] != "flow" for c in decls)
                has_acct_flow = any(c["scope"] == "account" and c["provision"] == "flow" for c in decls)
                acct_flow_ids = {c["id"] for c in decls if c["scope"] == "account" and c["provision"] == "flow"}
                has_expired = any(
                    isinstance(seeded_creds.get(c["id"], {}).get("expires_at_ms"), int)
                    and seeded_creds[c["id"]]["expires_at_ms"] <= now_ms
                    for c in decls
                )
                self._assert(
                    any("result" in o["reply"] for o in s_get),
                    "CASE_REVERSE_COVERAGE",
                    "no successful secrets.get observed",
                    method="secrets.get",
                )
                if has_non_writable:
                    self._assert(
                        any(o["reply"].get("error", {}).get("code") == "secret_denied" for o in (s_put + s_del)),
                        "CASE_REVERSE_COVERAGE",
                        "no refused write on non-writable credential observed",
                        method="secrets.put",
                    )
                if has_expired:
                    self._assert(
                        any(o["reply"].get("error", {}).get("code") == "credential_expired" for o in s_get),
                        "CASE_REVERSE_COVERAGE",
                        "no credential_expired secrets.get outcome observed",
                        method="secrets.get",
                    )
                if has_acct_flow and "connections" in self.declared_caps:
                    self._assert(
                        any("result" in o["reply"] and o["params"].get("credential") in acct_flow_ids for o in s_put),
                        "CASE_REVERSE_COVERAGE",
                        "no successful account flow secrets.put observed",
                        method="secrets.put",
                    )
                    self._assert(
                        any("result" in o["reply"] and o["params"].get("credential") in acct_flow_ids for o in s_get),
                        "CASE_REVERSE_COVERAGE",
                        "no successful account flow secrets.get observed",
                        method="secrets.get",
                    )
                    self._assert(
                        any("result" in o["reply"] and o["params"].get("credential") in acct_flow_ids for o in s_del),
                        "CASE_REVERSE_COVERAGE",
                        "no successful account flow secrets.delete observed",
                        method="secrets.delete",
                    )

            if "library.read" in self.declared_caps:
                lib_reads = host.reverse_outcomes("library.read")
                for query_kind in ("sources", "personal", "queue-occurrences"):
                    self._assert(
                        any("result" in o["reply"] and o["params"].get("query") == query_kind for o in lib_reads),
                        "CASE_REVERSE_COVERAGE",
                        f"no successful library.read observed for {query_kind}",
                        method="library.read",
                    )

            if "library.command" in self.declared_caps:
                lib_cmds = host.reverse_outcomes("library.command")
                self._assert(
                    any("result" in o["reply"] and o["reply"]["result"].get("replayed") is False for o in lib_cmds),
                    "CASE_REVERSE_COVERAGE",
                    "no initial library.command execution observed",
                    method="library.command",
                )
                self._assert(
                    any("result" in o["reply"] and o["reply"]["result"].get("replayed") is True for o in lib_cmds),
                    "CASE_REVERSE_COVERAGE",
                    "no idempotent library.command replay observed",
                    method="library.command",
                )
                self._assert(
                    any(o["reply"].get("error", {}).get("code") == "command_conflict" for o in lib_cmds),
                    "CASE_REVERSE_COVERAGE",
                    "no library.command conflict outcome observed",
                    method="library.command",
                )
                self._assert(
                    any(o["reply"].get("error", {}).get("code") == "stale_revision" for o in lib_cmds),
                    "CASE_REVERSE_COVERAGE",
                    "no library.command stale_revision outcome observed",
                    method="library.command",
                )

            host.shutdown()
        finally:
            host.cleanup()

        # Optional-grant omission slice: omit library.files (and verify locator read is actually attempted and denied)
        if "library.files" in self.declared_caps and "library.read" in self.declared_caps:
            reduced = [g for g in self.all_grants if g != "library.files"]
            host_no_files = self._spawn(grants=reduced)
            try:
                host_no_files.start()
                if "connections" in reduced:
                    host_no_files.wait_connection()
                omit_trigger = self.scenario.get("omit_library_files_trigger")
                if omit_trigger and "actions" in reduced:
                    rep = host_no_files.call("actions.invoke", self._scope_params(host_no_files, {"action": omit_trigger["action"], "input": omit_trigger.get("input", {})}))
                    self._assert("result" in rep, "CASE_OMIT_LIB_FILES", "library.files omission slice failed")
                omitted_reads = host_no_files.reverse_outcomes("library.read")
                self._assert(
                    any(
                        o["params"].get("include_file_locators") is True
                        and o["reply"].get("error", {}).get("code") == "capability_denied"
                        for o in omitted_reads
                    ),
                    "CASE_OMIT_LIB_FILES_UNOBSERVED",
                    "library.files omission slice did not observe denied locator read",
                    method="library.read",
                )
                host_no_files.shutdown()
            finally:
                host_no_files.cleanup()

    def run(
        self,
        *,
        mode: str = "full",
        phase_filter: str | None = None,
        case_filter: str | None = None,
        workers: int = 1,
    ) -> RunReport:
        t0 = time.monotonic()
        coverage_errors = self.check_full_coverage() if mode == "full" else []

        plan: list[tuple[str, str, Any]] = [("smoke", "smoke_basic", self._case_smoke_basic)]
        if mode == "full":
            plan.append(("lifecycle", "lifecycle_negotiation_and_cancel", self._case_lifecycle_negotiation_and_cancel))
            if "connections" in self.declared_caps or "accounts" in self.declared_caps:
                plan.append(("connections", "connections_and_accounts", self._case_connections_and_accounts))
            if "catalogue" in self.declared_caps or "actions" in self.declared_caps:
                plan.append(("catalogue", "catalogue_and_actions", self._case_catalogue_and_actions))
            if self.declared_caps & {"media.resolve", "lease", "resource.fetch", "playback.report"}:
                plan.append(("media", "media_resources_reports", self._case_media_resources_reports))
            if self.declared_caps & {"playlists.write", "feedback", "radio"}:
                plan.append(("playlists", "playlists_feedback_radio", self._case_playlists_feedback_radio))
            if self.declared_caps & {"auth.interaction", "secrets", "library.read", "library.command"}:
                plan.append(("auth_secrets_library", "auth_secrets_library", self._case_auth_secrets_library))

        selected = [
            item
            for item in plan
            if (not phase_filter or item[0] == phase_filter) and (not case_filter or item[1] == case_filter)
        ]
        known_phases = {item[0] for item in plan}
        known_cases = {item[1] for item in plan}
        if phase_filter is not None and phase_filter not in known_phases:
            coverage_errors.append("RUNNER_UNKNOWN_PHASE")
        if case_filter is not None and case_filter not in known_cases:
            coverage_errors.append("RUNNER_UNKNOWN_CASE")
        if not selected and "RUNNER_UNKNOWN_PHASE" not in coverage_errors and "RUNNER_UNKNOWN_CASE" not in coverage_errors:
            coverage_errors.append("RUNNER_ZERO_CASES_SELECTED")

        def execute_one(item: tuple[str, str, Any]) -> CaseVerdict:
            phase, case_name, fn = item
            c0 = time.monotonic()
            try:
                self.adapter.prepare_case(case_name, Path(tempfile.gettempdir()))
                fn()
                return CaseVerdict(
                    phase=phase,
                    case=case_name,
                    passed=True,
                    duration_ms=round((time.monotonic() - c0) * 1000.0, 2),
                )
            except WireViolation as exc:
                safe_method = exc.method if exc.method in self._registry_methods else None
                return CaseVerdict(
                    phase=phase,
                    case=case_name,
                    passed=False,
                    duration_ms=round((time.monotonic() - c0) * 1000.0, 2),
                    diagnostic_code=exc.code,
                    method=safe_method,
                    detail=exc.code,
                )
            except Exception as exc:  # noqa: BLE001
                return CaseVerdict(
                    phase=phase,
                    case=case_name,
                    passed=False,
                    duration_ms=round((time.monotonic() - c0) * 1000.0, 2),
                    diagnostic_code="RUNNER_EXCEPTION",
                    detail=type(exc).__name__,
                )
            finally:
                self.adapter.teardown_case(case_name)

        if workers > 1 and len(selected) > 1:
            with ThreadPoolExecutor(max_workers=min(workers, len(selected))) as pool:
                verdicts = list(pool.map(execute_one, selected))
        else:
            verdicts = [execute_one(item) for item in selected]

        total_ms = round((time.monotonic() - t0) * 1000.0, 2)
        all_passed = bool(verdicts) and not coverage_errors and all(v.passed for v in verdicts)
        return RunReport(
            mode=mode,
            passed=all_passed,
            duration_ms=total_ms,
            cases=verdicts,
            coverage_errors=coverage_errors,
        )


def _resolve_manifest_and_argv(manifest_path: Path | None, scenario: dict[str, Any], scenario_path: Path, argv_override: list[str] | None) -> tuple[dict[str, Any], list[str]]:
    if manifest_path is not None:
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        base_dir = manifest_path.resolve().parent
    elif "manifest_path" in scenario:
        mp = (scenario_path.resolve().parent / scenario["manifest_path"]).resolve()
        manifest = json.loads(mp.read_text(encoding="utf-8"))
        base_dir = mp.parent
    elif "manifest" in scenario:
        manifest = scenario["manifest"]
        base_dir = scenario_path.resolve().parent
    else:
        raise ValueError("neither --manifest nor scenario manifest was supplied")

    if argv_override:
        argv = list(argv_override)
    elif "argv" in scenario:
        raw_argv = list(scenario["argv"])
        argv = [
            sys.executable if tok == "$PYTHON" else str((base_dir / tok).resolve()) if tok.startswith("./") or tok.startswith("../") else tok
            for tok in raw_argv
        ]
    else:
        exe = str((base_dir / manifest["executable"]).resolve())
        argv = [exe, *manifest.get("args", [])]
    return manifest, argv


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Run offline protocol-2 black-box conformance checks.")
    parser.add_argument("--registry", type=Path, default=REGISTRY_PATH, help="Path to registry.json")
    parser.add_argument("--manifest", type=Path, help="Path to extension manifest JSON")
    parser.add_argument("--scenario", type=Path, required=True, help="Path to declarative scenario JSON")
    parser.add_argument("--argv", help="JSON array overriding target helper argv")
    parser.add_argument("--adapter", help="Optional Python module or file providing ScenarioAdapter")
    parser.add_argument("--mode", choices=("smoke", "full"), default="full")
    parser.add_argument("--phase", help="Run only one conformance phase")
    parser.add_argument("--case", help="Run only one conformance case")
    parser.add_argument("--net-sandbox", choices=("none", "unshare-lo"), default="none")
    parser.add_argument("--json", action="store_true", help="Emit structured JSON report")
    args = parser.parse_args(argv)

    registry = load_registry(args.registry)
    scenario = json.loads(args.scenario.read_text(encoding="utf-8"))
    argv_override = json.loads(args.argv) if args.argv else None
    manifest, target_argv = _resolve_manifest_and_argv(args.manifest, scenario, args.scenario, argv_override)
    adapter = _load_adapter(args.adapter)

    runner = ConformanceRunner(
        registry=registry,
        manifest=manifest,
        argv=target_argv,
        scenario=scenario,
        adapter=adapter,
        net_sandbox=args.net_sandbox,
    )
    report = runner.run(mode=args.mode, phase_filter=args.phase, case_filter=args.case)

    if args.json:
        print(json.dumps(asdict(report), sort_keys=True, indent=2))
    else:
        for err in report.coverage_errors:
            print(f"COVERAGE FAIL {err}")
        for v in report.cases:
            status = "PASS" if v.passed else f"FAIL [{v.diagnostic_code}]"
            extra = f" ({v.method})" if v.method else ""
            print(f"{status} {v.phase}/{v.case}{extra} {v.duration_ms} ms")
        print(f"TOTAL {'PASS' if report.passed else 'FAIL'} ({len(report.cases)} cases, {report.duration_ms} ms)")
    return 0 if report.passed else 1


if __name__ == "__main__":
    raise SystemExit(main())
