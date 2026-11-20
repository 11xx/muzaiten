"""Private scans keep locator handles across processes and compare full signatures.

Reject a fractional edit skipped as unchanged, absence inferred from a partial
walk, and a replay that returns anything other than its original assignments.
"""

from contextlib import closing
import json
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "legacy_parity")]
from check_core import Caller
from check import wav

executable = Path(sys.argv[1]).resolve()
second = 1_750_000_000
before, edited = [wav(title, b"00000000-0000-4000-8000-000000000004", (0, 1, 0, -1))
                  for title in (b"Before", b"Edited")]
assert len(before) == len(edited) and before != edited
measure = "--measure" in sys.argv
trace_opens = "--trace" in sys.argv


class Client(Caller):
    def __init__(self, root, generation=None):
        super().__init__(executable, root, generation)

    def call(self, *args, data=None, failure=None, lost=False):
        command = [executable, self.root, self.generation, *map(str, args)]
        trace = self.root.parent / "placement-opens.trace"
        if trace_opens and args[0] in ("scan", "cancel-scan"):
            command = ["strace", "-f", "-e", "trace=openat,openat2", "-o", trace, *command]
        result = subprocess.run(command, input=None if data is None else json.dumps(data),
                                text=True, capture_output=True, timeout=30)
        if lost:
            assert result.returncode == -signal.SIGKILL and result.stdout == "committed before acknowledgement\n", result
            return
        if failure:
            assert result.returncode == 1 and failure in result.stderr and not result.stdout, result
            return
        assert result.returncode == 0, result
        body = json.loads(result.stdout) if result.stdout else None
        if command[0] == "strace":
            body["opens"] = sum('.wav"' in line for line in trace.read_text().splitlines())
            assert body["opens"] == 0, body
        return body

    def scan(self, root, name, *, cancel=False):
        result = self.call("cancel-scan" if cancel else "scan", root, name)
        assert result["canceled"] == cancel and result["sourceWrites"] == 0, result
        return result

    def placement(self, root, path):
        result = self.call("find", root, path)
        assert result["reads"] == 1
        return result["rows"][0] if result["rows"] else None

    def update(self, mode, token, name, rows, **checks):
        return self.call(mode, token[0], name, token[1], data=rows, **checks)


def media(path, content=before, fraction=101_000_000):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)
    stamp = second * 1_000_000_000 + fraction
    os.utime(path, ns=(stamp, stamp))
    assert path.stat().st_mtime_ns == stamp


def durable(client):
    with closing(sqlite3.connect(client.file.as_uri() + "?mode=ro", uri=True)) as db:
        return [db.execute(sql).fetchall() for sql in (
            "SELECT * FROM core_meta",
            "SELECT * FROM ops_file_root ORDER BY root",
            "SELECT * FROM ops_file_placement ORDER BY root,relative_path",
            "SELECT * FROM identity ORDER BY rid",
            "SELECT * FROM ops_command ORDER BY client_id",
            "SELECT * FROM ops_stamp ORDER BY serial",
            "PRAGMA foreign_key_check",
        )] + [client.file.with_name("core.sqlite.accepted").read_bytes()]


