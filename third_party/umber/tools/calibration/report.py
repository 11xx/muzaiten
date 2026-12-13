"""Check frame populations and emit a timing calibration receipt. All durations are ns."""
import argparse
import csv
import json
import math
import statistics
from collections import defaultdict
from pathlib import Path


CASES = {"same": 0, "delay": 0, "diagnostics": 32, "autopsy": 15}
TIMES = ("build_ns", "injected_ns", "draw_ns", "finish_ns", "gpu_ns", "work_ns")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def summary(values):
    samples = sorted(values)
    n = len(samples)
    require(n > 0 and samples[0] >= 0, "invalid timing sample")
    return {"n": n, "median": statistics.median(samples), "p95": samples[math.ceil(.95*n)-1],
            "p99": samples[math.ceil(.99*n)-1], "max": samples[-1]}


def distribution(values):
    # An observed common divisor can be coarser than the hardware timestamp period.
    return dict(summary(values), observed_divisor_ns=math.gcd(*values))


def compute_samples(rows, skip):
    """Keep dispatch zero separate from the rest of each equally sized batch."""
    groups = defaultdict(dict)
    for row in rows:
        case, block, index, ns = (int(row[key]) for key in ("count", "block", "index", "gpu_ns"))
        require(min(case, block, index, ns) >= 0, "negative compute field")
        group = groups[case, block]
        require(index not in group, "duplicate dispatch")
        group[index] = ns
    width = max((len(g) for g in groups.values()), default=0)
    require(width > 1 and skip >= 0, "no comparable dispatches")
    populations = {"first": [], "following": []}
    by_case = defaultdict(lambda: {"first": [], "following": []})
    block_ids = defaultdict(set)
    for (case, block), group in groups.items():
        require(set(group) == set(range(width)), "incomplete compute block")
        block_ids[case].add(block)
        if block < skip:
            continue
        for i, ns in group.items():
            key = "first" if i == 0 else "following"
            populations[key].append(ns)
            by_case[case][key].append(ns)
    expected = set(range(max(max(ids) for ids in block_ids.values())+1))
    require(all(ids == expected for ids in block_ids.values()), "missing compute block")
    return {"excluded_blocks_per_case": skip, "dispatches_per_block": width,
            "pooled": {k: distribution(v) for k, v in populations.items()},
            "cases": {case: {k: distribution(v) for k, v in group.items()} for case, group in by_case.items()}}


