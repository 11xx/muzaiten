"""Check that an Umber window and its runtime recover from losing each other.

Run in tools/test-session BUILD xvfb-run -a python3 -IB tests/check_umber_link.py ABSOLUTE_CLI [CASE...].
Needs python-xlib, dbus-python and PyGObject, and an sd-bus-enabled Umber.
"""
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess as sp
import sys
import tempfile
import threading
import time

try:
    import dbus
    import dbus.mainloop.glib
    import dbus.service
    from gi.repository import GLib
    from Xlib import X, XK, display, error, protocol
    from Xlib.ext import xtest
except ImportError as missing:
    print("SKIP", missing)
    sys.exit(77)

WATCHER = "org.kde.StatusNotifierWatcher"


def owner(connection, sender):
    return connection.call_blocking(dbus.BUS_DAEMON_NAME, dbus.BUS_DAEMON_PATH, dbus.BUS_DAEMON_IFACE,
                                    "GetConnectionUnixProcessID", "s", (sender,))


class Watcher(dbus.service.Object):
    @dbus.service.method("org.freedesktop.DBus.Properties", in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        return dbus.Boolean(True)

    @dbus.service.method(WATCHER, in_signature="s", out_signature="", sender_keyword="sender")
    def RegisterStatusNotifierItem(self, item, sender=None):
        # An earlier window's request can still wait here when the next one starts.
        try:
            self.owners.add(owner(self.connection, sender))
        except dbus.DBusException:
            pass  # That window is gone.


class Session:
    def __init__(self, cli):
        self.cli = Path(cli).absolute()
        self.umber = self.cli.with_name("muzaiten-umber")
        self.runtime = self.cli.with_name("muzaiten-runtime")
        profile = Path(os.environ["MUZAITEN_STATE_ROOT"])
        run = Path(os.environ["XDG_RUNTIME_DIR"])
        state = str(profile / "state").encode()
        self.control = run / ("mzt-ctl-" + hashlib.sha256(state).hexdigest()[:24])
        self.sock = run / ("muzaiten-" + hashlib.sha1(state).hexdigest()[:8] + ".sock")
        self.lock = profile / "state/desktop.lock"
        self.profile_lock = profile / "state/muzaiten.lock"
        self.display = display.Display()
        self.root = self.display.screen().root
        self.watcher = Watcher(dbus.service.BusName(WATCHER, bus=dbus.SessionBus()), "/StatusNotifierWatcher")
        self.watcher.owners = set()
        self.procs = []

    def launch(self, *args, **extra):
        proc = sp.Popen([str(a) for a in args], stderr=sp.PIPE, text=True, env=os.environ | extra)
        self.procs.append(proc)
        return proc

    def window(self, *args):
        return self.launch(self.umber, "--backend", "cpu", *args)

    def until(self, predicate, label, seconds=12):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            GLib.MainContext.default().iteration(False)
            value = predicate()
            if value:
                return value
            time.sleep(0.02)
        raise AssertionError(label)

    def request(self, path, command, **args):
        try:
            with socket.socket(socket.AF_UNIX) as peer:
                peer.settimeout(3)
                peer.connect(str(path))
                peer.sendall(json.dumps({"command": command, "args": args}).encode() + b"\n")
                return json.loads(peer.makefile("rb").readline() or b"{}")
        except (OSError, ValueError):
            return {}

    def runtime_pid(self):
        info = self.request(self.sock, "runtime-info")
        return info.get("pid") if info.get("startup_complete") else None

    def shown(self):
        found = []
        for w in self.root.query_tree().children:
            try:
                if w.get_attributes().map_state == X.IsViewable and w.get_wm_name() == "Muzaiten":
                    found.append(w)
            except error.BadWindow:
                continue
        return found

    def keys(self, *names):
        window, = self.shown()
        window.set_input_focus(X.RevertToParent, X.CurrentTime)
        self.display.sync()
        # Send the base keycode directly. Some xdotool versions add Alt to F10.
        for name in names:
            code = self.display.keysym_to_keycode(XK.string_to_keysym(name))
            assert code and self.display.keycode_to_keysym(code, 0) == XK.string_to_keysym(name), name
            xtest.fake_input(self.display, X.KeyPress, code)
            xtest.fake_input(self.display, X.KeyRelease, code)
            self.display.sync()

    def close_window(self, first=None):
        state = self.lock.parent / "umber/session.state"
        if first is None:
            first = not state.exists() or "tray_explained=1" not in state.read_text()
        window, = self.shown()
        atom = self.display.intern_atom
        window.send_event(protocol.event.ClientMessage(
            window=window, client_type=atom("WM_PROTOCOLS"),
            data=(32, [atom("WM_DELETE_WINDOW"), X.CurrentTime, 0, 0, 0])))
        self.display.sync()
        if first:
            self.until(lambda: self.request(self.control, "ui-state", timeout_ms=1000).get("overlay_active"),
                       "first Close hid without an explanation", 3)
            self.keys("Return")
        self.until(lambda: not self.shown(), "window did not hide to the tray", 3)
        assert "tray_explained=1" in state.read_text()

    def ready(self, proc):
        """The window is up, registered with the tray and attached to its runtime."""
        self.until(lambda: proc.pid in self.watcher.owners and self.shown() and self.runtime_pid(), "window start")
        self.until(lambda: self.instance().get("runtime_state") == "ready", "window attachment")
        assert proc.poll() is None
        return self.runtime_pid()

    def instance(self):
        return self.request(self.control, "instance", timeout_ms=2000)

    def children(self, proc):
        """State letters of the runtime children of a window."""
        found = {}
        for stat in Path("/proc").glob("[0-9]*/stat"):
            try:
                pid, rest = stat.read_text().split(" (", 1)
                name, fields = rest.rsplit(") ", 1)
            except (OSError, ValueError):
                continue
            fields = fields.split()
            if int(fields[1]) == proc.pid and name.startswith("muzaiten"):
                found[int(pid)] = fields[0]
        return found

    def second(self, umber=None, **extra):
        """Launch the application again, as a user would."""
        again = self.launch(umber or self.umber, "--backend", "cpu", **extra)
        self.until(lambda: again.poll() is not None, "second launch stayed open", 20)
        return again.returncode, again.stderr.read()

    def finish(self):
        for proc in reversed(self.procs):
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(12)
                except sp.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        self.procs.clear()
        self.until(lambda: not self.sock.exists() or not self.runtime_pid(), "runtime left behind")


def first_close(s):
    """Only the first Close explains the tray, even across a restart with explicit geometry."""
    window = s.window()
    pid = s.ready(window)
    s.close_window(first=True)
    assert s.runtime_pid() == pid and s.second()[0] == 0
    s.until(s.shown, "second launch did not restore the window")
    s.close_window(first=False)
    window.terminate()
    assert window.wait(12) == 0
    s.ready(s.window("--size", "1000x700"))
    s.close_window(first=False)


def help_quit(s):
    """The last Help item stops an attached player and works with no player or tray."""
    daemon = s.launch(s.runtime)
    s.until(s.runtime_pid, "standalone runtime")
    window = s.window("--preset", "classic")
    assert s.ready(window) == daemon.pid
    s.keys("F10", "Left", "End", "Return")
    assert window.wait(8) == daemon.wait(8) == 0
    window = s.window("--preset", "compact", "--no-tray")
    s.until(lambda: s.instance().get("runtime_state") == "ready", "compact window")
    os.kill(s.runtime_pid(), signal.SIGTERM)
    s.until(lambda: s.instance().get("runtime_state") == "stopped", "player exit")
    s.keys("F10", "End", "Right", "End", "Return")
    assert window.wait(8) == 0


def stopped_while_hidden(s):
    """Nothing keeps an unseen window open once its runtime was stopped on purpose."""
    window = s.window()
    first = s.ready(window)
    s.close_window()
    assert s.runtime_pid() == first
    os.kill(first, signal.SIGTERM)
    # A launch may meet the old window at any point of its exit.
    fresh = s.window()
    s.until(lambda: window.poll() is not None or fresh.poll() is not None, "neither window settled")
    if fresh.poll() is None:
        assert window.returncode == 0, window.returncode
        assert s.ready(fresh) != first
    else:
        assert fresh.returncode == 0, fresh.stderr.read()
        s.until(lambda: s.shown() and (s.runtime_pid() or first) != first, "activation gave no working window")
        assert window.poll() is None


def hidden_window_exits(s):
    """The stopped pair leaves no process, lock or socket behind."""
    window = s.window()
    first = s.ready(window)
    s.close_window()
    os.kill(first, signal.SIGTERM)
    s.until(lambda: window.poll() is not None, "a hidden window outlived its runtime")
    assert window.returncode == 0 and not Path(f"/proc/{first}").exists()
    assert not s.lock.exists() and not s.control.exists() and not s.sock.exists()


def stopped_while_visible(s):
    """A visible window reports the stop, does not fight it, and restarts on request."""
    window = s.window()
    first = s.ready(window)
    os.kill(first, signal.SIGTERM)
    s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop was not reported")
    assert first not in s.children(window), "the stopped runtime was never collected"
    time.sleep(1.5)
    assert s.shown() and not s.runtime_pid(), "a deliberate stop was undone"
    code, errors = s.second()
    assert code == 0, f"the running window refused activation: {errors.strip()}"
    s.until(lambda: s.instance().get("runtime_state") == "ready", "activation did not restart the runtime")
    assert s.runtime_pid() in s.children(window) and len(s.children(window)) == 1
    assert int(s.lock.read_text().splitlines()[0]) == window.pid


def notice_restarts(s):
    """The notice in the lower left corner starts a stopped runtime when clicked."""
    window = s.window()
    os.kill(s.ready(window), signal.SIGTERM)
    s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop was not reported")
    shown, = s.shown()
    origin = shown.translate_coords(s.root, 0, 0)

    def click():
        # The notice appears with the next frame, after any transient message is dismissed.
        if s.instance().get("runtime_state") != "stopped":
            return True
        xtest.fake_input(s.display, X.MotionNotify, x=60 - origin.x, y=shown.get_geometry().height - 29 - origin.y)
        for event in (X.ButtonPress, X.ButtonRelease):
            s.display.sync()
            time.sleep(0.1)
            xtest.fake_input(s.display, event, 1)
        s.display.sync()
        time.sleep(0.2)
        return False

    s.until(click, "the notice did not react")
    s.until(lambda: s.instance().get("runtime_state") == "ready", "the notice did not start a runtime")
    assert list(s.children(window)) == [s.runtime_pid()]


def quit_while_apart(s):
    """A window without a runtime still quits on request and frees the profile."""
    window = s.window()
    os.kill(s.ready(window), signal.SIGTERM)
    s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop was not reported")
    reply = s.request(s.control, "quit", timeout_ms=3000, wait=True)
    assert reply.get("ok") and reply.get("exit_code") == 0, f"quit failed: {reply}"
    s.until(lambda: window.poll() is not None, "window ignored quit")
    assert window.returncode == 0 and not s.lock.exists() and not s.control.exists()


def crash_recovers(s):
    """A runtime that dies unexpectedly is replaced, for a visible and a hidden window."""
    window = s.window()
    before = s.ready(window)
    for hidden in (False, True):
        if hidden:
            s.close_window()
        os.kill(before, signal.SIGSEGV)
        after = s.until(lambda: s.runtime_pid() not in (None, before) and s.runtime_pid(), "no new runtime", 20)
        s.until(lambda: s.instance().get("runtime_state") == "ready", "window did not attach to the new runtime")
        assert list(s.children(window)) == [after] and s.instance()["owns_runtime"]
        assert bool(s.shown()) is not hidden, "recovery changed the window"
        before = after


def crash_loop_stops(s):
    """Repeated crashes end in a reported failure, which activation can retry."""
    window = s.window()
    s.ready(window)
    s.close_window()
    end = time.monotonic() + 40
    crashes, last = 0, None
    while s.instance().get("runtime_state") != "failed":
        assert time.monotonic() < end, f"still restarting after {crashes} crashes"
        pid = s.runtime_pid()
        if pid and pid != last:
            os.kill(pid, signal.SIGSEGV)
            crashes, last = crashes + 1, pid
        time.sleep(0.05)
    assert crashes == 4, crashes
    s.until(s.shown, "a hidden window kept the failure to itself")
    assert s.second()[0] == 0
    s.until(lambda: s.instance().get("runtime_state") == "ready", "retry did not start a runtime")


def standalone_returns(s):
    """A window attached to a standalone runtime waits for it and never replaces it unasked."""
    daemon = s.launch(s.runtime)
    s.until(s.runtime_pid, "standalone runtime")
    window = s.window()
    assert s.ready(window) == daemon.pid and s.instance()["remote_runtime"]
    daemon.terminate()
    s.until(lambda: daemon.poll() is not None, "standalone stop")
    s.until(lambda: s.instance().get("runtime_state") == "detached", "loss was not reported")
    time.sleep(1)
    assert not s.children(window), "the window replaced a standalone runtime"
    again = s.launch(s.runtime)
    s.until(lambda: s.instance().get("runtime_state") == "ready", "window did not reconnect")
    assert s.runtime_pid() == again.pid and not s.children(window)
    s.close_window()
    again.terminate()
    s.until(lambda: again.poll() is not None, "second standalone stop")
    s.until(lambda: s.instance().get("runtime_state") == "detached", "second loss was not reported")
    code, errors = s.second()
    assert code == 0, f"activation without a runtime: {errors.strip()}"
    s.until(lambda: s.shown() and s.instance().get("runtime_state") == "ready", "activation gave no working window")
    assert list(s.children(window)) == [s.runtime_pid()]


def status_names_selection(s):
    """A launcher can check the store selection while no runtime is running."""
    done = sp.run([s.cli, "--json", "runtime", "status"], capture_output=True, text=True, timeout=10)
    reply = json.loads(done.stdout)
    assert done.returncode == 1 and reply["ok"] is False and reply["running"] is False, reply
    assert reply["generation"] == "" and s.control.name.endswith(reply["profile"][:24]), reply


def selected_store_activates(s):
    """A selected store does not need a running runtime to activate its window."""
    selected = "localgen_01jf64mth3e8096hxsw7fp9j3r"
    profile = json.loads(sp.run([s.cli, "--json", "runtime", "status"], capture_output=True).stdout)["profile"]
    with tempfile.TemporaryDirectory() as temp:
        stage = Path(temp)
        umber = stage / s.umber.name
        shutil.copy(s.umber, umber)
        cli = stage / s.cli.name

        def activate(expected, **reply):
            reply = dict(ok=False, generation=selected) | reply
            cli.write_text(f"#!/bin/sh\necho '{json.dumps(reply)}'\nexit 1\n")
            cli.chmod(0o700)
            code, errors = s.second(umber, MUZAITEN_STORE_GENERATION="selected")
            assert code == expected, (reply, code, errors)

        daemon = s.launch(s.runtime)
        s.until(s.runtime_pid, "standalone runtime")
        window = s.window("--no-start-runtime")
        s.ready(window)
        s.close_window()
        daemon.terminate()
        s.until(lambda: s.instance().get("runtime_state") == "detached", "loss was not reported")
        activate(1, profile="0" * 64, running=False)
        activate(1, profile=profile)
        assert not s.shown()
        activate(0, profile=profile, running=False)
        s.until(s.shown, "activation showed no window")
        window.terminate()
        s.until(lambda: window.poll() is not None, "window exit")

        # The next runtime of this window opens the ordinary store.
        window = s.window()
        os.kill(s.ready(window), signal.SIGTERM)
        s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop was not reported")
        activate(1, profile=profile, running=False)
        s.until(lambda: s.instance().get("runtime_state") == "ready", "activation did not restart the runtime")


def signal_flag(pid, field, sig=signal.SIGTERM):
    """Whether a signal is set in a signal mask of a process."""
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        if line.startswith(field + ":"):
            return bool(int(line.split()[1], 16) & 1 << (sig - 1))
    raise AssertionError(field)


def hold_in_drain(pid, sig=signal.SIGTERM):
    """Stop a runtime from outside and suspend it right after its handler ran."""
    os.kill(pid, sig)
    while signal_flag(pid, "SigCgt", sig):
        pass
    os.kill(pid, signal.SIGSTOP)


def launch_during_drain(s):
    """A launch right after an outside stop gets a working window, not the stop."""
    for hidden, sig in ((False, signal.SIGTERM), (True, signal.SIGTERM), (True, signal.SIGINT)):
        window = s.window()
        first = s.ready(window)
        if hidden:
            s.close_window()
        hold_in_drain(first, sig)
        again = s.window()
        try:
            time.sleep(1)
        finally:
            os.kill(first, signal.SIGCONT)
        s.until(lambda: again.poll() is not None, "second launch stayed open", 20)
        assert again.returncode == 0, again.stderr.read()
        s.until(lambda: s.runtime_pid() not in (None, first) and s.instance().get("runtime_state") == "ready",
                "the launch gave no working window")
        assert s.shown() and window.poll() is None
        s.finish()


def quit_during_restart(s):
    """Quitting waits for a draining runtime instead of killing it with a second SIGTERM."""
    # An installed runtime is a symlink to the multicall executable.
    with tempfile.TemporaryDirectory() as temp:
        stage = Path(temp)
        for name in (s.cli.name, s.umber.name):
            shutil.copy(s.umber.with_name(name).resolve(), stage / name)
        (stage / s.runtime.name).symlink_to(s.cli.name)
        quit_window_during_restart(s, s.launch(stage / s.umber.name, "--backend", "cpu"))


def quit_window_during_restart(s, window):
    first = s.ready(window)
    os.kill(first, signal.SIGSEGV)

    def replacement():
        found = [pid for pid in s.children(window) if pid != first]
        return found[0] if found and signal_flag(found[0], "SigCgt") else None

    second = s.until(replacement, "no new runtime")
    hold_in_drain(second)
    try:
        assert s.request(s.control, "quit", timeout_ms=3000).get("ok")
        time.sleep(1)
        pending = signal_flag(second, "ShdPnd") or signal_flag(second, "SigPnd")
    finally:
        os.kill(second, signal.SIGCONT)
    s.until(lambda: window.poll() is not None, "window ignored quit")
    assert not pending, "a draining runtime received another SIGTERM"
    assert window.returncode == 0, window.returncode


def sheet_window_recovers(s):
    """A window opened on a dialog is supervised like any other."""
    window = s.window("--sheet", "settings")
    before = s.ready(window)
    os.kill(before, signal.SIGSEGV)
    s.until(lambda: s.runtime_pid() not in (None, before), "no new runtime", 20)
    s.until(lambda: s.instance().get("runtime_state") == "ready", "window did not attach to the new runtime")
    assert list(s.children(window)) == [s.runtime_pid()]


def quit_past_deadline(s):
    """A window exit during a stalled drain cannot force another termination signal."""
    window = s.window()
    pid = s.ready(window)
    hold_in_drain(pid)
    try:
        window.terminate()
        s.until(lambda: window.poll() is not None, "window did not time out", 20)
        assert window.returncode == 1 and s.profile_lock.exists()
        assert not (signal_flag(pid, "ShdPnd") or signal_flag(pid, "SigPnd")), "second SIGTERM"
    finally:
        os.kill(pid, signal.SIGCONT)
    # A watchdog already due on resume can exit without unlinking the lock.
    s.until(lambda: not Path(f"/proc/{pid}").exists(), "the runtime did not exit")


def window_crashes(s):
    """A player still shuts down if its window dies without requesting a stop."""
    window = s.window()
    s.ready(window)
    window.kill()
    window.wait(5)
    s.until(lambda: not s.profile_lock.exists() and not s.sock.exists(),
            "the runtime outlived its window")


@contextmanager
def first_handshake(s, *args):
    """Keep the accepted connection alive after withdrawing the listening socket."""
    with socket.socket(socket.AF_UNIX) as peer:
        peer.bind(str(s.sock))
        peer.listen()
        peer.settimeout(10)
        window = s.window(*args)
        client, _ = peer.accept()
        with client:
            client.settimeout(10)
            line = client.makefile("rb").readline()
            assert b"hello" in line, line
            s.sock.unlink()
            yield window, client


def launch_with_leaving_peer(s, stall=False):
    s.profile_lock.parent.mkdir(parents=True, exist_ok=True)
    with s.profile_lock.open("x") as owner:
        fcntl.flock(owner, fcntl.LOCK_EX)
        with first_handshake(s) as (window, client):
            if not stall:
                client.close()
            s.until(lambda: s.instance().get("runtime_state") == "restarting",
                    "lost first handshake did not trigger recovery", 7)
            time.sleep(2)
            assert window.poll() is None and s.instance()["runtime_state"] == "restarting"
            s.profile_lock.unlink()
            pid = s.ready(window)
            assert list(s.children(window)) == [pid] and s.instance()["startup_complete"]


def launch_without_permission(s):
    """A failed handshake cannot turn an attach-only launch into a player owner."""
    for args in (("--attach-runtime",), ("--socket", s.sock), ("--no-start-runtime",)):
        with first_handshake(s, *args) as (window, client):
            client.close()
        if args[0] == "--no-start-runtime":
            s.until(lambda: s.instance().get("runtime_state") == "detached", "expected a detached window")
            assert not s.children(window)
        else:
            assert window.wait(10) == 1
        assert not s.sock.exists()
        s.finish()


def launch_finds_replacement(s):
    """A healthy service that takes over the socket wins the next connection."""
    with first_handshake(s) as (window, _):
        daemon = s.launch(s.runtime)
        s.until(s.runtime_pid, "replacement service")
    assert s.ready(window) == daemon.pid and not s.children(window)


def launch_as_peer_leaves(s):
    """The original owner can keep the profile locked after closing the socket."""
    launch_with_leaving_peer(s)


def launch_with_silent_peer(s):
    """A peer can stop listening while keeping the first connection open."""
    launch_with_leaving_peer(s, stall=True)


def launch_with_slow_player(s):
    """A healthy player whose first answers take longer than one wait is still reached."""
    daemon = s.launch(s.runtime)
    s.until(s.runtime_pid, "standalone runtime")
    real = s.sock.with_name("slow-player.sock")
    s.sock.rename(real)

    def pump(source, sink, start):
        try:
            while data := source.recv(65536):
                time.sleep(max(0, start - time.monotonic()))
                sink.sendall(data)
        except OSError:
            pass
        for end in (source, sink):
            try:
                end.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def relay(listener):
        while True:
            try:
                client, _ = listener.accept()
            except OSError:
                return
            server = socket.socket(socket.AF_UNIX)
            server.connect(str(real))
            now = time.monotonic()
            for ends in ((client, server, now), (server, client, now + 4.5)):
                threading.Thread(target=pump, args=ends, daemon=True).start()

    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(s.sock))
        listener.listen()
        threading.Thread(target=relay, args=(listener,), daemon=True).start()
        window = s.window()
        s.until(lambda: s.instance().get("runtime_state") == "ready", "the slow player was never reached", 25)
        assert not s.children(window) and daemon.poll() is None
        s.sock.unlink()
        real.rename(s.sock)