def test(client, folder):
    client.call("init")
    root = folder / "music space%_[a]"
    name, other = "child/mix %_.wav", "keep.wav"
    media(root / name)
    media(root / other, fraction=0)
    initial = client.scan(root, "initial")
    placed = client.placement(root, name)
    sibling = client.placement(root, other)
    assert placed[1][0].startswith("file_") and placed[1][0] != sibling[1][0]
    assert placed[3:] == [True, True] and sibling[2][2] == 0
    assert initial["found"] == initial["positives"] == initial["writes"] == 2
    assert initial["chunks"] == 1 and initial["receipts"] == 2
    with closing(sqlite3.connect(client.file.as_uri() + "?mode=ro", uri=True)) as db:
        assert db.execute("SELECT frontier FROM core_meta").fetchone() == (0,)
        assert db.execute("SELECT count(*) FROM record").fetchone() == (0,)
    assert client.call("pending", root, name, 1)["rows"] == [sibling]
    assert client.call("pending", root, "", 0)["rows"] == []
    client.call("pending", root, "", 513, failure="exceeds the row limit")
    ordinary = client.scan(root, "ordinary-unchanged")
    assert ordinary["root"] == initial["root"] and ordinary["skipped"] == 2
    assert (ordinary["chunks"], ordinary["writes"], ordinary["receipts"], ordinary["reads"]) == (0, 0, 1, 1)
    assert client.placement(root, name) == placed

    media(root / name, edited, 907_000_000)
    correction = client.scan(root, "changed")
    updated = client.placement(root, name)
    assert correction["positives"] == correction["writes"] == 1, "Fractional edit was skipped"
    assert placed[2] == [len(before), second, 101_000_000] and updated[2] == [len(edited), second, 907_000_000]
    assert updated[1] == [placed[1][0], placed[1][1] + 1] and updated[3:] == [True, True]
    assert client.placement(root, other) == sibling

    prefixed = folder / (root.name + " sibling")
    count = 12000 if measure else 520
    for i in range(count):
        media(prefixed / f"{i:06} %_.wav")
    narrow_before = [client.call("find", root, name), client.call("pending", root, name, 1)]
    partial = client.scan(prefixed, "first-chunk", cancel=True)
    assert partial["chunks"] == 1 and partial["positives"] == partial["writes"] == 256
    large = client.scan(prefixed, "large")
    assert large["skipped"] == 256 and large["writes"] == count - 256
    assert large["chunks"] == (count - 256 + 255) // 256
    large_stable = client.scan(prefixed, "large-unchanged")
    assert large_stable["skipped"] == count
    assert (large_stable["chunks"], large_stable["writes"], large_stable["receipts"]) == (0, 0, 1)
    assert large_stable["reads"] == (count + 511) // 512
    narrow_after = [client.call("find", root, name), client.call("pending", root, name, 1)]
    assert narrow_before == narrow_after, "Narrow reads scaled with an unrelated root"
    nested = client.scan(root / "child", "overlap")
    assert nested["root"] != correction["root"]
    assert client.placement(root / "child", Path(name).name)[1][0] != updated[1][0]

    (root / name).unlink()
    media(root / "fresh.wav")
    if os.geteuid() != 0:
        blocked = root / "unreadable"
        blocked.mkdir(mode=0o000)
        try:
            incomplete = client.scan(root, "incomplete-partial")
            assert incomplete["incomplete"] and incomplete["positives"] == 1 and incomplete["missing"] == 0
            assert client.placement(root, name) == updated
        finally:
            blocked.chmod(0o700)
    one_missing = client.scan(root, "one-missing")
    absent = client.placement(root, name)
    assert one_missing["missing"] == 1 and absent[3] is False
    assert absent[1] == [updated[1][0], updated[1][1] + 1]
    assert all(file[0] != name for file in client.call("pending", root)["rows"])
    assert client.placement(prefixed, "000000 %_.wav")[3] is True
    assert client.placement(root / "child", Path(name).name)[3] is True

    for existing in (root / other, root / "fresh.wav"):
        existing.unlink()
    empty = client.scan(root, "empty")
    assert empty["incomplete"] and empty["missing"] == 0 and client.placement(root, other) == sibling
    unavailable = root.with_name("offline")
    root.rename(unavailable)
    offline = client.scan(root, "offline")
    assert offline["incomplete"] and offline["writes"] == 0 and client.placement(root, other) == sibling
    unavailable.rename(root)
    media(root / name, edited, 907_000_000)
    media(root / other, fraction=0)
    recovered = client.scan(root, "return")
    returned = client.placement(root, name)
    assert recovered["positives"] == 1 and returned[1] == [absent[1][0], absent[1][1] + 1]
    assert returned[2:] == updated[2:] and client.placement(root, other) == sibling
    assert client.scan(root, "recovered-unchanged")["writes"] == 0
    other_generation = Client(client.root)
    other_generation.call("init")
    other_generation.scan(root, "initial")
    assert other_generation.placement(root, name)[1][0] != returned[1][0]
    snapshot = client.call("snapshot", root)
    unrelated = other_generation.call("snapshot", root)
    assert snapshot["scan"][0] == unrelated["scan"][0]
    other_generation.call("update", unrelated["scan"][0], "wrong-generation", unrelated["scan"][1], client.generation,
                          data=[[name, 1, returned[2]]], failure="scan is obsolete")
    print(json.dumps({"ordinaryFirst": initial, "ordinaryUnchanged": ordinary, "edited": correction,
                      "cancel": partial, "large": large, "largeUnchanged": large_stable,
                      "narrowBefore": [result["steps"] for result in narrow_before],
                      "narrowAfter": [result["steps"] for result in narrow_after]}))
    return root, name, returned


