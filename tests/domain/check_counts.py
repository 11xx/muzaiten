"""Compare production paired binding and counts with the pinned document readers."""

from contextlib import closing
from itertools import product
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_paired import A1, A2, A5, ACTOR, B, C, H, L, R, Pair
from check_history import MARK, listen
from check_reader import annotation, link, row
from check_structure import identity
from compare_core import execute

KINDS = ("binding-ambiguous", "count-buckets", "count-conflicted-alias", "count-negative-dissolves",
         "count-rule-attribution", "inert-cross-listener-link", "recording-counts-components")
ALL = {"all": True}
SELECTED = {"origins": [ACTOR]}
BUCKETS = ("counted", "merged", "ambiguous_binding", "unqualified", "unknown_qualification")


class CountsPair(Pair):
    def args(self, *args):
        return [self.paired, self.root, self.generation, *map(str, args)]

    def views(self, *requests, **options):
        payload = "".join(json.dumps(query) + "\n" for query in requests).encode()
        text = self.call("count-views", data=payload, **options)
        return [json.loads(line) for line in text.splitlines() if line.startswith("{")]

    def view(self, view="count", *, listener=L, histories="all", policy="none", **fields):
        return self.views(dict(view=view, listener=listener, histories=histories, policy=policy, **fields))[0]


def count_requests(**fields):
    return dict(listener=L, histories="all", policy="none") | fields


def corpus(make_pair, native, archive, root, reference):
    count = 0
    ref = [reference, "refimpl"] if reference else None
    with tarfile.open(archive, "r:gz") as contract:
        for name in KINDS:
            directory = root / name
            directory.mkdir()
            pair = make_pair(directory / "pair")
            pair.call("init")
            oracles = [([native], directory / "native")]
            if ref:
                oracles.append((ref, directory / "reference"))
            for cli, state in oracles:
                execute(cli, "init", state)
            source = "conformance/scenarios/" + name + "/"
            scenario = json.load(contract.extractfile(source + "scenario.json"))
            for index, step in enumerate(scenario["steps"]):
                if "import" in step:
                    document = directory / step["import"]
                    document.write_bytes(contract.extractfile(source + step["import"]).read())
                    for cli, state in oracles:
                        execute(cli, "import", state, document)
                    records = [json.loads(line) for line in execute([native], "dump", document).splitlines()]
                    core, history = [], []
                    for record in records:
                        kind, body = next(iter(record.items()))
                        if kind in ("header", "trailer"):
                            continue
                        subject = body.get("from", body.get("subject", ""))
                        destination = history if (kind in ("history", "listen") or
                                                   subject.startswith(("history_", "listen_"))) else core
                        destination.append(record)
                    required = next((z["listen"]["recording"] for z in history if "listen" in z
                                     and isinstance(z["listen"].get("recording"), str)), None)
                    if required is None:
                        # Mixed admission needs a witnessed recording. This separate
                        # lineage is outside the published count universe.
                        required = identity("recording", 777)
                        lineage = identity("history", 777)
                        core.append(row("recording", 777))
                        history += [row("history", 777, listener=identity("listener", 777), kind="native"),
                                    listen(777, history=lineage, recording=required)]
                    pair.observe(f"source-{index}", required=required, core=core, history=history)
                    continue
                request = step["view"]
                actual, = pair.views(request)
                assert actual == step["expect"], (name, request, actual, step["expect"])
                query_path = directory / "request.json"
                query_path.write_text(json.dumps(request))
                for cli, state in oracles:
                    oracle = json.loads(execute(cli, "view", state, query_path))
                    assert actual == oracle, (name, request, actual, oracle)
                count += 1

            if name == "recording-counts-components":
                for selection, trust, policy in product(("all", [H, identity("history", 99)], []),
                                                       (ALL, {"origins": []}, None), ("none", "p")):
                    fields = count_requests(histories=selection, policy=policy)
                    if trust is not None:
                        fields["trust"] = trust
                    bulk = pair.view("recording-counts", **fields)
                    rows = {item["recording"]: item for item in bulk["recordings"]}
                    targets = sorted({R, B, C, identity("recording", 99), *rows})
                    queries = [dict(view="count", **fields, recording=target) for target in targets]
                    for target, count_result in zip(targets, pair.views(*queries), strict=True):
                        assert count_result["universe"] == bulk["universe"]
                        assert sum(count_result["buckets"].values()) == bulk["universe"]
                        subset = {key: count_result["buckets"][key] for key in BUCKETS}
                        assert rows.get(target) == (dict(recording=target, **subset) if any(subset.values()) else None), (
                            target, fields, subset, rows)
    print(f"{count} published views in {len(KINDS)} scenarios matched expectations and "
          f"{'both conformance implementations' if reference else 'native mdm-conform'}")


