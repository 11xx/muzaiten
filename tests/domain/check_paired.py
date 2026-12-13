"""Drive Core/History recovery through separately launched coordinator clients."""

from contextlib import closing
import os
from pathlib import Path
import shutil
import signal
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_coordinator import Client, state
from check_core import lines, ready
from check_history import H, L, MARK, listen
from check_reader import annotation, link, row
from check_structure import identity

R, B, C, D = (identity("recording", n) for n in range(1, 5))
A1, A2, A3, A4 = (identity("listen", n) for n in range(1, 5))
A5 = identity("listen", 5)
ACTOR = identity("origin", 5)
STRANGER = identity("origin", 6)


class Pair(Client):
    def args(self, *args):
        return [paired, self.root, self.generation, *map(str, args)]

    def single(self, *args, **options):
        return Client(self.coordinator, self.executable, self.root, self.generation).owner(*args, **options)

    def core(self, command, *records, **options):
        return self.single("admit", command, "-", data=lines(records), **options)

    def call(self, *args, data=b"", fail=None, fault=None):
        env = os.environ.copy()
        if fault:
            env["MZT_PAIR_FAULT"] = fault
        result = subprocess.run(self.args(*args), input=data, capture_output=True, env=env, timeout=15)
        if fault:
            assert (result.returncode, result.stdout, result.stderr) == (
                -signal.SIGKILL, b"transaction-boundary\n", b""), (args, fault, result)
            return ""
        if fail:
            assert result.returncode == 1 and fail in result.stderr.decode(), (args, result)
            assert not result.stdout, (args, result)
            return ""
        assert result.returncode == 0 and not result.stderr, (args, result)
        return result.stdout.decode().strip()

    def observe(self, command="observation", *, required=R, core=None, history=None, **options):
        if core is None:
            core = [row("recording")]
        if history is None:
            history = observation()
        return self.call("cross", command, required, data=scoped(core, history), **options)

    def cut(self, *ids):
        return next(line for line in self.call("read", *ids).splitlines() if line.startswith("cut "))

    def effect(self, seq):
        return {line.split()[1] for line in self.call("effect", seq).splitlines() if line.startswith("dirty ")}

    def frontiers(self):
        return (state(self.file, "SELECT frontier FROM core_meta")[0][0][0],
                state(self.history, "SELECT frontier FROM history_meta")[0][0][0])

    def protocol(self):
        return (state(self.file, "SELECT seq,state FROM ops_pair_event ORDER BY seq")[0],
                state(self.history, "SELECT seq FROM ops_pair_receipt ORDER BY seq")[0])

    def verify(self):
        for store in (self.file, self.history):
            assert state(store, "PRAGMA foreign_key_check") == [[]]


def scoped(core, history):
    return b"".join(prefix + line + b"\n" for prefix, records in ((b"c ", core), (b"h ", history))
                    for line in lines(records).splitlines())


def observation():
    return [row("history", listener=L, kind="native"), listen(1, recording=R),
            annotation(8, A1, kind="excluded/1", value={}, origin=ACTOR)]

def source_crash(root):
    source = identity("file", 1)
    facts = [row("recording"), row("file", locator="file:///synthetic/one.flac"),
             link(1, source, R, "file-of", state="accepted", origin=ACTOR)]
    for fault, committed in (("intent-before", False), ("intent-after", True)):
        pair = Pair(single, core_caller, root / fault)
        pair.call("init")
        pair.call("trust", "grant-source", ACTOR, "grant")
        pair.observe(core=facts, fault=fault)
        assert bool(state(pair.file, "SELECT canonical FROM ops_source_group")[0]) == committed
        before = pair.call("sources", R)
        assert (f"source {source}" in before.splitlines()) == committed
        result = pair.observe(core=facts).splitlines()[0]
        assert result == f"cross 2 2 1 1 1 {int(committed)}", (fault, result)
        assert f"source {source}" in pair.call("sources", R).splitlines()
        assert pair.cut() == "cut 2 1 2 2 2 0 1"
    print("Core intent SIGKILL before and after COMMIT preserves complete source selection at the recovered cut")


