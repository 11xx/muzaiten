#!/usr/bin/python3
"""Synthetic JSONL helper for the native sign-in caller. Writes verdict labels only."""

import argparse
import json
import os
import socket
import sys
from pathlib import Path
from urllib.parse import urlencode, urlsplit


def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)


def mark(label):
    with (Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"]) / "auth-checks").open("a") as file:
        file.write(label + "\n")


def callback(redirect, path, **query):
    target = urlsplit(redirect)
    try:
        with socket.create_connection(("127.0.0.1", target.port), timeout=2) as client:
            query = urlencode(query, doseq=True)
            client.sendall(f"GET {path}?{query} HTTP/1.1\r\nHost: {target.netloc}\r\n\r\n".encode())
            return int(client.recv(256).split()[1])
    except (OSError, IndexError, ValueError):
        return 0


args = argparse.ArgumentParser()
args.add_argument("--id", required=True)
args.add_argument("--case", required=True)
args = args.parse_args()
mode = args.case
secret = "synthetic-masked-sentinel"
if mode == "masked-input":
    secret += "👩\u200d💻"
    secret += "x" * (1024 - len(secret.encode()))
code = "synthetic-code-sentinel"
url = "https://sign-in.example.invalid/start?opaque=synthetic-url-sentinel"
context = {}
flow = {}
next_id = 0
pending = {}
tickets = {}
begin_id = None
redirect = None
state = None
racer = None


def request(tag, method, params):
    global next_id
    next_id += 1
    pending[next_id] = tag
    send("request", id=next_id, method=method, params=params, deadline_ms=4000)


def reply(request_id, **result):
    send("reply", id=request_id, result=result)


def interaction(tag, kind, fields=None, **override):
    params = dict(flow, kind=kind, purpose="<b>Synthetic prompt</b>")
    params.update(fields or {})
    params.update(override)
    request(tag, "auth.interaction", params)


def first_interaction():
    if mode in {"loopback", "denied", "timeout", "reopen", "replace", "remove", "disable", "reapproval", "shutdown"}:
        fields = {"path": "/synthetic-callback"}
        if mode == "timeout":
            fields["expires_in_ms"] = 2500
        interaction("first", "loopback-wait", fields)
    elif mode == "choose":
        interaction("first", "choose", {"choices": [{"id": "one", "label": "<b>One</b>"}, {"id": "two", "label": "Two"}]})
    elif mode == "open-url":
        interaction("first", mode, {"url": url})
    elif mode == "device-code":
        interaction("first", mode, {"url": url, "code": code, "expires_in_ms": 20000})
    elif mode == "masked-input":
        interaction("first", mode, {"credential": "password"})
    else:
        interaction("first", "confirm")


def received_answer(message):
    global racer
    params = message["params"]
    ticket = params["ticket"]
    kind = tickets.pop(ticket, None)
    if kind is None or any(params.get(key) != value for key, value in flow.items()):
        mark("unexpected-answer")
        return
    outcome = params["outcome"]
    answer = params.get("answer", {})
    if outcome in {"cancelled", "interaction_unavailable", "timed_out"}:
        expected = {}
    else:
        expected = {
            "confirmed": {} if kind == "first" else None,
            "chosen": {"id": "two"} if mode == "choose" else None,
            "opened": {} if mode in {"open-url", "device-code", "loopback", "denied", "timeout"} else None,
            "submitted": {"value": secret} if mode in {"masked-input", "continued"} else None,
            "callback": {"code": code} if mode == "loopback" else None,
            "denied": {} if mode == "denied" else None,
        }.get(outcome)
    mark(outcome if expected == answer else "bad-answer")
    reply(message["id"], **{key: params[key] for key in context}, ticket=ticket, accepted=True,
          **({"continue": True} if mode == "continued" and kind == "first" else {}))
    if mode == "continued" and kind == "first":
        interaction("second", "masked-input", {"credential": "password"})
    if outcome == "opened" and kind == "browser":
        path = "/synthetic-callback"
        if mode == "timeout":
            target = urlsplit(redirect)
            racer = socket.create_connection(("127.0.0.1", target.port), timeout=2)
            query = urlencode({"state": state, "code": code})
            racer.sendall(f"GET {path}?{query} HTTP/1.1\r\nHost: {target.netloc}\r\n".encode())
            mark("callback-in-flight")
            return
        for wrong_path, wrong_state in [("/other-callback", state), (path, "foreign-state"), (path, [state, state])]:
            mark("wrong-callback-rejected" if callback(redirect, wrong_path, state=wrong_state, code=code) == 400
                 else "wrong-callback-accepted")
        fields = {"error": "access_denied", "error_description": code} if mode == "denied" else {"code": code}
        mark("callback-http-ok" if callback(redirect, path, state=state, **fields) == 204 else "callback-http-refused")
        mark("replay-closed" if callback(redirect, path, state=state, code=code) == 0 else "replay-open")
    if outcome == "timed_out" and racer:
        with racer:
            try:
                racer.sendall(b"\r\n")
                closed = not racer.recv(256)
            except OSError:
                closed = True
        mark("partial-callback-closed" if closed else "partial-callback-completed")
        racer = None
    if outcome in {"timed_out", "interaction_unavailable", "cancelled"} and redirect:
        mark("stale-listener-closed" if callback(redirect, "/synthetic-callback", state=state, code=code) == 0
             else "stale-listener-open")


for line in sys.stdin:
    message = json.loads(line)
    kind = message["type"]
    method = message.get("method")
    if kind == "hello":
        grants = message["granted"]
        send("hello", protocol_version=1, extension={"id": args.id, "version": "1"}, capabilities=grants)
        request("connect", "connections.open", {"account": "fixture", "name": "Synthetic account"})
        print(secret, code, url, file=sys.stderr, flush=True)
        send("log", message=secret + code + url)
    elif kind == "reply":
        tag = pending.pop(message["id"])
        error = message.get("error", {}).get("code")
        data = message.get("result", {})
        if tag in {"connect", "reconnect"}:
            context = data
            if tag == "connect":
                interaction("background", "confirm", context)
                send("notify", name="status", data=dict(context, capability="auth.interaction", state="needs-sign-in",
                                                        reason=secret))
            else:
                interaction("old-scope", "confirm")
                mark("reconnected" if context else "reconnect-failed")
        elif tag == "background":
            mark(error if error in {"capability_denied", "interaction_unavailable"} else "background-accepted")
        elif tag in {"foreign-flow", "foreign-generation", "foreign-ticket", "old-scope"}:
            mark(tag if error == "stale_interaction" else "foreign-accepted")
        elif tag == "unsafe-url":
            mark(tag if error == "invalid_interaction" else "unsafe-accepted")
        elif tag in {"first", "browser", "second"}:
            if error:
                mark("unexpected-interaction-error")
                continue
            ticket = data["ticket"]
            tickets[ticket] = tag
            if tag != "first":
                continue
            redirect = data.get("redirect_uri")
            state = data.get("state")
            if redirect and mode in {"loopback", "denied"}:
                mark("pre-consent-callback-rejected" if callback(redirect, "/synthetic-callback", state=state, code=code) == 400
                     else "pre-consent-callback-accepted")
            reply(begin_id, **context, ticket="forged-ticket" if mode == "forged-reply" else ticket)
            if mode in {"loopback", "denied", "timeout"}:
                interaction("foreign-ticket", "open-url", {"url": url, "callback_ticket": "foreign-ticket"})
                interaction("browser", "open-url", {"url": url, "callback_ticket": ticket})
    elif kind == "request" and method == "auth.begin":
        begin_id = message["id"]
        flow = message["params"]
        mark("begun")
        if mode == "failed":
            send("reply", id=begin_id, error={"code": "provider_failed", "message": secret})
        else:
            interaction("foreign-flow", "confirm", flow="foreign-flow")
            interaction("foreign-generation", "confirm", generation=context["generation"] + 1)
            interaction("unsafe-url", "open-url", {"url": "http://sign-in.example.invalid/"})
            first_interaction()
    elif kind == "request" and method == "auth.answer":
        received_answer(message)
    elif kind == "request" and method == "actions.invoke":
        if mode == "exit":
            sys.exit(0)
        reply(message["id"], **context, kind="message", message="Synthetic action")
        account = "replacement" if mode == "replace" else "fixture"
        request("reconnect", "connections.open", dict(context, account=account, name="Synthetic connection"))
    elif kind == "cancel":
        send("reply", id=message["id"], error={"code": "canceled"})
