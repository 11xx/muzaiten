#!/usr/bin/env python3
"""Measure library scans of a synthetic library with one or more builds.

Each build scans the same files into a fresh private profile. The library is
put back as it was after each build. See docs/internals/verification.md.

    run.py --library DIR --helper build/tests/bench_scan --work DIR \\
        --build before=/path/to/muzaiten-runtime --build after=/path/to/muzaiten-runtime
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import socket
import statistics
import subprocess
import time

import library as synthetic

SEARCHES = 40


class Client:
    """Line-delimited JSON requests on the runtime's socket."""

    def __init__(self, path: Path, timeout: float) -> None:
        self.socket = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.socket.settimeout(timeout)
        self.socket.connect(str(path))
        self.reader = self.socket.makefile("rb")

    def close(self) -> None:
        self.reader.close()
        self.socket.close()

    def ask(self, command: str, **fields) -> tuple[dict, float]:
        start = time.perf_counter()
        self.socket.sendall(json.dumps({"command": command, "args": fields}).encode() + b"\n")
        while line := self.reader.readline():
            reply = json.loads(line)
            # Events share the connection with replies.
            if "ok" in reply:
                if not reply["ok"]:
                    raise SystemExit(f"{command} failed: {line[:400]!r}")
                return reply, (time.perf_counter() - start) * 1000
        raise SystemExit(f"The player closed the connection during {command}")


class Runtime:
    def __init__(self, binary: Path, root: Path, generation: str) -> None:
        self.binary, self.root, self.generation = binary, root, generation
        for name in ("home", "run"):
            (root / name).mkdir(mode=0o700, exist_ok=True)
        state = str(root / "profile/state").encode()
        self.endpoint = root / "run" / f"muzaiten-{hashlib.sha1(state).hexdigest()[:8]}.sock"

    def start(self) -> float:
        env = {k: v for k, v in os.environ.items() if not k.startswith(("MUZAITEN_", "XDG_", "LASTFM_"))}
        env.update({f"XDG_{kind}_HOME": str(self.root / f"xdg-{kind.lower()}")
                    for kind in ("DATA", "STATE", "CACHE", "CONFIG")})
        env.update(HOME=str(self.root / "home"), XDG_RUNTIME_DIR=str(self.root / "run"),
                   MUZAITEN_STATE_ROOT=str(self.root / "profile"), MUZAITEN_STORE_GENERATION=self.generation,
                   MUZAITEN_DEMO_SILENT_AUDIO="1", MUZAITEN_AUDIO_SINK="fakesink",
                   MUZAITEN_TEST_DISABLE_LASTFM_CREDENTIALS="1", GIO_USE_VFS="local")
        begin = time.perf_counter()
        self.log = (self.root / "runtime.log").open("ab")
        self.process = subprocess.Popen(
            ["dbus-run-session", "--", str(self.binary), "--state-root", str(self.root / "profile")],
            env=env, stdin=subprocess.DEVNULL, stdout=self.log, stderr=self.log)
        deadline = time.monotonic() + 300
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise SystemExit(f"The player stopped while starting. See {self.log.name}")
            with contextlib.suppress(OSError):
                self.client = Client(self.endpoint, 900)
                if self.client.ask("runtime-info")[0].get("startup_complete"):
                    return (time.perf_counter() - begin) * 1000
                self.client.close()
            time.sleep(0.02)
        raise SystemExit("The player did not become ready in 300 seconds")

    def stop(self) -> None:
        if self.process.poll() is None:
            with contextlib.suppress(OSError, SystemExit):
                self.client.ask("runtime-shutdown", wait=True)
            try:
                self.process.wait(120)
            except subprocess.TimeoutExpired:
                self.process.terminate()
                self.process.wait(30)
        self.client.close()
        self.log.close()


def forget_cached_reads(music: Path) -> None:
    """Ask the kernel to drop its cached copy of every file in the library."""
    os.sync()
    for folder, _, names in os.walk(music):
        for name in names:
            with contextlib.suppress(OSError):
                fd = os.open(os.path.join(folder, name), os.O_RDONLY)
                os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
                os.close(fd)


def percentile(values: list[float], share: float) -> float:
    ordered = sorted(values)
    return round(ordered[min(len(ordered) - 1, int(len(ordered) * share))], 2)


def spread(values: list[float]) -> dict:
    return {"median": round(statistics.median(values), 2), "p95": percentile(values, 0.95),
            "max": round(max(values), 2), "count": len(values)}


