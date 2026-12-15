"""Fast bwrap-safe landing witness for the Qt-free Umber desktop client (muzaiten-umber).

Verifies:
1. Zero Qt shared-library linkage in muzaiten-umber (`readelf -d`).
2. Offline demo smoke (`--smoke-layout --smoke-pins`) + lossless `.jxl` and `.png`
   capture magic verification + zero stray em-dashes in CLI help.
3. End-to-end live IPC v2 against an isolated headless `muzaiten-runtime` with a
   synthetic music folder + `cover.png` (`--smoke-ipc --capture <live.jxl>`), proving
   live handshake, library, search-query, artwork-resolve, playlists/snapshots,
   files, history/scrobblers, queue/undo actions, and lossless JXL capture.
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time
import wave
import zlib


JXL_CODESTREAM_MAGIC = b"\xff\x0a"
JXL_CONTAINER_MAGIC = b"\x00\x00\x00\x0cJXL \x0d\x0a\x87\x0a"
PNG_MAGIC = b"\x89PNG\r\n\x1a\n"


def is_valid_jxl(data: bytes) -> bool:
    return data.startswith(JXL_CODESTREAM_MAGIC) or data.startswith(JXL_CONTAINER_MAGIC)


def is_valid_png(data: bytes) -> bool:
    return data.startswith(PNG_MAGIC)


def write_minimal_png(path: Path, width: int = 16, height: int = 16) -> None:
    """Writes a valid solid-color RGBA PNG without external imaging libraries."""
    def chunk(tag: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(tag + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + tag + payload + struct.pack(">I", crc)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    raw = b"".join(b"\x00" + (b"\x35\x84\xe4\xff" * width) for _ in range(height))
    idat = zlib.compress(raw)
    png = PNG_MAGIC + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")
    path.write_bytes(png)


def write_silent_wav(path: Path, duration_sec: float = 1.0, rate: int = 22050) -> None:
    frames = int(duration_sec * rate)
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(rate)
        wf.writeframes(b"\x00\x00" * frames)


class UnixJsonClient:
    def __init__(self, path: str, timeout: float = 8.0) -> None:
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(path)
        self.buf = b""
        self.events: list[dict] = []

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass

    def __enter__(self) -> "UnixJsonClient":
        return self

    def __exit__(self, *_exc) -> None:
        self.close()

    def request(self, payload: dict, timeout: float = 8.0) -> dict:
        line = (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")
        self.sock.sendall(line)
        deadline = time.monotonic() + timeout
        while True:
            self.sock.settimeout(max(0.05, deadline - time.monotonic()))
            while b"\n" not in self.buf:
                chunk = self.sock.recv(65536)
                if not chunk:
                    raise EOFError("IPC server closed connection")
                self.buf += chunk
            nl = self.buf.index(b"\n")
            raw = self.buf[:nl]
            self.buf = self.buf[nl + 1:]
            msg = json.loads(raw.decode("utf-8"))
            if "ok" in msg:
                return msg
            self.events.append(msg)

    def read_event(self, predicate, timeout: float = 5.0) -> dict | None:
        for i, ev in enumerate(self.events):
            if predicate(ev):
                return self.events.pop(i)
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            rem = deadline - time.monotonic()
            if rem <= 0:
                break
            self.sock.settimeout(min(0.25, rem))
            try:
                while b"\n" not in self.buf:
                    chunk = self.sock.recv(65536)
                    if not chunk:
                        return None
                    self.buf += chunk
            except socket.timeout:
                continue
            while b"\n" in self.buf:
                nl = self.buf.index(b"\n")
                raw = self.buf[:nl]
                self.buf = self.buf[nl + 1:]
                msg = json.loads(raw.decode("utf-8"))
                if predicate(msg):
                    return msg
                if "ok" not in msg:
                    self.events.append(msg)
        return None


def check_qt_free_elf(umber_bin: Path) -> None:
    readelf = shutil.which("readelf")
    assert readelf, "readelf is required to verify zero Qt linkage"
    res = subprocess.run([readelf, "-d", str(umber_bin)], check=True, capture_output=True, text=True, timeout=15)
    needed = [line.strip() for line in res.stdout.splitlines() if "(NEEDED)" in line]
    assert needed, "Expected non-empty DT_NEEDED list for muzaiten-umber"
    for line in needed:
        lower = line.lower()
        assert "qt5" not in lower and "qt6" not in lower and "libqt" not in lower, (
            f"Forbidden Qt linkage in muzaiten-umber: {line}"
        )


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
        "GIO_USE_VFS": "local",
        "GVFS_DISABLE_FUSE": "1",
        "QT_QPA_PLATFORM": "offscreen",
        "SDL_VIDEO_DRIVER": "offscreen",
    })
    return env, state_root, runtime_sock


def wrap_dbus(cmd: list[str]) -> list[str]:
    in_test_session = (os.getenv("HOME") == "/tmp/home" and os.getenv("MUZAITEN_STATE_ROOT") == "/tmp/profile")
    if not in_test_session and shutil.which("dbus-run-session"):
        return ["dbus-run-session", "--", *cmd]
    return cmd


def wait_for_runtime_ready(sock_path: Path, proc: subprocess.Popen, timeout: float = 12.0) -> dict:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"muzaiten-runtime exited early with code {proc.returncode}")
        if sock_path.exists():
            try:
                with UnixJsonClient(str(sock_path), timeout=1.0) as cli:
                    rep = cli.request({"command": "runtime-info", "args": {}}, timeout=1.0)
                    if rep.get("ok") and rep.get("startup_complete"):
                        return rep
            except (OSError, EOFError, ValueError):
                pass
        time.sleep(0.025)
    raise TimeoutError(f"Timed out waiting for muzaiten-runtime on {sock_path}")


def run_demo_and_capture_checks(umber_bin: Path, root: Path, env: dict[str, str]) -> None:
    help_res = subprocess.run([str(umber_bin), "--help"], capture_output=True, text=True, env=env, timeout=10)
    assert help_res.returncode == 0, f"--help failed: {help_res.stderr}"
    help_text = help_res.stdout + help_res.stderr
    assert "\u2014" not in help_text, "Stray em-dash found in --help output"
    has_dev_tools = "--smoke-pins" in help_text

    jxl_path = root / "umber-shot.jxl"
    png_path = root / "umber-shot.png"

    smoke_cmd = [
        str(umber_bin),
        "--demo-fixture",
        "--backend", "cpu",
        "--verbose",
        "--smoke-layout",
    ]
    if has_dev_tools:
        smoke_cmd.append("--smoke-pins")
    smoke_cmd.extend(["--capture", str(jxl_path)])

    res_jxl = subprocess.run(
        smoke_cmd,
        capture_output=True,
        text=True,
        env=env,
        timeout=20,
    )
    assert res_jxl.returncode == 0, (
        f"Demo smoke + JXL capture failed ({res_jxl.returncode}):\nSTDOUT:\n{res_jxl.stdout}\nSTDERR:\n{res_jxl.stderr}"
    )
    assert "LAYOUT_SMOKE_JSON {\"ok\":true" in res_jxl.stdout, f"Missing LAYOUT_SMOKE_JSON ok:\n{res_jxl.stdout}"
    layout_line = next(
        (ln for ln in res_jxl.stdout.splitlines() if ln.startswith("LAYOUT_SMOKE_JSON ")),
        "",
    )
    layout_data = json.loads(layout_line.split(" ", 1)[1])
    for req_key in (
        "dsl_roundtrip_ok",
        "dsl_invalid_refused_ok",
        "skin_parse_ok",
        "hash_state_ok",
        "column_trade_ok",
        "ctrl_scroll_ok",
        "context_menu_ok",
        "zero_emdash_ok",
        "menu_actions_ok",
        "splitter_drag_ok",
        "col_resize_1to1_ok",
        "ghost_sb_cleared_ok",
        "tall_viewport_ok",
        "search_queue_isolated_ok",
        "unrated_stars_ok",
        "text_sharpness_hidpi_ok",
        "error_toast_persist_ok",
        "ext_manager_preferences_ok",
    ):
        assert layout_data.get(req_key) is True, f"Expected {req_key}=true in LAYOUT_SMOKE_JSON: {layout_data}"
    assert "startup:" in res_jxl.stderr and "optics=(gamma=1.60,contrast=0.35)" in res_jxl.stderr, (
        f"Expected --verbose startup diagnostics on stderr:\n{res_jxl.stderr}"
    )
    assert "muzaiten-umber: error [extension-catalogue-action]: Stream token expired (auth_expired)" in res_jxl.stderr, (
        f"Expected stderr error diagnostic from error toast check:\n{res_jxl.stderr}"
    )
    if has_dev_tools:
        assert "PINS_SMOKE_JSON {\"ok\":true" in res_jxl.stdout, f"Missing PINS_SMOKE_JSON ok:\n{res_jxl.stdout}"
        pins_line = next(
            (ln for ln in res_jxl.stdout.splitlines() if ln.startswith("PINS_SMOKE_JSON ")),
            "",
        )
        pins_data = json.loads(pins_line.split(" ", 1)[1])
        assert pins_data.get("card_key_swallow_ok") is True, f"Expected card_key_swallow_ok: {pins_data}"
        assert pins_data.get("f9_toggle_hide_ok") is True, f"Expected f9_toggle_hide_ok: {pins_data}"
    assert jxl_path.exists(), f"Missing JXL capture output: {jxl_path}"
    jxl_bytes = jxl_path.read_bytes()
    assert len(jxl_bytes) > 64 and is_valid_jxl(jxl_bytes), (
        f"Invalid JXL capture ({len(jxl_bytes)} bytes, magic={jxl_bytes[:12]!r})"
    )

    res_png = subprocess.run(
        [
            str(umber_bin),
            "--demo-fixture",
            "--backend", "cpu",
            "--capture", str(png_path),
        ],
        capture_output=True,
        text=True,
        env=env,
        timeout=20,
    )
    assert res_png.returncode == 0, (
        f"Demo PNG capture failed ({res_png.returncode}):\nSTDOUT:\n{res_png.stdout}\nSTDERR:\n{res_png.stderr}"
    )
    assert png_path.exists(), f"Missing PNG capture output: {png_path}"
    png_bytes = png_path.read_bytes()
    assert len(png_bytes) > 64 and is_valid_png(png_bytes), (
        f"Invalid PNG capture ({len(png_bytes)} bytes, magic={png_bytes[:8]!r})"
    )


def run_live_ipc_v2_check(umber_bin: Path, runtime_bin: Path, root: Path, env: dict[str, str], sock_path: Path) -> None:
    album_dir = root / "music" / "Miles Davis" / "Kind of Blue"
    album_dir.mkdir(parents=True, exist_ok=True)
    track1 = album_dir / "01 - So What.wav"
    track2 = album_dir / "02 - Blue in Green.wav"
    write_silent_wav(track1, duration_sec=8.0)
    write_silent_wav(track2, duration_sec=8.0)
    write_minimal_png(album_dir / "cover.png", 16, 16)

    rt_cmd = wrap_dbus([str(runtime_bin)])
    proc = subprocess.Popen(
        rt_cmd,
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        wait_for_runtime_ready(sock_path, proc, timeout=12.0)

        with UnixJsonClient(str(sock_path)) as cli:
            rep = cli.request({"command": "hello", "args": {
                "client_id": "witness-setup", "actor_id": "witness-setup", "access_tier": "admin"
            }})
            assert rep.get("ok") and rep.get("protocol_version", 1) >= 2, f"Expected IPC v2 runtime: {rep}"

            rep = cli.request({"command": "library-scan-start", "args": {"root": str(root / "music")}})
            assert rep.get("ok"), f"library-scan-start failed: {rep}"

            deadline = time.monotonic() + 8.0
            while time.monotonic() < deadline:
                st = cli.request({"command": "library-scan-status", "args": {}})
                if st.get("ok") and st.get("idle"):
                    break
                time.sleep(0.03)

            # Ensure tracks are in the active queue for playback/queue-jump/undo assertions.
            rep = cli.request({
                "command": "queue-replace",
                "actor_id": "witness-setup",
                "args": {"paths": [str(track1), str(track2)], "play": False},
            })
            assert rep.get("ok"), f"queue-replace failed: {rep}"

        live_jxl = root / "live-shot.jxl"
        res = subprocess.run(
            [
                str(umber_bin),
                "--backend", "cpu",
                "--no-start-runtime",
                "--verbose",
                "--smoke-ipc",
                "--capture", str(live_jxl),
            ],
            capture_output=True,
            text=True,
            env=env,
            timeout=20,
        )
        assert res.returncode == 0, (
            f"Live --smoke-ipc failed ({res.returncode}):\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}"
        )
        assert "SMOKE_IPC_OK" in res.stdout, f"Missing SMOKE_IPC_OK:\n{res.stdout}"
        assert "proto=2" in res.stdout, f"Expected proto=2 in SMOKE_IPC_OK:\n{res.stdout}"
        assert "lib_tracks=2" in res.stdout, f"Expected lib_tracks=2 in SMOKE_IPC_OK:\n{res.stdout}"
        assert "art_hit=1" in res.stdout, f"Expected art_hit=1 in SMOKE_IPC_OK:\n{res.stdout}"
        assert "startup:" in res.stderr and "ipc: send req=" in res.stderr and "ipc: reply ok req=" in res.stderr, (
            f"Expected --verbose startup & IPC diagnostics on stderr:\n{res.stderr}"
        )
        assert "muzaiten-umber: error [play-file]:" in res.stderr, (
            f"Expected stderr error diagnostic for failed play-file IPC reply:\n{res.stderr}"
        )
        assert live_jxl.exists() and is_valid_jxl(live_jxl.read_bytes()), "Invalid live JXL capture"

        # Verify runtime IPC v2 propagates playback failure / notice events on the "notices" domain.
        corrupt_wav = root / "corrupt-probe.wav"
        corrupt_wav.write_bytes(b"NOT_A_VALID_WAV_STREAM_PAYLOAD")
        with UnixJsonClient(str(sock_path)) as sub_cli:
            rep = sub_cli.request({"command": "hello", "args": {
                "client_id": "witness-notices", "actor_id": "witness-notices", "access_tier": "admin"
            }})
            assert rep.get("ok"), f"notice witness hello failed: {rep}"
            rep = sub_cli.request({"command": "subscribe", "args": {
                "domains": ["notices", "playback"]
            }})
            assert rep.get("ok"), f"notice witness subscribe failed: {rep}"
            _ = sub_cli.request({"command": "play-file", "args": {"path": str(corrupt_wav)}})
            notice_ev = sub_cli.read_event(
                lambda ev: ev.get("domain") == "notices" and ev.get("severity") == "error",
                timeout=6.0,
            )
            assert notice_ev is not None and notice_ev.get("message"), (
                f"Expected runtime error event on 'notices' domain after corrupt play-file; saw events={sub_cli.events}"
            )

        # Clean shutdown via admin IPC.
        try:
            with UnixJsonClient(str(sock_path), timeout=3.0) as cli:
                cli.request({"command": "hello", "args": {
                    "client_id": "witness-shutdown", "actor_id": "witness-shutdown", "access_tier": "admin"
                }})
                cli.request({"command": "runtime-shutdown", "args": {}})
        except (OSError, EOFError):
            pass
        proc.wait(timeout=8.0)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=4.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=4.0)


def main() -> int:
    if len(sys.argv) < 3:
        sys.stderr.write("Usage: check_umber_ipc.py <muzaiten-umber> <muzaiten-runtime>\n")
        return 2

    umber_bin = Path(sys.argv[1]).resolve()
    runtime_bin = Path(os.path.abspath(sys.argv[2]))
    assert umber_bin.is_file(), f"Missing muzaiten-umber executable: {umber_bin}"
    assert runtime_bin.is_file(), f"Missing muzaiten-runtime executable: {runtime_bin}"

    t0 = time.perf_counter()
    check_qt_free_elf(umber_bin)

    with tempfile.TemporaryDirectory(prefix="muzaiten-umber-witness-", ignore_cleanup_errors=True) as td:
        root = Path(td)
        env, _state_root, sock_path = isolated_env(root)
        run_demo_and_capture_checks(umber_bin, root, env)
        run_live_ipc_v2_check(umber_bin, runtime_bin, root, env, sock_path)

    elapsed = time.perf_counter() - t0
    print(f"UMBER_WITNESS_OK elapsed_s={elapsed:.2f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
