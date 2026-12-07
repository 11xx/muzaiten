#!/usr/bin/env python3
"""Drive I17 honest scale witness across 1K, 100K, and 1M track fixtures.

Cached fixtures live under ${XDG_CACHE_HOME:-$HOME/.cache}/muzaiten-p4-scale-fixtures
(never /tmp and outside the ordinary muzaiten profile cache directory). Each measured
run spawns a fresh child process under a private dbus-run-session and isolated
MUZAITEN_STATE_ROOT, reporting cold (page-cache evicted via POSIX_FADV_DONTNEED)
and warm runs separately.
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import statistics
import subprocess
import sys
import time

SCALE_MAP = {
    "1k": 1_000,
    "100k": 100_000,
    "1m": 1_000_000,
}

FIXTURE_SCHEMA_TAG = "v31"


def default_cache_dir() -> Path:
    xdg = os.environ.get("XDG_CACHE_HOME")
    base = Path(xdg) if xdg else (Path.home() / ".cache")
    return base / "muzaiten-p4-scale-fixtures"


def evict_page_cache(directory: Path) -> int:
    """Evict regular files under directory from the Linux page cache (no root needed)."""
    evicted = 0
    if not hasattr(os, "posix_fadvise") or not hasattr(os, "POSIX_FADV_DONTNEED"):
        return evicted
    for path in directory.rglob("*"):
        if not path.is_file() or path.is_symlink():
            continue
        try:
            fd = os.open(path, os.O_RDONLY)
            try:
                os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
                evicted += 1
            finally:
                os.close(fd)
        except OSError:
            pass
    return evicted


def dir_size_bytes(directory: Path) -> int:
    total = 0
    for path in directory.rglob("*"):
        if path.is_file() and not path.is_symlink():
            try:
                total += path.stat().st_size
            except OSError:
                pass
    return total


def clone_fixture(src: Path, dst: Path) -> None:
    if dst.exists():
        shutil.rmtree(dst)
    subprocess.run(
        ["cp", "-a", "--reflink=auto", str(src), str(dst)],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE,
        text=True,
    )


def run_witness_process(
    binary: Path,
    fixture_dir: Path,
    *,
    env_extra: dict[str, str],
    timeout_s: int,
) -> tuple[str, str]:
    env = dict(os.environ)
    env.update(
        {
            "QT_QPA_PLATFORM": "offscreen",
            "QT_QPA_PLATFORMTHEME": "",
            "MUZAITEN_STATE_ROOT": str(fixture_dir),
            "MUZAITEN_P4_SCALE_FIXTURE_ROOT": str(fixture_dir),
            "MUZAITEN_P4_SCALE_ONLY_BENCH": "1",
        }
    )
    env.update(env_extra)
    cmd = [
        "dbus-run-session",
        "--",
        str(binary),
        "honestScaleWitnessStartupReadsAndResources",
    ]
    proc = subprocess.run(
        cmd,
        env=env,
        capture_output=True,
        text=True,
        timeout=timeout_s,
    )
    if proc.returncode != 0:
        raise RuntimeError(
            f"test_p4_scale_witness failed (exit {proc.returncode})\n"
            f"--- stdout ---\n{proc.stdout}\n"
            f"--- stderr ---\n{proc.stderr}"
        )
    return proc.stdout, proc.stderr


def parse_scale_json(stdout: str) -> dict:
    for line in stdout.splitlines():
        if line.startswith("P4_SCALE_JSON:"):
            return json.loads(line[len("P4_SCALE_JSON:") :])
    raise RuntimeError(f"Missing P4_SCALE_JSON output line:\n{stdout}")


def ensure_fixture(
    binary: Path,
    cache_dir: Path,
    scale_label: str,
    tracks: int,
    *,
    rebuild: bool,
) -> tuple[Path, float | None, int]:
    fixture_dir = cache_dir / f"{FIXTURE_SCHEMA_TAG}-{scale_label}"
    meta_file = fixture_dir / "fixture_meta.json"
    seed_seconds: float | None = None
    if rebuild and fixture_dir.exists():
        shutil.rmtree(fixture_dir)
    if not meta_file.exists():
        if fixture_dir.exists():
            shutil.rmtree(fixture_dir)
        fixture_dir.mkdir(parents=True, exist_ok=True)
        print(f"[seed] generating {scale_label} ({tracks:,} tracks) in {fixture_dir}...", flush=True)
        t0 = time.monotonic()
        timeout_s = 60 if tracks <= 10_000 else (180 if tracks <= 100_000 else 600)
        run_witness_process(
            binary,
            fixture_dir,
            env_extra={
                "MUZAITEN_P4_SCALE_SEED_ONLY": "1",
                "MUZAITEN_P4_SCALE_TRACKS": str(tracks),
            },
            timeout_s=timeout_s,
        )
        seed_seconds = time.monotonic() - t0
        print(
            f"[seed] {scale_label} ready in {seed_seconds:.2f}s "
            f"({dir_size_bytes(fixture_dir) / (1024 * 1024):.1f} MiB)",
            flush=True,
        )
    return fixture_dir, seed_seconds, dir_size_bytes(fixture_dir)


def summarize_warm(samples: list[dict]) -> dict:
    median_sample = sorted(samples, key=lambda s: s["all_stores_ready_ms"])[len(samples) // 2]
    out = dict(median_sample)
    out["samples_count"] = len(samples)
    out["all_stores_ready_ms_median"] = statistics.median(s["all_stores_ready_ms"] for s in samples)
    out["all_stores_ready_ms_min"] = min(s["all_stores_ready_ms"] for s in samples)
    out["all_stores_ready_ms_max"] = max(s["all_stores_ready_ms"] for s in samples)
    out["cmd_1_ms_median"] = statistics.median(s["cmd_1_ms"] for s in samples)
    out["cmd_settled_ms_median"] = statistics.median(s["cmd_settled_ms"] for s in samples)
    out["targeted_reads_ms_median"] = statistics.median(s["targeted_reads_ms"] for s in samples)
    return out


def format_mib(num_bytes: int) -> str:
    return f"{num_bytes / (1024 * 1024):.2f} MiB"


def print_row(scale_label: str, mode: str, data: dict) -> None:
    ssql = data["startup_sql"]
    rsql = data["targeted_reads_sql"]
    hsql = data["has_unbackfilled_sql"]
    res = data["resources"]
    ready_ms = data.get("all_stores_ready_ms_median", data["all_stores_ready_ms"])
    cmd1_ms = data.get("cmd_1_ms_median", data["cmd_1_ms"])
    settled_ms = data.get("cmd_settled_ms_median", data["cmd_settled_ms"])
    print(
        f"  [{scale_label:4s} {mode:4s}] "
        f"all_stores_ready={ready_ms:6.2f} ms | "
        f"cmd_1={cmd1_ms:5.2f} ms | "
        f"cmd_settled={settled_ms:5.2f} ms | "
        f"refresh_cnt={data['startup_refresh_core_snapshots_count']} | "
        f"startup_sql(q={ssql['query_count']}, nonallow_fullscan={ssql['non_allowlisted_fullscan_steps']}, "
        f"vm={ssql['total_vm_steps']}, sort={ssql['total_sort_steps']}, rows={ssql['total_rows_emitted']}, "
        f"bytes={ssql['total_decoded_column_bytes']}) | "
        f"summary_probe(fullscan={hsql['total_fullscan_steps']}, vm={hsql['total_vm_steps']}) | "
        f"reads_sql(q={rsql['query_count']}, nonallow_fullscan={rsql['non_allowlisted_fullscan_steps']}, "
        f"vm={rsql['total_vm_steps']}, rows={rsql['total_rows_emitted']}, bytes={rsql['total_decoded_column_bytes']}) | "
        f"PSS={format_mib(res['pss_bytes'])} USS={format_mib(res['uss_bytes'])} "
        f"flt(min={res['minor_page_faults_delta']},maj={res['major_page_faults_delta']}) "
        f"unlinked={res['unlinked_inode_bytes']} B",
        flush=True,
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", type=Path, default=Path("build"), help="CMake build directory")
    parser.add_argument(
        "--scales",
        default="1k,100k",
        help="Comma-separated scales from {1k,100k,1m} (default: 1k,100k)",
    )
    parser.add_argument(
        "--cache-dir",
        type=Path,
        default=default_cache_dir(),
        help="Fixture cache directory (never /tmp)",
    )
    parser.add_argument("--warm-samples", type=int, default=3, help="Number of warm child runs per scale")
    parser.add_argument("--rebuild-fixtures", action="store_true", help="Force re-seeding cached fixtures")
    parser.add_argument("--json-out", type=Path, default=None, help="Optional path to write full JSON report")
    args = parser.parse_args()

    binary = (args.build.resolve() / "tests" / "p4" / "test_p4_scale_witness").resolve()
    if not binary.exists():
        sys.exit(f"test_p4_scale_witness not found at {binary}; build it first.")

    cache_dir = args.cache_dir.resolve()
    if str(cache_dir).startswith("/tmp/"):
        sys.exit(f"Refusing to place scale fixtures under /tmp: {cache_dir}")
    cache_dir.mkdir(parents=True, exist_ok=True)

    scales = [s.strip().lower() for s in args.scales.split(",") if s.strip()]
    for s in scales:
        if s not in SCALE_MAP:
            sys.exit(f"Unknown scale '{s}'; expected one of {sorted(SCALE_MAP)}")

    full_report: dict[str, dict] = {}
    for scale_label in scales:
        tracks = SCALE_MAP[scale_label]
        fixture_dir, seed_s, size_bytes = ensure_fixture(
            binary, cache_dir, scale_label, tracks, rebuild=args.rebuild_fixtures
        )

        work_dir = cache_dir / f".work-{os.getpid()}-{scale_label}"
        try:
            clone_fixture(fixture_dir, work_dir)
            run_timeout = 60 if tracks <= 100_000 else 180
            # Re-stamp the mapped source-index projection for work_dir's cloned inode/path
            # before cold page-cache eviction so the fixture represents a healthy store
            # with valid projections (not a projection cache miss from cloning).
            run_witness_process(
                binary,
                work_dir,
                env_extra={"MUZAITEN_P4_SCALE_WARM_PROJECTION": "1"},
                timeout_s=run_timeout,
            )
            evicted = evict_page_cache(work_dir)

            cold_out, _ = run_witness_process(
                binary,
                work_dir,
                env_extra={"MUZAITEN_P4_SCALE_CACHE_STATE": "cold"},
                timeout_s=run_timeout,
            )
            cold_data = parse_scale_json(cold_out)
            cold_data["evicted_files"] = evicted
            print_row(scale_label, "cold", cold_data)

            warm_samples = []
            for _ in range(max(1, args.warm_samples)):
                warm_out, _ = run_witness_process(
                    binary,
                    work_dir,
                    env_extra={"MUZAITEN_P4_SCALE_CACHE_STATE": "warm"},
                    timeout_s=run_timeout,
                )
                warm_samples.append(parse_scale_json(warm_out))
            warm_summary = summarize_warm(warm_samples)
            print_row(scale_label, "warm", warm_summary)

            full_report[scale_label] = {
                "tracks": tracks,
                "fixture_bytes": size_bytes,
                "seed_seconds": seed_s,
                "cold": cold_data,
                "warm": warm_summary,
                "warm_samples": warm_samples,
            }
        finally:
            if work_dir.exists():
                shutil.rmtree(work_dir, ignore_errors=True)

    if args.json_out:
        args.json_out.parent.mkdir(parents=True, exist_ok=True)
        args.json_out.write_text(json.dumps(full_report, indent=2) + "\n")

    print("\nScale witness summary JSON:", flush=True)
    print(json.dumps(full_report, indent=2), flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
