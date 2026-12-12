# Appended to service_exchange.py by the native host test. Shares the E0 item
# builder and uses the production hello/connection/readiness envelopes.
import json
import os
import sys
from collections import deque
from threading import Lock, Timer

state = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
extension = sys.argv[1]
connection = {}
account_file = state / "account-number"
account = int(account_file.read_text()) if account_file.exists() else 1
next_request = 0
opening = None
held = {}
requests = 0
cache = Path(os.environ["MUZAITEN_EXTENSION_CACHE_DIR"])
staged = {}
staged_lock = Lock()
seen_tickets = deque(maxlen=128)
held_art = {}


def png_cover(width, height, rgb, encoded_size=None):
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    output = b"\x89PNG\r\n\x1a\n" + png_chunk(b"IHDR", header)
    if width and height and width <= 32768 and width * height <= 4096 * 4096:
        compressor = zlib.compressobj()
        row = b"\0" + bytes(rgb) * width
        raster = b"".join(compressor.compress(row) for _ in range(height)) + compressor.flush()
    else:
        raster = zlib.compress(b"\0")
    data = png_chunk(b"IDAT", raster) + png_chunk(b"IEND", b"")
    if encoded_size:
        output += png_chunk(b"ruSt", bytes(encoded_size - len(output) - len(data) - 12))
    return output + data


def png_chunk(name, data):
    return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))


def artwork(ref):
    color = (228, 17, 42) if account > 1 or extension.endswith(".other") else (18, 52, 86)
    width, height, mime = 320, 200, "image/png"
    if ref in ("jpeg", "progressive", "truncated-jpeg"):
        mime = "image/jpeg"
        width, height = 512, 512
        payload = (state / ("progressive.jpg" if ref == "progressive" else "cover.jpg")).read_bytes()
        if ref == "truncated-jpeg":
            payload = payload[:-20] + b"\xff\xd9"
    else:
        width, height = {"pixels-at": (4096, 4096), "pixels-over": (4097, 4096),
                         "dimension-over": (32769, 1), "dimension-at": (32768, 1), "zero": (0, 1)}.get(ref, (320, 200))
        encoded = {"encoded-at": 8 * 1024 * 1024, "encoded-over": 8 * 1024 * 1024 + 1,
                   "actual-over": 8 * 1024 * 1024 + 1}.get(ref)
        payload = png_cover(width, height, color, encoded)
        if ref == "truncated":
            payload = payload[:-1]
        if ref == "animated":
            payload = payload[:33] + png_chunk(b"acTL", struct.pack(">II", 1, 0)) + payload[33:]
        if ref == "discontinuous":
            raster = payload[41:-16]
            payload = (payload[:33] + png_chunk(b"IDAT", raster[:10]) + png_chunk(b"ruSt", b"")
                       + png_chunk(b"IDAT", raster[10:]) + payload[-12:])
    return payload, mime, width, height


def expire_art(ticket):
    with staged_lock:
        item = staged.pop(ticket, None)
    if item:
        item[0].unlink(missing_ok=True)
        if item[2] == "replace-root":
            (cache / item[0].name).unlink(missing_ok=True)
        aliases = {"symlink": "private-link-sentinel", "directory-link": "private-dir-sentinel",
                   "hardlink": "private-hardlink-sentinel", "fifo": "private-fifo-sentinel"}
        if alias := aliases.get(item[2]):
            (cache / alias).unlink(missing_ok=True)


