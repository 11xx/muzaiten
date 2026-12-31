"""Exercise the live Umber desktop over isolated Linux accessibility and agent connections."""

import importlib.util
import json
import os
from pathlib import Path
import shutil
import socket
import stat
import subprocess as sp
import sys
import tempfile
import time
from xml.sax.saxutils import escape


def isolated(binary):
    cache = Path(os.getenv("XDG_CACHE_HOME", Path.home() / ".cache")) / "muzaiten"
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=cache, prefix="a11y-") as scratch:
        root = Path(scratch)
        services = root / "services"
        services.mkdir()
        (services / "org.a11y.Bus.service").write_bytes(
            Path("/usr/share/dbus-1/services/org.a11y.Bus.service").read_bytes())
        config = root / "bus.conf"
        config.write_text(f"""<busconfig>
          <type>session</type><listen>unix:tmpdir=/tmp</listen><auth>EXTERNAL</auth>
          <servicedir>{escape(str(services))}</servicedir>
          <policy context="default">
            <allow send_destination="*"/><allow receive_sender="*"/><allow own="*"/>
          </policy>
        </busconfig>""")
        env = dict(PATH=os.defpath, HOME=scratch, XDG_RUNTIME_DIR=scratch, XDG_CACHE_HOME=scratch,
                   XDG_DATA_HOME=scratch, XDG_STATE_HOME=scratch, XDG_CONFIG_HOME=scratch,
                   MUZAITEN_STATE_ROOT=str(root / "profile"), MUZAITEN_DEMO_SILENT_AUDIO="1",
                   SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy", SDL_RENDER_DRIVER="software",
                   GSETTINGS_BACKEND="memory", GIO_USE_VFS="local", LIBGL_ALWAYS_SOFTWARE="1",
                   __EGL_VENDOR_LIBRARY_FILENAMES="/usr/share/glvnd/egl_vendor.d/50_mesa.json",
                   LC_ALL="C.UTF-8")
        sp.run(["dbus-run-session", "--config-file=" + str(config), "--", "xvfb-run", "-a",
                "-s", "-screen 0 1440x1000x24 -nolisten tcp -extension GLX",
                sys.executable, "-IBu", Path(__file__).resolve(), "--inside", binary],
               env=env, cwd=root, check=True, timeout=55)


if sys.argv[1:2] != ["--inside"]:
    missing = [name for name in ("dbus", "gi") if importlib.util.find_spec(name) is None]
    missing += [name for name in ("xdotool",) if shutil.which(name) is None]
    if missing:
        print("skipped: needs", *missing)
        sys.exit(77)
    isolated(Path(sys.argv[1] if len(sys.argv) > 1 else "build/muzaiten-umber").resolve(strict=True))
    sys.exit(0)

assert Path.home() == Path.cwd() == Path(os.environ["XDG_RUNTIME_DIR"])
assert os.environ["MUZAITEN_STATE_ROOT"] == str(Path.home() / "profile")
assert os.environ["DBUS_SESSION_BUS_ADDRESS"].startswith("unix:path=/tmp/")
assert os.environ["DISPLAY"].startswith(":")
import dbus
import gi

gi.require_version("Atspi", "2.0")
from gi.repository import Atspi, GLib


def until(predicate, timeout=5):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        while GLib.MainContext.default().iteration(False):
            pass
        result = predicate()
        if result:
            return result
        time.sleep(.01)
    raise TimeoutError("desktop did not reach the requested state")


def walk(root):
    yield root
    for i in range(root.get_child_count()):
        child = root.get_child_at_index(i)
        if child:
            yield from walk(child)


def state(node, flag):
    return node.get_state_set().contains(getattr(Atspi.StateType, flag))


def request(**fields):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(3)
        client.connect(str(endpoint))
        client.sendall((json.dumps(dict(id=7, **fields)) + "\n").encode("utf-8"))
        with client.makefile("rb") as f:
            reply = json.loads(f.readline())
        assert reply["id"] == 7
        assert "demo-service-token-masked" not in json.dumps(reply, ensure_ascii=False)
        return reply


