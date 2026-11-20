#!/usr/bin/python3
"""Offline JSONL helper for the desktop catalogue journey."""

import json
import os
from pathlib import Path
import sys

extension, account = sys.argv[1:]
state = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
connection = {}
opening = 0
held = {}
grants = []


def record(event):
    with (state / "journey").open("a") as log:
        log.write(event + "\n")


def send(*messages):
    print("".join(json.dumps({"v": 1, **message}) + "\n" for message in messages), end="", flush=True)


def status(readiness, scope=True):
    return {"type": "notify", "name": "status", "data": {
        **(connection if scope else {}), "capability": "catalogue", "state": readiness}}


def open_account():
    global opening
    opening += 1
    send({"type": "request", "id": opening, "method": "connections.open", "deadline_ms": 2000,
          "params": {**connection, "account": account, "name": "Synthetic account"}})


def result(request, **value):
    return {"type": "reply", "id": request, "result": {**connection, **value}}


def item(key, title="Night Windows"):
    return {
        "ref": {"service": "synthetic", "item": "release", "key": key},
        "subject_kind": "release",
        "fields": {"title": title, "version": "Radio edition" if key == "radio" else "Studio edition",
                   "credits": [{"artist": {"service": "synthetic", "item": "artist", "key": "wren"},
                                "name": "Mara Wren", "join": " & "},
                               {"artist": {"service": "synthetic", "item": "artist", "key": "fenn"},
                                "name": "Rui Fenn"}]},
    }


def catalogue(request, method, params):
    global account
    if any(params.get(key) != value for key, value in connection.items()) or not connection:
        raise AssertionError("Unexpected connection")
    if method == "catalogue.detail":
        key = params["ref"]["key"]
        record("detail:" + key)
        row = item(key)
        row["fields"]["released"] = "2025" if key == "radio" else "2023"
        send(result(request, item=row))
        return

    route = params.get("query", params.get("destination"))
    cursor = params.get("cursor")
    record("page:" + route + (":next" if cursor else ""))
    if route.startswith("hold"):
        held[request] = route
        return
    if route == "rotate":
        held[request] = route
        account = "replacement"
        open_account()
        return
    if route in ("signed-out", "unavailable", "degraded"):
        send(status("needs-sign-in" if route == "signed-out" else route), result(request, items=[], next=None))
        return
    if route == "refused":
        send({"type": "reply", "id": request, "error": {"code": "unknown_destination", "message": "<private>"}})
        return
    if route == "empty":
        send(result(request, items=[], next=None, presentation={"pm_version": 1, "components": [
            {"type": "list", "rows": []}, {"type": "grid", "rows": []},
            {"type": "text", "text": "Try another search."}]}))
        return
    if route == "limit":
        send(result(request, items=[item("p" + str(i), f"Orchard session {i + 1}") for i in range(200)], next=None))
        return
    if route == "fallback" or route == "version":
        send(result(request, items=[item("studio", "Fallback session")], next=None, presentation={
            "pm_version": 2 if route == "version" else 1,
            "components": [{"type": "private-component", "text": "<private>"}]}))
        return
    if route == "library":
        send(result(request, items=[item("blue", "Blue Orchard")], next=None))
        return
    if cursor:
        assert cursor == "orchard-page-two"
        send(result(request, items=[item("radio"), item("studio", "Paper Satellites")], next=None))
        return

    rows = [item("studio"), item("radio"), item("unavailable")]
    del rows[2]["fields"]["title"]
    presentation = {"pm_version": 1, "components": [
        {"type": "group", "components": [
            {"type": "heading", "text": "Orchard Sessions"},
            {"type": "text", "text": "Alternate cuts and live recordings from the synthetic catalogue."},
            {"type": "future-block", "required": False, "fallback": "<b>Independent releases</b>"},
            {"type": "list", "rows": [0, 1, 2]},
        ]},
        {"type": "action", "action": "search", "query": "limit", "label": "All sessions"},
        {"type": "action", "action": "open-destination", "id": "fallback", "label": "Standard view"},
        {"type": "action", "action": "invoke", "id": "queue", "label": "Send to queue"},
        {"type": "action", "action": "open-destination", "id": "unregistered", "label": "Unavailable destination"},
    ]}
    send(result(request, items=rows, next="orchard-page-two", presentation=presentation), status("ready"))


record("launched")
for line in sys.stdin:
    msg = json.loads(line)
    request = msg.get("id")
    if msg["type"] == "hello":
        grants = msg["granted"]
        send({"type": "hello", "protocol_version": 1, "extension": {"id": extension, "version": "1"},
              "capabilities": grants}, status("ready", scope=False))
        override = state / "startup-account"
        if override.exists():
            account = override.read_text().strip()
        if "connections" in grants:
            open_account()
    elif msg["type"] == "reply" and request == opening:
        if "result" in msg:
            connection = msg["result"]
            record("connected:" + account)
            mode = state / "startup-status"
            send(status(mode.read_text().strip() if mode.exists() else "ready"),
                 {"type": "notify", "name": "work.status", "data": {
                     **connection, "active": 0, "pending": 3 if account == "amber" else 2,
                     "unknown": 1 if account == "amber" else 0}})
        else:
            record("connection-refused")
    elif msg["type"] == "cancel" and request in held:
        record("cancel:" + held.pop(request))
        send(result(request, items=[item("late", "Late fixture response")], next=None))
    elif msg["type"] == "request" and msg["method"].startswith("catalogue."):
        catalogue(request, msg["method"], msg["params"])
    elif msg["type"] == "request":
        record("unexpected-request")
        send({"type": "reply", "id": request, "error": {"code": "unknown_method"}})
    elif msg["type"] == "shutdown":
        record("shutdown")
        break
