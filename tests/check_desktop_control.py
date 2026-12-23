"""Drive a selected synthetic headless runtime and its helpers over the public CLI."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import subprocess
import sys
import time

if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT")) != ("/tmp/home", "/tmp/profile"):
    sys.exit("Run inside tools/test-session.")
build = Path(sys.argv.pop(1)).resolve()
tests = Path(__file__).resolve().parent
sys.path.insert(0, str(tests / "bridge"))
sys.argv[1:] = [
    str(build / "muzaiten"),
    str(build / "muzaiten-runtime"),
    str(tests / "musicdata/contract.tar.gz"),
]
from check_cutover import LegacyCutover

EXT = "example.measure"


def ctl(env, *args, success=True, timeout=22):
    proc = subprocess.run(
        [build / "muzaiten", "--json", *args],
        env=env,
        text=True,
        capture_output=True,
        timeout=timeout,
    )
    assert (proc.returncode == 0) == success, (args, proc.returncode, proc.stdout, proc.stderr)
    return json.loads(proc.stdout) if proc.stdout.strip() else {}


def wait_runtime_ready(env, host, timeout=15.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        assert host.poll() is None, f"muzaiten-runtime exited early ({host.returncode})"
        proc = subprocess.run(
            [build / "muzaiten", "--json", "runtime", "status"],
            env=env,
            text=True,
            capture_output=True,
            timeout=5,
        )
        if proc.returncode == 0 and proc.stdout.strip():
            payload = json.loads(proc.stdout)
            if payload.get("startup_complete") is True:
                return payload
        time.sleep(0.05)
    raise AssertionError("Timed out waiting for muzaiten-runtime startup_complete")


@contextmanager
def desktop(env, trace):
    with trace.open("w") as stream, subprocess.Popen(
        [build / "muzaiten-runtime"],
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=stream,
    ) as host:
        try:
            yield host
        finally:
            if host.poll() is None:
                host.terminate()
                try:
                    host.wait(5)
                except subprocess.TimeoutExpired:
                    host.kill()


def quit_and_verify(env, host):
    ctl(env, "runtime", "stop", "--wait", "--timeout", "15000")
    assert host.wait(5) == 0, host.returncode
    ctl(env, "runtime", "status", success=False)
