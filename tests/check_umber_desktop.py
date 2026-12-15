"""Run with python3 tests/check_umber_desktop.py build/muzaiten-umber.

Requires a build with sd-bus, Xvfb, dbus-python, PyGObject and python-xlib.
The fixture owns a private desktop, session bus and temporary profile.
"""

import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib
from Xlib import X, XK, Xatom, display, protocol
from Xlib.ext import xtest

WATCHER = "org.kde.StatusNotifierWatcher"
SAVER = "org.freedesktop.ScreenSaver"
ITEM = "org.kde.StatusNotifierItem"
APP = "org.11xx.muzaiten"


class Watcher(dbus.service.Object):
    registration = None
    accept = False

    @dbus.service.method(dbus.PROPERTIES_IFACE, in_signature="ss", out_signature="v")
    def Get(self, interface, name):
        assert (interface, name) == (WATCHER, "IsStatusNotifierHostRegistered")
        return dbus.Boolean(True)

    @dbus.service.method(WATCHER, in_signature="s", out_signature="")
    def RegisterStatusNotifierItem(self, name):
        self.registration = str(name)
        if not self.accept:
            raise dbus.DBusException("Registration refused", name="org.freedesktop.DBus.Error.Failed")

    @dbus.service.signal(WATCHER, signature="s")
    def StatusNotifierItemUnregistered(self, name):
        pass


class ScreenSaver(dbus.service.Object):
    inhibits = 0

    @dbus.service.method(SAVER, in_signature="ss", out_signature="u")
    def Inhibit(self, app, reason):
        self.inhibits += 1
        return 1

    @dbus.service.method(SAVER, in_signature="u", out_signature="")
    def UnInhibit(self, cookie):
        pass


def until(condition, description):
    context = GLib.MainContext.default()
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        while context.iteration(False):
            pass
        if condition():
            return
        time.sleep(0.01)
    raise AssertionError(description)


