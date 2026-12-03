#!/usr/bin/env python3
"""Minimal synthetic protocol-2 stub helper with --fault injectors for runner self-tests."""

from __future__ import annotations

import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import struct
import sys
import threading
import time
from typing import Any
import zlib

EXT_ID = "example.conformance.stub"
EXT_VERSION = "2.0.0"

SENTINEL_VALUE = "SYNTHETIC_SECRET_SENTINEL_9941"


def _minimal_png_bytes() -> bytes:
    """Build a valid 1x1 RGBA PNG byte sequence without third-party packages."""
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)
    raw_scanline = b"\x00\x11\x22\x33\xff"
    idat = zlib.compress(raw_scanline)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def _sample_item(key: str, title: str, *, include_listing: bool = True) -> dict[str, Any]:
    item: dict[str, Any] = {
        "ref": {"service": "example", "item": "recording", "key": key},
        "subject_kind": "recording",
        "scope": "public",
        "url": f"https://example.invalid/tracks/{key}",
        "disc_number": 1,
        "track_number": 1,
        "work": {"service": "example", "item": "work", "key": f"work-{key}"},
        "artwork": {"ref": "cover-1", "w": 600, "h": 600},
        "fields": {
            "title": title,
            "released": "2026-01-15",
            "duration_ms": 185000,
            "credits": [
                {"name": "Linked Artist", "artist": {"service": "example", "item": "artist", "key": "art-1"}, "join": " & "},
                {"name": "Unlinked Guest"},
            ],
            "identifiers": [f"example/recording:{key}"],
        },
    }
    if include_listing:
        item["listing"] = {
            "service": "example-music",
            "item": "recording",
            "key": key,
            "scope": "public",
            "playable": True,
            "form": "audio-track",
            "quality": [{"codec": "flac", "sample_rate_hz": 48000, "bit_depth": 16, "channels": 2}],
        }
    return item


