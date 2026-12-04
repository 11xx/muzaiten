"""Launch the desktop on a selected synthetic profile inside tools/test-session."""
from contextlib import closing
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import statistics
import subprocess
import sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("build", type=Path)
parser.add_argument("driver", type=Path)
parser.add_argument("scenario", choices=["queue", "helper"])
parser.add_argument("--samples", type=int, default=3)
parser.add_argument("--result", type=Path, required=True)
args = parser.parse_args()
if args.samples < 1:
    parser.error("--samples must be positive")
if (os.environ.get("HOME"), os.environ.get("MUZAITEN_STATE_ROOT"), os.environ.get("QT_QPA_PLATFORM")) != (
        "/tmp/home", "/tmp/profile", "offscreen"):
    sys.exit("run with tools/test-session")
build = args.build.resolve(strict=True)
source = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(source / "tests/bridge"))
sys.argv[1:] = [str(build / "muzaitenctl"), str(build / "muzaiten"), str(source / "tests/musicdata/contract.tar.gz")]
from check_cutover import LegacyCutover
import legacy_fixture

QUEUE_ROWS = 12000 if args.scenario == "queue" else 3
BUDGET_MS = 600


def prepare(case):
    case.setUp()
    with closing(sqlite3.connect(case.data / "library.sqlite")) as db, db:
        db.execute("DELETE FROM app_settings WHERE key='lastfm.sessionKey'")
        db.execute("INSERT OR REPLACE INTO app_settings VALUES('scrobble.offline','true',?)", (legacy_fixture.UPDATED,))
        db.executemany("""INSERT INTO tracks(id,path,parent_dir,filename,title,duration_ms,file_size,file_mtime,scanned_at,codec)
                       VALUES(?,?,'/synthetic-media',?,?,183000,15000000,?,?,'flac')""",
                       ((i, f"/synthetic-media/{i}.flac", f"{i}.flac", f"Song {i}", legacy_fixture.TIME,
                         legacy_fixture.UPDATED) for i in range(12, 1501)))
    with closing(sqlite3.connect(case.state / "state.sqlite")) as db, db:
        queue = json.loads(db.execute("SELECT value FROM settings WHERE key='queue.state'").fetchone()[0])
        queue["tracks"] = [{"path": legacy_fixture.track(2) if i % 1500 < 12 else f"/synthetic-media/{i % 1500}.flac"}
                           for i in range(QUEUE_ROWS)]
        db.execute("UPDATE settings SET value=? WHERE key='queue.state'", (json.dumps(queue),))
        db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/secret-backend','session-memory',?)",
                   (legacy_fixture.UPDATED,))
    with closing(sqlite3.connect(case.data / "history.sqlite")) as db, db:
        db.execute("DELETE FROM listen_deliveries")
        db.execute("UPDATE listens SET owed_lastfm=0,owed_listenbrainz=0")
    receipt = case.prepare("boot")
    assert receipt["reviewable"] and receipt["reopened_core"]["recordings"] == 1500
    generation = case.cutover("confirm")["selected"]
    assert receipt["generation"] == generation
    (case.state / f"recovery-{generation}.json").write_text('{"decision":"declined"}')
    state = case.data / "generations" / generation / "bridge-runtime/state/state.sqlite"
    return case.selected(), state


def helper(root):
    directory = root / "manifests"
    directory.mkdir()
    path = directory / "idle-helper"
    with path.open("wb") as stream:
        stream.write(b"#!/bin/sh\nexit 1\n")
        stream.truncate(256 * 1024**2)
    path.chmod(0o700)
    manifest = dict(manifest_version=1, id="boot.idle", name="Offline fixture", version="1",
                    executable=path.name, protocol_versions=[1], capabilities=[])
    (directory / "boot.extension.json").write_text(json.dumps(manifest))
    return path


def timing_stamps(lines):
    stamps = {}
    previous = 0
    for line in lines:
        match = re.fullmatch(r"startup ([a-z_]+) ([0-9]+\.[0-9]{3}) 1", line)
        assert match, line
        elapsed = float(match[2])
        assert elapsed >= previous, line
        previous = elapsed
        stamps[match[1]] = elapsed
    required = {"exec_origin", "main", "runtime_start", "storage_ready", "recovery_ready", "queue_restored",
                "gst_init_start", "gst_init_done", "audio_backend_constructed", "core_writer_open",
                "history_writer_open", "window_constructed", "show_done", "first_frame", "first_input_handled"}
    assert required <= stamps.keys(), required - stamps.keys()
    assert stamps["exec_origin"] == 0 < stamps["main"]
    assert stamps["history_writer_open"] <= stamps["storage_ready"] <= stamps["recovery_ready"]
    assert stamps["recovery_ready"] <= stamps["queue_restored"] < stamps["first_frame"] <= stamps["first_input_handled"]
    return stamps


