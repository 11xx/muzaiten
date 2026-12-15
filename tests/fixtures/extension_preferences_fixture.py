#!/usr/bin/env python3
"""Offline synthetic extension fixture for declared settings delivery tests."""

import argparse
import json
import os
from pathlib import Path
import sys


def emit(message):
    sys.stdout.write(json.dumps({"v": 1, **message}, separators=(",", ":")) + "\n")
    sys.stdout.flush()


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--id", default="example.preferences")
    parser.add_argument("--version", default="1.0")
    options = parser.parse_args()

    state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
    state_dir.mkdir(parents=True, exist_ok=True)

    has_settings = False
    observed_settings = None

    for line in sys.stdin:
        message = json.loads(line)
        kind = message.get("type")
        if kind == "hello":
            has_settings = "settings" in message
            observed_settings = message.get("settings")
            with (state_dir / "launches").open("a", encoding="utf-8") as launches:
                launches.write("launch\n")
            record = {
                "has_settings": has_settings,
                "settings": observed_settings,
                "hello": message,
            }
            with (state_dir / "sessions.jsonl").open("a", encoding="utf-8") as log:
                log.write(json.dumps(record, sort_keys=True, separators=(",", ":")) + "\n")
            emit({
                "type": "hello",
                "protocol_version": 1,
                "extension": {"id": options.id, "version": options.version},
                "capabilities": message["granted"],
            })
        elif kind == "request":
            req_id = message["id"]
            method = message.get("method")
            if method == "actions.invoke":
                payload = json.dumps(
                    {"has_settings": has_settings, "settings": observed_settings},
                    sort_keys=True,
                    separators=(",", ":"),
                )
                emit({"type": "reply", "id": req_id, "result": {"kind": "message", "text": payload}})
                emit({"type": "notify", "name": "status", "data": {"state": "ready"}})
            else:
                emit({
                    "type": "reply",
                    "id": req_id,
                    "error": {"code": "unknown_method", "message": "Unsupported method"},
                })
        elif kind == "cancel":
            emit({
                "type": "reply",
                "id": message["id"],
                "error": {"code": "canceled", "message": "Canceled"},
            })
            emit({"type": "notify", "name": "status", "data": {"state": "ready"}})


if __name__ == "__main__":
    main()
