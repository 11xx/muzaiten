#!/usr/bin/env python3
"""Synthetic offline fixture exercising E1b leases, reporting, library.read and library.command."""

import argparse
import json
import os
from pathlib import Path
import sqlite3
import sys
import time
import wave


def write_wav(path: Path, sample_count: int = 800) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists():
        with wave.open(str(path), "wb") as wav:
            wav.setnchannels(1)
            wav.setsampwidth(2)
            wav.setframerate(8000)
            wav.writeframes(b"\0\0" * sample_count)
    return path


def emit(msg: dict) -> None:
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def append_jsonl(path: Path, obj: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a", encoding="utf-8") as fh:
        fh.write(json.dumps(obj, separators=(",", ":")) + "\n")


class E1bFixture:
    def __init__(self, args):
        self.args = args
        self.data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
        self.state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
        self.cache_dir = Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
        self.data_dir.mkdir(parents=True, exist_ok=True)
        self.state_dir.mkdir(parents=True, exist_ok=True)
        self.cache_dir.mkdir(parents=True, exist_ok=True)
        self.audio = write_wav(self.data_dir / "fixture.wav")
        self.granted = set()
        self.connection = None  # (id, generation)
        self.next_out_id = 1
        self.pending_out = {}  # out_id -> callback
        self.next_lease = 1
        self.next_delayed_source = 1
        self.leases = {}  # token -> (conn_tuple, occurrence, expires_at_ms)
        self.account = args.account
        self.fault = args.fault or ""
        self.check_calls = 0
        self.held_ack = None

        with (self.state_dir / "launches").open("a", encoding="utf-8") as fh:
            fh.write(f"{os.getpid()}\n")
        (self.state_dir / "pid").write_text(str(os.getpid()), encoding="utf-8")

        self.db = sqlite3.connect(self.state_dir / "accepted.sqlite")
        self.db.execute(
            "CREATE TABLE IF NOT EXISTS accepted ("
            "seq INTEGER NOT NULL, session TEXT NOT NULL, event_seq INTEGER NOT NULL, "
            "payload TEXT NOT NULL, PRIMARY KEY(session, event_seq))"
        )
        self.db.execute(
            "CREATE TABLE IF NOT EXISTS receipts (id INTEGER PRIMARY KEY AUTOINCREMENT, seq INTEGER NOT NULL)"
        )
        self.db.commit()

    def send_request(self, method: str, params: dict, on_reply, deadline_ms: int = 4000) -> int:
        req_id = self.next_out_id
        self.next_out_id += 1
        self.pending_out[req_id] = on_reply
        emit({"type": "request", "id": req_id, "method": method, "params": params, "deadline_ms": deadline_ms})
        return req_id

    def open_connection(self, account: str, on_done=None):
        def finish(msg):
            if "result" in msg:
                res = msg["result"]
                self.connection = (res["connection"], res["generation"])
                append_jsonl(self.state_dir / "connections.jsonl", res)
                if "catalogue" in self.granted:
                    emit({"type": "notify", "name": "status", "data": {
                        **self.scope_fields(), "capability": "catalogue", "state": "ready"}})
            if on_done:
                on_done(msg)

        self.send_request("connections.open", {"account": account, "name": f"Account {account}"}, finish)

    def scope_fields(self) -> dict:
        if self.connection:
            return {"connection": self.connection[0], "generation": self.connection[1]}
        return {}

    def reply_ok(self, req_id: int, result: dict) -> None:
        emit({"type": "reply", "id": req_id, "result": result})

    def reply_err(self, req_id: int, code: str, message: str = "") -> None:
        err = {"code": code}
        if message:
            err["message"] = message
        emit({"type": "reply", "id": req_id, "error": err})

    def handle_resolve(self, req_id: int, params: dict) -> None:
        if self.fault in ("timing", "timing-ipc", "agent-drive"):
            if os.environ.get("MUZAITEN_PLAYBACK_TIMING") == "1":
                stamp = time.clock_gettime_ns(time.CLOCK_MONOTONIC) // 1000
                line = f"playback {stamp // 1000}.{stamp % 1000:03d} ext:{self.args.id} {req_id} resolve.received 1"
                sys.stderr.write("private-stderr-canary\nplayback https://private-stderr-canary\n")
                sys.stderr.write("x" * 8192 + line + "\n" + line[:12])
                sys.stderr.flush()
                time.sleep(0.015)
                sys.stderr.write(line[12:] + "\n")
                if self.fault in ("timing-ipc", "agent-drive"):
                    sys.stderr.write(line.replace("resolve.received 1", "first-audio-rendered 0") + "\n")
            else:
                sys.stderr.write(f"playback 0.000 ext:{self.args.id} {req_id} disabled 1\n")
            sys.stderr.flush()
        append_jsonl(self.state_dir / "resolves.jsonl", params)
        if params.get("item") == "held-prepare" and params.get("purpose") == "prepare-next":
            return
        if self.fault == "prefetch-pushback" and params.get("purpose") == "prefetch":
            if params.get("occurrence") == "no-hint":
                self.reply_err(req_id, "prefetch_declined")
                return
            emit({"type": "reply", "id": req_id,
                  "error": {"code": "capacity_exhausted", "retry_after_ms": 60000}})
            return
        item = params.get("item", "")
        if item == "typed-refusal":
            sys.stderr.write("fixture-private-label\nresolve reason=fixture-private-label\n")
            sys.stderr.write("resolve reason=below_floor token=synthetic-secret https://example.invalid/private\n")
            sys.stderr.flush()
            emit({"type": "reply", "id": req_id, "error": {
                "code": "rendition_unavailable", "reason": "below_floor"}})
            return
        if item in ("typed-player-declined", "fixture-private-label"):
            if item == "fixture-private-label":
                sys.stderr.write("fixture-private-label\n" * 205 + "resolve reason=player_declined\n")
                sys.stderr.flush()
            emit({"type": "reply", "id": req_id, "error": {
                "code": "unavailable", "reason": "player_declined" if item == "typed-player-declined" else item}})
            return
        occurrence = params.get("occurrence", "")
        purpose = params.get("purpose", "play")
        policy = params.get("policy") or {"mode": "best"}
        mode = policy.get("mode", "best")
        requested = policy.get("rendition") or {}

        if item == "track-fail":
            self.reply_err(req_id, "source_unavailable", "Source unavailable")
            return

        # Per-track entitlements: album-advertised hi-res does NOT entitle track-cd-on-hires-album.
        if item in {"track-hires", "native-delayed"}:
            hires = {"codec": "flac", "sample_rate_hz": 96000, "bit_depth": 24, "channels": 2}
            cd = {"codec": "flac", "sample_rate_hz": 44100, "bit_depth": 16, "channels": 2}
            actual = cd if (mode == "strict" and requested.get("bit_depth") == 16) else hires
        elif item == "track-cd-on-hires-album":
            actual = {"codec": "flac", "sample_rate_hz": 44100, "bit_depth": 16, "channels": 2}
            if mode == "strict":
                req_bd = requested.get("bit_depth", 0)
                req_sr = requested.get("sample_rate_hz", 0)
                if (req_bd and req_bd > 16) or (req_sr and req_sr > 44100):
                    if self.fault != "strict-lie":
                        self.reply_err(req_id, "rendition_unavailable", "Track is only entitled to 16/44.1")
                        return
        else:
            actual = {"codec": "flac", "sample_rate_hz": 44100, "bit_depth": 16, "channels": 2}
            if mode == "strict":
                if (requested.get("bit_depth", 0) > 16) or (requested.get("sample_rate_hz", 0) > 44100):
                    if self.fault != "strict-lie":
                        self.reply_err(req_id, "rendition_unavailable", "Rendition unavailable")
                        return

        now_ms = int(time.time() * 1000)
        ttl_ms = 10000 if self.fault == "short-ttl" else 3600000
        expires_at = now_ms + ttl_ms

        if item in {"native-first", "native-second"}:
            url = write_wav(self.data_dir / f"{item}.wav", 9600).as_uri()
        elif item == "shutdown":
            url = write_wav(self.data_dir / "shutdown.wav", 80000).as_uri()
        elif item in {"native-http", "native-redirect"}:
            endpoint = (self.state_dir / "fixture-http").read_text(encoding="utf-8").strip()
            url = f"http://localhost:{endpoint}/{item}"
        elif item == "native-delayed":
            endpoint = (self.state_dir / "fixture-http").read_text(encoding="utf-8").strip()
            url = f"http://127.0.0.1:{endpoint}/{item}/{self.next_delayed_source}/{actual.get('bit_depth', 0)}"
            self.next_delayed_source += 1
        elif self.fault == "bad-url":
            url = "http://198.51.100.10/unencrypted?token=LEAKED_BAD_URL"
        elif item == "track-gateway":
            url = "http://127.0.0.1:18080/gateway/stream?token=SECRET_GW_TOKEN_999"
        elif item == "track-secret-url":
            url = "https://cdn.example.invalid/stream/abc?token=SECRET_STREAM_TOKEN_777"
        else:
            url = self.audio.as_uri()

        report_context = {"stream_id": f"ctx-{item}", "purpose": purpose}
        if self.fault == "url-in-context":
            report_context["bad"] = "https://leak.example.invalid/token"

        handle = {
            "url": url,
            "expires_at_ms": expires_at,
            "format": actual,
            "report_context": report_context,
        }
        if item in {"track-gateway", "native-http", "native-redirect", "native-delayed"}:
            handle["delivery_kind"] = "loopback-gateway"

        if item in {"boundary-first", "boundary-second", "boundary-third"}:
            config = json.loads((self.state_dir / "boundary.json").read_text())
            handle.update(url=f"http://127.0.0.1:{config['port']}/{item}", delivery_kind="loopback-gateway",
                          stream_mode="ranged", etag=f'"{item}"', content_length=config[item])
            if purpose == "prepare-next" and config.get("short_lease"):
                handle["expires_at_ms"] = now_ms + 32000

        omit_scope = self.fault == "missing-connection" or item == "collide-missing-connection"
        result = {
            **({} if omit_scope else self.scope_fields()),
            "handle": handle,
            "rendition": {"requested": requested, "actual": actual},
            "artwork": {
                "ref": f"art-ref-{item}",
                "sha256": "a" * 64,
                "width": 600,
                "height": 600,
                "attribution": "Synthetic Cover Studio",
            },
            "source_attribution": "Synthetic Provider Label",
        }
        if params.get("listing"):
            result["listing"] = params["listing"]
        if self.fault == "mismatched-occurrence" or item == "collide-mismatched-occurrence":
            result["occurrence"] = "occurrence_mismatched"
        elif occurrence and self.fault != "missing-occurrence" and item != "collide-missing-occurrence":
            result["occurrence"] = occurrence
        if "lease" in self.granted:
            if item in {"collide-missing-connection", "collide-missing-occurrence", "collide-mismatched-occurrence"}:
                result["lease"] = "lease-1"
            else:
                token = f"lease-{self.next_lease}"
                self.next_lease += 1
                self.leases[token] = (self.connection, occurrence, expires_at)
                result["lease"] = token
                if self.fault in {"hold-first-resolve", "duplicate-late-success"} and self.next_lease == 2:
                    self.wait_for_marker("complete-resolve")

        self.reply_ok(req_id, result)
        if self.fault == "duplicate-late-success" and self.next_lease == 2:
            self.reply_ok(req_id, result)
        if self.fault == "crash-after-resolve":
            sys.exit(2)

    def wait_for_marker(self, name):
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline and not (self.state_dir / name).exists():
            time.sleep(.005)

    def handle_lease_check(self, req_id: int, params: dict) -> None:
        self.check_calls += 1
        append_jsonl(self.state_dir / "lease_checks.jsonl", params)
        token = params.get("lease", "")
        occurrence = params.get("occurrence", "")
        held = self.leases.get(token)
        now_ms = int(time.time() * 1000)
        if self.fault == "expire-check" or held is None:
            self.leases.pop(token, None)
            self.reply_err(req_id, "lease_unavailable")
            return
        conn, occ, expires = held
        if conn != self.connection or occ != occurrence or expires <= now_ms:
            self.leases.pop(token, None)
            self.reply_err(req_id, "lease_unavailable")
            return
        new_expiry = max(expires, now_ms + 3600000)
        self.leases[token] = (conn, occ, new_expiry)
        self.reply_ok(req_id, {**self.scope_fields(), "expires_at_ms": new_expiry})

    def handle_lease_release(self, req_id: int, params: dict) -> None:
        append_jsonl(self.state_dir / "lease_releases.jsonl", params)
        if params.get("occurrence") == "cleanup-at-capacity":
            return
        token = params.get("lease", "")
        self.leases.pop(token, None)
        self.reply_ok(req_id, {**self.scope_fields(), "released": True})

    def handle_action(self, req_id: int, params: dict) -> None:
        action = params.get("action", "")
        inp = params.get("input") or {}
        if inp.get("hold_transport"):
            append_jsonl(self.state_dir / "held-actions.jsonl", {"id": req_id})
            return
        if action == "lib-read":
            req_params = dict(inp)
            capture = req_params.pop("_capture", False)
            cancel = req_params.pop("_cancel", False)
            cancel_marker = req_params.pop("_cancel_marker", "")
            if not req_params.pop("_omit_connection", False) and self.connection:
                req_params.setdefault("connection", self.connection[0])
                req_params.setdefault("generation", self.connection[1])

            def done(reply):
                if capture:
                    append_jsonl(self.state_dir / "library-pages.jsonl", reply)
                    text = "{}"
                else:
                    text = json.dumps(reply, separators=(",", ":"))
                self.reply_ok(req_id, {**self.scope_fields(), "kind": "message", "text": text})

            read_id = self.send_request("library.read", req_params, done)
            if cancel_marker:
                self.wait_for_marker(cancel_marker)
                cancel = True
            if cancel:
                emit({"type": "cancel", "id": read_id})
            return
        if action == "lib-command":
            req_params = dict(inp)
            cancel_after_commit = req_params.pop("_cancel_after_commit", False)
            if not req_params.pop("_omit_connection", False) and self.connection:
                req_params.setdefault("connection", self.connection[0])
                req_params.setdefault("generation", self.connection[1])

            def done(reply):
                if cancel_after_commit:
                    (self.state_dir / "enqueue-cancel-reply").touch()
                self.reply_ok(req_id, {**self.scope_fields(), "kind": "message",
                                       "text": json.dumps(reply, separators=(",", ":"))})

            command_id = self.send_request("library.command", req_params, done)
            if cancel_after_commit:
                self.wait_for_marker("cancel-enqueue")
                emit({"type": "cancel", "id": command_id})
            return
        if action == "invalidate-lease":
            data = {**self.scope_fields(), "reason": inp.get("reason", "revoked")}
            if inp.get("lease"):
                data["lease"] = inp["lease"]
                self.leases.pop(inp["lease"], None)
            else:
                self.leases.clear()
            emit({"type": "notify", "name": "lease.invalidated", "data": data})
            self.reply_ok(req_id, {**self.scope_fields(), "kind": "message", "text": "invalidated"})
            return
        if action == "switch-account":
            new_acct = inp.get("account", "acct-2")
            self.account = new_acct

            def done(reply):
                if self.held_ack is not None:
                    emit({"type": "ack", "seq": self.held_ack})
                    self.held_ack = None
                self.reply_ok(req_id, {**self.scope_fields(), "kind": "message",
                                       "text": json.dumps(reply, separators=(",", ":"))})

            self.open_connection(new_acct, done)
            return
        if action == "crash":
            self.reply_ok(req_id, {**self.scope_fields(), "kind": "message", "text": "crashing"})
            sys.exit(3)
        self.reply_ok(req_id, {**self.scope_fields(), "kind": "message", "text": "ok"})

    def handle_event(self, msg: dict) -> None:
        seq = msg["seq"]
        data = msg["data"]
        append_jsonl(self.state_dir / "events.jsonl", {"seq": seq, "data": data})
        self.db.execute("INSERT INTO receipts(seq) VALUES (?)", (seq,))
        self.db.execute(
            "INSERT OR IGNORE INTO accepted(seq, session, event_seq, payload) VALUES (?, ?, ?, ?)",
            (seq, data.get("session", ""), data.get("event_seq", 0), json.dumps(data, separators=(",", ":"))),
        )
        self.db.commit()
        if self.fault == "ack-second-account" and self.account == self.args.account:
            self.held_ack = seq
        elif self.fault != "no-ack":
            emit({"type": "ack", "seq": seq})

    def run(self) -> None:
        hello_line = sys.stdin.readline()
        if not hello_line:
            return
        hello = json.loads(hello_line)
        if self.fault == "miss-hello":
            marker = self.state_dir / "miss-hello"
            if marker.exists():
                if marker.read_text() != "always":
                    marker.unlink()
                sys.stdin.read()
                return
        self.granted = set(hello.get("granted", []))
        caps = sorted(self.granted)
        if self.fault == "undeclared-grant":
            caps.append("library.files")
        emit({
            "type": "hello",
            "protocol_version": 1,
            "extension": {"id": self.args.id, "version": self.args.version},
            "capabilities": caps,
        })
        if "connections" in self.granted:
            self.open_connection(self.account)

        for raw in sys.stdin:
            raw = raw.strip()
            if not raw:
                continue
            msg = json.loads(raw)
            mtype = msg.get("type")
            if mtype == "reply":
                cb = self.pending_out.pop(msg.get("id"), None)
                if cb:
                    cb(msg)
            elif mtype == "notify":
                if msg.get("name") == "connection.retired":
                    self.connection = None
                    self.leases.clear()
                    if self.fault == "reopen-new-account":
                        self.account = "acct-reopened"
                        self.open_connection(self.account)
            elif mtype == "event" and msg.get("name") == "playback.session":
                self.handle_event(msg)
            elif mtype == "request":
                req_id = msg["id"]
                method = msg.get("method", "")
                params = msg.get("params") or {}
                if method == "media.resolve":
                    self.handle_resolve(req_id, params)
                elif method.startswith("catalogue.") and "catalogue" in self.granted:
                    self.reply_ok(req_id, {**self.scope_fields(), "items": [], "next": None})
                elif method == "lease.check":
                    self.handle_lease_check(req_id, params)
                elif method == "lease.release":
                    self.handle_lease_release(req_id, params)
                elif method == "actions.invoke":
                    self.handle_action(req_id, params)
                else:
                    self.reply_err(req_id, "unknown_method")
            elif mtype == "cancel":
                pass

        if self.fault == "hang-on-shutdown":
            time.sleep(0.4)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--id", required=True)
    parser.add_argument("--version", default="1.0")
    parser.add_argument("--account", default="acct-1")
    parser.add_argument("--fault", default="")
    args = parser.parse_args()
    E1bFixture(args).run()


if __name__ == "__main__":
    main()