def scan(runtime: Runtime, first: bool) -> dict:
    """Scan to the end, including metadata that is read in the background."""
    client = runtime.client
    start = time.perf_counter()

    def elapsed() -> float:
        return round(time.perf_counter() - start, 3)

    client.ask("library-scan-start")
    latency: list[float] = []
    result: dict = {}
    look, quiet = 0.0, 0
    while True:
        status, took = client.ask("library-scan-status")
        latency.append(took)
        if first and "first_song_s" not in result and time.perf_counter() >= look:
            page, _ = client.ask("library-tracks", limit=1)
            if page.get("total_count", 0) > 0:
                result["first_song_s"] = elapsed()
            look = time.perf_counter() + 0.25
        outcome = status.get("last_outcome")
        if outcome and outcome.get("error"):
            raise SystemExit(f"The scan failed: {outcome['error']}")
        if "files_found_s" not in result and outcome and not status["scanning"]:
            result["files_found_s"] = elapsed()
        busy = status["running"] or status.get("scan_settling") or not outcome
        quiet = 0 if busy else quiet + 1
        if quiet == 1:
            result["complete_s"] = elapsed()
        if quiet == 3:
            break
        time.sleep(0.02)
    result["pending"] = status["scan_pending_fill_count"]
    result["command_ms"] = spread(latency)
    return result


def contents(runtime: Runtime, music: Path) -> dict:
    """Read the whole library back, so that skipped work shows as a difference."""
    rows, offset = [], 0
    while True:
        page, _ = runtime.client.ask("library-tracks", sort="title", offset=offset, limit=1000)
        tracks = page["tracks"]
        rows += [[os.path.relpath(t["path"], music)] + [t.get(k) for k in ("title", "artist", "album")]
                 for t in tracks]
        offset += len(tracks)
        if not tracks or offset >= page["total_count"]:
            break
    rows.sort(key=lambda row: row[0])
    text = json.dumps(rows, ensure_ascii=False, separators=(",", ":"))
    return {"songs": len(rows), "digest": hashlib.sha256(text.encode()).hexdigest(),
            "paths": {row[0]: row[1] for row in rows}}


