#!/usr/bin/python3
"""Synthetic JSONL helper. Only closed outcomes leave the secret exchange."""

import argparse
import json
import os
from pathlib import Path
import select
import sys
import time
import urllib.error
import urllib.request
import wave

VALUES = {
    "first": "\ufeff synthetic-credential-fixture-first\x00 \U0001f642 ",
    "second": "synthetic-credential-fixture-second".ljust(16384, "x"),
    "oversize": "x" * 16385,
}


def emit(kind, **fields):
    print(json.dumps({"v": 1, "type": kind, **fields}, separators=(",", ":")), flush=True)


def map_secret_error(code):
    if code in ("secret_missing", "secret_locked", "secret_denied"):
        return "needs_sign_in"
    if code in ("storage_unavailable", "storage_busy", "storage_read_only",
                "storage_damaged", "storage_unsupported"):
        return "storage_unavailable"
    if code in ("stale_connection", "canceled"):
        return code
    return "unavailable"


def ensure_wav(data_dir, seconds):
    wav_path = data_dir / "fixture.wav"
    if not wav_path.exists():
        data_dir.mkdir(parents=True, exist_ok=True)
        with wave.open(str(wav_path), "wb") as handle:
            handle.setnchannels(1)
            handle.setsampwidth(2)
            handle.setframerate(8000)
            handle.writeframes(b"\0\0" * int(8000 * seconds))
    return wav_path


def run_self_check(argv):
    parser = argparse.ArgumentParser()
    parser.add_argument("--json", action="store_true")
    parser.add_argument("--mode", default="ok", choices=("ok", "fail", "defer", "remote"))
    parser.add_argument("--reason", default="")
    parser.add_argument("--sibling", default="")
    args = parser.parse_args(argv)

    def finish(exit_code, status, reason, revision=""):
        payload = {"v": 1, "status": status, "reason": reason}
        if revision:
            payload["player_revision"] = revision
        print(json.dumps(payload, separators=(",", ":")), flush=True)
        sys.exit(exit_code)

    if args.sibling and not (Path(__file__).resolve().parent / args.sibling).is_file():
        finish(1, "failed", "minter_script_missing")

    if args.mode == "ok":
        finish(0, "ok", "ok", "fixture01")
    if args.mode == "fail":
        finish(1, "failed", args.reason or "player_js_unsupported")
    if args.mode == "defer":
        finish(75, "deferred", args.reason or "offline")

    base = os.environ.get("MUZAITEN_FIXTURE_SELF_CHECK_BASE_URL", "")
    if not base:
        finish(75, "deferred", "offline")
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    try:
        with opener.open(base + "/self-check", timeout=3) as resp:
            body = json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as exc:
        if exc.code in (429, 500, 502, 503, 504):
            finish(75, "deferred", "upstream_unavailable")
        finish(1, "failed", "http_error")
    except Exception:
        finish(75, "deferred", "offline")

    status = body.get("status", "failed")
    reason = body.get("reason", "ok" if status == "ok" else "player_js_unsupported")
    if status == "ok":
        finish(0, "ok", reason, body.get("player_revision", "fixture01"))
    if status == "deferred":
        finish(75, "deferred", reason)
    finish(1, "failed", reason)


