"""Process-level witnesses for service track seeks, positioned restores, gapless tail handoff, boot play latency, and visible error codes."""

from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory
import threading
import time
from urllib.parse import urlsplit


if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("QT_QPA_PLATFORM")) != (
        "/tmp/home", "/tmp/profile", "offscreen"):
    sys.exit("Run inside tools/test-session.")

BUILD = Path(sys.argv[1]).resolve()
TESTS = Path(__file__).resolve().parent
EXT = "example.service-seek"

sys.path.insert(0, str(TESTS))
from check_umber_ipc import UnixJsonClient  # noqa: E402

sys.path.insert(0, str(TESTS / "bridge"))
_saved_argv = list(sys.argv)
sys.argv[1:] = [str(BUILD / "muzaiten"), str(BUILD / "muzaiten-qt-fixture"), str(TESTS / "musicdata/contract.tar.gz")]
from check_cutover import LegacyCutover  # noqa: E402
sys.argv = _saved_argv


def detach_stdin():
    try:
        devnull = os.open(os.devnull, os.O_RDONLY)
        try:
            os.dup2(devnull, 0)
        finally:
            os.close(devnull)
    except OSError:
        pass


def make_webm(seconds: int, variant: str) -> bytes:
    """Build synthetic WebM/Opus bytes offline via ffmpeg.

    variants:
      - cues-end: standard Matroska/WebM with trailing Cues (SeekHead points to EOF)
      - cues-front: Cues placed at start of file
      - no-cues: unindexed WebM without Cues element (muxed to non-seekable pipe)
    """
    cmd = [
        "ffmpeg", "-nostdin", "-y", "-v", "error",
        "-f", "lavfi", "-i", f"sine=frequency=440:duration={seconds}",
        "-c:a", "libopus", "-b:a", "96k",
    ]
    if variant == "no-cues":
        return subprocess.check_output(
            cmd + ["-f", "webm", "pipe:1"],
            stdin=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=30,
        )
    with TemporaryDirectory() as tmp:
        out = Path(tmp) / f"{variant}.webm"
        extra = ["-cues_to_front", "1", "-reserve_index_space", "65536"] if variant == "cues-front" else []
        subprocess.run(
            cmd + extra + ["-f", "webm", str(out)],
            check=True, stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=30,
        )
        return out.read_bytes()


def make_dash_m4a(seconds: int) -> bytes:
    """Build synthetic fragmented DASH MP4 (AAC-LC) matching real streaming service delivery."""
    with TemporaryDirectory() as tmp:
        out = Path(tmp) / "dash.m4a"
        subprocess.run(
            [
                "ffmpeg", "-nostdin", "-y", "-v", "error",
                "-f", "lavfi", "-i", f"anoisesrc=d={seconds}:c=pink:r=44100",
                "-c:a", "aac", "-b:a", "256k",
                "-movflags", "+dash+frag_keyframe+empty_moov",
                "-frag_duration", "5000000",
                "-f", "mp4", str(out),
            ],
            check=True, stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, timeout=60,
        )
        return out.read_bytes()