def verify_command_boundaries(client, root, path, placement):
    old = client.call("begin", root, "old")["scan"]
    active = client.call("begin", root, "current")["scan"]
    assert old[0] == active[0] and old[1] + 1 == active[1]
    assert client.call("begin", root, "old")["scan"] == old
    client.call("begin", root / "child", "old", failure="CORE-COMMAND-ID-REUSED")
    change = [path, placement[1][1], [len(edited), second, 919_000_000]]
    client.update("update", active, "old", [change], failure="CORE-COMMAND-ID-REUSED")
    client.update("update", old, "stale-run", [change], failure="scan is obsolete")
    initial = durable(client)
    hypothetical = ["other %_.wav", None, [1, 0, None]]
    client.update("update", active, "stale-file", [hypothetical, [path, placement[1][1] - 1, change[2]]],
                  failure="placement version changed")
    assert durable(client) == initial, "A rejected batch left a placement or retry receipt"
    client.update("update", active, "duplicate", [hypothetical, hypothetical], failure="Duplicate")
    client.update("update", active, "oversized", [hypothetical] * 257, failure="exceeds the row limit")
    client.update("update", active, "escapes", [["../escape.wav", None, change[2]]], failure="Invalid scan path")
    client.update("deny", active, "writes", [hypothetical, change], failure="not authorized")
    assert durable(client) == initial, "A failed COMMIT survived or published its receipt"

    client.update("lost", active, "writes", [hypothetical, change], lost=True)
    committed = client.placement(root, path)
    added = client.placement(root, hypothetical[0])
    assert committed[1] == [placement[1][0], placement[1][1] + 1] and added[2][2] is None
    # Move the root and file versions past the original acceptance, then ask a
    # fresh process to recover the original response.
    later = client.call("begin", root, "after")["scan"]
    client.update("update", later, "remove", [[path, committed[1][1], None]])
    saved = durable(client)
    retry = client.update("update", active, "writes", [hypothetical, change])
    assert retry == {"changed": True, "replayed": True, "frontier": 0, "files": [added[1], committed[1]]}
    assert durable(client) == saved
    client.update("update", active, "writes", [hypothetical, [path, change[1], [len(edited), second, 920_000_000]]],
                  failure="CORE-COMMAND-ID-REUSED")
    client.update("update", active, "writes", [change, hypothetical], failure="CORE-COMMAND-ID-REUSED")
    client.update("update", active, "writes", [[hypothetical[0], 0, hypothetical[2]], change],
                  failure="CORE-COMMAND-ID-REUSED")
    client.update("update", active, "writes", [[hypothetical[0], None, [1, 0, -1]], change],
                  failure="CORE-COMMAND-ID-REUSED")
    assert durable(client) == saved
    print("Native transaction rollback, lost acknowledgement, obsolete scan/file versions and exact replay checked")


with TemporaryDirectory(prefix="mzt-file-placements-") as scratch:
    folder = Path(scratch)
    client = Client(folder / "profile")
    verify_command_boundaries(client, *test(client, folder))