def busy_profile_expires(s):
    """An unavailable profile has a bounded wait even with no socket at launch."""
    s.profile_lock.parent.mkdir(parents=True, exist_ok=True)
    with s.profile_lock.open("x") as owner:
        fcntl.flock(owner, fcntl.LOCK_EX)
        window = s.window()
        start = time.monotonic()
        s.until(lambda: s.instance().get("runtime_state") == "failed", "unbounded profile wait", 16)
        assert time.monotonic() - start >= 8 and not s.children(window)
        s.profile_lock.unlink()
    assert s.second()[0] == 0
    assert s.ready(window) in s.children(window)


def launch_during_handshake(s):
    """A launch waits until a returning runtime names its store, and survives its loss."""
    window = s.window()
    os.kill(s.ready(window), signal.SIGTERM)
    s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop was not reported")
    with socket.socket(socket.AF_UNIX) as peer:
        peer.bind(str(s.sock))
        peer.listen()
        peer.settimeout(10)
        while True:
            client, _ = peer.accept()
            line = client.makefile("rb").readline()
            if b"runtime-info" not in line:
                break
            client.sendall(b'{"ok":true,"startup_complete":true}\n')
            client.close()
        assert b"hello" in line, line
        again = s.window()
        time.sleep(1)
        waited = again.poll() is None
        s.sock.unlink()
        client.close()
    assert waited, "activation succeeded before the store was known"
    s.until(lambda: again.poll() is not None, "second launch stayed open", 20)
    assert again.returncode == 0, again.stderr.read()
    assert s.instance().get("runtime_state") == "ready" and list(s.children(window)) == [s.runtime_pid()]


