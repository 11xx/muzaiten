"""Multi-process IPC witness for Muzaiten P4 Stage 4 (I1, I8, I10, I12, I13, I14, I15).

Launches an isolated real Muzaiten desktop/runtime instance in a private
temporary state directory (never touching ~/.local/share/muzaiten), connects
multiple OS client processes over Unix domain sockets, and verifies:
  - Real SIGSTOP/SIGCONT backpressure on a subscribed client process keeps
    server outbound buffers and RSS strictly bounded while healthy client IPC
    and real playback remain fast and unblocked (I15).
  - Reconnect undo isolation across persistent client instances & agent actors,
    command_id dedup replay & payload-mismatch refusal (I8, I12).
  - Semantic and diagnostic tier enforcement, non-escalation, and privileged
    prompt refusal over real IPC sockets (I13, I14).
  - Zero canary secret leakage across real runtime & desktop control replies
    (status, diagnostics, traces, errors) (I14).
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import time
import wave


class UnixJsonClient:
    """Line-delimited JSON client over an AF_UNIX stream socket."""

    def __init__(self, path: str, timeout: float = 5.0) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(path)
        self.buf = b""
        self.events: list[dict] = []
        self.raw_lines: list[bytes] = []

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self) -> "UnixJsonClient":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def send(self, payload: dict) -> None:
        line = (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")
        self.sock.sendall(line)

    def _read_line(self, timeout: float | None = None) -> bytes:
        prev_timeout = self.sock.gettimeout()
        if timeout is not None:
            self.sock.settimeout(timeout)
        try:
            while b"\n" not in self.buf:
                chunk = self.sock.recv(65536)
                if not chunk:
                    raise EOFError("IPC server closed connection")
                self.buf += chunk
            nl = self.buf.index(b"\n")
            line = self.buf[:nl]
            self.buf = self.buf[nl + 1:]
            self.raw_lines.append(line)
            return line
        finally:
            if timeout is not None:
                self.sock.settimeout(prev_timeout)

    def request(self, payload: dict, timeout: float = 5.0) -> dict:
        self.send(payload)
        deadline = time.monotonic() + timeout
        while True:
            remaining = max(0.05, deadline - time.monotonic())
            line = self._read_line(timeout=remaining)
            msg = json.loads(line.decode("utf-8"))
            if "ok" in msg:
                return msg
            self.events.append(msg)

    def drain_nonblocking(self) -> list[dict]:
        drained: list[dict] = list(self.events)
        self.events.clear()
        prev = self.sock.gettimeout()
        self.sock.settimeout(0.05)
        try:
            while True:
                try:
                    chunk = self.sock.recv(65536)
                except (TimeoutError, BlockingIOError):
                    break
                if not chunk:
                    break
                self.buf += chunk
        finally:
            self.sock.settimeout(prev)
        while b"\n" in self.buf:
            nl = self.buf.index(b"\n")
            line = self.buf[:nl].strip()
            self.buf = self.buf[nl + 1:]
            if line:
                self.raw_lines.append(line)
                drained.append(json.loads(line.decode("utf-8")))
        return drained

    def wait_event(self, predicate, timeout: float = 5.0) -> dict:
        for i, ev in enumerate(self.events):
            if predicate(ev):
                return self.events.pop(i)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            remaining = max(0.05, deadline - time.monotonic())
            line = self._read_line(timeout=remaining)
            msg = json.loads(line.decode("utf-8"))
            if predicate(msg):
                return msg
            self.events.append(msg)
        raise TimeoutError("Timed out waiting for matching IPC event")


def read_rss_kib(pid: int) -> int:
    status_path = Path(f"/proc/{pid}/status")
    for line in status_path.read_text(encoding="utf-8").splitlines():
        if line.startswith("VmRSS:"):
            return int(line.split()[1])
    return 0


def read_proc_state(pid: int) -> str:
    stat = Path(f"/proc/{pid}/stat").read_text(encoding="utf-8")
    after_comm = stat[stat.rindex(")") + 2:]
    return after_comm.split()[0]


def make_silent_wav(path: Path, duration_sec: float = 8.0, rate: int = 44100) -> None:
    frames = int(duration_sec * rate)
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(rate)
        wf.writeframes(b"\x00\x00" * frames)


def run_slow_subscriber_child(sock_path: str, recover_flag: str) -> int:
    """Child OS process that subscribes, signals READY, gets SIGSTOP'd by parent,
    and after SIGCONT drains its socket and verifies clean rebase/sync recovery."""
    with UnixJsonClient(sock_path, timeout=10.0) as client:
        hello = client.request({
            "command": "hello",
            "args": {"client_id": "sigstop-sub", "tier": "semantic"},
        })
        assert hello.get("ok"), hello
        sub = client.request({
            "command": "subscribe",
            "args": {"domains": ["queue", "playback", "milestones"]},
        })
        assert sub.get("ok"), sub
        ack_rev = int(sub["acknowledged_revision"])

        # Notify parent we are subscribed and ready to receive SIGSTOP.
        sys.stdout.write(f"READY {ack_rev}\n")
        sys.stdout.flush()

        # Wait until parent writes the recover flag file (after SIGSTOP -> flood -> SIGCONT).
        flag_path = Path(recover_flag)
        deadline = time.monotonic() + 25.0
        while not flag_path.exists():
            if time.monotonic() > deadline:
                sys.stderr.write("slow child timed out waiting for recover flag\n")
                return 2
            time.sleep(0.02)

        # Drain queued bytes after SIGCONT, verify `ack` reports rebase_required=True, then `sync`!
        drained = client.drain_nonblocking()
        ack = client.request({"command": "ack", "args": {"revision": ack_rev}})
        assert ack.get("ok"), ack
        assert ack.get("rebase_required") is True, (ack, len(drained))
        assert int(ack.get("dropped_deltas", 0)) > 0, ack

        synced = client.request({"command": "sync"})
        assert synced.get("ok"), synced
        assert synced.get("rebased") is True, synced
        assert synced.get("rebase_required") is False, synced

        sys.stdout.write(f"REBASED {synced['effect_watermark']}\n")
        sys.stdout.flush()

        # Verify live delta flow resumes cleanly after sync.
        ev = client.wait_event(lambda m: m.get("type") == "delta", timeout=5.0)
        assert int(ev.get("revision", 0)) > int(synced["effect_watermark"]), ev
        sys.stdout.write("RESUMED_OK\n")
        sys.stdout.flush()
    return 0


def wait_for_socket(path: Path, host_proc: subprocess.Popen, timeout: float = 15.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if host_proc.poll() is not None:
            raise RuntimeError(f"muzaiten-qt-fixture exited prematurely with code {host_proc.returncode}")
        if path.exists():
            try:
                with UnixJsonClient(str(path), timeout=2.0) as probe:
                    rep = probe.request({"command": "status"}, timeout=2.0)
                    if rep.get("ok"):
                        return
            except OSError:
                pass
        time.sleep(0.05)
    raise TimeoutError(f"Timed out waiting for runtime IPC socket at {path}")


def run_slow_reply_flood_child(sock_path: str, count: int) -> int:
    """Child OS process that pipelines large `queue` requests and immediately
    SIGSTOPs itself without reading replies, saturating kernel + userspace
    outbound buffers to trigger bounded slow-client eviction."""
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(5.0)
    sock.connect(sock_path)
    hello = (json.dumps({"command": "hello", "args": {"client_id": "sigstop-flood", "tier": "semantic"}}) + "\n").encode("utf-8")
    sock.sendall(hello)
    # Read the single hello reply so the connection identity is registered.
    buf = b""
    while b"\n" not in buf:
        chunk = sock.recv(4096)
        if not chunk:
            return 2
        buf += chunk
    # Pipeline enough large `queue` requests in one write to exceed max_outbound_bytes + kernel buffer.
    burst = (json.dumps({"command": "queue"}) + "\n").encode("utf-8") * max(140, count)
    sock.sendall(burst)
    sys.stdout.write("FLOOD_SENT\n")
    sys.stdout.flush()
    os.kill(os.getpid(), signal.SIGSTOP)
    # Once parent SIGCONTs us after verifying eviction, exit cleanly.
    sock.close()
    return 0


def main() -> int:
    if len(sys.argv) >= 2 and sys.argv[1] == "--slow-subscriber":
        return run_slow_subscriber_child(sys.argv[2], sys.argv[3])
    if len(sys.argv) >= 2 and sys.argv[1] == "--slow-reply-flood":
        flood_count = int(sys.argv[3]) if len(sys.argv) >= 4 else 140
        return run_slow_reply_flood_child(sys.argv[2], flood_count)

    if len(sys.argv) < 2:
        sys.exit("Usage: check_ipc_multiclient.py <build-dir>")
    build = Path(sys.argv[1]).resolve()
    desktop_bin = build / "muzaiten-qt-fixture"
    if not desktop_bin.is_file():
        sys.exit(f"Missing binary: {desktop_bin}")

    with tempfile.TemporaryDirectory(prefix="muzaiten-p4-ipc-") as tmp:
        root = Path(tmp).resolve()
        home_dir = root / "home"
        runtime_dir = root / "run"
        state_root = root / "profile"
        music_dir = root / "music"
        for d in (home_dir, runtime_dir, state_root, music_dir):
            d.mkdir(parents=True, exist_ok=True)
        runtime_dir.chmod(0o700)

        # Ensure we NEVER point anywhere near the user's real ~/.local/share/muzaiten.
        assert ".local/share/muzaiten" not in str(state_root)

        wav_a = music_dir / "track_a.wav"
        wav_b = music_dir / "track_b.wav"
        wav_c = music_dir / "track_c.wav"
        for wav in (wav_a, wav_b, wav_c):
            make_silent_wav(wav, duration_sec=8.0)

        # Derive exact socket paths matching IpcSocket::serverPath and controlPath.
        state_dir_bytes = str(state_root / "state").encode("utf-8")
        runtime_sock = runtime_dir / f"muzaiten-{hashlib.sha1(state_dir_bytes).hexdigest()[:8]}.sock"
        control_sock = runtime_dir / f"mzt-ctl-{hashlib.sha256(state_dir_bytes).hexdigest()[:24]}"

        canary_oauth = "ya29.CANARY_PROC_OAUTH_MZT_P4_101"
        canary_bearer = "CANARY_PROC_BEARER_MZT_P4_202"
        canary_cookie = "CANARY_PROC_SAPISID_MZT_P4_303"
        canary_apikey = "CANARY_PROC_APIKEY_MZT_P4_404"
        canary_secret = "CANARY_PROC_SHARED_SECRET_MZT_P4_505"
        canaries = [canary_oauth, canary_bearer, canary_cookie, canary_apikey, canary_secret]

        env = {k: v for k, v in os.environ.items()
               if not k.startswith(("MUZAITEN_", "XDG_")) and k != "HOME"}
        env.update({
            "HOME": str(home_dir),
            "XDG_RUNTIME_DIR": str(runtime_dir),
            "XDG_DATA_HOME": str(root / "xdg-data"),
            "XDG_STATE_HOME": str(root / "xdg-state"),
            "XDG_CACHE_HOME": str(root / "xdg-cache"),
            "XDG_CONFIG_HOME": str(root / "xdg-config"),
            "MUZAITEN_STATE_ROOT": str(state_root),
            "QT_QPA_PLATFORM": "offscreen",
            "MUZAITEN_DEMO_SILENT_AUDIO": "1",
            "MUZAITEN_AUDIO_SINK": "fakesink",
            "MUZAITEN_REFUSE_SECOND_INSTANCE": "1",
            "LASTFM_SHARED_SECRET": canary_secret,
        })

        # Launch inside a private D-Bus session if not already under tools/test-session.
        in_test_session = (os.getenv("HOME") == "/tmp/home" and os.getenv("MUZAITEN_STATE_ROOT") == "/tmp/profile")
        cmd = [str(desktop_bin), "--no-tray"]
        if not in_test_session and shutil.which("dbus-run-session"):
            cmd = ["dbus-run-session", "--", *cmd]

        log_path = root / "desktop.log"
        with log_path.open("wb") as log_file:
            host = subprocess.Popen(cmd, env=env, stdout=log_file, stderr=log_file)
            slow_proc: subprocess.Popen | None = None
            flood_proc: subprocess.Popen | None = None
            try:
                wait_for_socket(runtime_sock, host, timeout=15.0)
                # Resolve the actual muzaiten-qt-fixture PID via control socket.
                with UnixJsonClient(str(control_sock), timeout=5.0) as ctl:
                    inst = ctl.request({"command": "instance"})
                    assert inst.get("ok"), inst
                    server_pid = int(inst["pid"])

                # 1. Start real playback of track_a.wav so playback stays active and advances during SIGSTOP floods.
                with UnixJsonClient(str(runtime_sock), timeout=5.0) as healthy, \
                     UnixJsonClient(str(runtime_sock), timeout=5.0) as diag:
                    assert healthy.request({
                        "command": "hello",
                        "args": {"client_id": "healthy-main", "tier": "interactive"},
                    })["ok"]
                    assert healthy.request({
                        "command": "subscribe",
                        "args": {"domains": ["queue", "playback"]},
                    })["ok"]
                    assert diag.request({
                        "command": "hello",
                        "args": {"client_id": "diag-observer", "tier": "diagnostic"},
                    })["ok"]

                    play_rep = healthy.request({
                        "command": "play-file",
                        "args": {"path": str(wav_a)},
                    })
                    assert play_rep.get("ok"), play_rep

                    # Wait until playback reaches active "playing" state (clocked silent output).
                    play_deadline = time.monotonic() + 5.0
                    elapsed_before = 0.0
                    playing_confirmed = False
                    while time.monotonic() < play_deadline:
                        st = healthy.request({"command": "status"})
                        pb = st.get("playback", {})
                        if pb.get("state") == "playing":
                            playing_confirmed = True
                            elapsed_before = float(pb.get("elapsed", 0.0))
                            break
                        time.sleep(0.05)
                    assert playing_confirmed, f"Playback did not enter playing state: {st}"

                    # Populate queue with 120 rows so each `queue` reply is ~25+ KiB for the outbound-byte witness.
                    bulk_tracks = [
                        {"path": str(wav_b), "title": f"BulkTrack-{k:03d}", "artist": "LoadArtist", "duration_ms": 8000}
                        for k in range(120)
                    ]
                    assert healthy.request({
                        "command": "queue-append",
                        "args": {"tracks": bulk_tracks},
                    })["ok"]

                    rss_before_kib = read_rss_kib(server_pid)

                    # 2a. Spawn real OS slow subscriber child process and send SIGSTOP!
                    recover_flag = root / "recover.flag"
                    slow_proc = subprocess.Popen(
                        [sys.executable, "-IB", str(Path(__file__).resolve()),
                         "--slow-subscriber", str(runtime_sock), str(recover_flag)],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                    )
                    ready_line = slow_proc.stdout.readline().strip()
                    assert ready_line.startswith("READY "), (ready_line, slow_proc.poll())

                    # Send real POSIX SIGSTOP to freeze the subscriber process!
                    os.kill(slow_proc.pid, signal.SIGSTOP)
                    stop_deadline = time.monotonic() + 3.0
                    while time.monotonic() < stop_deadline:
                        if read_proc_state(slow_proc.pid) == "T":
                            break
                        time.sleep(0.01)
                    assert read_proc_state(slow_proc.pid) == "T", "slow subscriber did not enter stopped (T) state"

                    # Query server IPC limits so the SIGSTOP floods adapt to configured bounds.
                    pre_diag = diag.request({"command": "diagnostic-status"})
                    assert pre_diag.get("ok"), pre_diag
                    pre_limits = pre_diag["ipc"]["limits"]
                    limit_outbound = int(pre_limits["max_outbound_bytes"])
                    limit_backlog = int(pre_limits["max_delta_backlog"])
                    # Each `queue` reply in this 250-track fixture is ~45 KiB; send > 1.5x limit_outbound.
                    flood_requests = max(140, (limit_outbound // 30000) + 64)
                    delta_flood_count = max(220, limit_backlog + 32)

                    # 2b. Spawn second real OS child that pipelines large `queue` replies
                    # and immediately SIGSTOPs itself to saturate the kernel AF_UNIX buffer + server cap!
                    flood_proc = subprocess.Popen(
                        [sys.executable, "-IB", str(Path(__file__).resolve()),
                         "--slow-reply-flood", str(runtime_sock), str(flood_requests)],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                    )
                    flood_ready = flood_proc.stdout.readline().strip()
                    assert flood_ready == "FLOOD_SENT", (flood_ready, flood_proc.poll())
                    stop_deadline = time.monotonic() + 3.0
                    while time.monotonic() < stop_deadline:
                        if read_proc_state(flood_proc.pid) == "T":
                            break
                        time.sleep(0.01)
                    assert read_proc_state(flood_proc.pid) == "T", "slow reply flooder did not enter stopped (T) state"

                    # 3. Flood state updates past the server's per-client offering bound while
                    # measuring healthy client RTT and checking playback continues advancing!
                    healthy_rtts_ms: list[float] = []
                    for i in range(delta_flood_count):
                        t0 = time.perf_counter()
                        vol_rep = healthy.request({
                            "command": "volume",
                            "args": {"percent": 30 + (i % 60)},
                        })
                        elapsed_ms = (time.perf_counter() - t0) * 1000.0
                        assert vol_rep.get("ok"), vol_rep
                        healthy_rtts_ms.append(elapsed_ms)
                        wm = int(vol_rep["effect_watermark"])
                        if i % 10 == 0:
                            ack_rep = healthy.request({"command": "ack", "args": {"revision": wm}})
                            assert ack_rep.get("ok"), ack_rep
                            assert ack_rep.get("rebase_required") is False, ack_rep

                    # Allow a brief tick if flood was super fast so clocked playback elapsed visibly increases.
                    advance_deadline = time.monotonic() + 1.5
                    elapsed_after = elapsed_before
                    while time.monotonic() < advance_deadline:
                        healthy_status = healthy.request({"command": "status"})
                        assert healthy_status.get("ok"), healthy_status
                        pb = healthy_status.get("playback", {})
                        assert pb.get("state") == "playing", healthy_status
                        elapsed_after = float(pb.get("elapsed", 0.0))
                        if elapsed_after > elapsed_before:
                            break
                        time.sleep(0.05)
                    assert elapsed_after > elapsed_before, (
                        f"Playback did not advance during SIGSTOP flood: {elapsed_before} -> {elapsed_after}")

                    rss_during_kib = read_rss_kib(server_pid)

                    # Check diagnostic-status while BOTH slow processes are STILL SIGSTOP'd!
                    diag_rep = diag.request({"command": "diagnostic-status"})
                    assert diag_rep.get("ok"), diag_rep
                    ipc_diag = diag_rep["ipc"]
                    max_outbound = int(ipc_diag["limits"]["max_outbound_bytes"])
                    slow_entry = next((c for c in ipc_diag["clients"] if c["client_id"] == "sigstop-sub"), None)
                    assert slow_entry is not None, ipc_diag
                    assert slow_entry["rebase_required"] is True, slow_entry
                    assert int(slow_entry["dropped_deltas"]) > 0, slow_entry
                    assert int(slow_entry["outbound_queued_bytes"]) <= max_outbound, slow_entry
                    assert int(slow_entry["peak_outbound_bytes"]) <= max_outbound, slow_entry
                    assert int(ipc_diag["slow_clients"]) >= 1, ipc_diag
                    assert int(ipc_diag["evicted_slow_clients"]) >= 1, ipc_diag
                    assert ipc_diag.get("last_eviction_reason") == "outbound-buffer-exceeded", ipc_diag

                    # Verify healthy latency and bounded RSS!
                    sorted_rtts = sorted(healthy_rtts_ms)
                    p50_ms = statistics.median(sorted_rtts)
                    p95_ms = sorted_rtts[int(0.95 * (len(sorted_rtts) - 1))]
                    max_ms = sorted_rtts[-1]
                    rss_growth_kib = rss_during_kib - rss_before_kib
                    assert p95_ms < 100.0, f"Healthy client p95 RTT too high under SIGSTOP flood: {p95_ms:.2f} ms"
                    assert rss_growth_kib < 32 * 1024, f"Server RSS grew excessively during flood: {rss_growth_kib} KiB"

                    # 4. Send real SIGCONT to both stopped children and verify clean rebase + sync recovery!
                    os.kill(flood_proc.pid, signal.SIGCONT)
                    assert flood_proc.wait(timeout=5.0) == 0
                    flood_proc = None

                    recover_flag.write_text("go\n", encoding="utf-8")
                    os.kill(slow_proc.pid, signal.SIGCONT)

                    rebased_line = slow_proc.stdout.readline().strip()
                    assert rebased_line.startswith("REBASED "), (rebased_line, slow_proc.poll())

                    # Trigger one live state change after sync and verify slow_proc receives it!
                    assert healthy.request({"command": "volume", "args": {"percent": 82}})["ok"]
                    resumed_line = slow_proc.stdout.readline().strip()
                    assert resumed_line == "RESUMED_OK", (resumed_line, slow_proc.stderr.read())
                    assert slow_proc.wait(timeout=5.0) == 0
                    slow_proc = None
                    rss_after_kib = read_rss_kib(server_pid)

                    # 4b. Large legitimate queue (>max_outbound reply at default production limits) must NOT evict healthy clients!
                    evicted_before_large = int(diag.request({"command": "diagnostic-status"})["ipc"]["evicted_slow_clients"])
                    batch_idx = 0
                    while True:
                        batch_tracks = [
                            {
                                "path": str(wav_b),
                                "title": f"LargeQueue-{batch_idx:02d}-{j:03d}",
                                "artist": "ScaleArtist",
                                "duration_ms": 8000,
                            }
                            for j in range(100)
                        ]
                        assert healthy.request({
                            "command": "queue-append",
                            "args": {"tracks": batch_tracks},
                        })["ok"]
                        batch_idx += 1
                        if batch_idx >= 20 and batch_idx % 10 == 0:
                            healthy.raw_lines.clear()
                            probe_q = healthy.request({"command": "queue"}, timeout=10.0)
                            assert probe_q.get("ok"), probe_q
                            if len(healthy.raw_lines[-1]) > max_outbound:
                                break
                        assert batch_idx < 200, "Queue reply never exceeded max_outbound"
                    healthy.raw_lines.clear()
                    large_q = healthy.request({"command": "queue"}, timeout=10.0)
                    assert large_q.get("ok"), large_q
                    assert len(large_q["tracks"]) >= 2100, len(large_q["tracks"])
                    large_q_bytes = len(healthy.raw_lines[-1])
                    assert large_q_bytes > max_outbound, (large_q_bytes, max_outbound)

                    healthy.raw_lines.clear()
                    large_sync = healthy.request({"command": "sync"}, timeout=10.0)
                    assert large_sync.get("ok") and large_sync.get("rebased") is True, large_sync
                    assert len(large_sync["tracks"]) >= 2100, len(large_sync["tracks"])
                    large_sync_bytes = len(healthy.raw_lines[-1])
                    assert large_sync_bytes > max_outbound, (large_sync_bytes, max_outbound)

                    evicted_after_large = int(diag.request({"command": "diagnostic-status"})["ipc"]["evicted_slow_clients"])
                    assert evicted_after_large == evicted_before_large, (evicted_before_large, evicted_after_large)

                # 5. Multi-client reconnect undo isolation (I12) & dedup / payload-mismatch (I8).
                with UnixJsonClient(str(runtime_sock), timeout=5.0) as reset_cli:
                    assert reset_cli.request({"command": "queue-clear"})["ok"]

                with UnixJsonClient(str(runtime_sock), timeout=5.0) as client_a:
                    assert client_a.request({
                        "command": "hello",
                        "args": {"client_id": "client-a", "tier": "interactive"},
                    })["ok"]
                    rep_a = client_a.request({
                        "command": "enqueue",
                        "command_id": 1,
                        "args": {"paths": [str(wav_a)]},
                    })
                    assert rep_a.get("ok"), rep_a
                # client-a is now disconnected!

                with UnixJsonClient(str(runtime_sock), timeout=5.0) as client_b, \
                     UnixJsonClient(str(runtime_sock), timeout=5.0) as agent_1:
                    assert client_b.request({
                        "command": "hello",
                        "args": {"client_id": "client-b", "tier": "interactive"},
                    })["ok"]
                    assert agent_1.request({
                        "command": "hello",
                        "args": {"client_id": "agent-1", "tier": "semantic"},
                    })["ok"]

                    assert client_b.request({
                        "command": "enqueue",
                        "command_id": 1,
                        "args": {"paths": [str(wav_b)]},
                    })["ok"]

                    add_c_req = {
                        "command": "enqueue",
                        "command_id": 77,
                        "args": {"paths": [str(wav_c)]},
                    }
                    add_c = agent_1.request(add_c_req)
                    assert add_c.get("ok") and add_c.get("deduplicated") is False, add_c

                    # Dedup replay (I8).
                    replay_c = agent_1.request(add_c_req)
                    assert replay_c.get("ok") and replay_c.get("deduplicated") is True, replay_c

                    # Payload mismatch refusal (I8).
                    mismatch_c = agent_1.request({
                        "command": "enqueue",
                        "command_id": 77,
                        "args": {"paths": [str(wav_a)]},
                    })
                    assert mismatch_c.get("ok") is False and mismatch_c.get("code") == "idempotency-conflict", mismatch_c

                    # Verify queue has 3 tracks: A, B, C.
                    q_before = client_b.request({"command": "queue"})
                    assert len(q_before["tracks"]) == 3, q_before

                    # client-a reconnects on a fresh OS socket and undoes ONLY track_a!
                    with UnixJsonClient(str(runtime_sock), timeout=5.0) as client_a_re:
                        assert client_a_re.request({
                            "command": "hello",
                            "args": {"client_id": "client-a", "tier": "interactive"},
                        })["ok"]
                        undo_a = client_a_re.request({"command": "queue-undo"})
                        assert undo_a.get("ok") and undo_a.get("applied") is True, undo_a

                    q_after = client_b.request({"command": "queue"})
                    remaining_paths = [t["path"] for t in q_after["tracks"]]
                    assert str(wav_a) not in remaining_paths, remaining_paths
                    assert str(wav_b) in remaining_paths and str(wav_c) in remaining_paths, remaining_paths

                    # 6. Semantic & Diagnostic tier enforcement + non-escalation (I13, I14).
                    for forbidden in (
                        {"command": "diagnostic-status"},
                        {"command": "extensions-log", "args": {"id": "none"}},
                        {"command": "extensions-enable", "args": {"id": "none"}},
                        {"command": "prompt-resolve", "args": {"request_id": 1, "accepted": True}},
                        {"command": "portable-prepare", "args": {"ancestors": 0}},
                        {"command": "hello", "args": {"tier": "administrative"}},
                        {"command": "diagnostic-status", "access_tier": "diagnostic"},
                    ):
                        r = agent_1.request(forbidden)
                        assert r.get("ok") is False and r.get("code") == "unauthorized-tier", (forbidden, r)

                # 7. Diagnostic tier read-only enforcement + zero canary secret leakage across runtime & control sockets!
                raw_wire_blobs: list[bytes] = []
                with UnixJsonClient(str(runtime_sock), timeout=5.0) as diag_cli, \
                     UnixJsonClient(str(runtime_sock), timeout=5.0) as admin_cli, \
                     UnixJsonClient(str(control_sock), timeout=5.0) as ctl_cli:
                    assert diag_cli.request({
                        "command": "hello",
                        "args": {"client_id": "diag-2", "tier": "diagnostic"},
                    })["ok"]
                    for forbidden in (
                        {"command": "volume", "args": {"percent": 50}},
                        {"command": "play"},
                        {"command": "prompt-resolve", "args": {"request_id": 1, "accepted": True}},
                        {"command": "hello", "args": {"tier": "semantic"}},
                    ):
                        r = diag_cli.request(forbidden)
                        assert r.get("ok") is False and r.get("code") == "unauthorized-tier", (forbidden, r)

                    assert diag_cli.request({"command": "status"})["ok"]
                    assert diag_cli.request({"command": "queue"})["ok"]
                    assert diag_cli.request({"command": "diagnostic-status"})["ok"]
                    assert diag_cli.request({"command": "extensions-status"})["ok"]

                    # Trigger an error message containing every canary pattern on admin socket -> must be redacted!
                    leak_err = admin_cli.request({
                        "command": f"unknown-cmd {canary_oauth} Authorization: Bearer {canary_bearer} Cookie: SAPISID={canary_cookie} api_key={canary_apikey}",
                    })
                    assert leak_err.get("ok") is False, leak_err

                    # Check DesktopControl diagnostic replies too.
                    assert ctl_cli.request({"command": "hello", "args": {"tier": "diagnostic"}})["ok"]
                    assert ctl_cli.request({"command": "instance"})["ok"]
                    assert ctl_cli.request({"command": "ui-state"})["ok"]
                    assert ctl_cli.request({"command": "startup"})["ok"]
                    assert ctl_cli.request({"command": "playback-timing"})["ok"]
                    ctl_quit_refused = ctl_cli.request({"command": "quit"})
                    assert ctl_quit_refused.get("ok") is False and ctl_quit_refused.get("code") == "unauthorized-tier", ctl_quit_refused

                    raw_wire_blobs.extend(diag_cli.raw_lines)
                    raw_wire_blobs.extend(admin_cli.raw_lines)
                    raw_wire_blobs.extend(ctl_cli.raw_lines)

                combined = b"\n".join(raw_wire_blobs)
                for canary in canaries:
                    assert canary.encode("utf-8") not in combined, f"Canary secret leaked over IPC: {canary}"

                # Clean shutdown of isolated desktop/runtime instance.
                with UnixJsonClient(str(control_sock), timeout=10.0) as shutdown_cli:
                    qrep = shutdown_cli.request({"command": "quit", "args": {"wait": True}}, timeout=10.0)
                    assert qrep.get("ok") and int(qrep.get("exit_code", -1)) == 0, qrep
                assert host.wait(timeout=10.0) == 0

                metrics = {
                    "sigstop_dropped_deltas": int(slow_entry["dropped_deltas"]),
                    "sigstop_rebase_transitions": int(slow_entry["rebase_transitions"]),
                    "sigstop_evicted_slow_clients": int(ipc_diag["evicted_slow_clients"]),
                    "sigstop_last_eviction_reason": ipc_diag.get("last_eviction_reason"),
                    "sigstop_outbound_queued_bytes": int(slow_entry["outbound_queued_bytes"]),
                    "sigstop_peak_outbound_bytes": int(slow_entry["peak_outbound_bytes"]),
                    "max_outbound_bytes": max_outbound,
                    "playback_elapsed_before_s": round(elapsed_before, 2),
                    "playback_elapsed_after_s": round(elapsed_after, 2),
                    "healthy_rtt_p50_ms": round(p50_ms, 2),
                    "healthy_rtt_p95_ms": round(p95_ms, 2),
                    "healthy_rtt_max_ms": round(max_ms, 2),
                    "server_rss_before_kib": rss_before_kib,
                    "server_rss_during_kib": rss_during_kib,
                    "server_rss_after_kib": rss_after_kib,
                    "server_rss_growth_kib": rss_growth_kib,
                    "canaries_checked": len(canaries),
                }
                print("P4 Stage 4 multi-process IPC witness PASS:", json.dumps(metrics, sort_keys=True))
            finally:
                for child in (slow_proc, flood_proc):
                    if child is not None and child.poll() is None:
                        try:
                            os.kill(child.pid, signal.SIGCONT)
                        except OSError:
                            pass
                        child.kill()
                        child.wait(timeout=5)
                if host.poll() is None:
                    host.terminate()
                    try:
                        host.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        host.kill()
                        host.wait(timeout=5)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