def transitions(make_pair, root):
    pair = make_pair(root)
    pair.call("init")
    extra, third = identity("history", 2), identity("listen", 3)
    pair.observe("seed", core=[row("recording"), row("recording", 2)], history=[
        row("history", listener=L, kind="native"), row("history", 2, listener=L, kind="native"),
        listen(1, recording=R), listen(2, history=extra, recording=B), listen(3, recording=R),
        listen(4, recording=MARK), listen(5),
        link(1, A1, A2, "same-listen", state="accepted", origin=ACTOR),
        link(2, A2, third, "same-listen", state="accepted", origin=ACTOR),
    ])
    assert pair.view(recording=R)["buckets"]["counted"] == 2
    assert pair.view("binding", listen=A1)["component"]["members"] == [A1]
    assert pair.view("binding", listen=A1, trust=SELECTED)["component"]["targets"] == [R, B]
    assert pair.view("binding", listen=identity("listen", 4))["entry"]["reason"] == "witness-withheld"
    assert pair.view("binding", listen=A5)["entry"]["reason"] == "no-claim"
    pair.call("trust", "grant", ACTOR, "grant")
    merged = pair.view(histories=[H], recording=R)
    assert merged["buckets"]["ambiguous_binding"] == 2 and merged["buckets"]["out_of_scope"] == 1, merged
    assert merged == pair.view(histories=[H], recording=R, trust=SELECTED)
    result = pair.view("recording-counts", histories=[H])
    assert [r["ambiguous_binding"] for r in result["recordings"]] == [2, 2], result
    same_as = link(20, R, B, "same-as", state="accepted", origin=ACTOR)
    pair.core("recording-merge", same_as)
    merged = pair.view(histories=[H], recording=R)
    assert merged["buckets"]["counted"] == 1 and merged["merged_by_rule"] == {"undeclared": 1}, merged
    pair.core("recording-split", link(21, R, B, "same-as", state="retracted", origin=ACTOR,
                                    supersedes=[identity("link", 20)]))
    assert pair.view(recording=R)["buckets"]["ambiguous_binding"] == 3

    # The middle component becomes three singletons, including the member
    # outside the command that retracts the sole connection to it.
    original = listen(1, recording=R)
    negative = link(3, A1, third, "same-listen", state="rejected", origin=ACTOR)
    pair.observe("dissolve", core=[row("recording")], history=[original, negative])
    split = pair.view(recording=R)
    assert split["buckets"]["counted"] == 2 and split["buckets"]["ambiguous_binding"] == 0, split
    assert [item["reason"] for item in split["inert_links"]] == ["contradicted", "negative", "contradicted"], split
    assert split == pair.view(recording=R, trust=SELECTED)
    release = link(4, A1, third, "same-listen", state="retracted", origin=ACTOR, supersedes=[identity("link", 3)])
    pair.observe("release", core=[row("recording")], history=[original, release], fault="derived-before")
    assert pair.view(recording=R)["buckets"]["ambiguous_binding"] == 3
    assert pair.observe("release", core=[row("recording")], history=[original, release]).splitlines()[0].endswith(" 1")

    clear = annotation(3, third, kind="excluded/1", state="cleared", origin=ACTOR,
                       supersedes=[identity("annotation", 1)])
    del clear["annotation"]["value"]
    pair.observe("exclude-conflict", core=[row("recording")], history=[original,
        annotation(1, third, kind="excluded/1", value={}, origin=ACTOR),
        annotation(2, third, kind="excluded/1", value={}, origin=ACTOR), clear], fault="derived-after")
    assert pair.view(recording=R)["buckets"]["exclusion_conflict"] == 3
    assert pair.view("recording-counts")["recordings"] == []
    pair.call("trust", "revoke", ACTOR, "revoke")
    assert pair.view(recording=R)["buckets"]["counted"] == 2

    # Native and imported listens have different lineage even when both
    # witnesses were created by a player. A retried receipt contributes once.
    local = pair.run("history-meta").split()[1]
    args = ("listen", identity("listen", 90), "-", R, 1234)
    pair.call("cancel-derived", identity("listen", 90), R)
    assert pair.single(*args).split()[1] == "1"
    pair.single("listen", identity("listen", 91), "-", R, 1234)
    local_count = pair.view(listener=local, recording=R)
    assert local_count["buckets"]["counted"] == 2 and local_count["universe"] == 2, (local, local_count)
    pair.observe("disclose-witness", core=[row("recording")], history=[listen(4, recording=R)])
    disclosed = pair.view(recording=R)
    assert disclosed["buckets"]["counted"] == 3 and disclosed["buckets"]["unbound"] == 1, disclosed
    pair.verify()
    print("Local grant/revoke, recording aliases, dissolved listen neighbourhood, component scope, "
          "marks, process death and equal native repetitions verified")