def waiting_request_is_answered(s):
    """A request that waits for a view gets an answer when the runtime changes."""
    window = s.window()
    os.kill(s.ready(window), signal.SIGTERM)
    s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop was not reported")
    with socket.socket(socket.AF_UNIX) as peer:
        peer.settimeout(10)
        peer.connect(str(s.control))
        args = dict(target="queue", wait=True, timeout_ms=9000)
        peer.sendall(json.dumps(dict(command="navigate", args=args)).encode() + b"\n")
        time.sleep(0.5)
        assert s.second()[0] == 0
        reply = json.loads(peer.makefile("rb").readline() or b"{}")
    assert reply.get("ready") or reply.get("error"), "a waiting request got no answer"


def force(s, *args, ok=True):
    assert os.environ["MUZAITEN_STATE_ROOT"] == "/tmp/profile"
    done = sp.run([s.cli, "quit", "--force", "--json", *args], capture_output=True, timeout=18)
    assert done.returncode == (0 if ok else 1), done
    reply = json.loads(done.stdout)
    assert reply["ok"] is ok, reply
    if ok:
        assert not s.lock.exists() and not s.profile_lock.exists(), reply
    return reply


def force_isolation(s):
    """An unlocked PID from another live profile cannot authorize any shutdown."""
    other = Path("/tmp/second")
    peer = s.launch(s.umber, "--backend", "cpu", "--state-root", other)
    digest = hashlib.sha1(str(other / "state").encode()).hexdigest()[:8]
    remote = s.sock.with_name(f"muzaiten-{digest}.sock")
    pid = s.until(lambda: s.request(remote, "runtime-info").get("pid"), "second profile")
    assert peer.pid != pid and pid in s.children(peer)
    s.lock.parent.mkdir(parents=True, exist_ok=True)
    for path, owner in ((s.lock, peer.pid), (s.profile_lock, pid)):
        original = other / "state" / path.name
        assert int(original.read_text().splitlines()[0]) == owner
        shutil.copyfile(original, path)
        with path.open() as stale:
            fcntl.flock(stale, fcntl.LOCK_EX | fcntl.LOCK_NB)
        assert not os.path.samefile(original, path)
    assert not s.sock.exists() and not s.control.exists()
    with s.profile_lock.open() as stale:
        fcntl.flock(stale, fcntl.LOCK_EX | fcntl.LOCK_NB)
        assert "unverified" in force(s, ok=False)["error"]
    assert force(s)["stopped"] == []
    assert peer.poll() is None and s.request(remote, "runtime-info")["pid"] == pid
    target = s.window()
    child = s.ready(target)
    # A valid local lock must not authorize a request to another profile's socket.
    saved = s.sock.with_suffix(".saved")
    s.sock.rename(saved)
    remote.rename(s.sock)
    try:
        assert "unverified" in force(s, ok=False)["error"]
    finally:
        s.sock.rename(remote)
        saved.rename(s.sock)
    assert s.runtime_pid() == child and s.request(remote, "runtime-info")["pid"] == pid
    for stopped in (target.pid, child):
        os.kill(stopped, signal.SIGSTOP)
    reply = force(s, "--timeout", "0")
    # The player may still have a helper of its own right after it starts.
    assert {p["pid"] for p in reply["stopped"] if p["role"] != "helper"} == {target.pid, child}, reply
    assert peer.poll() is None and s.request(remote, "runtime-info")["pid"] == pid
    assert s.second(MUZAITEN_STATE_ROOT=str(other))[0] == 0


