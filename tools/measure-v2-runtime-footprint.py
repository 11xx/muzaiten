#!/usr/bin/env python3
"""Measure V2 muzaiten-runtime memory footprint on an isolated synthetic Core library.

Run inside tools/test-session so no real profile, bus, or network is touched:
    tools/test-session build python3 -IB tools/measure-v2-runtime-footprint.py build
"""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import shutil
import socket
import sqlite3
import subprocess
import sys
import time


def require_test_session() -> None:
    if (
        os.getenv("HOME"),
        os.getenv("MUZAITEN_STATE_ROOT"),
        os.getenv("XDG_RUNTIME_DIR"),
    ) != ("/tmp/home", "/tmp/profile", "/tmp/run") or not os.getenv("DBUS_SESSION_BUS_ADDRESS"):
        sys.exit("Run inside tools/test-session with an isolated private profile and bus.")


def seed_synthetic_core(build_dir: Path, files: int) -> str:
    cli = str(build_dir / "muzaiten")
    rt = str(build_dir / "muzaiten-runtime")
    seeder = str(build_dir / "tests" / "test_local_catalogue_browse_scale")

    subprocess.run([rt, "--startup-probe"], check=True, stdout=subprocess.DEVNULL)
    insp = json.loads(
        subprocess.check_output(
            [cli, "--json", "legacy-bridge", "inspect", "--scratch", "/tmp/bridge-scratch"],
            text=True,
        )
    )
    ws = Path("/tmp/bridge-ws")
    ws.mkdir(mode=0o700, parents=True, exist_ok=True)
    os.chmod(ws, 0o700)
    prep = json.loads(
        subprocess.check_output(
            [cli, "--json", "legacy-bridge", "prepare", str(ws), "footprint-bench", insp["source_digest"]],
            text=True,
        )
    )
    conf = json.loads(
        subprocess.check_output(
            [
                cli,
                "--json",
                "legacy-bridge",
                "confirm",
                str(ws),
                "footprint-bench",
                insp["source_digest"],
                prep["preparation_digest"],
                "--prior",
                "legacy",
            ],
            text=True,
        )
    )
    if not conf.get("ok"):
        raise RuntimeError(f"legacy-bridge confirm failed: {conf}")
    gen = str(conf["generation"])
    core_db = Path(f"/tmp/profile/data/generations/{gen}/core.sqlite")

    seed_dir = Path("/tmp/seed-bench")
    shutil.rmtree(seed_dir, ignore_errors=True)
    seed_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
    env_seed = dict(
        os.environ,
        MUZAITEN_BROWSE_BENCH_DIR=str(seed_dir),
        MUZAITEN_BENCH_FILES=str(files),
        MUZAITEN_BENCH_SEED_ONLY="1",
    )
    subprocess.run(
        [seeder, "fullScaleBenchmarkIfRequested"],
        check=True,
        env=env_seed,
        stdout=subprocess.DEVNULL,
    )
    seed_gen = (seed_dir / "generation.txt").read_text().strip()
    seed_core = seed_dir / "data" / "generations" / seed_gen / "core.sqlite"

    dst = sqlite3.connect(str(core_db))
    dst.execute("PRAGMA foreign_keys=OFF")
    dst.execute("PRAGMA synchronous=OFF")
    dst.execute(f"ATTACH DATABASE '{seed_core}' AS src")
    for table in (
        "ops_file_root",
        "track_owner",
        "track",
        "evidence",
        "link_key",
        "link",
        "link_head",
        "alias",
        "ops_file_placement",
        "ops_file_capture",
        "ops_file_slot_assertion",
        "ops_binding_content",
        "ops_source_group",
    ):
        dst.execute(f"INSERT OR REPLACE INTO {table} SELECT * FROM src.{table}")
    for table in ("identity", "record", "entity"):
        dst.execute(f"INSERT INTO {table} SELECT * FROM src.{table} WHERE rid >= 1000")
    dst.execute("UPDATE ops_catalogue_revision SET revision = revision + 1")
    dst.commit()
    dst.execute("DETACH DATABASE src")
    dst.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    dst.close()
    shutil.rmtree(seed_dir, ignore_errors=True)
    return gen


