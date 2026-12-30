#!/usr/bin/env python3
"""Generic, offline process extension with explicit protocol fault modes."""

import argparse
import json
import os
from pathlib import Path
import sqlite3
import struct
import sys
import time
import wave


def emit(message):
    sys.stdout.write(json.dumps({"v": 1, **message}, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--id", default="example.fixture")
    parser.add_argument("--version", default="1.0")
    parser.add_argument("--fault", default="")
    options = parser.parse_args()
    state = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
    data = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
    state.mkdir(parents=True, exist_ok=True)
    data.mkdir(parents=True, exist_ok=True)
    store = sqlite3.connect(state / "accepted.sqlite")
    store.execute("PRAGMA journal_mode=WAL")
    store.execute("PRAGMA synchronous=FULL")
    store.execute("CREATE TABLE IF NOT EXISTS accepted (session TEXT, event_seq INTEGER, payload TEXT NOT NULL, PRIMARY KEY(session,event_seq))")
    store.execute("CREATE TABLE IF NOT EXISTS receipts (seq INTEGER NOT NULL)")
    store.commit()
    fixture = data / "fixture.wav"
    if not fixture.exists():
        with wave.open(str(fixture), "wb") as output:
            output.setnchannels(2)
            output.setsampwidth(2)
            output.setframerate(48000)
            output.writeframes(struct.pack("<hh", 0, 0) * 48000)

    services = None
    grants = set()
    burst = []
    for line in sys.stdin:
        message = json.loads(line)
        kind = message.get("type")
        if services and services.handle(message):
            continue
        if kind == "hello":
            grants = set(message["granted"])
            if {"connections", "catalogue", "auth.interaction", "resource.fetch", "lease"} & grants:
                from service_exchange import ServiceExchange
                services = ServiceExchange(message["granted"], emit, options.fault,
                                           os.environ["MUZAITEN_EXTENSION_CACHE_DIR"], fixture)
            if options.fault == "hello-timeout":
                continue
            if options.fault == "bad-json":
                sys.stdout.write("{bad json}\n")
                sys.stdout.flush()
                continue
            if options.fault == "bad-utf8":
                sys.stdout.buffer.write(b"\xff\n")
                sys.stdout.buffer.flush()
                continue
            if options.fault == "oversize-line":
                emit({"type": "hello", "protocol_version": 1,
                      "extension": {"id": options.id, "version": options.version},
                      "capabilities": message["granted"], "padding": "x" * (1024 * 1024)})
                continue
            emit({"type": "hello", "protocol_version": 99 if options.fault == "bad-version" else 1,
                  "extension": {"id": options.id, "version": options.version},
                  "capabilities": message["granted"]})
            if "connections" in grants:
                services.open_account()
            if "work.status" in grants:
                store.execute("CREATE TABLE IF NOT EXISTS uncertain (session TEXT, event_seq INTEGER, "
                              "connection TEXT, generation INTEGER, PRIMARY KEY(session,event_seq))")
                for connection, generation, count in store.execute(
                    "SELECT connection,generation,count(*) FROM uncertain GROUP BY connection,generation"
                ):
                    emit({"type": "notify", "name": "work.status", "data": {"connection": connection,
                          "generation": generation, "active": 0, "pending": count, "unknown": count}})
            if options.fault == "inbox-read-only":
                store.execute("PRAGMA query_only=ON")
        elif kind == "request":
            request = message["id"]
            if options.fault in ("never-reply", "slow-cancel"):
                continue
            if options.fault in ("late-cancel", "late-bulk-reply") and message.get("params", {}).get("hold"):
                continue
            if options.fault == "reply-burst" and message["method"] == "media.resolve":
                burst.append(request)
                if len(burst) == 6:
                    for held in burst:
                        sys.stdout.write(json.dumps({"v": 1, "type": "reply", "id": held,
                                                     "result": {"padding": "x" * (900 * 1024)}}) + "\n")
                    sys.stdout.flush()
                    (data / "burst-written").touch()
                continue
            if options.fault == "unknown-reply-id":
                emit({"type": "reply", "id": request + 100000, "result": {}})
                continue
            if message["method"] == "media.resolve":
                if options.fault == "crash-on-resolve":
                    os._exit(23)
                url = fixture.as_uri()
                if options.fault == "secret-url":
                    url = "https://example.invalid/fixture?token=fixture-secret"
                result = {"handle": {"url": url, "expires_at_ms": int(time.time() * 1000) + 3600000,
                                     "report_context": {"fixture_stream": "offline"},
                                     "format": {"codec": "pcm", "sample_rate_hz": 48000}}}
            elif message["method"] == "actions.invoke":
                if options.fault == "foreign-ack-on-action":
                    sequence = message["params"].get("input", {}).get("ack_sequence")
                    if sequence is not None:
                        emit({"type": "ack", "seq": sequence})
                result = {"kind": "enqueue", "items": [{"item": "fixture", "title": "Fixture", "duration_ms": 1000}]}
            else:
                emit({"type": "reply", "id": request, "error": {"code": "unknown_method", "message": "Unsupported method"}})
                continue
            reply = {"type": "reply", "id": request, "result": result}
            emit(reply)
            if options.fault == "duplicate-reply":
                emit(reply)
            emit({"type": "notify", "name": "status", "data": {"state": "ready"}})
        elif kind == "cancel":
            if options.fault == "slow-cancel":
                time.sleep(3)
            if options.fault == "late-bulk-reply":
                emit({"type": "reply", "id": message["id"],
                      "result": {"kind": "enqueue", "items": [], "padding": "x" * (3 * 1024 * 1024)}})
            else:
                emit({"type": "reply", "id": message["id"], "error": {"code": "canceled", "message": "Canceled"}})
            emit({"type": "notify", "name": "status", "data": {"state": "ready"}})
        elif kind == "event":
            event = message["data"]
            payload = json.dumps(event, sort_keys=True, separators=(",", ":"))
            previous = store.execute("SELECT payload FROM accepted WHERE session=? AND event_seq=?",
                                     (event["session"], event["event_seq"])).fetchone()
            if previous and previous[0] != payload:
                raise ValueError("Conflicting idempotency key")
            try:
                with store:
                    store.execute("INSERT OR IGNORE INTO accepted VALUES(?,?,?)",
                                  (event["session"], event["event_seq"], payload))
                    store.execute("INSERT INTO receipts VALUES(?)", (message["seq"],))
            except sqlite3.OperationalError:
                emit({"type": "notify", "name": "status",
                      "data": {"state": "unavailable", "reason": "storage_unavailable"}})
                break
            if options.fault == "crash-before-ack":
                os._exit(24)
            if options.fault != "no-ack":
                sequence = message["seq"] + (100000 if options.fault == "ack-ahead" else 0)
                emit({"type": "ack", "seq": sequence})
            if options.fault == "unknown-upstream" and "work.status" in grants:
                with store:
                    store.execute("INSERT OR IGNORE INTO uncertain VALUES(?,?,?,?)",
                                  (event["session"], event["event_seq"], event["connection"], event["generation"]))
    if options.fault == "hang-on-shutdown":
        time.sleep(3600)


if __name__ == "__main__":
    main()