def force_after_update(s):
    """An update that replaces the installed files still lets the new command stop the old copy."""
    with tempfile.TemporaryDirectory() as tmp:
        prefix = Path(tmp)

        def install():
            for built in (s.cli, s.umber):
                fresh = prefix / "fresh"
                shutil.copy2(built.resolve(), fresh)
                fresh.rename(prefix / built.name)

        install()
        (prefix / s.runtime.name).symlink_to(s.cli.name)
        for frozen in (False, True):
            window = s.launch(prefix / s.umber.name, "--backend", "cpu")
            pid = s.ready(window)
            install()
            if frozen:
                window.send_signal(signal.SIGSTOP)
                os.kill(pid, signal.SIGSTOP)
            done = sp.run([prefix / s.cli.name, "quit", "--force", "--json"], capture_output=True, timeout=18)
            assert done.returncode == 0, done
            assert {window.pid, pid} <= {p["pid"] for p in json.loads(done.stdout)["stopped"]}, done
            window.wait(2)


def force_maintenance(s):
    """Refuse maintenance even with an available desktop and a plausible lock record."""
    window = s.window()
    os.kill(s.ready(window), signal.SIGTERM)
    s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop")
    with s.profile_lock.open("x") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        lock.write(f"{os.getpid()}\nmuzaiten\n{socket.gethostname()}\n")
        lock.flush()
        assert "maintenance" in force(s, ok=False)["error"].lower()
        assert window.poll() is None and s.profile_lock.exists()
        s.profile_lock.unlink()


