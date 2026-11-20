"""Loopback transport for native scrobbler callers, with nonsecret request witnesses."""

from contextlib import contextmanager
import http.server
import json
import ssl
import subprocess
import threading
from urllib.parse import parse_qs, urlsplit
from xml.sax.saxutils import escape

HOSTS = ("api.listenbrainz.org", "ws.audioscrobbler.com")
TOKENS = {
    "synthetic-scrobble-alpha": "alpha",
    "synthetic-scrobble-alpha-rotated": "rotated",
    "synthetic-scrobble-beta": "beta",
    "synthetic-scrobble-lastfm": "lastfm",
    "synthetic-scrobble-lastfm-fresh": "lastfm-fresh",
    "synthetic-scrobble-official": "official",
    "synthetic-scrobble-keyring": "keyring",
}


@contextmanager
def transport(root):
    certificate = root / "scrobble-proxy.pem"
    key = root / "scrobble-proxy.key"
    trace = root / "scrobble-requests.jsonl"
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
         "-subj", "/CN=synthetic-scrobbler-proxy", "-addext",
         "subjectAltName=" + ",".join("DNS:" + host for host in HOSTS),
         "-keyout", str(key), "-out", str(certificate)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True, timeout=8,
    )
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.load_cert_chain(certificate, key)
    guard = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_CONNECT(self):
            if self.path not in {host + ":443" for host in HOSTS}:
                self.send_error(403)
                return
            self.send_response(200)
            self.end_headers()
            try:
                with context.wrap_socket(self.connection, server_side=True) as tunnel:
                    Handler(tunnel, self.client_address, self.server)
            except (ssl.SSLError, OSError):
                pass

        def do_GET(self):
            self.reply()

        def do_POST(self):
            self.reply()

        def send(self, payload, kind="application/json", status=200):
            self.send_response(status)
            self.send_header("Content-Type", kind)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        def reply(self):
            target = urlsplit(self.path)
            path = target.path
            token = self.headers.get("Authorization", "").removeprefix("Token ")
            body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
            fields = parse_qs(body.decode())
            method = fields.get("method", [""])[0]
            if method:
                token = fields.get("sk", [""])[0]
            credential = TOKENS.get(token, "unknown")
            witness = {"path": path, "query": target.query, "credential": credential, "method": method}
            with guard, trace.open("a") as log:
                log.write(json.dumps(witness) + "\n")
            if method:
                self.lastfm(method, credential, fields)
                return
            if path.endswith("/validate-token"):
                if path.startswith("/hold/"):
                    (root / "scrobble-holding").touch()
                    for _ in range(250):
                        if (root / "scrobble-release").exists():
                            break
                        threading.Event().wait(0.02)
                username = "stale-" + credential if path.startswith("/hold/") else credential
                self.send(json.dumps({"valid": credential != "unknown", "user_name": username}).encode())
            elif path.endswith("/submit-listens"):
                if path.startswith("/fail/"):
                    self.send(b"{}", status=503)
                else:
                    self.send(b'{"status":"ok"}', status=200 if credential != "unknown" else 403)
            elif path.endswith("/listen-count"):
                self.send(b'{"payload":{"count":0}}')
            elif path.endswith("/listens"):
                self.send(b'{"payload":{"listens":[]}}')
            else:
                self.send(b"{}", status=404)

        def lastfm(self, method, credential, fields):
            if method == "auth.getToken":
                xml = "<token>synthetic-lastfm-browser-code</token>"
            elif method == "auth.getSession":
                xml = "<session><name>fixture</name><key>synthetic-scrobble-lastfm-fresh</key></session>"
            elif method == "track.scrobble" and credential in {"lastfm", "lastfm-fresh"}:
                rows = sum(key.startswith("timestamp[") for key in fields)
                rows = max(1, rows)
                xml = f'<scrobbles accepted="{rows}" ignored="0">' + (
                    '<scrobble><ignoredMessage code="0"/></scrobble>' * rows) + "</scrobbles>"
            elif method == "track.updateNowPlaying":
                xml = '<nowplaying><ignoredMessage code="0"/></nowplaying>'
            else:
                xml = '<error code="9">' + escape("Invalid session") + "</error>"
                self.send(f'<lfm status="failed">{xml}</lfm>'.encode(), "application/xml")
                return
            self.send(f'<lfm status="ok">{xml}</lfm>'.encode(), "application/xml")

    class Server(http.server.ThreadingHTTPServer):
        def handle_error(self, request, client_address):
            pass

    with Server(("127.0.0.1", 0), Handler) as server:
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            yield {
                "MUZAITEN_SCROBBLE_PROXY": str(server.server_port),
                "MUZAITEN_SCROBBLE_CERT": str(certificate),
                "MUZAITEN_SCROBBLE_WITNESS": str(trace),
            }
        finally:
            server.shutdown()
            thread.join(timeout=3)
