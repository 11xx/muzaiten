"""Spoil one disk operation of an upgrade at a time. Every next start must find
exactly one complete library with the content that an undisturbed upgrade gives.

Usage: check_upgrade_faults.py CALLER FAULTS kill|error|full [PART/PARTS] [--every]

Consecutive writes before the switch end in the same state for the next run,
which starts again from an empty workspace. Without --every, a run of writes is
therefore represented by its first write and by every eighth one after it."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from upgrade_profile import RELEASES, call, content, originals, pairs, seed

CALLER, FAULTS = (Path(argument).resolve() for argument in sys.argv[1:3])
KIND = sys.argv[3]
PART, PARTS = (int(n) for n in (sys.argv[4] if len(sys.argv) > 4 else "1/1").split("/"))
EVERY = "--every" in sys.argv


def copied(source, root):
    shutil.rmtree(root, ignore_errors=True)
    shutil.copytree(source, root)
    return root


def points(log):
    chosen = []
    run = 0
    for number, letter in enumerate(log, 1):
        run = run + 1 if letter == "w" else 0
        if EVERY or letter != "w" or run % 8 == 1:
            chosen.append(number)
    if KIND == "full":
        # The disk stays full, so each write fails the step that it belongs to.
        chosen = [number for number in chosen if log[number - 1] == "w"][:: 1 if EVERY else 4]
    return chosen


def unchanged(root, before):
    now = originals(root)
    assert {name: now[name] for name in before} == before, "an original database changed"


def trial(number, source, root, before, reference):
    copied(source, root)
    outcome = call(CALLER, root, preload=FAULTS, UPGRADE_FAULT_ROOT=str(root), UPGRADE_FAULT_AT=str(number),
                   UPGRADE_FAULT_KIND=KIND)
    unchanged(root, before)
    selected = (root / "data/generations/selected.cbor").exists()
    if outcome is None:
        assert KIND == "kill"
        # A start after a crash asks for nothing.
        final = call(CALLER, root)
    else:
        if selected:
            assert outcome["status"] in ("upgraded", "already-on-core"), outcome
        else:
            assert outcome["status"] in ("failed", "refused"), outcome
            assert outcome["detail"], outcome
        final = call(CALLER, root, "--requested")
    assert final["status"] == ("already-on-core" if selected else "upgraded"), (outcome, final)
    unchanged(root, before)
    assert len(pairs(root)) == 1
    assert content(root) == reference, "the content differs"
    assert not (root / "data/legacy-upgrade/state.json").exists()
    leftovers = [path for path in (root / "data/legacy-upgrade/workspace").rglob("*.sqlite")
                 if path.name != ".legacy-lineage.sqlite"]
    assert not leftovers, leftovers
    shutil.rmtree(root)
    return outcome and outcome.get("reason")


def main():
    with tempfile.TemporaryDirectory(prefix="legacy-faults-") as directory:
        directory = Path(directory)
        source = directory / "source"
        # The media path is part of the content, so every trial shares it.
        # The oldest profile with all four stores but one: a missing store is created too.
        seed(source, RELEASES["2026.06.11"], "/synthetic-music")
        (source / "data/history.sqlite").unlink()
        before = originals(source)
        root = copied(source, directory / "reference")
        log = directory / "log"
        call(CALLER, root, preload=FAULTS, UPGRADE_FAULT_ROOT=str(root), UPGRADE_FAULT_LOG=str(log))
        reference = content(root)
        operations = log.read_text()
        chosen = points(operations)
        mine = chosen[PART - 1::PARTS]
        print(f"{len(operations)} operations, {len(chosen)} points, {len(mine)} in part {PART}/{PARTS}")

        def run(number):
            try:
                return number, trial(number, source, directory / f"trial-{number}", before, reference), None
            except Exception as error:  # Every point is reported, not only the first.
                return number, None, f"{type(error).__name__}: {error}"

        with ThreadPoolExecutor(int(os.environ.get("UPGRADE_FAULT_JOBS", 4))) as pool:
            results = list(pool.map(run, mine))
    reasons = {}
    for _, reason, error in results:
        if not error:
            reasons[reason] = reasons.get(reason, 0) + 1
    print("outcomes", json.dumps({str(key): value for key, value in reasons.items()}))
    broken = [(number, operations[number - 1], error) for number, _, error in results if error]
    for number, letter, error in broken[:20]:
        print(f"operation {number} ({letter}): {error[:1500]}")
    if KIND == "full" and "disk-full" not in reasons:
        broken.append("a full disk was never named")
    sys.exit(f"{len(broken)} of {len(mine)} points failed" if broken else 0)


main()
