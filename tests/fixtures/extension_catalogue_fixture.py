# Appended to service_exchange.py by the native host test. Shares the E0 item
# builder and uses the production hello/connection/readiness envelopes.
import json
import os
import sys

state = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
extension = sys.argv[1]
connection = {}
account = 1
next_request = 0
opening = None
held = {}
requests = 0


def track(key):
    item = page_item(key)
    for credit in item["fields"]["credits"]:
        if credit["artist"]["key"] == "b":
            credit["artist"]["item"] = "performer"
    if key == "1":
        item["fields"].update(duration_ms=0, explicit=False, version=None,
                              copyright={"$withheld": "private"},
                              identifiers=["example/track:1", "isrc:GBABC2500001", "isrc:GBABC2500002", "isrc:ambiguous"],
                              released="2024-02-29", replaygain={"gain_db": "-7.10", "peak": "0.00"},
                              contributors=[{"name": "North", "artist": item["fields"]["credits"][1]["artist"],
                                             "roles": [{"role": "producer", "text": "Producer"}, {"text": "Programming"}]}])
        item["fields"]["credits"][1]["artist"]["scope"] = "account"
        item.update(playable=True, artwork={"ref": "cover", "sha256": "ab" * 32, "w": 320, "h": 200})
    if key == "2":
        item["scope"] = "unknown"
        item["quality"] = [{"codec": "pcm", "sample_rate_hz": 96000, "channels": 2, "bit_depth": 24}]
        item["playable"] = False
    return item


def record(event):
    with (state / "checks").open("a") as out:
        out.write(event + "\n")


def send(*messages):
    payload = "".join(json.dumps({"v": 1, **message}, separators=(",", ":"), ensure_ascii=False) + "\n"
                      for message in messages)
    sys.stdout.write(payload)
    sys.stdout.flush()


def status(readiness, reason=None):
    data = {"capability": "catalogue", "state": readiness, **connection}
    if reason is not None:
        data["reason"] = reason
    return {"type": "notify", "name": "status", "data": data}


def response(request, **fields):
    return {"type": "reply", "id": request, "result": {**connection, **fields}}


def refuse(request, code, **fields):
    send({"type": "reply", "id": request, "error": {"code": code, **fields}})


def open_account():
    global next_request, opening
    next_request += 1
    opening = next_request
    send({"type": "request", "id": opening, "method": "connections.open", "deadline_ms": 2000,
          "params": {"account": f"synthetic-account-{account}", "name": "Synthetic", **connection}})


