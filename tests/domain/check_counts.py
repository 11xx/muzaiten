"""Compare production paired binding and counts with the pinned document readers."""

from contextlib import closing
from itertools import product
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_paired import A1, A2, A3, A5, ACTOR, B, C, H, L, R, STRANGER, Pair, scoped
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


def singleton_cost(make_pair, root):
    """Unrelated singleton overrides must leave filtered VM work bounded."""
    request = count_requests(view="count", recording=R)
    payload = (json.dumps(request) + "\n").encode() * 6

    def run(size, distinct):
        pair = make_pair(root / f"{size}-{distinct}")
        pair.call("init")
        pair.call("trust", "grant", ACTOR, "grant")
        core = [row("recording"), row("recording", 2)]
        history = [row("history", listener=L, kind="native"), listen(1, recording=R)]
        for i in range(size):
            n = 3 + i
            target = identity("recording", n) if distinct else B
            eid = identity("listen", n)
            if distinct:
                core.append(row("recording", n))
            if i % 2:
                history += [listen(n, recording=target), annotation(n, eid, kind="excluded/1", value={}, origin=ACTOR)]
            else:
                history += [listen(n), link(n, eid, target, "listen-of", state="accepted", origin=ACTOR)]
        pair.observe("load", core=core, history=history)
        completed = subprocess.run(pair.args("count-views"), input=payload, capture_output=True,
                                   env={**os.environ, "MZT_COUNT_COST": "1"}, check=True, timeout=15)
        results = [json.loads(line) for line in completed.stdout.splitlines() if line.startswith(b"{")]
        assert len(results) == 6
        for answer in results:
            assert answer["universe"] == size + 1, answer
            assert {k: v for k, v in answer["buckets"].items() if v} == {
                "counted": 1, "excluded": size // 2, "bound_elsewhere": size // 2,
            }, answer
        cost = next(line for line in completed.stderr.splitlines() if line.startswith(b"read-vm-fullscan "))
        return int(cost.split()[1])

    for distinct in (False, True):
        small, large = [run(n, distinct) for n in (16, 1024)]
        assert large <= small + 512, ("unrelated singleton overrides increased filtered SQLite VM work",
                                      distinct, small, large)
        print(f"Six filtered reads, distinct targets {distinct}, 16 vs 1024 overrides: {small} vs {large} VM steps")


