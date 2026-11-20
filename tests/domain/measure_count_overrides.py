"""Measure paired count reads on a synthetic population with trusted overrides."""

from collections import Counter, defaultdict
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
from time import perf_counter

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_counts import ACTOR, B, BUCKETS, L, R, CountsPair, annotation, count_requests, identity, link, listen, row
from measure_counts import footprint, measure

BATCH = 1024
POPULATION = 16_384
RECORDINGS = 512
GROUPS_PER_KIND = 100


def exercise(pair, evidence):
    expected = defaultdict(Counter)
    global_buckets = Counter()
    pair.call("init")
    pair.call("trust", "grant", ACTOR, "grant")
    anchor = listen(1, recording=R)
    expected[R]["counted"] = 1
    generation_time = 0
    start = perf_counter()
    for offset in range(0, POPULATION, BATCH):
        begin = perf_counter()
        core = [row("recording", i) for i in range(1, RECORDINGS + 1)] if not offset else [row("recording")]
        history = [row("history", listener=L, kind="native"), anchor] if not offset else [anchor]
        for number in range(offset + 2, offset + BATCH + 2):
            i = number - 2
            eid = identity("listen", number)
            other = identity("recording", 2 + (i // 8) % (RECORDINGS - 1))
            kind = i % 8
            if kind == 0:
                history.append(listen(number, recording=R))
                expected[R]["counted"] += 1
            elif kind in (1, 2, 3):
                history += [listen(number, recording=B) if kind == 3 else listen(number),
                            link(number, eid, other, "listen-of", state="accepted", origin=ACTOR)]
                expected[other]["counted"] += 1
            elif kind == 4:
                history += [listen(number, recording=other),
                            annotation(2 * number, eid, kind="excluded/1", value={}, origin=ACTOR)]
                global_buckets["excluded"] += 1
            elif kind == 5:
                clear = annotation(2 * number + 1, eid, kind="excluded/1", state="cleared", origin=ACTOR)
                del clear["annotation"]["value"]
                history += [listen(number, recording=other),
                            annotation(2 * number, eid, kind="excluded/1", value={}, origin=ACTOR), clear]
                global_buckets["exclusion_conflict"] += 1
            elif kind == 6:
                history.append(listen(number, recording=other))
                expected[other]["counted"] += 1
            else:
                history += [listen(number, recording=other),
                            link(number, eid, other, "listen-of", state="rejected", origin=ACTOR)]
                global_buckets["unbound"] += 1
        generation_time += perf_counter() - begin
        pair.observe(f"batch-{offset}", core=core, history=history)
    print(f"independent listens {POPULATION + 1} recordings {RECORDINGS} lineages 1 "
          f"mixed-operations {POPULATION // BATCH} trust-operations 1 "
          f"generation-s {generation_time:.3f} ingress-plus-generation-s {perf_counter() - start:.3f}", flush=True)
    print(f"ordinary {POPULATION // 4 + 1} accepted-listen-of {3 * POPULATION // 8} "
          f"excluded {POPULATION // 8} exclusion-conflict {POPULATION // 8} "
          f"rejected-witness {POPULATION // 8}", flush=True)
    footprint(pair, "independent")
    fields = count_requests()
    narrow = dict(view="count", recording=R, **fields)
    whole = dict(view="recording-counts", **fields)

    def verify(label, universe):
        assert measure(pair, evidence, label + "-open") == []
        narrow_result, = measure(pair, evidence, label + "-fresh-narrow", narrow)
        assert narrow_result["universe"] == universe
        want = Counter({key: 0 for key in narrow_result["buckets"]})
        want.update(global_buckets)
        want.update(expected[R])
        want["bound_elsewhere"] = universe - sum(want.values())
        assert narrow_result["buckets"] == want, (label, narrow_result, want)
        assert measure(pair, evidence, label + "-warm-narrow", *([narrow] * 6)) == [narrow_result] * 6
        selected = narrow | {"trust": {"origins": [ACTOR]}}
        assert measure(pair, evidence, label + "-explicit-trust", selected) == [narrow_result]
        whole_result, = measure(pair, evidence, label + "-whole", whole)
        assert whole_result["universe"] == universe
        rows = {row["recording"]: {key: row[key] for key in BUCKETS} for row in whole_result["recordings"]}
        assert rows == {rec: {key: values[key] for key in BUCKETS} for rec, values in expected.items()}, label

    verify("independent", POPULATION + 1)
    history = [anchor]
    for index in range(2 * GROUPS_PER_KIND):
        first = POPULATION + 2 + 2 * index
        ambiguous = index < GROUPS_PER_KIND
        history += [listen(first, recording=R), listen(first + 1, recording=B if ambiguous else R),
                    link(first, identity("listen", first), identity("listen", first + 1),
                         "same-listen", state="accepted", origin=ACTOR)]
        if ambiguous:
            expected[R]["ambiguous_binding"] += 2
            expected[B]["ambiguous_binding"] += 2
        else:
            expected[R]["counted"] += 1
            expected[R]["merged"] += 1
    start = perf_counter()
    pair.observe("connected", history=history)
    print(f"added {GROUPS_PER_KIND} ambiguous and {GROUPS_PER_KIND} merged two-play components in 1 operation "
          f"ingress-s {perf_counter() - start:.3f}", flush=True)
    footprint(pair, "connected")
    verify("connected", POPULATION + 1 + 4 * GROUPS_PER_KIND)


def main():
    paired, single, core, evidence = (Path(arg).resolve() for arg in sys.argv[1:5])
    evidence.mkdir(mode=0o700, exist_ok=True)
    with TemporaryDirectory(prefix="fixture-", dir=evidence) as scratch:
        pair = CountsPair(single, core, Path(scratch) / "pair")
        pair.paired = paired
        exercise(pair, evidence)


if __name__ == "__main__":
    main()
