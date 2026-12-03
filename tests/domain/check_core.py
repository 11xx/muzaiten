"""Drive the internal Core API from fresh processes using synthetic profiles."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import select
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

APP_ID = 0x4D5A434F


def current_core_schema_version():
    header = Path(__file__).resolve().parents[2] / "src/domain/CoreSchema.h"
    constants = {}
    for line in header.read_text().splitlines():
        match = re.match(r"\s*inline\s+constexpr\s+int\s+(\w+)\s*=\s*(\w+)\s*;", line)
        if not match:
            continue
        name, value = match.groups()
        try:
            constants[name] = int(value, 0)
        except ValueError:
            constants[name] = constants[value]
    return constants["schemaVersion"]


def ident(kind, value=1):
    return f"{kind}_{value:026}"


def record(name, /, **body):
    return {name: body}


def recording(value=1, **body):
    return record("recording", id=ident("recording", value), **body)


def release(value, track, **fields):
    return record("release", id=ident("release", value),
                  media=[{"position": 1, "tracks": [{"id": ident("track", track),
                                                     "position": (1 << 64) - 1, **fields}]}])


def ext(owner, value, **body):
    return record("ext", kind="example.payload/1", about=[owner], value=value, **body)


def evidence(number, subject, **body):
    fields = {"id": ident("evidence", number), "subject": subject, "kind": "example.observation/1",
              "at": -(1 << 64), "method": "import", "attribution": {}}
    return record("evidence", **(fields | body))


def lines(rows):
    return "".join(json.dumps(row, separators=(",", ":")) + "\n" for row in rows).encode()


def decoded(output):
    return [(kind, release, json.loads(body)) for line in output.splitlines()
            for kind, release, body in [line.split(" ", 2)]]


class Caller:
    def __init__(self, executable, root, generation=None):
        self.executable = executable
        self.root = root
        self.generation = generation or subprocess.check_output([executable, "mint"], text=True).strip()
        self.file = root / "data" / "generations" / self.generation / "core.sqlite"

    def command(self, *args):
        return [self.executable, self.root, self.generation, *args]

    def run(self, *args, data=None, error=None, env=None):
        result = subprocess.run(self.command(*args), input=data, capture_output=True, timeout=20,
                                env=os.environ | (env or {}))
        if error:
            assert result.returncode == 1 and not result.stdout and result.stderr.decode().startswith(error), (
                args, error, result.stdout, result.stderr)
        else:
            assert result.returncode == 0, (args, result.stdout, result.stderr)
        return result.stdout.decode().strip()

    def put(self, *rows, expected=None, error=None, env=None, cmd="put"):
        result = self.run(cmd, data=lines(rows), error=error, env=env)
        if expected is not None:
            assert result == f"committed {expected[0]} {int(expected[1])}", result

    def get(self, name, expected):
        result = self.run("get", name)
        assert result == "missing" if expected is None else decoded(result) == [expected], (name, result)

    def files(self):
        return {path.name: path.read_bytes() for path in self.file.parent.glob("core.sqlite*")}


def opening(caller):
    caller.run("meta", error="unopened")
    caller.run("writer", error="unopened")
    assert not caller.root.exists()
    caller.file.parent.mkdir(parents=True)
    caller.file.touch()
    caller.run("meta", error="unopened")
    assert caller.files() == {"core.sqlite": b""}
    first = caller.run("init").split()
    assert first[0] == caller.generation and first[1].startswith("listener_") and first[2].startswith("origin_")
    assert first == caller.run("meta").split() == caller.run("writer").split()
    assert caller.run("trust", first[2]) == "own"
    assert caller.run("trust", ident("origin")) == "none"
    caller.run("unopened", error="unopened")
    caller.run("readonly-put", error="unopened")
    with sqlite3.connect(caller.file) as db:
        db.execute("""INSERT INTO principal_trust
                    SELECT rid,'synthetic-overlap' FROM identity WHERE public_id=?""", (first[2],))
        assert db.execute("SELECT count(*) FROM principal_trust").fetchone() == (2,)
    db.close()
    assert caller.run("trust", first[2]) == "own"

    for index in range(8):
        sibling = Caller(caller.executable, caller.root.parent / f"concurrent-{index}", caller.generation)
        with ThreadPoolExecutor(2) as pool:
            left, right = [pool.submit(sibling.run, "init") for _ in range(2)]
            assert left.result() == right.result() == sibling.run("meta")
        assert sibling.run("meta").split()[2] != first[2]

    for title, marker, version, mode in [
        ("foreign", 0x12345678, 1, "DELETE"),
        ("foreign-wal", 0, 0, "WAL"),
        ("newer", APP_ID, 999, "DELETE"),
        ("newer-wal", APP_ID, 999, "WAL"),
        ("partial", APP_ID, 1, "DELETE"),
    ]:
        bad = Caller(caller.executable, caller.root.parent / title, caller.generation)
        bad.file.parent.mkdir(parents=True)
        with sqlite3.connect(bad.file) as db:
            db.execute(f"PRAGMA journal_mode={mode}")
            db.execute(f"PRAGMA application_id={marker}")
            db.execute(f"PRAGMA user_version={version}")
            db.execute("CREATE TABLE witness(value BLOB)")
            db.execute("INSERT INTO witness VALUES(x'1234')")
        db.close()
        previous = bad.files()
        for op in ("meta", "writer", "init"):
            bad.run(op, error="wrong-application" if marker != APP_ID else "unknown-schema")
            assert bad.files() == previous, (title, op, "bytes or sidecars changed")
        with sqlite3.connect(bad.file) as db:
            assert db.execute("PRAGMA journal_mode").fetchone() == (mode.lower(),)
        db.close()


def maintained_store(caller):
    """SQLite planner statistics preserve read/write access; unexpected application tables still refuse."""
    caller.run("init")
    caller.put(recording(title="Saved"), expected=(1, True))
    before = caller.run("meta")
    with sqlite3.connect(caller.file) as db:
        db.execute("ANALYZE")
        assert db.execute("SELECT count(*) FROM sqlite_stat1").fetchone()[0] > 0
    db.close()
    for op in ("meta", "writer", "init"):
        assert caller.run(op) == before
    caller.get(ident("recording"), ("recording", "-", recording(title="Saved")["recording"]))
    caller.put(recording(2), expected=(2, True))
    with sqlite3.connect(caller.file) as db:
        db.execute("CREATE TABLE unrecognized(value)")
    db.close()
    for op in ("meta", "writer", "init"):
        caller.run(op, error="unknown-schema")


def containment(caller):
    caller.run("check")
    for invalid in ("../escape", "sub/generation", "active", ident("localgen"), caller.generation.upper()):
        bad = Caller(caller.executable, caller.root, invalid)
        bad.run("init", error="unsafe")
    assert not caller.root.exists()
    sibling = caller.root.parent / "sibling"
    sibling.mkdir()
    sentinel = sibling / "core.sqlite"
    sentinel.write_bytes(b"synthetic sibling")
    caller.run("init", error="unsafe", env={"I47_EXPLICIT": str(sentinel)})
    caller.run("init", error="unsafe", env={"MUZAITEN_DATA_DIR": str(sibling)})
    current = caller.root.parent / "xdg-ordinary"
    caller.run("init", error="unsafe", env={"XDG_DATA_HOME": str(caller.root)})
    ordinary = Caller(caller.executable, current / "muzaiten", caller.generation)
    ordinary.run("init", error="unsafe", env={"XDG_DATA_HOME": str(current)})
    caller.root.symlink_to(sibling, target_is_directory=True)
    caller.run("init", error="unsafe")
    caller.root.unlink()
    caller.root.mkdir()
    local_cache = caller.root / "cache"
    local_cache.mkdir()
    data = caller.root / "data"
    data.symlink_to(local_cache, target_is_directory=True)
    caller.run("init", error="unsafe")
    data.unlink()
    data.mkdir()
    generations = data / "generations"
    generations.symlink_to(sibling, target_is_directory=True)
    caller.run("init", error="unsafe")
    generations.unlink()
    generations.mkdir()
    caller.file.parent.symlink_to(sibling, target_is_directory=True)
    caller.run("init", error="unsafe")
    caller.file.parent.unlink()
    caller.file.parent.mkdir()
    for suffix in ("", "-journal", "-wal", "-shm"):
        leaf = caller.file.with_name("core.sqlite" + suffix)
        leaf.symlink_to(sentinel)
        caller.run("init", error="unsafe")
        assert sentinel.read_bytes() == b"synthetic sibling"
        leaf.unlink()
        # An alias inside the selected category is still an alias.
        inside = data / "inside"
        inside.touch()
        leaf.symlink_to(inside)
        caller.run("init", error="unsafe")
        leaf.unlink()
        os.link(sentinel, leaf)
        caller.run("init", error="unsafe")
        assert sentinel.read_bytes() == b"synthetic sibling"
        leaf.unlink()
    pointer = data / "current-generation"
    pointer.write_text("synthetic pointer\n")
    assert not caller.file.exists()
    caller.run("init", env={"I47_EXPLICIT": str(caller.file)})
    assert pointer.read_text() == "synthetic pointer\n"
    assert sentinel.read_bytes() == b"synthetic sibling"
    # A valid database copied under another generation is a refused instance.
    other = Caller(caller.executable, caller.root)
    other.file.parent.mkdir()
    other.file.write_bytes(caller.file.read_bytes())
    previous = other.files()
    other.run("init", error="unknown-schema Invalid Core installation identity")
    assert other.files() == previous


def holdings(caller):
    meta = caller.run("init").split()
    item = ident("recording")
    full = recording(title="First")
    withheld = recording(title={"$withheld": "public"}, duration_ms=None)
    opaque = {"example.raw": {"$tag": [(1 << 64) - 1, {"$bytes": "00ff"}]},
              "example.unknown": {"uint": (1 << 64) - 1, "int": -(1 << 64), "lookalike": ident("listen")}}
    second = recording(title="Other", duration_ms=(1 << 64) - 1, extensions=opaque)
    # Foreign UUID bits and actual record kind survive independently.
    foreign = "artist_7zzzzzzzzzzzzzzzzzzzzzzzzz"
    artist = record("artist", id=foreign, name="Foreign")
    caller.put(withheld, artist, expected=(1, True))
    caller.put(full, expected=(2, True))
    caller.put(full, expected=(2, False))
    asserted = ident("artist", 9)
    edition = release(1, 1, credits=[{"artist": asserted, "name": "Asserted artist"}])
    caller.put(edition, expected=(3, True))
    caller.get(asserted, None)
    anchor_track = ident("track")
    caller.get(anchor_track, ("track", ident("release"), edition["release"]["media"][0]["tracks"][0]))
    read = evidence(1, anchor_track, origin=ident("origin"), value=opaque)
    unlabelled = ext(item, opaque)
    distinct = ext(item, {"example.raw": 2})
    identified = ext(item, opaque, id=ident("recording", 9))
    caller.put(unlabelled, distinct, identified, read, expected=(4, True))
    caller.put(unlabelled, distinct, identified, read, expected=(4, False))
    assert sorted("id" in row[2] for row in decoded(caller.run("ext", item))) == [False, False, True]
    assert [row[2] for row in decoded(caller.run("evidence", anchor_track, "example.observation/1"))] == [read["evidence"]]
    caller.get(ident("recording", 9), ("ext", "-", identified["ext"]))
    caller.get(foreign, ("artist", "-", artist["artist"]))
    caller.put(evidence(2, ident("recording", 9), value=1), error="rejected ID-KIND")
    caller.put(recording(9), error="rejected ID-KIND")
    caller.put(ext(item, 1, id=asserted), error="rejected ID-KIND")
    caller.put(ext(item, 1, id=meta[2]), error="rejected ID-KIND")
    caller.put(release(2, 1), error="rejected Track owner")
    caller.put(release(1, 2), expected=(5, True))  # Disagree with held media, preserving its original owner.
    caller.get(ident("track", 2), None)
    caller.put(release(2, 2), error="rejected Track owner")
    caller.get(anchor_track, ("track", ident("release"), edition["release"]["media"][0]["tracks"][0]))
    caller.put(second, expected=(6, True), env={"I47_ORIGIN": ident("origin")})
    caller.get(item, ("recording", "-", second["recording"] | {"title": "First"}))
    caller.put(second, expected=(6, False), env={"I47_ORIGIN": ident("origin")})
    caller.put(second, expected=(7, True), env={"I47_ORIGIN": ident("origin", 2)})
    claims = [row[2] for row in decoded(caller.run("evidence", item, "claim/1"))]
    assert sorted(entry["attribution"]["label"] for entry in claims) == [ident("origin"), ident("origin", 2)]
    assert all(entry["value"] == {"member": "title", "value": "Other"} and "origin" not in entry for entry in claims)
    assert caller.run("trust", ident("origin")) == "none"
    caller.put(evidence(3, item, origin=meta[2], value=opaque), expected=(8, True))
    assert caller.run("trust", ident("origin")) == "none"
    assert caller.run("trust", meta[2]) == "own"
    assert caller.run("meta").split() == meta[:3] + ["8"]

    profile_record = record("evidence", id=ident("evidence", 10), subject=item, kind="org.muzaiten.library-row/1",
                            at=1, method="import", attribution={}, value={"bad": 1})
    caller.put(profile_record, error="rejected")
    caller.put(profile_record, expected=(9, True), env={"I47_CORE_PROFILE": "1"})


def collections(caller):
    caller.run("init")
    collection_id = ident("collection")
    member_id = ident("member")
    owner = record("collection", id=collection_id, meaning="saved", admits=["recording"])
    member = record("member", id=member_id, collection=collection_id, subject=ident("recording"))
    observation = evidence(1, collection_id, kind="collection-reading/1",
                           value={"partial": True, "members": [member_id]})
    caller.put(observation, member, owner, recording(), expected=(1, True))
    caller.get(member_id, ("member", "-", member["member"]))
    denied = record("member", id=ident("member", 2), collection=collection_id, subject=ident("artist"))
    caller.put(recording(2), denied, error="rejected COLLECTION-ADMITS")
    caller.get(ident("recording", 2), None)
    other = record("collection", id=ident("collection", 2), meaning="saved", admits=["recording"])
    bad_read = evidence(2, ident("collection", 2), kind="collection-reading/1",
                        value={"partial": True, "members": [member_id]})
    caller.put(other, bad_read, error="rejected COLLECTION-READING")
    caller.get(ident("collection", 2), None)
    caller.put(other, error="rejected Collection records require", env={"I47_MZT": "1"})


def joined_member(caller):
    """Filling a member subject respects the retained collection even when the incoming owner differs."""
    caller.run("init")
    a, b = ident("collection"), ident("collection", 2)
    m, artist = ident("member"), ident("artist")
    first = record("member", id=m, collection=a, display={"title": "Pending"})
    caller.put(record("collection", id=a, meaning="saved", admits=["recording"]),
               record("collection", id=b, meaning="saved", admits=["artist"]),
               first, record("artist", id=artist, name="Artist"), expected=(1, True))
    caller.put(recording(2), record("member", id=m, collection=b, subject=artist), error="rejected COLLECTION-ADMITS")
    assert caller.run("meta").endswith(" 1")
    caller.get(m, ("member", "-", first["member"]))
    caller.get(ident("recording", 2), None)
    assert decoded(caller.run("evidence", m, "claim/1")) == []
    caller.put(recording(), record("member", id=m, collection=a, subject=ident("recording")), expected=(2, True))
    caller.get(m, ("member", "-", first["member"] | {"subject": ident("recording")}))


def disclosures(caller):
    r = ident("recording")
    for order in (False, True):
        store = Caller(caller.executable, caller.root.parent / f"disclosure-{order}", caller.generation)
        store.run("init")
        store.put(recording(), expected=(1, True))
        marker = {"$withheld": "unclassified"}
        opaque = {"raw": {"$tag": [42, {"$bytes": "01"}]}}
        draft = evidence(1, r, value=opaque, attribution={"label": {"$withheld": "private"}})
        full = evidence(1, r, value=opaque, attribution={"label": "Synthetic attribution"})
        conflict = evidence(1, r, value={"raw": False}, attribution=full["evidence"]["attribution"])
        first, last = (full, draft) if order else (draft, full)
        store.put(first, expected=(2, True))
        store.put(last, expected=(2 if order else 3, not order))
        store.get(ident("evidence"), ("evidence", "-", full["evidence"]))
        store.put(recording(3), conflict, error="rejected ADAPTER-IMMUTABLE")
        store.get(ident("recording", 3), None)
        draft_ext = ext(r, -9, id=ident("ext"), extensions=marker)
        full_ext = ext(r, -9, id=ident("ext"), extensions={"example.owned": 3})
        first, last = (full_ext, draft_ext) if order else (draft_ext, full_ext)
        frontier = 2 if order else 3
        store.put(first, expected=(frontier + 1, True))
        store.put(last, expected=(frontier + (1 if order else 2), not order))
        store.get(ident("ext"), ("ext", "-", full_ext["ext"]))
        store.put(ext(r, 2, id=ident("ext"), extensions=marker), error="rejected ADAPTER-IMMUTABLE")

    caller.run("init")
    source = ident("generation")
    caller.put(recording(), expected=(1, True))
    caller.put(recording(title="First"), expected=(2, True))
    caller.put(recording(title="Second"), expected=(3, True), env={"I47_GENERATION": source})
    caller.put(recording(title="Second"), expected=(3, False), env={"I47_GENERATION": ident("generation", 2)})
    claim = decoded(caller.run("evidence", r, "claim/1"))[0][2]
    assert claim["attribution"] == {"label": source}
    for n in (1, 2):
        caller.put(recording(title="Second"), expected=(3+n, True),
                   env={"I47_MZT": "1", "I47_PLAYLIST": ident("playlist", n)})


def ready(process):
    assert select.select([process.stdout], [], [], 15)[0], "child did not reach checkpoint"
    return process.stdout.readline().decode().strip()


def transactions(caller):
    empty = caller.run("init")
    assert empty.endswith(" 0")
    r = ident("recording")
    caller.put(recording(), evidence(1, r, value=0), ext(r, 1), recording(4), cmd="put-cancel", error="cancelled")
    assert caller.run("meta") == empty
    caller.get(r, None)
    assert caller.run("ext", r) == caller.run("evidence", r, "example.observation/1") == ""
    caller.put(recording(), evidence(1, r, value=0), ext(r, 1), evidence(2, r, value=0, broken=True),
               error="rejected REC-SCHEMA")
    assert caller.run("meta") == empty
    caller.get(r, None)
    assert caller.run("ext", r) == caller.run("evidence", r, "example.observation/1") == ""

    caller.put(recording(), record("listen", id=ident("listen")), error="rejected Record is outside")
    caller.put(recording(), record("proposal", id=ident("proposal")), error="rejected Record is outside")
    caller.put(recording(), evidence(1, ident("history"), value=1), error="rejected")
    caller.put(recording(), record("ext", kind="example.payload/1", value=1), error="rejected Extension requires")
    caller.put(recording(), record("ext", kind="example.payload/1", about=[r, ident("listen")], value=1),
               error="rejected Reference belongs")
    caller.put(recording(), ext(ident("recording", 7), 1), error="rejected Core owner is unheld")
    assert caller.run("meta") == empty
    caller.get(r, None)

    with subprocess.Popen(caller.command("snapshot", r), stdin=subprocess.PIPE, stdout=subprocess.PIPE) as reader:
        try:
            assert ready(reader) == empty
            caller.put(recording(), expected=(1, True))
            caller.get(r, ("recording", "-", recording()["recording"]))
            rest = reader.communicate(b"continue\n", timeout=15)[0].decode().splitlines()
            assert rest == ["missing", empty]
        finally:
            if reader.poll() is None:
                reader.kill()

    # This write exceeds the default SQLite page cache so uncommitted WAL
    # frames reach disk before SIGKILL. Readers must still see the old frontier.
    payload = caller.root.parent / "crash-input.jsonl"
    payload.write_bytes(lines(recording(n, extensions={"example.bulk": "x" * 3000}) for n in range(2, 2502)))
    with payload.open("rb") as stream, subprocess.Popen(
            caller.command("put-stall"), stdin=stream, stdout=subprocess.PIPE) as writer:
        try:
            assert ready(writer) == "uncommitted"
            assert caller.file.with_name("core.sqlite-wal").stat().st_size > 32768
            caller.get(ident("recording", 2), None)
            caller.put(recording(5000), error="busy")
        finally:
            writer.kill()
            writer.wait(timeout=15)
    assert writer.returncode == -9
    assert caller.run("meta").endswith(" 1")
    caller.get(ident("recording", 2), None)
    caller.get(ident("recording", 2501), None)
    caller.put(recording(2), expected=(2, True))
    caller.get(ident("recording", 2), ("recording", "-", recording(2)["recording"]))


CASES = (opening, maintained_store, containment, holdings, collections, joined_member, disclosures, transactions)

if __name__ == "__main__":
    with TemporaryDirectory(prefix="mzt-core-") as location:
        for test in CASES:
            if len(sys.argv) == 2 or test.__name__ in sys.argv[2:]:
                test(Caller(Path(sys.argv[1]).resolve(), Path(location) / test.__name__))
                print(test.__name__, "pass")
