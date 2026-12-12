"""Exercise desktop quit paths against one disposable selected installation."""

from contextlib import closing, contextmanager
from pathlib import Path
import argparse
import json
import os
import queue
import shutil
import signal
import sqlite3
import subprocess
import sys
import threading
import time


parser = argparse.ArgumentParser()
parser.add_argument("build", type=Path)
parser.add_argument("driver", type=Path)
parser.add_argument("--iterations", type=int, default=5)
parser.add_argument("--result", type=Path)
args = parser.parse_args()
if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("QT_QPA_PLATFORM")) != (
        "/tmp/home", "/tmp/profile", "offscreen"):
    sys.exit("Run inside tools/test-session.")
build = args.build.resolve(strict=True)
tests = Path(__file__).resolve().parent
sys.path.insert(0, str(tests / "bridge"))
sys.argv[1:] = [str(build / "muzaiten"), str(build / "muzaiten-qt-fixture"), str(tests / "musicdata/contract.tar.gz")]
from check_cutover import LegacyCutover


def ctl(env, *words):
    result = subprocess.run([build / "muzaiten", "--json", *words], env=env,
                            text=True, capture_output=True, timeout=20)
    assert result.returncode == 0, (words, result.returncode, result.stdout, result.stderr)
    return json.loads(result.stdout)


def stream_lines(stream, lines):
    for line in stream:
        lines.put(line.rstrip("\n"))


def thread_waits(pid):
    waits = {}
    for thread in Path(f"/proc/{pid}/task").glob("*"):
        try:
            waits[thread.name] = (thread / "wchan").read_text().strip()
        except OSError:
            continue
    return waits


def wait_phase(proc, lines, phase):
    end = time.monotonic() + 20
    seen = []
    while time.monotonic() < end:
        try:
            line = lines.get(timeout=.1)
        except queue.Empty:
            assert proc.poll() is None, (phase, proc.returncode, seen)
            continue
        seen.append(line)
        if line.startswith(f"startup {phase} "):
            assert line.endswith(" 1"), (phase, line, seen)
            return seen
    raise AssertionError(("startup phase timed out", phase, seen))


@contextmanager
def hold_startup(core, enabled):
    if not enabled:
        yield None
        return
    with closing(sqlite3.connect(core)) as writer:
        writer.execute("PRAGMA locking_mode=EXCLUSIVE")
        writer.execute("BEGIN EXCLUSIVE")
        yield writer.close


@contextmanager
def cold_registry(directory, enabled):
    """Start GStreamer on an empty registry whose plugin scan cannot finish.

    The scanner announces itself and blocks until the quit has been observed,
    so the desktop quits while its first initialization is still running.
    """
    if not enabled:
        yield {}, None
        return
    shutil.rmtree(directory, ignore_errors=True)
    directory.mkdir(mode=0o700)
    gate, started = directory / "scanner-gate", directory / "scanner-started"
    os.mkfifo(gate, 0o600)
    scanner = directory / "gst-plugin-scanner"
    scanner.write_text(f'#!/bin/sh\nexec 2>/dev/null\n: > "{started}"\nread -r _ < "{gate}"\nexit 1\n')
    scanner.chmod(0o700)
    try:
        yield dict(GST_REGISTRY=str(directory / "registry.bin"), GST_PLUGIN_SCANNER=str(scanner),
                   GST_PLUGIN_SCANNER_1_0=str(scanner)), started
    finally:
        try:
            release = os.open(gate, os.O_WRONLY | os.O_NONBLOCK)
        except OSError:
            pass
        else:
            os.write(release, b"\n")
            os.close(release)


def selected_queue(core):
    with closing(sqlite3.connect(core)) as db:
        queue_id, cursor = db.execute("""SELECT playlist_rid,current_index FROM ops_queue_doc
            WHERE role='current' AND retired=0""").fetchone()
        order = [r[0] for r in db.execute("""SELECT i.public_id FROM occurrence o
            JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=? AND o.current=1
            ORDER BY o.place""", (queue_id,))]
        return order, cursor


def pending_events(outbox):
    with closing(sqlite3.connect(outbox)) as db:
        return set(db.execute("""SELECT session,event_seq,occurrence_id,payload FROM events
            WHERE extension_id='example.measure' AND acked_ms IS NULL"""))