def singleton_transitions(make_pair, root):
    pair = make_pair(root)
    pair.call("init")
    extra, foreign = (identity("history", i) for i in (2, 3))
    a3, a4 = (identity("listen", i) for i in (3, 4))
    anchor = listen(1, recording=R)
    core = [row("recording"), row("recording", 2)]
    def edge(number, subject, target, relation, state, supersedes=()):
        return link(number, subject, target, relation, state=state, origin=ACTOR,
                    supersedes=[identity("link", i) for i in supersedes])

    def apply(command, *records, **options):
        return pair.observe(command, history=[anchor, *records], **options)

    def check(positive, candidates, **fields):
        result = pair.view(recording=R, **fields)
        assert {k: v for k, v in result["buckets"].items() if v} == positive, result
        assert (result["candidate_edges"], result["candidate_components"]) == candidates, result
        assert sum(positive.values()) == result["universe"] == 4, result
        return result

    pair.call("trust", "grant", ACTOR, "grant")
    pair.observe("seed", core=core, history=[
        row("history", listener=L, kind="native"), row("history", 2, listener=L, kind="imported"),
        row("history", 3, listener=identity("listener", 3), kind="native"),
        anchor, listen(2, history=extra, witness="provider-row", recording=MARK),
        listen(3, history=extra, witness="provider-row", recording=B), listen(4, recording=R),
        listen(5, history=foreign, recording=R), edge(1, A1, A2, "same-listen", "candidate"),
        edge(2, A1, a4, "same-listen", "candidate"),
    ])
    initial = dict(counted=2, unbound=1, bound_elsewhere=1)
    check(initial, (1, 2))
    subset = check(dict(unbound=1, bound_elsewhere=1, out_of_scope=2), (0, 0), histories=[extra, foreign])
    assert subset["ignored_histories"] == [foreign], subset
    assert pair.view()["candidate_edges"] == 2

    bind = edge(3, A2, R, "listen-of", "accepted")
    # The pinned scan sees the old aggregate both before and after an
    # acknowledged ingress updates the singleton in the writer's cut.
    result = pair.call("count-overlap", "bind", R, L, data=scoped([row("recording")], [anchor, bind]))
    assert result.splitlines()[0] == "counts 2 2 3", result
    current = check(dict(counted=3, bound_elsewhere=1), (2, 3))
    assert pair.view(recording=R, trust=SELECTED) == current

    to_b = edge(5, A2, B, "listen-of", "accepted")
    apply("redirect", edge(4, A2, R, "listen-of", "retracted", [3]), to_b)
    check(dict(counted=2, bound_elsewhere=2), (1, 2))
    pair.core("merge-recording", edge(6, R, B, "same-as", "accepted"))
    check(dict(counted=4), (2, 3))
    pair.core("split-recording", edge(7, R, B, "same-as", "retracted", [6]))
    check(dict(counted=2, bound_elsewhere=2), (1, 2))

    retract = edge(8, A2, B, "listen-of", "retracted", [5])
    apply("retract", retract, fault="derived-before")
    check(initial, (1, 2))
    assert apply("retract", retract).splitlines()[0].endswith(" 1")

    mark = annotation(1, a4, kind="excluded/1", value={}, origin=ACTOR)
    apply("set", mark, fault="derived-after")
    check(dict(counted=1, excluded=1, unbound=1, bound_elsewhere=1), (0, 0))
    assert apply("set", mark).splitlines()[0].endswith(" 1")
    clear = annotation(2, a4, kind="excluded/1", state="cleared", origin=ACTOR)
    del clear["annotation"]["value"]
    apply("conflict", clear)
    check(dict(counted=1, exclusion_conflict=1, unbound=1, bound_elsewhere=1), (0, 0))
    resolution = annotation(3, a4, kind="excluded/1", state="cleared", origin=ACTOR,
                            supersedes=[identity("annotation", 1)])
    del resolution["annotation"]["value"]
    apply("clear", resolution)
    check(initial, (1, 2))

    apply("rebind", edge(9, A2, R, "listen-of", "accepted", [4]))
    check(dict(counted=3, bound_elsewhere=1), (2, 3))
    apply("merge-listen", edge(10, A1, A2, "same-listen", "accepted", [1]))
    merged = check(dict(counted=2, merged=1, bound_elsewhere=1), (1, 2))
    assert merged["merged_by_rule"] == {"undeclared": 1}, merged
    check(dict(counted=2, out_of_scope=2), (1, 2), histories=[H])
    apply("split-listen", edge(11, A1, A2, "same-listen", "candidate", [10]))
    check(dict(counted=3, bound_elsewhere=1), (2, 3))
    pair.call("trust", "revoke", ACTOR, "revoke")
    check(initial, (0, 0))
    pair.call("trust", "restore", ACTOR, "grant")
    check(dict(counted=3, bound_elsewhere=1), (2, 3))
    apply("disclose", listen(2, history=extra, witness="provider-row", recording=B))
    check(dict(counted=3, bound_elsewhere=1), (2, 3))
    assert pair.view("binding", listen=A2)["entry"]["basis"] == "link"
    apply("ambiguous-singleton", edge(12, A2, B, "listen-of", "accepted", [8]))
    ambiguous = dict(counted=2, ambiguous_binding=1, bound_elsewhere=1)
    check(ambiguous, (1, 2))
    assert pair.view(recording=B)["buckets"]["ambiguous_binding"] == 1
    pair.core("merge-ambiguous", edge(13, R, B, "same-as", "accepted", [7]))
    check(dict(counted=4), (2, 3))
    pair.core("split-ambiguous", edge(14, R, B, "same-as", "retracted", [13]))
    check(ambiguous, (1, 2))
    apply("unbind-disclosed", edge(15, A2, R, "listen-of", "retracted", [9]),
          edge(16, A2, B, "listen-of", "retracted", [12]))
    check(dict(counted=2, bound_elsewhere=2), (1, 2))
    assert pair.view("binding", listen=A2)["entry"]["basis"] == "witness"
    pair.verify()
    print("Singleton retraction, trust, alias, conflict, candidate and group transitions preserve exact paired counts")