def listener_scope(make_pair, root):
    pair = make_pair(root)
    pair.call("init")
    other, foreign = identity("listener", 2), identity("history", 2)
    pair.observe("seed", history=[
        row("history", listener=L, kind="native"),
        row("history", 2, listener=other, kind="native"),
        listen(1, recording=R), listen(2, history=foreign, recording=R),
        link(1, A1, A2, "same-listen", state="accepted", origin=ACTOR),
    ])
    pair.call("trust", "grant", ACTOR, "grant")
    first = pair.view(recording=R, histories=[foreign])
    assert first["ignored_histories"] == [foreign] and first["buckets"]["out_of_scope"] == 1
    assert [edge["reason"] for edge in first["inert_links"]] == ["cross-listener"]
    merged = link(13, L, other, "same-listener", state="accepted", origin=ACTOR)
    pair.core("join-listeners", merged)
    joint = pair.view(recording=R)
    assert joint["universe"] == 2 and joint["buckets"]["merged"] == 1
    subset = pair.view(recording=R, histories=[foreign])
    assert subset["buckets"]["counted"] == subset["buckets"]["out_of_scope"] == 1
    pair.core("split-listeners", link(14, L, other, "same-listener", state="retracted",
                                       supersedes=[identity("link", 13)], origin=ACTOR))
    assert pair.view(recording=R, histories=[foreign]) == first
    print("Listener merge and split moved the same-listen component into and out of the count scope")


def out_of_order(make_pair, root):
    earlier = link(30, A1, B, "listen-of", state="accepted", origin=ACTOR)
    later = link(31, A1, B, "listen-of", state="retracted", origin=ACTOR,
                 supersedes=[identity("link", 30)])
    witness = listen(1, recording=R)
    outcomes = []
    for name, order in (("forward", (earlier, later)), ("reverse", (later, earlier))):
        pair = make_pair(root / name)
        pair.call("init")
        pair.observe("seed", core=[row("recording"), row("recording", 2)],
                     history=[row("history", listener=L, kind="native"), witness])
        pair.call("trust", "grant", ACTOR, "grant")
        for index, claim in enumerate(order):
            pair.observe(f"claim-{index}", core=[row("recording")], history=[witness, claim])
        binding = pair.view("binding", listen=A1)
        assert binding["entry"] == dict(state="bound", basis="witness", reason=None, recording=R, targets=[R]), binding
        counts = pair.view("recording-counts")
        assert [entry["recording"] for entry in counts["recordings"]] == [R], counts
        outcomes.append((binding, counts))
    assert outcomes[0] == outcomes[1]
    print("A late causal parent did not revive a retracted direct binding or its recording count")


def schema2(pair):
    """Reopen a populated schema 2 pair, preserving the original ledger and witnesses."""
    statements = ("SELECT * FROM ops_command", "SELECT * FROM ops_pair_receipt", "SELECT * FROM history_record",
                  "SELECT * FROM ops_stamp", "SELECT * FROM history_parent ORDER BY child,parent",
                  "SELECT * FROM ops_dirty_listen")
    paths = [Path(str(path) + ".accepted") for path in (pair.file, pair.history)]
    witnesses = [path.read_bytes() for path in paths]
    old = _history_rows(pair.history, statements)
    assert pair.view(recording=R)["buckets"]["excluded"] == 1
    assert [path.read_bytes() for path in paths] == witnesses
    assert old == _history_rows(pair.history, statements)
    with closing(sqlite3.connect(pair.history)) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (3,)
    assert pair.single("listen", A2, "-", R, 1234).split()[1] == "1"


def _history_rows(path, statements):
    with closing(sqlite3.connect(path)) as db:
        return [db.execute(sql).fetchall() for sql in statements]


def main():
    paired, single, core, native, archive = (Path(arg).resolve() for arg in sys.argv[1:6])
    reference = Path(sys.argv[6]).resolve() if len(sys.argv) > 6 and sys.argv[6] != "-" else None

    def make_pair(root, generation=None):
        pair = CountsPair(single, core, root, generation)
        pair.paired = paired
        return pair

    if len(sys.argv) > 8:
        schema2(make_pair(Path(sys.argv[7]), sys.argv[8]))
        print("Genuine schema 2 original facts, receipts and witness bytes preserved")
        return
    with TemporaryDirectory(prefix="domain-counts-") as temp:
        root = Path(temp)
        fixture = Path(__file__).parent / "fixtures" / "history-v2.tar.gz"
        with tarfile.open(fixture, "r:gz") as archive_v2:
            generation = archive_v2.extractfile("generation.txt").read().decode()
            pair = make_pair(root / "schema2", generation)
            pair.file.parent.mkdir(mode=0o700, parents=True)
            for name in ("core.sqlite", "history.sqlite", "core.sqlite.accepted", "history.sqlite.accepted"):
                path = pair.file.parent / name
                path.write_bytes(archive_v2.extractfile(name).read())
                path.chmod(0o600)
        schema2(pair)
        print("Genuine schema 2 original facts, receipts and witness bytes preserved")
        corpus(make_pair, native, archive, root, reference)
        transitions(make_pair, root / "transitions")
        listener_scope(make_pair, root / "listener-scope")
        out_of_order(make_pair, root / "out-of-order")


if __name__ == "__main__":
    main()