def force_matrix(s):
    """Exercise all window and player combinations and immediate ordinary relaunch."""
    for case in ("healthy", "hidden", "window_only", "window_stopped", "player_stopped", "both_stopped",
                 "attached", "standalone", "listener_gone", "orphan"):
        if case in ("attached", "standalone", "listener_gone"):
            daemon = s.launch(s.runtime)
            s.until(s.runtime_pid, "standalone player")
        window = None if case in ("standalone", "listener_gone") else s.window()
        pid = s.ready(window) if window else daemon.pid
        if case == "hidden":
            s.close_window()
        if case == "listener_gone":
            s.sock.unlink()
            # Same executable and live flock as the player, but no listener or runtime role.
            record = s.profile_lock.read_bytes()
            s.profile_lock.write_bytes(record.removesuffix(b"runtime\n"))
            try:
                assert "maintenance" in force(s, ok=False)["error"].lower()
                assert daemon.poll() is None
            finally:
                s.profile_lock.write_bytes(record)
        if case == "window_only":
            os.kill(pid, signal.SIGTERM)
            s.until(lambda: s.instance().get("runtime_state") == "stopped", "stop")
            pid = None
        if case in ("player_stopped", "both_stopped", "orphan"):
            os.kill(pid, signal.SIGSTOP)
        if case in ("window_stopped", "both_stopped"):
            window.send_signal(signal.SIGSTOP)
            timed = sp.run([s.cli, "quit", "--timeout", "60"], capture_output=True, timeout=3)
            assert timed.returncode == 1 and b"muzaiten quit --force" in timed.stderr
        if case == "orphan":
            window.kill()
            window.wait(3)
            window = None
        expected = {p for p in (pid, window and window.pid) if p}
        reply = force(s, "--timeout", "700")
        stopped = {p["pid"]: p["method"] for p in reply["stopped"]}
        assert expected <= stopped.keys(), (case, reply)
        assert set(stopped.values()) <= {"asked", "terminated", "killed"}
        if case == "healthy":
            assert set(stopped.values()) == {"asked"}
        if case == "listener_gone":
            assert stopped[pid] == "terminated" and daemon.wait(2) == 0, reply
        if window:
            assert window.wait(2) == 0 or case in ("window_stopped", "both_stopped"), case
        if pid:
            try:
                state = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1]
                assert state.startswith(" Z"), (case, state)
            except FileNotFoundError:
                pass
        print("PASS force", case, flush=True)
    relaunched = s.window()
    s.ready(relaunched)
    done = sp.run([s.cli, "quit", "--force"], capture_output=True, timeout=18)
    assert done.returncode == 0 and b"window" in done.stdout and b"player" in done.stdout
    empty = force(s)
    assert not empty["stopped"] and "nothing" in empty["message"].lower()
    plain = sp.run([s.cli, "quit", "--json"], capture_output=True)
    assert plain.returncode == 1 and "muzaiten quit --force" in json.loads(plain.stdout)["error"]
    assert b"--force" in sp.check_output([s.cli, "quit", "--help"])


