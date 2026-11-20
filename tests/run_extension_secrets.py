"""Run extension tests on a fresh, non-activating bus and private roots."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time


SERVICE = "org.freedesktop.secrets"
SENTINEL = b"synthetic-credential-fixture"
PASSWORD = b"synthetic-disposable-collection\n"


def bus(method, *args):
    return subprocess.run(
        ["gdbus", "call", "--session", "--dest", "org.freedesktop.DBus",
         "--object-path", "/org/freedesktop/DBus", "--method", "org.freedesktop.DBus." + method, *args],
        capture_output=True, timeout=5, check=True,
    ).stdout


def child(binary, fixture, case, root):
    address = os.environ["DBUS_SESSION_BUS_ADDRESS"].split(",", 1)[0]
    process = subprocess.run(
        [binary, case], env={**os.environ, "MUZAITEN_SECRETS_TEST_BUS": address, "MUZAITEN_STATE_ROOT": str(root),
                             "MUZAITEN_SECRETS_FIXTURE": fixture},
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=75,
    )
    if SENTINEL in process.stdout:
        raise RuntimeError("synthetic credential appeared in captured output")
    sys.stdout.buffer.write(process.stdout)
    sys.stdout.buffer.flush()
    if process.returncode:
        raise RuntimeError("test process failed")
    for artifact in root.rglob("*"):
        if artifact.is_file() and not artifact.is_symlink() and SENTINEL in artifact.read_bytes():
            raise RuntimeError("synthetic credential appeared in private application storage")


def keyring_run(binary, fixture, case, root):
    if bus("NameHasOwner", SERVICE) != b"(false,)\n":
        raise RuntimeError("private bus already has a Secret Service owner")
    daemon = subprocess.Popen(
        ["gnome-keyring-daemon", "--foreground", "--unlock", "--components=secrets",
         "--control-directory", os.environ["XDG_RUNTIME_DIR"] + "/keyring"],
        stdin=subprocess.PIPE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
    )
    try:
        daemon.stdin.write(PASSWORD)
        daemon.stdin.close()
        # The daemon's control socket is private. Wait only for its bus ownership.
        deadline = time.monotonic() + 5
        while bus("NameHasOwner", SERVICE) == b"(false,)\n":
            if daemon.poll() is not None or time.monotonic() > deadline:
                raise RuntimeError("the disposable Secret Service did not start")
            time.sleep(0.025)
        expected = f"(uint32 {daemon.pid},)\n".encode()
        if bus("GetConnectionUnixProcessID", SERVICE) != expected:
            raise RuntimeError("the owner on this bus is not the disposable daemon")
        child(binary, fixture, case, root)
    finally:
        daemon.terminate()
        try:
            daemon.wait(timeout=5)
        except subprocess.TimeoutExpired:
            daemon.kill()
            daemon.wait(timeout=5)


def inside(binary, fixture, kind, root):
    root = Path(root)
    if os.environ.get("DBUS_SESSION_BUS_ADDRESS", "").split(",", 1)[0] != f"unix:path={root}/session-bus":
        raise RuntimeError("refusing the credential test outside its private bus")
    app = root / "app"
    if kind == "fake":
        child(binary, fixture, "keyringFaults", app)
        child(binary, fixture, "retainedAfterFaults", app)
        return
    app.mkdir()
    alias = root / "profile-alias"
    alias.symlink_to(app, target_is_directory=True)
    keyring_run(binary, fixture, "writeDurable", alias)
    clone = root / "clone"
    shutil.copytree(app, clone)
    keyring_run(binary, fixture, "clonedProfile", clone)
    keyring_run(binary, fixture, "reopenDurable", app)


def main():
    if sys.argv[1] == "--inside":
        inside(*sys.argv[2:])
        return 0
    binary, fixture, kind = sys.argv[1:]
    if kind == "daemon" and not shutil.which("gnome-keyring-daemon", path="/usr/bin:/bin"):
        print("gnome-keyring-daemon is required for the disposable persistent-keyring test")
        return 77
    with tempfile.TemporaryDirectory(prefix="muz-s-") as directory:
        root = Path(directory)
        bus_config = root / "bus.conf"
        bus_config.write_text(f"""<!DOCTYPE busconfig PUBLIC
          "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
          "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
          <busconfig>
            <type>session</type><listen>unix:path={root}/session-bus</listen><auth>EXTERNAL</auth>
            <policy context="default"><allow send_destination="*"/><allow receive_sender="*"/>
            <allow own="*"/></policy>
          </busconfig>""")
        # An allowlist drops desktop sockets, existing buses and keyring controls.
        env = {"PATH": "/usr/bin:/bin", "LANG": "C.UTF-8", "QT_QPA_PLATFORM": "offscreen"}
        for key, subdir in {"HOME": "home", "XDG_CONFIG_HOME": "config", "XDG_CACHE_HOME": "cache",
                            "XDG_DATA_HOME": "data", "XDG_STATE_HOME": "state",
                            "XDG_RUNTIME_DIR": "runtime"}.items():
            path = root / subdir
            path.mkdir(mode=0o700)
            env[key] = str(path)
        env["XDG_DATA_DIRS"] = str(root / "data")
        env["XDG_CONFIG_DIRS"] = str(root / "config")
        return subprocess.run(
            ["dbus-run-session", "--config-file=" + str(bus_config), "--",
             sys.executable, __file__, "--inside", binary, fixture, kind, directory],
            env=env, timeout=220,
        ).returncode


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        print("Private extension secret test failed:", type(error).__name__, file=sys.stderr)
        if type(error) is RuntimeError:
            print(error, file=sys.stderr)
        sys.exit(1)
