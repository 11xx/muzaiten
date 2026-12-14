"""End-to-end witness for Muzaiten Stage 0B-2:
- `muzaiten runtime start` (idempotent + wait for readiness)
- `muzaiten-qt-fixture` remote-attach mode (auto-attach, --attach-runtime, --runtime-socket, --start-runtime)
- Desktop-vs-profile lock separation (desktop.lock vs muzaiten.lock) and honest raiseRunningInstance
- Second desktop raising the first remote-attached GUI via desktop.sock
- Live transport/queue/repeat/shuffle/volume/undo/search/diagnostics through attached runtime
- Detaching desktop via DesktopControl quit while leaving muzaiten-runtime alive
- Zero Qt6Widgets/Qt6Gui/Qt6Multimedia DT_NEEDED in muzaiten-runtime
- Zero em-dashes in CLI/UI help and error messages
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import socket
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
            return line
        finally:
            if timeout is not None:
                self.sock.settimeout(prev_timeout)

    def request(self, payload: dict, timeout: float = 10.0) -> dict:
        self.send(payload)
        deadline = time.monotonic() + timeout
        while True:
            remaining = max(0.05, deadline - time.monotonic())
            line = self._read_line(timeout=remaining)
            msg = json.loads(line.decode("utf-8"))
            if "ok" in msg:
                return msg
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


def make_silent_wav(path: Path, duration_sec: float = 6.0, rate: int = 44100) -> None:
    frames = int(duration_sec * rate)
    with wave.open(str(path), "wb") as wf:
        wf.setnchannels(1)
        wf.setsampwidth(2)
        wf.setframerate(rate)
        wf.writeframes(b"\x00\x00" * frames)


def check_readelf_no_gui(runtime_bin: Path) -> None:
    readelf = shutil.which("readelf")
    assert readelf, "readelf is required to verify zero Qt6Widgets/Qt6Gui linkage"
    res = subprocess.run([readelf, "-d", str(runtime_bin)], check=True, capture_output=True, text=True, timeout=15)
    needed_count = 0
    for line in res.stdout.splitlines():
        if "(NEEDED)" in line:
            needed_count += 1
            lower = line.lower()
            assert "libqt6widgets" not in lower, f"Forbidden Qt6Widgets dependency: {line}"
            assert "libqt6gui" not in lower, f"Forbidden Qt6Gui dependency: {line}"
            assert "libqt6multimedia" not in lower, f"Forbidden Qt6Multimedia dependency: {line}"
    assert needed_count > 0, "Expected non-empty DT_NEEDED list from readelf -d"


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


def run_cli(cli_bin: Path, env: dict[str, str], *args: str, timeout: float = 20.0) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        [str(cli_bin), *args],
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


def main() -> int:
    if len(sys.argv) < 4:
        sys.exit("Usage: check_desktop_remote_attach.py <muzaiten-runtime-bin> <muzaiten-qt-fixture-bin> <muzaiten-cli-bin>")
    runtime_bin = Path(os.path.abspath(sys.argv[1]))
    assert runtime_bin.exists(), f"Missing muzaiten-runtime executable: {runtime_bin}"
    desktop_bin = Path(sys.argv[2]).resolve(strict=True)
    cli_bin = Path(sys.argv[3]).resolve(strict=True)

    # Ensure the entire test runs inside a private D-Bus session if one was not
    # already supplied by tools/test-session.
    in_test_session = (os.getenv("HOME") == "/tmp/home" and os.getenv("MUZAITEN_STATE_ROOT") == "/tmp/profile")
    if not in_test_session and os.getenv("MUZAITEN_REMOTE_ATTACH_WRAPPED") != "1" and shutil.which("dbus-run-session"):
        wrapped_env = dict(os.environ, MUZAITEN_REMOTE_ATTACH_WRAPPED="1")
        res = subprocess.run(
            ["dbus-run-session", "--", sys.executable, "-IB", __file__, str(runtime_bin), str(desktop_bin), str(cli_bin)],
            env=wrapped_env,
        )
        return res.returncode

    # 1. Confirm headless binary still has zero Qt6Widgets/Qt6Gui/Qt6Multimedia DT_NEEDED.
    check_readelf_no_gui(runtime_bin)

    with tempfile.TemporaryDirectory(prefix="muzaiten-stage0b2-") as tmp:
        root = Path(tmp).resolve()
        env, state_root, runtime_sock = isolated_env(root)
        music_dir = root / "music"
        music_dir.mkdir(parents=True, exist_ok=True)
        wav_a = music_dir / "alpha.wav"
        wav_b = music_dir / "beta.wav"
        make_silent_wav(wav_a)
        make_silent_wav(wav_b)

        try:
            # 2. Verify help output has new flags and zero em-dashes.
            for cmd in (
                [str(desktop_bin), "--help"],
                [str(cli_bin), "gui", "--help"],
                [str(cli_bin), "--help"],
            ):
                h = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=10)
                assert h.returncode == 0, (cmd, h.stdout, h.stderr)
                assert "\u2014" not in h.stdout and "\u2014" not in h.stderr, f"Em-dash found in {cmd}"
            desktop_help = subprocess.run([str(desktop_bin), "--help"], env=env, capture_output=True, text=True, timeout=10)
            assert "--attach-runtime" in desktop_help.stdout
            assert "--runtime-socket" in desktop_help.stdout
            assert "--start-runtime" in desktop_help.stdout

            # 3. Verify --attach-runtime fails cleanly when no runtime is listening.
            missing = subprocess.run(
                [str(desktop_bin), "--state-root", str(state_root), "--attach-runtime"],
                env=env, capture_output=True, text=True, timeout=15,
            )
            assert missing.returncode != 0, missing
            assert "muzaiten runtime start" in missing.stderr, missing.stderr
            assert "\u2014" not in missing.stderr, missing.stderr

            # 4. Start headless muzaiten-runtime via `muzaiten runtime start --wait --json`.
            start_res = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "start", "--wait")
            assert start_res.returncode == 0, (start_res.returncode, start_res.stdout, start_res.stderr)
            start_json = json.loads(start_res.stdout)
            assert start_json.get("ok") is True, start_json
            assert start_json.get("started") is True, start_json
            assert start_json.get("already_running") is False, start_json
            assert start_json.get("headless") is True, start_json
            assert start_json.get("startup_complete") is True, start_json
            assert start_json.get("runtime_socket") == str(runtime_sock), start_json
            runtime_pid = int(start_json["pid"])
            runtime_incarnation = int(start_json["incarnation"])

            # Idempotent second `muzaiten runtime start` reports already_running.
            start_again = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "start")
            assert start_again.returncode == 0, start_again
            again_json = json.loads(start_again.stdout)
            assert again_json.get("ok") is True and again_json.get("started") is False and again_json.get("already_running") is True, again_json
            assert int(again_json["pid"]) == runtime_pid, again_json

            # `muzaiten runtime status` confirms live headless runtime.
            status_res = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "status")
            assert status_res.returncode == 0, status_res
            status_json = json.loads(status_res.stdout)
            assert status_json.get("ok") is True and status_json.get("headless") is True and int(status_json["pid"]) == runtime_pid, status_json

            # 5. Direct `raise` to headless muzaiten-runtime returns coded error headless-runtime.
            with UnixJsonClient(str(runtime_sock)) as raw:
                raise_rep = raw.request({"command": "raise"})
                assert raise_rep.get("ok") is False, raise_rep
                assert raise_rep.get("code") == "headless-runtime", raise_rep

                # 6. Verify repeat & shuffle IPC commands (valid, invalid, diagnostic-tier denied, delta broadcast).
                sub_rep = raw.request({"command": "subscribe", "args": {"domains": ["playback", "queue"]}})
                assert sub_rep.get("ok") is True, sub_rep

                for mode in ("one", "all", "off"):
                    r = raw.request({"command": "repeat", "args": {"mode": mode}})
                    assert r.get("ok") is True, r
                    assert r["status"]["playback"]["repeat"] == mode, r
                ev = raw.wait_event(lambda e: e.get("type") == "delta" and e.get("domain") == "playback")
                assert "status" in ev, ev

                for mode in ("queue", "library", "radio", "off"):
                    r = raw.request({"command": "shuffle", "args": {"mode": mode}})
                    assert r.get("ok") is True, r
                    assert r["status"]["playback"]["shuffle"] == mode, r

                bad_r = raw.request({"command": "repeat", "args": {"mode": "invalid"}})
                assert bad_r.get("ok") is False and bad_r.get("code") == "invalid-mode", bad_r
                bad_s = raw.request({"command": "shuffle", "args": {"mode": "invalid"}})
                assert bad_s.get("ok") is False and bad_s.get("code") == "invalid-mode", bad_s

            with UnixJsonClient(str(runtime_sock)) as diag:
                hello_diag = diag.request({"command": "hello", "args": {"client_id": "diag-ro", "access_tier": "diagnostic"}})
                assert hello_diag.get("ok") is True, hello_diag
                deny_r = diag.request({"command": "repeat", "args": {"mode": "one"}})
                assert deny_r.get("ok") is False and deny_r.get("code") == "unauthorized-tier", deny_r
                deny_s = diag.request({"command": "shuffle", "args": {"mode": "queue"}})
                assert deny_s.get("ok") is False and deny_s.get("code") == "unauthorized-tier", deny_s

            # 7. Launch muzaiten-qt-fixture --startup-probe in auto-attach, --attach-runtime --input, and --runtime-socket modes.
            for label, extra_args in (
                ("auto-attach", ["--startup-probe"]),
                ("explicit-attach-input", ["--attach-runtime", "--startup-probe", "--input"]),
                ("explicit-socket", ["--runtime-socket", str(runtime_sock), "--startup-probe"]),
            ):
                probe = subprocess.run(
                    [str(desktop_bin), "--state-root", str(state_root), *extra_args],
                    env=env, capture_output=True, text=True, timeout=30,
                )
                assert probe.returncode == 0, (label, probe.returncode, probe.stdout, probe.stderr)
                assert "raised its window" not in probe.stderr and "raised its window" not in probe.stdout, (label, probe.stdout, probe.stderr)
                assert "profile.lock" not in probe.stderr and "muzaiten.lock" not in probe.stderr, (label, probe.stderr)
                report = json.loads(probe.stdout.strip())
                assert report.get("ok") is True, (label, report)
                assert report.get("remote_runtime") is True, (label, report)
                phases = {row["phase"] for row in report["phases"] if row.get("ok")}
                assert {"runtime_ready", "first_frame", "frame_event_loop_ready"}.issubset(phases), (label, phases)
                if "--input" in extra_args:
                    assert "first_input_handled" in phases, (label, phases)

            # Confirm runtime survived all three probes untouched.
            after_probes = json.loads(run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "status").stdout)
            assert after_probes.get("ok") is True and int(after_probes["pid"]) == runtime_pid, after_probes

            # 8. Launch persistent remote-attached muzaiten-qt-fixture (auto-attach!) and exercise DesktopControl,
            #    second-instance raising, live mutations, and detach-without-kill.
            desktop_log = root / "desktop.log"
            with desktop_log.open("wb") as log_f:
                desktop_proc = subprocess.Popen(
                    [str(desktop_bin), "--state-root", str(state_root), "--no-tray"],
                    env=env, stdout=log_f, stderr=log_f,
                )
                try:
                    inst_res = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "instance", "--wait", "--timeout", "15000")
                    assert inst_res.returncode == 0, (inst_res.returncode, inst_res.stdout, inst_res.stderr)
                    inst = json.loads(inst_res.stdout)
                    assert inst.get("ok") is True, inst
                    assert inst.get("remote_runtime") is True, inst
                    assert inst.get("runtime_socket") == str(runtime_sock), inst
                    assert int(inst["pid"]) == desktop_proc.pid, inst
                    assert int(inst["pid"]) != runtime_pid, inst

                    startup_res = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "startup", "--wait", "runtime_ready", "--timeout", "15000")
                    assert startup_res.returncode == 0, (startup_res.stdout, startup_res.stderr)

                    ui_res = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "ui", "state")
                    assert ui_res.returncode == 0, (ui_res.stdout, ui_res.stderr)
                    ui = json.loads(ui_res.stdout)
                    assert ui.get("ok") is True, ui
                    assert ui.get("remote_runtime") is True, ui
                    assert ui.get("connection_state") == "ready", ui
                    assert ui.get("section") == "queue", ui
                    assert ui.get("window_visible") is True, ui

                    # Navigate across Search, Diagnostics, and back to Queue.
                    for target in ("search", "diagnostics", "queue"):
                        nav = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "navigate", target, "--wait", "--timeout", "10000")
                        assert nav.returncode == 0, (target, nav.stdout, nav.stderr)
                        nav_json = json.loads(nav.stdout)
                        assert nav_json.get("ok") is True and nav_json.get("ready") is True, (target, nav_json)

                    # 9. Launch a SECOND muzaiten-qt-fixture while the first remote-attached desktop is alive:
                    #    must raise the first GUI via desktop.sock and exit 0!
                    second = subprocess.run(
                        [str(desktop_bin), "--state-root", str(state_root)],
                        # The raise acknowledgement is a Qt info message, which can go to the journal.
                        env=dict(env, QT_FORCE_STDERR_LOGGING="1"),
                        capture_output=True, text=True, timeout=15,
                    )
                    assert second.returncode == 0, (second.returncode, second.stdout, second.stderr)
                    assert "raised its window" in second.stderr, (second.stdout, second.stderr)
                    assert desktop_proc.poll() is None, "First remote desktop must still be running"

                    # Second launch with MUZAITEN_REFUSE_SECOND_INSTANCE=1 must fail cleanly.
                    refused_env = dict(env, MUZAITEN_REFUSE_SECOND_INSTANCE="1")
                    refused = subprocess.run(
                        [str(desktop_bin), "--state-root", str(state_root)],
                        env=refused_env, capture_output=True, text=True, timeout=15,
                    )
                    assert refused.returncode != 0, refused

                    # 10. Exercise live transport/queue/repeat/shuffle/volume/undo/search/diagnostics
                    #     and verify the remote-attached desktop reflects live updates!
                    enq = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "enqueue", str(wav_a), str(wav_b))
                    assert enq.returncode == 0, (enq.stdout, enq.stderr)

                    rep_cli = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "repeat", "all")
                    assert rep_cli.returncode == 0, rep_cli
                    shuf_cli = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "shuffle", "queue")
                    assert shuf_cli.returncode == 0, shuf_cli
                    vol_cli = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "volume", "65")
                    assert vol_cli.returncode == 0, vol_cli

                    # Verify remote desktop UI converged to live runtime state via IPC events.
                    deadline = time.monotonic() + 5.0
                    converged = False
                    last_ui = {}
                    while time.monotonic() < deadline:
                        last_ui = json.loads(run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "ui", "state").stdout)
                        if (last_ui.get("queue_total_count") == 2
                                and last_ui.get("repeat") == "all"
                                and last_ui.get("shuffle") == "queue"):
                            converged = True
                            break
                        time.sleep(0.05)
                    assert converged, f"Remote desktop did not reflect live runtime updates: {last_ui}"

                    # Exercise queue-undo, search, and ipc-diagnostics over runtime socket.
                    with UnixJsonClient(str(runtime_sock)) as ctrl:
                        assert ctrl.request({"command": "hello", "args": {"client_id": "e2e-actor", "access_tier": "administrative"}}).get("ok") is True
                        app = ctrl.request({"command": "queue-append", "args": {"paths": [str(wav_a)]}})
                        assert app.get("ok") is True and app.get("added") == 1, app
                        undo = ctrl.request({"command": "queue-undo"})
                        assert undo.get("ok") is True and undo.get("applied") is True, undo
                        search = ctrl.request({"command": "search", "args": {"query": "alpha"}})
                        assert search.get("ok") is True and "results" in search, search
                        diag = ctrl.request({"command": "ipc-diagnostics"})
                        assert diag.get("ok") is True and diag["ipc"]["connected_clients"] >= 2, diag

                    # 11. Quit muzaiten-qt-fixture via DesktopControl and verify muzaiten-runtime stays alive!
                    quit_res = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "quit", "--wait", "--timeout", "15000")
                    assert quit_res.returncode == 0, (quit_res.returncode, quit_res.stdout, quit_res.stderr)
                    quit_json = json.loads(quit_res.stdout)
                    assert quit_json.get("ok") is True and quit_json.get("exited") is True and quit_json.get("exit_code") == 0, quit_json
                    desktop_proc.wait(timeout=10)
                finally:
                    if desktop_proc.poll() is None:
                        desktop_proc.terminate()
                        try:
                            desktop_proc.wait(timeout=5)
                        except subprocess.TimeoutExpired:
                            desktop_proc.kill()
                            desktop_proc.wait(timeout=5)

            # Confirm muzaiten-runtime is STILL alive and healthy with same PID & incarnation!
            still_alive = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "status")
            assert still_alive.returncode == 0, (still_alive.stdout, still_alive.stderr)
            alive_json = json.loads(still_alive.stdout)
            assert alive_json.get("ok") is True, alive_json
            assert int(alive_json["pid"]) == runtime_pid, alive_json
            assert int(alive_json["incarnation"]) == runtime_incarnation, alive_json

            # 12. Cleanly stop muzaiten-runtime via `muzaiten runtime stop --wait --json`.
            stop_res = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "stop", "--wait", "--timeout", "15000")
            assert stop_res.returncode == 0, (stop_res.returncode, stop_res.stdout, stop_res.stderr)
            stop_json = json.loads(stop_res.stdout)
            assert stop_json.get("ok") is True and stop_json.get("drained") is True and stop_json.get("exited") is True, stop_json

            # 13. Verify `--attach-runtime --start-runtime --startup-probe` auto-starts a detached runtime and leaves it running.
            auto_start_probe = subprocess.run(
                [str(desktop_bin), "--state-root", str(state_root), "--attach-runtime", "--start-runtime", "--startup-probe"],
                env=env, capture_output=True, text=True, timeout=30,
            )
            assert auto_start_probe.returncode == 0, (auto_start_probe.returncode, auto_start_probe.stdout, auto_start_probe.stderr)
            auto_json = json.loads(auto_start_probe.stdout.strip())
            assert auto_json.get("ok") is True and auto_json.get("remote_runtime") is True, auto_json

            started_status = run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "status")
            assert started_status.returncode == 0, started_status
            assert json.loads(started_status.stdout).get("headless") is True
        finally:
            # Always clean up any running runtime in the isolated temp dir.
            run_cli(cli_bin, env, "--state-root", str(state_root), "--json", "runtime", "stop", "--wait", "--timeout", "10000")

    print("PASS: Stage 0B-2 remote-attach E2E witness verified.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