def force_helpers(s):
    """Pin a real extension's child before the helper exits and it changes parents."""
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        script = root / "helper.py"
        marker = root / "pid"
        fixture = Path(__file__).parent / "fixtures/extension_e1b_fixture.py"
        worker = ("import os,signal,time; signal.signal(signal.SIGTERM, signal.SIG_IGN); "
                  f"open({str(marker)!r},'w').write(str(os.getpid())); time.sleep(45)")
        script.write_text("#!/usr/bin/python3\nimport os,sys,subprocess\n"
                          f"subprocess.Popen([sys.executable,'-c',{worker!r}], start_new_session=True, "
                          "stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
                          f"os.execv({str(fixture)!r}, [{str(fixture)!r}, '--id', 'test.quit'])\n")
        script.chmod(0o700)
        (root / "fixture.extension.json").write_text(json.dumps(dict(
            manifest_version=1, id="test.quit", name="Quit test", version="1.0",
            executable=str(script), protocol_versions=[1], capabilities=["connections"])))
        player = s.launch(s.runtime, MUZAITEN_EXTENSIONS_PATH=tmp)
        s.until(s.runtime_pid, "standalone extension host")
        for verb in ("enable", "connect"):
            sp.run([s.cli, "extensions", verb, "test.quit"], check=True, capture_output=True, timeout=8)
        s.until(lambda: marker.exists() and marker.read_text(), "helper child did not start")
        worker_pid = int(marker.read_text())
        os.kill(player.pid, signal.SIGSTOP)
        started = time.monotonic()
        reply = force(s, "--timeout", "200")
        assert 8.5 <= time.monotonic() - started < 13, "unexpected escalation timing"
        assert any(row["pid"] == worker_pid and row["method"] == "killed" for row in reply["stopped"]), reply
        assert player.poll() is not None
        relaunched = s.window()
        s.ready(relaunched)