def exercise(mode):
    opts = [sys.argv[2], "--demo-fixture", "--no-start-runtime", "--no-tray", "--backend", "cpu",
            "--view", "queue", "--size", "1280x900"]
    if mode == "auth":
        opts.extend(["--sheet", "auth", "--sheet-demo-state", "--protocol", endpoint])
    elif mode == "menu":
        opts.extend(["--open-menu", "0"])
    elif mode == "settings":
        opts.extend(["--sheet", "settings"])
    app = sp.Popen(opts)
    try:
        win = sp.check_output(["xdotool", "search", "--sync", "--onlyvisible", "--pid", str(app.pid)],
                              text=True, timeout=6).split()[-1]
        sp.run(["xdotool", "windowfocus", "--sync", win], check=True, timeout=3)
        surface = until(lambda: desktop.get_child_count() == 1 and desktop.get_child_at_index(0))
        until(lambda: surface.get_name() == "Muzaiten")
        window = until(lambda: surface.get_child_at_index(0))

        def find(role, name=None):
            return next((n for n in walk(window) if n.get_role_name() == role
                         and (name is None or n.get_name() == name)), None)

        def window_tabs():
            # A dialog can have tabs of its own, even with the same names.
            return [n for n in walk(window) if n.get_accessible_id().startswith("frame/tab[")]

        if mode == "queue":
            assert not endpoint.exists()
            row = until(lambda: find("list item", "So What"))
            assert row.grab_focus()
            until(lambda: state(row, "FOCUSED"))
            events.clear()
            sp.run(["xdotool", "key", "Down"], check=True, timeout=3)
            until(lambda: ("object:state-changed:focused", 1) in events)
            until(lambda: not state(row, "FOCUSED"))
            assert any(state(n, "SELECTED") and state(n, "FOCUSED")
                       for n in walk(window) if n.get_role_name() == "list item")
            search = find("page tab", "Search")
            assert search.get_n_actions() == 1 and search.do_action(0)
            until(lambda: state(search, "SELECTED"))
            field = until(lambda: find("entry"))
            assert field.grab_focus()
            until(lambda: state(field, "FOCUSED"))
        else:
            until(lambda: find("menu item" if mode == "menu" else "dialog"))
            assert not window_tabs() and not find("list item", "So What")
            if mode == "auth":
                field = find("password text", "Vault passphrase")
                assert field and not field.get_description() and not field.get_accessible_id()
                for n in walk(window):
                    assert "demo-service-token-masked" not in (n.get_name() + n.get_description())
                assert stat.S_IMODE(endpoint.stat().st_mode) == 0o600
                before = request(op="inspect.tree")["result"]
                assert request(op="act.activate", node="frame/tab[search]")["error"]["name"] == "unknown-node"
                assert request(op="act.text", node="extensions-manager/password", text="denied")["error"]["name"] == "inactive"
                assert request(op="act.key", key="Escape")["ok"]
                assert request(op="act.activate", node="frame/tab[search]", revision=before["revision"])["error"]["name"] == "unavailable"
            else:
                sp.run(["xdotool", "key", "Escape"], check=True, timeout=3)
            until(window_tabs)
            if mode == "auth":
                assert request(op="act.activate", node="frame/tab[search]")["ok"]
                until(lambda: state(find("page tab", "Search"), "SELECTED"))
                assert find("page tab", "Queue").do_action(0)
                until(lambda: any(n["id"] == "frame/tab[queue]" and "Selected" in n["described"]["flags"]
                                  for n in request(op="inspect.tree")["result"]["nodes"]))
        print("Accessible desktop passed", mode)
    finally:
        app.terminate()
        try:
            app.wait(timeout=5)
        except sp.TimeoutExpired:
            app.kill()
            app.wait()
        assert app.returncode == 0 and not endpoint.exists()
        until(lambda: desktop.get_child_count() == 0)


endpoint = Path.home() / "desk.sock"
bus = dbus.SessionBus()
addr = str(bus.get_object("org.a11y.Bus", "/org/a11y/bus").GetAddress(dbus_interface="org.a11y.Bus"))
assert addr.startswith("unix:path=" + str(Path.home()) + "/")
os.environ["AT_SPI_BUS_ADDRESS"] = addr
conn = dbus.bus.BusConnection(addr)
name = "org.a11y.atspi.Registry"
if not conn.name_has_owner(name):
    # Distributions differ in where they put the helpers of at-spi2-core.
    registry = sp.Popen([next(path for path in ("/usr/lib/at-spi2-registryd", "/usr/libexec/at-spi2-registryd")
                              if os.access(path, os.X_OK))])
until(lambda: conn.name_has_owner(name))
desktop = Atspi.get_desktop(0)
assert desktop.get_child_count() == 0
events = []
listener = Atspi.EventListener.new(lambda event: events.append((event.type, event.detail1)))
assert listener.register("object:state-changed:focused")
for case in ["queue", "menu", "settings", "auth"]:
    exercise(case)
