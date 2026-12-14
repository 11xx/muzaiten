"""End-to-end witness for standalone headless muzaiten-runtime,
viewport-sliced queue/sync IPC, multi-client attach + per-client undo (I12),
tier-gated runtime-shutdown, CLI verbs, and profile lock exclusivity.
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

    def __init__(self, path: str, timeout: float = 10.0) -> None:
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

    def request(self, payload: dict, timeout: float = 10.0) -> tuple[dict, int, float]:
        t0 = time.perf_counter()
        self.send(payload)
        deadline = time.monotonic() + timeout
        while True:
            remaining = max(0.05, deadline - time.monotonic())
            line = self._read_line(timeout=remaining)
            msg = json.loads(line.decode("utf-8"))
            if "ok" in msg:
                elapsed_ms = (time.perf_counter() - t0) * 1000.0
                return msg, len(line), elapsed_ms
            self.events.append(msg)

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


def make_silent_wav(path: Path, duration_sec: float = 8.0, rate: int = 44100) -> None:
    frames = int(duration_sec * rate)
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(rate)
        wf.writeframes(b"\x00\x00" * frames)


def check_readelf_no_gui(runtime_bin: Path) -> list[str]:
    readelf = shutil.which("readelf")
    assert readelf, "readelf is required to verify zero Qt6Widgets/Qt6Gui linkage"
    res = subprocess.run([readelf, "-d", str(runtime_bin)], check=True, capture_output=True, text=True, timeout=15)
    needed: list[str] = []
    for line in res.stdout.splitlines():
        if "(NEEDED)" in line:
            needed.append(line.strip())
            lower = line.lower()
            assert "libqt6widgets" not in lower, f"Forbidden Qt6Widgets dependency: {line}"
            assert "libqt6gui" not in lower, f"Forbidden Qt6Gui dependency: {line}"
            assert "libqt6multimedia" not in lower, f"Forbidden Qt6Multimedia dependency: {line}"
    assert needed, "Expected non-empty DT_NEEDED list from readelf -d"
    return needed


def isolated_env(root: Path) -> tuple[dict[str, str], Path, Path]:
    home_dir = root / "home"
    runtime_dir = root / "run"
    state_root = root / "profile"
    for d in (home_dir, runtime_dir, state_root):
        d.mkdir(parents=True, exist_ok=True)
    runtime_dir.chmod(0o700)
    assert ".local/share/muzaiten" not in str(state_root)

    state_dir_bytes = str(state_root / "state").encode("utf-8")
    runtime_sock = runtime_dir / f"muzaiten-{hashlib.sha1(state_dir_bytes).hexdigest()[:8]}.sock"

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
        "MUZAITEN_DEMO_SILENT_AUDIO": "1",
        "MUZAITEN_AUDIO_SINK": "fakesink",
        "QT_QPA_PLATFORM": "offscreen",
    })
    return env, state_root, runtime_sock


def wrap_dbus(cmd: list[str]) -> list[str]:
    in_test_session = (os.getenv("HOME") == "/tmp/home" and os.getenv("MUZAITEN_STATE_ROOT") == "/tmp/profile")
    if not in_test_session and shutil.which("dbus-run-session"):
        return ["dbus-run-session", "--", *cmd]
    return cmd


def wait_for_runtime_ready(sock_path: Path, proc: subprocess.Popen, timeout: float = 15.0) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"muzaiten-runtime exited prematurely with code {proc.returncode}")
        if sock_path.exists():
            try:
                with UnixJsonClient(str(sock_path), timeout=2.0) as probe:
                    info, _, _ = probe.request({"command": "runtime-info"}, timeout=2.0)
                    if info.get("ok") and info.get("startup_complete") is True:
                        return info
            except OSError:
                pass
        time.sleep(0.03)
    raise TimeoutError(f"Timed out waiting for muzaiten-runtime socket at {sock_path}")


def main() -> int:
    if len(sys.argv) < 3:
        sys.exit("Usage: check_headless_runtime.py <muzaiten-runtime-bin> <muzaiten-cli-bin>")
    runtime_bin = Path(os.path.abspath(sys.argv[1]))
    assert runtime_bin.exists(), f"Missing muzaiten-runtime executable: {runtime_bin}"
    cli_bin = Path(sys.argv[2]).resolve(strict=True)

    # 1. Verify zero Qt6Widgets / Qt6Gui DT_NEEDED linkage.
    needed = check_readelf_no_gui(runtime_bin)

    with tempfile.TemporaryDirectory(prefix="muzaiten-stage0a-") as tmp:
        root = Path(tmp).resolve()
        env, state_root, runtime_sock = isolated_env(root)
        music_dir = root / "music"
        music_dir.mkdir(parents=True, exist_ok=True)
        wav_a = music_dir / "track_a.wav"
        wav_b = music_dir / "track_b.wav"
        wav_c = music_dir / "track_c.wav"
        for wav in (wav_a, wav_b, wav_c):
            make_silent_wav(wav, duration_sec=8.0)

        # 1b. Verify --help, --version, --startup-probe, and MUZAITEN_STARTUP_TIMING=1.
        help_res = subprocess.run([str(runtime_bin), "--help"], env=env, capture_output=True, text=True, timeout=10)
        assert help_res.returncode == 0 and "--startup-probe" in help_res.stdout and "--state-root" in help_res.stdout, help_res
        assert "\u2014" not in help_res.stdout and "\u2014" not in help_res.stderr, "Em-dash found in runtime help"

        ver_res = subprocess.run([str(runtime_bin), "--version"], env=env, capture_output=True, text=True, timeout=10)
        assert ver_res.returncode == 0 and ver_res.stdout.startswith("muzaiten-runtime "), ver_res

        probe_env = dict(env, MUZAITEN_STARTUP_TIMING="1")
        probe_res = subprocess.run(
            wrap_dbus([str(runtime_bin), "--state-root", str(state_root), "--startup-probe"]),
            env=probe_env, capture_output=True, text=True, timeout=30,
        )
        assert probe_res.returncode == 0, (probe_res.returncode, probe_res.stdout, probe_res.stderr)
        probe_json = json.loads(probe_res.stdout.strip())
        assert probe_json.get("ok") is True, probe_json
        probe_phases = {row["phase"] for row in probe_json["phases"] if row.get("ok")}
        assert "runtime_ready" in probe_phases, probe_json
        assert "startup runtime_ready " in probe_res.stderr, probe_res.stderr

        # 2. Boot standalone muzaiten-runtime and exercise runtime-info, hello, subscribe,
        # mutations, diagnostic-status, tier-gated runtime-shutdown, 5000-row slicing,
        # multi-client attach + independent undo, and second-instance refusal.
        log_path = root / "runtime.log"
        with log_path.open("wb") as log_file:
            host = subprocess.Popen(
                wrap_dbus([str(runtime_bin), "--state-root", str(state_root)]),
                env=env, stdout=log_file, stderr=log_file,
            )
            try:
                info = wait_for_runtime_ready(runtime_sock, host, timeout=15.0)
                runtime_pid = int(info["pid"])
                assert info["headless"] is True, info
                assert info["startup_complete"] is True, info
                assert info["runtime_socket"] == str(runtime_sock), info
                assert isinstance(info["version"], str) and info["version"], info
                assert isinstance(info["profile"], str) and len(info["profile"]) == 64, info
                assert "generation" in info, info
                assert int(info["incarnation"]) >= 1, info
                assert int(info["connected_clients"]) >= 1, info
                assert int(info["queue_total_count"]) == 0, info

                # Verify CLI `muzaiten runtime status` (JSON + plain text).
                cli_status_json = subprocess.run(
                    [str(cli_bin), "--state-root", str(state_root), "--json", "runtime", "status"],
                    env=env, capture_output=True, text=True, timeout=10,
                )
                assert cli_status_json.returncode == 0, cli_status_json
                cli_info = json.loads(cli_status_json.stdout)
                assert cli_info["ok"] is True and cli_info["headless"] is True and int(cli_info["pid"]) == runtime_pid, cli_info

                cli_status_plain = subprocess.run(
                    [str(cli_bin), "--state-root", str(state_root), "runtime", "status"],
                    env=env, capture_output=True, text=True, timeout=10,
                )
                assert cli_status_plain.returncode == 0 and "mode: headless" in cli_status_plain.stdout, cli_status_plain
                assert "\u2014" not in cli_status_plain.stdout and "\u2014" not in cli_status_plain.stderr

                # 2b. Verify tier gating for runtime-info, diagnostic-status, and runtime-shutdown.
                with UnixJsonClient(str(runtime_sock)) as sem_cli, \
                     UnixJsonClient(str(runtime_sock)) as diag_cli, \
                     UnixJsonClient(str(runtime_sock)) as inter_cli, \
                     UnixJsonClient(str(runtime_sock)) as admin_cli:
                    assert sem_cli.request({"command": "hello", "args": {"client_id": "sem-c", "tier": "semantic"}})[0]["ok"]
                    assert diag_cli.request({"command": "hello", "args": {"client_id": "diag-c", "tier": "diagnostic"}})[0]["ok"]
                    assert inter_cli.request({"command": "hello", "args": {"client_id": "inter-c", "tier": "interactive"}})[0]["ok"]
                    assert admin_cli.request({"command": "hello", "args": {"client_id": "admin-c", "tier": "administrative"}})[0]["ok"]

                    # runtime-info allowed on semantic, diagnostic, interactive, and admin.
                    for c in (sem_cli, diag_cli, inter_cli, admin_cli):
                        ri, _, _ = c.request({"command": "runtime-info"})
                        assert ri["ok"] is True and ri["headless"] is True, ri
                        assert int(ri["connected_clients"]) >= 4, ri

                    # diagnostic-status allowed on diagnostic & admin, refused on semantic.
                    assert diag_cli.request({"command": "diagnostic-status"})[0]["ok"] is True
                    assert admin_cli.request({"command": "diagnostic-status"})[0]["ok"] is True
                    sem_diag, _, _ = sem_cli.request({"command": "diagnostic-status"})
                    assert sem_diag["ok"] is False and sem_diag["code"] == "unauthorized-tier", sem_diag

                    # runtime-shutdown MUST be refused on semantic, diagnostic, and interactive tiers.
                    for non_admin in (sem_cli, diag_cli, inter_cli):
                        refused, _, _ = non_admin.request({"command": "runtime-shutdown"})
                        assert refused["ok"] is False and refused["code"] == "unauthorized-tier", refused
                        refused_wait, _, _ = non_admin.request({"command": "runtime-shutdown", "args": {"wait": True}})
                        assert refused_wait["ok"] is False and refused_wait["code"] == "unauthorized-tier", refused_wait

                    # Runtime must still be completely alive after refused shutdown attempts.
                    assert host.poll() is None
                    assert admin_cli.request({"command": "volume", "args": {"percent": 65}})[0]["ok"] is True

                    # 3. Viewport-sliced queue & sync on a 5,000-row queue.
                    assert admin_cli.request({"command": "queue-clear"})[0]["ok"] is True
                    total_rows = 5000
                    batch_size = 200
                    for start in range(0, total_rows, batch_size):
                        batch = [
                            {
                                "path": str(wav_b),
                                "title": f"Row-{idx:04d}",
                                "artist": "ScaleArtist",
                                "album": "ScaleAlbum",
                                "duration_ms": 8000,
                            }
                            for idx in range(start, start + batch_size)
                        ]
                        rep, _, _ = admin_cli.request({"command": "queue-append", "args": {"tracks": batch}})
                        assert rep["ok"] is True, rep

                    # Position current track at index 2500 for around_current verification.
                    jump_rep, _, _ = admin_cli.request({"command": "queue-jump", "args": {"index": 2500}})
                    assert jump_rep["ok"] is True, jump_rep

                    ri5k, _, _ = admin_cli.request({"command": "runtime-info"})
                    assert int(ri5k["queue_total_count"]) == total_rows, ri5k

                    # Sliced `queue` with offset + limit.
                    slice_latencies_ms: list[float] = []
                    q_slice, q_slice_bytes, q_slice_ms = admin_cli.request({
                        "command": "queue",
                        "args": {"offset": 100, "limit": 50},
                    })
                    slice_latencies_ms.append(q_slice_ms)
                    assert q_slice["ok"] is True, q_slice
                    assert q_slice["sliced"] is True, q_slice
                    assert int(q_slice["total_count"]) == total_rows, q_slice
                    assert int(q_slice["offset"]) == 100, q_slice
                    assert int(q_slice["limit"]) == 50, q_slice
                    assert q_slice["has_more"] is True, q_slice
                    assert int(q_slice["index"]) == 2500, q_slice
                    assert "revision" in q_slice and "queue_revision" in q_slice, q_slice
                    assert "effect_watermark" in q_slice and "incarnation" in q_slice, q_slice
                    assert len(q_slice["tracks"]) == 50, len(q_slice["tracks"])
                    assert q_slice["tracks"][0]["index"] == 100 and q_slice["tracks"][0]["title"] == "Row-0100"
                    assert q_slice["tracks"][-1]["index"] == 149 and q_slice["tracks"][-1]["title"] == "Row-0149"
                    assert q_slice_bytes < 32 * 1024, f"Sliced queue payload too large: {q_slice_bytes} bytes"

                    # Sliced `queue` with around_current.
                    q_around, q_around_bytes, q_around_ms = admin_cli.request({
                        "command": "queue",
                        "args": {"around_current": True, "limit": 50},
                    })
                    slice_latencies_ms.append(q_around_ms)
                    assert q_around["ok"] is True and q_around["sliced"] is True, q_around
                    assert int(q_around["total_count"]) == total_rows
                    assert int(q_around["offset"]) == 2475, q_around
                    assert int(q_around["limit"]) == 50
                    assert q_around["has_more"] is True
                    assert len(q_around["tracks"]) == 50
                    assert q_around["tracks"][0]["index"] == 2475
                    assert q_around["tracks"][25]["index"] == 2500
                    assert q_around["tracks"][-1]["index"] == 2524
                    assert q_around_bytes < 32 * 1024, f"around_current payload too large: {q_around_bytes} bytes"

                    # Tail slice + clamping boundaries.
                    q_tail, _, _ = admin_cli.request({"command": "queue", "args": {"offset": 4970, "limit": 50}})
                    assert q_tail["ok"] is True and q_tail["sliced"] is True and q_tail["has_more"] is False
                    assert int(q_tail["offset"]) == 4970 and len(q_tail["tracks"]) == 30
                    assert q_tail["tracks"][-1]["index"] == 4999

                    q_clamp_hi, _, _ = admin_cli.request({"command": "queue", "args": {"offset": 99999, "limit": 50}})
                    assert q_clamp_hi["ok"] is True and int(q_clamp_hi["offset"]) == total_rows
                    assert len(q_clamp_hi["tracks"]) == 0 and q_clamp_hi["has_more"] is False

                    q_clamp_lim, _, _ = admin_cli.request({"command": "queue", "args": {"offset": 0, "limit": 5000}})
                    assert q_clamp_lim["ok"] is True and int(q_clamp_lim["limit"]) == 1000
                    assert len(q_clamp_lim["tracks"]) == 1000 and q_clamp_lim["has_more"] is True

                    q_zero_lim, _, _ = admin_cli.request({"command": "queue", "args": {"offset": 10, "limit": 0}})
                    assert q_zero_lim["ok"] is True and int(q_zero_lim["limit"]) == 0
                    assert len(q_zero_lim["tracks"]) == 0 and q_zero_lim["has_more"] is True

                    # `queue-slice` alias.
                    q_alias, q_alias_bytes, _ = sem_cli.request({
                        "command": "queue-slice",
                        "args": {"around_current": True, "limit": 40},
                    })
                    assert q_alias["ok"] is True and q_alias["sliced"] is True
                    assert len(q_alias["tracks"]) == 40 and q_alias_bytes < 32 * 1024

                    # Sliced `sync` with around_current.
                    s_around, s_around_bytes, s_around_ms = admin_cli.request({
                        "command": "sync",
                        "args": {"around_current": True, "limit": 50},
                    })
                    slice_latencies_ms.append(s_around_ms)
                    assert s_around["ok"] is True and s_around["rebased"] is True, s_around
                    assert s_around["sliced"] is True and int(s_around["total_count"]) == total_rows
                    assert int(s_around["offset"]) == 2475 and int(s_around["limit"]) == 50
                    assert s_around["has_more"] is True and len(s_around["tracks"]) == 50
                    assert int(s_around["index"]) == 2500
                    assert isinstance(s_around.get("status"), dict)
                    assert s_around_bytes < 32 * 1024, f"Sliced sync payload too large: {s_around_bytes} bytes"

                    # Measure repeated sliced latency (10 iterations) for clean reporting.
                    for _ in range(10):
                        _, _, ms = admin_cli.request({
                            "command": "queue",
                            "args": {"around_current": True, "limit": 50},
                        })
                        slice_latencies_ms.append(ms)
                    slice_median_ms = statistics.median(slice_latencies_ms)
                    assert slice_median_ms < 50.0, f"Sliced 5000-row queue reply too slow: {slice_median_ms:.2f} ms"

                    # Backwards-compatible unsliced `queue`.
                    q_full, q_full_bytes, q_full_ms = admin_cli.request({"command": "queue"})
                    assert q_full["ok"] is True and q_full["sliced"] is False, q_full
                    assert int(q_full["total_count"]) == total_rows
                    assert int(q_full["offset"]) == 0 and q_full["has_more"] is False
                    assert "limit" not in q_full
                    assert len(q_full["tracks"]) == total_rows
                    assert q_full_bytes > q_around_bytes * 20

                    # CLI `muzaiten queue --offset ... --limit ...` and `--around-current`.
                    cli_q_json = subprocess.run(
                        [str(cli_bin), "--state-root", str(state_root), "--json",
                         "queue", "--offset", "2495", "--limit", "10"],
                        env=env, capture_output=True, text=True, timeout=10,
                    )
                    assert cli_q_json.returncode == 0, cli_q_json
                    cli_q = json.loads(cli_q_json.stdout)
                    assert cli_q["ok"] is True and cli_q["sliced"] is True and len(cli_q["tracks"]) == 10
                    assert cli_q["tracks"][0]["index"] == 2495

                    cli_q_plain = subprocess.run(
                        [str(cli_bin), "--state-root", str(state_root),
                         "queue", "--around-current", "--limit", "5"],
                        env=env, capture_output=True, text=True, timeout=10,
                    )
                    assert cli_q_plain.returncode == 0, cli_q_plain
                    assert "> 2500  " in cli_q_plain.stdout, cli_q_plain.stdout
                    assert "of 5000" in cli_q_plain.stdout, cli_q_plain.stdout
                    assert "\u2014" not in cli_q_plain.stdout and "\u2014" not in cli_q_plain.stderr

                # 4. Two concurrent attached clients (`client-qt-sim` & `client-umber-sim`)
                # subscribing, receiving live deltas, per-client scoped undo (I12),
                # and detaching cleanly without interrupting playback.
                with UnixJsonClient(str(runtime_sock)) as setup_cli:
                    assert setup_cli.request({"command": "queue-clear"})[0]["ok"] is True
                    play_rep, _, _ = setup_cli.request({"command": "play-file", "args": {"path": str(wav_a)}})
                    assert play_rep["ok"] is True, play_rep

                    play_deadline = time.monotonic() + 5.0
                    elapsed_before = 0.0
                    playing = False
                    while time.monotonic() < play_deadline:
                        st, _, _ = setup_cli.request({"command": "status"})
                        pb = st.get("playback", {})
                        if pb.get("state") == "playing":
                            playing = True
                            elapsed_before = float(pb.get("elapsed", 0.0))
                            break
                        time.sleep(0.05)
                    assert playing, f"Playback did not enter playing state: {st}"

                qt_cli = UnixJsonClient(str(runtime_sock))
                umber_cli = UnixJsonClient(str(runtime_sock))
                try:
                    assert qt_cli.request({
                        "command": "hello",
                        "args": {"client_id": "client-qt-sim", "tier": "interactive"},
                    })[0]["ok"] is True
                    assert umber_cli.request({
                        "command": "hello",
                        "args": {"client_id": "client-umber-sim", "tier": "interactive"},
                    })[0]["ok"] is True

                    assert qt_cli.request({
                        "command": "subscribe",
                        "args": {"domains": ["queue", "playback", "milestones"]},
                    })[0]["ok"] is True
                    assert umber_cli.request({
                        "command": "subscribe",
                        "args": {"domains": ["queue", "playback", "milestones"]},
                    })[0]["ok"] is True

                    # qt appends track B -> both receive live delta.
                    add_b, _, _ = qt_cli.request({
                        "command": "queue-append",
                        "args": {"tracks": [{"path": str(wav_b), "title": "QtAdded", "artist": "QtSim", "duration_ms": 8000}]},
                    })
                    assert add_b["ok"] is True, add_b
                    b_wm = int(add_b["effect_watermark"])
                    ev_qt_b = qt_cli.wait_event(lambda e: e.get("type") == "delta" and int(e.get("revision", 0)) >= b_wm)
                    ev_um_b = umber_cli.wait_event(lambda e: e.get("type") == "delta" and int(e.get("revision", 0)) >= b_wm)
                    assert ev_qt_b["actor_id"] == "client-qt-sim" and ev_um_b["actor_id"] == "client-qt-sim"

                    # umber appends track C -> both receive live delta.
                    add_c, _, _ = umber_cli.request({
                        "command": "queue-append",
                        "args": {"tracks": [{"path": str(wav_c), "title": "UmberAdded", "artist": "UmberSim", "duration_ms": 8000}]},
                    })
                    assert add_c["ok"] is True, add_c
                    c_wm = int(add_c["effect_watermark"])
                    ev_qt_c = qt_cli.wait_event(lambda e: e.get("type") == "delta" and int(e.get("revision", 0)) >= c_wm)
                    ev_um_c = umber_cli.wait_event(lambda e: e.get("type") == "delta" and int(e.get("revision", 0)) >= c_wm)
                    assert ev_qt_c["actor_id"] == "client-umber-sim" and ev_um_c["actor_id"] == "client-umber-sim"

                    # Queue now has 3 rows: track_a (playing), QtAdded, UmberAdded.
                    q3, _, _ = qt_cli.request({"command": "queue"})
                    assert [t["title"] for t in q3["tracks"][1:]] == ["QtAdded", "UmberAdded"], q3

                    # client-qt-sim undoes ONLY its own edit (I12).
                    undo_qt, _, _ = qt_cli.request({"command": "queue-undo"})
                    assert undo_qt["ok"] is True and undo_qt["applied"] is True, undo_qt
                    q_after_qt_undo, _, _ = umber_cli.request({"command": "queue"})
                    assert [t["title"] for t in q_after_qt_undo["tracks"][1:]] == ["UmberAdded"], q_after_qt_undo

                    # client-umber-sim undoes ONLY its own edit (I12).
                    undo_um, _, _ = umber_cli.request({"command": "queue-undo"})
                    assert undo_um["ok"] is True and undo_um["applied"] is True, undo_um
                    q_after_um_undo, _, _ = qt_cli.request({"command": "queue"})
                    assert len(q_after_um_undo["tracks"]) == 1, q_after_um_undo
                finally:
                    # Detach both clients cleanly.
                    umber_cli.close()
                    qt_cli.close()

                # Verify playback continued uninterrupted after both clients detached.
                advance_deadline = time.monotonic() + 2.0
                elapsed_after = elapsed_before
                with UnixJsonClient(str(runtime_sock)) as obs_cli:
                    while time.monotonic() < advance_deadline:
                        st, _, _ = obs_cli.request({"command": "status"})
                        pb = st.get("playback", {})
                        assert pb.get("state") == "playing", st
                        elapsed_after = float(pb.get("elapsed", 0.0))
                        if elapsed_after > elapsed_before:
                            break
                        time.sleep(0.05)
                    assert elapsed_after > elapsed_before, (elapsed_before, elapsed_after)
                    ri_after_detach, _, _ = obs_cli.request({"command": "runtime-info"})
                    assert int(ri_after_detach["connected_clients"]) == 1, ri_after_detach

                # 5. Second muzaiten-runtime on the same state root refuses cleanly without corrupting live instance.
                second_res = subprocess.run(
                    wrap_dbus([str(runtime_bin), "--state-root", str(state_root)]),
                    env=env, capture_output=True, text=True, timeout=15,
                )
                assert second_res.returncode != 0, second_res
                assert "Cannot own this profile" in second_res.stderr, second_res.stderr
                assert "\u2014" not in second_res.stderr

                second_probe = subprocess.run(
                    wrap_dbus([str(runtime_bin), "--state-root", str(state_root), "--startup-probe"]),
                    env=env, capture_output=True, text=True, timeout=15,
                )
                assert second_probe.returncode != 0, second_probe
                second_probe_json = json.loads(second_probe.stdout.strip())
                assert second_probe_json.get("ok") is False, second_probe_json

                # Confirm first instance is still live, uncorrupted, and playing.
                with UnixJsonClient(str(runtime_sock)) as check_cli:
                    ri_live, _, _ = check_cli.request({"command": "runtime-info"})
                    assert ri_live["ok"] is True and int(ri_live["pid"]) == runtime_pid, ri_live
                    st_live, _, _ = check_cli.request({"command": "status"})
                    assert st_live["ok"] is True and st_live["playback"]["state"] == "playing", st_live

                    # Clean admin shutdown via `runtime-shutdown` with wait=true.
                    sd_rep, _, _ = check_cli.request({"command": "runtime-shutdown", "args": {"wait": True}}, timeout=10.0)
                    assert sd_rep["ok"] is True and sd_rep["drained"] is True and sd_rep["clean"] is True, sd_rep
                    assert int(sd_rep["exit_code"]) == 0 and int(sd_rep["pid"]) == runtime_pid, sd_rep

                assert host.wait(timeout=10.0) == 0
            finally:
                if host.poll() is None:
                    host.terminate()
                    try:
                        host.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        host.kill()
                        host.wait(timeout=5)

        # 6. Verify CLI `muzaiten runtime stop` drains and stops a standalone runtime cleanly.
        with (root / "runtime2.log").open("wb") as log_file2:
            host2 = subprocess.Popen(
                wrap_dbus([str(runtime_bin), "--state-root", str(state_root)]),
                env=env, stdout=log_file2, stderr=log_file2,
            )
            try:
                info2 = wait_for_runtime_ready(runtime_sock, host2, timeout=15.0)
                stop_res = subprocess.run(
                    [str(cli_bin), "--state-root", str(state_root), "--json", "runtime", "stop"],
                    env=env, capture_output=True, text=True, timeout=15,
                )
                assert stop_res.returncode == 0, stop_res
                stop_json = json.loads(stop_res.stdout)
                assert stop_json["ok"] is True and stop_json["drained"] is True and int(stop_json["pid"]) == int(info2["pid"]), stop_json
                assert host2.wait(timeout=10.0) == 0
            finally:
                if host2.poll() is None:
                    host2.terminate()
                    host2.wait(timeout=5)

        # 7. Verify SIGTERM clean shutdown via ShutdownSignalGuard.
        with (root / "runtime3.log").open("wb") as log_file3:
            host3 = subprocess.Popen(
                wrap_dbus([str(runtime_bin), "--state-root", str(state_root)]),
                env=env, stdout=log_file3, stderr=log_file3,
            )
            try:
                info3 = wait_for_runtime_ready(runtime_sock, host3, timeout=15.0)
                os.kill(int(info3["pid"]), signal.SIGTERM)
                assert host3.wait(timeout=10.0) == 0
            finally:
                if host3.poll() is None:
                    host3.terminate()
                    host3.wait(timeout=5)

        metrics = {
            "dt_needed_count": len(needed),
            "queue_5000_slice50_bytes": q_slice_bytes,
            "queue_5000_around50_bytes": q_around_bytes,
            "sync_5000_around50_bytes": s_around_bytes,
            "queue_5000_unsliced_bytes": q_full_bytes,
            "queue_5000_slice50_median_ms": round(slice_median_ms, 2),
            "sync_5000_around50_ms": round(s_around_ms, 2),
            "queue_5000_unsliced_ms": round(q_full_ms, 2),
            "playback_elapsed_before_s": round(elapsed_before, 2),
            "playback_elapsed_after_s": round(elapsed_after, 2),
        }
        print("Headless runtime & sliced IPC witness PASS:", json.dumps(metrics, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