def exercise(binary):
    dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
    bus = dbus.SessionBus()
    # Keep SDL and the portal appearance worker on the fixture bus.
    _portal = dbus.service.BusName("org.freedesktop.portal.Desktop", bus, do_not_queue=True)
    screen = ScreenSaver(dbus.service.BusName(SAVER, bus, do_not_queue=True), "/org/freedesktop/ScreenSaver")
    x = display.Display()
    root = x.screen().root

    def windows():
        return [w for w in root.query_tree().children
                if w.get_attributes().map_state == X.IsViewable and w.get_wm_name() == "Muzaiten"]

    def close():
        window = windows()[0]
        window.send_event(protocol.event.ClientMessage(
            window=window, client_type=x.intern_atom("WM_PROTOCOLS"),
            data=(32, [x.intern_atom("WM_DELETE_WINDOW"), X.CurrentTime, 0, 0, 0])))
        x.sync()

    for mode in ("absent", "reject", "accept", "inhibit-control"):
        if mode == "reject":
            watcher = Watcher(dbus.service.BusName(WATCHER, bus, do_not_queue=True), "/StatusNotifierWatcher")
        if mode == "accept":
            watcher.registration = None
            watcher.accept = True
        env = dict(os.environ)
        args = [binary, "--demo-fixture", "--no-start-runtime", "--backend", "cpu"]
        if mode == "inhibit-control":
            env["SDL_VIDEO_ALLOW_SCREENSAVER"] = "0"
            args.append("--no-tray")
        proc = subprocess.Popen(args, env=env)
        try:
            until(windows, "missing main window")
            if mode in ("reject", "accept"):
                until(lambda: watcher.registration, "registration was never attempted")
            window = windows()[0]
            assert window.get_wm_class()[1] == APP, window.get_wm_class()
            until(lambda: window.get_full_property(x.intern_atom("_NET_WM_ICON"), X.AnyPropertyType),
                  "missing application icon")
            if mode == "accept":
                item = bus.get_object(watcher.registration, "/StatusNotifierItem")
                props = dbus.Interface(item, dbus.PROPERTIES_IFACE)
                menu = dbus.Interface(bus.get_object(watcher.registration, "/MenuBar"), "com.canonical.dbusmenu")

                def entries():
                    _, layout = menu.GetLayout(0, -1, [])
                    return {str(fields.get("label")): key for key, fields, _ in layout[2]}

                assert props.Get(ITEM, "IconName") == APP and props.Get(ITEM, "IconPixmap")
                expected = {"Hide muzaiten", "Play / pause", "Next", "Previous", "Stop", "Quit", "Detach and Quit"}
                assert expected <= entries().keys()
                activate = dbus.Interface(item, ITEM).Activate
                activate(0, 0)
                until(lambda: props.Get(ITEM, "Status") == "Passive" and windows(), "primary activation hid the window")
                # An explicit tray hide survives dismissal of a sibling.
                # Opening the queue specifically requests a visible parent.
                def sibling():
                    return [w for w in root.query_tree().children if w.get_attributes().map_state == X.IsViewable
                            and "Now Playing" in (w.get_wm_name() or "")]

                def press(win, key):
                    win.set_input_focus(X.RevertToParent, X.CurrentTime)
                    code = x.keysym_to_keycode(XK.string_to_keysym(key))
                    xtest.fake_input(x, X.KeyPress, code)
                    xtest.fake_input(x, X.KeyRelease, code)
                    x.sync()

                for key in ("Escape", "q"):
                    press(windows()[0], "F11")
                    until(sibling, "missing fullscreen window")
                    menu.Event(entries()["Hide muzaiten"], "clicked", dbus.Int32(0), 0)
                    until(lambda: not windows() and sibling() and "Show muzaiten" in entries(),
                          "could not hide Classic during fullscreen playback")
                    press(sibling()[0], key)
                    until(lambda: not sibling(), "fullscreen window did not close")
                    if key == "Escape":
                        time.sleep(.25)
                        assert not windows() and "Show muzaiten" in entries(), "Escape undid the explicit tray hide"
                        menu.Event(entries()["Show muzaiten"], "clicked", dbus.Int32(0), 0)
                    until(lambda: windows() and "Hide muzaiten" in entries(), "Classic did not return on request")
                # Model a window manager announcing a minimized window on Xvfb.
                minimized = windows()[0]
                minimized.change_property(x.intern_atom("_NET_WM_STATE"), Xatom.ATOM, 32,
                                          [x.intern_atom("_NET_WM_STATE_HIDDEN")])
                x.sync()
                until(lambda: "Show muzaiten" in entries(), "minimized window still offered Hide")
                minimized.unmap()
                x.sync()
                activate(0, 0)
                until(windows, "activation did not remap the minimized window")
                minimized.delete_property(x.intern_atom("_NET_WM_STATE"))
                x.sync()
                until(lambda: "Hide muzaiten" in entries() and windows(), "activation did not restore")
                close()
                until(lambda: not windows(), "close did not hide to the tray")
                until(lambda: props.Get(ITEM, "Status") == "Active", "hidden icon stayed passive")
                menu.Event(entries()["Show muzaiten"], "clicked", dbus.Int32(0), 0)
                until(lambda: windows() and "Hide muzaiten" in entries(), "menu Show failed")
                menu.Event(entries()["Hide muzaiten"], "clicked", dbus.Int32(0), 0)
                until(lambda: not windows(), "menu Hide failed")
                activate(0, 0)
                until(windows, "primary activation failed")
                close()
                until(lambda: not windows(), "second close failed")
                watcher.StatusNotifierItemUnregistered(watcher.registration + "/StatusNotifierItem")
                until(windows, "lost registration stranded a hidden client")
            close()
            until(lambda: proc.poll() is not None, f"{mode} left a running client")
            assert proc.returncode == 0, proc.returncode
            assert bool(screen.inhibits) == (mode == "inhibit-control"), screen.inhibits
            print(mode, "passed")
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(dir=Path(sys.argv[1]).resolve().parent) as home:
        env = dict(PATH=os.environ["PATH"], HOME=home, XDG_RUNTIME_DIR=home, LANG="C.UTF-8",
                   MUZAITEN_STATE_ROOT=home + "/profile", MUZAITEN_DEMO_SILENT_AUDIO="1",
                   MUZAITEN_LASTFM_API_KEY="", MUZAITEN_LASTFM_SHARED_SECRET="",
                   QT_QPA_PLATFORM="offscreen", SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy",
                   SDL_FRAMEBUFFER_ACCELERATION="0")
        subprocess.run(["dbus-run-session", "--", "xvfb-run", "-a", sys.executable, "-B", "-c",
                        "import sys; from check_umber_desktop import exercise; exercise(sys.argv[1])",
                        str(Path(sys.argv[1]).resolve())], cwd=Path(__file__).parent, env=env, check=True)
