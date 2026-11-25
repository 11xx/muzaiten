"""Exercise the production lanes with isolated clients, processes and a draft-4 oracle."""

from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_adapter_views import Store
from check_adapter_write import invoke, release_file
from check_core import Caller, decoded, lines, ready
from check_reader import annotation, link, row
from check_structure import Fixture, identity


RECORDING, PEER, BRIDGE = [identity("recording", i) for i in (1, 2, 3)]
OTHER, FOREIGN = [identity("listener", i) for i in (2, 3)]


class Client(Caller):
    def __init__(self, coordinator, fixture, root, generation=None):
        super().__init__(fixture, root, generation)
        self.coordinator = coordinator

    def args(self, *args):
        return [self.coordinator, self.root, self.generation, *map(str, args)]

    def owner(self, *args, code=0, error=None, env=None, data=None):
        result = subprocess.run(self.args(*args), input=data or b"", capture_output=True, timeout=15,
                                env=os.environ | (env or {}))
        assert result.returncode == code, (args, result.returncode, result.stderr)
        if code:
            assert not result.stdout
            if error:
                assert error in result.stderr.decode(), (args, error, result.stderr)
        else:
            assert not result.stderr, (args, result.stderr)
        return result.stdout.decode().strip()

    def admit(self, command, *records, expected="-", **options):
        return self.owner("admit", command, expected, data=lines(records), **options)

    def edit(self, edit, listener, subject, value, *, at=50, kind="rating", expected="-", mode="edit", **options):
        return self.owner(mode, edit, expected, listener, subject, at, kind, value, **options)

    def listen(self, index, *, expected="-", utc=1234, mode="listen", **options):
        coordinates = (RECORDING, utc) if mode == "listen" else ("listen", RECORDING)
        return self.owner(mode, identity("listen", index), expected, *coordinates, **options)

    @property
    def history(self):
        return self.file.with_name("history.sqlite")


def state(path, *queries):
    with closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)) as db:
        db.execute("BEGIN")
        return [db.execute(query).fetchall() for query in queries]