CASES = (first_close, help_quit, force_isolation, force_after_update, force_maintenance, force_matrix, force_helpers,
         status_names_selection, selected_store_activates, stopped_while_hidden,
         hidden_window_exits, stopped_while_visible, notice_restarts, launch_during_drain,
         quit_while_apart, quit_during_restart, crash_recovers, crash_loop_stops, standalone_returns,
         sheet_window_recovers, launch_during_handshake, waiting_request_is_answered,
         launch_as_peer_leaves, launch_with_silent_peer, launch_without_permission, launch_finds_replacement,
         launch_with_slow_player,
         busy_profile_expires, window_crashes, quit_past_deadline)


def main():
    if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR")) != (
            "/tmp/home", "/tmp/profile", "/tmp/run") or not os.getenv("DBUS_SESSION_BUS_ADDRESS"):
        sys.exit("Run inside tools/test-session with a private bus.")
    os.environ.update(SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy", MUZAITEN_AUDIO_SINK="fakesink")
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    names = sys.argv[2:]
    session = Session(sys.argv[1])
    failed = 0
    for case in CASES:
        if names and case.__name__ not in names:
            continue
        try:
            case(session)
            print("PASS", case.__name__, flush=True)
        except AssertionError as why:
            failed += 1
            print("FAIL", case.__name__, "|", why, flush=True)
        finally:
            session.finish()
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
