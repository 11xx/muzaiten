"""Drive a selected, synthetic desktop and its approved helper over the public CLI."""
from contextlib import closing, contextmanager
from pathlib import Path
import json
import os
import re
import shutil
import signal
import sqlite3
import subprocess
import sys
import time

if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("QT_QPA_PLATFORM")) != (
        "/tmp/home", "/tmp/profile", "offscreen"):
    sys.exit("Run inside tools/test-session.")
build = Path(sys.argv.pop(1)).resolve()
tests = Path(__file__).resolve().parent
sys.path.insert(0, str(tests / "bridge"))
sys.argv[1:] = [str(build / "muzaiten"), str(build / "muzaiten-desktop"), str(tests / "musicdata/contract.tar.gz")]
from check_cutover import LegacyCutover

EXT = "example.measure"


def ctl(env, *args, success=True):
    proc = subprocess.run([build / "muzaiten", "--json", *args], env=env, text=True,
                          capture_output=True, timeout=22)
    assert (proc.returncode == 0) == success, (args, proc.returncode, proc.stdout, proc.stderr)
    return json.loads(proc.stdout)


@contextmanager
def desktop(env, trace):
    with trace.open("w") as stream, subprocess.Popen([build / "muzaiten", "gui", "--ui", "qt"], env=env, stderr=stream) as host:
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
    reply = ctl(env, "quit", "--wait", "--timeout", "15000")
    assert reply["pid"] == host.pid and reply["exited"] and reply["exit_code"] == 0, reply
    assert host.poll() == 0
    assert not ctl(env, "instance", success=False)["ok"]