def main():
    if sys.argv[1:2] == ["self-check"]:
        run_self_check(sys.argv[2:])
    parser = argparse.ArgumentParser()
    parser.add_argument("id")
    parser.add_argument("version")
    parser.add_argument("--bootstrap-slot", default="")
    parser.add_argument("--hold-hello", action="store_true")
    parser.add_argument("--audio-seconds", type=float, default=0.05)
    parser.add_argument("--trace", default="")
    args = parser.parse_args()

    state_dir = Path(os.environ.get("MUZAITEN_EXTENSION_STATE_DIR", "."))
    data_dir = Path(os.environ.get("MUZAITEN_EXTENSION_DATA_DIR", "."))
    trace_path = (state_dir / args.trace) if args.trace else None
    launch_num = 1
    if trace_path is not None:
        state_dir.mkdir(parents=True, exist_ok=True)
        counter_path = state_dir / "launch-count"
        if counter_path.exists():
            try:
                launch_num = int(counter_path.read_text(encoding="utf-8").strip()) + 1
            except ValueError:
                launch_num = 1
        counter_path.write_text(str(launch_num), encoding="utf-8")

    def trace(event, **extra):
        if trace_path is None:
            return
        with trace_path.open("a", encoding="utf-8") as handle:
            handle.write(json.dumps({"launch": launch_num, "event": event, **extra}, separators=(",", ":")) + "\n")

    pending = {}
    sequence = 0
    granted = set()
    binding = {}
    account = "synthetic-account-one"
    cancel_target = None

    # Extension-owned post-open credential readiness state.
    bootstrap_req = None
    bootstrap_binding = None
    bootstrap_secret = None
    bootstrap_error = None
    held_requests = []

    def request(method, params, action=None, expected=None, deadline=4000, is_bootstrap=False):
        nonlocal sequence
        sequence += 1
        pending[sequence] = (method, action, expected, is_bootstrap)
        emit("request", id=sequence, method=method, params=params, deadline_ms=deadline)
        return sequence

    def open_account(scope):
        request("connections.open", {**scope, "account": account, "name": "Fixture"})

    def result(action, code):
        if action is not None:
            wire, scope = action
            emit("reply", id=wire, result={**scope, "kind": "message", "text": code})

    def fail_wire(wire, scope, code):
        emit("reply", id=wire, error={**scope, "code": code})

    def secret(method, slot, context, action=None, value=None, deadline=4000, extra=None, is_bootstrap=False):
        params = {**context, "slot": slot, **(extra or {})}
        if method == "put":
            params["value"] = VALUES[value]
        return request("secrets." + method, params, action, value, deadline, is_bootstrap=is_bootstrap)

    def same_scope(scope, target):
        return bool(target) and scope.get("connection") == target.get("connection") and scope.get("generation") == target.get("generation")

    def expire_held():
        now = time.monotonic()
        keep = []
        for req in held_requests:
            if now >= req["deadline"]:
                trace("held_timeout", id=req["id"], method=req["method"],
                      item=req["params"].get("item", ""),
                      tag=req["params"].get("input", {}).get("tag", ""))
                fail_wire(req["id"], req["scope"], "timeout")
            else:
                keep.append(req)
        held_requests[:] = keep

    def dispatch_request(wire, method, params, scope):
        nonlocal account, cancel_target
        if method == "media.resolve":
            trace("media.resolve", id=wire, item=params.get("item", ""),
                  secrets_loaded=(bootstrap_secret is not None), error=bootstrap_error)
            if args.bootstrap_slot and "secrets" in granted and bootstrap_error:
                fail_wire(wire, scope, bootstrap_error)
                return
            wav_path = ensure_wav(data_dir, args.audio_seconds)
            emit("reply", id=wire, result={
                **scope,
                "handle": {
                    "url": wav_path.as_uri(),
                    "expires_at_ms": 4102444800000,
                    "report_context": {},
                    "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1},
                },
            })
            return
        if method != "actions.invoke":
            fail_wire(wire, scope, "unknown_method")
            return
        action = wire, scope
        spec = params["input"]
        op = spec["op"]
        if op == "use-secret":
            trace("actions.invoke", id=wire, op=op, tag=spec.get("tag", ""),
                  secrets_loaded=(bootstrap_secret is not None), error=bootstrap_error)
            if args.bootstrap_slot and "secrets" in granted and bootstrap_error:
                fail_wire(wire, scope, bootstrap_error)
                return
            expected = spec.get("expect")
            trace("session-checked", tag=spec.get("tag", ""),
                  matches=bootstrap_secret is not None and expected is not None and bootstrap_secret == VALUES.get(expected))
            if bootstrap_secret is None:
                trace("sign-in-required", tag=spec.get("tag", ""))
                fail_wire(wire, scope, "needs_sign_in")
            elif expected is not None and bootstrap_secret != VALUES.get(expected):
                result(action, "unexpected-value")
            else:
                result(action, "loaded")
        elif op in ("replace", "reopen"):
            result(action, "opening")
            if op == "replace":
                account = "synthetic-account-two"
            open_account(binding)
        elif op == "upstream":
            emit("notify", name="work.status", data={**binding, "active": 0, "pending": 5, "unknown": 2})
            emit("notify", name="status", data={**binding, "capability": "connections",
                 "state": "degraded", "reason": "upstream_unavailable"})
            result(action, "reported")
        elif op == "arm-get":
            secret("get", "credential", binding, action, value="first")
            emit("notify", name="status", data={**binding, "capability": "connections",
                 "state": "degraded", "reason": "upstream_unavailable"})
        elif op == "batch":
            secret("put", "credential", binding, value="first")
            secret("put", "credential", binding, value="second")
            secret("get", "credential", binding, action, value="second")
        elif op == "cancel":
            emit("cancel", id=cancel_target)
            result(action, "cancelling")
        elif op == "arm-cancel":
            cancel_target = secret("put", "credential", binding, action, value="first")
        else:
            secret(op, spec.get("slot", "credential"), spec.get("context", binding), action,
                   spec.get("expect"), spec.get("deadline", 4000), spec.get("extra"))

    def handle_message(message):
        nonlocal binding, bootstrap_req, bootstrap_binding, bootstrap_secret, bootstrap_error
        kind = message["type"]
        wire = message.get("id")
        if kind == "hello":
            trace("hello", version=args.version, protocol_versions=message["protocol_versions"],
                  host_features=message.get("host_features", []), features=message.get("features", []))
            if args.hold_hello:
                return
            granted.clear()
            granted.update(message["granted"])
            emit("hello", protocol_version=1, extension={"id": args.id, "version": args.version},
                 capabilities=message["granted"])
            emit("log", message=VALUES["first"][:36])
            open_account(binding)
        elif kind == "reply":
            method, action, expected, is_bootstrap = pending.pop(wire)
            code = message.get("error", {}).get("code")
            response = message.get("result", {})
            if method == "connections.open":
                trace("connections.open", ok=(not code), code=code or "")
                if not code:
                    binding = response
                    bootstrap_secret = None
                    bootstrap_error = None
                    if args.bootstrap_slot and "secrets" in granted:
                        bootstrap_binding = dict(binding)
                        bootstrap_req = secret("get", args.bootstrap_slot, binding, is_bootstrap=True)
            elif is_bootstrap and wire == bootstrap_req:
                bootstrap_req = None
                bootstrap_binding = None
                trace("secrets.get", ok=(not code), code=code or "")
                expire_held()
                queued = list(held_requests)
                held_requests.clear()
                if not code:
                    bootstrap_secret = response.get("value")
                    bootstrap_error = None
                    for req in queued:
                        dispatch_request(req["id"], req["method"], req["params"], req["scope"])
                else:
                    bootstrap_secret = None
                    bootstrap_error = map_secret_error(code)
                    for req in queued:
                        if req["method"] == "actions.invoke" and req["params"].get("input", {}).get("op") in ("put", "delete"):
                            dispatch_request(req["id"], req["method"], req["params"], req["scope"])
                        else:
                            trace("held_failed", id=req["id"], method=req["method"], code=bootstrap_error)
                            fail_wire(req["id"], req["scope"], bootstrap_error)
                return
            if method.startswith("secrets.") and not code:
                echoed = {key: response[key] for key in ("connection", "generation") if key in response}
                code = "ok" if echoed == binding else "unexpected-context"
                if method == "secrets.get" and response.get("value") != VALUES.get(expected):
                    code = "unexpected-value"
                if method == "secrets.put" and args.bootstrap_slot:
                    bootstrap_secret = VALUES.get(expected)
                    bootstrap_error = None
                    trace("session-stored")
                elif method == "secrets.delete" and args.bootstrap_slot:
                    bootstrap_secret = None
                    trace("session-deleted")
            result(action, code or "ok")
        elif kind == "cancel":
            for idx, req in enumerate(held_requests):
                if req["id"] == wire:
                    held_requests.pop(idx)
                    trace("held_canceled", id=wire, method=req["method"],
                          item=req["params"].get("item", ""),
                          tag=req["params"].get("input", {}).get("tag", ""))
                    fail_wire(wire, req["scope"], "canceled")
                    return
        elif kind == "notify" and message.get("name") == "connection.retired":
            retired = message.get("data", {})
            if same_scope(retired, bootstrap_binding):
                bootstrap_req = None
                bootstrap_binding = None
            keep = []
            for req in held_requests:
                if same_scope(retired, req["scope"]):
                    fail_wire(req["id"], req["scope"], "stale_connection")
                else:
                    keep.append(req)
            held_requests[:] = keep
        elif kind == "request":
            method = message["method"]
            params = message["params"]
            scope = {key: params[key] for key in ("connection", "generation") if key in params}
            deadline_ms = max(1, int(message.get("deadline_ms", 4000)))
            if bootstrap_req is not None and same_scope(scope, bootstrap_binding):
                trace("held", id=wire, method=method,
                      item=params.get("item", ""),
                      tag=params.get("input", {}).get("tag", ""))
                held_requests.append({
                    "id": wire,
                    "method": method,
                    "params": params,
                    "scope": scope,
                    "deadline": time.monotonic() + deadline_ms / 1000.0,
                })
                return
            dispatch_request(wire, method, params, scope)
        # Leave all playback events unacknowledged to exercise retained obligations.

    # The host must drain rather than preserve untrusted log and stderr text.
    print(VALUES["first"][:36], file=sys.stderr, flush=True)

    stdin_fd = sys.stdin.fileno()
    buf = bytearray()
    eof = False
    while not eof:
        expire_held()
        timeout = None
        if held_requests:
            soonest = min(req["deadline"] for req in held_requests)
            timeout = max(0.0, soonest - time.monotonic())
        readable, _, _ = select.select([stdin_fd], [], [], timeout)
        if readable:
            chunk = os.read(stdin_fd, 65536)
            if not chunk:
                eof = True
            else:
                buf.extend(chunk)
                while True:
                    nl = buf.find(b"\n")
                    if nl < 0:
                        break
                    raw = bytes(buf[:nl])
                    del buf[:nl + 1]
                    if not raw:
                        continue
                    handle_message(json.loads(raw.decode("utf-8")))
                    expire_held()


if __name__ == "__main__":
    main()
