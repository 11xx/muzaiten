#!/usr/bin/python3
"""Offline JSONL helper for the desktop catalogue journey."""

from functools import lru_cache
from hashlib import sha256
import json
import os
from pathlib import Path
import sys
import struct
import zlib
import wave

extension, account = sys.argv[1:]
state = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
connection = {}
opening = 0
held = {}
held_art = {}
staged = {}
learned_digests = {}
grants = []
cache = Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
red, blue, green = (221, 37, 62), (31, 86, 211), (18, 154, 91)
mutable_revision = 0


def record(event):
    with (state / "journey").open("a") as log:
        log.write(event + "\n")


def send(*messages):
    print("".join(json.dumps({"v": 1, **message}) + "\n" for message in messages), end="", flush=True)


def status(readiness, scope=True, capability="catalogue"):
    return {"type": "notify", "name": "status", "data": {
        **(connection if scope else {}), "capability": capability, "state": readiness}}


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
        "fields": {"title": title, "version": "Radio edition" if key in ("radio", "cover-1") else "Studio edition",
                   "credits": [{"artist": {"service": "synthetic", "item": "artist", "key": "wren"},
                                "name": "Mara Wren", "join": " & "},
                               {"artist": {"service": "synthetic", "item": "artist", "key": "fenn"},
                                "name": "Rui Fenn"}]},
    }


@lru_cache(maxsize=8)
def png(color, width, height):
    def chunk(kind, payload):
        return (struct.pack(">I", len(payload)) + kind + payload
                + struct.pack(">I", zlib.crc32(kind + payload)))

    translucent = width // 4 if width == 64 else 0
    row = b"\0" + bytes((*color, 128)) * translucent + bytes((*color, 255)) * (width - translucent)
    compressor = zlib.compressobj()
    pixels = b"".join(compressor.compress(row) for _ in range(height)) + compressor.flush()
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", pixels) + chunk(b"IEND", b""))


def picture(ref):
    if ref == "large":
        return png(green, 4096, 4096)
    if ref == "corrupt":
        return b"\x89PNG\r\n\x1a\nsynthetic invalid PNG"
    if ref == "shared":
        return png(blue if account == "replacement" else red, 64, 32)
    if ref == "mutable":
        return png(red if mutable_revision % 2 else blue, 64, 32)
    return png(red if ref == "late-ack" else green, 64, 32)


def covered(key, title, ref, digest=True):
    row = item(key, title)
    row["artwork"] = {"ref": ref}
    if digest:
        row["artwork"]["sha256"] = sha256(picture(ref)).hexdigest()
    return row


def header(title, row):
    return {"type": "header", "title": title, "subtitle": "Verified synthetic cover",
            "subject": {"row": row}, "cover": True}


def fetch(request, params):
    assert all(params.get(key) == value for key, value in connection.items())
    ref, ticket = params["ref"], params["ticket"]
    record("fetch:" + ref)
    if ref == "absent":
        send({"type": "reply", "id": request, "error": {"code": "resource_unavailable"}})
        return
    raw = picture(ref)
    path = cache / (ticket + ".png")
    path.write_bytes(raw)
    if ref in ("corrupt", "oversize", "unsupported"):
        # Refused tickets expire at the helper; no consumption is expected.
        pass
    else:
        staged[ticket] = (path, ref)
        record(f"staged-count:{len(staged)}")
    digest = sha256(raw).hexdigest()
    if ref == "warm-digest":
        learned_digests[ref] = digest
    send(result(request, ticket=ticket, path=path.name, mime="image/gif" if ref == "unsupported" else "image/png",
                size=8 * 1024 * 1024 + 1 if ref == "oversize" else len(raw), sha256=digest))


def consumed(request, params):
    assert all(params.get(key) == value for key, value in connection.items())
    ticket = params["ticket"]
    path, ref = staged.pop(ticket)
    path.unlink()
    record("removed:" + ref)
    reply = result(request, ticket=ticket, released=True)
    if ref == "late-ack":
        held_art[request] = reply
    else:
        send(reply)