HELPER_CODE = r'''#!/usr/bin/env python3
import json
import os
from pathlib import Path
import sys
import time


def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()


class SeekHelper:
    def __init__(self, ext_id, config_path):
        self.ext_id = ext_id
        self.config_path = Path(config_path)
        self.state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
        self.state_dir.mkdir(parents=True, exist_ok=True)
        self.connection = None
        self.next_out = 1
        self.pending = {}
        self.next_lease = 1
        self.leases = {}

    def config(self):
        return json.loads(self.config_path.read_text(encoding="utf-8"))

    def scope(self):
        if self.connection:
            return {"connection": self.connection[0], "generation": self.connection[1]}
        return {}

    def send_req(self, method, params, cb):
        rid = self.next_out
        self.next_out += 1
        self.pending[rid] = cb
        emit({"type": "request", "id": rid, "method": method, "params": params, "deadline_ms": 4000})

    def open_connection(self):
        def finish(reply):
            if "result" in reply:
                res = reply["result"]
                self.connection = (res["connection"], res["generation"])
        self.send_req("connections.open", {"account": "acct-1", "name": "Seek Fixture"}, finish)

    def run(self):
        hello_line = sys.stdin.readline()
        if not hello_line:
            return
        hello = json.loads(hello_line)
        granted = sorted(set(hello.get("granted", [])))
        emit({
            "type": "hello",
            "protocol_version": 1,
            "extension": {"id": self.ext_id, "version": "1.0"},
            "capabilities": granted,
        })
        if "connections" in granted:
            self.open_connection()

        for raw in sys.stdin:
            raw = raw.strip()
            if not raw:
                continue
            self.handle(json.loads(raw))

    def handle(self, msg):
        t = msg.get("type")
        if t == "reply":
            cb = self.pending.pop(msg.get("id"), None)
            if cb:
                cb(msg)
            return
        if t == "event" and msg.get("name") == "playback.session":
            emit({"type": "ack", "seq": msg["seq"]})
            return
        if t != "request":
            return
        rid = msg["id"]
        method = msg.get("method", "")
        params = msg.get("params") or {}
        if method == "media.resolve":
            cfg = self.config()
            item = params.get("item", "")
            spec = cfg["items"][item]
            resolve_log = cfg.get("resolve_log")
            if resolve_log:
                with open(resolve_log, "a", encoding="utf-8") as fh:
                    fh.write(json.dumps({"item": item, "purpose": params.get("purpose", "")}) + "\n")
            now_ms = int(time.time() * 1000)
            exp = now_ms + 3600000
            fmt = spec.get("format") or {"codec": "opus", "sample_rate_hz": 48000, "channels": 2, "bitrate_kbps": 96}
            handle = {
                "url": f"http://127.0.0.1:{cfg['port']}/{item}",
                "delivery_kind": "loopback-gateway",
                "stream_mode": spec["stream_mode"],
                "expires_at_ms": exp,
                "format": fmt,
                "report_context": {"item": item},
            }
            if spec["stream_mode"] == "ranged":
                if spec.get("content_length"):
                    handle["content_length"] = spec["content_length"]
                if spec.get("etag"):
                    handle["etag"] = spec["etag"]
                elif spec.get("representation_id"):
                    handle["representation_id"] = spec["representation_id"]
            token = f"lease-{self.next_lease}"
            self.next_lease += 1
            self.leases[token] = exp
            res = {
                **self.scope(),
                "handle": handle,
                "rendition": {
                    "requested": (params.get("policy") or {}).get("rendition") or {},
                    "actual": fmt,
                },
                "metadata": {
                    "title": spec.get("title", item),
                    "artist": "Synthetic Artist",
                    "album": "Synthetic Album",
                    "duration_ms": spec.get("duration_ms", 0),
                },
                "lease": token,
                "source_attribution": "Seek Fixture",
            }
            if params.get("occurrence"):
                res["occurrence"] = params["occurrence"]
            emit({"type": "reply", "id": rid, "result": res})
            return
        if method == "lease.check":
            exp = max(self.leases.get(params.get("lease"), 0), int(time.time() * 1000) + 3600000)
            emit({"type": "reply", "id": rid, "result": {**self.scope(), "expires_at_ms": exp}})
            return
        if method == "lease.release":
            self.leases.pop(params.get("lease"), None)
            emit({"type": "reply", "id": rid, "result": {**self.scope(), "released": True}})
            return
        emit({"type": "reply", "id": rid, "error": {"code": "unknown_method"}})


if __name__ == "__main__":
    SeekHelper(sys.argv[1], sys.argv[2]).run()
'''