def opening(client):
    client.owner("open", code=1, error="Cannot find the selected domain generation")
    assert not client.root.exists()
    client.owner("init")
    lock = client.file.parent.with_suffix(".lock")
    inode = lock.stat().st_ino
    client.admit("witness", row("recording"))
    other = Client(client.coordinator, client.executable, client.root)
    with subprocess.Popen(client.args("hold"), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as held:
        try:
            assert ready(held).startswith("listener_")
            client.owner("open", code=1, error="Cannot acquire exclusive generation lease")
            state_directory = client.root / "separate-state"
            state_directory.mkdir(mode=0o700)
            client.owner("open", code=1, error="Cannot acquire exclusive generation lease",
                         env={"MUZAITEN_STATE_DIR": str(state_directory)})
            other.owner("init")
            assert client.run("history-meta").split()[-1] == "0"
            assert client.run("meta").split()[-1] == "1"
        finally:
            held.kill()
            held.communicate(timeout=5)
    assert held.returncode == -9 and lock.stat().st_ino == inode
    client.owner("open")

    saved = client.history.with_suffix(".hold")
    client.history.rename(saved)
    with subprocess.Popen(client.args("failed-hold"), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as failed:
        try:
            assert ready(failed) == "startup-failed"
            client.owner("init", code=1, error="fresh generation directory")
            assert not client.history.exists()
            saved.rename(client.history)
            client.owner("open")
            output, error = failed.communicate(b"\n", timeout=5)
            assert failed.returncode == 0 and not error and output.strip() == b"same-process-reopen"
        finally:
            if saved.exists():
                saved.rename(client.history)
            if failed.poll() is None:
                failed.kill()
                failed.communicate(timeout=5)

    sentinel = client.root / "lease-sentinel"
    sentinel.write_bytes(b"fixture")
    sentinel.chmod(0o600)
    original = lock.with_suffix(".saved")
    lock.rename(original)
    try:
        for link_file in (lock.symlink_to, lambda path: os.link(path, lock)):
            link_file(sentinel)
            try:
                client.owner("open", code=1, error="generation lease file")
                assert sentinel.read_bytes() == b"fixture"
            finally:
                lock.unlink()
    finally:
        original.rename(lock)
    client.owner("open")
    print("exclusive idle lease, alternate state directory, independent generation, killed holder, failed second open")


def migration(client):
    listener, origin = client.owner("init").split()
    assert client.admit("seed", row("recording")).split() == ["1", "0", "1"]
    assert client.owner("trust", "trusted", 1, identity("origin"), "grant").split() == ["2", "0", "1"]
    for store, version in ((client.file, 3), (client.history, 1)):
        with closing(sqlite3.connect(store)) as db:
            # Keep only the schema objects present in Core 3 and History 1.
            objects = db.execute("SELECT type,name FROM sqlite_master WHERE sql IS NOT NULL AND "
                                 "(name GLOB 'ops_*' OR name GLOB 'history_by_*' OR name GLOB 'history_count_*' "
                                 "OR name GLOB 'history_runtime*' OR name GLOB 'history_timeline*' OR name GLOB 'mpd_*'"
                                 " OR name IN ('published_mpd_catalogue','history_lineage_listener','history_link_target','history_recovery_occurrence') OR name IN ('playlist','occurrence','playlist_history'))").fetchall()
            with db:
                for kind, name in objects:
                    if name == "ops_command" and version == 1:
                        continue
                    db.execute(f"DROP {kind} IF EXISTS {name}")
                db.execute(f"PRAGMA user_version={version}")
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        Path(f"{store}.accepted").unlink()
    queries = ("SELECT * FROM core_meta", "SELECT * FROM record ORDER BY rid",
               "SELECT * FROM principal_trust ORDER BY origin_rid,basis")
    previous = state(client.file, *queries)
    assert client.owner("open").split() == [listener, origin]
    assert state(client.file, *queries) == previous
    assert state(client.file, "PRAGMA user_version", "SELECT * FROM ops_command", "PRAGMA foreign_key_check") == [
        [(20,)], [], []]
    assert state(client.history, "PRAGMA user_version", "SELECT * FROM history_runtime", "PRAGMA foreign_key_check") == [
        [(8,)], [], []]
    print("Core 3 and History 1 upgraded under lease with original Core rows, trust, frontier and pair identities")


def crash_and_replay(client):
    listener, _ = client.owner("init").split()
    seed = row("recording")
    assert client.admit("seed", seed, expected=0) == "1 0 1"
    assert client.admit("seed", seed, expected=0) == "1 1 1"
    client.admit("seed", row("recording", 2), code=1, error="CORE-COMMAND-ID-REUSED")
    client.admit("stale", row("recording", 2), expected=0, code=1, error="Core frontier")
    client.owner("trust", "seed", "-", identity("origin"), "grant", code=1, error="CORE-COMMAND-ID-REUSED")
    edit, other = identity("edit"), identity("edit", 2)
    for mode, code in (("fault", 1), ("before", 71)):
        client.edit(edit, listener, RECORDING, 23, mode=mode, code=code)
        assert state(client.file, "SELECT count(*) FROM annotation", "SELECT count(*) FROM ops_command",
                     "SELECT frontier FROM core_meta") == [[(0,)], [(1,)], [(1,)]]
        client.listen(1, mode=mode, code=code)
        assert state(client.history, "SELECT count(*) FROM history_record", "SELECT count(*) FROM ops_command",
                     "SELECT frontier FROM history_meta") == [[(0,)], [(0,)], [(0,)]]

    # Fresh read transactions include committed WAL frames while older views remain pinned.
    with closing(sqlite3.connect(client.file.as_uri() + "?mode=ro", uri=True)) as pinned:
        pinned.execute("BEGIN")
        assert pinned.execute("SELECT count(*) FROM annotation").fetchone() == (0,)
        client.edit(edit, listener, RECORDING, 23, mode="after", code=72, expected=1)
        assert pinned.execute("SELECT count(*) FROM annotation").fetchone() == (0,)
        assert state(client.file, "SELECT count(*) FROM annotation", "SELECT count(*) FROM ops_command",
                     "SELECT frontier FROM core_meta") == [[(1,)], [(2,)], [(2,)]]
    recovered = client.edit(edit, listener, RECORDING, 23, expected=1).split()
    assert recovered[:3] == ["2", "1", "1"]
    second = client.edit(other, listener, RECORDING, 23, expected=2).split()
    assert second[:3] == ["3", "0", "1"] and second[3] != recovered[3]
    assert client.edit(edit, listener, RECORDING, 23, expected=1).split() == recovered
    client.edit(edit, listener, RECORDING, 24, code=1, error="WRITE-EDIT-REUSED")
    client.edit(identity("edit", 3), listener, RECORDING, 47, expected=2, code=1, error="Core frontier")

    with subprocess.Popen(client.command("history-snapshot", identity("listen")), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as view:
        assert ready(view).endswith(" 0")
        client.listen(1, mode="after", code=72, expected=0)
        assert state(client.history, "SELECT count(*) FROM history_listen", "SELECT count(*) FROM ops_command",
                     "SELECT frontier FROM history_meta") == [[(1,)], [(1,)], [(1,)]]
        output, error = view.communicate(b"\n", timeout=5)
        assert view.returncode == 0 and not error and output.splitlines()[0] == b"missing"
    first = client.listen(1, expected=0).split()
    second = client.listen(2, expected=1).split()
    assert first[:3] == ["1", "1", identity("listen")]
    assert second[:3] == ["2", "0", identity("listen", 2)] and first[3] == second[3]
    assert client.listen(2, expected=1).split() == ["2", "1", *second[2:]]
    assert client.listen(1, expected=0).split() == first
    client.listen(1, utc=1235, code=1, error="LISTEN-ID-REUSED")
    client.listen(3, expected=1, code=1, error="History frontier")
    assert state(client.history, "SELECT count(*) FROM history_listen", "SELECT count(*) FROM ops_command") == [[(2,)], [(2,)]]
    print("Core and History pre/post-commit exit, receipt fault rollback, stale and exact retry, pinned WAL and equal-time plays")


def edit_oracle(client, fixture, native, reference, root):
    listener, origin = client.owner("init").split()
    untrusted = identity("origin", 8)
    edit = identity("edit")
    aliases = [link(1, RECORDING, PEER, "same-as", state="accepted", origin=origin),
               link(2, PEER, BRIDGE, "same-as", state="accepted", origin=origin),
               link(3, *sorted((listener, OTHER)), "same-listener", state="accepted", origin=origin)]
    records = [row("recording", i) for i in range(1, 4)]
    originals = [annotation(1, RECORDING, listener=listener, origin=origin),
                 annotation(2, PEER, listener=OTHER, origin=origin),
                 annotation(3, RECORDING, listener=listener, origin=untrusted),
                 annotation(4, RECORDING, listener=FOREIGN, origin=origin),
                 annotation(5, BRIDGE, listener=FOREIGN, origin=origin, kind="comment/1", value="Context")]
    client.admit("merge", *records, *aliases, *originals)
    outcome = client.edit(edit, listener, BRIDGE, 32, expected=1).split()
    assert outcome[:3] == ["2", "0", "1"] and len(outcome[3:]) == 2
    actual = [decoded(client.run("get", key))[0][2] for key in outcome[3:]]
    shadow_request = dict(listener=listener, subject=BRIDGE, origin=origin, edit=edit, at=50, kind="rating/1",
                          state="set", value=32, trust={"origins": [origin]})

    # Compare original keys, exact trusted parents and alias citations. The
    # two writers independently mint IDs, including the shared-basis citation.
    def signature(rows):
        first = rows[0]["id"]
        return [(entry["listener"], entry["subject"], entry["supersedes"],
                 ["first" if id == first else id for id in sorted(entry["cites"])]) for entry in rows]

    implementations = [native] + ([reference] if reference else [])
    stores = []
    for n, implementation in enumerate(implementations):
        store = Store(implementation, fixture, root / f"oracle-{n}")
        release_file(store, 1, *records, *aliases, *originals, listeners=sorted((listener, OTHER, FOREIGN)))
        oracle = invoke(store, shadow_request)["minted"]
        assert signature(actual) == signature(oracle), (actual, oracle)
        stores.append(store)
    assert {parent for body in actual for parent in body["supersedes"]} == {identity("annotation", i) for i in (1, 2)}
    assert client.edit(edit, OTHER, RECORDING, 32, expected=0).split() == ["2", "1", *outcome[2:]]
    assert client.owner("trust", "grant", 2, untrusted, "grant") == "3 0 1"
    assert client.owner("trust", "grant", 2, untrusted, "grant") == "3 1 1"
    assert client.owner("trust", "revoke", 3, untrusted, "revoke") == "4 0 1"
    assert client.owner("trust", "grant", 2, untrusted, "grant") == "3 1 1"
    assert state(client.file, "SELECT basis FROM principal_trust ORDER BY basis") == [[("own-origin",)]]
    pref = client.edit(identity("edit", 2), listener, BRIDGE, "like", kind="preference", expected=4).split()
    assert pref[:3] == ["5", "0", "1"]
    assert client.edit(identity("edit", 2), OTHER, BRIDGE, "like", kind="preference", expected=0).split() == [
        "5", "1", *pref[2:]]
    client.edit(identity("edit", 2), listener, BRIDGE, "dislike", kind="preference", code=1, error="WRITE-EDIT-REUSED")
    payload = decoded(client.run("get", pref[3]))[0][2]
    assert payload["kind"] == "preference/1" and payload["value"] == "like" and not payload["supersedes"]
    retractions = []
    for i, edge in enumerate(aliases, 1):
        body = edge["link"]
        retractions.append(link(i + 3, body["from"], body["to"], body["relation"], state="retracted",
                                origin=origin, supersedes=[identity("link", i)]))
    client.admit("split", *retractions)
    assert client.edit(edit, OTHER, PEER, 32, expected=1).split() == ["2", "1", *outcome[2:]]
    client.edit(edit, listener, BRIDGE, 32, code=1, error="WRITE-EDIT-REUSED")
    client.edit(edit, FOREIGN, RECORDING, 32, code=1, error="WRITE-EDIT-REUSED")
    client.edit(edit, OTHER, PEER, 33, code=1, error="WRITE-EDIT-REUSED")
    for store in stores:
        release_file(store, 2, *records, *retractions, *originals, listeners=sorted((listener, OTHER, FOREIGN)), partial=True)
        retry = invoke(store, shadow_request | {"listener": OTHER, "subject": PEER})
        assert signature(retry["minted"]) == signature(actual)
        refused = subprocess.run([store.cli, "write", store.state, "-"], input=json.dumps(shadow_request).encode(),
                                 capture_output=True, timeout=25)
        assert refused.returncode == 1 and not refused.stdout
        assert refused.stderr.decode().split(":", 1)[0].strip() == "WRITE-EDIT-REUSED", refused.stderr
    forwarded = identity("edit", 3)
    original = annotation(10, PEER, listener=OTHER, origin=origin, edit=forwarded, at=50, value=33)
    client.admit("forwarded", original)
    receipt_rows, frontier = state(client.file, "SELECT * FROM ops_command", "SELECT frontier FROM core_meta")
    assert client.edit(forwarded, OTHER, PEER, 33, expected=0).split() == [
        "-", "1", "0", identity("annotation", 10)]
    client.edit(forwarded, FOREIGN, PEER, 33, code=1, error="WRITE-EDIT-REUSED")
    assert state(client.file, "SELECT * FROM ops_command", "SELECT frontier FROM core_meta") == [receipt_rows, frontier]
    retry_after_import(client, stores, listener, origin)
    print(f"trusted original-key fanout, separate preference, split/reachability and replay match {len(stores)} draft-4 writer(s)")


def retry_after_import(client, stores, listener, origin):
    cases = [("extra key", 2, 50), ("duplicate key", 1, 50), ("different value", 2, 24)]
    for number, (case, recording, score) in enumerate(cases, 40):
        edit = identity("edit", number)
        accepted = client.edit(edit, listener, RECORDING, 50).split()
        request = dict(listener=listener, subject=RECORDING, origin=origin, edit=edit, at=50,
                       kind="rating/1", state="set", value=50, trust={"origins": [origin]})
        later = annotation(number, identity("recording", recording), listener=listener, origin=origin,
                           edit=edit, at=50, value=score)
        for store in stores:
            invoke(store, request)
            release_file(store, number, row("recording", recording), later, listeners=[listener])
            if case == "extra key":
                assert later["annotation"]["id"] in [r["id"] for r in invoke(store, request)["minted"]]
            else:
                refused = subprocess.run([store.cli, "write", store.state, "-"], input=json.dumps(request).encode(),
                                         capture_output=True, timeout=25)
                assert refused.returncode == 1 and not refused.stdout, (case, store.cli.name, refused.stdout)
                assert refused.stderr.decode().split(":", 1)[0].strip() == "WRITE-EDIT-REUSED"

        client.admit(f"later-{number}", later)
        checks = ("SELECT * FROM ops_command ORDER BY client_id", "SELECT frontier FROM core_meta")
        before = state(client.file, *checks)
        if case == "extra key":
            assert client.edit(edit, listener, RECORDING, 50).split() == [accepted[0], "1", *accepted[2:]]
        else:
            client.edit(edit, listener, RECORDING, 50, code=1, error="WRITE-EDIT-REUSED")
        assert state(client.file, *checks) == before


def measure(client):
    listener, origin = client.owner("init").split()
    narrow = identity("recording", 200)
    client.admit("seed", row("recording"), row("recording", 200))

    def measured(label, index, subject=RECORDING):
        edit = identity("edit", index)
        new = client.edit(edit, listener, subject, 42, env={"I56_MEASURE": "1"}).splitlines()
        retry = client.edit(edit, listener, subject, 42, expected=0, env={"I56_MEASURE": "1"}).splitlines()
        assert new[0].split()[0::3] == retry[0].split()[0::3]
        print(f"{label}: {new[0].split()[0]} frontier, {len(new[0].split()[3:])} revisions, edit {new[1]}, retry {retry[1]}")
        return [dict(zip(values[1].split()[::2], map(int, values[1].split()[1::2]))) for values in (new, retry)]

    # Both narrow edits replace one existing head. Only the unrelated row
    # count changes across the two samples.
    client.edit(identity("edit", 1), listener, RECORDING, 42)
    client.edit(identity("edit", 2), listener, narrow, 42)
    sparse = measured("2 recordings", 3)

    client.listen(1, expected=0)
    def measured_listen(label):
        outcome, counts = client.listen(1, expected=0, env={"I56_MEASURE": "1"}).splitlines()
        assert outcome.split()[:2] == ["1", "1"]
        values = dict(zip(counts.split()[::2], map(int, counts.split()[1::2])))
        assert values["reads"] == 1 and values["writes"] == values["scans"] == 0
        print(f"listen retry with {label}: frontier 1, {counts}")
        return values["steps"]

    early_listen = measured_listen("2 Core recordings")
    for start in range(1000, 21000, 2000):
        client.admit(f"unrelated-{start}", *(row("recording", i) for i in range(start, start + 2000)))
    dense = measured("20,002 recordings", 4, narrow)
    assert measured_listen("20,002 Core recordings") == early_listen
    for small, large in zip(sparse, dense):
        assert large["reads"] == small["reads"] and large["scans"] == 0
        assert large["steps"] <= small["steps"] + 100

    count = 96
    records = [row("recording", i) for i in range(2, count + 1)]
    links = [link(i, RECORDING, identity("recording", i), "same-as", state="accepted", origin=origin)
             for i in range(2, count + 1)]
    heads = [annotation(i, identity("recording", i), listener=listener, origin=origin) for i in range(2, count + 1)]
    client.admit("wide", *records, *links, *heads)
    measured("96 original keys", 5)


def main(coordinator, caller, codec, native, reference=None):
    with TemporaryDirectory(prefix="mzt-coordinator-") as directory:
        root = Path(directory)
        def client(name):
            return Client(coordinator, caller, root / name)

        opening(client("lease"))
        migration(client("migration"))
        crash_and_replay(client("crash"))
        overlap = client("lifecycle")
        overlap.owner("init")
        overlap.admit("seed", row("recording"))
        print(overlap.owner("lifecycle", RECORDING))
        assert state(overlap.file, "SELECT client_id FROM ops_command ORDER BY client_id")[0][0] == ("close-drain",)
        observers = client("observers")
        observers.owner("init")
        observers.admit("seed", row("recording"))
        print(observers.owner("transient-observers", RECORDING))
        edit_oracle(client("edit"), Fixture(codec), native, reference, root)
        measure(client("cost"))


if __name__ == "__main__":
    main(*map(Path, sys.argv[1:]))
