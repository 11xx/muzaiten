"""Read paid analysis through a reopened selected catalogue without running a model.

Reject attribution by path, group ID, mono decode hash or active model alone.
"""

from contextlib import closing
import hashlib
import json
import math
import os
from pathlib import Path
import random
import shutil
import sqlite3
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import time
from array import array


features, ctl, fixture, placement = (Path(arg).resolve() for arg in sys.argv[1:5])
measure = "--measure" in sys.argv[5:]
base_option = next((part for part in sys.argv[5:] if part.startswith("--base-ctl=")), None)
os.environ.update(OPENBLAS_NUM_THREADS="1", OMP_NUM_THREADS="1", MKL_NUM_THREADS="1")
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools/features-clap/src"))
try:
    from muzaiten_features_clap import db, ops
except ImportError as error:
    print(f"Synthetic semantic writer dependency unavailable: {error}", file=sys.stderr)
    sys.exit(77)


def run(*args, env, code=0):
    command = (args[0], "features", *args[1:]) if args[0] is features else args
    result = subprocess.run(command, env=env, capture_output=True, text=True, timeout=30)
    assert result.returncode == code, (args, result)
    return result


def observation(binary, *args, env):
    return json.loads(run(binary, *args, env=env).stdout)


def chunk(kind, payload):
    return kind + struct.pack("<I", len(payload)) + payload + (b"\0" if len(payload) % 2 else b"")


