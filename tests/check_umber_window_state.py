"""Check that a maximized window is still maximized after it was minimized and closed.

Run in tools/test-session BUILD xvfb-run -a python3 -IB tests/check_umber_window_state.py ABSOLUTE_UMBER.
"""
import ctypes as c
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time

x11 = c.CDLL("libX11.so.6")
x11.XOpenDisplay.restype = x11.XDefaultRootWindow.restype = x11.XInternAtom.restype = c.c_ulong
x11.XInternAtom.argtypes = [c.c_ulong, c.c_char_p, c.c_int]
x11.XDefaultRootWindow.argtypes = x11.XFlush.argtypes = [c.c_ulong]
x11.XQueryTree.argtypes = [c.c_ulong, c.c_ulong] + [c.c_void_p] * 4
x11.XFetchName.argtypes = [c.c_ulong, c.c_ulong, c.c_void_p]
x11.XChangeProperty.argtypes = [c.c_ulong] * 4 + [c.c_int] * 2 + [c.c_void_p, c.c_int]
display = x11.XOpenDisplay(None)
assert display, "no X display"


def main_window():
    root, parent, count = c.c_ulong(), c.c_ulong(), c.c_uint()
    children = c.POINTER(c.c_ulong)()
    x11.XQueryTree(display, x11.XDefaultRootWindow(display), c.byref(root), c.byref(parent),
                   c.byref(children), c.byref(count))
    for window in children[:count.value]:
        name = c.c_char_p()
        if x11.XFetchName(display, window, c.byref(name)) and name.value == b"Muzaiten":
            return window


def set_state(window, *names):
    """Report a window state as a window manager does."""
    atoms = [x11.XInternAtom(display, b"_NET_WM_STATE_" + name, 0) for name in names]
    x11.XChangeProperty(display, window, x11.XInternAtom(display, b"_NET_WM_STATE", 0), 4, 32, 0,
                        (c.c_ulong * len(atoms))(*atoms), len(atoms))
    x11.XFlush(display)
    time.sleep(0.5)


def saved(*states):
    with tempfile.TemporaryDirectory(prefix="umber-window-") as profile:
        env = dict(os.environ, MUZAITEN_STATE_ROOT=profile, SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy")
        with sp.Popen([sys.argv[1], "--no-start-runtime", "--no-tray", "--backend", "cpu"], env=env) as desktop:
            try:
                deadline = time.monotonic() + 20
                while not (window := main_window()) and time.monotonic() < deadline:
                    time.sleep(0.1)
                assert window, "no window"
                time.sleep(1)
                for state in states:
                    set_state(window, *state)
            finally:
                desktop.terminate()
                desktop.wait(10)
        session = next(Path(profile).rglob("session.state")).read_text()
        return "window_maximized=1" in session.splitlines()


maximized = (b"MAXIMIZED_VERT", b"MAXIMIZED_HORZ")
assert not saved(maximized, ()), "a restored window is saved as maximized"
assert saved(maximized), "a maximized window is not saved"
assert saved(maximized, (b"HIDDEN",)), "a minimized window forgets that it was maximized"
print("window state kept")