def crash_matrix(root):
    phases = {
        "intent-before": ((0, 0), ([], [])),
        "intent-after": ((1, 0), ([(1, 0)], [])),
        "history-before": ((1, 0), ([(1, 0)], [])),
        "history-after": ((1, 1), ([(1, 0)], [(1,)])),
        "complete-before": ((1, 1), ([(1, 0)], [(1,)])),
        "complete-after": ((1, 1), ([(1, 1)], [(1,)])),
    }
    for fault, (frontiers, protocol) in phases.items():
        pair = Pair(single, core_caller, root / fault)
        pair.call("init")
        pair.observe(fault=fault)
        assert pair.frontiers() == frontiers, ("phase closure", fault, pair.frontiers(), frontiers)
        assert pair.protocol() == protocol, ("phase closure", fault, pair.protocol(), protocol)
        before_tokens = state(pair.file, "SELECT token FROM ops_pair_event")[0]
        first = pair.observe().splitlines()[0]
        assert first == f"cross 1 1 1 1 1 {int(bool(before_tokens))}", (fault, first)
        assert pair.observe().splitlines()[0] == "cross 1 1 1 1 1 1"
        pair.observe(history=observation() + [listen(3, recording=R)], fail="CROSS-COMMAND-ID-REUSED")
        assert pair.call("read", R, A1).startswith("held 1 1\ncut 1 1 1 1 1 0 1\n")
        assert pair.protocol() == ([(1, 1)], [(1,)])
        assert state(pair.file, "SELECT token FROM ops_pair_event") == state(pair.history, "SELECT token FROM ops_pair_receipt")
        if before_tokens:
            assert state(pair.file, "SELECT token FROM ops_pair_event")[0] == before_tokens
        assert state(pair.history, "SELECT count(*) FROM history_record") == [[(3,)]]
        assert pair.effect(1) == {A1}
        pair.verify()
    print("Six SIGKILL boundary pairs preserve closure, operation identity, original phases and exact retry")


def validation(root):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    pair.observe(required=B, fail="requires a listen")
    pair.observe(history=[listen(1, recording=R)], fail="requires a held History lineage")
    pair.observe(core=[row("recording", 2)], fail="requires a held Core recording")
    pair.observe(history=observation() + [row("recording", 2)], fail="another owner")
    pair.observe(core=[row("ext", kind="mixed/1")], fail="require document routing")
    assert pair.frontiers() == (0, 0) and pair.protocol() == ([], [])

    history = observation() + [listen(2, recording=MARK, source={"listing": identity("listing", 9)}),
                               listen(3, recording=identity("recording", 9))]
    assert pair.observe(history=history).splitlines()[0] == "cross 1 1 1 1 1 0"
    assert pair.observe("another", history=history).splitlines()[0] == "cross 2 1 1 0 0 0"
    assert pair.observe("third", history=history).splitlines()[0] == "cross 3 1 1 0 0 0"
    assert pair.cut() == "cut 1 1 3 3 3 0 1"
    assert state(pair.history, "SELECT recording_id,listing_id FROM history_listen ORDER BY public_id") == [
        [(R, None), (None, identity("listing", 9)), (identity("recording", 9), None)]]
    own = state(pair.file, "SELECT writer_origin FROM core_meta")[0][0][0]
    pair.call("trust", "add-own-user-basis", own, "grant")
    pair.call("trust", "drop-own-user-basis", own, "revoke")
    assert pair.cut() == "cut 3 1 3 3 3 0 1", "Changing a redundant trust basis should not invalidate History"
    extra = identity("listen", 90)
    assert pair.call("retry-witness", extra, R).splitlines()[0] == "retried 2"
    assert pair.call("read", R, extra).startswith("held 1 1\ncut 3 2 3 3 3 0 1\n")
    assert state(pair.history, "SELECT count(*) FROM ops_command") == [[(1,)]]
    print("Prevalidation rolls back both passages; no-op commands share fact frontiers and keep distinct identities")

    for mode, accepted in [("early-cancel", False), ("late-cancel", True), ("lost-interest", True)]:
        cancelled = Pair(single, core_caller, root / mode)
        cancelled.call("init")
        cancelled.call(mode, R, data=scoped([row("recording")], observation()))
        assert cancelled.protocol() == (([(1, 1)], [(1,)]) if accepted else ([], []))
        assert cancelled.frontiers() == ((1, 1) if accepted else (0, 0))
    print("Early cancellation rolls back; late cancellation and requester destruction drain after durable intent")