def stereo(seed, spread):
    rng = random.Random(seed)
    rate = 8000
    notes = rng.sample(range(97, 870), 80)
    samples = array("h")
    for index in range(rate * 20):
        x = index / rate
        center = int(3800 * math.sin(math.tau * notes[index // 2000] * x) * math.exp(-4 * ((x * 4) % 1)))
        samples.extend((center + spread, center - spread))
    if sys.byteorder != "little":
        samples.byteswap()
    fmt = struct.pack("<HHIIHH", 1, 2, rate, 4 * rate, 4, 16)
    return b"WAVE" + chunk(b"fmt ", fmt) + chunk(b"data", samples.tobytes())


def wave_file(path, wave, title):
    def frame(kind, value):
        payload = b"\0" + value
        return kind + struct.pack(">I", len(payload)) + b"\0\0" + payload

    frames = frame(b"TIT2", title.encode()) + frame(b"TPE1", b"Fixture")
    length = bytes((len(frames) >> shift) & 0x7F for shift in (21, 14, 7, 0))
    tags = b"ID3\x03\0\0" + length + frames
    path.write_bytes(chunk(b"RIFF", wave + chunk(b"ID3 ", tags)))


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def sqlite_bytes(path):
    return {suffix: digest(file) for suffix in ("", "-wal")
            if (file := Path(str(path) + suffix)).is_file() and (not suffix or file.stat().st_size)}


class SyntheticEmbedder:
    model = "retention-fixture"
    dimension = 2

    def __init__(self, vectors):
        self.vectors = vectors
        self.calls = []

    def embed_audio_paths(self, paths, _durations):
        self.calls.extend(p.name for p in paths)
        return [self.vectors[p.name] for p in paths]


def paths(rows):
    return [Path(row["path"]).name for row in rows]


def cosine(a, b):
    return sum(x * y for x, y in zip(a, b, strict=True)) / math.sqrt(sum(x*x for x in a) * sum(y*y for y in b))


with TemporaryDirectory(prefix="analysis-retention-") as scratch:
    root = Path(scratch)
    profile = root / "profile"
    collection = root / "music"
    collection.mkdir()
    env = os.environ | {"MUZAITEN_STATE_ROOT": str(profile), "MUZAITEN_STORE_GENERATION": "legacy"}
    a, alternate, b, c = (collection / (name + ".wav") for name in ("a", "alt", "b", "c"))
    authentic, equal_mono = stereo(17, 512), stereo(17, -512)
    wave_file(a, authentic, "Legacy A")
    wave_file(alternate, equal_mono, "Other stereo mix")
    wave_file(b, stereo(61, 256), "Peer B")
    wave_file(c, stereo(113, 128), "Peer C")
    assert digest(a) != digest(alternate)
    library, store = (profile / "data" / name for name in ("library.sqlite", "features.sqlite"))
    library.parent.mkdir(parents=True)
    library.touch()
    run(ctl, "genre-report", env=env)  # Initialize the genuine legacy library shape.
    with closing(sqlite3.connect(library)) as sql, sql:
        sql.executemany("INSERT INTO tracks(path,parent_dir,filename,file_mtime,file_size,duration_ms,title,artist_name,scanned_at) "
                        "VALUES(?,?,?,?,?,?,?,?,datetime('now'))",
                        [(str(p), str(p.parent), p.name, int(p.stat().st_mtime), p.stat().st_size, 20000, p.stem, "Legacy")
                         for p in (a, alternate, b, c)])
    analyzed = observation(features, "refresh", "--jobs", "2", "--no-semantic", "--json", env=env)
    assert analyzed["scanned"] == 4 and analyzed["failed"] == 0, analyzed
    with closing(sqlite3.connect(store)) as sql:
        indexed = {Path(p).name: (g, h) for p, g, h in sql.execute("SELECT path,content_group_id,decode_hash FROM files")}
        assert indexed[a.name] == indexed[alternate.name], indexed
        assert len({group for group, _ in indexed.values()}) == 3, indexed
        with sql:
            sql.execute("INSERT INTO meta VALUES ('fixture_retention', 'private')")
    source_group = indexed[a.name][0]
    vectors = {a.name: (1.0, 0.0), b.name: (0.8, 0.6), c.name: (0.0, 1.0)}
    fake = SyntheticEmbedder(vectors)
    checkpoint = hashlib.sha256(b"fixture checkpoint identity").hexdigest()
    spec = {"checkpoint_sha256": checkpoint, "feature_revision": "fixture-audio-v1"}
    assert ops.scan(store, fake, **spec).embedded == 3 and fake.calls == list(vectors)
    assert ops.neighbors(store, fake.model, "fixture", top_k=100) == 6
    fake.calls.clear()
    assert ops.scan(store, fake, **spec).skipped == 3 and not fake.calls

    generation = run(placement, "mint", env=env).stdout.strip()
    run(placement, profile, generation, "init", env=env)
    selected = env | {"MUZAITEN_STORE_GENERATION": generation}
    # A bridge row names real, already analyzed media but has no placement on this installation.
    run(fixture, "--seed-historical-file", a, env=selected)
    no_placement = run(ctl, "--json", "semantic-search", "--query-vector-json", "[1,0]", "fixture", env=selected, code=1)
    assert "No qualified audio embeddings" in json.loads(no_placement.stdout)["error"], no_placement
    # New placements are filled after the foreground scan receipt. The native
    # scan caller drains those captures before it exits.
    run(fixture, "--scan-external", profile, generation, collection, "0", env=env)
    # Scope evidence may still reside in the compatibility store. Metadata and
    # file membership must come from the reopened Core generation.
    with closing(sqlite3.connect(library)) as sql, sql:
        sql.execute("DELETE FROM tracks")
    query = ("--json", "semantic-search", "--no-cache", "--query-vector-json", "[1,0]", "fixture")

    def semantic():
        return observation(ctl, *query, env=selected)

    def read(anchor):
        return observation(fixture, "--read-retained-analysis", str(anchor), env=selected)

    pack = root / "scalars.ndjson"
    run(features, "pack", "export", pack, env=env)
    records = [json.loads(line) for line in pack.read_text().splitlines()]
    record = next(row for row in records[1:] if row["decode_hash"] == indexed[a.name][1])
    record["scalars"]["energy"] = 0.125
    pack.write_text("".join(json.dumps(row) + "\n" for row in records))
    run(features, "pack", "import", pack, "--replace", env=env)
    before = sqlite_bytes(store)
    first = semantic()
    assert paths(first) == [a.name, b.name, c.name], first
    assert first[0]["title"] == "Legacy A", first
    if base_option:
        baseline = subprocess.run([base_option.split("=", 1)[1], *query], env=selected, capture_output=True, text=True, timeout=30)
        assert baseline.returncode != 0 and "no matching groups are present in library.sqlite" in baseline.stderr, baseline
        print(json.dumps({"baseExit": baseline.returncode, "baseError": baseline.stderr.strip()}))
    positive = read(a)
    assert positive["group"] == source_group and positive["energy"] == 0.125, positive
    assert positive["vector"] == [1.0, 0.0] and positive["checkpoint"] == checkpoint, positive
    assert (positive["capability"], positive["model"], positive["featureRevision"], positive["dimension"]) == (
        "clap", fake.model, spec["feature_revision"], fake.dimension), positive
    assert not positive["acceptedOutsideTopK"], positive
    expected = [p for p in (b, c)]
    for neighbor, peer in zip(positive["neighbors"], expected, strict=True):
        assert neighbor[0] == indexed[peer.name][0]
        assert abs(neighbor[1] - cosine(vectors[a.name], vectors[peer.name])) < 1e-6
    assert [Path(p).name for p in positive["neighborPaths"]] == [p.name for p in expected], positive
    assert read(a)["vector"] == positive["vector"] and sqlite_bytes(store) == before

    # Reopen a copied and retagged file at a new selected locator. Its complete
    # L/R payload and sample rate remain identical.
    moved = collection / "moved.wav"
    a.unlink()
    wave_file(moved, authentic, "Selected retag A")
    run(fixture, "--scan-external", profile, generation, collection, "0", env=env)
    reread = read(moved)
    assert (reread["group"], reread["energy"], reread["vector"], reread["neighbors"]) == (
        positive["group"], positive["energy"], positive["vector"], positive["neighbors"]), reread
    reopened = semantic()
    assert reopened[0]["title"] == "Selected retag A" and paths(reopened)[0] == moved.name, reopened
    assert sqlite_bytes(store) == before

    # A same-size write with restored mtime must fail the existing capture as
    # well as a fresh capture of the wrong stereo payload.
    original = moved.stat()
    wave_file(moved, equal_mono, "Selected retag A")
    os.utime(moved, ns=(original.st_atime_ns, original.st_mtime_ns))
    assert moved.stat().st_size == original.st_size
    assert read(moved)["group"] == -1 and paths(semantic()) == [b.name, c.name]
    # Advancing mtime forces a fresh capture in scanners that compare sizes.
    os.utime(moved, ns=(original.st_atime_ns, original.st_mtime_ns + 2_000_000_000))
    run(fixture, "--scan-external", profile, generation, collection, "1", env=env)
    replaced = read(moved)
    assert (replaced["group"], replaced["energy"], replaced["vector"]) == (-1, -1.0, []), replaced
    assert sqlite_bytes(store) == before
    if base_option:
        with closing(sqlite3.connect(library)) as sql, sql:
            sql.execute("INSERT INTO tracks(path,parent_dir,filename,file_mtime,file_size,scanned_at) "
                        "VALUES (?,?,?,?,?,datetime('now'))", (str(a), str(a.parent), a.name, 0, 1))
        stale = observation(base_option.split("=", 1)[1], *query, env=selected)
        assert paths(stale) == [a.name] and not a.exists(), stale
        print(json.dumps({"baseSelectedReturnedUnavailable": paths(stale), "fixedSelected": paths(semantic())}))
        with closing(sqlite3.connect(library)) as sql, sql:
            sql.execute("DELETE FROM tracks")

    # Native regroup preserves a group ID when its old representative vanishes.
    # Reproduce its resulting membership while retaining paid semantic rows.
    with closing(sqlite3.connect(store)) as sql, sql:
        sql.execute("DELETE FROM files WHERE path=?", (str(a),))
        assert sql.execute("SELECT content_group_id FROM files WHERE path=?", (str(alternate),)).fetchone() == (source_group,)
    switched = read(alternate)
    assert switched["group"] == source_group and switched["energy"] >= 0.0, switched
    assert switched["vector"] == [] and switched["neighbors"] == [], switched
    assert paths(semantic()) == [b.name, c.name]
    surviving, = read(b)["neighbors"]
    assert surviving[0] == indexed[c.name][0]
    assert abs(surviving[1] - cosine(vectors[b.name], vectors[c.name])) < 1e-6
    with closing(sqlite3.connect(store)) as sql, sql:
        sql.execute("UPDATE file_features SET version='unsupported-dsp' WHERE path=?", (str(alternate),))
        sql.execute("UPDATE semantic_generations SET checkpoint_sha256='unknown'")
    assert read(alternate)["energy"] == -1.0
    assert read(b)["vector"] == []
    with closing(sqlite3.connect(store)) as sql, sql:
        sql.execute("UPDATE semantic_generations SET checkpoint_sha256=?", (checkpoint,))
    assert read(b)["vector"]

    # A selected read respects the analyzer's owner without taking its writer
    # lock. A competing analyzer cannot claim the same path while it is held.
    lock_start = subprocess.Popen([fixture, "--hold-analysis-writer"], env=selected,
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    try:
        assert lock_start.stdout.readline() == "locked\n"
        busy = run(features, "refresh", "--no-semantic", "--jobs", "2", env=env, code=5)
        assert "feature store is busy" in busy.stderr
        with closing(sqlite3.connect(store)) as writer:
            writer.execute("BEGIN IMMEDIATE")
            writer.execute("UPDATE embeddings SET vector = zeroblob(8) WHERE content_group_id=?", (indexed[b.name][0],))
            locked = sqlite_bytes(store)
            assert paths(semantic()) == [b.name, c.name] and sqlite_bytes(store) == locked
            writer.rollback()
    finally:
        lock_start.communicate(input="done\n", timeout=10)
        assert lock_start.returncode == 0

    # Use only synthetic records to grow the unrelated analysis inventory.
    if measure:
        if shutil.which("strace"):
            for command in ([ctl, *query], [fixture, "--read-retained-analysis", b]):
                trace = root / "selected-exec.trace"
                run("strace", "-f", "-e", "trace=execve,execveat", "-o", trace, *command, env=selected)
                executed = [line for line in trace.read_text().splitlines() if "execve" in line]
                assert len(executed) == 1 and os.fspath(command[0]) in executed[0], executed
                print(json.dumps({"process": command[0].name, "childExecs": 0}))
        cached = 0
        for total in (0, 10_000, 100_000):
            with closing(sqlite3.connect(store)) as sql, sql:
                sql.executemany("INSERT INTO content_groups(id) VALUES (?)", ((10_000 + i,) for i in range(cached, total)))
                sql.executemany("INSERT INTO files(path,mtime,size,content_group_id,analyzed_at,status) VALUES (?,0,1,?,0,'ok')",
                                ((f"/unrelated/{i}.wav", 10_000 + i) for i in range(cached, total)))
                sql.executemany("INSERT INTO analysis_file_sources(path,file_version,content_key) VALUES (?,?,?)",
                                ((f"/unrelated/{i}.wav", f"1:0:0:1:{i}:0:0", f"file-sha256/1:{i:064x}")
                                 for i in range(cached, total)))
                cached = total
            reading = read(b)
            peak = root / "cli-rss.txt"
            command = ["/usr/bin/time", "-f", "%M", "-o", peak, ctl] if Path("/usr/bin/time").is_file() else [ctl]
            started = time.perf_counter()
            cli = json.loads(run(*command, *query, env=selected).stdout)
            cli_ms = (time.perf_counter() - started) * 1000
            assert reading["vector"] and paths(cli) == [b.name, c.name]
            files = {suffix or "main": path.stat() for suffix in ("", "-wal", "-shm")
                     if (path := Path(str(store) + suffix)).is_file()}
            print(json.dumps({"unrelated": total, "cliMs": cli_ms,
                              "cliPeakRssKiB": int(peak.read_text()) if peak.exists() else None,
                              "analysisBytes": {name: info.st_size for name, info in files.items()},
                              "allocatedBytes": sum(info.st_blocks * 512 for info in files.values()),
                              "radio": reading}))

    # Close a complete synthetic copy before simulating loss of the analysis
    # store and its sidecars. The loss probe never opens the archived copy.
    with closing(sqlite3.connect(store)) as sql:
        assert sql.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchone() == (0, 0, 0)
    copied = root / "retained.sqlite"
    shutil.move(store, copied)
    for suffix in ("-wal", "-shm"):
        sidecar = Path(str(store) + suffix)
        if sidecar.exists():
            assert suffix != "-wal" or sidecar.stat().st_size == 0
            shutil.move(sidecar, str(copied) + suffix)
    assert all(not Path(str(store) + suffix).exists() for suffix in ("", "-wal", "-shm"))
    lost = read(b)
    assert (lost["group"], lost["energy"], lost["vector"], lost["neighbors"]) == (-1, -1.0, [], []), lost
    assert "features.sqlite not found" in json.loads(run(ctl, *query, env=selected, code=1).stdout)["error"]
    assert not store.exists()
    shutil.copyfile(copied, store)
    with closing(sqlite3.connect(store)) as unqualified, unqualified:
        unqualified.execute("DELETE FROM analysis_embedding_sources")
    scalar_only = read(b)
    assert scalar_only["group"] == indexed[b.name][0] and not scalar_only["vector"], scalar_only
    marker = root / "query-invocation"
    provider = root / "synthetic-query-provider"
    provider.write_text('#!/bin/sh\nprintf invoked > "$SYNTHETIC_QUERY_MARKER"\nexit 1\n')
    provider.chmod(0o700)
    refused = run(ctl, "--json", "semantic-search", "--no-cache", "fixture",
                  env=selected | {"MUZAITEN_FEATURES_CLAP": str(provider), "SYNTHETIC_QUERY_MARKER": str(marker)}, code=1)
    assert not marker.exists() and "No qualified audio embeddings" in json.loads(refused.stdout)["error"], refused
    with closing(sqlite3.connect(store)) as unqualified, unqualified:
        unqualified.execute("DELETE FROM analysis_file_sources")
        assert unqualified.execute("SELECT COUNT(*) FROM embeddings").fetchone() == (3,)
    assert read(b)["vector"] == []
    assert "No qualified audio embeddings" in json.loads(run(ctl, *query, env=selected, code=1).stdout)["error"]
    print(json.dumps({"first": positive, "retag": reread, "replacement": replaced,
                      "sameGroupNewRepresentative": switched, "ordinaryLoss": lost, "storeReadOnly": before}))
