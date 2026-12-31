"""Exercise an Umber binary and runtime under a fresh Xvfb display and bus.

Run with python3 tests/check_umber_activation.py UMBER RUNTIME [QT_DESKTOP].
Requires python-xlib, dbus-python, PyGObject and an sd-bus-enabled Umber.
"""
import hashlib
import importlib.util
import json
import os
import shutil
from pathlib import Path
import socket
import subprocess as sp
import sys
import tempfile
import time


def isolated():
    missing = [name for name in ("dbus", "gi", "Xlib") if importlib.util.find_spec(name) is None]
    if missing:
        print("skipped: no Python module", *missing)
        sys.exit(77)
    cache = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "muzaiten"
    cache.mkdir(parents=True, exist_ok=True)
    binaries = [str(Path(arg).absolute()) for arg in sys.argv[1:]]
    with tempfile.TemporaryDirectory(dir=cache, prefix="activation-") as scratch:
        base = Path(scratch)
        for name in ("home", "run", "tmp"):
            (base / name).mkdir(mode=0o700)
        cli = Path(binaries[1]).with_name("muzaiten")
        if cli.is_file():
            (base / "muzaiten").symlink_to(cli)
        env = dict(PATH=f"{base}:/usr/bin:/bin", LANG="C.UTF-8", HOME=str(base / "home"),
                   TMPDIR=str(base / "tmp"), XDG_RUNTIME_DIR=str(base / "run"),
                   XDG_CONFIG_HOME=str(base / "config"), XDG_DATA_HOME=str(base / "data"),
                   XDG_STATE_HOME=str(base / "state"), XDG_CACHE_HOME=str(base / "cache"),
                   MUZAITEN_STATE_ROOT=str(base / "profile"), MUZAITEN_AUDIO_SINK="fakesink",
                   MUZAITEN_DEMO_SILENT_AUDIO="1", QT_QPA_PLATFORM="offscreen",
                   SDL_VIDEO_DRIVER="x11", SDL_RENDER_DRIVER="software", SDL_AUDIO_DRIVER="dummy", LIBGL_ALWAYS_SOFTWARE="1")
        sp.run(["xvfb-run", "-a", "-s", "-screen 0 1600x1000x24 -nolisten tcp -extension GLX",
                "dbus-run-session", "--", sys.executable, str(Path(__file__).absolute()),
                "--private", *binaries], cwd=base, env=env, check=True)


