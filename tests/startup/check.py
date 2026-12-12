"""Launch the desktop on a selected synthetic profile inside tools/test-session."""
from contextlib import closing
import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import statistics
import struct
import subprocess
import sys

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("build", type=Path)
parser.add_argument("driver", type=Path)
parser.add_argument("counter", type=Path)
parser.add_argument("scenario", choices=["queue", "helper"])
parser.add_argument("--benchmark", action="store_true", help="report medians against the interactive target")
parser.add_argument("--probe", choices=["window", "input", "source", "queue", "shutdown", "middle-wal"])
parser.add_argument("--samples", type=int, default=3)
parser.add_argument("--result", type=Path, required=True)
args = parser.parse_args()
if args.samples < 3:
    parser.error("--samples must be at least three")
if (os.environ.get("HOME"), os.environ.get("MUZAITEN_STATE_ROOT"), os.environ.get("QT_QPA_PLATFORM")) != (
        "/tmp/home", "/tmp/profile", "offscreen"):
    sys.exit("run with tools/test-session")
build = args.build.resolve(strict=True)
source = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(source / "tests/bridge"))
sys.argv[1:] = [str(build / "muzaiten"), str(build / "muzaiten-qt-fixture"), str(source / "tests/musicdata/contract.tar.gz")]
from check_cutover import LegacyCutover
import legacy_fixture

