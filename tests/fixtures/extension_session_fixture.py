#!/usr/bin/env python3
"""Offline helper exercising connections through the real host's JSONL pipe."""

import argparse
import json
import os
from pathlib import Path
import sys


def emit(kind, **fields):
    print(json.dumps({"v": 1, "type": kind, **fields}, separators=(",", ":")), flush=True)


def invoke_reply(request, text, context):
    emit("reply", id=request, result={"kind": "message", "text": text, **context})


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--id", default="example.fixture")
    parser.add_argument("--fault", default="")
    options = parser.parse_args()
    state = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
    account_file = state / "account"
    account = account_file.read_text() if account_file.exists() else "synthetic-one"
    with (state / "launches").open("a") as stream:
        stream.write("launch\n")

    incoming = {}
    next_id = 1
    context = {}
    initial = None
    denied = ""
    opening = True
    held = None

    def request(method, params, tag, deadline=2000):
        nonlocal next_id
        incoming[next_id] = tag
        emit("request", id=next_id, method=method, params=params, deadline_ms=deadline)
        next_id += 1
        return next_id - 1

    def open_account(tag, scope):
        return request("connections.open", {"account": account, "name": "Fixture account", **scope}, tag)

    def notify(name, data):
        emit("notify", name=name, data=data)

    for line in sys.stdin:
        message = json.loads(line)
        kind = message["type"]
        wire = message.get("id")
        if kind == "hello":
            emit("hello", protocol_version=1, extension={"id": options.id, "version": "1.0"},
                 capabilities=message["granted"])
            if options.fault == "reverse-timeout":
                request("connections.open", {"account": account, "name": "Fixture account"}, "canceled", 15)
            else:
                wire = open_account("canceled" if options.fault == "reverse-cancel" else "initial", {})
                if options.fault == "reverse-cancel":
                    emit("cancel", id=wire)
                if options.fault == "repeat-id":
                    emit("request", id=wire, method="connections.open", params={}, deadline_ms=1000)
                if options.fault == "too-many":
                    for _ in range(16):
                        open_account("overflow", {})
        elif kind == "reply":
            tag = incoming.pop(wire)
            code = message.get("error", {}).get("code", "")
            if tag == "initial":
                context = message.get("result", {})
                denied = code
                opening = False
                if context:
                    notify("status", {"capability": "connections", "state": "ready", **context})
                if initial is not None:
                    invoke_reply(initial, code or ("shared-id" if initial == wire == 1 else "wrong-id"), {})
            elif tag in ("replace", "reopen"):
                context = message["result"]
                account_file.write_text(account)
                notify("status", {"capability": "connections", "state": "ready", **context})
            elif tag == "removed":
                notify("status", {"capability": "connections", "state": "unavailable",
                                  "reason": "storage_unavailable" if code == "connection_removed" else "fixture-unexpected"})
            elif tag == "stale":
                if code != "stale_connection":
                    raise ValueError("Stale fixture work was admitted")
                notify("status", {"capability": "connections", "state": "degraded", "reason": "upstream_unavailable"})
            elif tag == "canceled":
                if code not in ("canceled", "timeout"):
                    raise ValueError("Expected an interrupted request")
                notify("status", {"state": "ready"})
            elif isinstance(tag, tuple):
                invoke_reply(tag[0], code, tag[1])
        elif kind == "request":
            params = message["params"]
            scope = {key: params[key] for key in ("connection", "generation") if key in params}
            control = params.get("input", {})
            op = control.get("op", "")
            if opening:
                initial = wire
                continue
            if op == "ping":
                invoke_reply(wire, denied or "ready", scope)
            elif op == "work":
                notify("work.status", {**context, **control["work"]})
                invoke_reply(wire, "work reported", scope)
            elif op == "readiness":
                notify("status", {"capability": "work.status", "state": "needs-sign-in", "reason": "fixture-private", **context})
                notify("status", {"capability": "catalogue", "state": "ready"})
                notify("status", {"state": "needs-attention"})
                invoke_reply(wire, "readiness reported", scope)
            elif op == "unknown-method":
                request("catalogue.page", context, (wire, scope))
            elif op == "foreign":
                foreign = control["foreign"]
                notify("work.status", {**foreign, "active": 0, "pending": 999, "unknown": 999})
                request("connections.open", {"account": account, "name": "Fixture account", **foreign}, (wire, scope))
            elif op in ("replace", "reopen"):
                held = wire, scope
                if op == "replace":
                    account = "synthetic-two"
                open_account(op, context)
            elif op == "wrong-scope":
                invoke_reply(wire, "wrong", {**scope, "generation": scope["generation"] + 1})
            else:
                invoke_reply(wire, denied or "ready", scope)
        elif kind == "notify" and message["name"] == "connection.retired":
            retired = message["data"]
            if held is not None:
                notify("work.status", {**retired, "active": 0, "pending": 999, "unknown": 999})
                invoke_reply(held[0], "late", held[1])
                request("connections.open", {"account": account, "name": "Fixture account", **retired}, "stale")
                held = None
            else:
                open_account("removed", {})
        elif kind == "cancel":
            # The deliberately late reply was already sent after retirement.
            pass
        elif kind == "event":
            with (state / "receipts").open("a") as stream:
                stream.write(json.dumps(message, separators=(",", ":")) + "\n")
                stream.flush()
                os.fsync(stream.fileno())
            if options.fault != "no-ack":
                emit("ack", seq=message["seq"])


if __name__ == "__main__":
    main()