class Gateway(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def do_HEAD(self):
        self._serve(False)

    def do_GET(self):
        self._serve(True)

    def _serve(self, send_body: bool):
        item = urlsplit(self.path).path.lstrip("/")
        rng = self.headers.get("Range")
        with self.server.lock:
            self.server.requests.append((item, self.command, rng))
        spec = self.server.specs[item]
        kind = spec.get("fault")
        if kind == "http-500":
            self.send_response(500)
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return
        if kind == "redirect":
            self.send_response(302)
            self.send_header("Location", "http://127.0.0.1/redirected")
            self.send_header("Content-Length", "0")
            self.send_header("Connection", "close")
            self.end_headers()
            return

        body = spec["bytes"]
        total = len(body)
        if spec["stream_mode"] == "ranged" and rng and rng.startswith("bytes="):
            span = rng[6:].split(",")[0]
            start_s, end_s = span.split("-", 1)
            start = int(start_s) if start_s else 0
            end = int(end_s) if end_s else total - 1
            end = min(end, total - 1)
            chunk = body[start:end + 1]
            self.send_response(206)
            self.send_header("Accept-Ranges", "bytes")
            self.send_header("Content-Range", f"bytes {start}-{end}/{total}")
            self.send_header("Content-Length", str(len(chunk)))
            if spec.get("etag"):
                self.send_header("ETag", spec["etag"])
            if spec.get("representation_id"):
                self.send_header("X-Muzaiten-Representation-Id", spec["representation_id"])
            self.send_header("Content-Type", spec.get("content_type", "audio/webm"))
            self.send_header("Connection", "close")
            self.end_headers()
            if send_body:
                self._write_paced(chunk, spec.get("pace_bps", 0))
            return

        self.send_response(200)
        if spec["stream_mode"] == "ranged":
            self.send_header("Accept-Ranges", "bytes")
            if spec.get("etag"):
                self.send_header("ETag", spec["etag"])
            if spec.get("representation_id"):
                self.send_header("X-Muzaiten-Representation-Id", spec["representation_id"])
        else:
            # Mirror real sequential loopback gateways (which may advertise Accept-Ranges: bytes
            # or none while declaring stream_mode: sequential).
            self.send_header("Accept-Ranges", spec.get("accept_ranges", "bytes"))
        if spec.get("send_content_length", True):
            self.send_header("Content-Length", str(total))
        self.send_header("Content-Type", spec.get("content_type", "audio/webm"))
        self.send_header("Connection", "close")
        self.end_headers()
        if send_body:
            self._write_paced(body, spec.get("pace_bps", 0))

    def _write_paced(self, data: bytes, pace_bps: int):
        try:
            if pace_bps <= 0:
                self.wfile.write(data)
                self.wfile.flush()
                return
            chunk = 32768
            pos = 0
            while pos < len(data):
                end = min(len(data), pos + chunk)
                self.wfile.write(data[pos:end])
                self.wfile.flush()
                pos = end
                time.sleep(chunk / float(pace_bps))
        except (BrokenPipeError, ConnectionResetError, OSError):
            pass


def ctl(env, *args, timeout=8, allow_fail=False):
    res = subprocess.run(
        [str(BUILD / "muzaiten"), "--json", *args],
        env=env, stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=timeout,
    )
    if allow_fail:
        return res.returncode, (json.loads(res.stdout) if res.stdout.strip().startswith("{") else res.stdout), res.stderr
    assert res.returncode == 0, (args, res.returncode, res.stdout, res.stderr)
    return json.loads(res.stdout)


def until(predicate, label, timeout=15.0):
    deadline = time.monotonic() + timeout
    last = None
    while time.monotonic() < deadline:
        last = predicate()
        if last:
            return last
        time.sleep(0.05)
    raise AssertionError(f"Timed out waiting for {label} (last={last!r})")


def stages(env, correlation):
    plays = ctl(env, "playback-timing", "--correlation", correlation)["plays"]
    return {r["stage"]: r for p in plays for r in p["rows"] if r["process"] == "host"}


def play_rows(env, correlation):
    plays = ctl(env, "playback-timing", "--correlation", correlation)["plays"]
    return [r for p in plays for r in p["rows"] if r["process"] == "host"]


@contextmanager
def desktop(env, trace_path):
    with trace_path.open("w", encoding="utf-8") as log, subprocess.Popen(
        [str(BUILD / "muzaiten-qt-fixture")],
        env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=log,
    ) as proc:
        try:
            ctl(env, "startup", "--wait", "runtime_ready", "--timeout", "15000", timeout=20)
            yield proc
        finally:
            if proc.poll() is None:
                try:
                    ctl(env, "quit", "--wait", "--timeout", "10000", timeout=15, allow_fail=True)
                except Exception:
                    pass
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()


def enable_extension(env, state_dir: Path, cfg: dict):
    (state_dir / "config.json").write_text(json.dumps(cfg), encoding="utf-8")
    ctl(env, "extensions", "enable", EXT)
    ctl(env, "extensions", "connect", EXT)
    until(
        lambda: any(c.get("connected") for e in ctl(env, "extensions", "status", EXT)["extensions"]
                    for c in e.get("connections", [])),
        "extension connected",
    )


def verify_seek_sequence(env, gateway, item: str, label: str, sequential: bool, max_seek_s: float = 10.0):
    with gateway.lock:
        start_req = len(gateway.requests)
    attempt = ctl(env, "play-extension", EXT, item)["correlation"]
    ctl(env, "playback-timing", "--correlation", attempt, "--wait", "first-audio-rendered",
        "--timeout", "15000", timeout=20)
    until(lambda: ctl(env, "status")["playback"]["state"] == "playing"
          and ctl(env, "status")["playback"]["elapsed"] >= 0.3, f"{label} initial playback")

    for target in (30, 90, 15):
        t0 = time.monotonic()
        ctl(env, "seek", str(target))
        def reached():
            st = ctl(env, "status")["playback"]
            assert st["state"] != "error", f"{label} seek {target}s entered error: {st}"
            if st["state"] == "playing" and target - 1.5 <= st["elapsed"] <= target + 8.0:
                return st
            return None
        first = until(reached, f"{label} seek to {target}s", timeout=max_seek_s)
        seek_wall = time.monotonic() - t0
        assert seek_wall < max_seek_s, f"{label} seek to {target}s too slow ({seek_wall:.2f}s >= {max_seek_s:.1f}s)"
        start_elapsed = first["elapsed"]
        def advancing():
            st = ctl(env, "status")["playback"]
            assert st["state"] != "error", f"{label} after seek {target}s entered error: {st}"
            return st if st["state"] == "playing" and st["elapsed"] >= start_elapsed + 0.4 else None
        until(advancing, f"{label} advancing after seek {target}s", timeout=10.0)

    if sequential:
        with gateway.lock:
            reqs = [r for r in gateway.requests[start_req:] if r[0] == item]
        range_reqs = [r for r in reqs if r[2] is not None]
        assert not range_reqs, f"{label}: unexpected Range headers on sequential handle: {range_reqs}"


def verify_webm_spectrum(env):
    """After a service seek, the audible occurrence owns fresh frames of the 440 Hz fixture."""
    status = ctl(env, "status")
    owner = {"occurrence_id": status["track"]["occurrence_id"], "play_instance_id": status["play_instance_id"]}
    with UnixJsonClient(ctl(env, "runtime", "status")["runtime_socket"]) as runtime:
        def sample(after):
            reply = runtime.request({"command": "playback-spectrum", "args": owner})
            assert reply["ok"], reply
            if not reply["available"] or reply["sequence"] <= after:
                return None
            assert all(reply[key] == value for key, value in owner.items()), reply
            bands = reply["bands"]
            assert len(bands) == 32 and max(bands) > 0 and reply["level"] > 0, reply
            assert 11 <= bands.index(max(bands)) <= 13, reply
            return reply["sequence"]

        first = until(lambda: sample(0), "service spectrum after seek", timeout=3)
        until(lambda: sample(first), "advancing service spectrum", timeout=3)


def seed_chromaprint_rows(core_db: Path, count: int = 1000):
    assert core_db.is_file(), f"core.sqlite not found at {core_db}"
    blob = bytes([0x5A] * 4096)
    with sqlite3.connect(core_db) as conn:
        conn.execute("PRAGMA foreign_keys = OFF")
        base_rid = (conn.execute("SELECT COALESCE(MAX(rid), 1000) FROM identity").fetchone()[0]) + 100
        for i in range(count):
            f_rid = base_rid + i * 2
            e_rid = f_rid + 1
            conn.execute(
                "INSERT INTO identity(rid, public_id, required_kind) VALUES (?, ?, 'file')",
                (f_rid, f"file_000000000000000000000{i:05d}"),
            )
            conn.execute(
                "INSERT INTO identity(rid, public_id, required_kind) VALUES (?, ?, 'evidence')",
                (e_rid, f"evid_000000000000000000000{i:05d}"),
            )
            conn.execute(
                "INSERT INTO ops_chromaprint_index(file_rid, evidence_rid, algorithm, duration_ms, frames, fingerprint) "
                "VALUES (?, ?, 2, 180000, 1400, ?)",
                (f_rid, e_rid, blob),
            )
        conn.commit()


def main():
    detach_stdin()
    signal.alarm(240)

    webm_120_end = make_webm(120, "cues-end")
    webm_120_front = make_webm(120, "cues-front")
    webm_120_nocues = make_webm(120, "no-cues")
    webm_40_front = make_webm(40, "cues-front")
    webm_40_nocues = make_webm(40, "no-cues")
    webm_8_next = make_webm(8, "cues-front")
    dash_120 = make_dash_m4a(120)
    aac_fmt = {"codec": "aac", "sample_rate_hz": 44100, "channels": 2, "bitrate_kbps": 256}

    specs = {
        "seq-cues-end": {
            "stream_mode": "sequential", "bytes": webm_120_end,
            "content_length": len(webm_120_end), "duration_ms": 120000, "accept_ranges": "bytes",
        },
        "seq-cues-front": {
            "stream_mode": "sequential", "bytes": webm_120_front,
            "content_length": len(webm_120_front), "duration_ms": 120000, "accept_ranges": "none",
        },
        "seq-no-cues": {
            "stream_mode": "sequential", "bytes": webm_120_nocues,
            "content_length": len(webm_120_nocues), "duration_ms": 120000, "accept_ranges": "bytes",
        },
        "seq-paced": {
            "stream_mode": "sequential", "bytes": webm_120_end,
            "content_length": len(webm_120_end), "duration_ms": 120000, "pace_bps": 400000,
        },
        "ranged-webm": {
            "stream_mode": "ranged", "bytes": webm_120_front,
            "content_length": len(webm_120_front), "duration_ms": 120000,
            "representation_id": "rep-ranged-webm",
        },
        "dash-ranged": {
            "stream_mode": "ranged", "bytes": dash_120,
            "content_length": len(dash_120), "duration_ms": 120000,
            "etag": '"dash-ranged-v1"', "content_type": "audio/mp4", "format": aac_fmt,
            "title": "DASH Ranged",
        },
        "dash-seq": {
            "stream_mode": "sequential", "bytes": dash_120,
            "content_length": len(dash_120), "duration_ms": 120000,
            "accept_ranges": "bytes", "content_type": "audio/mp4", "format": aac_fmt,
            "title": "DASH Sequential",
        },
        "tail-ranged": {
            "stream_mode": "ranged", "bytes": webm_40_front,
            "content_length": len(webm_40_front), "duration_ms": 40000,
            "etag": '"tail-ranged-v1"',
        },
        "tail-nocues": {
            "stream_mode": "sequential", "bytes": webm_40_nocues,
            "duration_ms": 40000,
        },
        "next-track-ranged": {
            "stream_mode": "ranged", "bytes": webm_8_next,
            "content_length": len(webm_8_next), "duration_ms": 8000,
            "etag": '"next-track-ranged-v1"',
            "title": "Prepared Successor Ranged",
        },
        "next-track-nocues": {
            "stream_mode": "ranged", "bytes": webm_8_next,
            "content_length": len(webm_8_next), "duration_ms": 8000,
            "etag": '"next-track-nocues-v1"',
            "title": "Prepared Successor Unindexed",
        },
        "fail-500": {
            "stream_mode": "sequential", "fault": "http-500", "duration_ms": 60000,
        },
        "fail-redirect": {
            "stream_mode": "sequential", "fault": "redirect", "duration_ms": 60000,
        },
    }

    with TemporaryDirectory() as tmpdir, ThreadingHTTPServer(("127.0.0.1", 0), Gateway) as gateway:
        root = Path(tmpdir)
        gateway.specs = specs
        gateway.requests = []
        gateway.lock = threading.Lock()
        threading.Thread(target=gateway.serve_forever, daemon=True).start()

        helper = root / "helper.py"
        helper.write_text(HELPER_CODE, encoding="utf-8")
        helper.chmod(0o700)
        helper_cfg_path = root / "helper-config.json"
        resolve_log = root / "resolves.jsonl"
        helper_cfg_path.write_text(json.dumps({
            "port": gateway.server_port,
            "resolve_log": str(resolve_log),
            "items": {
                k: {fk: fv for fk, fv in v.items() if fk != "bytes"}
                for k, v in specs.items()
            },
        }), encoding="utf-8")
        (root / "fixture.extension.json").write_text(json.dumps({
            "manifest_version": 1,
            "id": EXT,
            "name": "Service Seek Fixture",
            "version": "1.0",
            "executable": str(helper),
            "args": [EXT, str(helper_cfg_path)],
            "protocol_versions": [1],
            "capabilities": ["media.resolve", "playback.report", "connections", "lease"],
            "streaming_capacity": {
                "peak_live_leases": 4, "concurrent_reads": 2,
                "min_speculative_resolve_interval_ms": 0, "max_prefetch_depth": 1,
            },
        }), encoding="utf-8")

        helper_cfg = json.loads(helper_cfg_path.read_text(encoding="utf-8"))

        def make_env(profile_name: str, fetcher: str):
            prof = root / profile_name
            state_dir = prof / "state" / "extensions" / EXT
            state_dir.mkdir(parents=True, exist_ok=True)
            env = dict(
                os.environ,
                MUZAITEN_STATE_ROOT=str(prof),
                MUZAITEN_EXTENSIONS_PATH=str(root),
                MUZAITEN_AUDIO_SINK="fakesink",
                MUZAITEN_STREAM_FETCHER=fetcher,
                MUZAITEN_PLAYBACK_TIMING="1",
                MUZAITEN_REFUSE_SECOND_INSTANCE="1",
            )
            return env, prof, state_dir

        # 1. Host fetcher: sequential (cues-end, cues-front, no-cues, paced), ranged, DASH MP4, tail +1, past-end, failures.
        env_host, prof_host, state_host = make_env("profile-host", "host")
        with desktop(env_host, root / "host.log"):
            enable_extension(env_host, state_host, helper_cfg)
            verify_seek_sequence(env_host, gateway, "seq-cues-end", "host/seq-cues-end", sequential=True)
            verify_webm_spectrum(env_host)
            verify_seek_sequence(env_host, gateway, "seq-cues-front", "host/seq-cues-front", sequential=True)
            verify_seek_sequence(env_host, gateway, "seq-no-cues", "host/seq-no-cues", sequential=True)
            verify_seek_sequence(env_host, gateway, "seq-paced", "host/seq-paced", sequential=True)
            verify_seek_sequence(env_host, gateway, "ranged-webm", "host/ranged-webm", sequential=False)
            verify_seek_sequence(env_host, gateway, "dash-seq", "host/dash-seq", sequential=True)
            print("PASS: host fetcher seeks (sequential cues-end/cues-front/no-cues/paced/dash-seq + ranged)")

            # Seek past end (30000s): single track stops cleanly without extra fetch; 2-track queue advances.
            with gateway.lock:
                req_before_past_end = len(gateway.requests)
            pe_corr = ctl(env_host, "play-extension", EXT, "seq-cues-front")["correlation"]
            ctl(env_host, "playback-timing", "--correlation", pe_corr, "--wait", "first-audio-rendered",
                "--timeout", "15000", timeout=20)
            until(lambda: ctl(env_host, "status")["playback"]["state"] == "playing"
                  and ctl(env_host, "status")["playback"]["elapsed"] >= 0.3, "past-end single playing")
            ctl(env_host, "seek", "30000")
            st_pe = until(
                lambda: (p if p["state"] == "stopped" else None)
                if (p := ctl(env_host, "status")["playback"])["state"] != "error"
                else (_ for _ in ()).throw(AssertionError(f"past-end single entered error: {p}")),
                "past-end single clean stop",
                timeout=6.0,
            )
            assert not st_pe.get("error_code"), st_pe
            with gateway.lock:
                pe_reqs = [r for r in gateway.requests[req_before_past_end:] if r[0] == "seq-cues-front"]
            assert len(pe_reqs) == 1, f"seek past end triggered extra fetches: {pe_reqs}"
            ctl(env_host, "play-extension", EXT, "dash-ranged")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "DASH Ranged"
                  and ctl(env_host, "status")["playback"]["state"] == "playing", "past-end queue track 1")
            ctl(env_host, "play-extension", EXT, "next-track-ranged")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "Prepared Successor Ranged"
                  and ctl(env_host, "status")["playback"]["state"] == "playing", "past-end queue track 2")
            ctl(env_host, "prev")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "DASH Ranged"
                  and ctl(env_host, "status")["playback"]["state"] == "playing", "past-end back to track 1")
            ctl(env_host, "seek", "30000")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "Prepared Successor Ranged"
                  and ctl(env_host, "status")["playback"]["state"] == "playing",
                  "past-end queue advance", timeout=10.0)
            print("PASS: seek past end stops cleanly on last track and advances on multi-track queue")

            # Tail seek with prepared +1 (indexed -> gapless handoff)
            a1 = ctl(env_host, "play-extension", EXT, "tail-ranged")["correlation"]
            ctl(env_host, "playback-timing", "--correlation", a1, "--wait", "first-audio-rendered",
                "--timeout", "15000", timeout=20)
            a2 = ctl(env_host, "play-extension", EXT, "next-track-ranged")["correlation"]
            ctl(env_host, "playback-timing", "--correlation", a2, "--wait", "first-audio-rendered",
                "--timeout", "15000", timeout=20)
            ctl(env_host, "prev")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "tail-ranged"
                  and ctl(env_host, "status")["playback"]["state"] == "playing", "tail-ranged playing")
            time.sleep(0.5)  # allow prepare-next opening to settle
            ctl(env_host, "seek", "35")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "Prepared Successor Ranged"
                  and ctl(env_host, "status")["playback"]["state"] == "playing",
                  "tail-ranged advance to Prepared Successor Ranged", timeout=15.0)
            plays = ctl(env_host, "playback-timing")["plays"]
            assert any(r["stage"] == "gapless-handoff" and r["ok"] for p in plays for r in p["rows"]), (
                f"Expected gapless-handoff after tail seek on indexed track, plays={plays}"
            )
            print("PASS: tail seek on indexed service track retains gapless handoff")

            # Tail seek with prepared +1 (unindexed no-cues -> clean EOS fallback to +1)
            b1 = ctl(env_host, "play-extension", EXT, "tail-nocues")["correlation"]
            ctl(env_host, "playback-timing", "--correlation", b1, "--wait", "first-audio-rendered",
                "--timeout", "15000", timeout=20)
            b2 = ctl(env_host, "play-extension", EXT, "next-track-nocues")["correlation"]
            ctl(env_host, "playback-timing", "--correlation", b2, "--wait", "first-audio-rendered",
                "--timeout", "15000", timeout=20)
            ctl(env_host, "prev")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "tail-nocues"
                  and ctl(env_host, "status")["playback"]["state"] == "playing", "tail-nocues playing")
            time.sleep(0.4)
            ctl(env_host, "seek", "36")
            until(lambda: ctl(env_host, "status")["track"]["title"] == "Prepared Successor Unindexed"
                  and ctl(env_host, "status")["playback"]["state"] == "playing",
                  "tail-nocues clean EOS fallback to Prepared Successor Unindexed", timeout=15.0)
            print("PASS: tail seek on unindexed service track falls back cleanly to +1")

            # Forced failure witnesses (HTTP 500 -> source_open_failed, redirect -> delivery_policy_violation)
            for fail_item, expected_code in (
                ("fail-500", "source_open_failed"),
                ("fail-redirect", "delivery_policy_violation"),
            ):
                fa = ctl(env_host, "play-extension", EXT, fail_item)["correlation"]
                st = until(
                    lambda: (s if s["playback"]["state"] == "error"
                             and s["playback"].get("error_code") == expected_code else None)
                    if (s := ctl(env_host, "status")) else None,
                    f"{fail_item} status error_code={expected_code}",
                    timeout=12.0,
                )
                assert st["playback"].get("error"), f"{fail_item}: missing playback.error: {st}"
                rows = play_rows(env_host, fa)
                assert any((not r["ok"]) and r.get("reason") == expected_code for r in rows), (
                    f"{fail_item}: expected reason={expected_code} in timing rows: {rows}"
                )
                ui = until(
                    lambda: (u if any(b.get("code") == expected_code for b in u.get("banners", [])) else None)
                    if (u := ctl(env_host, "ui", "state")) else None,
                    f"{fail_item} ui-state banner code={expected_code}",
                    timeout=8.0,
                )
                matching = [b for b in ui["banners"] if b.get("code") == expected_code]
                assert matching and matching[0].get("message"), f"{fail_item}: banner missing message: {matching}"
                print(f"PASS: forced failure {fail_item} surfaced code={expected_code} in timing, status, and ui-state")

        # 2. Boot restore at non-zero position (no-cues sequential WebM) + populated Core chromaprint first-Play latency.
        case = LegacyCutover()
        try:
            case.setUp()
            with sqlite3.connect(case.library) as db:
                db.execute("DELETE FROM app_settings WHERE key='lastfm.sessionKey'")
                db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline','true',1)")
            with sqlite3.connect(case.state / "state.sqlite") as db:
                db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/secret-backend','session-memory',1)")
            with sqlite3.connect(case.history) as db:
                db.execute("DELETE FROM listen_deliveries")
                db.execute("UPDATE listens SET owed_lastfm=0,owed_listenbrainz=0")
            case.prepare("seek")
            generation = case.cutover("confirm")["selected"]
            (case.state / f"recovery-{generation}.json").write_text('{"decision":"declined"}', encoding="utf-8")
            core_db = case.data / "generations" / generation / "core.sqlite"
            state_boot = case.state / "extensions" / EXT
            state_boot.mkdir(parents=True, exist_ok=True)
            env_boot = dict(
                case.selected(),
                MUZAITEN_EXTENSIONS_PATH=str(root),
                MUZAITEN_AUDIO_SINK="fakesink",
                MUZAITEN_STREAM_FETCHER="host",
                MUZAITEN_PLAYBACK_TIMING="1",
                MUZAITEN_REFUSE_SECOND_INSTANCE="1",
            )
            env_boot.pop("MUZAITEN_DEMO_SILENT_AUDIO", None)

            with desktop(env_boot, root / "boot1.log"):
                enable_extension(env_boot, state_boot, helper_cfg)
                att = ctl(env_boot, "play-extension", EXT, "seq-no-cues")["correlation"]
                rc, out, err = ctl(env_boot, "playback-timing", "--correlation", att,
                                   "--wait", "first-audio-rendered", "--timeout", "15000",
                                   timeout=20, allow_fail=True)
                if rc != 0:
                    raise AssertionError(
                        f"boot1 wait failed: rc={rc} out={out} err={err} "
                        f"status={ctl(env_boot, 'status', allow_fail=True)} "
                        f"timing={ctl(env_boot, 'playback-timing', allow_fail=True)} "
                        f"log={(root / 'boot1.log').read_text(encoding='utf-8', errors='replace')[-2000:]}"
                    )
                ctl(env_boot, "seek", "30")
                until(lambda: ctl(env_boot, "status")["playback"]["state"] == "playing"
                      and ctl(env_boot, "status")["playback"]["elapsed"] >= 30.5, "boot seed at 30.5s")
                saved_elapsed = ctl(env_boot, "status")["playback"]["elapsed"]
                ctl(env_boot, "quit", "--wait", "--timeout", "10000", timeout=15)

            seed_chromaprint_rows(core_db, count=1000)

            with desktop(env_boot, root / "boot2.log"):
                def restored_paused():
                    st = ctl(env_boot, "status")["playback"]
                    assert st["state"] != "error", f"boot restore entered error: {st}"
                    if st["state"] == "paused" and abs(st["elapsed"] - saved_elapsed) < 2.0:
                        return st
                    return None
                restored = until(restored_paused, "boot restore paused at saved position", timeout=15.0)
                ctl(env_boot, "play")
                plays = until(
                    lambda: [p for p in ctl(env_boot, "playback-timing")["plays"]
                             if any(r["stage"] == "first-audio-rendered" and r["ok"] for r in p["rows"])],
                    "first-audio-rendered after boot restore play",
                    timeout=15.0,
                )
                until(lambda: ctl(env_boot, "status")["playback"]["state"] == "playing"
                      and ctl(env_boot, "status")["playback"]["elapsed"] >= restored["elapsed"] + 0.5,
                      "playing from restored non-zero position", timeout=10.0)
                boot_rows = {r["stage"]: r for r in plays[-1]["rows"] if r["process"] == "host"}
                if "resume-request" in boot_rows and "first-audio-rendered" in boot_rows:
                    resume_delta = boot_rows["first-audio-rendered"]["ms"] - boot_rows["resume-request"]["ms"]
                    assert resume_delta < 1500, f"Slow boot-restore resume: {resume_delta}ms ({boot_rows})"
                # Also verify a fresh play on the populated Core profile keeps durable-start-committed -> backend-open fast.
                fresh = ctl(env_boot, "play-extension", EXT, "seq-cues-front")["correlation"]
                ctl(env_boot, "playback-timing", "--correlation", fresh, "--wait", "first-audio-rendered",
                    "--timeout", "15000", timeout=20)
                fresh_rows = stages(env_boot, fresh)
                commit_chain = (
                    "durable-start-committed",
                    "store-observation-done",
                    "track-presented",
                    "pipeline-ready",
                    "backend-open",
                )
                for st_name in commit_chain:
                    assert st_name in fresh_rows and fresh_rows[st_name]["ok"], (
                        f"Missing commit-to-open stage {st_name}: {list(fresh_rows)}"
                    )
                for a, b in zip(commit_chain, commit_chain[1:]):
                    assert fresh_rows[a]["ms"] <= fresh_rows[b]["ms"], (
                        f"Commit-to-open stage out of order ({a} > {b}): {fresh_rows[a]} vs {fresh_rows[b]}"
                    )
                gap_ms = fresh_rows["backend-open"]["ms"] - fresh_rows["durable-start-committed"]["ms"]
                assert gap_ms < 500, f"Slow durable-start-committed -> backend-open on populated Core: {gap_ms}ms"
                print(f"PASS: boot restore at {restored['elapsed']:.1f}s + Play, populated-Core open gap {gap_ms:.1f}ms")
        finally:
            case.doCleanups()

        # 2b. Fragmented DASH MP4 ranged backward seek past evicted 1 MiB sliding buffer (no re-resolve) + pause/play/seek.
        env_dash, prof_dash, state_dash = make_env("profile-dash-1mb", "host")
        env_dash["MUZAITEN_STREAM_BUFFER_MB"] = "1"
        resolve_before = len(resolve_log.read_text().splitlines()) if resolve_log.exists() else 0
        with desktop(env_dash, root / "dash1mb.log"):
            enable_extension(env_dash, state_dash, helper_cfg)
            verify_seek_sequence(env_dash, gateway, "dash-ranged", "host/dash-ranged-1mb", sequential=False, max_seek_s=8.0)
            ctl(env_dash, "pause")
            until(lambda: ctl(env_dash, "status")["playback"]["state"] == "paused", "dash paused")
            ctl(env_dash, "play")
            until(lambda: ctl(env_dash, "status")["playback"]["state"] == "playing", "dash resumed")
            t0 = time.monotonic()
            ctl(env_dash, "seek", "75")
            st75 = until(
                lambda: (p if p["state"] == "playing" and 73.5 <= p["elapsed"] <= 83.0 else None)
                if (p := ctl(env_dash, "status")["playback"])["state"] != "error"
                else (_ for _ in ()).throw(AssertionError(f"dash seek 75 after pause failed: {p}")),
                "dash seek 75 after pause",
                timeout=8.0,
            )
            assert time.monotonic() - t0 < 8.0
            until(lambda: ctl(env_dash, "status")["playback"]["elapsed"] >= st75["elapsed"] + 0.4,
                  "dash advancing after seek 75", timeout=8.0)
            dash_resolves = [
                json.loads(line) for line in resolve_log.read_text().splitlines()[resolve_before:]
                if json.loads(line)["item"] == "dash-ranged"
            ]
            assert len(dash_resolves) == 1, f"Ranged DASH MP4 backward seek re-resolved: {dash_resolves}"
            print("PASS: fragmented DASH MP4 ranged backward seek past evicted 1 MiB buffer + pause/play/seek")

        # 3. GStreamer fallback fetcher witness (MUZAITEN_STREAM_FETCHER=gstreamer).
        env_gst, prof_gst, state_gst = make_env("profile-gst", "gstreamer")
        with desktop(env_gst, root / "gst.log"):
            enable_extension(env_gst, state_gst, helper_cfg)
            verify_seek_sequence(env_gst, gateway, "seq-cues-end", "gstreamer/seq-cues-end", sequential=False)
            verify_webm_spectrum(env_gst)
            verify_seek_sequence(env_gst, gateway, "seq-no-cues", "gstreamer/seq-no-cues", sequential=False)
            verify_seek_sequence(env_gst, gateway, "dash-ranged", "gstreamer/dash-ranged", sequential=False)
            print("PASS: gstreamer fallback fetcher seeks (cues-end + no-cues + dash-ranged)")


if __name__ == "__main__":
    main()