def frames(rows):
    grouped = defaultdict(list)
    previous_end = 0
    first = None
    glyphs = None
    for pos, row in enumerate(rows):
        name, arm, phase = (row[k] for k in ("case", "arm", "phase"))
        values = {k: int(v) for k, v in row.items() if k not in ("case", "arm", "phase")}
        require(min(values.values()) >= 0, "negative counter")
        r, order, index = (values[k] for k in ("round", "order", "index"))
        require(name in CASES and arm in ("A", "B") and r < 4, "unknown population")
        block, sample = divmod(pos, 57)
        sequence = list(CASES)[::-1] if r & 1 else list(CASES)
        require((r, name, order, index) == (block // 8, sequence[(block // 2) % 4], block % 2, sample),
                "wrong physical sample order")
        require(order == (int(arm == "B") ^ ((r + list(CASES).index(name)) & 1)), "wrong arm order")
        group = grouped[name, r, arm]
        require(index == len(group) and index < 57, "missing or duplicate sample")
        require(phase == ("first" if index == 0 else "warmup" if index <= 8 else "steady"), "invalid phase")
        expected = CASES[name] if arm == "B" else 0
        require(values["flags"] == expected, "recording modes crossed")
        require(values["gpu_ns"] > 0 and values["glyphs"] > 0, "missing GPU or glyph evidence")
        glyphs = glyphs or values["glyphs"]
        require(glyphs == values["glyphs"], "different scenes")
        values["work_ns"] = sum(values[k] for k in TIMES[:4])
        require(values["start_ns"] >= previous_end, "overlapping frame clocks")
        previous_end = values["start_ns"] + values["work_ns"]
        if first is None:
            first = values.copy()
        if name == "delay" and arm == "B":
            require(values["injected_ns"] >= 200000, "missing controlled delay")
        if phase == "steady":
            require(values["plan_reuse"] == int(expected == 0), "unexpected plan replay behavior")
            if not expected:
                require(values["placements"] == 0, "replay placed text")
        group.append(values)
    cases = {}
    for name in CASES:
        arms = {}
        for arm in ("A", "B"):
            blocks = [grouped[name, i, arm] for i in range(4)]
            require(all(len(b) == 57 for b in blocks), "incomplete paired arm")
            steady = [s for b in blocks for s in b[9:]]
            arms[arm] = {
                "first_in_block_ns": [b[0]["work_ns"] for b in blocks],
                "warmup_samples": 8 * len(blocks),
                "steady": {k: summary([s[k] for s in steady]) for k in TIMES},
                "gpu_observed_divisor_ns": math.gcd(*(s["gpu_ns"] for s in steady)),
                "placements_per_frame": statistics.mean(s["placements"] for s in steady),
                "whole_plan_hits": sum(s["plan_reuse"] for s in steady),
            }
        diffs = {}
        for key in TIMES:
            d = [statistics.median(s[key] for s in grouped[name, i, "B"][9:]) -
                 statistics.median(s[key] for s in grouped[name, i, "A"][9:]) for i in range(4)]
            diffs[key] = {"blocks": d, "median": statistics.median(d)}
        cases[name] = {"arms": arms, "paired_delta_ns": diffs}
    noise = max(abs(x) for x in cases["same"]["paired_delta_ns"]["work_ns"]["blocks"])
    delay = cases["delay"]["paired_delta_ns"]
    signal = delay["work_ns"]["median"]
    injected = delay["injected_ns"]["median"]
    # A coarse sanity check on the clock boundary, not a budget pass.
    resolved = signal > noise and abs(signal - injected) <= max(noise, injected*.25)
    return {"first_draw": first, "cases": cases, "max_abs_identical_work_delta_ns": noise,
            "host_delay_resolved": resolved, "instrumented_plans_bypassed": True}


def cli_reports(device, run, compare):
    require(run["format"] == "umber-autopsy/2" and compare["format"] == "umber-autopsy-compare/2",
            "incorrect Autopsy format")
    require(run["profile"] == "vk13/full", "wrong run profile")
    identity = device.partition(" frames_in_flight=")[0]
    require(identity.startswith("device=") and " driver=" in identity, "missing device metadata")
    runs = compare["runs"]
    require([r["profile"] for r in runs] == ["vk13/full", "vk11/full"] and len(compare["diffs"]) == 1,
            "wrong comparison")
    diff = compare["diffs"][0]
    require(diff["base_profile"] == runs[0]["profile"] and diff["candidate_profile"] == runs[1]["profile"],
            "comparison direction mismatch")
    for r in [run, *runs]:
        require(r["backend"].partition(" frames_in_flight=")[0] == identity, "inconsistent device or driver")
        require((r["width"], r["height"], r["frame_count"], r["rounds"], r["warmup"], r["seed"]) ==
                (960, 540, 1, 4, 2, 7), "Autopsy input mismatch")
        require(r["gpu_available"] and r["gpu_samples"] == 4, "insufficient GPU observations")
        for field in ("full", "floor"):
            for clock in ("cpu", "gpu"):
                stats = r[field][clock]
                values = [stats[key] for key in ("min_ns", "p50_ns", "p95_ns", "p99_ns", "max_ns")]
                require(all(math.isfinite(x) and x >= 0 for x in values) and values == sorted(values),
                        "invalid Autopsy distribution")
    return {"profiles": [r["profile"] for r in runs], "interleaved_rounds": 4,
            "clocks_available": [r["clock"]["available"] for r in [run, *runs]]}


def read_tsv(path, fn, *args):
    with path.open(encoding="utf-8", newline="") as f:
        return fn(csv.DictReader(f, delimiter="\t"), *args)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--compute", type=Path)
    parser.add_argument("--skip-blocks", type=int, default=0)
    args = parser.parse_args()
    path = args.directory
    report = read_tsv(path / "frames.tsv", frames)
    report["device"] = (path / "device.txt").read_text().strip()
    report["autopsy"] = cli_reports(report["device"], *(json.loads((path / filename).read_text())
                                      for filename in ("autopsy.json", "compare.json")))
    if args.compute:
        report["compute"] = read_tsv(args.compute, compute_samples, args.skip_blocks)
    print(json.dumps(report, indent=2, allow_nan=False))
    if not report["host_delay_resolved"]:
        raise SystemExit("Host delay was not distinguishable from timing noise")


if __name__ == "__main__":
    main()
