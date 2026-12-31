"""Consolidated end-to-end witness for writable legacy migration, delivery, playback, and WAL startup."""

import os
from pathlib import Path
import subprocess
import sys
import unittest

BRIDGE_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(BRIDGE_DIR))


def run_unittest_cases(script: Path, args: list[str], cases: list[str]) -> None:
    try:
        scale = max(1, int(os.environ.get("MUZAITEN_TEST_TIMEOUT_SCALE", "1")))
    except ValueError:
        scale = 1
    cmd = [sys.executable, "-IB", str(script), *args, *cases]
    result = subprocess.run(cmd, text=True, timeout=90 * scale)
    if result.returncode != 0:
        raise SystemExit(f"{script.name} failed ({result.returncode}) for {cases}")


def main() -> None:
    os.umask(0o077)
    if len(sys.argv) < 6:
        raise SystemExit(
            "usage: check_migration_e2e.py <cli> <runtime> <contract> <delivery_authority> <migrated_playback_caller>"
        )
    cli, runtime, contract, delivery_authority, playback_caller = sys.argv[1:6]

    # 1. Writable legacy preparation, reopened Core/History pair, stable retry, and cutover roundtrip.
    run_unittest_cases(
        BRIDGE_DIR / "check_prepare.py",
        [cli, runtime, contract],
        ["PrepareLegacy.test_reopened_pair_and_stable_retry"],
    )

    # 1b. Cutover crash recovery and malformed rollback/selector refusal across both libraries.
    run_unittest_cases(
        BRIDGE_DIR / "check_cutover.py",
        [cli, runtime, contract],
        [
            "LegacyCutover.test_interrupted_adoption_recovery_and_selector_refusal",
            "LegacyCutover.test_malformed_rollback_and_selector_refuse_both_libraries",
        ],
    )

    # 2. Confirmed cutover ordinary desktop adoption, delivery continuity, rollback/resume, and portable redaction.
    run_unittest_cases(
        BRIDGE_DIR / "check_delivery.py",
        [cli, runtime, contract, delivery_authority],
        [
            "LegacyDelivery.test_ordinary_desktop_follows_confirmed_library",
            "LegacyDelivery.test_restart_rollback_and_portable_refusal",
        ],
    )

    # 3. Migrated playback witness enforcement (automatic witness, playback, rollback/resume privacy gate, substituted inode refusal).
    sys.argv = [str(BRIDGE_DIR / "check_migrated_playback.py"), cli, runtime, contract, playback_caller]
    import check_migrated_playback as migrated_playback
    from check_cutover import LegacyCutover, prep

    caller = Path(playback_caller).resolve()

    def exercise(case, phase, *, expect_unified=True):
        env = dict(
            case.selected(),
            MUZAITEN_BRIDGE_PLAYBACK_FIXTURE=str(case.root),
            MUZAITEN_BRIDGE_PLAYBACK_PHASE=phase,
            MUZAITEN_BRIDGE_EXPECT_UNIFIED="1" if expect_unified else "0",
        )
        case.run_cli(caller, env=env)

    with LegacyCutover().fixture() as case:
        migrated_playback.use_real_media(case)
        prepared = case.prepare("migrated-playback-e2e")
        selected = case.cutover("confirm")
        assert selected["selected"] == prepared["generation"], selected
        generation = case.data / "generations" / prepared["generation"]
        witness = generation / "bridge-runtime/state/.legacy-playback.sqlite"
        assert witness.is_file() and (witness.stat().st_mode & 0o777) == 0o600
        migrated_playback.without_placements(case, prepared)
        witness.rename(case.workspace / "initial-playback-proof.sqlite")
        migrated_playback.scan_separately(case, prepared, exercise)
        exercise(case, "blocked")
        assert case.cutover("confirm")["replayed"]
        exercise(case, "play")
        assert case.cutover("rollback")["selected"] == "legacy"
        witness.chmod(0o644)
        refused_resume = case.cutover("resume", 2)
        assert "Playback witness database must be private" in refused_resume["issues"][0]["error"], refused_resume
        witness.chmod(0o600)
        assert case.cutover("resume")["selected"] == prepared["generation"]
        exercise(case, "play")

    with LegacyCutover().fixture() as case:
        path, stamp = migrated_playback.use_real_media(case)
        prepared = case.prepare("substituted-inode-e2e")
        case.cutover("confirm")
        migrated_playback.without_placements(case, prepared)
        migrated_playback.replace_media(path, stamp)
        migrated_playback.scan_separately(case, prepared, exercise)
        exercise(case, "blocked")

    # 4. History WAL startup recovery and future-version refusal on adopted generation.
    run_unittest_cases(
        BRIDGE_DIR / "check_history_startup.py",
        [cli, runtime, contract],
        [
            "HistoryStartup.test_committed_wal_repairs_pair",
            "HistoryStartup.test_wal_only_future_version",
        ],
    )


if __name__ == "__main__":
    main()