def resource(request, method, params, reply_lifetime_ms):
    ticket = params["ticket"]
    if any(params.get(key) != value for key, value in connection.items()):
        refuse(request, "stale_connection")
        return
    if method == "resource.consumed":
        with staged_lock:
            item = staged.get(ticket)
        if not item or item[1] != connection:
            record("bad-consume")
            refuse(request, "stale_ticket")
            return
        record("consumed:" + item[2])
        if item[2] == "hold-consume":
            held_art[request] = (ticket, item[2])
            return
        expire_art(ticket)
        reply = response(request, ticket="wrong" if item[2] == "wrong-consume" else ticket, released=True)
        if item[2] == "cover":
            send(reply, reply)
        else:
            send(reply)
        return
    if ticket in seen_tickets:
        record("reused-ticket")
        refuse(request, "stale_ticket")
        return
    seen_tickets.append(ticket)
    ref = params["ref"]
    record("fetch:" + ref)
    if ref == "refused":
        refuse(request, "resource_unavailable", message="private-resource-error-sentinel")
        return
    if ref.startswith("hold") and ref != "hold-consume":
        held_art[request] = (ticket, ref)
        return
    with staged_lock:
        if len(staged) >= 32:
            refuse(request, "busy")
            return
    content, mime, _, _ = artwork(ref)
    folder = cache / "images" if ref == "jpeg" else cache
    path = folder / ("private-stage-sentinel-" + ticket)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)
    with staged_lock:
        staged[ticket] = (path, connection.copy(), ref)
    expected_ok = ref in ("cover", "jpeg", "encoded-at", "pixels-at", "dimension-at", "hold-consume", "wrong-consume")
    expected_ok = expected_ok or len(ref.encode()) == 512
    expiry = Timer(reply_lifetime_ms / 1000 if expected_ok else 0.5, expire_art, args=(ticket,))
    expiry.daemon = True
    expiry.start()
    reply = dict(ticket=ticket, path=path.relative_to(cache).as_posix(), mime=mime,
                 size=len(content), sha256=sha256(content).hexdigest())
    if ref == "parent":
        reply["path"] = "../" + path.name
    elif ref == "absolute":
        reply["path"] = str(path)
    elif ref == "symlink":
        linked = cache / "private-link-sentinel"
        linked.symlink_to(path)
        reply["path"] = linked.name
    elif ref == "directory-link":
        linked = cache / "private-dir-sentinel"
        linked.symlink_to(cache, target_is_directory=True)
        reply["path"] = linked.name + "/" + path.name
    elif ref == "hardlink":
        linked = cache / "private-hardlink-sentinel"
        os.link(path, linked)
        reply["path"] = linked.name
    elif ref == "fifo":
        fifo = cache / "private-fifo-sentinel"
        os.mkfifo(fifo)
        reply["path"] = fifo.name
    elif ref == "missing":
        path.unlink()
    elif ref == "replace-root":
        displaced = cache.with_name("retired-art-root")
        cache.rename(displaced)
        cache.mkdir()
        (cache / path.name).write_bytes(content)
        with staged_lock:
            staged[ticket] = (displaced / path.name, connection.copy(), ref)
    elif ref in ("size", "actual-over"):
        reply["size"] -= 1
    elif ref == "digest":
        reply["sha256"] = "ab" * 32
    elif ref == "uppercase":
        reply["sha256"] = reply["sha256"].upper()
    elif ref == "ticket":
        reply["ticket"] = "wrong"
    elif ref == "mime":
        reply["mime"] = "image/jpeg"
    elif ref == "format":
        reply["mime"] = "image/gif"
    if ref == "wrong-scope":
        send({**response(request), "result": {**connection, **reply, "generation": connection["generation"] + 1}})
    else:
        send(response(request, **reply, ignored="private-resource-field-sentinel"))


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
        item["listing"]["playable"] = True
        item["artwork"] = {"ref": "cover", "sha256": "ab" * 32, "w": 320, "h": 200}
    if key == "2":
        item["scope"] = "unknown"
        item["listing"]["quality"] = [{"codec": "pcm", "sample_rate_hz": 96000, "channels": 2, "bit_depth": 24}]
        item["listing"]["playable"] = False
    return item


def observation_item(edition):
    first = edition == "studio"
    shared = {"service": "example", "item": "performer", "key": "artist-key"}
    homonym = {**shared, "item": "artist"}
    overseas = {**shared, "service": "example.other"}
    credits = [
        {"artist": shared, "name": "North" if first else "North Quartet", "join": " feat. "},
        {"artist": homonym, "name": "North", "join": " & " if first else ""},
        {"artist": shared, "name": "NORTH" if first else "NQ"},
    ]
    fields = {
        "title": "Same title", "version": "Studio" if first else "Deluxe",
        "duration_ms": 0 if first else 123456, "original_released": None,
        "copyright": {"$withheld": "personal"}, "released": "2024-02-29",
        "credits": credits,
        "contributors": [{"artist": overseas, "name": "North", "roles": [
            {"role": "producer", "text": "Production"}, {"text": "Programming"}]},
            {"name": "Studio desk", "roles": [{"role": "engineer"}]}],
        "alternates": [{"text": "Édition", "kind": "transliteration", "locale": "fr-CA", "script": "Latn"}],
        "language": "fra", "script": "Latn", "labels": [],
        "replaygain": {"gain_db": "-7.10", "peak": "0.00"},
    }
    if first:
        fields.update(explicit=False, identifiers=["isrc:GBABC2500001", "isrc:ambiguous"])
    return {
        "ref": {"service": "example", "item": "recording", "key": "private-" + edition},
        "subject_kind": "recording", "scope": "public" if first else "account",
        "fields": fields, "supplier": "Independent supplier" if first else None,
        "listing": {
            "service": "example", "item": "recording", "key": "private-" + edition,
            "playable": True,
            "form": "audio-track" if first else {"$withheld": "private"},
            "quality": [{"codec": "flac", "sample_rate_hz": 96000, "bit_depth": 24,
                         "channels": 2, "bitrate_kbps": 3500}] if first else None,
        },
        "artwork": {"ref": "cover", "sha256": "ab" * 32, "w": 320, "h": 200},
        "portable_id": "recording_00000000000000000000000099",
        "provider_row": {"secret": "raw-payload-sentinel"},
    }