def catalogue(request, method, params):
    global account, requests
    requests += 1
    record("request:" + str(requests))
    if any(params.get(key) != value for key, value in connection.items()):
        refuse(request, "stale_connection")
        return
    if method == "catalogue.detail":
        ref = params["ref"]
        if ref["key"] != "2" and ref["key"] != "wrong-item":
            refuse(request, "unknown_item")
        elif ref["key"] == "wrong-item":
            send(response(request, item=track("2")))
        elif ref["item"] == "album":
            send(response(request, item={
                "ref": ref, "scope": "public", "subject_kind": "release",
                "fields": {"title": "Track 2 (Deluxe)", "version": "Deluxe",
                           "labels": [], "released": "2019", "original_released": None,
                           "identifiers": {"$withheld": "private"}, "country": "ZZ"},
                "form": None, "playable": None, "quality": [{"codec": "pcm", "bit_depth": 32}],
            }))
        else:
            send(response(request, item=track("2")))
        return

    route = params.get("query", params.get("destination"))
    if route.startswith("hold"):
        held[request] = route
        record("held:" + route)
        return
    if route in ("reconnect", "switch"):
        if route == "switch":
            account += 1
        open_account()
        return
    if route == "die":
        sys.exit(17)
    if route == "line-limit":
        send(response(request, items=[], padding="x" * (1024 * 1024), next=None))
        return
    if route == "signed-out":
        send(status("needs-sign-in"), response(request, items=[], next=None))
        return
    if route == "outage":
        send(status("degraded", "upstream_unavailable"), response(request, items=[], next=None))
        return
    if route == "unavailable":
        send(status("unavailable"), response(request, items=[], next=None))
        return
    if route == "wire-delivered":
        # Both frames in one write. The status notification reaches observers
        # after the wire reply and before the queued native completion.
        send(response(request, items=[track("1")], next="private-cursor-sentinel"),
             status("ready", "storage_unavailable"))
        return
    if route == "unknown-error":
        refuse(request, "private-error-sentinel", message="private-message-sentinel")
        sys.stderr.write("private-stderr-sentinel\n")
        sys.stderr.flush()
        return
    if route == "stale-wire-cursor":
        refuse(request, "stale_cursor")
        return
    if route == "wrong-error-scope":
        refuse(request, "unknown_item", generation=connection["generation"] + 1)
        return

    items, cursor = [track("1")], None
    if route in ("library", "paged-search"):
        expected = f"private-cursor-sentinel:{route}"
        if "cursor" not in params:
            cursor = expected
        elif params["cursor"] == expected:
            items = [track("2")]
        else:
            refuse(request, "stale_cursor")
            return
    elif route == "new":
        items = [track("2")]
    elif route == "empty":
        items = []
    elif route == "wrong-subject":
        items[0]["subject_kind"] = "artist"
    elif route == "portable-id":
        items[0]["fields"]["credits"][0]["artist"] = "artist_00000000000000000000000001"
    elif route == "album-credit":
        items[0]["fields"]["credits"][0]["artist"]["item"] = "album"
    elif route == "wrong-type":
        items[0]["fields"]["duration_ms"] = "0"
    elif route == "bad-date":
        items[0]["fields"]["released"] = "2023-02-29"
    elif route == "bad-withheld":
        items[0]["fields"]["copyright"]["length"] = 18
    elif route == "bad-code-order":
        items[0]["fields"]["identifiers"].reverse()
    elif route == "bad-artwork":
        items[0]["artwork"]["w"] = 32769
    elif route == "bad-url":
        items[0]["fields"]["title"] = "https://example.invalid/private-unsafe-sentinel"
    elif route == "bad-text-size":
        items[0]["fields"]["title"] = "界" * 1366
    elif route == "bad-rendition":
        items[0]["quality"][0]["sample_rate_hz"] = -1
    elif route == "bad-cursor":
        cursor = "界" * 171
    elif route in ("item-limit", "measure"):
        items = [{"ref": {"service": "example", "item": "track", "key": str(i)},
                  "subject_kind": "track", "fields": {"title": "界" * 1330, "version": "b" * 1000}}
                 for i in range(201 if route == "item-limit" else 200)]
        if route == "item-limit":
            for item in items:
                item["fields"].clear()
    elif route == "retained-limit":
        items = [{"ref": {"service": "example", "item": "track", "key": str(i)},
                  "subject_kind": "track", "fields": {"genres": ["g" * 24] * 64, "labels": ["l" * 24] * 64}}
                 for i in range(200)]
    elif route == "raw-secrets":
        items[0]["provider_row"] = {"cookie": "private-raw-sentinel"}
        items[0]["stream_url"] = "https://example.invalid/private-stream-sentinel"
        items[0]["fields"]["account_data"] = "private-personal-sentinel"
        items[0]["artwork"]["headers"] = {"Authorization": "private-header-sentinel"}
        items[0]["quality"][0]["extensions"] = {"private": "private-rendition-sentinel"}
        items[0]["portable_id"] = "track_00000000000000000000000001"
        # Explicit unsupported scope cannot smuggle arbitrary objects.
    result = response(request, items=items, next=cursor)
    if route == "wrong-echo":
        result["result"]["connection"] = "0123456789abcdef0123456789abcdef"
    if route == "wrong-generation":
        result["result"]["generation"] += 1
    if route == "deep":
        nested = None
        for _ in range(13):
            nested = [nested]
        result["result"]["unknown"] = nested
    if route == "measure":
        (state / "measurement.json").write_text(json.dumps(result["result"], separators=(",", ":"), ensure_ascii=False))
    send(result)


record("launched")
for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    request = msg.get("id")
    if kind == "hello":
        grants = msg["granted"]
        send({"type": "hello", "protocol_version": 1, "extension": {"id": extension, "version": "1"},
              "capabilities": grants})
        if "connections" in grants:
            open_account()
    elif kind == "reply" and request == opening:
        if "result" in msg:
            connection = msg["result"]
            send(status("ready"))
    elif kind == "cancel" and request in held:
        record("cancel:" + held.pop(request))
        # The original success may have crossed the cancellation in flight.
        send(response(request, items=[track("1")], next="private-cursor-sentinel"))
    elif kind == "cancel":
        refuse(request, "canceled")
    elif kind == "request" and msg["method"].startswith("catalogue."):
        if "catalogue" in grants:
            catalogue(request, msg["method"], msg["params"])
        else:
            record("ungranted-request")
            refuse(request, "capability_denied")
    elif kind == "shutdown":
        break