QUEUE_ROWS = 12000 if args.scenario == "queue" else 3
MEDIAN_CEILING_MS = 1500
INTERACTIVE_TARGET_MS = 400
COMPARISON_LIMIT = 10 * QUEUE_ROWS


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
        queue["tracks"] = [{"path": f"muzaiten-ext:offline/track-{i % 50}" if i % 20 == 10 else
                            legacy_fixture.track(2) if i % 1500 < 12 else f"/synthetic-media/{i % 1500}.flac"}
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
    if args.scenario == "queue":
        # A private queue hint carries the media URI and account pin beside the portable occurrence.
        def cbor_text(value):
            data = value.encode()
            assert len(data) < 256
            return (bytes([0x60 + len(data)]) if len(data) < 24 else bytes([0x78, len(data)])) + data

        with closing(sqlite3.connect(state.parents[2] / "core.sqlite")) as db, db:
            rows = db.execute("""SELECT occurrence_rid,place FROM occurrence JOIN ops_queue_doc USING(playlist_rid)
                                 WHERE role='current' AND current=1 AND place%20=10""").fetchall()
            for rid, place in rows:
                uri = f"muzaiten-ext:offline/track-{place % 50}"
                fields = [(cbor_text("media_uri"), cbor_text(uri))]
                if place % 40 == 10:
                    fields.append((cbor_text("extension_connection"),
                                   cbor_text("connection_01jkcm27p4e2as0b8h6qr5w1ya")))
                hint = bytes([0xa0 + len(fields)]) + b"".join(k + v for k, v in fields)
                db.execute("INSERT OR REPLACE INTO ops_queue_occurrence_hint VALUES(?,?)", (rid, hint))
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
    pair = ("history_writer_open", "pair_start", "pair_receipt_count_start", "pair_receipt_count_done",
            "pair_event_check_start", "pair_event_count_done", "pair_event_check_done", "pair_baseline_done",
            "pair_recovered", "storage_ready", "recovery_ready")
    assert all(stamps[a] <= stamps[b] for a, b in zip(pair, pair[1:])), stamps
    assert stamps["show_done"] < stamps["runtime_start"] and stamps["first_frame"] < stamps["storage_ready"]
    assert stamps["recovery_ready"] <= stamps["queue_restored"] <= stamps["runtime_ready"]
    return stamps


def launch(env, state, *, count_comparisons=False):
    with closing(sqlite3.connect(state)) as db, db:
        db.execute("""UPDATE settings SET value=json_set(value,'$.mainView','libraryPanels')
                      WHERE key='mainWindow.view' AND json_valid(value)""")
    # The interpreter starts outside the measured exec-to-input interval.
    wrapper = ("import os,sys,time; "
               "os.environ.update({'LD_PRELOAD':sys.argv[1]} if sys.argv[1] else {}); "
               "origin=time.monotonic_ns(); os.environ['MUZAITEN_START_NS']=str(origin); "
               "print('boot-origin', origin, os.getpid(), flush=True); os.execv(sys.argv[2],sys.argv[2:])")
    counter = str(args.counter.resolve(strict=True)) if count_comparisons else ""
    command = [sys.executable, "-Ic", wrapper, counter, str(build / "muzaiten-qt-fixture"), "-testability"]
    p = subprocess.run(command, env=env, capture_output=True, text=True, timeout=25)
    if p.returncode or not re.search(r"^boot-witness restored \d+ 1$", p.stdout, re.M):
        raise RuntimeError(f"launch or visible queue failed ({p.returncode})\n{p.stdout[-500:]}\n{p.stderr[-4000:]}")
    origin, pid = map(int, re.search(r"^boot-origin (\d+) (\d+)$", p.stdout, re.M).groups())
    result = {name: (int(t) - origin) / 1e6 for name, t in re.findall(r"^boot-witness (frame|navigation) (\d+) 1$", p.stdout, re.M)}
    assert 0 < result["frame"] <= result["navigation"]
    if env.get("MUZAITEN_STARTUP_TIMING") != "1":
        assert not any(line.startswith("startup ") for line in p.stderr.splitlines())
    count = int(re.search(rf"^boot-comparisons {pid} (\d+)$", p.stdout, re.M)[1]) if counter else None
    result["storage_guard"] = bool(re.search(r"^boot-witness storage_guard [0-9]+ 1$", p.stdout, re.M))
    if counter:
        sql = re.search(rf"^boot-sql {pid} (\d+) (\d+) (\d+)$", p.stdout, re.M)
        assert sql and int(sql[1]) > 0, "SQLite preparation was not observed"
        result.update(source_scans=int(sql[2]), observation_prepares=int(sql[3]))
    return result, p.stderr.splitlines(), count


def observe_discovery(env, state, executable, manifest):
    # Inotify coalesces repeated events. One manifest open proves discovery ran.
    # An empty executable event stream proves that no process opened the helper.
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.inotify_init1(os.O_CLOEXEC | os.O_NONBLOCK)
    if fd < 0:
        raise OSError(ctypes.get_errno(), "inotify_init1")
    opened = {manifest: 0, executable: 0}
    in_open = 0x20
    event = struct.Struct("=iIII")
    with os.fdopen(fd, "rb", buffering=0) as events:
        watches = {}
        for path in opened:
            watch = libc.inotify_add_watch(fd, os.fsencode(path), in_open)
            if watch < 0:
                raise OSError(ctypes.get_errno(), "inotify_add_watch", path)
            watches[watch] = path
        sample, timing, comparisons = launch(env, state, count_comparisons=args.scenario == "queue")
        while data := events.read(65536):
            for watch, mask, _, name_size in event.iter_unpack(data):
                if watch not in watches or mask != in_open or name_size:
                    raise RuntimeError("incomplete file-open observation")
                opened[watches[watch]] += 1
    return sample, timing, comparisons, opened


def validate_timing(sample, lines):
    stamps = timing_stamps(lines)
    assert stamps["first_frame"] <= sample["frame"] <= stamps["first_input_handled"] <= sample["navigation"]
    return stamps


def main():
    case = LegacyCutover()
    args.result.unlink(missing_ok=True)
    try:
        env, state = prepare(case)
        env.update(LD_LIBRARY_PATH=str(args.driver.resolve(strict=True).parent), MUZAITEN_WITNESS_ROWS=str(QUEUE_ROWS))
        if args.probe in ("shutdown", "middle-wal"):
            sys.path.insert(0, str(Path(__file__).resolve().parent))
            import interruption
            if args.probe == "shutdown":
                evidence = interruption.shutdown(build / "muzaiten-qt-fixture", env, state)
            else:
                evidence = interruption.middle_wal(build / "muzaiten-qt-fixture", env, state, case.root)
            args.result.write_text(json.dumps(evidence, indent=2) + "\n")
            return
        executable = helper(case.root)
        manifest_path = executable.with_name("boot.extension.json")
        env["MUZAITEN_EXTENSIONS_PATH"] = str(executable.parent)
        timed_env = dict(env, MUZAITEN_STARTUP_TIMING="1")
        # Warm the private registry, fonts and stores outside the measured samples.
        warmup, timing, comparisons, opens = observe_discovery(timed_env, state, executable, manifest_path)
        manifest_opens, helper_opens = opens[manifest_path], opens[executable]
        if args.probe:
            evidence = dict(warmup)
            if args.probe == "window":
                phases = {line.split()[1]: float(line.split()[2]) for line in timing if line.startswith("startup ")}
                evidence.update(first_frame=phases["first_frame"], storage_ready=phases["storage_ready"])
                assert phases["first_frame"] < phases["storage_ready"], phases
            elif args.probe == "input":
                assert warmup["storage_guard"], "Queue was not navigable with Clear queue disabled during startup"
            elif args.probe == "queue":
                assert 0 < warmup["observation_prepares"] < 100, warmup
            elif args.probe == "source":
                # Clean launches skip the scan. A changed file stamp requires
                # checking all authoritative groups before reusing the index.
                sample, _, _ = launch(env, state, count_comparisons=True)
                assert sample["source_scans"] == 0, sample
                index, = case.root.glob("cache/projections/source-index-*.idx")
                with index.open("r+b") as file:
                    file.seek(-1, os.SEEK_END)
                    last = file.read(1)[0]
                    file.seek(-1, os.SEEK_END)
                    file.write(bytes([last ^ 1]))
                corrupt, _, _ = launch(env, state, count_comparisons=True)
                assert corrupt["source_scans"] > 0, corrupt
                core = state.parents[2] / "core.sqlite"
                rebuilt = index.stat()
                os.utime(core)
                stale, _, _ = launch(env, state, count_comparisons=True)
                assert stale["source_scans"] > 0 and os.path.samestat(rebuilt, index.stat()), stale
                checked, _, _ = launch(env, state, count_comparisons=True)
                assert checked["source_scans"] == 0, checked
                receipt = index.with_name(index.name + ".checked")
                receipt.write_bytes(b"corrupt")
                rechecked, _, _ = launch(env, state, count_comparisons=True)
                assert rechecked["source_scans"] > 0, rechecked
                evidence.update(reopen_scans=sample["source_scans"], corrupt_scans=corrupt["source_scans"],
                                stale_scans=stale["source_scans"])
            args.result.write_text(json.dumps(evidence, indent=2) + "\n")
            print(args.probe, evidence, flush=True)
            return
        samples = [launch(env, state)[0] for _ in range(args.samples)]
        medians = {key: statistics.median(s[key] for s in samples) for key in ("frame", "navigation")}
        errors = []
        if comparisons is not None and not 0 < comparisons <= COMPARISON_LIMIT:
            errors.append(f"{comparisons} occurrence comparisons outside 1..{COMPARISON_LIMIT}")
        if not manifest_opens or helper_opens:
            errors.append(f"discovery opened manifest {manifest_opens} times and disabled executable {helper_opens} times")
        if not args.benchmark and medians["navigation"] > MEDIAN_CEILING_MS:
            errors.append(f"median navigation exceeded {MEDIAN_CEILING_MS} ms")
        result = dict(scenario=args.scenario, rows=QUEUE_ROWS, recordings=1500, samples=samples, median_ms=medians,
                      median_ceiling_ms=MEDIAN_CEILING_MS, target_ms=INTERACTIVE_TARGET_MS,
                      met_target=medians["navigation"] <= INTERACTIVE_TARGET_MS, benchmark=args.benchmark,
                      occurrence_comparisons=comparisons, comparison_limit=COMPARISON_LIMIT if comparisons is not None else None,
                      helper_opens=helper_opens, manifest_opens=manifest_opens)
        if not errors:
            assert warmup["storage_guard"], warmup
            validate_timing(warmup, timing)
            if args.scenario == "helper":
                with executable.open("rb") as stream:
                    binary_hash = hashlib.file_digest(stream, "sha256").digest()
                fingerprint = hashlib.sha256(b"\0".join((manifest_path.read_bytes(), os.fsencode(executable), binary_hash))).hexdigest()
                approval = json.dumps({"enabled": True, "version": "1", "fingerprint": fingerprint, "approved": []})
                with closing(sqlite3.connect(state)) as db, db:
                    db.execute("INSERT OR REPLACE INTO settings VALUES('extensions/approval/boot.idle',?,?)",
                               (approval, legacy_fixture.UPDATED))
                approved, timing, _ = launch(timed_env, state)
                stamps = validate_timing(approved, timing)
                assert stamps["queue_restored"] <= stamps["approval_checks_scheduled"]
        result["passed"] = not errors
        args.result.write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result), flush=True)
        if errors:
            sys.exit("\n".join(errors))
    finally:
        case.doCleanups()


if __name__ == "__main__":
    main()
