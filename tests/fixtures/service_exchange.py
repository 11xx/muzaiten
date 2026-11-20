"""Offline catalogue pages and host-owned interaction tickets for the v1 proposal."""

from time import monotonic


def artist(key):
    return {"artist": {"service": "example", "item": "artist", "key": key}, "name": "North"}


def page_item(key, credits):
    return {"ref": {"service": "example", "item": "track", "key": key},
            "scope": "public", "form": "audio-track",
            "fields": {"title": f"Track {key}", "credits": credits}}


class ServiceExchange:
    def __init__(self, granted, emit, fault):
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

    def reply(self, request, **result):
        self.emit({"type": "reply", "id": request, "result": result})

    def refuse(self, request, code):
        self.emit({"type": "reply", "id": request, "error": {"code": code}})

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
            item = page_item("1", [{**artist("a"), "join": " & "}, artist("b")])
        elif self.cursors.get(cursor) == (context, destination):
            item = page_item("2", [artist("b")])
            cursor = None
        else:
            self.refuse(request, "stale_cursor")
            return
        self.reply(request, connection=context[0], generation=context[1], items=[item], next=cursor)

    def handle(self, message):
        kind = message["type"]
        request = message.get("id")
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
        methods = {"catalogue.page": "catalogue", "auth.begin": "auth.interaction",
                   "auth.answer": "auth.interaction"}
        method = message.get("method")
        if kind != "request" or method not in methods:
            return False
        if methods[method] not in self.granted:
            self.refuse(request, "capability_denied")
            return True
        params = message["params"]
        context = (params["connection"], params["generation"])
        if method == "catalogue.page":
            self.page(request, params, context)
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