def run_one(env, action, scenario, action_file, state, core, scan_root):
    phase = {"startup": "show_done", "ready": "runtime_ready", "scan": "metadata_pump_posted",
             "extension": "runtime_ready", "registry": "show_done"}[scenario]
    if scenario == "scan":
        with closing(sqlite3.connect(state.parents[1] / "data/library.sqlite")) as db, db:
            db.execute("""INSERT INTO scan_roots(path,scan_enabled,library_enabled,created_at)
                VALUES(?,1,1,datetime('now')) ON CONFLICT(path) DO UPDATE SET scan_enabled=1,library_enabled=1""",
                       (str(scan_root),))
            assert db.execute("SELECT scan_enabled FROM scan_roots WHERE path=?", (str(scan_root),)).fetchone() == (1,)
    expected_order, expected_cursor = selected_queue(core)
    track = expected_order[1]
    expected_reports = set()
    outbox = state.with_name("extensions.sqlite")
    with closing(sqlite3.connect(state)) as db, db:
        saved = json.dumps(dict(queueIndex=1, trackPath=f"queue-occurrence:{track}",
                                positionMs="98765", state="paused"), separators=(",", ":"))
        db.execute("INSERT OR REPLACE INTO settings VALUES('playback.state',?,1)", (saved,))
    action_file.unlink(missing_ok=True)
    scan_marker = action_file.with_name("scan-worker-held")
    scan_marker.unlink(missing_ok=True)
    queue_marker = action_file.with_name("queue-refresh-posted")
    queue_marker.unlink(missing_ok=True)
    scan_receipt = Path(str(action_file) + ".triggered")
    scan_receipt.unlink(missing_ok=True)
    mode = "-testability" if action in ("tray", "window") or scenario == "scan" else ""
    command = [build / "muzaiten-qt-fixture", *([mode] if mode else [])]
    if action == "tray":
        command.append("--tray")
    run_env = dict(env)
    if scenario == "scan":
        run_env.update(MUZAITEN_TEST_SCAN_HOLD_MS="500", MUZAITEN_TEST_SCAN_MARKER=str(scan_marker))
    if scenario == "ready":
        run_env["MUZAITEN_TEST_QUEUE_REFRESH_MARKER"] = str(queue_marker)
    lines = queue.Queue()
    registry = cold_registry(action_file.with_name("cold-registry"), scenario == "registry")
    with registry as (registry_env, scanning), hold_startup(core, scenario == "startup") as release, \
            subprocess.Popen(command, env=dict(run_env, **registry_env), text=True, stderr=subprocess.PIPE,
                             stdout=subprocess.DEVNULL, bufsize=1) as proc:
        reader = threading.Thread(target=stream_lines, args=(proc.stderr, lines), daemon=True)
        reader.start()
        try:
            seen = wait_phase(proc, lines, phase)
            if scanning:
                end = time.monotonic() + 10
                while not scanning.exists():
                    assert proc.poll() is None and time.monotonic() < end, (
                        "registry scan did not start", proc.poll(), seen)
                    time.sleep(.002)
            if scenario in ("ready", "scan"):
                live = ctl(env, "queue")
                assert [item["portable"]["occurrence_id"] for item in live["tracks"]] == expected_order
                expected_cursor = live["index"]
            if scenario == "scan":
                action_file.write_text("scan")
                end = time.monotonic() + 5
                while not scan_marker.exists():
                    assert proc.poll() is None and time.monotonic() < end, (
                        "scan worker did not start", action_file.exists(),
                        scan_receipt.read_text() if scan_receipt.exists() else None,
                        tuple(lines.queue), seen)
                    time.sleep(.002)
                assert scan_receipt.read_text() == "enabled\n"
            if scenario == "extension":
                ctl(env, "extensions", "enable", "example.measure")
                ctl(env, "extensions", "connect", "example.measure")
                end = time.monotonic() + 6
                while not any(conn["connected"] for entry in
                              ctl(env, "extensions", "status", "example.measure")["extensions"]
                              for conn in entry["connections"]):
                    assert time.monotonic() < end, "helper did not connect"
                    time.sleep(.02)
                earlier = pending_events(outbox)
                attempt = ctl(env, "play-extension", "example.measure", "shutdown")["correlation"]
                ctl(env, "playback-timing", "--correlation", attempt, "--wait", "first-audio-rendered")
                ctl(env, "pause")
                ctl(env, "seek", "2")
                live = ctl(env, "queue")
                expected_cursor = live["index"]
                expected_order = [item["portable"]["occurrence_id"] for item in live["tracks"]]
                active = live["tracks"][expected_cursor]
                end = time.monotonic() + 6
                while not expected_reports:
                    expected_reports = {row for row in pending_events(outbox) - earlier
                                        if row[2] == expected_order[expected_cursor]}
                    assert time.monotonic() < end, "missing unacknowledged playback report"
                    if not expected_reports:
                        time.sleep(.01)
            if action == "sigterm":
                proc.send_signal(signal.SIGTERM)
            elif action == "ipc" and release:
                assert ctl(env, "quit")["requested"]
            elif action == "ipc":
                try:
                    reply = ctl(env, "quit", "--wait", "--timeout", "15000")
                except AssertionError as failure:
                    with lines.mutex:
                        pending = list(lines.queue)
                    raise AssertionError((action, scenario, proc.poll(), thread_waits(proc.pid),
                                          pending, failure)) from failure
                assert reply["pid"] == proc.pid and reply["exited"] and reply["exit_code"] == 0, reply
            else:
                action_file.write_text(action)
            if release:
                seen.extend(wait_phase(proc, lines, "shutdown_requested"))
                release()
            try:
                code = proc.wait(timeout=18)
            except subprocess.TimeoutExpired as failure:
                with lines.mutex:
                    pending = list(lines.queue)
                raise AssertionError((action, scenario, action_file.exists(),
                                      scan_receipt.read_text() if scan_receipt.exists() else None,
                                      thread_waits(proc.pid), pending)) from failure
            assert code == 0, (action, phase, code, seen, list(lines.queue))
            if scanning:
                assert not Path(registry_env["GST_REGISTRY"]).exists(), "the registry scan finished before quit"
            if scenario == "ready":
                assert queue_marker.read_text() == "posted\n"
            reader.join(timeout=1)
            with lines.mutex:
                observed = seen + list(lines.queue)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    with closing(sqlite3.connect(state)) as db:
        row = db.execute("SELECT value FROM settings WHERE key='playback.state'").fetchone()
        assert row
        restored = json.loads(row[0])
        if scenario in ("startup", "registry"):
            assert not any(line.startswith("startup queue_restored ") for line in observed), observed
            assert restored == json.loads(saved), (action, phase, row)
        if scenario == "extension":
            assert restored["queueIndex"] == expected_cursor and restored["trackPath"] == active["path"], restored
            assert restored["state"] == "paused" and abs(int(restored["positionMs"]) - 2000) <= 50, restored
            assert expected_reports <= pending_events(outbox)
    actual_order, actual_cursor = selected_queue(core)
    assert actual_order == expected_order, (action, phase, expected_order, actual_order)
    assert actual_cursor == expected_cursor, (action, phase, expected_cursor, actual_cursor)
    return dict(path=action, scenario=scenario, phase=phase, exit=code, queue_length=len(actual_order),
                cursor=actual_cursor, pending_reports=len(expected_reports))