def catalogue(request, method, params):
    global account, mutable_revision
    if any(params.get(key) != value for key, value in connection.items()) or not connection:
        raise AssertionError("Unexpected connection")
    if method == "catalogue.detail":
        key = params["ref"]["key"]
        record("detail:" + key)
        if key == "cover-1":
            send(result(request, item=covered(key, "Same title", "shared"), presentation={
                "pm_version": 1, "components": [header("Exact selected edition", 0)]}))
            return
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
    if route in ("artwork-off", "artwork-on"):
        readiness = "ready" if route == "artwork-on" else "unavailable"
        send(status(readiness, capability="resource.fetch"), result(request, items=[], next=None))
        return
    if route == "empty":
        send(result(request, items=[], next=None, presentation={"pm_version": 1, "components": [
            {"type": "list", "rows": []}, {"type": "grid", "rows": []},
            {"type": "text", "text": "Try another search."}]}))
        return
    if route == "limit":
        send(result(request, items=[item("p" + str(i), f"Orchard session {i + 1}") for i in range(200)], next=None))
        return
    if route in ("covers", "cover-grid", "cover-bad-header"):
        rows = [covered("cover-0", "Same title", "green"), covered("cover-1", "Same title", "shared"),
                covered("cover-2", "Unavailable edition", "absent", False)]
        layout = [header("Selected edition", 7 if route == "cover-bad-header" else 1),
                  {"type": "grid" if route == "cover-grid" else "list", "rows": [0, 1, 2]}]
        send(result(request, items=rows, next=None, presentation={"pm_version": 1, "components": layout}))
        return
    if route == "cover-refusals":
        names = {"green": "Verified edition", "absent": "Missing cover", "corrupt": "Corrupt cover",
                 "oversize": "Oversize cover", "unsupported": "Unsupported image format"}
        send(result(request, items=[covered(f"cover-{index}", title, ref, False)
                                    for index, (ref, title) in enumerate(names.items())], next=None))
        return
    if route in ("mutable", "late-ack", "replacement-cover"):
        if route == "mutable":
            mutable_revision += 1
        send(result(request, items=[covered("temp-cover", route, route, False)], next=None))
        return
    if route == "cover-limit":
        rows = [covered(f"many-{i}", f"Synthetic cover {i + 1}",
                        "large" if i < 3 else f"small-{i}", False) for i in range(200)]
        send(result(request, items=rows, next=None))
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
            if "resource.fetch" in grants:
                send(status("ready", capability="resource.fetch"))
        else:
            record("connection-refused")
    elif msg["type"] == "cancel" and request in held:
        record("cancel:" + held.pop(request))
        send(result(request, items=[item("late", "Late fixture response")], next=None))
    elif msg["type"] == "cancel" and request in held_art:
        record("late-release-after-cancel")
        send(held_art.pop(request))
    elif msg["type"] == "request" and msg["method"].startswith("catalogue."):
        catalogue(request, msg["method"], msg["params"])
    elif msg["type"] == "request" and msg["method"] == "media.resolve":
        params = msg["params"]
        ref = params["item"]
        record("resolve:" + ref)
        if params.get("connection") != connection.get("connection") or params.get("listing") != "fixture-" + ref:
            send({"type": "reply", "id": request, "error": {"code": "unknown_item"}})
            continue
        audio = state / "silent.wav"
        if not audio.exists():
            with wave.open(str(audio), "wb") as wav:
                wav.setparams((1, 2, 8000, 0, "NONE", "not compressed"))
                wav.writeframes(bytes(8000 * 2 * 60))
        resolved = {"handle": {"url": audio.as_uri(), "ttl_ms": 600000, "report_context": {}}}
        if ref == "unverified.flac":
            resolved["rendition"] = {"requested": {"codec": "opus", "bitrate_kbps": 256},
                                     "actual": {}, "verified": False}
            resolved["handle"]["format"] = {}
        elif ref == "verified.flac":
            resolved["rendition"] = {"actual": {"codec": "flac"}, "verified": True}
        if ref != "no-art":
            resolved["artwork"] = {"ref": ref}
            if ref == "warm-digest":
                if ref in learned_digests:
                    resolved["artwork"]["sha256"] = learned_digests[ref]
            elif ref != "digestless":
                resolved["artwork"]["sha256"] = sha256(picture(ref)).hexdigest()
        send(result(request, **resolved))
    elif msg["type"] == "request" and msg["method"] == "resource.fetch":
        fetch(request, msg["params"])
    elif msg["type"] == "request" and msg["method"] == "resource.consumed":
        consumed(request, msg["params"])
    elif msg["type"] == "request":
        record("unexpected-request")
        send({"type": "reply", "id": request, "error": {"code": "unknown_method"}})
    elif msg["type"] == "shutdown":
        record("shutdown")
        break