def sample_proc(pid: int) -> dict:
    status: dict[str, int] = {}
    for line in Path(f"/proc/{pid}/status").read_text().splitlines():
        k, _, v = line.partition(":")
        if k in ("VmRSS", "VmHWM", "RssAnon", "RssFile", "RssShmem", "Threads"):
            status[k] = int(v.strip().split()[0])
    rollup: dict[str, int] = {}
    for line in Path(f"/proc/{pid}/smaps_rollup").read_text().splitlines():
        k, _, v = line.partition(":")
        if k in ("Rss", "Pss", "Private_Dirty", "Private_Clean", "Shared_Clean", "Anonymous", "AnonHugePages"):
            rollup[k] = int(v.strip().split()[0])
    buckets = {
        "mimalloc_kib": 0,
        "heap_kib": 0,
        "anon_other_kib": 0,
        "idx_mmap_kib": 0,
        "sqlite_mmap_kib": 0,
        "other_file_kib": 0,
    }
    cur_name = ""
    for line in Path(f"/proc/{pid}/smaps").read_text().splitlines():
        parts = line.split(None, 5)
        if parts and "-" in parts[0] and len(parts) >= 5:
            cur_name = parts[5].strip() if len(parts) > 5 else ""
        elif line.startswith("Rss:"):
            kb = int(line.split()[1])
            if "[anon:mimalloc" in cur_name:
                buckets["mimalloc_kib"] += kb
            elif cur_name == "[heap]":
                buckets["heap_kib"] += kb
            elif not cur_name or cur_name.startswith("["):
                buckets["anon_other_kib"] += kb
            elif cur_name.endswith(".idx"):
                buckets["idx_mmap_kib"] += kb
            elif ".sqlite" in cur_name:
                buckets["sqlite_mmap_kib"] += kb
            else:
                buckets["other_file_kib"] += kb
    return {
        "rss_kib": rollup.get("Rss", status.get("VmRSS", 0)),
        "pss_kib": rollup.get("Pss", 0),
        "hwm_kib": status.get("VmHWM", 0),
        "anon_kib": rollup.get("Anonymous", status.get("RssAnon", 0)),
        "anon_huge_kib": rollup.get("AnonHugePages", 0),
        "file_kib": status.get("RssFile", 0),
        "threads": status.get("Threads", 0),
        **buckets,
    }


def format_row(label: str, s: dict, latency_ms: float | None = None, note: str = "") -> str:
    extra = []
    if latency_ms is not None:
        extra.append(f"dt={latency_ms:.1f}ms")
    if note:
        extra.append(note)
    suffix = (" " + " ".join(extra)) if extra else ""
    return (
        f"{label:28s} | RSS={s['rss_kib']/1024:6.1f} PSS={s['pss_kib']/1024:6.1f} "
        f"HWM={s['hwm_kib']/1024:6.1f} | Anon={s['anon_kib']/1024:6.1f} "
        f"(mi={s['mimalloc_kib']/1024:5.1f} THP={s['anon_huge_kib']/1024:5.1f}) | "
        f"File={s['file_kib']/1024:5.1f} (idx={s['idx_mmap_kib']/1024:4.1f} "
        f"sql={s['sqlite_mmap_kib']/1024:4.1f}){suffix}"
    )