def main(case):
    case.setUp()
    with closing(sqlite3.connect(case.library)) as db, db:
        db.execute("DELETE FROM app_settings WHERE key='lastfm.sessionKey'")
        db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline','true',1)")
    with closing(sqlite3.connect(case.state / "state.sqlite")) as db, db:
        db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/secret-backend','session-memory',1)")
    with closing(sqlite3.connect(case.history)) as db, db:
        db.execute("DELETE FROM listen_deliveries")
        db.execute("UPDATE listens SET owed_lastfm=0,owed_listenbrainz=0")
    case.prepare("measure")
    generation = case.cutover("confirm")["selected"]
    (case.state / f"recovery-{generation}.json").write_text('{"decision":"declined"}')
    directory = case.root.parent / "helper"
    directory.mkdir()
    shutil.copy2(tests / "fixtures/extension_e1b_fixture.py", directory / "helper.py")
    (directory / "helper.py").chmod(0o700)
    manifest = dict(manifest_version=1, id=EXT, name="Measurement fixture", version="1.0",
                    executable="helper.py", args=["--id", EXT, "--fault", "agent-drive"], protocol_versions=[1],
                    capabilities=["media.resolve", "playback.report", "connections", "lease", "catalogue"],
                    destinations=[{"id": "home", "label": "Home"}, {"id": "library", "label": "Library"},
                                  {"id": "playlists", "label": "Playlists"}])
    (directory / "fixture.extension.json").write_text(json.dumps(manifest))
    env = dict(case.selected(), MUZAITEN_AUDIO_SINK="fakesink", MUZAITEN_EXTENSIONS_PATH=str(directory),
               MUZAITEN_REFUSE_SECOND_INSTANCE="1")
    env.pop("MUZAITEN_DEMO_SILENT_AUDIO", None)
    trace = directory / "desktop.log"
    # The phase deadline covers both the missing owner and the runtime opening its stores.
    with subprocess.Popen([build / "muzaiten", "startup", "--wait", "runtime_ready", "--timeout", "15000", "--json"],
                          env=env, stdout=subprocess.PIPE) as cold_wait:
        time.sleep(1.25)
        assert cold_wait.poll() is None
        with closing(sqlite3.connect(case.data / "generations" / generation / "core.sqlite")) as busy:
            busy.execute("PRAGMA locking_mode=EXCLUSIVE")
            busy.execute("BEGIN EXCLUSIVE")
            with subprocess.Popen([build / "muzaiten", "--json", "status"], env=env,
                                  stdout=subprocess.PIPE) as early_status:
                time.sleep(.15)
                assert early_status.poll() is None, "runtime command failed before the owner could appear"
                with desktop(env, trace) as delayed:
                    output, _ = early_status.communicate(timeout=3)
                    assert early_status.returncode != 0 and "starting" in json.loads(output)["error"], output
                    assert not ctl(env, "instance", "--wait")["startup_complete"]
                    # A connected phase wait must survive a slow storage open as well.
                    with subprocess.Popen([build / "muzaiten", "startup", "--wait", "runtime_ready", "--timeout", "15000", "--json"],
                                          env=env, stdout=subprocess.PIPE) as phase_wait:
                        time.sleep(1.1)
                        busy.rollback()
                        busy.close()
                        for waiting in (cold_wait, phase_wait):
                            output, _ = waiting.communicate(timeout=16)
                            assert waiting.returncode == 0 and json.loads(output)["ok"], (waiting.args, output, trace.read_text())
                    quit_and_verify(env, delayed)
    with desktop(env, trace) as host:
        identity = ctl(env, "instance", "--wait", "--timeout", "15000")
        assert identity["pid"] == host.pid and identity["null_sink"] and identity["version"], identity
        assert identity["tray_icon"] is False, identity
        assert re.fullmatch(r"[a-f0-9]{64}", identity["profile"]), identity
        timeline = ctl(env, "startup", "--wait", "runtime_ready", "--timeout", "15000")
        assert {"runtime_ready", "storage_ready", "queue_restored", "main"} <= {
            row["phase"] for row in timeline["phases"] if row["ok"]}, timeline
        elapsed = [row["ms"] for row in timeline["phases"]]
        assert elapsed == sorted(elapsed) and elapsed[0] >= 0
        assert ctl(env, "instance")["startup_complete"]
        refused = subprocess.run([build / "muzaiten", "gui", "--ui", "qt"], env=env, capture_output=True, timeout=5)
        assert refused.returncode and b"own" in refused.stderr.lower(), refused
        activate = subprocess.run([build / "muzaiten", "gui", "--ui", "qt"], env=dict(env, MUZAITEN_REFUSE_SECOND_INSTANCE="0"),
                                  capture_output=True, timeout=5)
        assert activate.returncode == 0 and ctl(env, "instance")["pid"] == host.pid, activate
        for options, duration in (([], 5), (["--timeout", "1250"], 1.25)):
            started = time.monotonic()
            assert not ctl(env, "startup", "--wait", "absent", *options, success=False)["ok"]
            assert duration <= time.monotonic() - started < duration + 2
        assert not ctl(env, "playback-timing", "--last", "--wait", "absent", "--timeout", "60", success=False)["ok"]

        ctl(env, "extensions", "enable", EXT)
        ctl(env, "extensions", "connect", EXT)
        until = time.monotonic() + 6
        while not any(conn["connected"] for entry in ctl(env, "extensions", "status", EXT)["extensions"]
                      for conn in entry["connections"]):
            assert time.monotonic() < until, "helper did not connect"
            time.sleep(.03)
        for tab in ("home", "library", "playlists"):
            target = f"extension:{EXT}/{tab}"
            opened = ctl(env, "navigate", target, "--wait", "--timeout", "10000")
            assert opened["ready"], opened
            state = ctl(env, "ui", "state")
            assert state["section"] == "extensions" and state["tab"] == tab
            assert any(view["target"] == target and view["ready"] for view in state["views"]), state
        ctl(env, "play-extension", EXT, "typed-refusal")
        until = time.monotonic() + 6
        while True:
            state = ctl(env, "ui", "state")
            lines = ctl(env, "extensions-log", EXT)["lines"]
            if {"code": "rendition_unavailable"} in state["banners"] and lines:
                break
            assert time.monotonic() < until, (state, lines)
            time.sleep(.03)
        def check_lines(lines):
            assert "helper_stderr reason=below_floor" in lines, lines
            assert set(lines) <= {"helper_stderr", "helper_stderr reason=below_floor"}, lines
            assert len(lines) <= 200 and sum(len(line.encode()) + 1 for line in lines) <= 65536
        check_lines(lines)
        assert ctl(env, "extensions", "status", EXT)["extensions"][0]["diagnostic_count"] == len(lines)
        ctl(env, "extensions", "disable", EXT)
        check_lines(ctl(env, "extensions-log", EXT)["lines"])
        ctl(env, "extensions", "enable", EXT)
        ctl(env, "extensions", "connect", EXT)
        until = time.monotonic() + 6
        while not any(c["connected"] for c in ctl(env, "extensions", "status", EXT)["extensions"][0]["connections"]):
            assert time.monotonic() < until
            time.sleep(.03)
        ctl(env, "play-extension", EXT, "fixture-private-label")
        until = time.monotonic() + 6
        while True:
            state = ctl(env, "ui", "state")
            assert "fixture-private-label" not in json.dumps(state), state
            if {"code": "unavailable"} in state["banners"]:
                break
            assert time.monotonic() < until, state
            time.sleep(.03)
        lines = ctl(env, "extensions-log", EXT)["lines"]
        assert len(lines) == 200 and set(lines) == {"helper_stderr", "helper_stderr reason=player_declined"}, lines
        assert ctl(env, "extensions", "status", EXT)["extensions"][0]["diagnostic_count"] == 200
        attempts = []
        for item in ("native-first", "native-second"):
            attempt = ctl(env, "play-extension", EXT, item)["correlation"]
            response = ctl(env, "playback-timing", "--correlation", attempt, "--wait", "first-audio-rendered",
                           "--timeout", "10000")
            play, = response["plays"]
            assert play["correlation"] == attempt and attempt not in attempts
            attempts.append(attempt)
            rows = play["rows"]
            assert any(row["stage"] == "first-audio-rendered" and row["process"] == "ext:" + EXT
                       and not row["ok"] for row in rows)
            stages = {row["stage"]: row for row in rows if row["process"] == "host" or row["stage"] == "resolve.received"}
            assert all(stages[key]["ok"] for key in (
                "play-request", "resolve-link", "resolve-dispatch", "resolve.received", "resolve-reply",
                "handle-accepted", "durable-start-committed", "backend-open", "preroll", "first-audio-rendered")), rows
            assert stages["resolve.received"]["process"] == "ext:" + EXT
            assert stages["resolve.received"]["correlation"] == stages["resolve-reply"]["correlation"]
            assert stages["first-audio-rendered"]["ms"] > stages["play-request"]["ms"]
            assert item not in json.dumps(rows) and "private-stderr-canary" not in json.dumps(rows)
            assert ctl(env, "playback-timing", "--last")["plays"][0]["correlation"] == attempt
        ctl(env, "pause")
        assert len(ctl(env, "playback-timing")["plays"]) >= 2
        quit_and_verify(env, host)
    assert not any(line.startswith("playback ") for line in trace.read_text().splitlines())

    folder = case.data / "generations" / generation
    state = folder / "bridge-runtime/state/state.sqlite"
    outbox = state.with_name("extensions.sqlite")
    with closing(sqlite3.connect(state)) as db:
        saved, = db.execute("SELECT value FROM settings WHERE key='playback.state'").fetchone()
        assert json.loads(saved)["state"] == "paused", saved
        assert all("fakesink" not in str(v) for v, in db.execute("SELECT value FROM settings"))
    with closing(sqlite3.connect(outbox)) as db, db:
        report = b'{"session":"measurement-pending","event_seq":1,"kind":"started"}'
        db.execute("INSERT INTO sessions(extension_id,session,event_seq,payload,ended) VALUES(?,?,1,?,0)",
                   ("offline.fixture", "measurement-pending", report))
    # Hold the writer during the next launch. The GUI endpoint must accept quit before recovery.
    with closing(sqlite3.connect(folder / "core.sqlite")) as writer:
        queue = writer.execute("SELECT * FROM occurrence ORDER BY occurrence_rid").fetchall()
        assert queue
        writer.execute("PRAGMA locking_mode=EXCLUSIVE")
        writer.execute("BEGIN EXCLUSIVE")
        with desktop(dict(env, MUZAITEN_STARTUP_TIMING="1"), trace) as host:
            assert not ctl(env, "instance", "--wait")["startup_complete"]
            for command in (("status",), ("extensions", "status")):
                assert "starting" in ctl(env, *command, success=False)["error"], command
            assert ctl(env, "quit")["requested"]
            writer.rollback()
            writer.close()
            assert host.wait(10) == 0, trace.read_text()
            assert "startup queue_restored " not in trace.read_text(), trace.read_text()
    with closing(sqlite3.connect(folder / "core.sqlite")) as reader:
        assert reader.execute("SELECT * FROM occurrence ORDER BY occurrence_rid").fetchall() == queue
    with closing(sqlite3.connect(state)) as db:
        assert db.execute("SELECT value FROM settings WHERE key='playback.state'").fetchone() == (saved,)
    with closing(sqlite3.connect(outbox)) as db:
        assert db.execute("SELECT payload,ended FROM sessions WHERE session='measurement-pending'").fetchone() == (report, 0)
    # Freeze the GUI after it owns the socket. A connected quit client must observe a process
    # death even when the desktop cannot send its final shutdown receipt.
    with desktop(env, trace) as host:
        assert ctl(env, "instance", "--wait")["pid"] == host.pid
        host.send_signal(signal.SIGSTOP)
        _, status = os.waitpid(host.pid, os.WUNTRACED)
        assert os.WIFSTOPPED(status)
        with subprocess.Popen([build / "muzaiten", "quit", "--wait", "--json"], env=env,
                              text=True, stdout=subprocess.PIPE) as waiter:
            until = time.monotonic() + 4
            while time.monotonic() < until:
                try:
                    if any(f"Pid:\t{host.pid}\n" in fd.read_text()
                           for fd in Path(f"/proc/{waiter.pid}/fdinfo").iterdir()):
                        break
                except FileNotFoundError:
                    pass
                time.sleep(.01)
            else:
                host.kill()
                raise AssertionError("quit did not bind to the stopped desktop")
            host.kill()
            output, _ = waiter.communicate(timeout=6)
            reply = json.loads(output)
            assert waiter.returncode != 0 and not reply["ok"] and reply["exited"] and reply["pid"] == host.pid, reply
            assert reply["exit_code"] == 128 + signal.SIGKILL, reply
            assert host.wait() == -signal.SIGKILL
    print(f"Two correlated renders, ownership, timeout, clean exit, interrupted-start state "
          f"and unacknowledged process death (exit code {reply['exit_code']}) verified.")


if __name__ == "__main__":
    case = LegacyCutover()
    try:
        main(case)
    finally:
        case.doCleanups()
