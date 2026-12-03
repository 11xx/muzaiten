"""Offline catalogue pages and host-owned interaction tickets for the v1 proposal."""

from hashlib import sha256
from pathlib import Path
from tempfile import NamedTemporaryFile
from time import monotonic, time
import struct
import zlib


def artist(key):
    return {"artist": {"service": "example", "item": "artist", "key": key}, "name": "North"}


def pcm_rendition():
    return {"codec": "pcm", "sample_rate_hz": 48000, "channels": 2, "bit_depth": 16}


def page_item(key):
    credits = [{**artist("a"), "join": " & "}, artist("b")] if key == "1" else [artist("b")]
    return {"ref": {"service": "example", "item": "track", "key": key},
            "subject_kind": "track", "scope": "public",
            "listing": {"service": "example", "item": "track", "key": key,
                        "form": "audio-track", "quality": [pcm_rendition()]},
            "fields": {"title": f"Track {key}", "credits": credits,
                       "identifiers": [f"example/track:{key}"]}}


def cover_png():
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))
    header = struct.pack(">IIBBBBB", 1, 1, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
            chunk(b"IDAT", zlib.compress(b"\0\x12\x34\x56")) + chunk(b"IEND", b""))


class ServiceExchange:
    def __init__(self, granted, emit, fault, cache, audio):
        self.granted = set(granted)
        self.emit = emit
        self.fault = fault
        self.next_id = 1
        self.next_cursor = 1
        self.prompts = {}
        self.retiring = set()
        self.tickets = {}
        self.cursors = {}
        self.held_page = None
        self.cache = Path(cache)
        self.audio = audio
        self.resources = {}
        self.leases = {}
        self.next_lease = 1
        self.connection = None
        self.open_request = None
        self.account_number = 0

    def open_account(self):
        self.open_request = self.next_id
        self.next_id += 1
        self.account_number += 1
        self.emit({"type": "request", "id": self.open_request, "method": "connections.open",
                   "deadline_ms": 2000, "params": {"account": f"source-{self.account_number}",
                                                   "name": "Example"}})

    def retire_account(self):
        self.connection = None
        self.cursors.clear()
        self.leases.clear()
        self.tickets.clear()
        for path in self.resources.values():
            path[0].unlink(missing_ok=True)
        self.resources.clear()
        if self.held_page is not None:
            self.refuse(self.held_page, "stale_connection")
            self.held_page = None
        for outgoing, (begin, _) in self.prompts.items():
            self.retiring.add(outgoing)
            self.emit({"type": "cancel", "id": outgoing})
            self.refuse(begin, "stale_connection")
        self.prompts.clear()

    def reply(self, request, **result):
        self.emit({"type": "reply", "id": request, "result": result})

    def refuse(self, request, code):
        self.emit({"type": "reply", "id": request, "error": {"code": code}})

    def resource(self, request, method, params, context, deadline_ms):
        scope = {"connection": context[0], "generation": context[1]}
        for key, (path, expires) in list(self.resources.items()):
            if monotonic() >= expires:
                path.unlink(missing_ok=True)
                del self.resources[key]
        key = (context, params["ticket"])
        if method == "resource.consumed":
            staging = self.resources.pop(key, None)
            if staging is None:
                self.refuse(request, "stale_ticket")
            else:
                staging[0].unlink(missing_ok=True)
                self.reply(request, **scope, ticket=params["ticket"], released=True)
            return
        if params["ref"] != "cover" or key in self.resources:
            self.refuse(request, "resource_unavailable")
            return
        payload = cover_png()
        self.cache.mkdir(parents=True, exist_ok=True)
        with NamedTemporaryFile(dir=self.cache, prefix="art-", delete=False) as stream:
            stream.write(payload)
            path = Path(stream.name)
        self.resources[key] = path, monotonic() + deadline_ms / 1000
        self.reply(request, **scope, ticket=params["ticket"], path=path.name, mime="image/png",
                   size=len(payload), sha256=sha256(payload).hexdigest())

    def lease(self, request, method, params, context):
        owner = (context, params["occurrence"])
        now = int(time() * 1000)
        if method == "media.resolve":
            if "lease" not in self.granted:
                self.refuse(request, "capability_denied")
                return
            if params.get("item") not in ("1", "2") or params.get("purpose") not in ("play", "prepare-next", "revalidate"):
                self.refuse(request, "source_unavailable")
                return
            fmt = pcm_rendition()
            policy = params["policy"]
            if policy["mode"] == "strict" and any(fmt.get(k) != v for k, v in policy["rendition"].items()):
                self.refuse(request, "rendition_unavailable")
                return
            token = f"lease-{self.next_lease}"
            self.next_lease += 1
            expiry = now + 3600000
            self.leases[token] = owner, expiry
            self.reply(request, connection=context[0], generation=context[1], occurrence=params["occurrence"],
                       lease=token, handle={"url": self.audio.as_uri(), "expires_at_ms": expiry,
                                            "format": fmt, "report_context": {"source": params["item"]}})
            return
        token = params["lease"]
        held, expiry = self.leases.get(token, (None, 0))
        if held != owner or expiry <= now:
            self.refuse(request, "lease_unavailable")
        elif method == "lease.release":
            del self.leases[token]
            self.reply(request, connection=context[0], generation=context[1], released=True)
        elif self.fault == "expire-before-handoff":
            del self.leases[token]
            self.refuse(request, "lease_unavailable")
        else:
            self.reply(request, connection=context[0], generation=context[1], expires_at_ms=expiry)

    def page(self, request, params, context):
        destination = params.get("destination")
        if destination != "library":
            self.refuse(request, "unknown_destination")
            return
        if self.fault == "hold-first-page" and self.held_page is None:
            self.held_page = request
            self.fault = ""
            return
        cursor = params.get("cursor")
        if cursor is None:
            cursor = "after-first" if self.next_cursor == 1 else f"after-first-{self.next_cursor}"
            self.next_cursor += 1
            self.cursors[cursor] = (context, destination)
            item = page_item("1")
        elif self.cursors.get(cursor) == (context, destination):
            item = page_item("2")
            cursor = None
        else:
            self.refuse(request, "stale_cursor")
            return
        self.reply(request, connection=context[0], generation=context[1], items=[item], next=cursor)

    def handle(self, message):
        kind = message["type"]
        request = message.get("id")
        if kind == "reply" and request is not None and request == self.open_request:
            self.open_request = None
            if "result" in message:
                result = message["result"]
                self.connection = result["connection"], result["generation"]
            return True
        if kind == "notify" and message.get("name") == "connection.retired":
            data = message["data"]
            if self.connection == (data["connection"], data["generation"]):
                self.retire_account()
                self.open_account()
            return True
        if kind == "cancel" and request == self.held_page and request is not None:
            self.held_page = None
            self.refuse(request, "canceled")
            return True
        if kind == "cancel":
            outgoing = next((n for n, (begin, _) in self.prompts.items() if begin == request), None)
            if outgoing is not None:
                del self.prompts[outgoing]
                self.retiring.add(outgoing)
                self.emit({"type": "cancel", "id": outgoing})
                self.refuse(request, "canceled")
                return True
        if kind == "reply" and request in self.retiring:
            self.retiring.remove(request)
            return True
        if kind == "reply" and request in self.prompts:
            begin, context = self.prompts.pop(request)
            if "error" in message:
                self.refuse(begin, "interaction_unavailable")
            else:
                answer = message["result"]
                ticket = answer["ticket"]
                lifetime = answer["expires_in_ms"]
                if (not isinstance(ticket, str) or not ticket or ticket in self.tickets
                        or type(lifetime) is not int or lifetime <= 0):
                    self.refuse(begin, "invalid_ticket")
                else:
                    self.tickets[ticket] = context, monotonic() + lifetime / 1000
                    self.reply(begin, ticket=ticket)
            return True
        methods = {"catalogue.page": "catalogue", "catalogue.detail": "catalogue",
                   "catalogue.search": "catalogue", "auth.begin": "auth.interaction",
                   "auth.answer": "auth.interaction", "resource.fetch": "resource.fetch",
                   "resource.consumed": "resource.fetch", "lease.check": "lease",
                   "lease.release": "lease"}
        method = message.get("method")
        if method == "media.resolve" and "lease" in self.granted:
            methods[method] = "media.resolve"
        if kind != "request" or method not in methods:
            return False
        if methods[method] not in self.granted:
            self.refuse(request, "capability_denied")
            return True
        params = message["params"]
        context = (params["connection"], params["generation"])
        if "connections" in self.granted and context != self.connection:
            self.refuse(request, "stale_connection")
            return True
        if method == "catalogue.page":
            self.page(request, params, context)
        elif method in ("catalogue.search", "catalogue.detail"):
            catalogue = [page_item("1"), page_item("2")]
            context_fields = {"connection": context[0], "generation": context[1]}
            if method == "catalogue.search":
                query = params["query"].casefold()
                matches = [item for item in catalogue if query in item["fields"]["title"].casefold()]
                self.reply(request, **context_fields, items=matches, next=None)
            else:
                match = next((item for item in catalogue if item["ref"] == params["ref"]), None)
                if match:
                    self.reply(request, **context_fields, item=match)
                else:
                    self.refuse(request, "unknown_item")
        elif method.startswith("resource."):
            self.resource(request, method, params, context, message["deadline_ms"])
        elif method in ("media.resolve", "lease.check", "lease.release"):
            self.lease(request, method, params, context)
        elif method == "auth.begin":
            if len(self.prompts) + len(self.retiring) >= 16:
                self.refuse(request, "busy")
                return True
            outgoing = self.next_id
            self.next_id += 1
            self.prompts[outgoing] = request, context
            self.emit({"type": "request", "id": outgoing, "method": "auth.interaction",
                       "deadline_ms": 2000, "params": {"connection": context[0],
                                                       "generation": context[1], "kind": "confirm"}})
        else:
            ticket = params["ticket"]
            owner, expiry = self.tickets.get(ticket, (None, 0))
            if owner != context or expiry <= monotonic():
                self.refuse(request, "stale_interaction")
            elif params.get("outcome") not in ("cancelled", "confirmed"):
                self.refuse(request, "invalid_answer")
            else:
                del self.tickets[ticket]
                self.reply(request, accepted=True)
        return True
