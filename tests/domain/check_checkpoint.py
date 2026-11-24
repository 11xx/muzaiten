"""Exercise the actual isolated writer, domain commands and a fresh CLI reader."""

import json
import os
from pathlib import Path
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory


caller, core, ctl, codec = map(Path, sys.argv[1:5])
landing = "--landing" in sys.argv[5:]
RECORDING = "recording_00000000000000000000000001"


def run(*args, env=None, status=0, contains=None):
    result = subprocess.run(args, env=env, capture_output=True, timeout=35)
    assert result.returncode == status, (args, result)
    if contains:
        assert contains.encode() in result.stderr, (args, result)
    elif not status:
        assert not result.stderr, (args, result)
    return result.stdout.decode()


def point(summary):
    return summary["segments"][-1]


def lineage(summary):
    return [summary[key] for key in ("installation", "core_origin", "history_origin")]


class Installation:
    def __init__(self, profile, folder, generation=None):
        self.profile = profile
        self.folder = folder
        self.generation = generation or run(core, "mint").strip()
        self.env = dict(os.environ, MUZAITEN_STATE_ROOT=str(profile), MUZAITEN_STORE_GENERATION=self.generation)
        self.retired, self.active, self.current, self.saved = self.call("seed").splitlines()

    def call(self, *args, **kwargs):
        return run(caller, self.profile, self.generation, *args, **kwargs)

    def write(self, verb="advance"):
        return json.loads(run(ctl, "checkpoint", verb, self.folder, env=self.env))

    def verify(self, summary, **kwargs):
        # Verification works without the selected generation or either source DB.
        env = dict(os.environ, MUZAITEN_STATE_ROOT=str(self.profile.with_name("absent")),
                   MUZAITEN_STORE_GENERATION="unavailable")
        text = run(ctl, "checkpoint", "verify", self.folder, *lineage(summary), env=env, **kwargs)
        return json.loads(text) if text else None

    def directory(self, report):
        return self.folder / "_".join(lineage(report))

    def files(self, report):
        return [self.directory(report) / (segment["generation"] + ".mlb") for segment in report["segments"]]

    def with_base(self, report):
        files = self.files(report)
        return [files[-1], *[value for base in files[:-1] for value in ("--base", base)]]

    def dump(self, report):
        return [json.loads(line) for line in run(codec, "dump", *self.with_base(report),
                                                 "--profile", "muzaiten").splitlines()]


def effective(segments):
    shared, sections = {}, {}
    for rows in segments:
        section = None
        for row in rows:
            kind, body = next(iter(row.items()))
            if kind in ("header", "trailer"):
                continue
            if kind == "section":
                section = body["playlist"]
                sections[section] = []
            if section is not None:
                sections[section].append(row)
            else:
                key = body.get("id", json.dumps(body, sort_keys=True) if body.get("about") else body.get("kind"))
                shared[kind, key] = row
    return shared, sections


def records(rows, kind):
    return [row[kind] for row in rows if kind in row]