def record(event):
    with (state / "checks").open("a") as out:
        out.write(event + "\n")


def send(*messages):
    payload = "".join(json.dumps({"v": 1, **message}, separators=(",", ":"), ensure_ascii=False) + "\n"
                      for message in messages)
    sys.stdout.write(payload)
    sys.stdout.flush()


def status(readiness, reason=None, capability="catalogue"):
    data = {"capability": capability, "state": readiness, **connection}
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
        if ref == observation_item("deluxe")["ref"]:
            send(response(request, item=observation_item("deluxe")))
        elif ref["key"] != "2" and ref["key"] != "wrong-item":
            refuse(request, "unknown_item")
        elif ref["key"] == "wrong-item":
            send(response(request, item=track("2")))
        elif ref["item"] == "album":
            send(response(request, item={
                "ref": ref, "scope": "public", "subject_kind": "release",
                "fields": {"title": "Track 2 (Deluxe)", "version": "Deluxe",
                           "labels": [], "released": "2019", "original_released": None,
                           "identifiers": {"$withheld": "private"}, "country": "ZZ"},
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
    elif route == "observations":
        if params.get("cursor") == "observation-tail":
            items = [observation_item("deluxe")]
        elif "cursor" not in params:
            studio = observation_item("studio")
            items = [studio]
            # Same opaque key under a different service and two item namespaces.
            items.append({**studio, "ref": {**studio["ref"], "service": "example.other"},
                          "listing": {**studio["listing"], "service": "example.other"}})
            for token in ("album", "release"):
                items.append({"ref": {**studio["ref"], "item": token}, "subject_kind": "release",
                              "fields": {"title": "Same title", "version": token}})
            items.extend([track("1"), {"ref": {**studio["ref"], "item": "link"},
                                       "subject_kind": "link", "fields": {}}])
            cursor = "observation-tail"
        else:
            refuse(request, "stale_cursor")
            return
    elif route in ("observation-admission", "observation-updated", "observation-too-large", "observation-growth"):
        studio = observation_item("studio")
        studio["fields"]["credits"][0]["artist"]["key"] = "Act|É/one"
        studio["fields"]["credits"][1]["artist"] = {"service": "example", "item": "performer", "key": "act|É/one"}
        studio["fields"]["credits"][2]["artist"]["key"] = "Act|É/one"
        studio["fields"]["contributors"][0]["artist"]["key"] = "Act|É/one"
        if route in ("observation-updated", "observation-too-large"):
            studio["fields"]["duration_ms"] = (1 << 53) - (route == "observation-updated")
            studio["fields"]["title"] = "Corrected title"
            studio["fields"]["credits"][0]["name"] = "Updated credit"
        items = [studio]
        if route == "observation-admission":
            items += [{**studio, "ref": {**studio["ref"], "service": "example.other"},
                       "listing": {**studio["listing"], "service": "example.other"}},
                      observation_item("deluxe")]
            items[2]["fields"]["credits"] = studio["fields"]["credits"]
            items[2]["fields"]["contributors"] = studio["fields"]["contributors"]
        elif route == "observation-growth":
            items = [{**studio, "ref": {**studio["ref"], "key": f"growth-{i}"},
                      "listing": {**studio["listing"], "key": f"growth-{i}"}} for i in range(128)]
    elif route == "observation-representative":
        items = [observation_item("studio")]
    elif route == "observation-maximum":
        maximum = observation_item("studio")
        maximum["fields"]["labels"] = ["l" * 4096] * 64
        maximum["fields"]["genres"] = ["g" * 4096] * 64
        maximum["fields"]["credits"] = [
            {"artist": {"service": "example", "item": "performer", "key": str(i) + "/" + "a" * 509},
             "name": "n" * 4096, "join": "j" * 4096} for i in range(57)]
        items = [maximum]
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
        items[0]["listing"]["quality"][0]["sample_rate_hz"] = -1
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
    elif route.startswith("art-"):
        ref = route[4:]
        if ref == "paged-cover":
            ref = "cover"
            cursor = None if "cursor" in params else "covers-next"
            if cursor is None:
                items = [track("2")]
        if ref in ("resource-signed-out", "resource-ready"):
            send(status("needs-sign-in" if ref == "resource-signed-out" else "ready", capability="resource.fetch"))
            ref = "cover"
        if ref in ("cover", "jpeg", "expected-dimensions", "expected-digest"):
            data, _, width, height = artwork(ref)
            items[0]["artwork"] = {"ref": ref, "w": width + (ref == "expected-dimensions"),
                                    "h": height, "sha256": "ab" * 32 if ref == "expected-digest" else sha256(data).hexdigest()}
        else:
            bounded = {"ref-at": "界" * 170 + "xx", "ref-over": "界" * 171}
            items[0]["artwork"] = {"ref": bounded.get(ref, ref)}
    elif route == "raw-secrets":
        items[0]["provider_row"] = {"cookie": "private-raw-sentinel"}
        items[0]["stream_url"] = "https://example.invalid/private-stream-sentinel"
        items[0]["fields"]["account_data"] = "private-personal-sentinel"
        items[0]["artwork"]["headers"] = {"Authorization": "private-header-sentinel"}
        items[0]["listing"]["quality"][0]["extensions"] = {"private": "private-rendition-sentinel"}
        items[0]["portable_id"] = "track_00000000000000000000000001"
        # Explicit unsupported scope cannot smuggle arbitrary objects.
    if route == "native-actions":
        items = [observation_item("studio")]
    if route == "native-collection":
        items = [{
            "ref": {"service": "example", "item": "playlist", "key": "pl-mix-1"},
            "subject_kind": "playlist",
            "scope": "public",
            "fields": {"title": "Mix One"},
        }]
    result = response(request, items=items, next=cursor)
    if route == "art-paged-cover":
        result["result"]["presentation"] = {"pm_version": 1, "components": [
            {"type": "action", "action": "rate", "label": "Rate", "value": 75, "subject": {"row": 0}},
        ]}
    if route == "native-actions":
        subject = {"row": 0}
        components = [{"type": "action", "action": action, "label": action, "subject": subject}
                      for action in ("enqueue", "play-next", "play-now", "rate", "prefer")]
        components[3]["value"] = 73
        components[4]["value"] = "dislike"
        components.extend({"type": "action", "action": "invoke", "label": action, "id": action,
                           "subject": subject}
                          for action in ("catalogue-message", "catalogue-enqueue", "legacy", "undeclared"))
        result["result"]["presentation"] = {"pm_version": 1, "components": components}
    if route == "native-collection":
        subject = {"row": 0}
        result["result"]["presentation"] = {
            "pm_version": 1,
            "components": [
                {"type": "action", "action": "enqueue", "label": "direct-enqueue", "subject": subject},
                {"type": "action", "action": "invoke", "label": "enqueue-playlist", "id": "catalogue-enqueue", "subject": subject},
            ],
        }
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
for expired in cache.glob("private-stage-sentinel-*"):
    expired.unlink()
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
            account_file.write_text(str(account))
            send(status("ready"))
            if "resource.fetch" in grants:
                send(status("ready", capability="resource.fetch"))
    elif kind == "cancel" and request in held_art:
        ticket, ref = held_art.pop(request)
        expire_art(ticket)
        record("cancel-art:" + ref)
        send(response(request, ticket=ticket, released=True))
    elif kind == "notify" and msg["name"] == "connection.retired":
        for ticket in list(staged):
            expire_art(ticket)
    elif kind == "cancel" and request in held:
        record("cancel:" + held.pop(request))
        # The original success may have crossed the cancellation in flight.
        send(response(request, items=[track("1")], next="private-cursor-sentinel"))
    elif kind == "cancel":
        refuse(request, "canceled")
    elif kind == "request" and msg["method"].startswith("resource."):
        if "resource.fetch" in grants:
            resource(request, msg["method"], msg["params"], msg["deadline_ms"])
        else:
            record("ungranted-request")
            refuse(request, "capability_denied")
    elif kind == "request" and msg["method"] == "media.resolve":
        refuse(request, "unknown_item")
    elif kind == "request" and msg["method"] == "actions.invoke":
        record("invoke:" + msg["params"]["action"])
        params = msg["params"]
        if params.get("action") == "legacy":
            send(response(request, kind="message", text="Legacy reply"))
        elif any(params.get(key) != value for key, value in connection.items()):
            refuse(request, "stale_connection")
        else:
            binding = {key: params[key] for key in ("action", "route_serial", "subject") if key in params}
            outcome = params["outcome"]
            if params["input"].get("text") == "wrong-outcome":
                outcome = "play-now"
            if params["input"].get("text") == "wrong-subject":
                binding["subject"] = {**binding["subject"], "key": "another-subject"}
            result = {"kind": outcome, "binding": binding}
            if outcome == "message":
                result["text"] = "Native reply"
            elif binding.get("subject", {}).get("item") == "playlist":
                result["items"] = [
                    {"item": "track-a", "title": "Mix Track A", "artist": "Artist A", "duration_ms": 180000},
                    {"item": "track-b", "title": "Mix Track B", "artist": "Artist B", "duration_ms": 210000},
                ]
            send(response(request, **result))
    elif kind == "request" and msg["method"].startswith("catalogue."):
        if "catalogue" in grants:
            catalogue(request, msg["method"], msg["params"])
        else:
            record("ungranted-request")
            refuse(request, "capability_denied")
    elif kind == "shutdown":
        break