def singleton_cancel(make_pair, root):
    pair = make_pair(root)
    pair.call("init")
    local = pair.run("history-meta").split()[1]
    pair.call("trust", "grant", ACTOR, "grant")
    new = identity("listen", 90)
    pair.observe("future-mark", history=[row("history", listener=L, kind="native"), listen(1, recording=R),
        annotation(1, new, listener=local, kind="excluded/1", value={}, origin=ACTOR)])
    pair.call("cancel-derived", new, R, "excluded")
    assert pair.single("listen", new, "-", R, 1234).split()[1] == "1"
    count = pair.view(listener=local, recording=R)
    assert count["universe"] == 1 and count["buckets"]["excluded"] == 1, count
    print("Cancellation before derived commit preserves one excluded native play on retry and restart")


def history_edit_trust_invalidation(make_pair, root):
    """Origin trust changes invalidate excluded/1 counts sharing a History-only edit."""
    edit_listen = identity("edit", 1)
    edit_lineage = identity("edit", 2)
    stranger_lineage = identity("origin", 7)
    other_recording = B
    a4 = identity("listen", 4)

    def seed_pair(path):
        pair = make_pair(path)
        pair.call("init")
        pair.call("trust", "grant-actor", ACTOR, "grant")
        clear_a1 = annotation(3, A1, kind="excluded/1", state="cleared", at=200,
                              origin=ACTOR, supersedes=[identity("annotation", 1)])
        del clear_a1["annotation"]["value"]
        clear_a4 = annotation(7, a4, kind="excluded/1", state="cleared", at=200,
                              origin=ACTOR, supersedes=[identity("annotation", 5)])
        del clear_a4["annotation"]["value"]
        pair.observe("seed", core=[row("recording"), row("recording", 2)], history=[
            row("history", listener=L, kind="native"),
            listen(1, recording=R), listen(2, recording=R), listen(3, recording=R),
            listen(4, recording=other_recording), listen(5, recording=other_recording),
            listen(6, recording=other_recording),
            link(1, A1, A2, "same-listen", state="accepted", origin=ACTOR),
            link(2, a4, A5, "same-listen", state="accepted", origin=ACTOR),
            # Co-edited excluded/1 pair on {A1, A2} with a History-only sibling by STRANGER on A3.
            annotation(1, A1, kind="excluded/1", value={}, at=100, origin=ACTOR, edit=edit_listen),
            annotation(2, A2, kind="excluded/1", value={}, at=100, origin=ACTOR, edit=edit_listen),
            clear_a1,
            annotation(4, A3, kind="org.example.note/1", value="sibling", at=100, origin=STRANGER, edit=edit_listen),
            # Co-edited excluded/1 pair on {a4, A5} with a History-only sibling by stranger_lineage on H.
            annotation(5, a4, kind="excluded/1", value={}, at=100, origin=ACTOR, edit=edit_lineage),
            annotation(6, A5, kind="excluded/1", value={}, at=100, origin=ACTOR, edit=edit_lineage),
            clear_a4,
            annotation(8, H, kind="org.example.note/1", value="lineage", at=100, origin=stranger_lineage, edit=edit_lineage),
        ])
        with closing(sqlite3.connect(pair.file)) as db:
            assert db.execute("SELECT count(*) FROM annotation").fetchone() == (0,)
        return pair

    pair = seed_pair(root / "live")
    with_listen_stranger = {"origins": [ACTOR, STRANGER]}
    with_both_strangers = {"origins": [ACTOR, STRANGER, stranger_lineage]}
    for target in (R, other_recording):
        before = pair.view(recording=target)
        assert before == pair.view(recording=target, trust=SELECTED), (target, before)
        assert before["buckets"]["counted"] == 2 and before["buckets"]["merged"] == 1
        assert before["buckets"]["exclusion_conflict"] == 0

    # Granting trust to STRANGER makes edit_listen incoherent while edit_lineage remains coherent.
    pair.call("trust", "grant-stranger", STRANGER, "grant")
    with closing(sqlite3.connect(pair.history)) as db:
        assert db.execute("SELECT dirty FROM history_count_cut WHERE singleton=1").fetchone() == (0,)
    r_after = pair.view(recording=R)
    assert r_after == pair.view(recording=R, trust=with_listen_stranger), r_after
    assert r_after["buckets"]["counted"] == 1 and r_after["buckets"]["merged"] == 0
    assert r_after["buckets"]["exclusion_conflict"] == 2
    b_after = pair.view(recording=other_recording)
    assert b_after == pair.view(recording=other_recording, trust=with_listen_stranger), b_after
    assert b_after["buckets"]["counted"] == 2 and b_after["buckets"]["merged"] == 1
    assert b_after["buckets"]["exclusion_conflict"] == 2
    assert pair.view("recording-counts") == pair.view("recording-counts", trust=with_listen_stranger)

    # Granting trust to stranger_lineage also makes edit_lineage incoherent (lineage-subject sibling).
    pair.call("trust", "grant-lineage-stranger", stranger_lineage, "grant")
    with closing(sqlite3.connect(pair.history)) as db:
        assert db.execute("SELECT dirty FROM history_count_cut WHERE singleton=1").fetchone() == (0,)
    for target in (R, other_recording):
        granted = pair.view(recording=target)
        assert granted == pair.view(recording=target, trust=with_both_strangers), (target, granted)
        assert granted["buckets"]["counted"] == 1 and granted["buckets"]["merged"] == 0
        assert granted["buckets"]["exclusion_conflict"] == 4
    assert pair.view("recording-counts") == pair.view("recording-counts", trust=with_both_strangers)

    # Revoking both origins restores edit coherence and persists across reopen.
    pair.call("trust", "revoke-stranger", STRANGER, "revoke")
    pair.call("trust", "revoke-lineage-stranger", stranger_lineage, "revoke")
    with closing(sqlite3.connect(pair.history)) as db:
        assert db.execute("SELECT dirty FROM history_count_cut WHERE singleton=1").fetchone() == (0,)
    for target in (R, other_recording):
        revoked = pair.view(recording=target)
        assert revoked == pair.view(recording=target, trust=SELECTED), (target, revoked)
        assert revoked["buckets"]["counted"] == 2 and revoked["buckets"]["merged"] == 1
        assert revoked["buckets"]["exclusion_conflict"] == 0
    assert pair.view("recording-counts") == pair.view("recording-counts", trust=SELECTED)
    pair.verify()

    # Crash recovery across trust invalidation converges to Selected trust on restart.
    for fault in ("history-before", "history-after", "derived-before", "derived-after"):
        crashed = seed_pair(root / f"crash-{fault}")
        crashed.call("trust", "grant-stranger", STRANGER, "grant", fault=fault)
        recovered = crashed.view(recording=R)
        assert recovered == crashed.view(recording=R, trust=with_listen_stranger), (fault, recovered)
        assert recovered["buckets"]["counted"] == 1 and recovered["buckets"]["exclusion_conflict"] == 2
        crashed.verify()

    # Upgrading an existing v4 History store drops history_count_subject, keeps
    # ops_history_binding_target, backfills edit origins, and preserves count agreement.
    upgraded = seed_pair(root / "upgrade-v4")
    with closing(sqlite3.connect(upgraded.history)) as db:
        with db:
            db.execute("DROP TABLE history_count_edit_origin")
            db.execute("DROP TABLE history_recovery_occurrence")
            db.execute("DROP INDEX history_lineage_listener")
            db.execute("DROP INDEX history_link_target")
            db.execute("DROP TRIGGER history_timeline_native")
            db.execute("DROP TABLE history_timeline")
            db.execute("DROP TABLE history_runtime")
            db.execute("CREATE INDEX history_count_subject ON history_assertion_key(kind,second,third,first)")
            db.execute("PRAGMA user_version=4")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    for target in (R, other_recording):
        assert upgraded.view(recording=target) == upgraded.view(recording=target, trust=SELECTED)
    with closing(sqlite3.connect(upgraded.history)) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (9,)
        assert not db.execute("SELECT 1 FROM sqlite_master WHERE name='history_count_subject'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE name='ops_history_binding_target'").fetchone()
        origins = set(db.execute("SELECT origin, edit FROM history_count_edit_origin").fetchall())
        assert origins == {(ACTOR, edit_listen), (STRANGER, edit_listen),
                           (ACTOR, edit_lineage), (stranger_lineage, edit_lineage)}
    upgraded.call("trust", "grant-after-upgrade", STRANGER, "grant")
    after = upgraded.view(recording=R)
    assert after == upgraded.view(recording=R, trust=with_listen_stranger), after
    assert after["buckets"]["counted"] == 1 and after["buckets"]["exclusion_conflict"] == 2
    upgraded.verify()

    # Upgrading a v8 History store containing a valid large edited annotation
    # (>4 MiB decoded value tree, <=32 MiB admission budget) succeeds cleanly
    # for both unrelated and co-edited annotations without RESOURCE-REFUSED.
    large_v8 = seed_pair(root / "upgrade-v8-large")
    large_edit = identity("edit", 99)
    large_samples = [0] * 140000
    large_v8.observe("seed-large", core=[row("recording")], history=[
        listen(1, recording=R),
        annotation(20, A3, kind="org.example.samples/1", value={"samples": large_samples},
                   at=100, origin=STRANGER, edit=large_edit),
        annotation(21, A3, kind="org.example.coedited-samples/1", value={"samples": large_samples},
                   at=100, origin=STRANGER, edit=edit_listen),
    ])
    with closing(sqlite3.connect(large_v8.history)) as db:
        body_len = db.execute(
            "SELECT length(r.body) FROM history_identity i JOIN history_record r USING(rid) WHERE i.public_id=?",
            (identity("annotation", 20),),
        ).fetchone()[0]
        assert body_len > 140000, body_len
        with db:
            db.execute("DROP TABLE history_count_edit_origin")
            db.execute("CREATE INDEX history_count_subject ON history_assertion_key(kind,second,third,first)")
            db.execute("PRAGMA user_version=8")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    for target in (R, other_recording):
        assert large_v8.view(recording=target) == large_v8.view(recording=target, trust=SELECTED)
    with closing(sqlite3.connect(large_v8.history)) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (9,)
        assert not db.execute("SELECT 1 FROM sqlite_master WHERE name='history_count_subject'").fetchone()
        origins = set(db.execute("SELECT origin, edit FROM history_count_edit_origin").fetchall())
        assert (STRANGER, large_edit) in origins and (STRANGER, edit_listen) in origins, origins
    large_v8.call("trust", "grant-large-stranger", STRANGER, "grant")
    large_after = large_v8.view(recording=R)
    assert large_after == large_v8.view(recording=R, trust=with_listen_stranger), large_after
    assert large_after["buckets"]["counted"] == 1 and large_after["buckets"]["exclusion_conflict"] == 2
    large_v8.verify()
    print("History-only co-edited trust invalidation, crash recovery, v4 and large-annotation v8 upgrades verified")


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
        assert db.execute("PRAGMA user_version").fetchone() == (9,)
        assert not db.execute("SELECT 1 FROM sqlite_master WHERE name='history_count_subject'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE name='ops_history_binding_target'").fetchone()
    assert pair.single("listen", A2, "-", R, 1234).split()[1] == "1"