def main():
    case = LegacyCutover()
    case.setUp()
    try:
        with closing(sqlite3.connect(case.library)) as db, db:
            db.execute("DELETE FROM app_settings WHERE key='lastfm.sessionKey'")
            db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline','true',1)")
            media = case.data / "media"
            media.mkdir(exist_ok=True)
            db.execute("INSERT OR IGNORE INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
        with closing(sqlite3.connect(case.state / "state.sqlite")) as db, db:
            db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/secret-backend','session-memory',1)")
        with closing(sqlite3.connect(case.history)) as db, db:
            db.execute("DELETE FROM listen_deliveries")
            db.execute("UPDATE listens SET owed_lastfm=0,owed_listenbrainz=0")
        case.prepare("shutdown")
        generation = case.cutover("confirm")["selected"]
        (case.state / f"recovery-{generation}.json").write_text('{"decision":"declined"}')
        directory = case.root.parent / "helper"
        directory.mkdir()
        shutil.copy2(tests / "fixtures/extension_e1b_fixture.py", directory / "helper.py")
        (directory / "helper.py").chmod(0o700)
        (directory / "fixture.extension.json").write_text(json.dumps(dict(
            manifest_version=1, id="example.measure", name="Shutdown fixture", version="1.0",
            executable="helper.py", args=["--id", "example.measure", "--fault", "no-ack"],
            protocol_versions=[1], capabilities=["media.resolve", "playback.report", "connections", "lease"])))
        action_file = case.root / "shutdown-action"
        env = dict(case.selected(), MUZAITEN_AUDIO_SINK="fakesink",
                   MUZAITEN_EXTENSIONS_PATH=str(directory), MUZAITEN_STARTUP_TIMING="1",
                   MUZAITEN_REFUSE_SECOND_INSTANCE="1", MUZAITEN_TEST_ACTION_FILE=str(action_file),
                   LD_LIBRARY_PATH=str(args.driver.resolve(strict=True).parent))
        env.pop("MUZAITEN_DEMO_SILENT_AUDIO", None)
        state = case.data / "generations" / generation / "bridge-runtime/state/state.sqlite"
        core = case.data / "generations" / generation / "core.sqlite"
        results = []
        scenarios = ("startup", "ready", "scan", "extension", "registry")
        for iteration in range(args.iterations):
            for action in ("tray", "window", "sigterm", "ipc"):
                scenario = scenarios[iteration % len(scenarios)]
                result = run_one(env, action, scenario, action_file, state, core, media)
                result["iteration"] = iteration
                results.append(result)
                print(json.dumps(result), flush=True)
        if args.result:
            args.result.write_text(json.dumps(results, indent=2) + "\n")
    finally:
        case.doCleanups()


if __name__ == "__main__":
    main()
