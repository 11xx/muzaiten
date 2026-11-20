#!/usr/bin/python3
"""Synthetic JSONL helper. Only closed outcomes leave the secret exchange."""

import argparse
import json
import sys

VALUES = {
    "first": "\ufeff synthetic-credential-fixture-first\x00 \U0001f642 ",
    "second": "synthetic-credential-fixture-second".ljust(16384, "x"),
    "oversize": "x" * 16385,
}


def emit(kind, **fields):
    print(json.dumps({"v": 1, "type": kind, **fields}, separators=(",", ":")), flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("id")
    parser.add_argument("version")
    args = parser.parse_args()
    pending = {}
    sequence = 0
    binding = {}
    account = "synthetic-account-one"
    cancel_target = None

    def request(method, params, action=None, expected=None, deadline=4000):
        nonlocal sequence
        sequence += 1
        pending[sequence] = (method, action, expected)
        emit("request", id=sequence, method=method, params=params, deadline_ms=deadline)
        return sequence

    def open_account(scope):
        request("connections.open", {**scope, "account": account, "name": "Fixture"})

    def result(action, code):
        if action is not None:
            wire, scope = action
            emit("reply", id=wire, result={**scope, "kind": "message", "text": code})

    def secret(method, slot, context, action=None, value=None, deadline=4000, extra=None):
        params = {**context, "slot": slot, **(extra or {})}
        if method == "put":
            params["value"] = VALUES[value]
        return request("secrets." + method, params, action, value, deadline)

    # The host must drain rather than preserve untrusted log and stderr text.
    print(VALUES["first"][:36], file=sys.stderr, flush=True)
    for line in sys.stdin:
        message = json.loads(line)
        kind = message["type"]
        wire = message.get("id")
        if kind == "hello":
            emit("hello", protocol_version=1, extension={"id": args.id, "version": args.version},
                 capabilities=message["granted"])
            emit("log", message=VALUES["first"][:36])
            open_account(binding)
        elif kind == "reply":
            method, action, expected = pending.pop(wire)
            code = message.get("error", {}).get("code")
            response = message.get("result", {})
            if method == "connections.open" and not code:
                binding = response
            if method.startswith("secrets.") and not code:
                echoed = {key: response[key] for key in ("connection", "generation") if key in response}
                code = "ok" if echoed == binding else "unexpected-context"
                if method == "secrets.get" and response.get("value") != VALUES.get(expected):
                    code = "unexpected-value"
            result(action, code or "ok")
        elif kind == "request":
            params = message["params"]
            scope = {key: params[key] for key in ("connection", "generation") if key in params}
            action = wire, scope
            spec = params["input"]
            op = spec["op"]
            if op in ("replace", "reopen"):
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
        # Leave all playback events unacknowledged to exercise retained obligations.


if __name__ == "__main__":
    main()