def run_benchmark(build_dir: Path, files: int, idle_trim_ms: int | None, idle_wait_s: float, as_json: bool) -> dict:
    cli = str(build_dir / "muzaiten")
    t_seed = time.perf_counter()
    gen = seed_synthetic_core(build_dir, files)
    seed_s = time.perf_counter() - t_seed

    rt_env = dict(os.environ, MUZAITEN_STORE_GENERATION="selected")
    if idle_trim_ms is not None:
        rt_env["MZT_RUNTIME_IDLE_TRIM_MS"] = str(idle_trim_ms)

    started = json.loads(subprocess.check_output([cli, "--json", "runtime", "start"], env=rt_env, text=True))
    if not started.get("ok"):
        raise RuntimeError(f"runtime start failed: {started}")
    pid = int(started["pid"])
    sock_path = str(started["runtime_socket"])
    phases: list[dict] = []

    try:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        sock.settimeout(60.0)
        sock.connect(sock_path)
        buf = b""

        def rpc(cmd: str, args: dict | None = None) -> tuple[dict, float]:
            nonlocal buf
            t0 = time.perf_counter()
            payload: dict = {"command": cmd}
            if args is not None:
                payload["args"] = args
            sock.sendall((json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8"))
            while True:
                while b"\n" not in buf:
                    chunk = sock.recv(65536)
                    if not chunk:
                        raise EOFError("Runtime IPC closed unexpectedly")
                    buf += chunk
                nl = buf.index(b"\n")
                line, buf = buf[:nl], buf[nl + 1 :]
                msg = json.loads(line.decode("utf-8"))
                if "ok" in msg:
                    return msg, (time.perf_counter() - t0) * 1000.0

        def record(label: str, latency_ms: float | None = None, note: str = "") -> None:
            snap = sample_proc(pid)
            phases.append({"phase": label, "latency_ms": latency_ms, "note": note, **snap})
            if not as_json:
                print(format_row(label, snap, latency_ms, note), flush=True)

        if not as_json:
            print(f"Seeded {files} synthetic Core tracks in {seed_s:.2f}s (gen={gen}, pid={pid})", flush=True)

        res, dt = rpc("hello")
        assert res["ok"], res
        time.sleep(0.2)
        record("1. boot_after_hello", dt)

        res, dt = rpc("library-artists", {"group_mode": "album_artist", "offset": 0, "limit": 50})
        assert res["ok"], res
        record("2. artists_cold", dt, f"total={res['total_count']}")

        res, dt = rpc("library-albums", {"group_mode": "album_artist", "offset": 0, "limit": 50})
        assert res["ok"], res
        record("3. albums_cold", dt, f"total={res['total_count']}")

        res, dt = rpc("library-tracks", {"group_mode": "album_artist", "offset": 0, "limit": 50})
        assert res["ok"], res
        record("4. tracks_cold", dt, f"total={res['total_count']}")

        idx_path = Path(f"/tmp/profile/cache/projections/catalogue-{gen}.idx")
        for _ in range(300):
            if idx_path.exists():
                break
            time.sleep(0.1)
        time.sleep(0.6)
        idx_mb = idx_path.stat().st_size / 1048576.0 if idx_path.exists() else 0.0
        record("5. after_idx_published", None, f"idx={idx_path.exists()} idx_mb={idx_mb:.1f}")

        res, dt = rpc("library-artists", {"group_mode": "track_artist", "offset": 0, "limit": 50})
        assert res["ok"], res
        record("6. track_artist_browse", dt, f"total={res['total_count']}")

        res, dt = rpc("search-query", {"query": "Artist 1", "limit": 50})
        assert res["ok"], res
        record("7. search_query", dt)

        res, dt = rpc("library-artists", {"group_mode": "album_artist", "offset": 0, "limit": 50})
        assert res["ok"], res
        record("8. warm_album_artist", dt, f"total={res['total_count']}")

        time.sleep(idle_wait_s)
        record("9. after_idle_trim")

        res, dt = rpc("library-artists", {"group_mode": "album_artist", "offset": 0, "limit": 50})
        assert res["ok"], res
        record("10. post_idle_browse", dt, f"total={res['total_count']}")

        res, dt = rpc("search-query", {"query": "Artist 1", "limit": 50})
        assert res["ok"], res
        record("11. post_idle_search", dt)

        sock.close()
    finally:
        subprocess.run([cli, "--json", "runtime", "stop"], env=rt_env, stdout=subprocess.DEVNULL)

    return {
        "files": files,
        "generation": gen,
        "idle_trim_ms": idle_trim_ms,
        "idle_wait_s": idle_wait_s,
        "phases": phases,
    }


def main() -> int:
    require_test_session()
    parser = argparse.ArgumentParser(description="Measure V2 muzaiten-runtime footprint on synthetic Core data.")
    parser.add_argument("build_dir", type=Path, help="Prepared CMake build directory containing muzaiten-runtime.")
    parser.add_argument("--files", type=int, default=15000, help="Synthetic track count (default: 15000).")
    parser.add_argument("--idle-trim-ms", type=int, default=500, help="Override MZT_RUNTIME_IDLE_TRIM_MS (default: 500).")
    parser.add_argument("--idle-wait-s", type=float, default=2.0, help="Idle settle wait seconds (default: 2.0).")
    parser.add_argument("--json", action="store_true", help="Print structured JSON output.")
    args = parser.parse_args()

    build_dir = args.build_dir.resolve()
    for required in ("muzaiten", "muzaiten-runtime", "tests/test_local_catalogue_browse_scale"):
        if not (build_dir / required).exists():
            sys.exit(f"Missing required build artifact: {build_dir / required}")

    report = run_benchmark(build_dir, args.files, args.idle_trim_ms, args.idle_wait_s, args.json)
    if args.json:
        print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