def schema3(pair):
    """Rebuild a populated schema 3 projection through the paired opener."""
    def private_rows(path):
        with closing(sqlite3.connect(path)) as db:
            tables = db.execute(
                "SELECT name FROM sqlite_master WHERE type='table' "
                "AND name NOT GLOB 'ops_file_*' AND name NOT GLOB 'ops_binding_*' AND name NOT GLOB 'sqlite_*' "
                "AND name NOT GLOB 'history_count_*' AND name NOT GLOB 'history_timeline*' AND name NOT IN ('history_runtime','history_recovery_occurrence','ops_source_group') "
                "AND name NOT GLOB 'ops_rating_*' AND name NOT GLOB 'ops_portable_*' AND name NOT GLOB 'mpd_*' AND name NOT IN ('ops_catalogue_revision','ops_genre_settings','playlist','occurrence','playlist_history','ops_queue_doc','ops_queue_occurrence_hint','ops_adhoc_file','ops_adhoc_content','ops_chromaprint_index','ops_chromaprint_band','ops_observation_identity_v29','ops_observation_identity_v29_retired','ops_retired_listing_owner','ops_observation_identity_conversion','ops_local_credit_artist','ops_artwork_index')"
            ).fetchall()
            return {table: db.execute(f'SELECT * FROM "{table}" ORDER BY 1').fetchall() for table, in tables}

    stores = (pair.file, pair.history)
    witnesses = [Path(str(path) + ".accepted") for path in stores]
    original = [path.read_bytes() for path in witnesses]
    old = [private_rows(path) for path in stores]
    for path, version in zip(stores, (6, 3), strict=True):
        with closing(sqlite3.connect(path)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
    filtered = pair.view(recording=R)
    assert {k: v for k, v in filtered["buckets"].items() if v} == {
        "counted": 2, "excluded": 1, "bound_elsewhere": 2,
    }, filtered
    assert (filtered["candidate_edges"], filtered["candidate_components"]) == (1, 2), filtered
    all_rows = pair.view("recording-counts")["recordings"]
    assert [(r["recording"], r["counted"]) for r in all_rows] == [(R, 2), (B, 2)], all_rows
    assert pair.view("binding", listen=A2)["entry"]["basis"] == "link"
    assert pair.view("binding", listen=identity("listen", 4))["entry"]["basis"] == "witness"
    assert pair.view("binding", listen=A5)["entry"]["recording"] == R
    assert old == [private_rows(path) for path in stores]
    assert original == [path.read_bytes() for path in witnesses]
    for path, version in zip(stores, (35, 9), strict=True):
        with closing(sqlite3.connect(path)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
            if path == pair.history:
                assert not db.execute("SELECT 1 FROM sqlite_master WHERE name='history_count_subject'").fetchone()
                assert db.execute("SELECT 1 FROM sqlite_master WHERE name='ops_history_binding_target'").fetchone()
            if path == pair.file:
                for table in ("ops_rating_act", "ops_rating_intent", "ops_rating_publication", "ops_queue_doc", "ops_queue_occurrence_hint", "ops_genre_settings", "ops_adhoc_file", "ops_observation_identity_v29", "ops_observation_identity_v29_retired", "ops_retired_listing_owner", "ops_observation_identity_conversion", "ops_local_credit_artist", "ops_file_summary_pending", "ops_artwork_index"):
                    assert db.execute(f"SELECT count(*) FROM {table}").fetchone() == (0,)
    assert pair.single("listen", identity("listen", 90), "-", R, 1234).split()[1] == "1"
    pair.verify()
    print("Genuine Core 6 / History 3 upgrade preserved facts, receipts, acknowledgements, trust and prior repairs")


def unpack_pair(make_pair, root, version):
    fixture = Path(__file__).parent / "fixtures" / f"history-v{version}.tar.gz"
    with tarfile.open(fixture, "r:gz") as archived:
        generation = archived.extractfile("generation.txt").read().decode()
        pair = make_pair(root, generation)
        pair.file.parent.mkdir(mode=0o700, parents=True)
        for name in ("core.sqlite", "history.sqlite", "core.sqlite.accepted", "history.sqlite.accepted"):
            path = pair.file.parent / name
            path.write_bytes(archived.extractfile(name).read())
            path.chmod(0o600)
    return pair


def _history_rows(path, statements):
    with closing(sqlite3.connect(path)) as db:
        return [db.execute(sql).fetchall() for sql in statements]


def dirty_listen_pruning(make_pair, root):
    """Settled ops_dirty_listen rows beyond the 1024-sequence retention tail are pruned on refresh."""
    pair = make_pair(root)
    pair.call("init")
    assert pair.call("trust", "seed-trust", ACTOR, "grant").splitlines()[0] == "core 1 0"
    # Seed settled pair sequence 2..1500 so position > 1024 triggers tail pruning even when cut is current.
    with closing(sqlite3.connect(pair.file)) as core_db, core_db:
        effect = core_db.execute("SELECT effect FROM ops_pair_event WHERE seq=1").fetchone()[0]
        core_frontier = core_db.execute("SELECT frontier FROM core_meta WHERE singleton=1").fetchone()[0]
        core_db.executemany(
            "INSERT INTO ops_pair_event(seq,token,command_id,request,effect,core_frontier,core_changed,state) "
            "VALUES(?,?,NULL,NULL,?,?,0,1)",
            [(seq, f"prune-tok-{seq}", effect, core_frontier) for seq in range(2, 1501)],
        )
        core_db.execute("UPDATE ops_pair_progress SET settled=1500 WHERE singleton=1")
    with closing(sqlite3.connect(pair.history)) as hist_db, hist_db:
        hist_frontier = hist_db.execute("SELECT frontier FROM history_meta WHERE singleton=1").fetchone()[0]
        hist_db.executemany(
            "INSERT INTO ops_pair_receipt(seq,token,core_frontier,history_frontier,history_changed,diagnostic) "
            "VALUES(?,?,?,?,0,NULL)",
            [(seq, f"prune-tok-{seq}", core_frontier, hist_frontier) for seq in range(2, 1501)],
        )
        hist_db.execute("UPDATE history_count_cut SET sequence=1500,frontier=?,dirty=0 WHERE singleton=1",
                        (hist_frontier,))
        hist_db.executemany(
            "INSERT OR IGNORE INTO ops_dirty_listen(seq,listen_id) VALUES(?,?)",
            [(1, A1), (100, A2), (476, A3), (477, A5), (1500, A1)],
        )
    assert pair.view(recording=R)["buckets"]["counted"] == 0
    with closing(sqlite3.connect(pair.history)) as hist_db:
        remaining = hist_db.execute("SELECT seq, listen_id FROM ops_dirty_listen ORDER BY seq, listen_id").fetchall()
    assert remaining == [(477, A5), (1500, A1)], remaining
    print("Settled ops_dirty_listen rows older than the 1024-sequence retention tail pruned cleanly")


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
        schema2(unpack_pair(make_pair, root / "schema2", 2))
        print("Genuine schema 2 original facts, receipts and witness bytes preserved")
        schema3(unpack_pair(make_pair, root / "schema3", 3))
        corpus(make_pair, native, archive, root, reference)
        transitions(make_pair, root / "transitions")
        listener_scope(make_pair, root / "listener-scope")
        out_of_order(make_pair, root / "out-of-order")
        singleton_transitions(make_pair, root / "singleton-transitions")
        singleton_cancel(make_pair, root / "singleton-cancel")
        history_edit_trust_invalidation(make_pair, root / "edit-trust")
        singleton_cost(make_pair, root / "singleton-cost")
        dirty_listen_pruning(make_pair, root / "dirty-prune")


if __name__ == "__main__":
    main()