def invalidation(root, unrelated=128):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    own = state(pair.file, "SELECT writer_origin FROM core_meta")[0][0][0]
    history = observation() + [listen(2, recording=B), listen(3, recording=C),
                               row("history", 2, listener=identity("listener", 2), kind="native"),
                               listen(4, recording=D, history=identity("history", 2)),
                               listen(5, recording=MARK),
                               link(20, A5, B, "listen-of", origin=STRANGER, state="accepted")]
    for number in range(10, 10 + unrelated):
        unrelated_listen = listen(number, recording=D, history=identity("history", 2))
        unrelated_listen["listen"]["origin"] = STRANGER
        history.append(unrelated_listen)
    pair.observe(core=[row("recording", n) for n in range(1, 5)], history=history)
    candidates = {A1, A2, A3, A5}
    pair.core("join", link(1, R, B, "same-as", origin=own, state="accepted"),
              link(2, B, C, "same-as", origin=own, state="accepted"))
    assert pair.effect(2) == candidates
    pair.core("split", link(3, B, C, "same-as", origin=own, state="retracted", supersedes=[identity("link", 2)]))
    assert pair.effect(3) == candidates, "split lost an original component member"
    pair.core("negative", link(4, R, B, "same-as", origin=own, state="rejected", supersedes=[identity("link", 1)]))
    assert pair.effect(4) == {A1, A2, A5}

    # ACTOR contributed only the History annotation. There is no Core key
    # from which to reconstruct either effective trust transition.
    assert pair.call("trust-twice", ACTOR).splitlines()[0] == "cut 6 1 6 6 6 0 1"
    assert pair.effect(5) == pair.effect(6) == {A1}, "History-side trust invalidation lost its provenance target"
    assert state(pair.file, "SELECT count(*) FROM link WHERE origin_rid=(SELECT rid FROM identity WHERE public_id="
                 f"'{ACTOR}')") == [[(0,)]]

    measured = pair.call("trust", "again", ACTOR, "grant")
    cost = tuple(map(int, measured.splitlines()[-1].split()[1:]))
    assert pair.effect(7) == {A1}
    pair.call("transient", "retry", ACTOR, "revoke")
    assert pair.protocol()[0][-1] == (8, 0) and pair.protocol()[1][-1] == (7,)
    pair.call("transient", "must-not-admit", ACTOR, "grant", fail="not authorized")
    assert pair.cut() == "cut 8 1 8 8 8 0 1"
    assert pair.effect(8) == {A1}
    pair.verify()
    return cost


def invalidation_crashes(root):
    for fault, applied in [("history-before", []), ("history-after", [(2,)])]:
        pair = Pair(single, core_caller, root / fault)
        pair.call("init")
        pair.observe()
        pair.call("trust", "invalidate", ACTOR, "grant", fault=fault)
        assert pair.frontiers() == (2, 1)
        assert pair.protocol() == ([(1, 1), (2, 0)], [(1,), *applied])
        assert pair.cut() == "cut 2 1 2 2 2 0 1"
        assert pair.effect(2) == {A1}
        assert pair.call("trust", "invalidate", ACTOR, "grant").splitlines()[0] == "core 2 1"
    print("Effective trust changes drain on restart across both sides of the History receipt commit")