def fixture(root):
    folder = root / "output"
    folder.mkdir(mode=0o700)
    app = Installation(root / "profile", folder)
    first = app.write()
    baseline = app.verify(first)
    assert baseline["segments"] == first["segments"]
    assert first["published"] and len(first["segments"]) == 1
    root_rows = app.dump(first)
    local_listener = run(core, app.profile, app.generation, "meta").split()[1]
    assert first["local_listener"] == local_listener == app.verify(first)["local_listener"]
    assert records(root_rows, "header")[0]["extensions"]["org.muzaiten.recovery-listener.v1"] == local_listener
    assert {r["id"] for r in records(root_rows, "recording")} == {
        RECORDING, "recording_00000000000000000000000002"}
    assert any(r["title"] == {"$withheld": "public"} for r in records(root_rows, "recording"))
    assert len(records(root_rows, "listen")) == 2
    retired_places = effective([root_rows])[1][app.retired]
    recorded_place = records(retired_places, "occurrence")[0]["id"]
    assert [r["value"] for r in records(root_rows, "ext")
            if r["kind"] == "org.muzaiten.recovery-listen-occurrence/1"] == [recorded_place]
    assert len(records(root_rows, "former")) == 1
    assert len(records(root_rows, "link")) == 2
    diagnostics = json.loads(run(codec, app.files(first)[0], "--profile", "muzaiten"))["diagnostics"]
    assert len(diagnostics) == 2 and all("CYCLE" in d["rule"] for d in diagnostics)
    assert records(root_rows, "file")[0]["locator"] == "file:///synthetic/not-present.flac"
    assert any(r["extensions"]["org.muzaiten.cue-in-ms"] == 1234 for r in records(root_rows, "occurrence"))
    events = [r for r in records(root_rows, "ext") if r["kind"].startswith("org.muzaiten.recovery-event-")]
    assert len(events) == 1
    event_json = bytes.fromhex(events[0]["value"]["json"]["$bytes"])
    assert json.loads(event_json) == {"started_at": 10, "track": {"title": "Retained"}}
    assert "fixture-live-token" not in str(root_rows) and "scratch-token" not in str(root_rows)

    retried = app.write()
    assert not retried["published"] and point(retried) == point(first)
    app.call("mutate", app.retired)
    app.call("byte-limit", folder)
    assert app.verify(first)["segments"] == first["segments"]
    racer = app.call("race", folder)
    print(racer.splitlines()[0], flush=True)
    second = app.verify(first)
    assert len(second["segments"]) == 2
    assert racer.splitlines()[-1].split() == [point(second)["generation"], second["core_frontier"], second["history_frontier"]]
    delta = app.dump(second)
    assert records(delta, "listen") == []
    assert records(delta, "recording") == [{"id": RECORDING, "title": "Disclosed title"}]
    assert [r["value"]["fields"]["title"] for r in records(delta, "evidence")] == ["Second private observation"]
    sections = {r["playlist"]: r for r in records(delta, "section")}
    assert sections[app.retired]["retired"] and sections[app.saved]["retired"]
    assert app.active not in sections
    current = sections[app.current]
    assert current["extensions"]["org.muzaiten.recovery-queue.v1"]["current_index"] == 1
    assert current["extensions"]["org.muzaiten.recovery-queue.v1"]["play_next_index"] == 3
    assert len(records(delta, "occurrence")) == 3
    assert len({r["id"] for r in records(delta, "occurrence") if r["recording"] == RECORDING}) == 2

    app.call("revoke")
    third = app.write()
    later = app.dump(third)
    assert len(third["segments"]) == 3 and len(records(later, "listen")) == 1
    assert records(later, "recording")[0]["title"] == "Concurrent edit"
    assert app.verify(first)["segments"] == third["segments"]
    chain = effective([root_rows, delta, later])
    assert chain[1][app.active] == effective([root_rows])[1][app.active]
    assert any(entry == ["origin_00000000000000000000000001", "user"]
               for ext in records(delta, "ext") if ext["kind"] == "org.muzaiten.recovery-trust/1" for entry in ext["value"])
    assert all(entry[1] != "user" for entry in chain[0]["ext", "org.muzaiten.recovery-trust/1"]["ext"]["value"])

    if not landing:
        current_file = app.directory(third) / "current.cbor"
        before = current_file.read_bytes()
        app.call("append")
        for mode in ("cancel", "time-limit", "scratch-limit", "memory-limit", "byte-limit", "disk-limit", "wal-limit"):
            print(app.call(mode, folder).strip(), flush=True)
            assert current_file.read_bytes() == before and app.verify(first)["segments"] == third["segments"]

        a, b, _ = app.files(third)
        temporary = a.with_suffix(".held")
        a.rename(temporary)
        try:
            app.verify(first, status=1, contains="missing or unsafe")
            b.rename(a)
            try:
                app.verify(first, status=1, contains="MLB-CHAIN")
            finally:
                a.rename(b)
        finally:
            temporary.rename(a)
        b.rename(temporary)
        try:
            app.verify(first, status=1, contains=point(first)["sha256"])
        finally:
            temporary.rename(b)
        assert app.verify(first)["segments"] == third["segments"]

        for phase in (1, 2, 3):
            app.call("interrupt", folder, str(phase), status=-signal.SIGKILL)
            assert current_file.read_bytes() == before and app.verify(first)["segments"] == third["segments"]
        app.call("interrupt", folder, "4", status=-signal.SIGKILL)
        fourth = app.verify(first)
        assert len(fourth["segments"]) == 4 and fourth["segments"][:-1] == third["segments"]
        fourth_rows = app.dump(fourth)
        app.call("append")
        app.call("sync-error", folder)
        fifth = app.verify(first)
        assert fifth["segments"][:-1] == fourth["segments"]
        assert (app.directory(fifth) / (point(fourth)["generation"] + ".cbor")).is_file()
        confirmed = app.write()
        assert not confirmed["published"] and confirmed["segments"] == fifth["segments"]
        chain = effective([root_rows, delta, later, fourth_rows, app.dump(fifth)])
        third = fifth

        unwritable = root / "unwritable"
        unwritable.mkdir(mode=0o500)
        run(ctl, "checkpoint", "advance", unwritable, env=app.env, status=1, contains="Cannot create")
        legacy = dict(app.env, MUZAITEN_STORE_GENERATION="legacy")
        run(ctl, "checkpoint", "advance", folder, env=legacy, status=1, contains="requires a selected isolated generation")
        other = Installation(root / "other-profile", folder, app.generation)
        other_root = other.write()
        assert other.verify(other_root)["segments"] == other_root["segments"]
        assert lineage(other_root)[0] == lineage(first)[0] and lineage(other_root)[1:] != lineage(first)[1:]
        assert app.verify(first)["segments"] == third["segments"]

    compact = app.write("compact")
    assert len(compact["segments"]) == 1 and compact["published"]
    assert app.verify(compact)["local_listener"] == local_listener
    assert compact["core_frontier"] == third["core_frontier"]
    assert compact["history_frontier"] == third["history_frontier"]
    assert compact["captured_at_ms"] == third["captured_at_ms"]
    assert app.verify(first)["segments"] == compact["segments"]
    assert all(path.is_file() for path in app.files(third))
    assert effective([app.dump(compact)]) == chain
    assert json.loads(run(codec, app.files(compact)[0], "--profile", "muzaiten"))["diagnostics"] == diagnostics
    run(codec, "extract", *app.with_base(compact), app.retired, root / "retired.mzt",
        "--profile", "muzaiten", status=1, contains="MLB-EXTRACT")
    run(codec, "extract", *app.with_base(compact), app.active, root / "active.mzt", "--profile", "muzaiten")
    print("Verified isolated paired root, disclosure and retirements, held cut, delta chain and compact root")


with TemporaryDirectory(prefix="checkpoint-") as temporary:
    fixture(Path(temporary))
