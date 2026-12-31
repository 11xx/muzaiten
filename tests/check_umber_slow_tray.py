"""Check that closing the window hides it to a tray that answers slowly.

Run in tools/test-session BUILD xvfb-run -a python3 -IB tests/check_umber_slow_tray.py ABSOLUTE_MUZAITEN.
"""
import os
from pathlib import Path
import sys
import threading
import time

sys.path.insert(0, str(Path(__file__).parent))
import check_umber_link as link  # noqa: E402  Skips without its modules.

dbus, GLib = link.dbus, link.GLib
PROPS = "org.freedesktop.DBus.Properties"


class Tray(dbus.service.Object):
    """A tray that is late with some answers, or never gives them (None)."""
    registered = False
    showing = True
    refusing = False

    def start(self, host=0, register=0):
        self.delays = {"host": host, "register": register}
        self.items = []
        self.owners = set()
        self.registered = False
        self.showing, self.refusing = True, False

    def late(self, kind, reply, *value):
        delay = self.delays[kind]
        if delay is not None:
            GLib.timeout_add(int(delay * 1000), lambda: reply(*value))

    @dbus.service.method(PROPS, in_signature="ss", out_signature="v", async_callbacks=("reply", "error"))
    def Get(self, interface, name, reply, error):
        if name == "RegisteredStatusNotifierItems":
            self.late("host", reply, dbus.Array(self.items, signature="s"))
        else:
            self.late("host", reply, dbus.Boolean(self.showing))

    @dbus.service.method(link.WATCHER, in_signature="s", async_callbacks=("reply", "error"), sender_keyword="sender")
    def RegisterStatusNotifierItem(self, item, reply, error, sender=None):
        if self.refusing:
            error(dbus.DBusException("refused"))
            return
        self.items.append(item + "/StatusNotifierItem")
        self.owners.add(self.connection.call_blocking(
            dbus.BUS_DAEMON_NAME, dbus.BUS_DAEMON_PATH, dbus.BUS_DAEMON_IFACE,
            "GetConnectionUnixProcessID", "s", (sender,)))
        self.registered = True
        self.late("register", reply)


def hides(s, **delays):
    s.watcher.start(**delays)
    window = s.window()
    player = s.ready(window)
    s.close_window()
    assert window.poll() is None and s.runtime_pid() == player, "Close stopped the player"
    return window


def stays_hidden(s, seconds):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        assert not s.shown(), "the window came back while the tray was there"
        time.sleep(0.02)


def slow_host(s):
    """The first answer comes too late for the start. The window hides, and returns once the tray is gone."""
    hides(s, host=0.4)
    stays_hidden(s, 7)
    s.watcher.items.clear()
    s.until(s.shown, "no window and no icon", 8)


def slow_register(s):
    hides(s, register=0.4)
    stays_hidden(s, 1)


def exits(s, seconds):
    """Without an icon to come back by, Close ends the window and its player."""
    window = s.window()
    s.until(lambda: s.shown() and s.instance().get("runtime_state") == "ready", "window start")
    top, = s.shown()
    atom = s.display.intern_atom
    top.send_event(link.protocol.event.ClientMessage(
        window=top, client_type=atom("WM_PROTOCOLS"),
        data=(32, [atom("WM_DELETE_WINDOW"), link.X.CurrentTime, 0, 0, 0])))
    s.display.sync()
    s.until(lambda: window.poll() is not None, "Close did not end the window", seconds)
    assert window.returncode == 0


def silent_tray(s):
    s.watcher.start(host=None, register=None)
    exits(s, 8)


def refused_icon(s):
    s.watcher.start(host=0.4)
    s.watcher.refusing = True
    exits(s, 8)


def hidden_icons(s):
    s.watcher.start(host=0.4)
    s.watcher.showing = False
    exits(s, 8)


def no_tray(s):
    s.watcher.start()
    dbus.SessionBus().release_name(link.WATCHER)
    exits(s, 8)


def main():
    if os.getenv("MUZAITEN_STATE_ROOT") != "/tmp/profile" or not os.getenv("DBUS_SESSION_BUS_ADDRESS"):
        sys.exit("Run inside tools/test-session with a private bus.")
    os.environ.update(SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy", MUZAITEN_AUDIO_SINK="fakesink")
    dbus.mainloop.glib.threads_init()
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    # The tray answers while a request to the window is waiting.
    threading.Thread(target=GLib.MainLoop().run, daemon=True).start()
    link.Watcher = Tray
    session, failed = link.Session(sys.argv[1]), 0
    for case in (slow_host, slow_register, silent_tray, refused_icon, hidden_icons, no_tray):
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
