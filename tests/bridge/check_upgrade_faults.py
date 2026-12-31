"""Spoil one disk operation of an upgrade at a time. Every next start must find
exactly one complete library with the content that an undisturbed upgrade gives.
A library that was used after the switch stays whole whatever became of the
pointer that selects it.

Usage: check_upgrade_faults.py CALLER FAULTS kill|error|full|freed [PART/PARTS] [--every]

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
from upgrade_profile import RELEASES, call, connect, content, fingerprint, originals, pairs, seed

CALLER, FAULTS = (Path(argument).resolve() for argument in sys.argv[1:3])
KIND = sys.argv[3]
PART, PARTS = (int(n) for n in (sys.argv[4] if len(sys.argv) > 4 else "1/1").split("/"))
EVERY = "--every" in sys.argv
NO_SPACE = KIND in ("full", "freed")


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
    if NO_SPACE:
        # The disk stays full, so each write fails the step that it belongs to.
        chosen = [number for number in chosen if log[number - 1] == "w"][:: 1 if EVERY else 4]
    return chosen


def unchanged(root, before):
    now = originals(root)
    assert {name: now[name] for name in before} == before, "an original database changed"


def used_pair_survives(root, states, reason):
    """Uses the new library, spoils its pointer and starts the upgrade again."""
    (pair,) = pairs(root)
    generations = root / "data/generations"
    with connect(pair / "bridge-runtime/data/library.sqlite") as db, db:
        assert db.execute("UPDATE app_settings SET value='mine' WHERE key='library.view'").rowcount == 1
    pointer = generations / "selected.cbor"
    for state in states:
        pointer.unlink(missing_ok=True)
        # The harder case: no receipt tells that the switch was settled.
        (generations / ".legacy-settled.json").unlink(missing_ok=True)
        if state == "damaged":
            pointer.write_bytes(b"truncated")
        elif state == "dangling":
            pointer.symlink_to(root / "nowhere")
        before = fingerprint(generations)
        for options in ((), ("--requested",)):
            outcome = call(CALLER, root, *options)
            expected = "unproven-switch" if state == "missing" else "damaged-selection"
            assert (outcome["status"], outcome["reason"]) == ("refused", expected), (reason, state, outcome)
            assert fingerprint(generations) == before, (reason, state, "the used library changed")


STATES = ("missing", "damaged", "dangling")


def trial(number, source, root, before, reference):
    copied(source, root)
    outcome = call(CALLER, root, preload=FAULTS, UPGRADE_FAULT_ROOT=str(root), UPGRADE_FAULT_AT=str(number),
                   UPGRADE_FAULT_KIND=KIND)
    unchanged(root, before)
    selected = (root / "data/generations/selected.cbor").exists()
    record = root / "data/legacy-upgrade/state.json"
    # An end just after the switch leaves the upgrade's record of it behind.
    remembered = record.read_bytes() if selected and record.exists() else None
    if outcome is None:
        assert KIND == "kill"
        # A start after a crash asks for nothing.
        final = call(CALLER, root)
    else:
        if selected:
            assert outcome["status"] in ("upgraded", "already-on-core"), outcome
        else:
            # Missing space is no failure to remember, so nobody has to ask again.
            assert outcome["status"] in (("refused",) if NO_SPACE else ("failed", "refused")), outcome
            assert outcome["detail"], outcome
        final = call(CALLER, root, *(() if NO_SPACE else ("--requested",)))
    assert final["status"] == ("already-on-core" if selected else "upgraded"), (outcome, final)
    unchanged(root, before)
    assert len(pairs(root)) == 1
    assert content(root) == reference, "the content differs"
    assert not record.exists()
    assert "left_alone" not in final, final
    leftovers = [path for path in (root / "data/legacy-upgrade/workspace").rglob("*.sqlite")
                 if path.name != ".legacy-lineage.sqlite"]
    assert not leftovers, leftovers
    if remembered:
        record.write_bytes(remembered)
    used_pair_survives(root, STATES if selected else (STATES[number % 3],), outcome and outcome.get("reason"))
    unchanged(root, before)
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
    if NO_SPACE and "disk-full" not in reasons:
        broken.append("a full disk was never named")
    sys.exit(f"{len(broken)} of {len(mine)} points failed" if broken else 0)


main()