def launch(env, state, trace=None, approved=False):
    with closing(sqlite3.connect(state)) as db, db:
        db.execute("""UPDATE settings SET value=json_set(value,'$.mainView','libraryPanels')
                      WHERE key='mainWindow.view' AND json_valid(value)""")
    # The interpreter and tracer start outside the measured exec-to-input interval.
    command = [sys.executable, "-Ic", "import os,sys,time; os.environ['MUZAITEN_START_NS']=str(time.monotonic_ns()); "
               "os.write(1,('boot-origin %s\\n'%os.environ['MUZAITEN_START_NS']).encode()); os.execv(sys.argv[1],sys.argv[1:])",
               str(build / "muzaiten"), "-testability"]
    if trace:
        command = ["strace", "-f", "-qq", "-e", "trace=open,openat,openat2", "-P", str(trace),
                   "-P", str(trace.with_name("boot.extension.json")), "-o", str(trace.with_suffix(".trace")), *command]
    p = subprocess.run(command, env=env, capture_output=True, text=True, timeout=25)
    if p.returncode or not re.search(r"^boot-witness restored \d+ 1$", p.stdout, re.M):
        raise RuntimeError(f"launch or visible queue failed ({p.returncode})\n{p.stdout[-500:]}\n{p.stderr[-4000:]}")
    origin = int(re.search(r"^boot-origin (\d+)$", p.stdout, re.M)[1])
    result = {name: (int(t) - origin) / 1e6 for name, t in re.findall(r"^boot-witness (frame|navigation) (\d+) 1$", p.stdout, re.M)}
    assert 0 < result["frame"] <= result["navigation"]
    if env.get("MUZAITEN_STARTUP_TIMING") == "1":
        stamps = timing_stamps(p.stderr.splitlines())
        if approved:
            assert stamps["queue_restored"] <= stamps["approval_checks_scheduled"]
        assert stamps["first_frame"] <= result["frame"]
        assert result["frame"] <= stamps["first_input_handled"] <= result["navigation"]
    else:
        assert not any(line.startswith("startup ") for line in p.stderr.splitlines())
    return result


def main():
    case = LegacyCutover()
    args.result.unlink(missing_ok=True)
    try:
        env, state = prepare(case)
        env.update(LD_LIBRARY_PATH=str(args.driver.resolve(strict=True).parent), MUZAITEN_WITNESS_ROWS=str(QUEUE_ROWS))
        executable = helper(case.root) if args.scenario == "helper" else None
        if executable:
            env["MUZAITEN_EXTENSIONS_PATH"] = str(executable.parent)
        launch(dict(env, MUZAITEN_STARTUP_TIMING="1"), state)  # Warm the private registry, font cache and generated stores.
        samples = [launch(env, state) for _ in range(args.samples)]
        opens = manifest_opens = None
        if executable:
            launch(env, state, executable)
            opened = [line for line in executable.with_suffix(".trace").read_text().splitlines()
                      if re.search(r"\b(?:open|openat|openat2)\(", line)]
            manifest_opens = sum(f'"{executable.with_name("boot.extension.json")}"' in line for line in opened)
            opens = sum(f'"{executable}"' in line for line in opened)
            with executable.open("rb") as stream:
                binary_hash = hashlib.file_digest(stream, "sha256").digest()
            manifest = executable.with_name("boot.extension.json").read_bytes()
            fingerprint = hashlib.sha256(b"\0".join((manifest, os.fsencode(executable), binary_hash))).hexdigest()
            approval = json.dumps({"enabled": True, "version": "1", "fingerprint": fingerprint, "approved": []})
            with closing(sqlite3.connect(state)) as db, db:
                db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/approval/boot.idle',?,?)",
                           (approval, legacy_fixture.UPDATED))
            launch(dict(env, MUZAITEN_STARTUP_TIMING="1"), state, approved=True)
        discovery_ok = executable is None or (manifest_opens > 0 and opens == 0)
        passed = discovery_ok and all(s["navigation"] <= BUDGET_MS for s in samples)
        result = dict(passed=passed, scenario=args.scenario, rows=QUEUE_ROWS, recordings=1500, budget_ms=BUDGET_MS,
                      samples=samples, median_ms={key: statistics.median(s[key] for s in samples) for key in samples[0]},
                      helper_opens=opens, manifest_opens=manifest_opens)
        args.result.write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result), flush=True)
        if executable and not manifest_opens:
            sys.exit("extension manifest was never read during discovery")
        if opens:
            sys.exit("disabled helper executable opened during discovery")
        if any(s["navigation"] > BUDGET_MS for s in samples):
            sys.exit("boot deadline exceeded")
    finally:
        case.doCleanups()


if __name__ == "__main__":
    main()
