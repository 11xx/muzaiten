"""On-demand production count exercise for private 100k and 1M synthetic pairs."""

from collections import Counter
from contextlib import closing
import json
import os
from pathlib import Path
import random
import re
import shutil
import sqlite3
import subprocess
import sys
from time import perf_counter

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_counts import CountsPair, count_requests
from check_history import L, listen
from check_paired import ACTOR
from check_reader import link, row
from check_structure import identity

BATCH = 4000
SEED = 40561


def measure(pair, root, label, *requests):
    output = root / f"{label}.time"
    trace = root / f"{label}.pread"
    payload = "".join(json.dumps(query) + "\n" for query in requests).encode()
    start = perf_counter()
    process = subprocess.run(
        ["strace", "-f", "-yy", "-e", "trace=pread64", "-o", trace,
         "/usr/bin/time", "-f", "%e wall-s %M peak-KiB", "-o", output, *pair.args("count-views")],
        env={**os.environ, "MZT_COUNT_COST": "1"}, input=payload,
        capture_output=True, check=True, timeout=60)
    print(label, f"driver-wall-s {perf_counter() - start:.4f}", output.read_text().strip(), flush=True)
    print(process.stderr.decode().strip(), flush=True)
    reads, volume = Counter(), Counter()
    for line in trace.read_text().splitlines():
        match = re.search(r"(core|history)\.sqlite(-wal)?>.* = (\d+)$", line)
        if match:
            file, wal, size = match.groups()
            target = f"{file}.sqlite{wal or ''}"
            reads[target] += 1
            volume[target] += int(size)
    print("sqlite-os-pread", {target: (reads[target], volume[target]) for target in sorted(reads)}, flush=True)
    trace.unlink()
    return [json.loads(line) for line in process.stdout.splitlines() if line.startswith(b"{")]


def footprint(pair, label):
    sizes = {}
    for path in (pair.file, pair.history):
        for suffix in ("", "-wal", "-shm"):
            file = Path(str(path) + suffix)
            sizes[file.name] = file.stat().st_size if file.exists() else 0
    print(label, "database-footprint", sizes, flush=True)


