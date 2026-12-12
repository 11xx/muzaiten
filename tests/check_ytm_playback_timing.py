"""Run with tools/test-session BUILD python3 -IB SCRIPT BUILD HELPER MANIFEST.

A built YouTube Music helper plays a synthetic row through the desktop, cold
and then repeated, and every host stage must succeed in order. The helper runs
signed in with a synthetic account against a loopback upstream, so the check
needs no real account or network. A helper that refuses playback ends the
check with its state and error.
"""
from decimal import Decimal
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory
import threading
import time


class Upstream(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        self.rfile.read(int(self.headers.get("Content-Length", 0)))
        if self.path.startswith("/get_pot"):
            body = {"poToken": "fixture-po-token"}
        elif self.path.startswith("/youtubei/v1/player"):
            rendition = {
                "itag": 251, "url": f"http://127.0.0.1:{self.server.server_port}/audio?expire=2100000000",
                "mimeType": 'audio/webm; codecs="opus"', "bitrate": 128000, "audioSampleRate": "48000",
                "audioChannels": 1, "contentLength": str(len(self.server.media)), "approxDurationMs": "2000",
            }
            body = {"responseContext": {"mainAppWebResponseContext": {"loggedOut": False}},
                    "playabilityStatus": {"status": "OK"}, "streamingData": {"adaptiveFormats": [rendition]}}
        elif self.path.startswith("/youtubei/v1/next"):
            track = {"videoId": "timingvid01", "title": {"runs": [{"text": "Fixture song"}]},
                     "shortBylineText": {"runs": [{"text": "Fixture artist"}]}}
            queue = {"playlistId": "RDTMAK5uy_supermix", "title": "Mix",
                     "contents": [{"playlistPanelVideoRenderer": track}]}
            tab = {"tabRenderer": {"content": {"musicQueueRenderer": {"content": {"playlistPanelRenderer": queue}}}}}
            body = {"contents": {"singleColumnMusicWatchNextResultsRenderer": {
                "tabbedRenderer": {"watchNextTabbedResultsRenderer": {"tabs": [tab]}}}}}
        else:
            body = {}
        data = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_HEAD(self):
        self.send_audio()

    def do_GET(self):
        self.send_audio()

    def send_audio(self):
        media = self.server.media
        lo, hi = 0, len(media) - 1
        if header := self.headers.get("Range"):
            bounds = re.fullmatch(r"bytes=(\d+)-(\d*)", header)
            if not bounds or int(bounds[1]) >= len(media):
                self.send_error(416)
                return
            lo, hi = int(bounds[1]), min(int(bounds[2] or hi), hi)
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {lo}-{hi}/{len(media)}")
        else:
            self.send_response(200)
        self.send_header("Content-Length", str(hi - lo + 1))
        self.send_header("Content-Type", "audio/webm")
        self.end_headers()
        if self.command == "GET":
            self.wfile.write(media[lo:hi+1])


REFUSED = {"needs-sign-in", "needs-attention", "needs-update", "needs-approval", "refused", "crashed", "disabled"}
NEEDED = ("actions", "media.resolve")


def wait_for(check, name, refusal=lambda final=False: None):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        if check():
            return
        if reason := refusal():
            raise RuntimeError(f"Gave up waiting for {name}: {reason}")
        time.sleep(0.05)
    detail = refusal(final=True)
    raise RuntimeError(f"Timed out waiting for {name}" + (f": {detail}" if detail else ""))


def exercise(build, manifest, directory):
    ext_id = manifest["id"]
    (directory / "mock.extension.json").write_text(json.dumps(manifest))
    env = dict(os.environ, MUZAITEN_EXTENSIONS_PATH=str(directory), MUZAITEN_PLAYBACK_TIMING="1")

    def ctl(*args, optional=False):
        result = subprocess.run([build / "muzaiten", "--json", *args], env=env,
                                capture_output=True, text=True, timeout=6)
        if optional and result.returncode:
            return {}
        result.check_returncode()
        return json.loads(result.stdout)

    def extension():
        status = next(iter(ctl("extensions", "status", ext_id).get("extensions", [])), {})
        readiness = {row.get("capability"): row for row in status.get("readiness", [])}
        return status, {capability: readiness.get(capability, {}) for capability in NEEDED}

    def describe(status, readiness):
        blocked = [f"{capability} {row.get('state', 'unreported')}" + (f" ({row['reason']})" if row.get("reason") else "")
                   for capability, row in readiness.items() if row.get("state") != "ready"]
        return (f"extension state {status.get('state')}, last error {status.get('last_error') or 'none'}"
                + "".join(f", {item}" for item in blocked))

    def connection_refused(final=False):
        status, readiness = extension()
        settled = status.get("state") in REFUSED or any(
            row.get("state") in ("needs-sign-in", "unavailable") for row in readiness.values())
        return describe(status, readiness) if final or settled else None

    def playback_refused(final=False):
        failed = [row[4] for row in (line.split() for line in trace.read_text().splitlines()
                                     if line.startswith("playback ")) if row[2] == "host" and row[5] != "1"]
        if final or failed:
            return f"failed host stages {failed or 'none'}; {describe(*extension())}"
        return None

    trace = directory / "capture"
    with trace.open("w") as stderr, subprocess.Popen([build / "muzaiten", "gui", "--ui", "qt"], env=env,
            stderr=stderr, stdout=subprocess.DEVNULL) as host:
        try:
            wait_for(lambda: ctl("status", optional=True), "IPC")
            ctl("extensions", "enable", ext_id, "--grant", "secrets")
            ctl("extensions", "connect", ext_id)
            def signed_in():
                status, readiness = extension()
                return status.get("state") == "ready" and all(
                    row.get("state") == "ready" for row in readiness.values()) and any(
                    conn.get("connected") for conn in status.get("connections", []))
            wait_for(signed_in, "the signed-in connection", connection_refused)
            ctl("extensions", "invoke", ext_id, "supermix")
            wait_for(lambda: ctl("queue").get("tracks"), "the mock queue row", connection_refused)
            ctl("jump", "0")
            wait_for(lambda: " first-audio-rendered 1" in trace.read_text(), "the cold render", playback_refused)
            subprocess.run(["gdbus", "call", "--session", "--dest", "org.mpris.MediaPlayer2.muzaiten",
                            "--object-path", "/org/mpris/MediaPlayer2",
                            "--method", "org.mpris.MediaPlayer2.Player.Previous"],
                           check=True, capture_output=True, timeout=6)
            wait_for(lambda: trace.read_text().count(" first-audio-rendered 1") == 2, "the repeat render",
                     playback_refused)
        finally:
            host.terminate()
            try:
                host.wait(5)
            except subprocess.TimeoutExpired:
                host.kill()

    records = [line for line in trace.read_text().splitlines() if line.startswith("playback ")]
    # A slow retirement of the previous pipeline and continuation progress are reported between start stages.
    host_rows = [row for row in (line.split() for line in records)
                 if row[2] == "host" and row[4] not in ("previous-source-retired", "network-continuation-progress")]
    starts = [i for i, row in enumerate(host_rows) if row[4] == "play-request"]
    assert len(starts) == 2, records
    stages = ["play-request", "resolve-link", "resolve-dispatch", "resolve-reply", "lease-link",
              "handle-accepted", "durable-start-submitted", "durable-start-committed",
              "store-observation-done", "track-presented", "pipeline-ready", "backend-open",
              "source-headers", "source-first-buffer", "preroll", "first-audio-rendered"]
    fetcher = ("fetcher-open", "fetcher-first-byte", "fetcher-low-watermark")
    for start, end in zip(starts, [starts[1], len(host_rows)]):
        rows = sorted(host_rows[start:end], key=lambda row: Decimal(row[1]))
        order = [row[4] for row in rows]
        assert all(row[5] == "1" for row in rows), rows
        assert [stage for stage in order if stage not in fetcher] == stages, rows
        assert set(fetcher) <= set(order), rows
        assert order.index("fetcher-open") < order.index("source-headers") < order.index("fetcher-first-byte"), rows
    print("\n".join(records))


def main():
    build, helper, template = (Path(arg).resolve() for arg in sys.argv[1:])
    if os.environ.get("MUZAITEN_STATE_ROOT") != "/tmp/profile" or os.environ.get("HOME") != "/tmp/home":
        sys.exit("Run this fixture inside tools/test-session.")
    with TemporaryDirectory() as directory, ThreadingHTTPServer(("127.0.0.1", 0), Upstream) as upstream:
        upstream.media = subprocess.check_output(["ffmpeg", "-v", "error", "-f", "lavfi", "-i",
            "sine=frequency=440", "-t", "2", "-c:a", "libopus", "-f", "webm", "pipe:1"])
        threading.Thread(target=upstream.serve_forever, daemon=True).start()
        try:
            manifest = json.loads(template.read_text())
            assert 1 in manifest["protocol_versions"]
            assert {"stream-transport", "services"} <= set(manifest["requires_features"])
            assert {"streaming-capacity", "prefetch"} <= set(manifest["optional_features"])
            assert "secrets" in manifest["optional_capabilities"] and "session" in manifest["secret_slots"]
            launcher = Path(__file__).resolve().parent / "fixtures/ytm_session_launcher.py"
            manifest.update(executable=str(launcher), args=[f"http://127.0.0.1:{upstream.server_port}", str(helper)])
            exercise(build, manifest, Path(directory))
        finally:
            upstream.shutdown()


if __name__ == "__main__":
    main()