def quarantine_and_restore(root):
    pair = Pair(single, core_caller, root / "quarantine")
    pair.call("init")
    catalogue = [row("recording"), row("recording", 2)]
    pair.observe(core=catalogue, fault="intent-after")
    # Inject loss of a required holding without rewinding either database,
    # leaving the valid Core survivor and the original accepted body.
    with closing(sqlite3.connect(pair.file)) as db, db:
        rid, = db.execute("SELECT rid FROM identity WHERE public_id=?", (R,)).fetchone()
        db.execute("DELETE FROM entity WHERE rid=?", (rid,))
        db.execute("DELETE FROM record WHERE rid=?", (rid,))
    replay = pair.observe(core=catalogue).splitlines()
    assert replay[:2] == ["cross 1 1 0 1 0 1", "quarantine Observation requires a held Core recording"]
    assert pair.cut() == "cut 1 0 1 1 1 1 0"
    pair.call("count-views", data=lines([{
        "view": "count", "listener": L, "histories": "all", "policy": "none",
    }]), fail="Listen counts require a complete Core/History cut")
    assert pair.protocol() == ([(1, 2)], [(1,)])
    assert pair.call("read", B, A1).startswith("held 1 0\n")
    assert pair.call("effect", 1).startswith("event 2 observation\n")
    assert state(pair.file, "SELECT length(request)>0 FROM ops_pair_event") == [[(1,)]]
    assert state(pair.history, "SELECT count(*) FROM history_record") == [[(0,)]]

    pair = Pair(single, core_caller, root / "restore")
    pair.call("init")
    pair.observe()
    prior = root / "older-history.sqlite"
    with closing(sqlite3.connect(pair.history)) as db, closing(sqlite3.connect(prior)) as copy:
        db.backup(copy)
    pair.single("listen", A2, "-", R, 100)
    assert pair.frontiers() == (1, 2)
    assert pair.cut() == "cut 1 2 1 1 1 0 1"
    accepted = pair.history.with_suffix(".sqlite.accepted")
    witness = accepted.read_bytes()
    saved = {}
    for suffix in ("", "-wal", "-shm"):
        path = Path(str(pair.history) + suffix)
        if path.exists():
            saved[path] = path.with_suffix(path.suffix + ".saved")
            path.rename(saved[path])
    try:
        pair.call("read", fail="History is incomplete")
        assert not pair.history.exists() and accepted.read_bytes() == witness
        shutil.copyfile(prior, pair.history)
        pair.call("read", fail="acknowledged write witness")
        assert accepted.read_bytes() == witness and pair.frontiers() == (1, 1)
        with closing(sqlite3.connect(pair.history)) as db:
            db.execute("PRAGMA user_version=999")
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        pair.call("read", fail="Unsupported History schema")
        other = Pair(single, core_caller, root / "replaced", pair.generation)
        other.call("init")
        for suffix in ("-wal", "-shm"):
            Path(str(pair.history) + suffix).unlink(missing_ok=True)
        shutil.copyfile(other.history, pair.history)
        pair.call("read", fail="installation identities differ")
    finally:
        for suffix in ("", "-wal", "-shm"):
            Path(str(pair.history) + suffix).unlink(missing_ok=True)
        for path, renamed in saved.items():
            renamed.rename(path)
    assert pair.cut() == "cut 1 2 1 1 1 0 1"

    # A distinct no-op Core receipt advances the operational witness while
    # both fact frontiers and all pair event positions stay equal.
    pair = Pair(single, core_caller, root / "noop-rewind")
    pair.call("init")
    pair.observe()
    prior = root / "older-core.sqlite"
    with closing(sqlite3.connect(pair.file)) as db, closing(sqlite3.connect(prior)) as copy:
        db.backup(copy)
    assert pair.core("new-noop", row("recording")) == "1 0 0"
    assert pair.frontiers() == (1, 1) and pair.protocol() == ([(1, 1)], [(1,)])
    for suffix in ("-wal", "-shm"):
        Path(f"{pair.file}{suffix}").unlink(missing_ok=True)
    shutil.copyfile(prior, pair.file)
    pair.call("read", fail="acknowledged write witness")

    pair = Pair(single, core_caller, root / "hole")
    pair.call("init")
    pair.observe()
    pair.observe("another")
    with closing(sqlite3.connect(pair.history)) as db, db:
        db.execute("DELETE FROM ops_dirty_listen WHERE seq=1")
        db.execute("DELETE FROM ops_pair_receipt WHERE seq=1")
    pair.call("read", fail="receipt sequence has a hole")
    print("Required witness loss quarantines; missing, replaced and rewound companions refuse readiness")