def exercise(pair, root, total):
    randomizer = random.Random(SEED)
    recording_count = 2_000
    numbers = [1 + i * 37 for i in range(recording_count)]
    ids = [identity("recording", n) for n in numbers]
    number_for_id = dict(zip(ids, numbers, strict=True))
    histories = [identity("history", n) for n in (1, 2)]
    wanted, peer = ids[:2]
    expected = Counter()
    per_history = Counter()
    fixture_time = 0.0
    pair.call("init")
    start = perf_counter()
    for offset in range(0, total, BATCH):
        generate = perf_counter()
        core = [row("recording", n) for n in numbers] if not offset else []
        history = [row("history", n, listener=L, kind="native") for n in (1, 2)] if not offset else []
        for number in range(offset + 1, min(offset + BATCH, total) + 1):
            recording = ids[randomizer.randrange(recording_count)]
            lineage = histories[0 if randomizer.random() < .7 else 1]
            expected[recording] += 1
            per_history[lineage, recording] += 1
            history.append(listen(number, recording=recording, history=lineage,
                                  at={"utc": number // 3, "precision": "millisecond", "anchor": "start"}))
        required = history[-1]["listen"]["recording"]
        if not core:
            core = [row("recording", number_for_id[required])]
        fixture_time += perf_counter() - generate
        pair.observe(f"batch-{offset}", required=required, core=core, history=history)
        if offset == 0 or (offset + BATCH) % 100_000 == 0:
            print(f"ingested {min(offset + BATCH, total)}/{total} in {perf_counter() - start:.3f}s", flush=True)
    print(f"seed {SEED} recordings {recording_count} histories {len(histories)} listens {total} "
          f"mixed-operations {(total + BATCH - 1) // BATCH} batch-limit {BATCH} "
          f"generation-s {fixture_time:.3f} ingestion-plus-generation-s {perf_counter() - start:.3f}", flush=True)
    footprint(pair, "after-ingress")

    request = count_requests()
    narrow = dict(view="count", recording=wanted, **request)
    whole = dict(view="recording-counts", **request)
    assert measure(pair, root, "open-only") == []
    one, = measure(pair, root, "fresh-narrow", narrow)
    assert one["universe"] == total and one["buckets"]["counted"] == expected[wanted], one
    assert measure(pair, root, "warm-narrow", *([narrow] * 5)) == [one] * 5
    all_rows, = measure(pair, root, "fresh-whole", whole)
    assert all_rows["universe"] == total and len(all_rows["recordings"]) == len(expected)
    assert Counter({r["recording"]: r["counted"] for r in all_rows["recordings"]}) == expected
    assert not any(row[key] for row in all_rows["recordings"]
                   for key in ("merged", "ambiguous_binding", "unqualified", "unknown_qualification"))
    assert measure(pair, root, "warm-whole", whole, whole) == [all_rows, all_rows]
    alternate = whole | {"histories": histories[:1], "policy": "scale-policy", "trust": {"origins": []}}
    qualified, = measure(pair, root, "explicit-trust-history-policy", alternate)
    assert Counter({r["recording"]: r["unknown_qualification"] for r in qualified["recordings"]}) == {
        recording: num for (history, recording), num in per_history.items() if history == histories[0]}

    # Attach a real, already-held play to the recording alias cut through a
    # History-owned revision. The canonical count must move in both directions.
    with closing(sqlite3.connect(pair.history.as_uri() + "?mode=ro", uri=True)) as db:
        listen_id, lineage = db.execute("""SELECT l.public_id,i.public_id FROM history_listen l
            JOIN history_identity i ON i.rid=l.history_rid WHERE l.recording_id=? ORDER BY l.public_id LIMIT 1""", (peer,)).fetchone()
    randomizer = random.Random(SEED)
    number = next(n for n in range(1, total + 1)
                  if (ids[randomizer.randrange(recording_count)],
                      histories[0 if randomizer.random() < .7 else 1]) == (peer, lineage))
    assert identity("listen", number) == listen_id
    pair.observe("bind", required=peer, core=[row("recording", numbers[1])], history=[
        listen(number, recording=peer, history=lineage,
               at={"utc": number // 3, "precision": "millisecond", "anchor": "start"}),
        link(100, listen_id, peer, "listen-of", state="accepted", origin=ACTOR)])
    pair.call("trust", "grant", ACTOR, "grant")
    for label, statement, expected_count in (
        ("merge", link(101, wanted, peer, "same-as", state="accepted", origin=ACTOR), expected[wanted] + expected[peer]),
        ("split", link(102, wanted, peer, "same-as", state="retracted", origin=ACTOR,
                       supersedes=[identity("link", 101)]), expected[wanted]),
    ):
        start = perf_counter()
        pair.core(label, statement)
        command = perf_counter() - start
        answer = pair.views(narrow)[0]
        verify = perf_counter() - start - command
        assert answer["buckets"]["counted"] == expected_count, answer
        print(label, f"command-process-wall-s {command:.6f} reopened-read-wall-s {verify:.6f} "
              f"recording-count {expected_count}", flush=True)
        footprint(pair, label)

    with closing(sqlite3.connect(pair.file.as_uri() + "?mode=ro", uri=True)) as db:
        operations = db.execute("SELECT count(*) FROM ops_pair_event").fetchone()[0]
    local = pair.run("history-meta").split()[1]
    command = ("listen", identity("listen", total + 1), "-", wanted, 0)
    start = perf_counter()
    assert pair.single(*command).split()[1] == "0"
    assert pair.single(*command).split()[1] == "1"
    native = pair.view(listener=local, recording=wanted)
    assert native["universe"] == native["buckets"]["counted"] == 1, native
    print(f"final operational events {operations} native-receipts 1 total-listens {total + 1} "
          f"total-histories {len(histories) + 1} append-retry-read-wall-s {perf_counter() - start:.6f}", flush=True)


def main():
    paired, single, core, evidence = (Path(arg).resolve() for arg in sys.argv[1:5])
    evidence.mkdir(mode=0o700, exist_ok=True)
    for size in (map(int, sys.argv[5:]) if len(sys.argv) > 5 else (100_000, 1_000_000)):
        scratch = evidence / f"fixture-{size}"
        scratch.mkdir(mode=0o700)
        pair = CountsPair(single, core, scratch / "pair")
        pair.paired = paired
        try:
            metrics = evidence / f"metrics-{size}"
            metrics.mkdir(mode=0o700, exist_ok=True)
            exercise(pair, metrics, size)
        finally:
            shutil.rmtree(scratch)


if __name__ == "__main__":
    main()