class Changes:
    """Edit the library for the later scans and put everything back."""

    def __init__(self, music: Path, rows: list[dict], seed: int) -> None:
        self.music, self.rows, self.seed = music, rows, seed
        self.valid = {row["path"]: row["tags"]["TITLE"][0] for row in rows if not row["broken"]}
        self.undo: list = []

    def add_album(self) -> None:
        guests = [synthetic.make_artist(synthetic.random.Random(n), 900_000 + n) for n in range(4)]
        album = {"id": 900_000, "artist": guests[0], "discs": [12], "seed": f"{self.seed}:900000",
                 "compilation": False, "guests": guests}
        for row in synthetic.write_album(self.music, album):
            if not row["broken"]:
                self.valid[row["path"]] = row["tags"]["TITLE"][0]
            top = self.music / row["path"].split("/")[0]
        self.undo.append(lambda: shutil.rmtree(top))

    def edit_files(self) -> None:
        # Only FLAC files are edited. The tag block is written again from the
        # same recipe with another title.
        albums = {row["album_id"] for row in self.rows if row["format"] == "flac" and not row["broken"]}
        chosen = sorted(albums)[:: max(1, len(albums) // 10)][:10]
        plan = {album["id"]: album for album in synthetic.make_plan(len(self.rows), self.seed)}
        for number, album in enumerate(chosen):
            track = next(t for t in synthetic.album_tracks(plan[album]) if "broken" not in t)
            path = self.music / track["path"]
            before, times = path.read_bytes(), path.stat().st_mtime_ns
            track["tags"]["TITLE"] = [f"Edited song {number}"]
            synthetic.write_file(path, synthetic.encode(track), time.time_ns())
            self.valid[track["path"]] = f"Edited song {number}"
            self.undo.append(lambda path=path, before=before, times=times:
                             synthetic.write_file(path, before, times))

    def move_folder(self) -> None:
        counts: dict[str, int] = {}
        for path in self.valid:
            counts[path.split("/")[0]] = counts.get(path.split("/")[0], 0) + 1
        counts.pop("Copies", None)
        name = min(counts, key=lambda top: (abs(counts[top] - 30), top))
        target = f"Moved/{name}"
        (self.music / "Moved").mkdir()
        (self.music / name).rename(self.music / target)
        for path in [p for p in self.valid if p.split("/")[0] == name]:
            self.valid[f"Moved/{path}"] = self.valid.pop(path)

        def back() -> None:
            (self.music / target).rename(self.music / name)
            (self.music / "Moved").rmdir()

        self.undo.append(back)

    def restore(self) -> None:
        while self.undo:
            self.undo.pop()()


def compare(found: dict, wanted: dict[str, str]) -> dict:
    paths = found.pop("paths")
    missing = sorted(set(wanted) - set(paths))
    # Broken files keep a name taken from their path, so list them apart.
    untitled = sorted(p for p, title in wanted.items() if p in paths and paths[p] != title)
    return {**found, "expected": len(wanted), "missing": len(missing), "wrong_title": len(untitled),
            "extra": len(set(paths) - set(wanted)), "examples": (missing + untitled)[:5]}


def measure(name: str, binary: Path, options, summary: dict, rows: list[dict]) -> dict:
    root = options.work / f"run-{name}"
    if root.exists():
        raise SystemExit(f"{root} exists. Choose a new --work directory.")
    root.mkdir(mode=0o700)
    music = options.library.resolve() / "music"
    created = helper(options, "profile", str(root / "profile"), str(music), options.storage)
    runtime = Runtime(binary, root, created["generation"])
    changes = Changes(music, rows, summary["seed"])
    result: dict = {}
    try:
        if options.cold:
            forget_cached_reads(music)
        runtime.start()
        try:
            for step, change in (("first", None), ("unchanged", None), ("added_album", changes.add_album),
                                 ("ten_edits", changes.edit_files), ("moved_folder", changes.move_folder)):
                if change:
                    change()
                result[step] = scan(runtime, step == "first")
                result[step]["library"] = compare(contents(runtime, music), changes.valid)
                print(f"{name} {step}: {json.dumps(result[step])}", flush=True)
        finally:
            runtime.stop()
        startup = runtime.start()
        try:
            _, page = runtime.client.ask("library-tracks", sort="title", limit=100)
            titles = [row["tags"]["TITLE"][0] for row in rows if not row["broken"]]
            step = max(1, len(titles) // SEARCHES)
            searches = []
            for title in titles[::step][:SEARCHES]:
                _, took = runtime.client.ask("search-query", query=title[:24], limit=50)
                searches.append(took)
            result["restart"] = {"ready_ms": round(startup, 1), "first_page_ms": round(page, 1),
                                 "first_search_ms": round(searches[0], 1), "search_ms": spread(searches[1:])}
            print(f"{name} restart: {json.dumps(result['restart'])}", flush=True)
        finally:
            runtime.stop()
    finally:
        changes.restore()
    return result


def helper(options, *arguments: str) -> dict:
    done = subprocess.run([str(options.helper), *arguments], capture_output=True, text=True)
    if done.returncode:
        raise SystemExit(f"{options.helper.name} {arguments[0]} failed: {done.stderr[-2000:]}")
    return json.loads(done.stdout.splitlines()[-1])


def floor(options, summary: dict) -> dict:
    """Time the reads that no scan can avoid, without a database."""
    music, result = options.library.resolve() / "music", {}
    for command, threads in (("stat", 1), ("stat", options.threads), ("tags", 1), ("tags", options.threads)):
        if options.cold:
            forget_cached_reads(music)
        row = helper(options, command, str(music), str(threads))
        if row["files"] != summary["files"]:
            raise SystemExit(f"The walk found {row['files']} of {summary['files']} files")
        if row.get("readable", summary["valid"]) != summary["valid"]:
            raise SystemExit(f"{row['readable']} files are readable, but the library has {summary['valid']} valid files")
        result[f"{command}_{threads}"] = row
        print(f"floor {command} with {threads} threads: {json.dumps(row)}", flush=True)
    return result


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--library", type=Path, required=True, help="directory written by library.py")
    parser.add_argument("--helper", type=Path, required=True, help="the built bench_scan program")
    parser.add_argument("--build", action="append", default=[], metavar="NAME=RUNTIME",
                        help="a name and the muzaiten-runtime program to measure, repeatable")
    parser.add_argument("--work", type=Path, required=True, help="directory for profiles and results")
    parser.add_argument("--storage", choices=("core", "legacy"), default="core")
    parser.add_argument("--threads", type=int, default=os.cpu_count())
    parser.add_argument("--cold", action="store_true", help="drop cached file contents before each first scan")
    options = parser.parse_args()
    options.helper = options.helper.resolve(strict=True)
    options.work.mkdir(parents=True, exist_ok=True)
    options.work = options.work.resolve()
    builds = {}
    for entry in options.build:
        name, _, binary = entry.partition("=")
        if not name.isidentifier() or name in builds or not binary:
            parser.error("--build needs a new name and a program, such as before=build/muzaiten-runtime")
        # The runtime picks its role from the name it was started with.
        builds[name] = Path(os.path.abspath(binary))
    summary, rows = synthetic.read_manifest(options.library)
    report = {"library": summary, "storage": options.storage, "cold": options.cold,
              "machine": {"system": platform.platform(), "threads": os.cpu_count()},
              "floor": floor(options, summary), "builds": {}}
    for name, binary in builds.items():
        report["builds"][name] = measure(name, binary, options, summary, rows)
        (options.work / "result.json").write_text(json.dumps(report, indent=2) + "\n")
    digests = {step: {build[step]["library"]["digest"] for build in report["builds"].values()}
               for step in ("first", "unchanged", "added_album", "ten_edits", "moved_folder")}
    if differing := [step for step, values in digests.items() if len(values) > 1]:
        raise SystemExit(f"The builds hold different libraries after: {', '.join(differing)}")
    print(f"Wrote {options.work / 'result.json'}")


if __name__ == "__main__":
    main()