class FakeHelper:
    """Protocol-2 stub helper handling all 28 RPCs and 10 frames with optional fault injection."""

    def __init__(self, fault: str | None = None) -> None:
        self.fault = fault
        self._write_lock = threading.Lock()
        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)

        self.granted: set[str] = set()
        self.offered_h2e: list[str] = []
        self.offered_e2h: list[str] = []
        self.scope: tuple[str, int] | None = None
        self._scope_ready = threading.Event()
        self.active_account = "acct-a"
        self.accounts = [
            {"id": "acct-a", "label": "Primary Synthetic", "handle": "@primary", "active": True},
            {"id": "acct-b", "label": "Secondary Synthetic", "handle": "@secondary", "active": False},
        ]

        self._next_out_id = 0
        self._pending_out: dict[int, tuple[threading.Event, dict[str, Any]]] = {}
        self._cancel_events: dict[int, threading.Event] = {}

        self._leases: dict[str, tuple[str, tuple[str, int] | None, int]] = {}
        self._staged_tickets: dict[str, tuple[Path, tuple[str, int]]] = {}
        self._playlists: dict[str, dict[str, Any]] = {
            "pl-1": {
                "id": "pl-1",
                "title": "Synthetic Mix",
                "revision": "pl-rev-1",
                "editable": True,
                "items": [
                    {"item": "trk-1", "occurrence_key": "occ-k1", "title": "First Song", "artist": "Linked Artist", "duration_ms": 185000},
                    {"item": "trk-1", "occurrence_key": "occ-k2", "title": "First Song", "artist": "Linked Artist", "duration_ms": 185000},
                ],
            }
        }
        self._radio_sessions: dict[str, dict[str, Any]] = {}
        self._auth_flows: dict[str, dict[str, Any]] = {}
        self._workers: list[threading.Thread] = []
        self._eof = False

    def _spawn_worker(self, target: Any, *args: Any) -> None:
        worker = threading.Thread(target=target, args=args, daemon=True)
        with self._lock:
            self._workers = [t for t in self._workers if t.is_alive()]
            self._workers.append(worker)
        worker.start()

    def _emit_raw(self, raw: bytes) -> None:
        with self._write_lock:
            if self._eof:
                return
            try:
                sys.stdout.buffer.write(raw)
                sys.stdout.buffer.flush()
            except (BrokenPipeError, OSError, ValueError):
                return

    def _emit(self, msg: dict[str, Any]) -> None:
        raw = (json.dumps(msg, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")
        self._emit_raw(raw)

    def _scope_obj(self) -> dict[str, Any]:
        if self.scope is None:
            return {}
        return {"connection": self.scope[0], "generation": self.scope[1]}

    def _send_reverse(self, method: str, params: dict[str, Any], *, override_id: int | None = None, deadline_ms: int = 4000) -> tuple[int, threading.Event, dict[str, Any]]:
        with self._lock:
            if override_id is not None:
                req_id = override_id
            else:
                self._next_out_id += 1
                req_id = self._next_out_id
            ev = threading.Event()
            box: dict[str, Any] = {}
            self._pending_out[req_id] = (ev, box)
        self._emit({
            "v": 2,
            "type": "request",
            "id": req_id,
            "method": method,
            "params": params,
            "deadline_ms": deadline_ms,
        })
        return req_id, ev, box

    def _call_reverse(self, method: str, params: dict[str, Any], *, override_id: int | None = None) -> dict[str, Any]:
        _, ev, box = self._send_reverse(method, params, override_id=override_id)
        if not ev.wait(timeout=4.0):
            return {"error": {"code": "timeout"}}
        return box.get("reply", {"error": {"code": "timeout"}})

    def _reply_ok(self, req_id: int, result: dict[str, Any]) -> None:
        self._emit({"v": 2, "type": "reply", "id": req_id, "result": result})

    def _reply_err(self, req_id: int, code: str, **extra: Any) -> None:
        err: dict[str, Any] = {"code": code}
        err.update(extra)
        self._emit({"v": 2, "type": "reply", "id": req_id, "error": err})

    def _handle_hello(self, msg: dict[str, Any]) -> None:
        self.granted = set(msg.get("granted", []))
        offered = msg.get("methods", {})
        self.offered_h2e = list(offered.get("host_to_extension", []))
        self.offered_e2h = list(offered.get("extension_to_host", []))

        if self.fault == "v1-hello":
            self._emit({
                "v": 1,
                "type": "hello",
                "protocol_version": 1,
                "extension": {"id": EXT_ID, "version": EXT_VERSION},
                "capabilities": sorted(self.granted),
            })
            return

        if self.fault == "bad-utf8":
            self._emit_raw(b"\xff\xfe\xfd\n")
            return

        h2e_out = list(self.offered_h2e)
        if self.fault == "unoffered-method":
            h2e_out.append("bogus.method")

        self._emit({
            "v": 2,
            "type": "hello",
            "protocol_version": 2,
            "extension": {"id": EXT_ID, "version": EXT_VERSION},
            "capabilities": sorted(self.granted),
            "features": dict(msg.get("features", {})),
            "methods": {
                "host_to_extension": sorted(set(h2e_out)),
                "extension_to_host": sorted(set(self.offered_e2h)),
            },
        })

        if self.fault == "leak-log":
            self._emit({"v": 2, "type": "log", "level": "info", "message": f"debug {SENTINEL_VALUE}"})
        if self.fault == "leak-invalid-v":
            self._emit({"v": SENTINEL_VALUE, "type": "log"})
        if self.fault == "leak-stderr":
            sys.stderr.write(f"stderr debug {SENTINEL_VALUE}\n")
            sys.stderr.flush()
        if self.fault == "leak-stderr-split":
            sys.stderr.buffer.write(b"x" * 4095 + SENTINEL_VALUE.encode("utf-8"))
            sys.stderr.buffer.flush()
        if self.fault == "leak-stderr-post-cap":
            sys.stderr.buffer.write(b"x" * (65536 + 4095) + SENTINEL_VALUE.encode("utf-8"))
            sys.stderr.buffer.flush()
        if self.fault == "unsolicited-id":
            self._reply_ok(999, {"unexpected": True})

        self._emit({"v": 2, "type": "notify", "name": "status", "data": {"state": "ready"}})

        # Start post-hello bootstrap on a worker thread so stdin reading never blocks
        self._spawn_worker(self._post_hello_bootstrap)

    def _post_hello_bootstrap(self) -> None:
        conn_handle: tuple[int, threading.Event, dict[str, Any]] | None = None
        if "connections" in self.granted:
            if self.fault == "id-backwards":
                conn_handle = self._send_reverse("connections.open", {"account": self.active_account, "name": "Primary"}, override_id=2)
                if "secrets" in self.granted:
                    self._send_reverse("secrets.get", {"credential": "app-api-key"}, override_id=1)
                else:
                    self._send_reverse("connections.open", {"account": self.active_account, "name": "Primary"}, override_id=1)
            else:
                conn_handle = self._send_reverse("connections.open", {"account": self.active_account, "name": "Primary"})

        # Pre-connection application credential read (succeeds even while connections.open is in flight)
        if "secrets" in self.granted and self.fault != "id-backwards":
            if self.fault == "extra-secret-param":
                self._call_reverse("secrets.get", {"credential": "app-api-key", "scope": "application"})
            else:
                self._call_reverse("secrets.get", {"credential": "app-api-key"})

        if conn_handle is not None:
            _, ev, box = conn_handle
            if ev.wait(timeout=4.0):
                rep = box.get("reply", {})
                if "result" in rep:
                    r = rep["result"]
                    self.scope = (r["connection"], r["generation"])
                    self._scope_ready.set()
                    if "catalogue" in self.granted:
                        self._emit({
                            "v": 2,
                            "type": "notify",
                            "name": "status",
                            "data": {"capability": "catalogue", "state": "ready", **self._scope_obj()},
                        })
                    if "work.status" in self.granted:
                        self._emit({
                            "v": 2,
                            "type": "notify",
                            "name": "work.status",
                            "data": {"active": 0, "pending": 1, "unknown": 0, **self._scope_obj()},
                        })

    def _check_scope(self, params: dict[str, Any]) -> tuple[str, int] | None:
        if "connection" in params and "generation" in params:
            return (params["connection"], params["generation"])
        return None

    def _dispatch_request(self, msg: dict[str, Any]) -> None:
        req_id = msg["id"]
        method = msg["method"]
        params = msg["params"]
        req_scope = self._check_scope(params)
        if req_scope is not None and self.scope is None:
            self._scope_ready.wait(timeout=3.0)

        if req_scope is not None and self.scope is not None and req_scope != self.scope:
            self._reply_err(req_id, "stale_connection", connection=req_scope[0], generation=req_scope[1])
            return

        if method == "catalogue.page":
            self._handle_catalogue_page(req_id, params)
        elif method == "catalogue.search":
            self._reply_ok(req_id, {**self._scope_obj(), "items": [_sample_item("trk-1", f"Result: {params.get('query', '')}")], "next": None, "total_count": 1})
        elif method == "catalogue.detail":
            self._handle_catalogue_detail(req_id, params)
        elif method == "catalogue.hydrate":
            self._handle_catalogue_hydrate(req_id, params)
        elif method == "actions.invoke":
            self._handle_actions_invoke(req_id, params, req_scope)
        elif method == "media.resolve":
            self._handle_media_resolve(req_id, params, req_scope)
        elif method == "lease.check":
            self._handle_lease_check(req_id, params, req_scope)
        elif method == "lease.release":
            self._handle_lease_release(req_id, params, req_scope)
        elif method == "resource.fetch":
            self._handle_resource_fetch(req_id, params)
        elif method == "resource.consumed":
            self._handle_resource_consumed(req_id, params)
        elif method == "playlists.list":
            summaries = [
                {"id": p["id"], "title": p["title"], "revision": p["revision"], "editable": p["editable"], "item_count": len(p["items"])}
                for p in self._playlists.values()
            ]
            echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
            self._reply_ok(req_id, {**echo, "playlists": summaries, "next": None})
        elif method == "playlists.read":
            self._handle_playlists_read(req_id, params, req_scope)
        elif method == "playlists.apply_diff":
            self._handle_playlists_apply_diff(req_id, params, req_scope)
        elif method == "track.feedback":
            self._handle_track_feedback(req_id, params, req_scope)
        elif method == "radio.start":
            self._handle_radio_start(req_id, params, req_scope)
        elif method == "radio.next":
            self._handle_radio_next(req_id, params, req_scope)
        elif method == "radio.tune":
            self._handle_radio_tune(req_id, params, req_scope)
        elif method == "accounts.list":
            self._reply_ok(req_id, {**self._scope_obj(), "accounts": self.accounts})
        elif method == "accounts.switch":
            self._handle_accounts_switch(req_id, params, req_scope)
        elif method == "auth.begin":
            self._handle_auth_begin(req_id, params)
        elif method == "auth.answer":
            self._handle_auth_answer(req_id, params)
        else:
            self._reply_err(req_id, "unsupported")

    def _handle_catalogue_page(self, req_id: int, params: dict[str, Any]) -> None:
        dest = params.get("destination")
        if self.fault == "wrong-error-code":
            self._reply_err(req_id, "secret_missing")
            return
        if self.fault == "oversized-line":
            self._reply_ok(req_id, {**self._scope_obj(), "items": [_sample_item("trk-1", "x" * 1100000)], "next": None})
            return
        if self.fault == "oversized-page":
            self._reply_ok(req_id, {**self._scope_obj(), "items": [_sample_item("trk-1", "First Song")] * 101, "next": None, "total_count": 101})
            return
        if self.fault == "result-and-error":
            self._emit({"v": 2, "type": "reply", "id": req_id, "result": {**self._scope_obj(), "items": [], "next": None}, "error": {"code": "busy"}})
            return
        if self.fault == "bad-scope-echo":
            assert self.scope is not None
            self._reply_ok(req_id, {"connection": self.scope[0], "generation": self.scope[1] + 99, "items": [], "next": None})
            return
        if self.fault == "bad-retry-after":
            self._reply_err(req_id, "rate_limited", retry_after_ms=999999)
            return

        if dest == "hold-for-cancel":
            cancel_ev = threading.Event()
            with self._lock:
                self._cancel_events[req_id] = cancel_ev
            self._emit({
                "v": 2,
                "type": "notify",
                "name": "status",
                "data": {"capability": "catalogue", "state": "degraded", "reason": "barrier_ready", **self._scope_obj()},
            })
            if cancel_ev.wait(timeout=3.0):
                self._reply_err(req_id, "canceled")
            else:
                self._reply_ok(req_id, {**self._scope_obj(), "items": [], "next": None})
            with self._lock:
                self._cancel_events.pop(req_id, None)
            return

        if dest not in ("discover", "favorites"):
            self._reply_err(req_id, "unknown_destination")
            return

        cursor = params.get("cursor")
        if cursor is None:
            payload = {**self._scope_obj(), "items": [_sample_item("trk-1", "First Song")], "next": "page-2", "total_count": 2}
        elif cursor == "page-2":
            payload = {**self._scope_obj(), "items": [_sample_item("trk-2", "Second Song")], "next": None, "total_count": 2}
        else:
            self._reply_err(req_id, "stale_cursor")
            return
        self._reply_ok(req_id, payload)
        if self.fault == "duplicate-reply":
            self._reply_ok(req_id, payload)

    def _handle_catalogue_detail(self, req_id: int, params: dict[str, Any]) -> None:
        if self.fault == "retired-v1-error":
            self._reply_err(req_id, "unknown_item")
            return
        ref = params.get("ref", {})
        if ref.get("key") == "trk-1":
            self._reply_ok(req_id, {**self._scope_obj(), "item": _sample_item("trk-1", "First Song"), "items": [], "next": None})
        else:
            self._reply_err(req_id, "removed")

    def _handle_catalogue_hydrate(self, req_id: int, params: dict[str, Any]) -> None:
        entries = []
        for ref in params.get("refs", []):
            if ref.get("key") == "trk-1":
                entries.append({"ref": ref, "item": _sample_item("trk-1", "First Song")})
            elif ref.get("key") == "unsupported-key":
                entries.append({"ref": ref, "error": {"code": "unsupported"}})
            else:
                entries.append({"ref": ref, "error": {"code": "removed"}})
        self._reply_ok(req_id, {**self._scope_obj(), "entries": entries})

    def _handle_actions_invoke(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        action = params.get("action")
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        if action == "menu-ping":
            self._reply_ok(req_id, {**echo, "kind": "message", "text": "Menu ready"})
            return
        if action == "queue-collection":
            self._reply_ok(req_id, {**echo, "kind": "enqueue", "items": [{"item": "trk-1", "title": "First Song", "artist": "Linked Artist", "duration_ms": 185000}], "next": None})
            return
        if action == "run-reverse-suite":
            if self.fault == "reverse-noop":
                self._reply_ok(req_id, {**echo, "kind": "message", "text": "Reverse suite ok"})
                return
            ok, err_detail = self._run_reverse_suite(req_scope)
            if ok:
                self._reply_ok(req_id, {**echo, "kind": "message", "text": "Reverse suite ok"})
            else:
                self._reply_err(req_id, "invalid_request", message=err_detail)
            return
        if action == "check-omit-library-files":
            if self.fault == "omit-locator-noop":
                self._reply_ok(req_id, {**echo, "kind": "message", "text": "Locator denied as expected"})
                return
            lib_params = {"query": "sources", "include_file_locators": True, **echo}
            rep = self._call_reverse("library.read", lib_params)
            if rep.get("error", {}).get("code") == "capability_denied":
                self._reply_ok(req_id, {**echo, "kind": "message", "text": "Locator denied as expected"})
            else:
                self._reply_err(req_id, "invalid_request")
            return
        self._reply_err(req_id, "removed")

    def _run_reverse_suite(self, req_scope: tuple[str, int] | None) -> tuple[bool, str]:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        if "secrets" in self.granted:
            # 1. Pre-provisioned application credential read
            app_rep = self._call_reverse("secrets.get", {"credential": "app-api-key"})
            if "result" not in app_rep or not app_rep["result"].get("revision"):
                return False, "app secrets.get failed"
            # 2. User-provisioned application credential refuses put with secret_denied
            deny_rep = self._call_reverse("secrets.put", {"credential": "app-api-key", "value": "override"})
            if deny_rep.get("error", {}).get("code") != "secret_denied":
                return False, "user credential put was not secret_denied"
            # 3. Expired credential returns credential_expired
            exp_rep = self._call_reverse("secrets.get", {"credential": "expired-token"})
            if exp_rep.get("error", {}).get("code") != "credential_expired":
                return False, "expired credential did not return credential_expired"
            # 4. Account flow credential put -> get -> delete
            if req_scope is not None:
                put_rep = self._call_reverse("secrets.put", {"credential": "session-token", "value": "tok-v2", **echo})
                if "result" not in put_rep:
                    return False, "account secrets.put failed"
                get_rep = self._call_reverse("secrets.get", {"credential": "session-token", **echo})
                if get_rep.get("result", {}).get("value") != "tok-v2":
                    return False, "account secrets.get mismatch"
                del_rep = self._call_reverse("secrets.delete", {"credential": "session-token", **echo})
                if "result" not in del_rep:
                    return False, "account secrets.delete failed"

        if "library.read" in self.granted:
            src_rep = self._call_reverse("library.read", {"query": "sources", "include_file_locators": "library.files" in self.granted, "limit": 1, **echo})
            if "result" not in src_rep:
                return False, "library.read sources failed"
            rev = src_rep["result"]["revision"]
            if src_rep["result"].get("next"):
                p2 = self._call_reverse("library.read", {"query": "sources", "cursor": src_rep["result"]["next"], "limit": 1, **echo})
                if "result" not in p2:
                    return False, "library.read cursor failed"
            pers = self._call_reverse("library.read", {"query": "personal", **echo})
            qocc = self._call_reverse("library.read", {"query": "queue-occurrences", **echo})
            if "result" not in pers or "result" not in qocc:
                return False, "library.read personal/queue failed"

            if "library.command" in self.granted:
                cmd_args = {"items": ["trk-1"]}
                c1 = self._call_reverse("library.command", {"operation_id": "op-1", "command": "enqueue", "expected_revision": rev, "args": cmd_args, **echo})
                if "result" not in c1 or c1["result"].get("replayed") is not False:
                    return False, "library.command enqueue failed"
                # Exact replay
                c2 = self._call_reverse("library.command", {"operation_id": "op-1", "command": "enqueue", "expected_revision": rev, "args": cmd_args, **echo})
                if "result" not in c2 or c2["result"].get("replayed") is not True:
                    return False, "library.command exact replay failed"
                # Conflict on changed args
                c3 = self._call_reverse("library.command", {"operation_id": "op-1", "command": "enqueue", "expected_revision": rev, "args": {"items": ["trk-2"]}, **echo})
                if c3.get("error", {}).get("code") != "command_conflict":
                    return False, "library.command conflict check failed"
                # Stale revision
                c4 = self._call_reverse("library.command", {"operation_id": "op-2", "command": "propose-link", "expected_revision": "stale-rev", "args": {"listing": "l1", "recording": "r1"}, **echo})
                if c4.get("error", {}).get("code") != "stale_revision":
                    return False, "library.command stale_revision check failed"
        return True, ""

    def _handle_media_resolve(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        policy = params.get("policy", {})
        if policy.get("mode") == "strict" and policy.get("rendition", {}).get("bit_depth", 16) > 16:
            self._reply_err(req_id, "rendition_unavailable")
            return
        now_ms = int(time.time() * 1000)
        expires = now_ms + 300000
        occ = params.get("occurrence", "occ-1")
        lease = "lease-tok-1"
        if "lease" in self.granted:
            self._leases[lease] = (occ, req_scope, expires)
        report_ctx: dict[str, Any] = {"stream_id": "opaque-1"}
        if self.fault == "leak-report-context":
            report_ctx["leaked"] = SENTINEL_VALUE
        res: dict[str, Any] = {
            **echo,
            "occurrence": occ,
            "handle": {
                "url": "https://example.invalid/stream/trk-1.flac",
                "delivery_kind": "direct",
                "expires_at_ms": expires,
                "report_context": report_ctx,
            },
            "rendition": {
                "requested": policy.get("rendition", {}),
                "actual": {"codec": "flac", "sample_rate_hz": 48000, "bit_depth": 16, "channels": 2},
            },
            "artwork": {"ref": "cover-1", "w": 600, "h": 600},
            "metadata": {
                "title": "First Song",
                "artist": "Linked Artist",
                "date": "2026-01-15",
                "url": "https://example.invalid/tracks/trk-1",
            },
        }
        if "lease" in self.granted:
            res["lease"] = lease
        self._reply_ok(req_id, res)

    def _handle_lease_check(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        rec = self._leases.get(params.get("lease", ""))
        if rec is None or rec[0] != params.get("occurrence") or rec[1] != req_scope:
            self._reply_err(req_id, "lease_unavailable")
            return
        self._reply_ok(req_id, {**echo, "expires_at_ms": rec[2]})

    def _handle_lease_release(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        tok = params.get("lease", "")
        if tok not in self._leases:
            self._reply_err(req_id, "lease_unavailable")
            return
        self._leases.pop(tok, None)
        self._reply_ok(req_id, {**echo, "released": True})

    def _handle_resource_fetch(self, req_id: int, params: dict[str, Any]) -> None:
        ticket = params.get("ticket", "")
        cache_dir = Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
        rel = f"staged/{ticket}.png"
        full = cache_dir / rel
        full.parent.mkdir(parents=True, exist_ok=True)
        png = _minimal_png_bytes()
        full.write_bytes(png)
        assert self.scope is not None
        self._staged_tickets[ticket] = (full, self.scope)
        self._reply_ok(req_id, {
            **self._scope_obj(),
            "ticket": ticket,
            "path": rel,
            "mime": "image/png",
            "size": len(png),
            "sha256": sha256(png).hexdigest(),
        })

    def _handle_resource_consumed(self, req_id: int, params: dict[str, Any]) -> None:
        ticket = params.get("ticket", "")
        entry = self._staged_tickets.pop(ticket, None)
        if entry is None or entry[1] != self.scope:
            self._reply_err(req_id, "stale_ticket")
            return
        try:
            entry[0].unlink(missing_ok=True)
        except OSError:
            pass
        self._reply_ok(req_id, {**self._scope_obj(), "ticket": ticket, "released": True})

    def _handle_playlists_read(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        pl = self._playlists.get(params.get("playlist_id", ""))
        if pl is None:
            self._reply_err(req_id, "removed")
            return
        self._reply_ok(req_id, {
            **echo,
            "playlist_id": pl["id"],
            "title": pl["title"],
            "revision": pl["revision"],
            "editable": pl["editable"],
            "items": pl["items"],
            "next": None,
        })

    def _handle_playlists_apply_diff(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        pl = self._playlists.get(params.get("playlist_id", ""))
        if pl is None:
            self._reply_err(req_id, "removed")
            return
        if params.get("expected_revision") and params["expected_revision"] != pl["revision"]:
            self._reply_err(req_id, "revision_conflict")
            return
        ops = params.get("ops", [])
        valid_ops = {"create", "rename", "add", "move_before", "remove"}
        if not isinstance(ops, list) or any(not isinstance(o, dict) or o.get("op") not in valid_ops for o in ops):
            self._reply_err(req_id, "invalid_diff")
            return
        occ_out: list[dict[str, str]] = []
        for op in ops:
            if op["op"] == "rename":
                pl["title"] = op["title"]
            elif op["op"] == "add":
                key = f"occ-k{len(pl['items']) + 1}"
                pl["items"].append({"item": op["item"], "occurrence_key": key, "title": op["item"]})
                occ_out.append({"item": op["item"], "occurrence_key": key})
        num = int(pl["revision"].split("-")[-1]) + 1
        pl["revision"] = f"pl-rev-{num}"
        self._reply_ok(req_id, {**echo, "playlist_id": pl["id"], "revision": pl["revision"], "occurrence_keys": occ_out})

    def _handle_track_feedback(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        fb = params.get("feedback")
        if fb not in ("like", "clear"):
            self._reply_err(req_id, "unsupported")
            return
        self._reply_ok(req_id, {**echo, "item": params.get("item", ""), "feedback": fb})

    def _handle_radio_start(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        sid = "radio-sess-1"
        self._radio_sessions[sid] = {"scope": req_scope, "chip": "chill"}
        self._reply_ok(req_id, {
            **echo,
            "session_id": sid,
            "title": "Synthetic Radio",
            "tracks": [{"item": "trk-1", "title": "First Song"}],
            "chips": [{"id": "chill", "label": "Chill", "active": True}, {"id": "upbeat", "label": "Upbeat", "active": False}],
            "next_cursor": "rad-cur-1",
        })

    def _handle_radio_next(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        if params.get("session_id") not in self._radio_sessions:
            self._reply_err(req_id, "unknown_session")
            return
        if params.get("cursor") != "rad-cur-1":
            self._reply_err(req_id, "stale_cursor")
            return
        self._reply_ok(req_id, {
            **echo,
            "session_id": params["session_id"],
            "tracks": [{"item": "trk-2", "title": "Second Song"}],
            "next_cursor": None,
        })

    def _handle_radio_tune(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        echo = {"connection": req_scope[0], "generation": req_scope[1]} if req_scope else {}
        sess = self._radio_sessions.get(params.get("session_id", ""))
        if sess is None:
            self._reply_err(req_id, "unknown_session")
            return
        chip = params.get("chip")
        if chip not in ("chill", "upbeat"):
            self._reply_err(req_id, "invalid_chip")
            return
        sess["chip"] = chip
        self._reply_ok(req_id, {
            **echo,
            "session_id": params["session_id"],
            "title": f"Synthetic Radio ({chip})",
            "tracks": [{"item": "trk-2", "title": "Second Song"}],
            "chips": [{"id": "chill", "label": "Chill", "active": chip == "chill"}, {"id": "upbeat", "label": "Upbeat", "active": chip == "upbeat"}],
            "next_cursor": None,
        })

    def _handle_accounts_switch(self, req_id: int, params: dict[str, Any], req_scope: tuple[str, int] | None) -> None:
        target = params.get("account_id")
        switch_id = params.get("switch_id")
        found = next((a for a in self.accounts if a["id"] == target), None)
        if found is None:
            self._reply_err(req_id, "removed")
            return
        orig_scope = req_scope or self.scope
        assert orig_scope is not None
        if self.fault == "wrong-switch":
            open_rep = self._call_reverse("connections.open", {"account": "wrong-account", "name": found["label"], "switch_id": "wrong-switch"})
        else:
            open_rep = self._call_reverse("connections.open", {"account": target, "name": found["label"], "switch_id": switch_id})
        if "result" not in open_rep:
            self._reply_err(req_id, "connection_busy")
            return
        self.active_account = target
        for a in self.accounts:
            a["active"] = (a["id"] == target)
        self.scope = (open_rep["result"]["connection"], open_rep["result"]["generation"])
        self._reply_ok(req_id, {
            "connection": orig_scope[0],
            "generation": orig_scope[1],
            "account_id": target,
            "switch_id": switch_id,
        })

    def _handle_auth_begin(self, req_id: int, params: dict[str, Any]) -> None:
        flow = params["flow"]
        rep = self._call_reverse("auth.interaction", {
            **self._scope_obj(),
            "flow": flow,
            "kind": "text-input",
            "field": "email",
            "purpose": "Enter synthetic account email",
            "expires_in_ms": 60000,
        })
        if "result" not in rep:
            self._reply_err(req_id, rep.get("error", {}).get("code", "interaction_unavailable"))
            return
        tkt = rep["result"]["ticket"]
        self._auth_flows[flow] = {"step": 1, "ticket": tkt}
        self._reply_ok(req_id, {**self._scope_obj(), "ticket": tkt})

    def _handle_auth_answer(self, req_id: int, params: dict[str, Any]) -> None:
        flow = params.get("flow", "")
        ticket = params.get("ticket", "")
        if self.fault == "auth-continue-noop":
            self._reply_ok(req_id, {**self._scope_obj(), "ticket": ticket, "accepted": True, "continue": True})
            return
        fstate = self._auth_flows.get(flow)
        if fstate is None or fstate["ticket"] != ticket:
            self._reply_err(req_id, "stale_interaction")
            return
        if fstate["step"] == 1:
            if self.fault == "auth-continue-no-loopback":
                rep = self._call_reverse("auth.interaction", {
                    **self._scope_obj(),
                    "flow": flow,
                    "kind": "confirm",
                    "purpose": "Confirm synthetic sign-in without loopback",
                    "expires_in_ms": 60000,
                })
                if "result" not in rep:
                    self._reply_err(req_id, "interaction_unavailable")
                    return
                fstate["step"] = 2
                fstate["ticket"] = rep["result"]["ticket"]
                self._reply_ok(req_id, {**self._scope_obj(), "ticket": ticket, "accepted": True, "continue": True})
                return
            rep = self._call_reverse("auth.interaction", {
                **self._scope_obj(),
                "flow": flow,
                "kind": "loopback-wait",
                "path": "/cb",
                "purpose": "Complete loopback sign-in",
                "expires_in_ms": 60000,
            })
            if "result" not in rep:
                self._reply_err(req_id, "interaction_unavailable")
                return
            fstate["step"] = 2
            fstate["ticket"] = rep["result"]["ticket"]
            self._reply_ok(req_id, {**self._scope_obj(), "ticket": ticket, "accepted": True, "continue": True})
            return
        self._auth_flows.pop(flow, None)
        self._reply_ok(req_id, {**self._scope_obj(), "ticket": ticket, "accepted": True})

    def _handle_playback_event(self, msg: dict[str, Any]) -> None:
        seq = msg["seq"]
        state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
        journal = state_dir / "accepted_reports.json"
        records: list[dict[str, Any]] = []
        if journal.is_file():
            records = json.loads(journal.read_text(encoding="utf-8"))
        if msg["data"] not in records:
            records.append(msg["data"])
            journal.write_text(json.dumps(records), encoding="utf-8")
        self._emit({"v": 2, "type": "ack", "seq": seq})

    def run(self) -> int:
        for raw in sys.stdin.buffer:
            msg = json.loads(raw.decode("utf-8"))
            ftype = msg.get("type")
            if ftype == "hello":
                self._handle_hello(msg)
            elif ftype == "reply":
                rid = msg["id"]
                with self._lock:
                    waiter = self._pending_out.pop(rid, None)
                if waiter is not None:
                    ev, box = waiter
                    box["reply"] = msg
                    ev.set()
            elif ftype == "request":
                self._spawn_worker(self._dispatch_request, msg)
            elif ftype == "cancel":
                cid = msg["id"]
                with self._lock:
                    cev = self._cancel_events.get(cid)
                if cev is not None:
                    cev.set()
            elif ftype == "event" and msg.get("name") == "playback.session":
                self._handle_playback_event(msg)
            elif ftype == "notify":
                pass
        with self._write_lock:
            self._eof = True
        with self._lock:
            self._scope_ready.set()
            for ev, _ in self._pending_out.values():
                ev.set()
            self._pending_out.clear()
            for cev in self._cancel_events.values():
                cev.set()
            workers = list(self._workers)
        for worker in workers:
            worker.join(timeout=0.25)
        return 23 if self.fault == "eof-crash" else 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Synthetic protocol-2 stub helper for conformance self-tests.")
    parser.add_argument("--fault", help="Inject a named protocol violation fault")
    args = parser.parse_args(argv)
    return FakeHelper(fault=args.fault).run()


if __name__ == "__main__":
    raise SystemExit(main())
