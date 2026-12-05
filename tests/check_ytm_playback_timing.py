"""Run with tools/test-session BUILD python3 -IB SCRIPT BUILD HELPER MANIFEST."""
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
        if self.path.startswith("/youtubei/v1/player"):
            rendition = {
                "itag": 251, "url": f"http://127.0.0.1:{self.server.server_port}/audio?expire=2100000000",
                "mimeType": 'audio/webm; codecs="opus"', "bitrate": 128000, "audioSampleRate": "48000",
                "audioChannels": 1, "contentLength": str(len(self.server.media)), "approxDurationMs": "2000",
            }
            body = {"playabilityStatus": {"status": "OK"}, "streamingData": {"adaptiveFormats": [rendition]}}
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


def wait_for(check, name):
    deadline = time.monotonic() + 12
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(0.05)
    raise RuntimeError(f"Timed out waiting for {name}")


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

    trace = directory / "capture"
    with trace.open("w") as stderr, subprocess.Popen([build / "muzaiten", "gui"], env=env,
            stderr=stderr, stdout=subprocess.DEVNULL) as host:
        try:
            wait_for(lambda: ctl("status", optional=True), "IPC")
            ctl("extensions", "enable", ext_id)
            ctl("extensions", "connect", ext_id)
            def connected():
                status = ctl("extensions", "status", ext_id)
                return any(conn.get("connected") for ext in status.get("extensions", [])
                           for conn in ext.get("connections", []))
            wait_for(connected, "the mock connection")
            ctl("extensions", "invoke", ext_id, "supermix")
            wait_for(lambda: ctl("queue").get("tracks"), "the mock queue row")
            ctl("jump", "0")
            wait_for(lambda: " first-audio-rendered 1" in trace.read_text(), "the cold render")
            subprocess.run(["gdbus", "call", "--session", "--dest", "org.mpris.MediaPlayer2.muzaiten",
                            "--object-path", "/org/mpris/MediaPlayer2",
                            "--method", "org.mpris.MediaPlayer2.Player.Previous"],
                           check=True, capture_output=True, timeout=6)
            wait_for(lambda: trace.read_text().count(" first-audio-rendered 1") == 2, "the repeat render")
        finally:
            host.terminate()
            try:
                host.wait(5)
            except subprocess.TimeoutExpired:
                host.kill()

    records = [line for line in trace.read_text().splitlines() if line.startswith("playback ")]
    host_rows = [line.split() for line in records if line.split()[2] == "host"]
    starts = [i for i, row in enumerate(host_rows) if row[4] == "play-request"]
    assert len(starts) == 2, records
    stages = ["play-request", "resolve-link", "resolve-dispatch", "resolve-reply", "lease-link",
              "handle-accepted", "durable-start-submitted", "durable-start-committed", "backend-open",
              "source-headers", "source-first-buffer", "preroll", "first-audio-rendered"]
    for start, end in zip(starts, [starts[1], len(host_rows)]):
        rows = host_rows[start:end]
        assert [row[4] for row in rows] == stages and all(row[5] == "1" for row in rows), rows
        assert all(Decimal(a[1]) <= Decimal(b[1]) for a, b in zip(rows, rows[1:])), rows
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
            manifest.update(executable=str(helper), args=["--base-url", f"http://127.0.0.1:{upstream.server_port}", "--no-pace"])
            exercise(build, manifest, Path(directory))
        finally:
            upstream.shutdown()


if __name__ == "__main__":
    main()