def exercise(umber, runtime, qt=None):
    import dbus
    import dbus.service
    import dbus.mainloop.glib
    from gi.repository import GLib
    from Xlib import X, Xatom, Xutil, display, error, protocol

    assert Path(os.environ["MUZAITEN_STATE_ROOT"]) == Path.cwd() / "profile"
    assert Path(os.environ["XDG_RUNTIME_DIR"]) == Path.cwd() / "run"

    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    service = "org.kde.StatusNotifierWatcher"

    class Watcher(dbus.service.Object):
        registered = False

        @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ss", out_signature="v")
        def Get(self, interface, name):
            assert interface == service and name == "IsStatusNotifierHostRegistered"
            return dbus.Boolean(True)

        @dbus.service.method(service, in_signature="s", out_signature="")
        def RegisterStatusNotifierItem(self, item):
            self.registered = True

    watcher = Watcher(dbus.service.BusName(service, bus=dbus.SessionBus()), "/StatusNotifierWatcher")
    d = display.Display()
    root = d.screen().root
    root.change_attributes(event_mask=X.SubstructureNotifyMask)
    wm = d.intern_atom("_NET_SUPPORTING_WM_CHECK")
    root.change_property(wm, Xatom.WINDOW, 32, [root.id])
    root.change_property(d.intern_atom("_NET_SUPPORTED"), Xatom.ATOM, 32,
                         [d.intern_atom(n) for n in ("_NET_ACTIVE_WINDOW", "_NET_WM_STATE",
                                                     "_NET_WM_STATE_HIDDEN")])
    d.sync()
    profile = Path(os.environ["MUZAITEN_STATE_ROOT"])
    state = str(profile / "state").encode()
    run = Path(os.environ["XDG_RUNTIME_DIR"])
    control = run / ("mzt-ctl-" + hashlib.sha256(state).hexdigest()[:24])
    sock = run / ("muzaiten-" + hashlib.sha1(state).hexdigest()[:8] + ".sock")
    lock = profile / "state/desktop.lock"
    procs = []
    gui = [umber, "--backend", "cpu"]

    def launch(args=gui, **extra):
        p = sp.Popen(args, env=os.environ | extra)
        procs.append(p)
        return p

    def wait(predicate, label):
        until = time.monotonic() + 12
        while time.monotonic() < until:
            GLib.MainContext.default().iteration(False)
            if predicate():
                return
            time.sleep(0.02)
        raise AssertionError(label)

    def stop(p):
        if p.poll() is None:
            p.terminate()
            try:
                p.wait(6)
            except sp.TimeoutExpired:
                p.kill()
                p.wait()

    def windows():
        result = []
        for w in root.query_tree().children:
            try:
                if w.get_attributes().map_state == X.IsViewable and w.get_wm_name() == "Muzaiten":
                    result.append(w)
            except error.BadWindow:
                continue
        return result

    def visible(p):
        wins = windows()
        if len(wins) != 1:
            return False
        try:
            pid = wins[0].get_full_property(d.intern_atom("_NET_WM_PID"), Xatom.CARDINAL)
            return pid is not None and pid.value[0] == p.pid
        except error.BadWindow:
            return False

    def request(path, command, **kwargs):
        with socket.socket(socket.AF_UNIX) as client:
            client.settimeout(3)
            client.connect(str(path))
            client.sendall(json.dumps(dict(command=command, **kwargs)).encode() + b"\n")
            return json.loads(client.makefile("rb").readline())

    def second(code=0, args=gui, **extra):
        p = launch(args, **extra)
        wait(lambda: p.poll() is not None, "second launch stayed open")
        assert p.returncode == code, (p.returncode, code)

    try:
        daemon = launch([runtime])
        wait(sock.is_socket, "headless runtime")
        assert request(sock, "runtime-info")["pid"] == daemon.pid
        assert not control.exists()
        owner = launch()
        wait(lambda: watcher.registered and len(windows()) == 1, "registered tray and window")
        assert int(lock.read_text().splitlines()[0]) == owner.pid
        second()
        second(args=gui + ["--no-start-runtime", "--state-dir", str(profile / "state")])
        assert request(sock, "runtime-info")["connected_clients"] == 2
        wait(lambda: visible(owner), "original desktop")
        window, = windows()
        window.send_event(protocol.event.ClientMessage(
            window=window, client_type=d.intern_atom("WM_PROTOCOLS"),
            data=(32, [d.intern_atom("WM_DELETE_WINDOW"), X.CurrentTime, 0, 0, 0])))
        d.sync()
        wait(lambda: not windows(), "tray hide")
        second(1, MUZAITEN_REFUSE_SECOND_INSTANCE="1")
        second(1, MUZAITEN_STORE_GENERATION="localgen_01jf64mth3e8096hxsw7fp9j3r")
        second(1, MUZAITEN_STORE_GENERATION="selected")
        assert request(control, "raise", args={"store_generation": "wrong"})["code"] == "wrong-generation"
        assert request(control, "raise", args={"tier": "diagnostic"})["ok"] is False
        assert request(control, "quit")["ok"] is False
        assert not windows() and owner.poll() is None
        with socket.socket(socket.AF_UNIX) as partial:
            partial.connect(str(control))
            partial.sendall(b'{"command":')
            second()
        wait(lambda: visible(owner), "tray restore")

        # Xvfb has no window manager. Publish the iconic state and unmap as a WM would.
        # SDL may replace the native window during its first CPU presentation.
        time.sleep(0.5)
        window, = windows()
        while d.pending_events():
            d.next_event()
        window.set_wm_state(state=Xutil.IconicState, icon=X.NONE)
        window.change_property(d.intern_atom("_NET_WM_STATE"), Xatom.ATOM, 32,
                               [d.intern_atom("_NET_WM_STATE_HIDDEN")])
        window.unmap()
        d.sync()
        wait(lambda: not windows(), "minimize")
        # A control round trip lets the owner drain the WM events first.
        assert request(control, "quit")["ok"] is False
        second()
        activated = False
        while d.pending_events():
            ev = d.next_event()
            if ev.type == X.ClientMessage and ev.client_type == d.intern_atom("_NET_ACTIVE_WINDOW"):
                activated |= ev.window == window
        assert activated
        wait(lambda: windows() == [window], "minimized restore")
        window.set_wm_state(state=Xutil.NormalState, icon=X.NONE)
        window.delete_property(d.intern_atom("_NET_WM_STATE"))
        d.sync()
        print("PASS visible, refusal, generation, partial, tray and iconic restore", flush=True)

        explicit = launch(gui + ["--socket", str(sock), "--no-tray"])
        other = launch(gui + ["--state-root", str(profile.parent / "other"),
                              "--no-start-runtime", "--no-tray"])
        wait(lambda: len(windows()) == 3, "explicit client and separate profile")
        second()
        wait(lambda: len(windows()) == 3, "independent windows after raise")
        stop(explicit)
        stop(other)
        headless = launch(gui + ["--no-tray"], SDL_VIDEO_DRIVER="dummy")
        wait(lambda: request(sock, "runtime-info")["connected_clients"] >= 3, "dummy client")
        assert headless.poll() is None
        stop(headless)
        assert int(lock.read_text().splitlines()[0]) == owner.pid
        print("PASS explicit client, different profile and dummy video", flush=True)

        if qt:
            second(args=[qt, "--no-tray"])
            assert int(lock.read_text().splitlines()[0]) == owner.pid
            stop(owner)
            assert not lock.exists() and not control.exists()
            desktop = launch([qt, "--no-tray"])
            wait(control.is_socket, "Qt ownership")
            second()
            second(1, MUZAITEN_REFUSE_SECOND_INSTANCE="1")
            assert desktop.poll() is None and not windows()
            stop(desktop)
            owner = launch()
            wait(lambda: len(windows()) == 1 and control.is_socket(), "Umber after Qt")
            print("PASS Qt to Umber and Umber to Qt", flush=True)

        owner.kill()
        owner.wait()
        assert lock.exists() and control.is_socket()
        racers = [launch(gui + ["--no-tray"]) for _ in range(6)]
        wait(lambda: sum(p.poll() is None for p in racers) == 1, "parallel startup")
        assert sorted(p.returncode for p in racers if p.returncode is not None) == [0] * 5
        winner, = [p for p in racers if p.poll() is None]
        wait(lambda: visible(winner), "one winning window")
        assert int(lock.read_text().splitlines()[0]) == winner.pid
        stop(winner)
        assert not lock.exists() and not control.exists()
        assert request(sock, "runtime-info")["pid"] == daemon.pid
        print("PASS crash recovery, concurrent starts, cleanup, same headless runtime", flush=True)

        control.write_text("preserve")
        second(1)
        assert control.read_text() == "preserve" and not lock.exists()
        control.unlink()
        with socket.socket(socket.AF_UNIX) as live:
            live.bind(str(control))
            live.listen()
            original = control.stat().st_ino
            second(1)
            assert control.stat().st_ino == original and not lock.exists()
        print("PASS unrelated file and live socket preserved", flush=True)

        control.unlink()
        stop(daemon)
        wait(lambda: not sock.exists(), "headless runtime stopped")
        # Hold the actual runtime before exec. A visible desktop must answer
        # inspection while the Library and the tray are still pending.
        with tempfile.TemporaryDirectory(dir=run) as temp:
            stage = Path(temp)
            client = stage / "muzaiten-umber"
            shutil.copy(umber, client)
            wrapper = stage / "muzaiten-runtime"
            wrapper.write_text(
                "#!/usr/bin/python3\n"
                "import os, pathlib, sys, time\n"
                "base = pathlib.Path(__file__).parent\n"
                "(base / 'child').write_text(str(os.getpid()))\n"
                "deadline = time.monotonic() + 15\n"
                "while not (base / 'release').exists():\n"
                "    if time.monotonic() >= deadline or not base.exists(): sys.exit(2)\n"
                "    time.sleep(.01)\n"
                f"os.execv({runtime!r}, [{runtime!r}, *sys.argv[1:]])\n")
            wrapper.chmod(0o700)
            agent = run / "inspect.sock"
            stalled = [str(client), "--backend", "cpu", "--no-tray", "--protocol", str(agent)]

            def inspect():
                with socket.socket(socket.AF_UNIX) as peer:
                    peer.settimeout(3)
                    peer.connect(str(agent))
                    peer.sendall(b'{"id":1,"op":"inspect.tree"}\n')
                    return json.loads(peer.makefile("rb").readline())["result"]["nodes"]

            for cancel in (True, False):
                child = stage / "child"
                window = launch(stalled)
                wait(lambda: child.exists() and visible(window) and agent.is_socket(), "desktop before runtime")
                assert inspect() and not sock.exists()
                pid = int(child.read_text())
                if not cancel:
                    (stage / "release").touch()
                    wait(sock.is_socket, "owned runtime")
                    wait(lambda: request(sock, "runtime-info").get("startup_complete"), "owned readiness")
                    assert request(sock, "runtime-info")["pid"] == pid
                    assert inspect()
                stop(window)
                assert window.returncode == 0 and not Path(f"/proc/{pid}").exists()
                assert not control.exists() and not lock.exists() and not sock.exists()
                child.unlink()
            print("PASS inspection during startup, early close and owned restart", flush=True)

        if qt:
            desktop = launch([qt, "--no-tray"])
            wait(control.is_socket, "in-process Qt desktop")
            second()
            assert desktop.poll() is None and not windows()
            print("PASS in-process Qt owner", flush=True)
    finally:
        for proc in reversed(procs):
            stop(proc)
        d.close()


if __name__ == "__main__":
    if sys.argv[1:2] == ["--private"]:
        exercise(*sys.argv[2:])
    else:
        isolated()