def snapshots(root):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    pair.observe()
    artist = identity("artist", 7)
    for mode in ("failed-first-pin", "failed-pin", "cancel-pin", "drop-pin", "close-pin", "close-scanning"):
        pair.call(mode)
    assert pair.cut() == "cut 1 1 1 1 1 0 1"
    with subprocess.Popen(pair.args("race", R, A1, artist, A2), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as worker:
        try:
            written = ready(worker)
            assert written.startswith("written "), written
            delay, write_return = map(int, written.split()[1:])
            pair.call("read", fail="exclusive generation lease")
            assert pair.frontiers() == (2, 2)
            assert state(pair.file, f"SELECT public_id FROM identity WHERE public_id='{artist}'") == [[(artist,)]]
            assert state(pair.history, f"SELECT public_id FROM history_listen WHERE public_id='{A2}'") == [[(A2,)]]
            wal = [Path(f"{path}-wal").stat().st_size for path in (pair.file, pair.history)]
            assert all(size > 0 for size in wal)
            output, error = worker.communicate(b"resume\n", timeout=8)
            assert worker.returncode == 0 and not error, (output, error)
            assert output.startswith(b"cut 1 1 1 1 1 0 1\n"), output
            assert delay >= 25_000 and write_return < 2_000_000, (delay, write_return)
        finally:
            if worker.poll() is None:
                worker.kill()
                worker.communicate(timeout=5)
    assert all(Path(f"{path}-wal").stat().st_size == 0 for path in (pair.file, pair.history))
    assert pair.cut() == "cut 2 2 1 1 1 0 1"
    print(f"Both first reads held admission for {delay} us with a 25 ms injected stall;"
          f" both writers acknowledged at {write_return} us while the scan held {wal} WAL bytes")


def witness(pair, store):
    return Path(f"{getattr(pair, store)}.accepted")


def stamp(path):
    return state(path, "SELECT serial,token FROM ops_stamp ORDER BY serial DESC LIMIT 1")[0][0]


def lagging(root, mode):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    pair.core("recording", row("recording"))
    pair.call(mode, A2, B if mode == "unwitnessed-core" else R)
    for store in ("file", "history"):
        accepted = witness(pair, store).read_text().splitlines()
        serial, token = stamp(getattr(pair, store))
        assert accepted[1:3] == [str(serial), token], (mode, store, accepted, serial)


def cross_rewind(root, rewound, *, core_only=False):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    initial = [row("recording")]
    if core_only:
        initial.append(row("recording", 2))
    pair.core("first-recording", *initial)
    pair.single("listen", A1, "-", R, 100)
    assert pair.cut().endswith(" 1")
    files = (pair.file, witness(pair, "file"), pair.history, witness(pair, "history"))
    first = {path: path.read_bytes() for path in files}
    if rewound == "file":
        pair.core("second-recording", *([] if core_only else [row("recording", 2)]))
    target = B if rewound == "file" else R
    pair.single("listen", A2, "-", target, 200)
    assert pair.cut().endswith(" 1")
    second = {path: path.read_bytes() for path in files}
    for path in (getattr(pair, rewound), witness(pair, rewound)):
        path.write_bytes(first[path])
    rejected = {path: path.read_bytes() for path in files}
    pair.call("read", fail="acknowledged write witness")
    assert {path: path.read_bytes() for path in files} == rejected
    for path, data in first.items():
        path.write_bytes(data)
    assert pair.call("read", R, A1).startswith("held 1 1\n")
    assert pair.call("read", target, A2).startswith(f"held {int(target == R or core_only)} 0\n")
    for path, data in second.items():
        path.write_bytes(data)
    assert pair.call("read", target, A2).startswith("held 1 1\n")


def rewind_schema(root):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    pair.core("recording", row("recording"))
    with closing(sqlite3.connect(pair.history)) as db:
        with db:
            objects = db.execute("SELECT type,name FROM sqlite_master WHERE name GLOB 'history_count_*' OR name GLOB 'history_runtime*' OR name GLOB 'history_timeline*' OR name IN ('history_lineage_listener','history_link_target','history_recovery_occurrence')"
                                 " ORDER BY CASE type WHEN 'table' THEN 1 ELSE 0 END").fetchall()
            for kind, name in objects:
                db.execute(f"DROP {kind} IF EXISTS {name}")
            db.execute("PRAGMA user_version=2")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    before = pair.history.read_bytes()
    pair.single("listen", A2, "-", R, 1234)
    assert state(pair.history, "PRAGMA user_version") == [[(9,)]]
    pair.history.write_bytes(before)
    pair.call("read", fail="acknowledged write witness")
    assert state(pair.history, "PRAGMA user_version") == [[(2,)]]
    assert pair.history.read_bytes() == before


def migrate_history4(root):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    pair.observe()
    original = pair.single("listen", A2, "-", R, 1234)
    cut = pair.cut()
    with closing(sqlite3.connect(pair.history)) as db:
        with db:
            db.execute("DROP TABLE history_count_edit_origin")
            db.execute("DROP INDEX history_lineage_listener")
            db.execute("DROP INDEX history_link_target")
            db.execute("DROP TRIGGER history_timeline_native")
            db.execute("DROP TABLE history_timeline")
            db.execute("DROP TABLE history_runtime")
            db.execute("DROP TABLE history_recovery_occurrence")
            db.execute("CREATE INDEX history_count_subject ON history_assertion_key(kind,second,third,first)")
            db.execute("PRAGMA user_version=4")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    paths = (pair.file, pair.history)

    def rows(path):
        with closing(sqlite3.connect(path)) as db:
            names = db.execute("SELECT name FROM sqlite_master WHERE type='table' AND name NOT IN ('history_runtime','history_timeline','history_recovery_occurrence','history_count_edit_origin')")
            return {name: db.execute(f'SELECT * FROM "{name}" ORDER BY 1').fetchall() for name, in names}

    before = [rows(path) for path in paths]
    stamps = [Path(f"{path}.accepted").read_bytes() for path in paths]
    assert pair.cut() == cut
    assert state(pair.history, "PRAGMA user_version") == [[(9,)]]
    assert state(pair.history, "SELECT 1 FROM sqlite_master WHERE name='history_count_subject'",
                 "SELECT 1 FROM sqlite_master WHERE name='ops_history_binding_target'") == [[], [(1,)]]
    assert [rows(path) for path in paths] == before
    assert [Path(f"{path}.accepted").read_bytes() for path in paths] == stamps
    assert pair.single("listen", A2, "-", R, 1234).split()[:2] == [original.split()[0], "1"]
    print("Populated History 4 upgrades without changing the cut, stored rows, retries or accepted witnesses")


def migrate(root):
    pair = Pair(single, core_caller, root)
    pair.call("init")
    pair.observe()
    pair.single("listen", A2, "-", R, 1234)
    pair.call("trust", "old-grant", ACTOR, "grant")
    prior = []

    def rows(db):
        names = db.execute("SELECT name FROM sqlite_master WHERE type='table' AND name NOT GLOB 'ops_*' AND name NOT GLOB 'history_count_*' AND name NOT GLOB 'mpd_*' AND name NOT IN ('history_runtime','history_timeline','history_recovery_occurrence') AND name NOT IN ('playlist','occurrence','playlist_history')")
        return {table: db.execute(f"SELECT * FROM {table} ORDER BY 1").fetchall() for table, in names} | {
            "ops_command": db.execute("SELECT * FROM ops_command ORDER BY 1").fetchall()}

    for store, version in ((pair.file, 4), (pair.history, 1)):
        with closing(sqlite3.connect(store)) as db:
            prior.append(rows(db))
            objects = db.execute("SELECT type,name FROM sqlite_master WHERE sql IS NOT NULL AND "
                                 "(name GLOB 'ops_*' OR name GLOB 'history_by_*' OR name GLOB 'history_count_*' OR name GLOB 'history_runtime*' OR name GLOB 'history_timeline*' OR name IN ('history_lineage_listener','history_link_target','history_recovery_occurrence') OR name GLOB 'mpd_*'"
                                 " OR name='published_mpd_catalogue' OR name IN ('playlist','occurrence','playlist_history')) AND name!='ops_command'").fetchall()
            with db:
                for kind, name in objects:
                    db.execute(f"DROP {kind} IF EXISTS {name}")
                db.execute(f"PRAGMA user_version={version}")
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        Path(f"{store}.accepted").unlink()
    assert pair.cut() == "cut 2 2 0 0 0 0 1"
    for store, previous, version in zip((pair.file, pair.history), prior, (32, 9)):
        with closing(sqlite3.connect(store)) as db:
            assert rows(db) == previous
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
    assert pair.single("listen", A2, "0", R, 1234).split()[:2] == ["2", "1"]
    assert pair.call("trust", "old-grant", ACTOR, "grant").splitlines()[0] == "core 2 1"
    pair.call("trust", "revoke", ACTOR, "revoke")
    assert pair.effect(1) == {A1}
    pair.verify()
    print("Core 4 and History 1 stored facts, pair identity, trust and both command receipts survive upgrade")

    with closing(sqlite3.connect(pair.file)) as db:
        db.execute("PRAGMA user_version=99")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    before = pair.file.read_bytes()
    pair.call("read", fail="Unsupported Core schema")
    assert pair.file.read_bytes() == before
    print("A future Core schema is refused without rewriting the file")


if __name__ == "__main__":
    paired, single, core_caller = map(Path, sys.argv[1:4])
    cases = os.getenv(
        "MZT_PAIR_TEST_CASES",
        "crashes,source-crash,validation,trust,trust-crashes,recovery,snapshots,migrate,"
        "lagging-read,lagging-close,unwitnessed-core,retry-core-witness,"
        "rewind-history,rewind-core,rewind-core-only,rewind-schema,migrate-history4",
    ).split(",")
    with TemporaryDirectory(prefix="mzt-paired-") as directory:
        root = Path(directory)
        for case in cases:
            if case == "trust":
                small = invalidation(root / "small", 1)
                large = invalidation(root / "large", 1024)
                assert large[0] <= small[0] + 100 and large[1] == small[1], (small, large)
                print(f"Trust grant with 1 vs 1024 unrelated listens used {small} vs {large} (SQLite VM steps, full-scan steps)")
                continue
            if case in {"lagging-read", "lagging-close", "unwitnessed-core", "retry-core-witness"}:
                lagging(root / case, case)
                continue
            if case in {"rewind-core", "rewind-core-only", "rewind-history"}:
                cross_rewind(root / case, "history" if case == "rewind-history" else "file",
                             core_only=case == "rewind-core-only")
                continue
            checks = dict(crashes=crash_matrix, validation=validation,
                          **{"trust-crashes": invalidation_crashes, "source-crash": source_crash},
                          recovery=quarantine_and_restore, snapshots=snapshots, migrate=migrate,
                          **{"rewind-schema": rewind_schema, "migrate-history4": migrate_history4})
            checks[case](root / case)
