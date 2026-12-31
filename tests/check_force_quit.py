"""Force quit a player whose helper changes its program while the command runs.

Run in tools/test-session BUILD python3 -IB tests/check_force_quit.py ABSOLUTE_CLI.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess as sp
import sys
import tempfile
import time


def until(predicate, label, seconds=12):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        value = predicate()
        if value:
            return value
        time.sleep(0.02)
    raise AssertionError(label)


def ended(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].startswith(" Z")
    except FileNotFoundError:
        return True


def helper_that_starts_another_program(cli):
    """A helper seen between its start and its own program is still stopped."""
    sleep = shutil.which("sleep")
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp).resolve()
        env = os.environ | {"MUZAITEN_STATE_ROOT": str(root / "profile"), "MUZAITEN_EXTENSIONS_PATH": str(root),
                            "MUZAITEN_AUDIO_SINK": "fakesink"}
        digest = hashlib.sha1(str(root / "profile/state").encode()).hexdigest()[:8]
        endpoint = Path(os.environ["XDG_RUNTIME_DIR"]) / f"muzaiten-{digest}.sock"
        script, marker, change = root / "helper.py", root / "pid", root / "change"
        fixture = Path(__file__).resolve().parent / "fixtures/extension_e1b_fixture.py"
        # An ignored signal stays ignored in the program that takes over.
        worker = ("import os,signal,time; signal.signal(signal.SIGTERM, signal.SIG_IGN)\n"
                  f"open({str(marker)!r},'w').write(str(os.getpid()))\n"
                  f"while not os.path.exists({str(change)!r}): time.sleep(0.01)\n"
                  f"os.execv({sleep!r}, ['sleep', '45'])")
        script.write_text("#!/usr/bin/python3\nimport os,sys,subprocess\n"
                          f"subprocess.Popen([sys.executable,'-c',{worker!r}], start_new_session=True, "
                          "stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)\n"
                          f"os.execv({str(fixture)!r}, [{str(fixture)!r}, '--id', 'test.quit'])\n")
        script.chmod(0o700)
        (root / "fixture.extension.json").write_text(json.dumps(dict(
            manifest_version=1, id="test.quit", name="Quit test", version="1.0",
            executable=str(script), protocol_versions=[1], capabilities=["connections"])))
        player = sp.Popen([cli.with_name("muzaiten-runtime")], stderr=sp.DEVNULL, env=env)
        worker_pid = 0
        try:
            until(endpoint.exists, "player start")
            for verb in ("enable", "connect"):
                sp.run([cli, "extensions", verb, "test.quit"], check=True, capture_output=True, timeout=8, env=env)
            worker_pid = int(until(lambda: marker.exists() and marker.read_text(), "helper start"))
            program = Path(f"/proc/{worker_pid}/exe")
            quit_command = sp.Popen([cli, "quit", "--force", "--json", "--timeout", "2000"],
                                    stdout=sp.PIPE, text=True, env=env)
            until(lambda: player.poll() is not None, "player did not leave")
            change.touch()
            until(lambda: program.resolve() == Path(sleep).resolve(), "helper kept its program")
            reply = json.loads(quit_command.communicate(timeout=20)[0])
            assert reply["ok"], reply
            assert any(row["pid"] == worker_pid and row["method"] == "killed" for row in reply["stopped"]), reply
            assert ended(worker_pid), "helper still runs"
        finally:
            if player.poll() is None:
                player.kill()
            player.wait()
            if worker_pid and not ended(worker_pid):
                os.kill(worker_pid, 9)


if __name__ == "__main__":
    if (os.getenv("HOME"), os.getenv("XDG_RUNTIME_DIR")) != ("/tmp/home", "/tmp/run"):
        sys.exit("Run inside tools/test-session.")
    helper_that_starts_another_program(Path(sys.argv[1]).absolute())
    print("PASS helper_that_starts_another_program")
