"""Write a muzaiten extension as a few Python functions.

Copy this file beside your helper. It needs only the standard library and
speaks version 1 of the protocol described in
docs/internals/extension-protocol.md.

    from muzaiten_extension import Extension, item, stream

    ext = Extension()

    @ext.action("stations")
    def stations(input):
        return [item("groove", title="Groove Salad")]

    @ext.resolve
    def resolve(key, purpose):
        return stream("https://radio.example/groove.mp3", codec="mp3")

    ext.run()

A handler that raises answers the request with an error and leaves the
helper running. The traceback goes to standard error. muzaiten does not
keep standard error, so run the helper under `extension-dev run` to read it.
"""

import json
import os
from pathlib import Path
import sys
import time
import traceback


class ExtensionError(Exception):
    """Answer a request with a protocol error code, such as "unavailable"."""

    def __init__(self, code, message=""):
        super().__init__(message or code)
        self.code = code


def item(key, title, **fields):
    """A song for the queue. `key` comes back to the resolve handler."""
    if not key or not title:
        raise ValueError("an item needs a key and a title")
    if len(key.encode()) > 512:
        raise ValueError("an item key takes at most 512 bytes")
    return {"item": key, "title": title, **fields}


def stream(url, expires_in_s=3600, report_context=None, **format):
    """Something playable: https, http on this computer, or a file inside directory()."""
    return {"handle": {"url": url, "expires_at_ms": int((time.time() + expires_in_s) * 1000),
                       "report_context": report_context or {}, "format": format}}


class Extension:
    def __init__(self, manifest=None):
        path = Path(manifest) if manifest else self._find_manifest()
        self.manifest = json.loads(path.read_text(encoding="utf-8"))
        self.settings = {}
        self.granted = []
        self._actions, self._resolve, self._report = {}, None, None
        # Prints from a handler must not reach the protocol.
        self._out, sys.stdout = sys.stdout, sys.stderr

    @staticmethod
    def _find_manifest():
        here = Path(sys.argv[0]).resolve().parent
        found = sorted(here.glob("*.extension.json"))
        if len(found) != 1:
            raise SystemExit(f"expected one *.extension.json in {here}, found {len(found)}")
        return found[0]

    def action(self, name):
        declared = [row["id"] for row in self.manifest.get("actions", [])]
        if name not in declared:
            raise SystemExit(f'the manifest declares no action "{name}" (it has {declared})')

        def register(handler):
            self._actions[name] = handler
            return handler
        return register

    def resolve(self, handler):
        self._resolve = handler
        return handler

    def report(self, handler):
        """Playback events. One is acknowledged after the handler returns."""
        self._report = handler
        return handler

    @staticmethod
    def directory(kind):
        """The private "data", "state" or "cache" directory of this extension."""
        return Path(os.environ[f"MUZAITEN_EXTENSION_{kind.upper()}_DIR"])

    def _send(self, message):
        self._out.write(json.dumps({"v": 1, **message}, separators=(",", ":")) + "\n")
        self._out.flush()

    def _answer(self, message):
        method, params = message["method"], message.get("params", {})
        if method == "actions.invoke":
            handler = self._actions.get(params.get("action"))
            if handler is None:
                raise ExtensionError("unknown_method", "No handler for this action")
            result = handler(params.get("input", {}))
            if isinstance(result, str):
                return {"kind": "message", "text": result}
            return result if isinstance(result, dict) else {"kind": "enqueue", "items": list(result)}
        if method == "media.resolve" and self._resolve:
            return self._resolve(params["item"], params.get("purpose", "play"))
        raise ExtensionError("unknown_method", "Unsupported method")

    def run(self):
        for line in sys.stdin:
            message = json.loads(line)
            kind = message.get("type")
            if kind == "hello":
                self.granted, self.settings = message["granted"], message.get("settings", {})
                self._send({"type": "hello", "protocol_version": 1, "capabilities": self.granted,
                            "extension": {"id": self.manifest["id"], "version": self.manifest["version"]}})
            elif kind == "request":
                try:
                    self._send({"type": "reply", "id": message["id"], "result": self._answer(message)})
                except Exception as error:
                    if not isinstance(error, ExtensionError):
                        traceback.print_exc()
                    self._send({"type": "reply", "id": message["id"], "error": {
                        "code": getattr(error, "code", "unavailable"), "message": str(error)[:200]}})
            elif kind == "cancel":
                # Handlers run one at a time, so a cancelled request has already been answered.
                continue
            elif kind == "event":
                if self._report:
                    self._report(message["data"])
                self._send({"type": "ack", "seq": message["seq"]})
