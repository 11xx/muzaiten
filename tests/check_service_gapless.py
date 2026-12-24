"""Check the rendered boundary between two queue occurrences on a private desktop."""

from array import array
from concurrent.futures import ThreadPoolExecutor, as_completed
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from io import BytesIO
import json
import os
from pathlib import Path
import sqlite3
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import threading
import time
import wave

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_extension_switch_stall import EXT, ctl, desktop, stages, until


def wav(seconds, seed):
    output = BytesIO()
    with wave.open(output, "wb") as stream:
        stream.setparams((2, 2, 48000, 0, "NONE", ""))
        frames = array("I", ((frame * 65537 + seed) & 0xffffffff for frame in range(seconds * 48000)))
        if sys.byteorder != "little":
            frames.byteswap()
        stream.writeframes(frames.tobytes())
    return output.getvalue()


class Gateway(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        item = self.path.rsplit("/", 1)[-1]
        body = self.server.tracks[item]
        start = int(self.headers.get("Range", "bytes=0-")[6:].split("-")[0])
        partial = "Range" in self.headers
        self.send_response(206 if partial else 200)
        if partial:
            self.send_header("Content-Range", f"bytes {start}-{len(body)-1}/{len(body)}")
        self.send_header("Content-Length", str(len(body) - start))
        self.send_header("ETag", f'"{item}"')
        self.send_header("Content-Type", "audio/wav")
        self.end_headers()
        try:
            self.wfile.write(body[start:])
        except (BrokenPipeError, ConnectionResetError):
            pass


def verify_samples(root, tracks):
    chunks = []
    boundaries = set()
    size = 0
    for body in tracks.values():
        with wave.open(BytesIO(body)) as stream:
            chunks.append(stream.readframes(stream.getnframes()))
        size += len(chunks[-1])
        boundaries.add(size)
    expected = b"".join(chunks)
    captures = list(root.glob("sink-*.pcm"))
    match = next((p for p in captures if p.read_bytes() == expected), None)
    assert match, [(p.name, p.stat().st_size, p.read_bytes()[:8]) for p in captures]
    offset = 0
    previous_end = None
    gaps = []
    for line in match.with_suffix(".times").read_text().splitlines():
        start, end, size = map(int, line.split())
        if offset in boundaries:
            gaps.append(start - previous_end)
        offset += size
        previous_end = end
    assert offset == len(expected) and len(gaps) == len(chunks) - 1 and all(abs(gap) < 1000000 for gap in gaps), gaps
    return gaps


def session_events(state):
    return [json.loads(line)["data"] for line in (state / "events.jsonl").read_text().splitlines()]


def local_control(env, root, tracks):
    paths = []
    for name, data in tracks.items():
        path = root / (name + ".wav")
        path.write_bytes(data)
        paths.append(str(path))
    ctl(env, "enqueue", "--play", *paths)
    until(lambda: any(p.stat().st_size == sum(len(b) - 44 for b in tracks.values())
                      for p in root.glob("sink-*.pcm")), "complete local render", 20)
    print(f"Local boundary gap {verify_samples(root, tracks)[0]} ns")


def queue_fixture(env, root, tracks, port, mode):
    ctl(env, "extensions", "enable", EXT)
    ctl(env, "extensions", "connect", EXT)
    until(lambda: any(c.get("connected") for e in ctl(env, "extensions", "status", EXT)["extensions"]
                      for c in e["connections"]), "fixture connection")
    state = Path(env["MUZAITEN_STATE_ROOT"]) / "state/extensions" / EXT
    (state / "boundary.json").write_text(json.dumps(dict(port=port, short_lease=mode == "lease",
                                                          **{k: len(v) for k, v in tracks.items()})))
    for item in tracks:
        attempt = ctl(env, "play-extension", EXT, item)["correlation"]
        until(lambda: stages(env, attempt).get("first-audio-rendered", {}).get("ok"), "setup playback")
    if mode == "chain":
        ctl(env, "prev")
    if mode == "commit":
        db = next((root / "profile").rglob("extensions.sqlite"))
        with sqlite3.connect(db) as outbox:
            outbox.execute("""CREATE TRIGGER refuse_gapless BEFORE INSERT ON events
                WHEN json_extract(CAST(NEW.payload AS TEXT),'$.gapless_from') IS NOT NULL
                BEGIN SELECT RAISE(ABORT,'synthetic admission failure'); END""")
    ctl(env, "prev")
    return state


def chained_handoffs(env, root, tracks):
    until(lambda: any(p.stat().st_size == sum(len(b) - 44 for b in tracks.values())
                      for p in root.glob("sink-*.pcm")), "three complete tracks on one sink", 34)
    gaps = verify_samples(root, tracks)
    rows = [r for p in ctl(env, "playback-timing")["plays"] for r in p["rows"]
            if r["stage"] == "gapless-handoff"]
    assert [r["gap_ns"] for r in rows] == gaps, rows
    print(f"Chained service gaps {gaps} ns")


def claimed_handoff(env, root, state):
    until((root / "claimed").exists, "playbin claim before sink boundary", 15)
    events = session_events(state)
    admitted = next(e for e in reversed(events) if e.get("gapless_from"))
    appended = root / "following.wav"
    appended.write_bytes(wav(2, 3300))
    try:
        ctl(env, "enqueue", str(appended))
        # Leave time for a backend position poll while the successor is held.
        time.sleep(0.25)
        status = ctl(env, "status")
        assert status["portable"]["occurrence_id"] == admitted["occurrence_id"]
        assert status["playback"]["elapsed"] == 0, status["playback"]
        assert not any(r["stage"] == "gapless-handoff"
                       for p in ctl(env, "playback-timing")["plays"] for r in p["rows"])
    finally:
        (root / "release").touch()
    rows = until(lambda: next((p["rows"] for p in ctl(env, "playback-timing")["plays"]
                               if any(r["stage"] == "gapless-handoff" for r in p["rows"])), None),
                 "claimed successor render")
    assert not any(r["stage"] == "gapless-disarmed" for r in rows)
    assert next(r["gap_ns"] for r in rows if r["stage"] == "gapless-handoff") == 0


def interrupt_handoff(mode, env, root, state, tracks):
    def armed():
        plays = ctl(env, "playback-timing", "--last")["plays"]
        return plays[0]["correlation"] if plays and any(
            r["stage"] == "gapless-armed" for r in plays[0]["rows"]) else None
    arm = until(armed, "durable arm", 10)
    old = ctl(env, "status")["portable"]["occurrence_id"]
    outgoing = max(root.glob("sink-*.pcm"), key=lambda p: p.stat().st_size)
    if mode == "seek":
        ctl(env, "seek", "1")
    elif mode == "queue":
        local = root / "replacement.wav"
        local.write_bytes(wav(2, 3300))
        ctl(env, "enqueue", "--next", str(local))
    else:
        ctl(env, "next" if mode == "skip" else "stop")
    rows = stages(env, arm)
    assert rows["gapless-disarmed"]["reason"] == mode and "gapless-handoff" not in rows, rows
    def settled():
        events = session_events(state)
        abandoned = [e for e in events if e["kind"] == "started" and e.get("gapless_from")]
        return abandoned and any(e["session"] == abandoned[-1]["session"] and
            e["kind"] == "ended" and e["reason"] == "replaced" and
            e["audible_ms"] == e["position_ms"] == 0 for e in events)
    until(settled, "unplayed admission settlement")
    if mode in {"seek", "queue"}:
        assert ctl(env, "status")["portable"]["occurrence_id"] == old
    if mode == "skip":
        until(lambda: ctl(env, "status")["portable"]["occurrence_id"] != old and
              ctl(env, "status")["playback"]["state"] == "playing", "explicit successor")
    ctl(env, "stop")
    with wave.open(BytesIO(tracks["boundary-first"])) as stream:
        first = stream.readframes(stream.getnframes())
    heard = outgoing.read_bytes()
    # A seek can restart the outgoing stream at another frame offset.
    if mode == "seek":
        second = tracks["boundary-second"][44:44 + 4096]
        assert second not in heard
    else:
        assert first.startswith(heard) and heard


def check_boundary(mode, env, root, state, tracks):
    def successor():
        plays = ctl(env, "playback-timing")["plays"]
        return plays[-1] if len(plays) >= 4 and any(
            row["stage"] == "first-audio-rendered" and row["ok"] for row in plays[-1]["rows"]) else None
    play = until(successor, "natural successor render", 21)
    rows = {r["stage"]: r for r in play["rows"]}
    if mode == "commit":
        assert "backend-open" in rows and "gapless-armed" not in rows, rows
        history = ctl(env, "playback-timing")["plays"][3:]
        assert not any(r["stage"] == "gapless-armed" for p in history for r in p["rows"])
        assert any(r["stage"] == "durable-start-committed" and not r["ok"]
                   for p in history for r in p["rows"]), history
        return
    if mode == "lease":
        resolves = [json.loads(line) for line in (state / "resolves.jsonl").read_text().splitlines()]
        purposes = [r["purpose"] for r in resolves if r["item"] == "boundary-second"]
        assert "prepare-next" in purposes and purposes[-1] == "revalidate", purposes
    assert "gapless-disarmed" not in rows and "gapless-handoff" in rows, f"successor used a fresh open: {list(rows)}"
    gap = rows["gapless-handoff"]["gap_ns"]
    assert abs(gap) < 1000000, gap
    assert rows["durable-start-committed"]["ms"] <= rows["gapless-armed"]["ms"] <= rows["first-audio-rendered"]["ms"]
    until(lambda: any(p.stat().st_size == sum(len(b) - 44 for b in tracks.values())
                      for p in root.glob("sink-*.pcm")), "complete service render", 8)
    assert verify_samples(root, tracks) == [gap]
    def reported():
        events = session_events(state)
        starts = [e for e in events if e["kind"] == "started" and e.get("gapless_from")]
        if not starts:
            return False
        assert len(starts) == 1, starts
        handoff = starts[0]
        assert not any(e["kind"] == "seeked" and e["session"] in (handoff["session"], handoff["gapless_from"])
                       for e in events), events
        return all(any(e["kind"] == "ended" and e["reason"] == "natural" and e["session"] == session
                       for e in events) for session in (handoff["session"], handoff["gapless_from"]))
    until(reported, "natural ends for both joined sessions")
    print(f"Service boundary gap {gap} ns, {16 * 48000} stereo frames")


def build_boundary_sink(root):
    library = root / "boundary_sink.so"
    flags = subprocess.check_output(["pkg-config", "--cflags", "--libs", "gstreamer-base-1.0"], text=True).split()
    subprocess.run(["cc", "-shared", "-fPIC", str(Path(__file__).parent / "fixtures/boundary_sink.c"),
                    "-o", str(library), *flags, "-ldl"], check=True)
    return library


def run_mode(mode, library, wav_cache):
    with TemporaryDirectory(prefix=f"gapless-{mode}-") as temporary, ThreadingHTTPServer(("127.0.0.1", 0), Gateway) as server:
        root = Path(temporary)
        tracks = {"boundary-first": wav_cache[(12, 1100)], "boundary-second": wav_cache[(4, 2200)]}
        if mode == "chain":
            tracks["boundary-second"] = wav_cache[(12, 2200)]
            tracks["boundary-third"] = wav_cache[(4, 3300)]
        server.tracks = tracks
        threading.Thread(target=server.serve_forever, daemon=True).start()
        helper = root / "helper.py"
        shutil.copy2(Path(__file__).parent / "fixtures/extension_e1b_fixture.py", helper)
        helper.chmod(0o700)
        (root / "fixture.extension.json").write_text(json.dumps(dict(
            manifest_version=1, id=EXT, name="Boundary fixture", version="1.0",
            executable=str(helper), args=["--id", EXT], protocol_versions=[1],
            capabilities=["media.resolve", "playback.report", "connections", "lease"],
            streaming_capacity=dict(peak_live_leases=3, concurrent_reads=2,
                                    min_speculative_resolve_interval_ms=0, max_prefetch_depth=1))))
        run_dir = root / "run"
        run_dir.mkdir(mode=0o700)
        env = dict(os.environ, MUZAITEN_STATE_ROOT=str(root / "profile"),
                   XDG_RUNTIME_DIR=str(run_dir),
                   MUZAITEN_EXTENSIONS_PATH=str(root), MUZAITEN_AUDIO_SINK="fakesink",
                   MUZAITEN_PLAYBACK_TIMING="1", MUZAITEN_REFUSE_SECOND_INSTANCE="1")
        trace = root / "desktop.log"
        try:
            observer = dict(env, LD_PRELOAD=str(library), BOUNDARY_CAPTURE=str(root))
            if mode == "claimed":
                observer["BOUNDARY_HOLD_CLAIM"] = "1"
            with desktop(observer, trace):
                until(lambda: ctl(env, "runtime", "status", timeout=5, optional=True).get("startup_complete"),
                      "runtime_ready", 30)
                ctl(env, "volume", "100")
                if mode == "local":
                    local_control(env, root, tracks)
                else:
                    state = queue_fixture(env, root, tracks, server.server_port, mode)
                    if mode == "chain":
                        chained_handoffs(env, root, tracks)
                    elif mode == "claimed":
                        claimed_handoff(env, root, state)
                    elif mode in {"stop", "skip", "seek", "queue"}:
                        interrupt_handoff(mode, env, root, state, tracks)
                    else:
                        check_boundary(mode, env, root, state, tracks)
                ctl(env, "runtime", "stop", "--wait")
        except Exception:
            print(f"[{mode}] " + (trace.read_text()[-9000:] if trace.exists() else "Desktop trace unavailable"),
                  file=sys.stderr)
            raise
        finally:
            server.shutdown()


def main():
    modes = sys.argv[2:] if len(sys.argv) > 2 else ["boundary"]
    wav_cache = {
        (12, 1100): wav(12, 1100),
        (4, 2200): wav(4, 2200),
    }
    if "chain" in modes:
        wav_cache[(12, 2200)] = wav(12, 2200)
        wav_cache[(4, 3300)] = wav(4, 3300)
    with TemporaryDirectory(prefix="gapless-shared-") as shared:
        library = build_boundary_sink(Path(shared))
        if len(modes) == 1:
            run_mode(modes[0], library, wav_cache)
            return
        with ThreadPoolExecutor(max_workers=len(modes)) as pool:
            futures = {pool.submit(run_mode, mode, library, wav_cache): mode for mode in modes}
            errors = []
            for future in as_completed(futures):
                mode = futures[future]
                try:
                    future.result()
                except Exception as exc:
                    errors.append((mode, exc))
            if errors:
                for mode, exc in errors:
                    print(f"gapless mode {mode} failed: {exc!r}", file=sys.stderr)
                raise errors[0][1]


if __name__ == "__main__":
    main()
