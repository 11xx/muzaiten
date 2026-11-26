"""Exercise the actual isolated writer, domain commands and a fresh CLI reader."""

from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import signal
import sqlite3
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory


caller, core, ctl, codec = map(Path, sys.argv[1:5])
landing = "--landing" in sys.argv[5:]
RECORDING = "recording_00000000000000000000000001"


def run(*args, env=None, status=0, contains=None, input_bytes=None):
    result = subprocess.run(args, env=env, input=input_bytes, capture_output=True, timeout=35)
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

    def write(self, verb="advance", **kwargs):
        reply = run(ctl, "checkpoint", verb, self.folder, env=self.env, **kwargs)
        return json.loads(reply) if reply else None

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


def discovery_witness(app, second, third):
    folder = app.folder.with_name("recovery-only")
    shutil.copytree(app.folder, folder, symlinks=True)
    namespace = folder / "_".join(lineage(third))
    absent = folder.with_name("no-original-stores")
    env = dict(os.environ, MUZAITEN_STATE_ROOT=str(absent), MUZAITEN_STORE_GENERATION="unavailable")

    def discover():
        report = json.loads(run(ctl, "checkpoint", "discover", folder, env=env))
        found, = report["lineages"]
        assert lineage(found) == lineage(third)
        recovered, = found["points"]
        return report, found, recovered

    def inspect(tip, **expected):
        return run(ctl, "checkpoint", "inspect", folder, *lineage(third), tip["generation"], tip["sha256"],
                   env=env, **expected)

    report, found, recovered = discover()
    assert found["current"] == "verified" and found["unverified_current_suffix"] == []
    assert recovered["kind"] == "current" and recovered["tip"] == point(third)
    assert report["metrics"]["segments_verified"] == len(third["segments"])
    assert json.loads(inspect(point(third))) == recovered

    # A real segment under the wrong final name cannot stand in for the missing link.
    tip_file = namespace / (point(third)["generation"] + ".mlb")
    shutil.copyfile(namespace / (point(second)["generation"] + ".mlb"), tip_file)
    suffix = [point(third)]
    _, found, recovered = discover()
    assert found["current"] == "damaged"
    assert found["unverified_current_suffix"] == suffix, "discovery hid the damaged checkpoint suffix"
    assert recovered["kind"] == "retained" and recovered["unrecovered_suffix"] == suffix
    assert all(recovered[key] == value for key, value in second.items() if key not in ("metrics", "published"))
    assert json.loads(inspect(point(second))) == recovered
    inspect(point(third), status=1, contains="generation and digest did not verify")

    (namespace / (point(second)["generation"] + ".cbor")).unlink()
    _, _, recovered = discover()
    assert recovered["kind"] == "prefix" and recovered["completed_at_ms"] is None
    assert recovered["tip"] == point(second) and recovered["unrecovered_suffix"] == suffix
    assert json.loads(inspect(point(second))) == recovered
    inspect(dict(point(second), sha256="0" * 64), status=1, contains="generation and digest did not verify")
    assert not absent.exists()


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
    active_places = effective([root_rows])[1][app.active]
    recorded_place = records(active_places, "occurrence")[0]["id"]
    assert [r["occurrence"] for r in records(root_rows, "listen") if "occurrence" in r] == [recorded_place]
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
    discovery_witness(app, second, third)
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

        directory = app.directory(third)
        pending = directory / ".checkpoint-pending-v1"
        original_segments = set(app.files(third))
        foreign = {
            folder / ".capture-user" / "inventory.sqlite": b"foreign inventory",
            directory / ".mdm-stage-user": b"foreign stage",
            directory / "generation_00000000000000000000000001.mlb": b"foreign segment",
        }
        for file, data in foreign.items():
            file.parent.mkdir(mode=0o700, exist_ok=True)
            file.write_bytes(data)
        for phase in (1, 1, 5, 2, 3):
            app.call("interrupt", folder, str(phase), status=-signal.SIGKILL)
            assert current_file.read_bytes() == before and app.verify(first)["segments"] == third["segments"]
            assert app.dump(first) == root_rows and app.dump(third) == later
            assert set(folder.glob(".capture-*/inventory.sqlite")) == {folder / ".capture-user" / "inventory.sqlite"}
            files = list(pending.iterdir())
            assert len(files) <= 6
            staged_bytes = sum(file.stat().st_size for file in files if not file.is_symlink())
            print(f"phase={phase} staged_files={len(files) - 1} staged_bytes={staged_bytes}", flush=True)
            assert len(set(directory.glob("*.mlb")) - original_segments - set(foreign)) == (phase in (2, 3))
        app.call("interrupt", folder, "4", status=-signal.SIGKILL)
        fourth = app.verify(first)
        assert len(fourth["segments"]) == 4 and fourth["segments"][:-1] == third["segments"]
        assert (directory / (point(third)["generation"] + ".cbor")).read_bytes() == before
        fourth_rows = app.dump(fourth)
        app.call("append")
        app.call("sync-error", folder)
        fifth = app.verify(first)
        assert fifth["segments"][:-1] == fourth["segments"]
        assert (app.directory(fifth) / (point(fourth)["generation"] + ".cbor")).is_file()
        confirmed = app.write()
        assert not confirmed["published"] and confirmed["segments"] == fifth["segments"]
        assert {file.name for file in pending.iterdir()} == {".owner"}
        assert set(directory.glob("*.mlb")) == original_segments | set(app.files(fifth)) | {
            file for file in foreign if file.suffix == ".mlb"
        }
        assert all(file.read_bytes() == data for file, data in foreign.items())
        chain = effective([root_rows, delta, later, fourth_rows, app.dump(fifth)])
        third = fifth

        unwritable = root / "unwritable"
        unwritable.mkdir(mode=0o500)
        run(ctl, "checkpoint", "advance", unwritable, env=app.env, status=1, contains="Cannot create")
        legacy = dict(app.env, MUZAITEN_STORE_GENERATION="legacy")
        run(ctl, "checkpoint", "advance", folder, env=legacy, status=1, contains="requires a selected isolated generation")
        assert app.verify(first)["segments"] == third["segments"]

        duplicate_place = records(active_places, "occurrence")[1]["id"]
        assert duplicate_place != recorded_place
        app.call("remove-place", app.active, recorded_place)
        repeated = [(app.call("listen-place", place).strip(), place)
                    for place in (duplicate_place, recorded_place, duplicate_place)]
        third = app.write()
        assert {(row["id"], row["occurrence"]) for row in records(app.dump(third), "listen")} == set(repeated)
        assert not records(app.dump(third), "recording")
        assert any(row["id"] == recorded_place for row in records(app.dump(third), "former"))
        chain = effective([app.dump(dict(third, segments=third["segments"][:i]))
                           for i in range(1, len(third["segments"]) + 1)])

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
    standalone = root / "recovery-file.mlb"
    app.call("export-file", standalone)
    run(codec, standalone, "--profile", "muzaiten")
    private_bytes = standalone.read_bytes()
    app.call("export-file", standalone, status=1, contains="already occupied")
    assert standalone.read_bytes() == private_bytes
    print("Verified isolated paired root, disclosure and retirements, held cut, delta chain and compact root")


def restore_pair(app, summary, target, operation, *options, **expected):
    tip = point(summary)
    text = run(ctl, "checkpoint", "restore", app.folder, *lineage(summary), tip["generation"], tip["sha256"],
               target, operation, "--own-library", *options, env=app.env, **expected)
    return json.loads(text) if text else None


def restored_cut(root):
    folder = root / "restore-source"
    folder.mkdir(mode=0o700)
    app = Installation(root / "still-active", folder)
    place = app.call("retiring-place", app.retired).strip()
    first_listen = app.call("listen-place", place).strip()
    base = app.write()
    app.call("mutate", app.retired)
    second_listen = app.call("listen-place", place).strip()
    selected = app.write()
    target = root / "reopened"
    restore_pair(app, base, target, "prefix", status=1, contains="Acknowledge the prefix")
    assert not target.exists()

    control = root / "restore-controls"
    control.mkdir(mode=0o700)
    tip = point(selected)
    published = [app.directory(selected) / "current.cbor", *app.files(selected)]
    before = [file.read_bytes() for file in published]
    for mode, detail in [("4096", "Checkpoint restore scratch limit is too small"), ("cancel", "cancelled")]:
        outcome = run(caller, folder, control / "restored", "restore-control", mode,
                      *lineage(selected), tip["generation"], tip["sha256"], selected["local_listener"])
        assert detail in outcome and not list(control.iterdir()), outcome
        assert [file.read_bytes() for file in published] == before

    result = restore_pair(app, selected, target, "full")
    assert result["tip"] == point(selected)
    assert result["local_listener"] == selected["local_listener"]
    assert result["source"] == {key: selected[key] for key in ("installation", "core_origin", "history_origin")}
    installed = result["installed"]
    assert not (set(lineage(result["source"])) & set(lineage(installed)))
    assert not result["replayed"]
    assert restore_pair(app, selected, target, "full") == dict(result, replayed=True)
    restore_pair(app, base, target, "full", "--accept-prefix", status=1, contains="another operation or selection")

    def read_restored(listen):
        return json.loads(run(caller, target, installed["installation"], "restored", listen))

    for listen in (first_listen, second_listen):
        state = read_restored(listen)
        assert state["listens"] == 4 and state["occurrence"] == place
        assert state["current"]["index"] == 1 and state["current"]["next"] == 3
        assert len(state["current"]["places"]) == 3 and state["saved"] == 0
        assert state["outside"] and not state["sources"] and not state["pending"]

    assert app.verify(selected)["segments"] == selected["segments"]
    assert app.write()["segments"] == selected["segments"]

    # A new root after retirement carries a sidecar-only witness. A restore
    # must retain its usable place while keeping the original body immutable.
    app.folder = root / "restore-standalone"
    app.folder.mkdir(mode=0o700)
    standalone = app.write()
    target = root / "reopened-standalone"
    installed = restore_pair(app, standalone, target, "standalone")["installed"]
    assert read_restored(second_listen)["occurrence"] == place
    backup = root / "restored-reexport"
    backup.mkdir(mode=0o700)
    env = dict(os.environ, MUZAITEN_STATE_ROOT=str(target), MUZAITEN_STORE_GENERATION=installed["installation"])
    independent = json.loads(run(ctl, "checkpoint", "advance", backup, env=env))
    segment = backup / "_".join(lineage(independent)) / (point(independent)["generation"] + ".mlb")
    rows = [json.loads(line) for line in run(codec, "dump", segment, "--profile", "muzaiten").splitlines()]
    assert "occurrence" not in next(row for row in records(rows, "listen") if row["id"] == second_listen)
    assert any(row["kind"] == "org.muzaiten.recovery-listen-occurrence/1"
               and row.get("about") == [second_listen] and row.get("value") == place
               for row in records(rows, "ext"))


def disclosed_listen_places(root):
    folder = root / "disclosure-recovery"
    folder.mkdir(mode=0o700)
    app = Installation(root / "disclosure-profile", folder)
    seed = app.dump(app.write())
    original = next(row for row in records(seed, "listen") if "occurrence" in row)
    marker = {"$withheld": "private"}
    retired_section = next(i for i, row in enumerate(seed) if row.get("section", {}).get("playlist") == app.retired)
    missing_place = next(r["occurrence"]["id"] for r in seed[retired_section + 1:] if "occurrence" in r)
    app.call("mutate", app.retired)
    app.folder = root / "after-retirement"
    app.folder.mkdir(mode=0o700)
    carried = dict(original, id="listen_00000000000000000000000041")
    external = dict(original, id="listen_00000000000000000000000042")
    for listen in (carried, external):
        app.call("observe-listen", "withhold-" + listen["id"], json.dumps(dict(listen, occurrence=marker)))
    withheld = app.write()
    withheld_listens = records(app.dump(withheld), "listen")
    for listen in (carried, external):
        assert dict(listen, occurrence=marker) in withheld_listens

    app.call("observe-listen", "disclose-carried", json.dumps(carried))
    app.call("observe-listen", "disclose-external", json.dumps(dict(external, occurrence=missing_place)))
    disclosed = app.write()
    assert disclosed["segments"][:-1] == withheld["segments"]
    app.call("append")
    app.write()
    compacted = app.write("compact")
    assert app.verify(compacted)["segments"] == compacted["segments"]
    for saved in (disclosed, compacted):
        rows = app.dump(saved)
        assert carried in records(rows, "listen")
        # A private witness keeps the disclosed ID where its target has no wire definition.
        assert any(ext.get("about") == [external["id"]] and ext.get("value") == missing_place
                   for ext in records(rows, "ext") if ext["kind"] == "org.muzaiten.recovery-listen-occurrence/1")
        if len(saved["segments"]) == 1:
            assert dict(external, occurrence=marker) in records(rows, "listen")

    target = root / "reopened-withholding"
    installed = restore_pair(app, compacted, target, "withholding")["installed"]
    retained = json.loads(run(caller, target, installed["installation"], "restored", external["id"]))
    assert retained["occurrence"] == missing_place
    folder = root / "reexport-withholding"
    folder.mkdir(mode=0o700)
    env = dict(os.environ, MUZAITEN_STATE_ROOT=str(target), MUZAITEN_STORE_GENERATION=installed["installation"])
    written = json.loads(run(ctl, "checkpoint", "advance", folder, env=env))
    segment = folder / "_".join(lineage(written)) / (point(written)["generation"] + ".mlb")
    restored_rows = [json.loads(line) for line in run(codec, "dump", segment, "--profile", "muzaiten").splitlines()]
    assert dict(external, occurrence=marker) in records(restored_rows, "listen")


def uncompactable(root):
    folder = root / "nonrepresentable"
    folder.mkdir(mode=0o700)
    app = Installation(root / "other", folder)
    place = app.call("retiring-place", app.retired).strip()
    first_listen = app.call("listen-place", place).strip()
    first = app.write()
    assert any(row["id"] == first_listen and row["occurrence"] == place
               for row in records(app.dump(first), "listen"))
    app.call("mutate", app.retired)
    listen = app.call("listen-place", place).strip()
    retired = app.write()
    assert [(row["id"], row["occurrence"]) for row in records(app.dump(retired), "listen")] == [(listen, place)]
    app.folder = root / "without-ancestor"
    app.folder.mkdir(mode=0o700)
    standalone = app.write()
    standalone_rows = app.dump(standalone)
    witnessed = {first_listen, listen}
    assert not any("occurrence" in row for row in records(standalone_rows, "listen") if row["id"] in witnessed)
    assert {row["about"][0] for row in records(standalone_rows, "ext") if
            row["kind"] == "org.muzaiten.recovery-listen-occurrence/1" and row["value"] == place} == witnessed
    assert app.verify(standalone)["segments"] == standalone["segments"]
    app.folder = folder
    current = app.directory(retired) / "current.cbor"
    before = current.read_bytes()
    app.write("compact", status=1, contains="Cannot compact checkpoint losslessly (MLB-CLOSURE)")
    assert current.read_bytes() == before
    assert app.verify(first)["segments"] == retired["segments"]
    previous = retired
    for depth in range(3, 17):
        app.call("append")
        advanced = app.write()
        assert advanced["segments"][:-1] == previous["segments"] and len(advanced["segments"]) == depth
        previous = advanced
    assert app.verify(first)["segments"] == previous["segments"]
    recovery = json.loads(run(ctl, "checkpoint", "discover", folder))
    recovered, = recovery["lineages"][0]["points"]
    assert recovered["tip"] == point(previous) and recovered["kind"] == "current"
    assert recovery["metrics"]["segments_verified"] == 16
    assert recovery["metrics"]["serialized_bytes"] == sum(file.stat().st_size for file in app.files(previous))
    print("Verified sixteen retirement-chain segments in one pass", json.dumps(recovery["metrics"], sort_keys=True))
    assert not app.write()["published"]
    before = current.read_bytes()
    app.call("append")
    app.write(status=3, contains="Checkpoint chain reached 16 segments")
    assert current.read_bytes() == before and app.verify(first)["segments"] == previous["segments"]
    assert app.dump(retired)
    print("Retained an uncompactable retirement chain, advanced through 16 segments and refused the next dirty cut")

    # An occurrence referenced by a listen must remain resolvable through
    # retirement, rollover and a later append. Standalone export refuses.
    export_file = root / "unrepresentable.mlb"
    app.call("export-file", export_file, status=1, contains="Cannot export one file losslessly")
    assert not export_file.exists() and current.read_bytes() == before
    assert app.call("rollover", folder).strip() == "published 2"
    rolled = app.verify(first)
    assert rolled["segments"][0] == first["segments"][0]
    assert rolled["history_frontier"] == str(int(previous["history_frontier"]) + 1)
    app.call("append")
    dirty = app.write()
    assert dirty["segments"][:-1] == rolled["segments"] and len(dirty["segments"]) == 3
    assert app.verify(first)["segments"] == dirty["segments"]
    reopened = restore_pair(app, dirty, root / "rolled-installation", "rolled-retired")
    restored = run(caller, root / "rolled-installation", reopened["installed"]["installation"], "restored", first_listen)
    assert json.loads(restored)["occurrence"] == place
    print("Verified rollover under its original ancestor, another dirty cut and a reopened restored pair")


def interrupted_first_root(root):
    folder = root / "interrupted-first-root"
    folder.mkdir(mode=0o700)
    app = Installation(root / "first-profile", folder)
    app.call("interrupt", folder, "2", status=-signal.SIGKILL)
    orphans = list(folder.glob("*/generation_*.mlb"))
    assert len(orphans) == 1 and not list(folder.glob("*/current.cbor"))
    saved = app.write()
    assert saved["published"] and app.verify(saved)["segments"] == saved["segments"]
    assert not orphans[0].exists() and list(folder.glob("*/generation_*.mlb")) == app.files(saved)


def concurrent_publishers(root):
    folder = root / "shared-destination"
    folder.mkdir(mode=0o700)
    app = Installation(root / "sharing-profile", folder)
    first = app.write()
    app.call("append")
    duplicate = root / "duplicate-profile"
    shutil.copytree(app.profile, duplicate)
    same_lineage = dict(app.env, MUZAITEN_STATE_ROOT=str(duplicate))
    other = Installation(root / "other-profile", folder, app.generation)
    with subprocess.Popen([caller, app.profile, app.generation, "pause", folder, "1"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as held:
        try:
            assert select.select([held.stdout], [], [], 15)[0] and held.stdout.readline() == b"paused\n"
            run(ctl, "checkpoint", "advance", folder, env=same_lineage, status=1, contains="Another writer")
            other_root = other.write()
            assert other.verify(other_root)["segments"] == other_root["segments"]
            assert lineage(other_root)[0] == lineage(first)[0] and lineage(other_root)[1:] != lineage(first)[1:]
        finally:
            held.kill()
            held.communicate(timeout=15)
    assert app.verify(first)["segments"] == first["segments"]
    after = app.write()
    assert after["segments"][:-1] == first["segments"]
    assert other.verify(other_root)["segments"] == other_root["segments"]


def used_activation_and_reconciliation(root):
    # Source installation A with a rating, a preference, and a foreign rating.
    folder_a = root / "used-src-a"
    folder_a.mkdir(mode=0o700)
    app_a = Installation(root / "used-prof-a", folder_a)
    app_a.call("edit-restored-rating")
    sum_a = app_a.write()
    tip_a = point(sum_a)
    listener_a = sum_a["local_listener"]

    # Existing used installation B with its own distinct listener and rating on RECORDING.
    folder_b = root / "used-src-b"
    folder_b.mkdir(mode=0o700)
    app_b = Installation(root / "used-prof-b", folder_b)
    app_b.call("edit-restored-rating")
    listener_b = run(core, app_b.profile, app_b.generation, "meta").split()[1]
    assert listener_a != listener_b

    # Preview is read-only and reports equal scores + competing heads + distinct listeners.
    env_b = dict(os.environ, MUZAITEN_STATE_ROOT=str(app_b.profile))
    preview = json.loads(run(
        ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        app_b.profile, "--prior-generation", app_b.generation, env=env_b,
    ))
    assert preview["local_listener"] == listener_b and preview["source_listener"] == listener_a
    assert preview["source_listener_known"] and not preview["already_linked"]
    assert preview["requires_reconciliation_choice"] and preview["link_eligible"]
    rating = next(row for row in preview["ratings"] if row["subject"] == RECORDING)
    assert rating["equal_score"] and rating["outcome"] == "equal" and rating["linked_conflict"]
    assert rating["local_score"] == 87 and rating["source_score"] == 87

    # Activation refuses without an explicit listener reconciliation choice.
    base_act = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                app_b.profile, app_b.generation]
    run(*base_act, "op-missing-choice", "--own-library", env=env_b, status=1, contains="--link-listeners or --keep-separate")

    # Separate copy verifies --keep-separate keeps listeners unlinked.
    sep_profile = root / "used-prof-sep"
    shutil.copytree(app_b.profile, sep_profile)
    sep = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        sep_profile, app_b.generation, "op-sep", "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(sep_profile)),
    ))
    assert sep["reconciliation"] == "keep-separate" and sep["reconciled_listener"] is None
    sep_canon = run(core, sep_profile, sep["installed"]["installation"], "canonical", "same-listener", listener_b)
    assert f"member {listener_a}" not in sep_canon

    # Active lease on the prior generation refuses activation with exit code 4 (Busy).
    with subprocess.Popen([caller, app_b.profile, app_b.generation, "pause", folder_b, "1"],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as held:
        try:
            assert select.select([held.stdout], [], [], 15)[0] and held.stdout.readline() == b"paused\n"
            run(*base_act, "op-busy", "--own-library", "--link-listeners", env=env_b, status=4)
        finally:
            held.kill()
            held.communicate(timeout=15)

    # Confirmed --link-listeners activates a fresh generation, preserves prior, replays, and rejects stale confirmation.
    linked = json.loads(run(*base_act, "op-link", "--own-library", "--link-listeners", env=env_b))
    assert linked["reconciliation"] == "link" and linked["reconciled_listener"] == listener_a and not linked["replayed"]
    new_gen = linked["installed"]["installation"]
    assert new_gen != app_b.generation and (app_b.profile / "data/generations" / app_b.generation / "core.sqlite").is_file()
    assert json.loads(run(*base_act, "op-link", "--own-library", "--link-listeners", env=env_b)) == dict(linked, replayed=True)
    run(*base_act, "op-stale", "--own-library", "--link-listeners", env=env_b, status=1, contains="stale")
    linked_canon = run(core, app_b.profile, new_gen, "canonical", "same-listener", listener_b)
    assert f"member {listener_a}" in linked_canon and f"member {listener_b}" in linked_canon

    # Explicit MUZAITEN_STORE_GENERATION=selected opens the activated generation for checkpoint advance.
    sel_folder = root / "used-selected-advance"
    sel_folder.mkdir(mode=0o700)
    sel_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(app_b.profile), MUZAITEN_STORE_GENERATION="selected")
    advanced = json.loads(run(ctl, "checkpoint", "advance", sel_folder, env=sel_env))
    assert advanced["installation"] == new_gen


def decode_cbor(data):
    pos = 0

    def read_uint(info):
        nonlocal pos
        if info < 24:
            return info
        size = 1 << (info - 24)
        value = int.from_bytes(data[pos:pos + size], "big")
        pos += size
        return value

    def read_item():
        nonlocal pos
        head = data[pos]
        pos += 1
        major, info = head >> 5, head & 0x1F
        if major == 0:
            return read_uint(info)
        if major == 1:
            return -1 - read_uint(info)
        if major == 2:
            n = read_uint(info)
            out = data[pos:pos + n]
            pos += n
            return out
        if major == 3:
            n = read_uint(info)
            out = data[pos:pos + n].decode("utf-8")
            pos += n
            return out
        if major == 4:
            return [read_item() for _ in range(read_uint(info))]
        if major == 5:
            return {read_item(): read_item() for _ in range(read_uint(info))}
        if major == 6:
            return ("$tag", read_uint(info), read_item())
        if major == 7:
            if info == 20:
                return False
            if info == 21:
                return True
            if info == 22:
                return None
        raise AssertionError(f"Unsupported CBOR head 0x{head:02x} at {pos - 1}")

    result = read_item()
    assert pos == len(data), (pos, len(data))
    return result


def retired_section_extensions(root):
    folder = root / "retired-section-ext"
    folder.mkdir(mode=0o700)
    app = Installation(root / "retired-section-ext-profile", folder)

    def make_doc(path, verb, rows, bases=()):
        payload = "".join(json.dumps(row, separators=(",", ":")) + "\n" for row in rows).encode()
        digest = run(caller, path, "unused", verb, input_bytes=payload).strip()
        base_args = [arg for base in bases for arg in ("--base", base)]
        run(codec, path, *base_args, "--profile", "muzaiten")
        return path, digest

    playlist_id = "playlist_00000000000000000000000010"
    # Keep the former occurrence ID lexicographically before the active one so
    # coordinate-order regressions on legacy recovery shift index 0 immediately.
    occ_active = "occurrence_00000000000000000000000012"
    occ_former = "occurrence_00000000000000000000000011"
    assert occ_former < occ_active
    ver_1 = "version_00000000000000000000000010"
    ver_2 = "version_00000000000000000000000011"
    rev_1 = "revision_00000000000000000000000010"
    rev_2 = "revision_00000000000000000000000011"
    ep_1 = "episode_00000000000000000000000010"
    ep_2 = "episode_00000000000000000000000011"
    prop_1 = "proposal_00000000000000000000000010"
    ext_occ_id = "ext_00000000000000000000000010"
    mlb_gen_1 = "generation_00000000000000000000000010"
    mlb_gen_2 = "generation_00000000000000000000000011"
    mlb_gen_3 = "generation_00000000000000000000000012"

    # Full-history playlist in MLB with subject-bearing extensions targeting an
    # active occurrence, former occurrence, version, revision, proposal, trace
    # episode, and a chained extension referencing the identified occurrence ext.
    playlist_exts = [
        {"ext": {"id": ext_occ_id, "kind": "org.example.retired-occ/1", "class": "personal",
                 "about": [occ_active], "value": "occ-note"}},
        {"ext": {"kind": "org.example.retired-chain/1", "class": "personal",
                 "about": [ext_occ_id], "value": "chained-occ-note"}},
        {"ext": {"kind": "org.example.retired-ep/1", "class": "personal",
                 "about": [ep_1], "value": "episode-note"}},
        {"ext": {"kind": "org.example.retired-former/1", "class": "personal",
                 "about": [occ_former], "value": "former-note"}},
        {"ext": {"kind": "org.example.retired-prop/1", "class": "personal",
                 "about": [prop_1], "value": "proposal-note"}},
        {"ext": {"kind": "org.example.retired-rev/1", "class": "personal",
                 "about": [rev_1], "value": "revision-note"}},
        {"ext": {"kind": "org.example.retired-ver/1", "class": "personal",
                 "about": [ver_1], "value": "version-note"}},
    ]
    playlist_exts.sort(key=lambda r: r["ext"]["kind"])
    full_mlb_rows = [
        {"header": {"format": "mlb", "version": 1, "draft": 4, "profile": "private",
                    "generation": mlb_gen_1, "origin": "origin_00000000000000000000000001",
                    "created_at": 1000,
                    "coverage": {"current_state": "complete", "causal_history": "partial"},
                    "inventory": {"listeners": [], "histories": [], "playlists": [playlist_id], "collections": []}}},
        {"recording": {"id": RECORDING, "title": "First Light"}},
        *playlist_exts,
        {"section": {"kind": "playlist", "playlist": playlist_id, "revision": rev_2,
                     "name": "Full history playlist", "history": "full",
                     "sources": [{"locator": "https://example.invalid/source-a"}]}},
        {"occurrence": {"id": occ_active, "recording": RECORDING, "status": "resolved",
                        "display": {"title": "First Light"}, "source": {"source": 0, "row": "r-1"}}},
        {"former": {"id": occ_former, "recording": RECORDING, "status": "resolved",
                    "display": {"title": "Removed"}, "source": {"source": 0, "row": "r-2"}}},
        {"version": {"id": ver_1, "sources": [0], "observed": [0, 1]}},
        {"version": {"id": ver_2, "sources": [0], "after_revision": 0, "observed": [0]}},
        {"revision": {"id": rev_1, "cause": "first-source-version", "order": [0, 1], "version": 0}},
        {"revision": {"id": rev_2, "cause": "remove", "order": [[0, 1]], "occurrence": 1}},
        {"trace": {"occurrence": 0, "episodes": [{"id": ep_1, "version": 0}]}},
        {"trace": {"occurrence": 1, "episodes": [{"id": ep_2, "version": 0, "closed": 1}]}},
        {"baseline": {"order": [0, 1]}},
        {"proposal": {"id": prop_1, "version": 1, "base": 0,
                      "changes": [{"kind": "absence", "occurrence": 1}]}},
    ]

    # Orders-history playlist retired via local UpdatePlaylist command.
    orders_id = "playlist_00000000000000000000000015"
    orders_occ = "occurrence_00000000000000000000000015"
    orders_rev = "revision_00000000000000000000000015"
    orders_exts = [
        {"ext": {"kind": "org.example.retired-orders-occ/1", "class": "personal",
                 "about": [orders_occ], "value": "orders-occ-note"}},
        {"ext": {"kind": "org.example.retired-orders-rev/1", "class": "personal",
                 "about": [orders_rev], "value": "orders-rev-note"}},
    ]
    orders_rows = [
        {"header": {"format": "mzt", "version": 1, "draft": 4, "profile": "private", "kind": "playlist",
                    "playlist": orders_id, "revision": orders_rev, "name": "Local orders playlist",
                    "origin": "origin_00000000000000000000000001", "history": "orders"}},
        {"recording": {"id": RECORDING, "title": "First Light"}},
        {"occurrence": {"id": orders_occ, "recording": RECORDING, "status": "resolved",
                        "display": {"title": "First Light"}}},
        {"revision": {"id": orders_rev, "cause": "snapshot", "order": [0]}},
        *orders_exts,
    ]

    # Saved queue retired via RemoveQueueSnapshots command.
    queue_id = "playlist_00000000000000000000000020"
    queue_occ = "occurrence_00000000000000000000000020"
    queue_ext = {"ext": {"kind": "org.example.retired-queue-occ/1", "class": "personal",
                         "about": [queue_occ], "value": "queue-occ-note"}}
    queue_rows = [
        {"header": {"format": "mzt", "version": 1, "draft": 4, "profile": "private", "kind": "queue",
                    "playlist": queue_id, "revision": "revision_00000000000000000000000020",
                    "name": "Imported saved queue", "origin": "origin_00000000000000000000000001"}},
        {"recording": {"id": RECORDING, "title": "First Light"}},
        {"occurrence": {"id": queue_occ, "recording": RECORDING, "status": "resolved",
                        "display": {"title": "Queued"}}},
        queue_ext,
    ]

    full_mlb, full_digest = make_doc(root / "full-ext.mlb", "encode-mlb", full_mlb_rows)
    orders_mzt, _ = make_doc(root / "orders-ext.mzt", "encode-mzt", orders_rows)
    queue_mzt, _ = make_doc(root / "queue-ext.mzt", "encode-mzt", queue_rows)
    assert json.loads(run(ctl, "--json", "import", full_mlb, env=app.env))["playlists"] == 1
    assert json.loads(run(ctl, "--json", "import", orders_mzt, env=app.env))["playlists"] == 1
    assert json.loads(run(ctl, "--json", "import", queue_mzt, env=app.env))["playlists"] == 1

    all_exts = playlist_exts + orders_exts + [queue_ext]
    expected_kinds = {r["ext"]["kind"] for r in all_exts}

    first = app.write()
    assert first["published"] and len(first["segments"]) == 1
    first_rows = app.dump(first)
    assert expected_kinds <= {r["kind"] for r in records(first_rows, "ext")}

    # Capture the exact pre-retirement occurrences and full-history controls
    # of the MLB playlist, plus a pre-retirement copy for legacy recovery checks.
    expected_sources = [{"locator": "https://example.invalid/source-a"}]
    live_core = app.profile / "data" / "generations" / app.generation / "core.sqlite"
    with closing(sqlite3.connect(f"{live_core.as_uri()}?mode=ro", uri=True)) as db:
        orig_full_history = db.execute(
            "SELECT h.seq, h.kind, h.record_id, h.body FROM playlist_history h "
            "JOIN identity i ON i.rid=h.playlist_rid WHERE i.public_id=? ORDER BY h.seq",
            (playlist_id,),
        ).fetchall()
        orig_full_occs = db.execute(
            "SELECT oi.public_id, o.current, o.place, o.body FROM occurrence o "
            "JOIN identity oi ON oi.rid=o.occurrence_rid "
            "JOIN identity pi ON pi.rid=o.playlist_rid WHERE pi.public_id=? "
            "ORDER BY o.current DESC, o.place, oi.public_id",
            (playlist_id,),
        ).fetchall()
    assert [(seq, kind, rid) for seq, kind, rid, _ in orig_full_history] == [
        (0, "version", ver_1),
        (1, "version", ver_2),
        (2, "revision", rev_1),
        (3, "revision", rev_2),
        (4, "trace", None),
        (5, "trace", None),
        (6, "baseline", None),
        (7, "proposal", prop_1),
    ], orig_full_history
    assert [(oid, cur, place) for oid, cur, place, _ in orig_full_occs] == [
        (occ_active, 1, 0),
        (occ_former, 0, None),
    ], orig_full_occs
    expected_archived_full_rows = {
        ("occurrence", 0, orig_full_occs[0][3].hex()),
        ("former", -1, orig_full_occs[1][3].hex()),
        *((kind, seq, body.hex()) for seq, kind, _, body in orig_full_history),
    }

    legacy_profile = root / "legacy-retire-profile"
    legacy_folder = root / "legacy-retire-ckpt"
    shutil.copytree(app.profile, legacy_profile)
    shutil.copytree(folder, legacy_folder, symlinks=True)

    # Retire the full-history playlist (via MLB delta), the orders playlist (via
    # UpdatePlaylist), and the saved queue (via RemoveQueueSnapshots), then advance.
    retire_mlb_rows = [
        {"header": {"format": "mlb", "version": 1, "draft": 4, "profile": "private",
                    "generation": mlb_gen_2, "origin": "origin_00000000000000000000000001",
                    "created_at": 2000,
                    "base": {"generation": mlb_gen_1, "sha256": {"$bytes": full_digest}},
                    "coverage": {"current_state": "complete", "causal_history": "partial"},
                    "inventory": {"listeners": [], "histories": [], "playlists": [playlist_id], "collections": []}}},
        {"section": {"kind": "playlist", "playlist": playlist_id, "revision": rev_2,
                     "base_revision": rev_2, "retired": True, "name": "Full history playlist"}},
    ]
    retire_mlb, _ = make_doc(root / "full-retire.mlb", "encode-mlb", retire_mlb_rows, bases=(full_mlb,))
    assert json.loads(run(ctl, "--json", "import", retire_mlb, "--base", full_mlb, env=app.env))["playlists"] == 1
    app.call("retire-playlist", orders_id)
    app.call("retire-queue", queue_id)

    second = app.write()
    assert second["published"] and len(second["segments"]) == 2
    assert app.verify(first)["segments"] == second["segments"]
    retry = app.write()
    assert not retry["published"] and retry["segments"] == second["segments"]

    # Compaction into one standalone root cannot represent top-level extensions
    # targeting retired section rows without an ancestor segment.
    app.write("compact", status=1, contains="Cannot compact checkpoint losslessly (MLB-CLOSURE)")
    assert app.verify(first)["segments"] == second["segments"]

    def check_archived_bundle(rows, label, *, expected_ext_kinds=expected_kinds, expected_name="Full history playlist"):
        archived_passages = [
            r["value"]["body"]["kind"] for r in records(rows, "ext")
            if r["kind"] == "org.muzaiten.recovery-portable-passage/1"
        ]
        assert expected_ext_kinds <= set(archived_passages), (label, archived_passages)
        full_section = next(s for s in records(rows, "section") if s["playlist"] == playlist_id)
        assert full_section.get("retired") is True and full_section.get("sources") == expected_sources, (
            label, full_section)
        assert full_section.get("name") == expected_name, (label, full_section)
        archived_full_rows = {
            (r["value"]["record"], r["value"]["sequence"], r["value"]["body"]["$bytes"])
            for r in records(rows, "ext")
            if r["kind"] == "org.muzaiten.recovery-retired-section-row/1" and r.get("about") == [playlist_id]
        }
        assert archived_full_rows == expected_archived_full_rows, (label, archived_full_rows)

    # Standalone single-file export succeeds while preserving retired section
    # occurrences, full-history controls, section sources, and scoped passages.
    standalone = root / "retired-ext-standalone.mlb"
    app.call("export-file", standalone)
    run(codec, standalone, "--profile", "muzaiten")
    standalone_rows = [json.loads(line) for line in run(codec, "dump", standalone, "--profile", "muzaiten").splitlines()]
    check_archived_bundle(standalone_rows, "standalone")

    # Negative controls: genuinely dropping a previously protected extension or
    # recording holding from Core must still fail advance with RecoveryRequired.
    for label, sql in (
        ("dropped-ext",
         f"DELETE FROM ext_about WHERE ext_rid=(SELECT rid FROM identity WHERE public_id='{ext_occ_id}');"
         f"DELETE FROM ext WHERE rid=(SELECT rid FROM identity WHERE public_id='{ext_occ_id}');"
         f"DELETE FROM record WHERE rid=(SELECT rid FROM identity WHERE public_id='{ext_occ_id}');"),
        ("dropped-recording",
         "DELETE FROM entity WHERE rid=(SELECT rid FROM identity WHERE public_id='recording_00000000000000000000000002');"
         "DELETE FROM record WHERE rid=(SELECT rid FROM identity WHERE public_id='recording_00000000000000000000000002');"),
    ):
        tampered_profile = root / f"neg-{label}-profile"
        tampered_folder = root / f"neg-{label}-ckpt"
        shutil.copytree(app.profile, tampered_profile)
        shutil.copytree(folder, tampered_folder, symlinks=True)
        core_db = tampered_profile / "data" / "generations" / app.generation / "core.sqlite"
        with closing(sqlite3.connect(core_db)) as db:
            db.executescript(sql)
            db.commit()
        tampered_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(tampered_profile),
                            MUZAITEN_STORE_GENERATION=app.generation)
        run(ctl, "checkpoint", "advance", tampered_folder, env=tampered_env,
            status=1, contains="The store has lost previously protected holdings")

    # Advance through 16 segments, roll over keeping Segment 1 as ancestor, and restore.
    previous = second
    for depth in range(3, 17):
        app.call("append")
        advanced = app.write()
        assert advanced["segments"][:-1] == previous["segments"] and len(advanced["segments"]) == depth
        previous = advanced
    app.call("append")
    app.write(status=3, contains="Checkpoint chain reached 16 segments")
    assert app.call("rollover", folder).strip() == "published 2"
    rolled = app.verify(first)
    assert rolled["segments"][0] == first["segments"][0] and len(rolled["segments"]) == 2
    app.call("append")
    after_roll = app.write()
    assert after_roll["segments"][:-1] == rolled["segments"] and len(after_roll["segments"]) == 3
    assert app.verify(first)["segments"] == after_roll["segments"]

    def assert_restored_full_playlist(core_db, label, *, expected_name="Full history playlist"):
        playlist_ext_kinds = {r["ext"]["kind"] for r in playlist_exts}
        with closing(sqlite3.connect(f"{core_db.as_uri()}?mode=ro", uri=True)) as db:
            restored_exts = {kind for (kind,) in db.execute("SELECT kind FROM ext")}
            assert playlist_ext_kinds <= restored_exts, (label, playlist_ext_kinds, restored_exts)
            restored_targets = {
                target for (target,) in db.execute(
                    "SELECT ti.public_id FROM ext_about a JOIN identity ti ON ti.rid=a.target_rid"
                )
            }
            assert {occ_active, occ_former, ver_1, rev_1, prop_1, ep_1, ext_occ_id} <= restored_targets, (
                label, restored_targets)
            retired_row = db.execute(
                "SELECT p.retired, p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid "
                "WHERE i.public_id=?",
                (playlist_id,),
            ).fetchone()
            assert retired_row is not None and retired_row[0] == 1, (label, retired_row)
            full_header = decode_cbor(retired_row[1])
            assert full_header.get("name") == expected_name, (label, full_header)
            assert full_header.get("sources") == expected_sources, (label, full_header)
            assert b"https://example.invalid/source-b" not in retired_row[1], (label, retired_row[1])
            restored_full_occs = db.execute(
                "SELECT oi.public_id, o.current, o.place, o.body FROM occurrence o "
                "JOIN identity oi ON oi.rid=o.occurrence_rid "
                "JOIN identity pi ON pi.rid=o.playlist_rid WHERE pi.public_id=? "
                "ORDER BY o.current DESC, o.place, oi.public_id",
                (playlist_id,),
            ).fetchall()
            assert restored_full_occs == orig_full_occs, (label, restored_full_occs)
            canonical_places = [oid for oid, _, _, _ in restored_full_occs]
            assert canonical_places == [occ_active, occ_former], (label, canonical_places)
            restored_full_history = db.execute(
                "SELECT h.seq, h.kind, h.record_id, h.body FROM playlist_history h "
                "JOIN identity i ON i.rid=h.playlist_rid WHERE i.public_id=? ORDER BY h.seq",
                (playlist_id,),
            ).fetchall()
            assert restored_full_history == orig_full_history, (label, restored_full_history)
            # Verify every positional source and occurrence index resolves to its original target.
            decoded_occ_active = decode_cbor(restored_full_occs[0][3])
            decoded_ver_1 = decode_cbor(restored_full_history[0][3])
            decoded_rev_2 = decode_cbor(restored_full_history[3][3])
            decoded_trace_0 = decode_cbor(restored_full_history[4][3])
            decoded_trace_1 = decode_cbor(restored_full_history[5][3])
            decoded_prop_1 = decode_cbor(restored_full_history[7][3])
            sources = full_header["sources"]
            assert sources[decoded_occ_active["source"]["source"]] == expected_sources[0], (label, decoded_occ_active)
            assert [sources[i] for i in decoded_ver_1["sources"]] == expected_sources, (label, decoded_ver_1)
            assert canonical_places[decoded_trace_0["occurrence"]] == occ_active, (label, decoded_trace_0)
            assert decoded_trace_0["episodes"][0]["id"] == ep_1, (label, decoded_trace_0)
            assert canonical_places[decoded_trace_1["occurrence"]] == occ_former, (label, decoded_trace_1)
            assert decoded_trace_1["episodes"][0]["id"] == ep_2, (label, decoded_trace_1)
            assert canonical_places[decoded_rev_2["occurrence"]] == occ_former, (label, decoded_rev_2)
            assert canonical_places[decoded_prop_1["changes"][0]["occurrence"]] == occ_former, (label, decoded_prop_1)

    def assert_restored_retired(core_db, label):
        assert_restored_full_playlist(core_db, label)
        with closing(sqlite3.connect(f"{core_db.as_uri()}?mode=ro", uri=True)) as db:
            restored_exts = {kind for (kind,) in db.execute("SELECT kind FROM ext")}
            assert expected_kinds <= restored_exts, (label, expected_kinds, restored_exts)
            restored_targets = {
                target for (target,) in db.execute(
                    "SELECT ti.public_id FROM ext_about a JOIN identity ti ON ti.rid=a.target_rid"
                )
            }
            assert {orders_occ, orders_rev, queue_occ} <= restored_targets, (label, restored_targets)
            retired_flags = dict(db.execute(
                "SELECT i.public_id, p.retired FROM playlist p JOIN identity i ON i.rid=p.playlist_rid"
            ).fetchall())
            assert retired_flags[orders_id] == 1 and retired_flags[queue_id] == 1
            restored_occurrences = {
                oid for (oid,) in db.execute(
                    "SELECT oi.public_id FROM occurrence o JOIN identity oi ON oi.rid=o.occurrence_rid"
                )
            }
            assert {orders_occ, queue_occ} <= restored_occurrences, (label, restored_occurrences)
            restored_orders_revs = {
                rid for (rid,) in db.execute(
                    "SELECT h.record_id FROM playlist_history h JOIN identity i ON i.rid=h.playlist_rid WHERE i.public_id=?",
                    (orders_id,),
                )
            }
            assert orders_rev in restored_orders_revs, (label, restored_orders_revs)

    restored_root = root / "retired-ext-restored"
    reopened = restore_pair(app, after_roll, restored_root, "restore-retired-exts")
    restored_gen = reopened["installed"]["installation"]
    restored_core = restored_root / "data" / "generations" / restored_gen / "core.sqlite"
    assert_restored_retired(restored_core, "first-restore")

    # Fresh backup from the restored store preserves every retired target body
    # and survives a second restore cleanly.
    rebackup = root / "retired-ext-rebackup"
    rebackup.mkdir(mode=0o700)
    rebackup_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(restored_root), MUZAITEN_STORE_GENERATION=restored_gen)
    recheckpoint = json.loads(run(ctl, "checkpoint", "advance", rebackup, env=rebackup_env))
    assert recheckpoint["published"] and len(recheckpoint["segments"]) == 1
    rebackup_seg = rebackup / "_".join(lineage(recheckpoint)) / (point(recheckpoint)["generation"] + ".mlb")
    rebackup_rows = [json.loads(line) for line in run(codec, "dump", rebackup_seg, "--profile", "muzaiten").splitlines()]
    check_archived_bundle(rebackup_rows, "rebackup")

    restored_root_2 = root / "retired-ext-restored-second"
    rebackup_tip = point(recheckpoint)
    reopened_2 = json.loads(run(
        ctl, "checkpoint", "restore", rebackup, *lineage(recheckpoint),
        rebackup_tip["generation"], rebackup_tip["sha256"],
        restored_root_2, "restore-retired-exts-second", "--own-library", env=rebackup_env,
    ))
    restored_core_2 = restored_root_2 / "data" / "generations" / reopened_2["installed"]["installation"] / "core.sqlite"
    assert_restored_retired(restored_core_2, "second-restore")

    # Legacy checkpoint chains where only retired occurrences were archived
    # recover missing playlist_history controls, exact ancestor place ordinals,
    # and section sources from the active ancestor on restore and carry them
    # through fresh re-backup + second restore even when occ_former < occ_active.
    legacy_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(legacy_profile), MUZAITEN_STORE_GENERATION=app.generation)
    assert json.loads(run(ctl, "--json", "import", retire_mlb, "--base", full_mlb, env=legacy_env))["playlists"] == 1
    run(caller, legacy_profile, app.generation, "retire-playlist", orders_id)
    run(caller, legacy_profile, app.generation, "retire-queue", queue_id)
    legacy_core = legacy_profile / "data" / "generations" / app.generation / "core.sqlite"
    with closing(sqlite3.connect(legacy_core)) as db:
        with db:
            db.execute(
                "DELETE FROM playlist_history WHERE playlist_rid=(SELECT rid FROM identity WHERE public_id=?)",
                (playlist_id,),
            )
            db.execute(
                "UPDATE occurrence SET current=0, place=NULL WHERE playlist_rid=(SELECT rid FROM identity WHERE public_id=?)",
                (playlist_id,),
            )
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    legacy_second = json.loads(run(ctl, "checkpoint", "advance", legacy_folder, env=legacy_env))
    assert legacy_second["published"] and len(legacy_second["segments"]) == 2
    legacy_ns = legacy_folder / "_".join(lineage(legacy_second))
    legacy_seg_paths = [legacy_ns / (seg["generation"] + ".mlb") for seg in legacy_second["segments"]]
    legacy_seg2_rows = [
        json.loads(line) for line in run(
            codec, "dump", legacy_seg_paths[1], "--base", legacy_seg_paths[0], "--profile", "muzaiten"
        ).splitlines()
    ]
    legacy_archived_kinds = [
        r["value"]["record"] for r in records(legacy_seg2_rows, "ext")
        if r["kind"] == "org.muzaiten.recovery-retired-section-row/1" and r.get("about") == [playlist_id]
    ]
    assert legacy_archived_kinds == ["former", "former"], legacy_archived_kinds
    # Strip archive manifests and historical-section envelopes to simulate a
    # pre-manifest legacy checkpoint chain.
    legacy_stripped = []
    for row in legacy_seg2_rows:
        if "trailer" in row:
            continue
        if "ext" in row:
            ext = row["ext"]
            if ext["kind"] in ("org.muzaiten.recovery-section-archive/1",
                               "org.muzaiten.recovery-historical-section/1"):
                continue
            if ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                ext = dict(ext, value={k: v for k, v in ext["value"].items() if k != "snapshot"})
                row = {"ext": ext}
        legacy_stripped.append(row)
    legacy_payload = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in legacy_stripped).encode()
    legacy_new_sha = run(caller, legacy_seg_paths[1], "unused", "encode-mlb", input_bytes=legacy_payload).strip()
    legacy_old_sha = point(legacy_second)["sha256"]
    legacy_manifest = legacy_ns / "current.cbor"
    legacy_manifest.write_bytes(
        legacy_manifest.read_bytes().replace(bytes.fromhex(legacy_old_sha), bytes.fromhex(legacy_new_sha))
    )
    legacy_second["segments"][-1]["sha256"] = legacy_new_sha
    assert json.loads(run(ctl, "checkpoint", "verify", legacy_folder, *lineage(legacy_second),
                          env=legacy_env))["segments"] == legacy_second["segments"]

    legacy_restored_1 = root / "legacy-retired-restored-1"
    legacy_tip = point(legacy_second)
    legacy_out_1 = json.loads(run(
        ctl, "checkpoint", "restore", legacy_folder, *lineage(legacy_second),
        legacy_tip["generation"], legacy_tip["sha256"],
        legacy_restored_1, "restore-legacy-1", "--own-library", env=legacy_env,
    ))
    legacy_gen_1 = legacy_out_1["installed"]["installation"]
    assert_restored_retired(
        legacy_restored_1 / "data" / "generations" / legacy_gen_1 / "core.sqlite",
        "legacy-first-restore",
    )
    legacy_rebackup = root / "legacy-retired-rebackup"
    legacy_rebackup.mkdir(mode=0o700)
    legacy_re_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(legacy_restored_1), MUZAITEN_STORE_GENERATION=legacy_gen_1)
    legacy_reckpt = json.loads(run(ctl, "checkpoint", "advance", legacy_rebackup, env=legacy_re_env))
    legacy_rebackup_seg = legacy_rebackup / "_".join(lineage(legacy_reckpt)) / (point(legacy_reckpt)["generation"] + ".mlb")
    legacy_rebackup_rows = [
        json.loads(line) for line in run(codec, "dump", legacy_rebackup_seg, "--profile", "muzaiten").splitlines()
    ]
    check_archived_bundle(legacy_rebackup_rows, "legacy-rebackup")
    legacy_restored_2 = root / "legacy-retired-restored-2"
    legacy_re_tip = point(legacy_reckpt)
    legacy_out_2 = json.loads(run(
        ctl, "checkpoint", "restore", legacy_rebackup, *lineage(legacy_reckpt),
        legacy_re_tip["generation"], legacy_re_tip["sha256"],
        legacy_restored_2, "restore-legacy-2", "--own-library", env=legacy_re_env,
    ))
    assert_restored_retired(
        legacy_restored_2 / "data" / "generations" / legacy_out_2["installed"]["installation"] / "core.sqlite",
        "legacy-second-restore",
    )

    playlist_ext_kinds = {r["ext"]["kind"] for r in playlist_exts}

    def verify_backup_and_restore(source_app, tag, *, expected_name="Full history playlist"):
        ckpt = source_app.write()
        assert ckpt["published"] and len(ckpt["segments"]) == 1, (tag, ckpt)
        check_archived_bundle(
            source_app.dump(ckpt),
            f"{tag}-backup",
            expected_ext_kinds=playlist_ext_kinds,
            expected_name=expected_name,
        )
        restored_dir = root / f"{tag}-restored-1"
        out_1 = restore_pair(source_app, ckpt, restored_dir, f"op-{tag}-1")
        gen_1 = out_1["installed"]["installation"]
        assert_restored_full_playlist(
            restored_dir / "data" / "generations" / gen_1 / "core.sqlite",
            f"{tag}-restore-1",
            expected_name=expected_name,
        )
        rebackup_dir = root / f"{tag}-rebackup"
        rebackup_dir.mkdir(mode=0o700)
        re_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(restored_dir), MUZAITEN_STORE_GENERATION=gen_1)
        re_ckpt = json.loads(run(ctl, "checkpoint", "advance", rebackup_dir, env=re_env))
        re_seg = rebackup_dir / "_".join(lineage(re_ckpt)) / (point(re_ckpt)["generation"] + ".mlb")
        re_rows = [json.loads(line) for line in run(codec, "dump", re_seg, "--profile", "muzaiten").splitlines()]
        check_archived_bundle(
            re_rows,
            f"{tag}-rebackup",
            expected_ext_kinds=playlist_ext_kinds,
            expected_name=expected_name,
        )
        restored_dir_2 = root / f"{tag}-restored-2"
        re_tip = point(re_ckpt)
        out_2 = json.loads(run(
            ctl, "checkpoint", "restore", rebackup_dir, *lineage(re_ckpt),
            re_tip["generation"], re_tip["sha256"],
            restored_dir_2, f"op-{tag}-2", "--own-library", env=re_env,
        ))
        assert_restored_full_playlist(
            restored_dir_2 / "data" / "generations" / out_2["installed"]["installation"] / "core.sqlite",
            f"{tag}-restore-2",
            expected_name=expected_name,
        )

    # Single-command import of active base + retirement tip in a fresh pair
    # retains the ancestor's occurrences, full-history controls, sources, and
    # extension targets across fresh backup and restore.
    single_folder = root / "single-retire-ckpt"
    single_folder.mkdir(mode=0o700)
    single_app = Installation(root / "single-retire-profile", single_folder)
    single_import = json.loads(run(ctl, "--json", "import", retire_mlb, "--base", full_mlb, env=single_app.env))
    assert single_import["playlists"] == 1 and single_import["proposals"] == 0, single_import
    assert_restored_full_playlist(
        single_app.profile / "data" / "generations" / single_app.generation / "core.sqlite",
        "single-import-live",
    )
    verify_backup_and_restore(single_app, "single-import")

    # Retirement delta supplying concrete source-b at index 0 must not rebind
    # source index 0 of retained occurrences and versions away from source-a,
    # for both two-step and single-command imports.
    retire_source_b_name = "Retired with source-b"
    retire_source_b_rows = [
        {"header": {"format": "mlb", "version": 1, "draft": 4, "profile": "private",
                    "generation": mlb_gen_3, "origin": "origin_00000000000000000000000001",
                    "created_at": 3000,
                    "base": {"generation": mlb_gen_1, "sha256": {"$bytes": full_digest}},
                    "coverage": {"current_state": "complete", "causal_history": "partial"},
                    "inventory": {"listeners": [], "histories": [], "playlists": [playlist_id], "collections": []}}},
        {"section": {"kind": "playlist", "playlist": playlist_id, "revision": rev_2,
                     "base_revision": rev_2, "retired": True, "name": retire_source_b_name,
                     "sources": [{"locator": "https://example.invalid/source-b"}]}},
    ]
    retire_source_b_mlb, _ = make_doc(
        root / "full-retire-source-b.mlb", "encode-mlb", retire_source_b_rows, bases=(full_mlb,)
    )

    two_step_b_folder = root / "two-step-source-b-ckpt"
    two_step_b_folder.mkdir(mode=0o700)
    two_step_b_app = Installation(root / "two-step-source-b-profile", two_step_b_folder)
    assert json.loads(run(ctl, "--json", "import", full_mlb, env=two_step_b_app.env))["playlists"] == 1
    step_b_retire = json.loads(run(
        ctl, "--json", "import", retire_source_b_mlb, "--base", full_mlb, env=two_step_b_app.env
    ))
    assert step_b_retire["playlists"] == 1 and step_b_retire["proposals"] == 0, step_b_retire
    verify_backup_and_restore(two_step_b_app, "two-step-source-b", expected_name=retire_source_b_name)

    single_b_folder = root / "single-source-b-ckpt"
    single_b_folder.mkdir(mode=0o700)
    single_b_app = Installation(root / "single-source-b-profile", single_b_folder)
    single_b_import = json.loads(run(
        ctl, "--json", "import", retire_source_b_mlb, "--base", full_mlb, env=single_b_app.env
    ))
    assert single_b_import["playlists"] == 1 and single_b_import["proposals"] == 0, single_b_import
    verify_backup_and_restore(single_b_app, "single-source-b", expected_name=retire_source_b_name)

    print("Verified retired playlist and queue section extensions across advance, rollover, standalone export, restore, re-backup, second restore, legacy ancestor recovery, single-command base+retirement import, conflicting retirement sources and negative controls")


def retired_section_lineage_and_archive_integrity(root):
    from copy import deepcopy
    base_dir = root / "retired-lineage-integrity"
    base_dir.mkdir(mode=0o700)

    def make_id(kind, number):
        return f"{kind}_{str(number).rjust(26, '0')}"

    playlist_id = make_id("playlist", 30)
    occ_old = make_id("occurrence", 9)
    occ_former = make_id("occurrence", 11)
    occ_active = make_id("occurrence", 12)
    occ_other = make_id("occurrence", 77)
    assert occ_old < occ_former < occ_active < occ_other
    ver_1 = make_id("version", 30)
    ver_2 = make_id("version", 31)
    rev_09 = make_id("revision", 9)
    rev_1 = make_id("revision", 30)
    rev_2 = make_id("revision", 31)
    rev_51 = make_id("revision", 51)
    rev_77 = make_id("revision", 77)
    rev_99 = make_id("revision", 99)
    ep_1 = make_id("episode", 30)
    ep_2 = make_id("episode", 31)
    prop_1 = make_id("proposal", 30)
    ext_occ_id = make_id("ext", 30)

    src_a = {"locator": "https://example.invalid/source-a"}
    src_b = {"locator": "https://example.invalid/source-b"}
    src_c = {"locator": "https://example.invalid/source-c"}

    playlist_exts = sorted(
        [
            {"ext": {"id": ext_occ_id, "kind": "org.example.lin-occ/1", "class": "personal",
                     "about": [occ_active], "value": "occ-note"}},
            {"ext": {"kind": "org.example.lin-chain/1", "class": "personal",
                     "about": [ext_occ_id], "value": "chain-note"}},
            {"ext": {"kind": "org.example.lin-ep/1", "class": "personal",
                     "about": [ep_1], "value": "ep-note"}},
            {"ext": {"kind": "org.example.lin-former/1", "class": "personal",
                     "about": [occ_former], "value": "former-note"}},
            {"ext": {"kind": "org.example.lin-prop/1", "class": "personal",
                     "about": [prop_1], "value": "prop-note"}},
            {"ext": {"kind": "org.example.lin-rev/1", "class": "personal",
                     "about": [rev_1], "value": "rev-note"}},
            {"ext": {"kind": "org.example.lin-ver/1", "class": "personal",
                     "about": [ver_1], "value": "ver-note"}},
        ],
        key=lambda row: row["ext"]["kind"],
    )
    rec_row = {"recording": {"id": RECORDING, "title": "First Light"}}
    shared_all = [rec_row, *playlist_exts]
    shared_rec = [rec_row]

    active_section = {
        "kind": "playlist",
        "playlist": playlist_id,
        "revision": rev_2,
        "name": "Lineage playlist",
        "history": "full",
        "sources": [src_a],
    }
    full_controls = [
        {"occurrence": {"id": occ_active, "recording": RECORDING, "status": "resolved",
                        "display": {"title": "First Light"}, "source": {"source": 0, "row": "r-1"}}},
        {"former": {"id": occ_former, "recording": RECORDING, "status": "resolved",
                    "display": {"title": "Removed"}, "source": {"source": 0, "row": "r-2"}}},
        {"version": {"id": ver_1, "sources": [0], "observed": [0, 1]}},
        {"version": {"id": ver_2, "sources": [0], "after_revision": 0, "observed": [0]}},
        {"revision": {"id": rev_1, "cause": "first-source-version", "order": [0, 1], "version": 0}},
        {"revision": {"id": rev_2, "cause": "remove", "order": [[0, 1]], "occurrence": 1}},
        {"trace": {"occurrence": 0, "episodes": [{"id": ep_1, "version": 0}]}},
        {"trace": {"occurrence": 1, "episodes": [{"id": ep_2, "version": 0, "closed": 1}]}},
        {"baseline": {"order": [0, 1]}},
        {"proposal": {"id": prop_1, "version": 1, "base": 0,
                      "changes": [{"kind": "absence", "occurrence": 1}]}},
    ]

    def make_mlb(tag, num, section, contents=(), parents=(), shared=()):
        path = base_dir / f"{tag}.mlb"
        gen = make_id("generation", num)
        head = {
            "format": "mlb",
            "version": 1,
            "draft": 4,
            "profile": "private",
            "generation": gen,
            "origin": "origin_00000000000000000000000001",
            "created_at": num * 100,
            "coverage": {"current_state": "complete", "causal_history": "partial"},
            "inventory": {"listeners": [], "histories": [], "playlists": [playlist_id], "collections": []},
        }
        if parents:
            head["base"] = {"generation": parents[-1][2], "sha256": {"$bytes": parents[-1][1]}}
        rows = [{"header": head}, *shared, {"section": section}, *contents]
        raw = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rows).encode()
        digest = run(caller, path, "unused", "encode-mlb", input_bytes=raw).strip()
        base_args = [arg for p, _, _ in parents for arg in ("--base", p)]
        run(codec, path, *base_args, "--profile", "muzaiten")
        return path, digest, gen

    def make_mhm(tag, num, listener, history, contents=()):
        path = base_dir / f"{tag}.mhm"
        gen = make_id("generation", num)
        head = {
            "format": "mhm",
            "version": 1,
            "draft": 4,
            "profile": "private",
            "generation": gen,
            "origin": "origin_00000000000000000000000001",
            "created_at": num * 100,
            "coverage": {"current_state": "complete", "causal_history": "complete"},
            "selection": {"listeners": [listener], "histories": [history]},
            "inventory": {"listeners": [listener], "histories": [history]},
        }
        rows = [{"header": head}, *contents]
        raw = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rows).encode()
        digest = run(caller, path, "unused", "encode-mhm", input_bytes=raw).strip()
        run(codec, path, "--profile", "muzaiten")
        return path, digest, gen

    def encode_cbor_bytes(data: bytes) -> bytes:
        n = len(data)
        if n < 24:
            return bytes([0x40 | n]) + data
        if n < 256:
            return bytes([0x58, n]) + data
        return bytes([0x59]) + struct.pack(">H", n) + data

    def encode_cbor_text(text: str) -> bytes:
        raw = text.encode("utf-8")
        n = len(raw)
        if n < 24:
            return bytes([0x60 | n]) + raw
        if n < 256:
            return bytes([0x78, n]) + raw
        return bytes([0x79]) + struct.pack(">H", n) + raw

    def encode_cbor_int(n: int) -> bytes:
        if n >= 0:
            if n < 24:
                return bytes([n])
            if n < 256:
                return bytes([0x18, n])
            return bytes([0x19]) + struct.pack(">H", n)
        v = -1 - n
        if v < 24:
            return bytes([0x20 | v])
        if v < 256:
            return bytes([0x38, v])
        return bytes([0x39]) + struct.pack(">H", v)

    def encode_cbor_array(items_bytes: list[bytes]) -> bytes:
        n = len(items_bytes)
        if n < 24:
            prefix = bytes([0x80 | n])
        elif n < 256:
            prefix = bytes([0x98, n])
        else:
            prefix = bytes([0x99]) + struct.pack(">H", n)
        return prefix + b"".join(items_bytes)

    def encode_cbor_val(v) -> bytes:
        if v is None:
            return b"\xf6"
        if isinstance(v, bool):
            return b"\xf5" if v else b"\xf4"
        if isinstance(v, int):
            return encode_cbor_int(v)
        if isinstance(v, bytes):
            return encode_cbor_bytes(v)
        if isinstance(v, str):
            return encode_cbor_text(v)
        if isinstance(v, list):
            return encode_cbor_array([encode_cbor_val(item) for item in v])
        if isinstance(v, dict):
            encoded_pairs = [(encode_cbor_val(k), encode_cbor_val(val)) for k, val in v.items()]
            encoded_pairs.sort(key=lambda pair: (len(pair[0]), pair[0]))
            n = len(encoded_pairs)
            if n < 24:
                prefix = bytes([0xa0 | n])
            elif n < 256:
                prefix = bytes([0xb8, n])
            else:
                prefix = bytes([0xb9]) + struct.pack(">H", n)
            return prefix + b"".join(k + val for k, val in encoded_pairs)
        raise TypeError(f"Unsupported CBOR value: {type(v)!r}")

    def archive_snapshot_digest(entries):
        def sort_key(item):
            rec, seq, raw_body = item
            group = 0 if rec == "occurrence" else 1 if rec == "former" else 2
            if group == 1:
                return (group, decode_cbor(raw_body).get("id", ""), raw_body)
            return (group, seq, rec, raw_body)

        h = hashlib.sha256(b"org.muzaiten.recovery-section-archive/1")
        for rec, seq, raw_body in sorted(entries, key=sort_key):
            h.update(encode_cbor_array([
                encode_cbor_text(rec),
                encode_cbor_int(seq),
                encode_cbor_bytes(raw_body),
            ]))
        return h.hexdigest()

    def rewrite_tip(app, summary, transform):
        rows = [json.loads(line) for line in run(
            codec, "dump", *app.with_base(summary), "--profile", "muzaiten"
        ).splitlines()]
        rewritten = transform([r for r in rows if "trailer" not in r])
        payload = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rewritten).encode()
        files = app.files(summary)
        new_sha = run(caller, files[-1], "unused", "encode-mlb", input_bytes=payload).strip()
        old_sha = point(summary)["sha256"]
        manifest = app.directory(summary) / "current.cbor"
        manifest.write_bytes(manifest.read_bytes().replace(bytes.fromhex(old_sha), bytes.fromhex(new_sha)))
        updated = deepcopy(summary)
        updated["segments"][-1]["sha256"] = new_sha
        assert app.verify(updated)["segments"] == updated["segments"]
        return updated

    def inspect_lone_core(app, summary, label, *, status=0, contains=None):
        surv_dir = base_dir / f"surv-{label}"
        shutil.copytree(app.profile / "data" / "generations" / app.generation, surv_dir)
        for suffix in ("", "-wal", "-shm", "-journal", ".accepted", ".lock"):
            peer = surv_dir / f"history.sqlite{suffix}"
            if peer.exists() or peer.is_symlink():
                peer.unlink()
        tip = point(summary)
        no_prof = dict(os.environ, MUZAITEN_STATE_ROOT=str(base_dir / "absent-profile"),
                       MUZAITEN_STORE_GENERATION="unavailable")
        out = run(
            ctl, "--json", "checkpoint", "survivor", app.folder, *lineage(summary),
            tip["generation"], tip["sha256"], surv_dir / "core.sqlite",
            env=no_prof, status=status, contains=contains,
        )
        return json.loads(out) if status == 0 and out else None

    def inspect_lone_history(app, summary, label, *, status=0, contains=None):
        surv_dir = base_dir / f"surv-hist-{label}"
        shutil.copytree(app.profile / "data" / "generations" / app.generation, surv_dir)
        for suffix in ("", "-wal", "-shm", "-journal", ".accepted", ".lock"):
            peer = surv_dir / f"core.sqlite{suffix}"
            if peer.exists() or peer.is_symlink():
                peer.unlink()
        tip = point(summary)
        no_prof = dict(os.environ, MUZAITEN_STATE_ROOT=str(base_dir / "absent-profile"),
                       MUZAITEN_STORE_GENERATION="unavailable")
        out = run(
            ctl, "--json", "checkpoint", "survivor", app.folder, *lineage(summary),
            tip["generation"], tip["sha256"], surv_dir / "history.sqlite",
            env=no_prof, status=status, contains=contains,
        )
        return json.loads(out) if status == 0 and out else None

    def make_mzt(tag, header, contents=()):
        path = base_dir / f"{tag}.mzt"
        rows = [{"header": header}, *contents]
        raw = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rows).encode()
        digest = run(caller, path, "unused", "encode-mzt", input_bytes=raw).strip()
        run(codec, path, "--profile", "muzaiten")
        return path, digest, None

    def retired_sec(base=rev_2, rev=rev_2, **extra):
        return dict(kind="playlist", playlist=playlist_id, revision=rev, base_revision=base,
                    retired=True, name="Retired", **extra)

    template_ckpt = base_dir / "_template-ckpt"
    template_ckpt.mkdir(mode=0o700)
    template_app = Installation(base_dir / "_template-profile", template_ckpt)

    def make_private_tree(root_dir):
        for dir_path in (root_dir, *root_dir.rglob("*")):
            if dir_path.is_dir():
                dir_path.chmod(0o700)

    def new_app(label):
        ckpt = base_dir / f"{label}-ckpt"
        ckpt.mkdir(mode=0o700)
        prof = base_dir / f"{label}-profile"
        shutil.copytree(template_app.profile, prof, ignore=shutil.ignore_patterns("*.lock"))
        make_private_tree(prof)
        inst = Installation.__new__(Installation)
        inst.profile = prof
        inst.folder = ckpt
        inst.generation = template_app.generation
        inst.env = dict(os.environ, MUZAITEN_STATE_ROOT=str(prof), MUZAITEN_STORE_GENERATION=inst.generation)
        inst.retired = template_app.retired
        inst.active = template_app.active
        inst.current = template_app.current
        inst.saved = template_app.saved
        return inst

    def core_path(app):
        return app.profile / "data" / "generations" / app.generation / "core.sqlite"

    def imp(app, *chain, status=0):
        bases = [arg for path, _, _ in chain[:-1] for arg in ("--base", path)]
        return json.loads(run(ctl, "--json", "import", chain[-1][0], *bases, env=app.env, status=status))

    def read_state(db_path):
        with closing(sqlite3.connect(f"{db_path.as_uri()}?mode=ro", uri=True)) as db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            ret, raw_hdr = db.execute("SELECT retired, header FROM playlist WHERE playlist_rid=?", (rid,)).fetchone()
            places = [
                (oid, cur, place, decode_cbor(body))
                for oid, cur, place, body in db.execute(
                    "SELECT i.public_id, o.current, o.place, o.body FROM occurrence o "
                    "JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=? "
                    "ORDER BY o.current DESC, o.place, i.public_id",
                    (rid,),
                )
            ]
            history = [
                (kind, rec_id, decode_cbor(body))
                for kind, rec_id, body in db.execute(
                    "SELECT kind, record_id, body FROM playlist_history WHERE playlist_rid=? ORDER BY seq",
                    (rid,),
                )
            ]
            ext_targets = {
                target
                for (target,) in db.execute(
                    "SELECT ti.public_id FROM ext_about a JOIN identity ti ON ti.rid=a.target_rid"
                )
            }
            return bool(ret), decode_cbor(raw_hdr), places, history, ext_targets

    def restore_twice(app, label, summary=None):
        first_ckpt = summary if summary is not None else app.write()
        dest_1 = base_dir / f"{label}-restored-1"
        res_1 = restore_pair(app, first_ckpt, dest_1, f"op-{label}-1")
        gen_1 = res_1["installed"]["installation"]
        folder_1 = base_dir / f"{label}-rebackup"
        folder_1.mkdir(mode=0o700)
        re_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(dest_1), MUZAITEN_STORE_GENERATION=gen_1)
        re_ckpt = json.loads(run(ctl, "checkpoint", "advance", folder_1, env=re_env))
        dest_2 = base_dir / f"{label}-restored-2"
        re_tip = point(re_ckpt)
        res_2 = json.loads(run(
            ctl, "checkpoint", "restore", folder_1, *lineage(re_ckpt),
            re_tip["generation"], re_tip["sha256"], dest_2, f"op-{label}-2", "--own-library", env=re_env,
        ))
        gen_2 = res_2["installed"]["installation"]
        return [
            read_state(dest_1 / "data" / "generations" / gen_1 / "core.sqlite"),
            read_state(dest_2 / "data" / "generations" / gen_2 / "core.sqlite"),
        ]

    def assert_resolved_full_controls(state, label, *, expected_places, expected_sources,
                                      expected_occ_sources, expected_ver_source=src_a, expected_rev=rev_2):
        ret, header, places, history, _ = state
        assert ret is True and header["revision"] == expected_rev, (label, ret, header)
        ids = [oid for oid, _, _, _ in places]
        assert ids == expected_places, (label, ids, expected_places)
        sources = header.get("sources", [])
        assert sources == expected_sources, (label, sources, expected_sources)
        by_id = {oid: body for oid, _, _, body in places}
        for oid, expected_src in expected_occ_sources.items():
            assert sources[by_id[oid]["source"]["source"]] == expected_src, (label, oid, by_id[oid], sources)
        assert len(history) == 8, (label, len(history))
        ver1_body = history[0][2]
        ver2_body = history[1][2]
        rev1_body = history[2][2]
        rev2_body = history[3][2]
        traces = [body for kind, _, body in history if kind == "trace"]
        baseline_body = history[6][2]
        prop_body = history[7][2]
        assert [sources[i] for i in ver1_body["sources"]] == [expected_ver_source], (label, ver1_body, sources)
        assert [sources[i] for i in ver2_body["sources"]] == [expected_ver_source], (label, ver2_body, sources)
        assert [ids[i] for i in ver1_body["observed"]] == [occ_active, occ_former], (label, ver1_body, ids)
        assert [ids[i] for i in ver2_body["observed"]] == [occ_active], (label, ver2_body, ids)
        assert [ids[i] for i in rev1_body["order"]] == [occ_active, occ_former], (label, rev1_body, ids)
        assert ids[rev2_body["occurrence"]] == occ_former, (label, rev2_body, ids)
        assert {t["episodes"][0]["id"]: ids[t["occurrence"]] for t in traces} == {
            ep_1: occ_active, ep_2: occ_former
        }, (label, traces, ids)
        assert [ids[i] for i in baseline_body["order"]] == [occ_active, occ_former], (label, baseline_body, ids)
        assert ids[prop_body["changes"][0]["occurrence"]] == occ_former, (label, prop_body, ids)

    def strip_archive_manifest(app, summary):
        ns = app.directory(summary)
        files = app.files(summary)
        tip = point(summary)
        rows = [json.loads(line) for line in run(codec, "dump", *app.with_base(summary), "--profile", "muzaiten").splitlines()]
        stripped = []
        for row in rows:
            if "trailer" in row:
                continue
            if "ext" in row:
                ext = row["ext"]
                if ext["kind"] in ("org.muzaiten.recovery-section-archive/1",
                                   "org.muzaiten.recovery-historical-section/1"):
                    continue
                if ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                    ext = deepcopy(ext)
                    ext["value"].pop("snapshot", None)
                    row = {"ext": ext}
            stripped.append(row)
        payload = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in stripped).encode()
        new_sha = run(caller, files[-1], "unused", "encode-mlb", input_bytes=payload).strip()
        old_sha = tip["sha256"]
        manifest_path = ns / "current.cbor"
        raw_manifest = manifest_path.read_bytes()
        assert bytes.fromhex(old_sha) in raw_manifest
        manifest_path.write_bytes(raw_manifest.replace(bytes.fromhex(old_sha), bytes.fromhex(new_sha)))
        updated = deepcopy(summary)
        updated["segments"][-1]["sha256"] = new_sha
        assert app.verify(updated)["segments"] == updated["segments"]
        return updated

    # 1. Staged retirement with a retained referenced earlier occurrence remaps
    # history controls against the final canonical occurrence order and preserves
    # the retained occurrence's source entry across both restores.
    old_sec = {k: v for k, v in active_section.items() if k != "history"}
    old_sec.update(revision=rev_09, sources=[src_b])
    old_occ = deepcopy(full_controls[0])
    old_occ["occurrence"]["id"] = occ_old
    old_ext = {"ext": {"kind": "org.example.lin-old/1", "class": "personal", "about": [occ_old], "value": "old-note"}}
    seg_first = make_mlb("f1-first", 10, old_sec, [old_occ], shared=shared_rec)
    seg_second = make_mlb("f1-second", 11, dict(active_section, base_revision=rev_09),
                          full_controls, parents=[seg_first], shared=shared_all)
    seg_last = make_mlb("f1-last", 12, retired_sec(), parents=[seg_first, seg_second])

    f1_first = make_mlb("f1-ref-first", 13, old_sec, [old_occ], shared=[rec_row, old_ext])
    f1_second = make_mlb("f1-ref-second", 14, dict(active_section, base_revision=rev_09),
                         full_controls, parents=[f1_first], shared=shared_all)
    f1_last = make_mlb("f1-ref-last", 15, retired_sec(), parents=[f1_first, f1_second])

    staged_app = new_app("f1-staged")
    assert imp(staged_app, f1_first)["playlists"] == 1
    staged_tip = imp(staged_app, f1_first, f1_second, f1_last)
    assert staged_tip["playlists"] == 1 and staged_tip["proposals"] == 0, staged_tip
    for tag, st in [("live", read_state(core_path(staged_app))),
                    *zip(("r1", "r2"), restore_twice(staged_app, "f1-staged"))]:
        assert_resolved_full_controls(
            st, f"f1-staged-{tag}",
            expected_places=[occ_active, occ_old, occ_former],
            expected_sources=[src_a, src_b],
            expected_occ_sources={occ_active: src_a, occ_old: src_b, occ_former: src_a},
        )
    assert imp(staged_app, f1_first, f1_second, f1_last)["replayed"] is True

    # 2. Equal-revision retirement after an intervening reactivation applies
    # the intervening active section and source-table extension identically
    # across single, staged, and per-segment imports, and repeated retirement
    # with a prefix source extension also applies cleanly.
    thin_same_rev = {k: v for k, v in active_section.items() if k != "history"}
    thin_root = make_mlb("f2-thin-root", 20, thin_same_rev, full_controls[:1], shared=shared_rec)
    ret_1 = make_mlb("f2-ret-1", 21, retired_sec(), parents=[thin_root])
    revive = make_mlb("f2-revive", 22, dict(active_section, base_revision=rev_2),
                      full_controls, parents=[thin_root, ret_1], shared=shared_all)
    ret_2 = make_mlb("f2-ret-2", 23, retired_sec(sources=[src_a, src_b]),
                     parents=[thin_root, ret_1, revive])
    for route in ("single", "staged", "each"):
        r_app = new_app(f"f2-{route}")
        if route != "single":
            assert imp(r_app, thin_root, ret_1)["playlists"] == 1
        if route == "each":
            assert imp(r_app, thin_root, ret_1, revive)["playlists"] == 1
        out = imp(r_app, thin_root, ret_1, revive, ret_2)
        assert out["playlists"] == 1 and out["proposals"] == 0, (route, out)
        for tag, st in [("live", read_state(core_path(r_app))),
                        *zip(("r1", "r2"), restore_twice(r_app, f"f2-{route}"))]:
            assert_resolved_full_controls(
                st, f"f2-{route}-{tag}",
                expected_places=[occ_active, occ_former],
                expected_sources=[src_a, src_b],
                expected_occ_sources={occ_active: src_a, occ_former: src_a},
            )

    seg_last_ext = make_mlb("f2-again-ret", 24, retired_sec(sources=[src_a, src_b]),
                            parents=[seg_first, seg_second, seg_last])
    again_app = new_app("f2-again-step")
    assert imp(again_app, seg_first, seg_second, seg_last)["playlists"] == 1
    again_out = imp(again_app, seg_first, seg_second, seg_last, seg_last_ext)
    assert again_out["playlists"] == 1 and again_out["proposals"] == 0, again_out
    for tag, st in [("live", read_state(core_path(again_app))),
                    *zip(("r1", "r2"), restore_twice(again_app, "f2-again-step"))]:
        assert_resolved_full_controls(
            st, f"f2-again-{tag}",
            expected_places=[occ_active, occ_former],
            expected_sources=[src_a, src_b],
            expected_occ_sources={occ_active: src_a, occ_former: src_a},
        )

    # 3. A historyless active ancestor between an earlier full-history section
    # with targeted extensions and retirement retains the referenced history
    # bodies and former occurrence across both restores, including when source
    # tables differ, while refusing lossy active-only publication without prior
    # ancestor coverage.
    full_root = make_mlb("f3-full-root", 30, dict(active_section, sources=[src_b]),
                         full_controls, shared=shared_all)
    thin_next_sec = {k: v for k, v in active_section.items() if k != "history"}
    thin_next_sec.update(revision=rev_51, base_revision=rev_2, sources=[src_a])
    thin_next = make_mlb("f3-thin-next", 31, thin_next_sec, full_controls[:1], parents=[full_root])
    thin_final = make_mlb("f3-thin-final", 32, retired_sec(base=rev_51, rev=rev_51),
                          parents=[full_root, thin_next])

    for mode in ("single", "staged"):
        h_app = new_app(f"f3-{mode}")
        if mode == "staged":
            assert imp(h_app, full_root)["playlists"] == 1
            assert imp(h_app, full_root, thin_next)["playlists"] == 1
            # Publishing a fresh root while active and historyless preserves
            # superseded historical context from ops_portable_inert losslessly.
            active_hl_ck = h_app.write()
            assert active_hl_ck["published"] and len(active_hl_ck["segments"]) == 1
            for tag, st in zip(("hl-r1", "hl-r2"), restore_twice(h_app, "f3-active-hl", summary=active_hl_ck)):
                ret, hdr, places, hist, ext_targets = st
                assert ret is False and hdr["revision"] == rev_51 and hist == [], (tag, ret, hdr, hist)
                assert [p[0] for p in places] == [occ_active, occ_former], (tag, places)
                assert {occ_active, occ_former, ver_1, rev_1, prop_1, ep_1, ext_occ_id} <= ext_targets
        out = imp(h_app, full_root, thin_next, thin_final)
        assert out["playlists"] == 1 and out["proposals"] == 0, (mode, out)
        for tag, st in [("live", read_state(core_path(h_app))),
                        *zip(("r1", "r2"), restore_twice(h_app, f"f3-{mode}"))]:
            assert_resolved_full_controls(
                st, f"f3-{mode}-{tag}",
                expected_places=[occ_active, occ_former],
                expected_sources=[src_a, src_b],
                expected_occ_sources={occ_active: src_a, occ_former: src_b},
                expected_ver_source=src_b,
                expected_rev=rev_51,
            )
            assert {occ_active, occ_former, ver_1, rev_1, prop_1, ep_1, ext_occ_id} <= st[4], (mode, tag, st[4])

    # Negative control: deleting inert historical context leaves surviving
    # extension targets unbacked and refuses lossy fresh publication.
    missing_inert_app = new_app("f3-missing-inert")
    assert imp(missing_inert_app, full_root)["playlists"] == 1
    assert imp(missing_inert_app, full_root, thin_next)["playlists"] == 1
    with closing(sqlite3.connect(core_path(missing_inert_app))) as db:
        with db:
            db.execute("DELETE FROM ops_portable_inert")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    missing_inert_app.write(status=1, contains="Cannot publish checkpoint losslessly")

    # 4. Complete pre-manifest legacy archive whose retired header overwrote
    # concrete sources with source-b repairs its source table from the verified
    # active ancestor on own-library restore and preserves source-a across cycles.
    base_full = make_mlb("f4-full", 40, active_section, full_controls, shared=shared_all)
    base_retire = make_mlb("f4-retire", 41, retired_sec(), parents=[base_full])
    legacy_src_app = new_app("f4-legacy-src")
    assert imp(legacy_src_app, base_full)["playlists"] == 1
    assert legacy_src_app.write()["published"]
    assert imp(legacy_src_app, base_full, base_retire)["playlists"] == 1
    with closing(sqlite3.connect(core_path(legacy_src_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            raw_hdr = db.execute("SELECT header FROM playlist WHERE playlist_rid=?", (rid,)).fetchone()[0]
            assert b"source-a" in raw_hdr
            db.execute("UPDATE playlist SET header=? WHERE playlist_rid=?",
                       (raw_hdr.replace(b"source-a", b"source-b"), rid))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    seg2 = strip_archive_manifest(legacy_src_app, legacy_src_app.write())
    assert seg2["published"] and len(seg2["segments"]) == 2
    for tag, st in zip(("r1", "r2"), restore_twice(legacy_src_app, "f4-legacy-src", summary=seg2)):
        assert_resolved_full_controls(
            st, f"f4-{tag}",
            expected_places=[occ_active, occ_former],
            expected_sources=[src_a],
            expected_occ_sources={occ_active: src_a, occ_former: src_a},
        )

    # 5. Replaying an identical MLB import repairs a previously recorded rowless
    # retired store while preserving receipt idempotence once healthy.
    standalone_ret = make_mlb("f6-standalone-ret", 60, retired_sec())
    hdr_donor = new_app("f5-hdr-donor")
    assert imp(hdr_donor, standalone_ret)["playlists"] == 1
    with closing(sqlite3.connect(f"{core_path(hdr_donor).as_uri()}?mode=ro", uri=True)) as db:
        rowless_hdr_bytes = db.execute(
            "SELECT p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid WHERE i.public_id=?",
            (playlist_id,),
        ).fetchone()[0]
    replay_app = new_app("f5-rowless-replay")
    first_imp = imp(replay_app, base_full, base_retire)
    assert first_imp["playlists"] == 1 and not first_imp["replayed"], first_imp
    with closing(sqlite3.connect(core_path(replay_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            db.execute("DELETE FROM occurrence WHERE playlist_rid=?", (rid,))
            db.execute("DELETE FROM playlist_history WHERE playlist_rid=?", (rid,))
            db.execute("UPDATE playlist SET header=? WHERE playlist_rid=?", (rowless_hdr_bytes, rid))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    # Unrepaired rowless store with surviving extension targets refuses lossy backup.
    replay_app.write(status=1, contains="Cannot publish checkpoint losslessly")
    repaired = imp(replay_app, base_full, base_retire)
    assert repaired["playlists"] == 1 and repaired["proposals"] == 0 and repaired["replayed"] is False, repaired
    assert repaired["core_frontier"] > first_imp["core_frontier"], (repaired, first_imp)
    repeat_healthy = imp(replay_app, base_full, base_retire)
    assert repeat_healthy["replayed"] is True and repeat_healthy["core_frontier"] == repaired["core_frontier"], repeat_healthy
    for tag, st in [("live", read_state(core_path(replay_app))),
                    *zip(("r1", "r2"), restore_twice(replay_app, "f5-rowless-replay"))]:
        assert_resolved_full_controls(
            st, f"f5-{tag}",
            expected_places=[occ_active, occ_former],
            expected_sources=[src_a],
            expected_occ_sources={occ_active: src_a, occ_former: src_a},
        )

    # 6. Unlinked chains and broken base_revision preconditions never borrow
    # ancestor rows into an unrelated retirement or install a stale tip.
    other_occ = deepcopy(full_controls[0])
    other_occ["occurrence"]["id"] = occ_other
    other_active = make_mlb(
        "f6-other-active", 61,
        dict(kind="playlist", playlist=playlist_id, revision=rev_77, name="Other", sources=[src_c]),
        [other_occ], shared=shared_rec,
    )
    for label, base_rev in (("stale-base", rev_2), ("matched-base", rev_77)):
        other_tip = make_mlb(f"f6-other-tip-{label}", 62 if base_rev == rev_2 else 63,
                             retired_sec(base=base_rev), parents=[other_active])
        p_app = new_app(f"f6-{label}")
        assert imp(p_app, standalone_ret)["playlists"] == 1
        res = imp(p_app, other_active, other_tip)
        assert res["playlists"] == 0 and res["proposals"] == 1, (label, res)
        ret, header, places, history, _ = read_state(core_path(p_app))
        assert ret is True and header["revision"] == rev_2 and places == [] and history == [], (label, places, history)

    stale_tip = make_mlb("f6-stale-tip", 64, retired_sec(base=rev_99), parents=[seg_first, seg_second])
    for route, prior in (("fresh", ()), ("held-root", (seg_first,)), ("held-full", (seg_first, seg_second))):
        s_app = new_app(f"f6-stale-{route}")
        if prior:
            assert imp(s_app, *prior)["playlists"] == 1
        out = imp(s_app, seg_first, seg_second, stale_tip)
        assert out["proposals"] == 1, (route, out)
        ret, header, places, history, _ = read_state(core_path(s_app))
        assert ret is False, (route, ret, header)
        if route == "held-root":
            assert out["playlists"] == 0 and header["revision"] == rev_09 and [p[0] for p in places] == [occ_old]
        else:
            assert out["playlists"] == (1 if route == "fresh" else 0)
            assert header["revision"] == rev_2 and [p[0] for p in places] == [occ_active, occ_former] and len(history) == 8

    # 7. Partially archived occurrence sets with out-of-bounds control indices
    # are refused at capture and when backed by an authoritative archive
    # manifest, while pre-manifest legacy archives recover missing places from
    # a verified active ancestor when available and refuse restore otherwise.
    def drop_former_from_manifest(rows):
        remaining_entries = []
        out = []
        removed = 0
        for row in rows:
            ext = row.get("ext")
            if ext and ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                val = ext["value"]
                if val.get("record") == "former" and decode_cbor(bytes.fromhex(val["body"]["$bytes"])).get("id") == occ_former:
                    removed += 1
                    continue
                remaining_entries.append((val["record"], val["sequence"], bytes.fromhex(val["body"]["$bytes"])))
            out.append(row)
        assert removed == 1, removed
        new_snap = archive_snapshot_digest(remaining_entries)
        for row in out:
            ext = row.get("ext")
            if not ext:
                continue
            if ext["kind"] == "org.muzaiten.recovery-section-archive/1":
                ext["value"]["count"] = len(remaining_entries)
                ext["value"]["snapshot"] = new_snap
            elif ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                ext["value"]["snapshot"] = new_snap
        return out

    part_app = new_app("f7-partial-recover")
    assert imp(part_app, base_full)["playlists"] == 1
    assert part_app.write()["published"]
    assert imp(part_app, base_full, base_retire)["playlists"] == 1
    part_valid_seg2 = part_app.write()
    assert part_valid_seg2["published"] and len(part_valid_seg2["segments"]) == 2
    part_seg2_manifest = rewrite_tip(part_app, part_valid_seg2, drop_former_from_manifest)
    part_refused_dest = base_dir / "f7-manifest-refused"
    restore_pair(part_app, part_seg2_manifest, part_refused_dest, "op-f7-manifest-refuse",
                 status=1, contains="out of range")
    assert not (part_refused_dest / "data" / "generations").exists()
    part_seg2 = strip_archive_manifest(part_app, part_seg2_manifest)
    for tag, st in zip(("r1", "r2"), restore_twice(part_app, "f7-partial-recover", summary=part_seg2)):
        assert_resolved_full_controls(
            st, f"f7-recover-{tag}",
            expected_places=[occ_active, occ_former],
            expected_sources=[src_a],
            expected_occ_sources={occ_active: src_a, occ_former: src_a},
        )

    no_ext_full = make_mlb("f7-noext-full", 70, active_section, full_controls, shared=shared_rec)
    no_ext_ret = make_mlb("f7-noext-ret", 71, retired_sec(), parents=[no_ext_full])
    corrupt_app = new_app("f7-partial-refuse")
    assert imp(corrupt_app, no_ext_full, no_ext_ret)["playlists"] == 1
    corrupt_valid_root = corrupt_app.write()
    assert corrupt_valid_root["published"] and len(corrupt_valid_root["segments"]) == 1
    corrupt_tampered = rewrite_tip(corrupt_app, corrupt_valid_root, drop_former_from_manifest)
    refused_dest = base_dir / "f7-refused-restore"
    restore_pair(corrupt_app, corrupt_tampered, refused_dest, "op-f7-refuse", status=1,
                 contains="out of range")
    assert not (refused_dest / "data" / "generations").exists(), "Refused restore must not install a generation"
    with closing(sqlite3.connect(core_path(corrupt_app))) as db:
        with db:
            db.execute("DELETE FROM occurrence WHERE occurrence_rid=(SELECT rid FROM identity WHERE public_id=?)",
                       (occ_former,))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    corrupt_app.folder = base_dir / "f7-capture-refuse-ckpt"
    corrupt_app.folder.mkdir(mode=0o700)
    corrupt_app.write(status=1, contains="out of range")

    # 8. Active playlist updates retain History-referenced prior occurrences as
    # formers with preserved source context and remapped active controls, and
    # checkpoint publication refuses listens referencing unheld occurrences.
    thin_sec = {k: v for k, v in active_section.items() if k != "history"}
    rev_72 = make_id("revision", 72)
    rev_79 = make_id("revision", 79)
    rev_91 = make_id("revision", 91)

    listen_first = make_mlb("f8-listen-first", 80, thin_sec, full_controls[:1], shared=shared_rec)
    listen_next_occ = deepcopy(full_controls[0])
    listen_next_occ["occurrence"]["id"] = occ_other
    listen_next = make_mlb(
        "f8-listen-next", 81,
        dict(thin_sec, revision=rev_77, base_revision=rev_2, sources=[src_b]),
        [listen_next_occ], parents=[listen_first],
    )
    listen_app = new_app("f8-listen-active")
    assert imp(listen_app, listen_first)["playlists"] == 1
    listen_seed = listen_app.dump(listen_app.write())
    base_listen = next(r for r in records(listen_seed, "listen") if "occurrence" in r)
    observed_listen = dict(base_listen, id=make_id("listen", 33), occurrence=occ_active)
    listen_app.call("observe-listen", "heard-active-first", json.dumps(observed_listen))
    assert listen_app.write()["published"]
    assert imp(listen_app, listen_first, listen_next)["playlists"] == 1
    for mode in ("advance", "fresh"):
        if mode == "fresh":
            listen_app.folder = base_dir / "f8-listen-fresh"
            listen_app.folder.mkdir(mode=0o700)
        for tag, st in zip(("r1", "r2"), restore_twice(listen_app, f"f8-listen-{mode}")):
            ret, hdr, places, hist, _ = st
            assert ret is False and hdr["revision"] == rev_77, (mode, tag, ret, hdr)
            assert [p[0] for p in places] == [occ_other, occ_active], (mode, tag, places)
            assert places[0][1] == 1 and places[1][1] == 0, (mode, tag, places)
            assert hdr["sources"] == [src_b, src_a], (mode, tag, hdr)
            by_id = {oid: body for oid, _, _, body in places}
            assert hdr["sources"][by_id[occ_other]["source"]["source"]] == src_b
            assert hdr["sources"][by_id[occ_active]["source"]["source"]] == src_a
            assert hist == []

    # Active full-history update retaining an earlier listened occurrence that
    # sorts before an existing former remaps controls and exports cleanly.
    full_listen_app = new_app("f8-listen-full")
    assert imp(full_listen_app, seg_first)["playlists"] == 1
    fl_seed = full_listen_app.dump(full_listen_app.write())
    fl_base = next(r for r in records(fl_seed, "listen") if "occurrence" in r)
    full_listen_app.call("observe-listen", "heard-old-place",
                         json.dumps(dict(fl_base, id=make_id("listen", 39), occurrence=occ_old)))
    assert full_listen_app.write()["published"]
    seg_second_noext = make_mlb("f8-full-noext", 82, dict(active_section, base_revision=rev_09),
                                full_controls, parents=[seg_first], shared=shared_rec)
    assert imp(full_listen_app, seg_first, seg_second_noext)["playlists"] == 1
    fl_export = base_dir / "f8-listen-full-export.mzt"
    run(ctl, "export", "playlist", playlist_id, fl_export, env=full_listen_app.env)
    run(codec, fl_export, "--profile", "muzaiten")
    full_listen_app.folder = base_dir / "f8-listen-full-fresh"
    full_listen_app.folder.mkdir(mode=0o700)
    for tag, st in zip(("r1", "r2"), restore_twice(full_listen_app, "f8-listen-full")):
        ret, hdr, places, hist, _ = st
        ids = [oid for oid, _, _, _ in places]
        assert ret is False and ids == [occ_active, occ_old, occ_former], (tag, ids)
        assert hdr["sources"] == [src_a, src_b], (tag, hdr)
        by_id = {oid: body for oid, _, _, body in places}
        assert hdr["sources"][by_id[occ_old]["source"]["source"]] == src_b
        assert hdr["sources"][by_id[occ_active]["source"]["source"]] == src_a
        assert hdr["sources"][by_id[occ_former]["source"]["source"]] == src_a
        traces = [body for kind, _, body in hist if kind == "trace"]
        assert {t["episodes"][0]["id"]: ids[t["occurrence"]] for t in traces} == {ep_1: occ_active, ep_2: occ_former}

    # Negative control: a listen referencing an unheld occurrence refuses backup.
    unheld_app = new_app("f8-unheld-listen")
    unheld_seed = unheld_app.dump(unheld_app.write())
    unheld_base = next(r for r in records(unheld_seed, "listen") if "occurrence" in r)
    unheld_app.call("observe-listen", "heard-unheld",
                    json.dumps(dict(unheld_base, id=make_id("listen", 44), occurrence=make_id("occurrence", 999))))
    unheld_app.write(status=1, contains="absent from the checkpoint")

    # 9. A newer active revision that legitimately changes its source table
    # keeps that newer source table across retirement, checkpoint advance,
    # own-library restore, re-backup, and second restore.
    src_a_doc = make_mlb("f9-src-a", 90, thin_sec, full_controls[:1], shared=shared_rec)
    src_b_doc = make_mlb("f9-src-b", 91, dict(thin_sec, revision=rev_72, base_revision=rev_2, sources=[src_b]),
                         full_controls[:1], parents=[src_a_doc])
    src_b_ret = make_mlb("f9-src-b-ret", 92, retired_sec(base=rev_72, rev=rev_72), parents=[src_a_doc, src_b_doc])
    src_app = new_app("f9-newer-src")
    assert imp(src_app, src_a_doc)["playlists"] == 1
    assert src_app.write()["published"]
    assert imp(src_app, src_a_doc, src_b_doc)["playlists"] == 1
    assert imp(src_app, src_a_doc, src_b_doc, src_b_ret)["playlists"] == 1
    for tag, st in [("live", read_state(core_path(src_app))),
                    *zip(("r1", "r2"), restore_twice(src_app, "f9-newer-src"))]:
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_72 and hdr["sources"] == [src_b], (tag, hdr)
        assert [p[0] for p in places] == [occ_active] and hist == [], (tag, places, hist)
        assert hdr["sources"][places[0][3]["source"]["source"]] == src_b

    # 10. Pre-manifest legacy archives with dropped former occurrences that leave
    # control indices in-bounds are detected against the verified ancestor control
    # identities, recovered and remapped on restore, while contradictory legacy
    # control identities are refused.
    p10_full = make_mlb("f10-full", 100, active_section, full_controls, shared=shared_rec)
    p10_other_ext = {"ext": {"kind": "org.example.f10-other/1", "class": "personal", "about": [occ_other], "value": "other-note"}}
    p10_mid = make_mlb("f10-mid", 101, dict(thin_sec, revision=rev_77, base_revision=rev_2),
                       [listen_next_occ], parents=[p10_full], shared=[p10_other_ext])
    p10_again = make_mlb("f10-again", 102, dict(active_section, base_revision=rev_77),
                         full_controls, parents=[p10_full, p10_mid])
    p10_ret = make_mlb("f10-ret", 103, retired_sec(), parents=[p10_full, p10_mid, p10_again])
    inrange_app = new_app("f10-inrange")
    assert imp(inrange_app, p10_full)["playlists"] == 1
    assert inrange_app.write()["published"]
    assert imp(inrange_app, p10_full, p10_mid)["playlists"] == 1
    assert imp(inrange_app, p10_full, p10_mid, p10_again, p10_ret)["playlists"] == 1
    with closing(sqlite3.connect(core_path(inrange_app))) as db:
        with db:
            db.execute("DELETE FROM occurrence WHERE occurrence_rid=(SELECT rid FROM identity WHERE public_id=?)",
                       (occ_former,))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    inrange_seg2 = strip_archive_manifest(inrange_app, inrange_app.write())
    for tag, st in zip(("r1", "r2"), restore_twice(inrange_app, "f10-inrange", summary=inrange_seg2)):
        assert_resolved_full_controls(
            st, f"f10-inrange-{tag}",
            expected_places=[occ_active, occ_former, occ_other],
            expected_sources=[src_a],
            expected_occ_sources={occ_active: src_a, occ_former: src_a, occ_other: src_a},
        )

    decoy_app = new_app("f10-decoy")
    assert imp(decoy_app, no_ext_full)["playlists"] == 1
    assert decoy_app.write()["published"]
    assert imp(decoy_app, no_ext_full, no_ext_ret)["playlists"] == 1
    with closing(sqlite3.connect(core_path(decoy_app))) as db:
        with db:
            old_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (occ_former,)).fetchone()[0]
            old_row = db.execute("SELECT * FROM occurrence WHERE occurrence_rid=?", (old_rid,)).fetchone()
            db.execute("DELETE FROM occurrence WHERE occurrence_rid=?", (old_rid,))
            db.execute("INSERT OR IGNORE INTO identity(public_id, required_kind) VALUES(?, ?)", (occ_old, "occurrence"))
            decoy_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (occ_old,)).fetchone()[0]
            db.execute("INSERT INTO occurrence VALUES(?, ?, 0, NULL, ?, ?, ?, ?)",
                       (decoy_rid, old_row[1], old_row[4], old_row[5], old_row[6],
                        old_row[7].replace(occ_former.encode(), occ_old.encode())))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    decoy_seg2 = strip_archive_manifest(decoy_app, decoy_app.write())
    for tag, st in zip(("r1", "r2"), restore_twice(decoy_app, "f10-decoy", summary=decoy_seg2)):
        assert_resolved_full_controls(
            st, f"f10-decoy-{tag}",
            expected_places=[occ_active, occ_old, occ_former],
            expected_sources=[src_a],
            expected_occ_sources={occ_active: src_a, occ_old: src_a, occ_former: src_a},
        )

    contra_app = new_app("f10-contra")
    assert imp(contra_app, no_ext_full)["playlists"] == 1
    assert contra_app.write()["published"]
    assert imp(contra_app, no_ext_full, no_ext_ret)["playlists"] == 1
    with closing(sqlite3.connect(core_path(contra_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            trace_rows = db.execute(
                "SELECT seq, body FROM playlist_history WHERE playlist_rid=? AND kind='trace' ORDER BY seq",
                (rid,),
            ).fetchall()
            db.execute("UPDATE playlist_history SET body=? WHERE playlist_rid=? AND seq=?",
                       (trace_rows[0][1].replace(ep_1.encode(), ep_2.encode()), rid, trace_rows[0][0]))
            db.execute("UPDATE playlist_history SET body=? WHERE playlist_rid=? AND seq=?",
                       (trace_rows[1][1].replace(ep_2.encode(), ep_1.encode()), rid, trace_rows[1][0]))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    contra_seg2 = strip_archive_manifest(contra_app, contra_app.write())
    contra_dest = base_dir / "f10-contra-dest"
    restore_pair(contra_app, contra_seg2, contra_dest, "op-f10-contra", status=1, contains="disagree")
    assert not (contra_dest / "data" / "generations").exists()

    # 11. Legitimate empty retirement at a new revision stays empty across
    # checkpoint advance and restore, matching a fresh root, while direct
    # same-revision legacy rowless retirement still recovers its ancestor rows.
    empty_active = make_mlb("f11-empty-active", 110, dict(thin_sec, revision=rev_77, base_revision=rev_2),
                            parents=[src_a_doc])
    empty_ret = make_mlb("f11-empty-ret", 111, retired_sec(base=rev_77, rev=rev_77),
                         parents=[src_a_doc, empty_active])
    empty_app = new_app("f11-empty")
    assert imp(empty_app, src_a_doc)["playlists"] == 1
    assert empty_app.write()["published"]
    assert imp(empty_app, src_a_doc, empty_active)["playlists"] == 1
    assert imp(empty_app, src_a_doc, empty_active, empty_ret)["playlists"] == 1
    for tag, st in [("live", read_state(core_path(empty_app))),
                    *zip(("adv-r1", "adv-r2"), restore_twice(empty_app, "f11-empty-adv"))]:
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_77 and places == [] and hist == [], (tag, hdr, places, hist)
    empty_app.folder = base_dir / "f11-empty-fresh"
    empty_app.folder.mkdir(mode=0o700)
    for tag, st in zip(("fresh-r1", "fresh-r2"), restore_twice(empty_app, "f11-empty-fresh")):
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_77 and places == [] and hist == [], (tag, hdr, places, hist)

    direct_ret = make_mlb("f11-direct-ret", 112, retired_sec(), parents=[src_a_doc])
    legacy_empty_app = new_app("f11-legacy-direct")
    assert imp(legacy_empty_app, src_a_doc)["playlists"] == 1
    assert legacy_empty_app.write()["published"]
    assert imp(legacy_empty_app, src_a_doc, direct_ret)["playlists"] == 1
    with closing(sqlite3.connect(core_path(legacy_empty_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            db.execute("DELETE FROM occurrence WHERE playlist_rid=?", (rid,))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    legacy_empty_summary = strip_archive_manifest(legacy_empty_app, legacy_empty_app.write())
    for tag, st in zip(("r1", "r2"), restore_twice(legacy_empty_app, "f11-legacy-direct", summary=legacy_empty_summary)):
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_2 and [p[0] for p in places] == [occ_active] and hist == [], (tag, st)

    # 12. A historyless active section between a full-history root with
    # extensions and retirement (legacy archive or native local retirement)
    # preserves all referenced historical definitions for lossless re-backup.
    hl_mid = make_mlb("f12-hl-mid", 120, dict(thin_sec, revision=rev_79, base_revision=rev_2, sources=[src_b]),
                      full_controls[:1], parents=[base_full])
    hl_ret = make_mlb("f12-hl-ret", 121, retired_sec(base=rev_79, rev=rev_79), parents=[base_full, hl_mid])
    hl_donor = new_app("f12-hl-donor")
    hl_b_only = make_mlb("f12-hl-bonly", 122, dict(thin_sec, revision=rev_79, sources=[src_b]),
                         full_controls[:1], shared=shared_rec)
    hl_c_only = make_mlb("f12-hl-conly", 123, retired_sec(base=rev_79, rev=rev_79), parents=[hl_b_only])
    assert imp(hl_donor, hl_b_only)["playlists"] == 1
    with closing(sqlite3.connect(f"{core_path(hl_donor).as_uri()}?mode=ro", uri=True)) as db:
        b_active_hdr = db.execute(
            "SELECT p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid WHERE i.public_id=?",
            (playlist_id,),
        ).fetchone()[0]
    assert imp(hl_donor, hl_b_only, hl_c_only)["playlists"] == 1
    with closing(sqlite3.connect(f"{core_path(hl_donor).as_uri()}?mode=ro", uri=True)) as db:
        b_retired_hdr = db.execute(
            "SELECT p.header FROM playlist p JOIN identity i ON i.rid=p.playlist_rid WHERE i.public_id=?",
            (playlist_id,),
        ).fetchone()[0]

    hl_legacy_app = new_app("f12-hl-legacy")
    assert imp(hl_legacy_app, base_full)["playlists"] == 1
    assert hl_legacy_app.write()["published"]
    assert imp(hl_legacy_app, base_full, hl_mid)["playlists"] == 1
    with closing(sqlite3.connect(core_path(hl_legacy_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            db.execute("DELETE FROM occurrence WHERE occurrence_rid=(SELECT rid FROM identity WHERE public_id=?)",
                       (occ_former,))
            db.execute("UPDATE playlist SET header=? WHERE playlist_rid=?", (b_active_hdr, rid))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    assert hl_legacy_app.write()["published"]
    assert imp(hl_legacy_app, base_full, hl_mid, hl_ret)["playlists"] == 1
    with closing(sqlite3.connect(core_path(hl_legacy_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            db.execute("DELETE FROM playlist_history WHERE playlist_rid=?", (rid,))
            db.execute("DELETE FROM occurrence WHERE occurrence_rid=(SELECT rid FROM identity WHERE public_id=?)",
                       (occ_former,))
            db.execute("UPDATE playlist SET header=? WHERE playlist_rid=?", (b_retired_hdr, rid))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    hl_summary = strip_archive_manifest(hl_legacy_app, hl_legacy_app.write())
    assert hl_summary["published"] and len(hl_summary["segments"]) == 3
    for tag, st in zip(("r1", "r2"), restore_twice(hl_legacy_app, "f12-hl-legacy", summary=hl_summary)):
        assert_resolved_full_controls(
            st, f"f12-hl-legacy-{tag}",
            expected_places=[occ_active, occ_former],
            expected_sources=[src_b, src_a],
            expected_occ_sources={occ_active: src_b, occ_former: src_a},
            expected_ver_source=src_a,
            expected_rev=rev_79,
        )
        assert {occ_active, occ_former, ver_1, rev_1, prop_1, ep_1, ext_occ_id} <= st[4]

    local_mid = make_mlb("f12-local-mid", 124, dict(thin_sec, revision=rev_91, base_revision=rev_2),
                         full_controls[:1], parents=[base_full])
    local_ret_app = new_app("f12-local-ret")
    assert imp(local_ret_app, base_full)["playlists"] == 1
    assert local_ret_app.write()["published"]
    assert imp(local_ret_app, base_full, local_mid)["playlists"] == 1
    assert local_ret_app.write()["published"]
    local_ret_app.call("mutate", playlist_id)
    local_summary = local_ret_app.write()
    assert local_summary["published"] and len(local_summary["segments"]) == 3
    for tag, st in zip(("r1", "r2"), restore_twice(local_ret_app, "f12-local-ret", summary=local_summary)):
        ret, hdr, places, hist, ext_targets = st
        ids = [oid for oid, _, _, _ in places]
        assert ret is True and ids == [occ_active, occ_former], (tag, ret, ids)
        assert hdr["sources"] == [src_a] and len(hist) == 9, (tag, hdr, len(hist))
        traces = [body for kind, _, body in hist if kind == "trace"]
        assert {t["episodes"][0]["id"]: ids[t["occurrence"]] for t in traces} == {ep_1: occ_active, ep_2: occ_former}
        assert {occ_active, occ_former, ver_1, rev_1, prop_1, ep_1, ext_occ_id} <= ext_targets

    # 13. Extension targets stored inside a portable order proposal publish and
    # round-trip losslessly across fresh backup and restore cycles.
    prop_other = make_mlb("f13-other", 130, dict(thin_sec, revision=rev_77), [listen_next_occ], shared=shared_rec)
    prop_app = new_app("f13-proposal")
    assert imp(prop_app, prop_other)["playlists"] == 1
    prop_res = imp(prop_app, base_full)
    assert prop_res["playlists"] == 0 and prop_res["proposals"] == 1, prop_res
    prop_ckpt = prop_app.write()
    assert prop_ckpt["published"] and len(prop_ckpt["segments"]) == 1
    prop_dest_1 = base_dir / "f13-restored-1"
    prop_out_1 = restore_pair(prop_app, prop_ckpt, prop_dest_1, "op-f13-1")
    prop_gen_1 = prop_out_1["installed"]["installation"]
    prop_rebackup = base_dir / "f13-rebackup"
    prop_rebackup.mkdir(mode=0o700)
    prop_re_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(prop_dest_1), MUZAITEN_STORE_GENERATION=prop_gen_1)
    prop_reckpt = json.loads(run(ctl, "checkpoint", "advance", prop_rebackup, env=prop_re_env))
    prop_dest_2 = base_dir / "f13-restored-2"
    prop_re_tip = point(prop_reckpt)
    prop_out_2 = json.loads(run(
        ctl, "checkpoint", "restore", prop_rebackup, *lineage(prop_reckpt),
        prop_re_tip["generation"], prop_re_tip["sha256"],
        prop_dest_2, "op-f13-2", "--own-library", env=prop_re_env,
    ))
    prop_gen_2 = prop_out_2["installed"]["installation"]
    for label, db_path in [
        ("r1", prop_dest_1 / "data" / "generations" / prop_gen_1 / "core.sqlite"),
        ("r2", prop_dest_2 / "data" / "generations" / prop_gen_2 / "core.sqlite"),
    ]:
        with closing(sqlite3.connect(f"{db_path.as_uri()}?mode=ro", uri=True)) as db:
            kinds = db.execute(
                "SELECT kind, count(*) FROM ops_portable_proposal_record GROUP BY kind ORDER BY kind"
            ).fetchall()
            passages = db.execute("SELECT count(*) FROM ops_portable_extension_source").fetchone()[0]
            assert kinds == [
                ("baseline", 1), ("former", 1), ("occurrence", 1), ("proposal", 1),
                ("revision", 2), ("trace", 2), ("version", 2),
            ], (label, kinds)
            assert passages == 7, (label, passages)

    # 14. Intervening retirement source-table extensions fold identically across
    # single-command and staged imports when a subsequent retirement omits sources.
    ext_ret_1 = make_mlb("f14-ret-1", 140, retired_sec(sources=[src_a, src_b]), parents=[base_full])
    ext_ret_2 = make_mlb("f14-ret-2", 141, retired_sec(), parents=[base_full, ext_ret_1])
    for mode in ("together", "separate"):
        ext_app = new_app(f"f14-{mode}")
        if mode == "separate":
            assert imp(ext_app, base_full, ext_ret_1)["playlists"] == 1
        out = imp(ext_app, base_full, ext_ret_1, ext_ret_2)
        assert out["playlists"] == 1 and out["proposals"] == 0, (mode, out)
        for tag, st in [("live", read_state(core_path(ext_app))),
                        *zip(("r1", "r2"), restore_twice(ext_app, f"f14-{mode}"))]:
            assert_resolved_full_controls(
                st, f"f14-{mode}-{tag}",
                expected_places=[occ_active, occ_former],
                expected_sources=[src_a, src_b],
                expected_occ_sources={occ_active: src_a, occ_former: src_a},
            )

    # 15. Replaying a healthy empty retirement receipt performs zero writes and
    # leaves both Core and History frontiers and SQLite data_version unchanged.
    empty_replay_app = new_app("f15-empty-replay")
    first_empty = imp(empty_replay_app, src_a_doc, empty_active, empty_ret)
    assert first_empty["playlists"] == 1 and first_empty["replayed"] is False, first_empty
    with closing(sqlite3.connect(f"{core_path(empty_replay_app).as_uri()}?mode=ro", uri=True)) as cdb, \
         closing(sqlite3.connect(f"{core_path(empty_replay_app).with_name('history.sqlite').as_uri()}?mode=ro", uri=True)) as hdb:
        before_dv = [
            cdb.execute("PRAGMA data_version").fetchone()[0],
            hdb.execute("PRAGMA data_version").fetchone()[0],
        ]
        for attempt in range(3):
            rep = imp(empty_replay_app, src_a_doc, empty_active, empty_ret)
            assert rep["replayed"] is True and rep["core_frontier"] == first_empty["core_frontier"], (attempt, rep)
        after_dv = [
            cdb.execute("PRAGMA data_version").fetchone()[0],
            hdb.execute("PRAGMA data_version").fetchone()[0],
        ]
        assert before_dv == after_dv, (before_dv, after_dv)

    # 16. Proposal-only occurrences and fallback-only listens whose held former
    # was deleted cannot satisfy checkpoint listen witnesses.
    def observe_occ(app, occ_id, listen_num):
        seed_rows = app.dump(app.write())
        base_l = next(r for r in records(seed_rows, "listen") if "occurrence" in r)
        app.call("observe-listen", f"heard-{listen_num}",
                 json.dumps(dict(base_l, id=make_id("listen", listen_num), occurrence=occ_id)))

    prop_listen_app = new_app("f16-proposal-listen")
    assert imp(prop_listen_app, prop_other)["playlists"] == 1
    assert imp(prop_listen_app, base_full)["proposals"] == 1
    observe_occ(prop_listen_app, occ_active, 555)
    prop_listen_app.folder = base_dir / "f16-proposal-fresh"
    prop_listen_app.folder.mkdir(mode=0o700)
    prop_listen_app.write(status=1, contains="absent from the checkpoint")

    orphan_fb_a = make_mlb("f16-fb-a", 160, thin_sec, full_controls[:1], shared=shared_rec)
    orphan_fb_b = make_mlb("f16-fb-b", 161, dict(thin_sec, revision=rev_72, base_revision=rev_2, sources=[src_b]),
                           [listen_next_occ], parents=[orphan_fb_a])
    orphan_fb_app = new_app("f16-orphan-fb")
    assert imp(orphan_fb_app, orphan_fb_a)["playlists"] == 1
    observe_occ(orphan_fb_app, occ_active, 556)
    assert imp(orphan_fb_app, orphan_fb_a, orphan_fb_b)["playlists"] == 1
    orphan_fb_app.folder = base_dir / "f16-fb-root"
    orphan_fb_app.folder.mkdir(mode=0o700)
    orphan_fb_ck = orphan_fb_app.write()
    orphan_fb_dest = base_dir / "f16-fb-restored"
    orphan_fb_gen = restore_pair(orphan_fb_app, orphan_fb_ck, orphan_fb_dest, "op-f16-fb")["installed"]["installation"]
    orphan_fb_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(orphan_fb_dest), MUZAITEN_STORE_GENERATION=orphan_fb_gen)
    with closing(sqlite3.connect(orphan_fb_dest / "data" / "generations" / orphan_fb_gen / "history.sqlite")) as hdb:
        assert hdb.execute(
            "SELECT occurrence FROM history_recovery_occurrence WHERE listen=?", (make_id("listen", 556),)
        ).fetchone() == (occ_active,)
    with closing(sqlite3.connect(orphan_fb_dest / "data" / "generations" / orphan_fb_gen / "core.sqlite")) as cdb:
        with cdb:
            cdb.execute("DELETE FROM occurrence WHERE occurrence_rid=(SELECT rid FROM identity WHERE public_id=?)",
                        (occ_active,))
        cdb.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    orphan_fb_out = base_dir / "f16-fb-missing"
    orphan_fb_out.mkdir(mode=0o700)
    run(ctl, "checkpoint", "advance", orphan_fb_out, env=orphan_fb_env, status=1, contains="absent from the checkpoint")

    # 17. Unchanged Version rows with numeric source index 0 do not overwrite a
    # newer verified revision's source table on own-library restore.
    srcver_root = make_mlb("f17-root", 170, active_section, full_controls, shared=shared_rec)
    srcver_ctrls = deepcopy(full_controls)
    srcver_ctrls.insert(6, {"revision": {"id": rev_72, "cause": "reorder", "sort": "org.example.manual", "order": [[0, 1]]}})
    srcver_next = make_mlb("f17-next", 171, dict(active_section, revision=rev_72, base_revision=rev_2, sources=[src_b]),
                           srcver_ctrls, parents=[srcver_root])
    srcver_ret = make_mlb("f17-ret", 172, retired_sec(base=rev_72, rev=rev_72), parents=[srcver_root, srcver_next])
    srcver_app = new_app("f17-srcver")
    assert imp(srcver_app, srcver_root)["playlists"] == 1
    assert srcver_app.write()["published"]
    assert imp(srcver_app, srcver_root, srcver_next)["playlists"] == 1
    assert imp(srcver_app, srcver_root, srcver_next, srcver_ret)["playlists"] == 1
    for tag, st in [("live", read_state(core_path(srcver_app))),
                    *zip(("r1", "r2"), restore_twice(srcver_app, "f17-srcver"))]:
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_72 and hdr["sources"] == [src_b] and len(hist) == 9, (tag, hdr, len(hist))
        assert [p[0] for p in places] == [occ_active, occ_former], (tag, places)
        for oid, _, _, body in places:
            assert hdr["sources"][body["source"]["source"]] == src_b, (tag, oid, body, hdr)

    # 18. Returning active private former bodies across an ABA source-index cycle
    # (1 -> 0 -> 1) emit authoritative manifests and restore with the right source.
    rev_73 = make_id("revision", 73)
    rev_74 = make_id("revision", 74)
    aba_a = make_mlb("f18-a", 180, thin_sec, full_controls[:1], shared=shared_rec)
    aba_1 = make_mlb("f18-1", 181, dict(thin_sec, revision=rev_72, base_revision=rev_2, sources=[src_b]),
                     [listen_next_occ], parents=[aba_a])
    aba_2 = make_mlb("f18-2", 182, dict(thin_sec, revision=rev_73, base_revision=rev_72, sources=[src_a]),
                     [listen_next_occ], parents=[aba_a, aba_1])
    aba_3 = make_mlb("f18-3", 183, dict(thin_sec, revision=rev_74, base_revision=rev_73, sources=[src_b]),
                     [listen_next_occ], parents=[aba_a, aba_1, aba_2])
    aba_app = new_app("f18-aba")
    assert imp(aba_app, aba_a)["playlists"] == 1
    observe_occ(aba_app, occ_active, 557)
    aba_app.folder = base_dir / "f18-aba-root"
    aba_app.folder.mkdir(mode=0o700)
    aba_ck = None
    for step_idx, chain in enumerate([(aba_a, aba_1), (aba_a, aba_1, aba_2), (aba_a, aba_1, aba_2, aba_3)], 1):
        assert imp(aba_app, *chain)["playlists"] == 1
        aba_ck = aba_app.write()
        assert aba_ck["published"] and len(aba_ck["segments"]) == step_idx
    for tag, st in [("live", read_state(core_path(aba_app))),
                    *zip(("r1", "r2"), restore_twice(aba_app, "f18-aba", summary=aba_ck))]:
        ret, hdr, places, hist, _ = st
        assert ret is False and hdr["revision"] == rev_74 and hist == [], (tag, ret, hdr, hist)
        assert [p[0] for p in places] == [occ_other, occ_active], (tag, places)
        by_id = {oid: body for oid, _, _, body in places}
        assert hdr["sources"][by_id[occ_other]["source"]["source"]] == src_b, (tag, by_id, hdr)
        assert hdr["sources"][by_id[occ_active]["source"]["source"]] == src_a, (tag, by_id, hdr)
    aba_compact = aba_app.write("compact")
    assert aba_compact["published"] and len(aba_compact["segments"]) == 1
    for tag, st in zip(("c1", "c2"), restore_twice(aba_app, "f18-aba-compact", summary=aba_compact)):
        _, hdr, places, _, _ = st
        by_id = {oid: body for oid, _, _, body in places}
        assert hdr["sources"][by_id[occ_active]["source"]["source"]] == src_a, (tag, by_id, hdr)

    # 19. Promoting a listened private former to a standard former in a newer
    # full-history section supersedes the older private archive snapshot.
    former_occ_only = deepcopy(full_controls[0])
    former_occ_only["occurrence"]["id"] = occ_former
    af_first = make_mlb("f19-first", 190, dict(thin_sec, revision=rev_09, sources=[src_b]),
                        [former_occ_only], shared=shared_rec)
    af_mid = make_mlb("f19-mid", 191, dict(thin_sec, revision=rev_51, base_revision=rev_09, sources=[src_a]),
                      full_controls[:1], parents=[af_first])
    af_full = make_mlb("f19-full", 192, dict(active_section, base_revision=rev_51, sources=[src_a, src_c]),
                       full_controls, parents=[af_first, af_mid])
    af_app = new_app("f19-active-former-promote")
    assert imp(af_app, af_first)["playlists"] == 1
    observe_occ(af_app, occ_former, 558)
    assert imp(af_app, af_first, af_mid)["playlists"] == 1
    af_app.folder = base_dir / "f19-private-root"
    af_app.folder.mkdir(mode=0o700)
    assert af_app.write()["published"]
    assert imp(af_app, af_first, af_mid, af_full)["playlists"] == 1
    af_ck = af_app.write()
    assert af_ck["published"] and len(af_ck["segments"]) == 2
    for tag, st in [("live", read_state(core_path(af_app))),
                    *zip(("r1", "r2"), restore_twice(af_app, "f19-promote", summary=af_ck))]:
        ret, hdr, places, hist, _ = st
        assert ret is False and hdr["revision"] == rev_2 and hdr["sources"] == [src_a, src_c], (tag, ret, hdr)
        assert [p[0] for p in places] == [occ_active, occ_former] and len(hist) == 8, (tag, places, len(hist))
        for oid, _, _, body in places:
            assert hdr["sources"][body["source"]["source"]] == src_a, (tag, oid, body, hdr)

    # 20. Two separate retired snapshots with different current place-0
    # occurrences do not combine on restore.
    tworet_a = make_mlb("f20-a", 200, thin_sec, full_controls[:1], shared=shared_rec)
    tworet_r1 = make_mlb("f20-r1", 201, retired_sec(), parents=[tworet_a])
    tworet_n = make_mlb("f20-n", 202, dict(thin_sec, revision=rev_77, base_revision=rev_2, sources=[src_b]),
                        [listen_next_occ], parents=[tworet_a, tworet_r1])
    tworet_r2 = make_mlb("f20-r2", 203, retired_sec(base=rev_77, rev=rev_77), parents=[tworet_a, tworet_r1, tworet_n])
    tworet_app = new_app("f20-tworet")
    assert imp(tworet_app, tworet_a, tworet_r1)["playlists"] == 1
    assert tworet_app.write()["published"]
    assert imp(tworet_app, tworet_a, tworet_r1, tworet_n)["playlists"] == 1
    assert imp(tworet_app, tworet_a, tworet_r1, tworet_n, tworet_r2)["playlists"] == 1
    tworet_ck = tworet_app.write()
    assert tworet_ck["published"] and len(tworet_ck["segments"]) == 2
    for tag, st in [("live", read_state(core_path(tworet_app))),
                    *zip(("r1", "r2"), restore_twice(tworet_app, "f20-tworet", summary=tworet_ck))]:
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_77 and hdr["sources"] == [src_b], (tag, ret, hdr)
        assert [(oid, cur, pl) for oid, cur, pl, _ in places] == [(occ_other, 1, 0)] and hist == [], (tag, places, hist)

    # 21. Batched active import resolves retained former body and source from
    # the newest applicable staged predecessor, matching per-segment import.
    batch_a = make_mlb("f21-a", 210, thin_sec, full_controls[:1], shared=shared_rec)
    batch_b = make_mlb("f21-b", 211, dict(thin_sec, revision=rev_72, base_revision=rev_2, sources=[src_b]),
                       full_controls[:1], parents=[batch_a])
    batch_c = make_mlb("f21-c", 212, dict(thin_sec, revision=rev_77, base_revision=rev_72, sources=[src_c]),
                       [listen_next_occ], parents=[batch_a, batch_b])
    for mode in ("staged", "each"):
        b_app = new_app(f"f21-{mode}")
        assert imp(b_app, batch_a)["playlists"] == 1
        observe_occ(b_app, occ_active, 559 if mode == "staged" else 560)
        if mode == "each":
            assert imp(b_app, batch_a, batch_b)["playlists"] == 1
        assert imp(b_app, batch_a, batch_b, batch_c)["playlists"] == 1
        for tag, st in [("live", read_state(core_path(b_app))),
                        *zip(("r1", "r2"), restore_twice(b_app, f"f21-{mode}"))]:
            ret, hdr, places, hist, _ = st
            assert ret is False and hdr["revision"] == rev_77 and hist == [], (mode, tag, ret, hdr)
            assert [p[0] for p in places] == [occ_other, occ_active], (mode, tag, places)
            by_id = {oid: body for oid, _, _, body in places}
            assert hdr["sources"][by_id[occ_other]["source"]["source"]] == src_c, (mode, tag, by_id, hdr)
            assert hdr["sources"][by_id[occ_active]["source"]["source"]] == src_b, (mode, tag, by_id, hdr)

    # 22. Same-revision history refinement remaps incoming controls against
    # extra retained private formers already present in canonical place order.
    ref_first = make_mlb("f22-first", 220, dict(thin_sec, revision=rev_09, sources=[src_a]),
                         [old_occ], shared=shared_rec)
    ref_thin = make_mlb("f22-thin", 221, dict(thin_sec, revision=rev_2, base_revision=rev_09, sources=[src_a]),
                        full_controls[:1], parents=[ref_first])
    ref_full = make_mlb("f22-full", 222, active_section, full_controls, shared=shared_rec)
    ref_app = new_app("f22-refine")
    assert imp(ref_app, ref_first)["playlists"] == 1
    observe_occ(ref_app, occ_old, 561)
    assert imp(ref_app, ref_first, ref_thin)["playlists"] == 1
    ref_out = imp(ref_app, ref_full)
    assert ref_out["playlists"] == 1 and ref_out["proposals"] == 0, ref_out
    ref_app.folder = base_dir / "f22-refine-fresh"
    ref_app.folder.mkdir(mode=0o700)
    for tag, st in [("live", read_state(core_path(ref_app))),
                    *zip(("r1", "r2"), restore_twice(ref_app, "f22-refine"))]:
        ret, hdr, places, hist, _ = st
        ids = [p[0] for p in places]
        assert ret is False and hdr["revision"] == rev_2 and ids == [occ_active, occ_old, occ_former], (tag, ret, hdr, ids)
        assert len(hist) == 8, (tag, len(hist))
        traces = [body for kind, _, body in hist if kind == "trace"]
        assert {t["episodes"][0]["id"]: ids[t["occurrence"]] for t in traces} == {
            ep_1: occ_active, ep_2: occ_former
        }, (tag, traces, ids)

    # 23. Intentionally empty retirements at the same revision (both directly
    # and across retirement + reactivation) stay empty across advanced and fresh restores.
    same_a = make_mlb("f23-a", 230, thin_sec, full_controls[:1], shared=shared_rec)
    same_empty = make_mlb("f23-empty", 231, dict(thin_sec, base_revision=rev_2), parents=[same_a])
    same_ret = make_mlb("f23-ret", 232, retired_sec(), parents=[same_a, same_empty])
    same_app = new_app("f23-same")
    assert imp(same_app, same_a)["playlists"] == 1
    assert same_app.write()["published"]
    assert imp(same_app, same_a, same_empty)["playlists"] == 1
    assert imp(same_app, same_a, same_empty, same_ret)["playlists"] == 1
    for tag, st in [("live", read_state(core_path(same_app))),
                    *zip(("adv-r1", "adv-r2"), restore_twice(same_app, "f23-same-adv"))]:
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_2 and places == [] and hist == [], (tag, hdr, places, hist)
    same_app.folder = base_dir / "f23-same-fresh"
    same_app.folder.mkdir(mode=0o700)
    for tag, st in zip(("fresh-r1", "fresh-r2"), restore_twice(same_app, "f23-same-fresh")):
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_2 and places == [] and hist == [], (tag, hdr, places, hist)

    same4_ret1 = make_mlb("f23-4-ret1", 233, retired_sec(), parents=[same_a])
    same4_empty = make_mlb("f23-4-empty", 234, dict(thin_sec, base_revision=rev_2), parents=[same_a, same4_ret1])
    same4_ret2 = make_mlb("f23-4-ret2", 235, retired_sec(), parents=[same_a, same4_ret1, same4_empty])
    same4_app = new_app("f23-same4")
    assert imp(same4_app, same_a)["playlists"] == 1
    assert same4_app.write()["published"]
    assert imp(same4_app, same_a, same4_ret1)["playlists"] == 1
    assert imp(same4_app, same_a, same4_ret1, same4_empty)["playlists"] == 1
    assert imp(same4_app, same_a, same4_ret1, same4_empty, same4_ret2)["playlists"] == 1
    for tag, st in [("live", read_state(core_path(same4_app))),
                    *zip(("adv-r1", "adv-r2"), restore_twice(same4_app, "f23-same4-adv"))]:
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_2 and places == [] and hist == [], (tag, hdr, places, hist)

    # 24. Batching an empty active successor with its retirement applies the
    # same retention rule as active admission, dropping unreferenced formers.
    eb_a = make_mlb("f24-a", 240, thin_sec, full_controls[:1], shared=shared_rec)
    eb_b = make_mlb("f24-b", 241, dict(thin_sec, revision=rev_77, base_revision=rev_2, sources=[src_b]), parents=[eb_a])
    eb_c = make_mlb("f24-c", 242, retired_sec(base=rev_77, rev=rev_77), parents=[eb_a, eb_b])
    for mode in ("single", "held", "each"):
        eb_app = new_app(f"f24-{mode}")
        if mode != "single":
            assert imp(eb_app, eb_a)["playlists"] == 1
        if mode == "each":
            assert imp(eb_app, eb_a, eb_b)["playlists"] == 1
        assert imp(eb_app, eb_a, eb_b, eb_c)["playlists"] == 1
        for tag, st in [("live", read_state(core_path(eb_app))),
                        *zip(("r1", "r2"), restore_twice(eb_app, f"f24-{mode}"))]:
            ret, hdr, places, hist, _ = st
            assert ret is True and hdr["revision"] == rev_77 and hdr["sources"] == [src_b], (mode, tag, hdr)
            assert places == [] and hist == [], (mode, tag, places, hist)

    # 25. Two distinct full histories separated by a historyless active section
    # preserve earlier extension targets via historical section contexts across
    # own-library restore, fresh re-backup, and second restore.
    def shift_history_ids(value):
        if isinstance(value, dict):
            return {k: shift_history_ids(v) for k, v in value.items()}
        if isinstance(value, list):
            return [shift_history_ids(v) for v in value]
        if isinstance(value, str) and any(value.startswith(p + "_") for p in ("version", "revision", "proposal", "episode")):
            prefix, digits = value.split("_")
            return make_id(prefix, 100 + int(digits))
        return value

    th_first = make_mlb("f25-first", 250, active_section, full_controls, shared=shared_all)
    th_mid = make_mlb("f25-mid", 251, dict(thin_sec, revision=rev_77, base_revision=rev_2, sources=[src_a]),
                      full_controls[:1], parents=[th_first])
    th_ctrls_2 = shift_history_ids(deepcopy(full_controls))
    th_rev_2 = th_ctrls_2[5]["revision"]["id"]
    th_latest = make_mlb("f25-latest", 252, dict(active_section, revision=th_rev_2, base_revision=rev_77),
                         th_ctrls_2, parents=[th_first, th_mid])
    th_end = make_mlb("f25-end", 253, retired_sec(base=th_rev_2, rev=th_rev_2), parents=[th_first, th_mid, th_latest])
    th_app = new_app("f25-twohist")
    assert imp(th_app, th_first)["playlists"] == 1 and th_app.write()["published"]
    assert imp(th_app, th_first, th_mid)["playlists"] == 1 and th_app.write()["published"]
    assert imp(th_app, th_first, th_mid, th_latest)["playlists"] == 1 and th_app.write()["published"]
    assert imp(th_app, th_first, th_mid, th_latest, th_end)["playlists"] == 1
    th_ck = th_app.write()
    assert th_ck["published"] and len(th_app.verify(th_ck)["segments"]) == 4
    for tag, st in zip(("r1", "r2"), restore_twice(th_app, "f25-twohist", summary=th_ck)):
        ret, hdr, places, hist, ext_targets = st
        assert ret is True and hdr["revision"] == th_rev_2 and len(hist) == 8, (tag, ret, hdr, len(hist))
        assert [p[0] for p in places] == [occ_active, occ_former], (tag, places)
        assert {occ_active, occ_former, ver_1, rev_1, prop_1, ep_1, ext_occ_id} <= ext_targets, (tag, ext_targets)
    # Confirm the second restored generation (from a standalone 1-segment rebackup)
    # also re-backs up losslessly via recovery-historical-section/1.
    th_dest_2 = base_dir / "f25-twohist-restored-2"
    th_gen_2 = next(p.name for p in (th_dest_2 / "data" / "generations").iterdir() if p.is_dir())
    th_rebackup_3 = base_dir / "f25-twohist-rebackup-3"
    th_rebackup_3.mkdir(mode=0o700)
    th_env_2 = dict(os.environ, MUZAITEN_STATE_ROOT=str(th_dest_2), MUZAITEN_STORE_GENERATION=th_gen_2)
    th_ck_3 = json.loads(run(ctl, "checkpoint", "advance", th_rebackup_3, env=th_env_2))
    assert th_ck_3["published"] and len(th_ck_3["segments"]) == 1

    # 26. Native reorder of a full-history playlist with a retained private
    # former assigns dense playlist_history sequence numbers without colliding.
    reord_ctrls = deepcopy(full_controls)
    reord_ctrls[2]["version"]["observed"] = [0, 1, 2]
    reord_ctrls[3]["version"]["observed"] = [0, 1]
    reord_ctrls[4]["revision"]["order"] = [0, 1, 2]
    reord_ctrls[5]["revision"].update(occurrence=2, order=[[0, 2]])
    reord_ctrls[7]["trace"]["occurrence"] = 2
    reord_ctrls[8]["baseline"]["order"] = [0, 1, 2]
    reord_ctrls[9]["proposal"]["changes"][0]["occurrence"] = 2
    reord_ctrls.insert(7, {"trace": {"occurrence": 1, "episodes": [{"id": make_id("episode", 111), "version": 0}]}})
    reord_ctrls.insert(1, deepcopy(listen_next_occ))
    reord_base = make_mlb("f26-base", 260, dict(thin_sec, revision=rev_09, sources=[src_a]), [old_occ], shared=shared_rec)
    reord_full = make_mlb("f26-full", 261, dict(active_section, base_revision=rev_09),
                          reord_ctrls, parents=[reord_base], shared=shared_rec)
    for mode in ("ordinary", "retained"):
        r_app = new_app(f"f26-{mode}")
        assert imp(r_app, reord_base)["playlists"] == 1
        if mode == "retained":
            observe_occ(r_app, occ_old, 562)
        assert imp(r_app, reord_base, reord_full)["playlists"] == 1
        r_app.call("reorder-playlist", f"reord-{mode}", playlist_id, occ_other, occ_active)
        r_export = base_dir / f"f26-{mode}.mzt"
        run(ctl, "export", "playlist", playlist_id, r_export, env=r_app.env)
        run(codec, r_export, "--profile", "muzaiten")
        r_app.folder = base_dir / f"f26-{mode}-fresh"
        r_app.folder.mkdir(mode=0o700)
        expected_ids = [occ_other, occ_active, occ_former] if mode == "ordinary" else [occ_other, occ_active, occ_old, occ_former]
        for tag, st in [("live", read_state(core_path(r_app))),
                        *zip(("r1", "r2"), restore_twice(r_app, f"f26-{mode}"))]:
            ret, hdr, places, hist, _ = st
            ids = [p[0] for p in places]
            assert ret is False and ids == expected_ids and len(hist) == 10, (mode, tag, ret, ids, len(hist))
            traces = [body for kind, _, body in hist if kind == "trace"]
            assert {t["episodes"][0]["id"]: ids[t["occurrence"]] for t in traces} == {
                ep_1: occ_active, make_id("episode", 111): occ_other, ep_2: occ_former
            }, (mode, tag, traces, ids)

    # 27. Nonempty manifest-backed retired snapshots at the same revision keep
    # exact manifest membership across multi-segment advances (both with same
    # and changed source tables), leaving separately referenced earlier
    # histories strictly in ops_portable_inert.
    for idx, (label, succ_src) in enumerate((("src-a", src_a), ("src-b", src_b))):
        m_root = make_mlb(f"f27-root-{label}", 270 + idx, active_section, full_controls, shared=shared_rec)
        m_hl = make_mlb(
            f"f27-hl-{label}", 272 + idx,
            dict(thin_sec, revision=rev_2, base_revision=rev_2, sources=[succ_src]),
            [listen_next_occ], parents=[m_root],
        )
        m_ret = make_mlb(
            f"f27-ret-{label}", 274 + idx,
            retired_sec(base=rev_2, rev=rev_2), parents=[m_root, m_hl],
        )
        m_app = new_app(f"f27-{label}")
        assert imp(m_app, m_root)["playlists"] == 1
        assert m_app.write()["published"]
        assert imp(m_app, m_root, m_hl)["playlists"] == 1
        assert imp(m_app, m_root, m_hl, m_ret)["playlists"] == 1
        # Two-segment advance restore + re-backup restore.
        adv_summary = m_app.write()
        assert adv_summary["published"] and len(adv_summary["segments"]) == 2
        for tag, st in [("live", read_state(core_path(m_app))),
                        *zip(("adv-r1", "adv-r2"), restore_twice(m_app, f"f27-{label}-adv", summary=adv_summary))]:
            ret, hdr, places, hist, _ = st
            assert ret is True and hdr["revision"] == rev_2 and hdr["sources"] == [succ_src], (label, tag, ret, hdr)
            assert [(oid, cur, pl) for oid, cur, pl, _ in places] == [(occ_other, 1, 0)], (label, tag, places)
            assert hist == [], (label, tag, hist)
            assert hdr["sources"][places[0][3]["source"]["source"]] == succ_src, (label, tag, places, hdr)
        # Fresh root must match the two-segment advance identically.
        m_app.folder = base_dir / f"f27-{label}-fresh"
        m_app.folder.mkdir(mode=0o700)
        for tag, st in zip(("fresh-r1", "fresh-r2"), restore_twice(m_app, f"f27-{label}-fresh")):
            ret, hdr, places, hist, _ = st
            assert ret is True and hdr["revision"] == rev_2 and hdr["sources"] == [succ_src], (label, tag, ret, hdr)
            assert [(oid, cur, pl) for oid, cur, pl, _ in places] == [(occ_other, 1, 0)], (label, tag, places)
            assert hist == [], (label, tag, hist)

    # Separately referenced earlier history at source A stays strictly in
    # ops_portable_inert when a nonempty manifest-backed retirement holds a
    # distinct historyless successor at source B across a two-segment advance.
    m_ext_prop = {"ext": {"kind": "org.example.f27-prop/1", "class": "personal", "about": [prop_1], "value": "p"}}
    m_ext_root = make_mlb("f27-ext-root", 276, active_section, full_controls, shared=[rec_row, m_ext_prop])
    m_ext_hl = make_mlb("f27-ext-hl", 277, dict(thin_sec, revision=rev_2, base_revision=rev_2, sources=[src_b]),
                        [listen_next_occ], parents=[m_ext_root])
    m_ext_app = new_app("f27-ext-inert")
    assert imp(m_ext_app, m_ext_root)["playlists"] == 1
    assert m_ext_app.write()["published"]
    assert imp(m_ext_app, m_ext_root, m_ext_hl)["playlists"] == 1
    # Retire via native update so the playlist holds only occ_other + its own
    # orders revision while prop_1 remains strictly in ops_portable_inert.
    m_ext_app.call("retire-playlist", playlist_id)
    with closing(sqlite3.connect(core_path(m_ext_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            # Strip any merged controls to simulate a nonempty manifest-backed
            # retired snapshot with only occ_other at source B and 0 controls.
            db.execute("DELETE FROM playlist_history WHERE playlist_rid=?", (rid,))
            db.execute(
                "DELETE FROM occurrence WHERE playlist_rid=? AND occurrence_rid<>(SELECT rid FROM identity WHERE public_id=?)",
                (rid, occ_other),
            )
            raw_hdr = db.execute("SELECT header FROM playlist WHERE playlist_rid=?", (rid,)).fetchone()[0]
            assert b"source-b" in raw_hdr
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    m_ext_adv = m_ext_app.write()
    assert m_ext_adv["published"] and len(m_ext_adv["segments"]) == 2
    for tag, st in zip(("adv-r1", "adv-r2"), restore_twice(m_ext_app, "f27-ext-inert", summary=m_ext_adv)):
        ret, hdr, places, hist, ext_targets = st
        assert ret is True and [(oid, cur, pl) for oid, cur, pl, _ in places] == [(occ_other, 1, 0)], (tag, ret, places)
        assert hist == [] and prop_1 in ext_targets, (tag, hist, ext_targets)
        assert hdr["sources"][places[0][3]["source"]["source"]] == src_b, (tag, hdr, places)

    # 28. Batched retirement resolves each retained occurrence's body and source
    # from its newest applicable predecessor rather than letting an older
    # referenced history section preclaim occurrence IDs.
    ver_only_ext = {"ext": {"kind": "org.example.f28-ver/1", "class": "personal", "about": [ver_1], "value": "ver"}}
    b28_a = make_mlb("f28-a", 280, active_section, full_controls, shared=[rec_row, ver_only_ext])
    b28_b = make_mlb("f28-b", 281, dict(thin_sec, revision=rev_72, base_revision=rev_2, sources=[src_b]),
                     full_controls[:1], parents=[b28_a])
    b28_c = make_mlb("f28-c", 282, dict(thin_sec, revision=rev_77, base_revision=rev_72, sources=[src_c]),
                     parents=[b28_a, b28_b])
    b28_ret = make_mlb("f28-ret", 283, retired_sec(base=rev_77, rev=rev_77), parents=[b28_a, b28_b, b28_c])
    for mode_idx, mode in enumerate(("each", "batch-c-ret", "batch-all-after-a")):
        app28 = new_app(f"f28-{mode}")
        assert imp(app28, b28_a)["playlists"] == 1
        observe_occ(app28, occ_active, 570 + mode_idx)
        if mode == "each":
            assert imp(app28, b28_a, b28_b)["playlists"] == 1
            assert imp(app28, b28_a, b28_b, b28_c)["playlists"] == 1
            assert imp(app28, b28_a, b28_b, b28_c, b28_ret)["playlists"] == 1
        elif mode == "batch-c-ret":
            assert imp(app28, b28_a, b28_b)["playlists"] == 1
            assert imp(app28, b28_a, b28_b, b28_c, b28_ret)["playlists"] == 1
        else:
            assert imp(app28, b28_a, b28_b, b28_c, b28_ret)["playlists"] == 1
        app28.folder = base_dir / f"f28-{mode}-fresh"
        app28.folder.mkdir(mode=0o700)
        for tag, st in [("live", read_state(core_path(app28))),
                        *zip(("r1", "r2"), restore_twice(app28, f"f28-{mode}"))]:
            assert_resolved_full_controls(
                st, f"f28-{mode}-{tag}",
                expected_places=[occ_former, occ_active],
                expected_sources=[src_c, src_b, src_a],
                expected_occ_sources={occ_active: src_b, occ_former: src_a},
                expected_ver_source=src_a,
                expected_rev=rev_77,
            )

    # 29. A historical section with a dangling proposal version coordinate is
    # refused at both fresh capture and own-library restore.
    prop_only_ext = {"ext": {"kind": "org.example.f29-prop/1", "class": "personal", "about": [prop_1], "value": "prop"}}
    h29_full = make_mlb("f29-full", 290, active_section, full_controls, shared=[rec_row, prop_only_ext])
    h29_hl = make_mlb("f29-hl", 291, dict(thin_sec, revision=rev_77, base_revision=rev_2, sources=[src_a]),
                      [listen_next_occ], parents=[h29_full])
    h29_capture_app = new_app("f29-capture")
    assert imp(h29_capture_app, h29_full)["playlists"] == 1
    assert imp(h29_capture_app, h29_full, h29_hl)["playlists"] == 1
    with closing(sqlite3.connect(core_path(h29_capture_app))) as db:
        with db:
            ver_rows = db.execute(
                "SELECT digest, seq, body FROM ops_portable_inert WHERE kind='version' ORDER BY seq"
            ).fetchall()
            target_row = next(r for r in ver_rows if ver_2.encode() in r[2])
            db.execute("DELETE FROM ops_portable_inert WHERE digest=? AND seq=?", (target_row[0], target_row[1]))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    h29_capture_app.write(status=1, contains="out of range")

    h29_restore_app = new_app("f29-restore")
    assert imp(h29_restore_app, h29_full)["playlists"] == 1
    assert imp(h29_restore_app, h29_full, h29_hl)["playlists"] == 1
    h29_ckpt = h29_restore_app.write()
    assert h29_ckpt["published"] and len(h29_ckpt["segments"]) == 1
    h29_rows = [json.loads(line) for line in run(
        codec, "dump", *h29_restore_app.with_base(h29_ckpt), "--profile", "muzaiten"
    ).splitlines()]
    h29_tampered = []
    removed_ver2 = False
    for row in h29_rows:
        if "trailer" in row:
            continue
        if "ext" in row and row["ext"]["kind"] == "org.muzaiten.recovery-historical-section/1":
            val = row["ext"]["value"]
            if val.get("record") == "version" and val.get("body", {}).get("id") == ver_2:
                removed_ver2 = True
                continue
        h29_tampered.append(row)
    assert removed_ver2, "Expected version 31 in recovery-historical-section/1"
    h29_payload = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in h29_tampered).encode()
    h29_files = h29_restore_app.files(h29_ckpt)
    h29_new_sha = run(caller, h29_files[-1], "unused", "encode-mlb", input_bytes=h29_payload).strip()
    h29_old_sha = point(h29_ckpt)["sha256"]
    h29_manifest = h29_restore_app.directory(h29_ckpt) / "current.cbor"
    h29_manifest.write_bytes(h29_manifest.read_bytes().replace(bytes.fromhex(h29_old_sha), bytes.fromhex(h29_new_sha)))
    h29_ckpt["segments"][-1]["sha256"] = h29_new_sha
    assert h29_restore_app.verify(h29_ckpt)["segments"] == h29_ckpt["segments"]
    h29_dest = base_dir / "f29-restore-refused"
    restore_pair(h29_restore_app, h29_ckpt, h29_dest, "op-f29-refuse", status=1, contains="out of range")
    assert not (h29_dest / "data" / "generations").exists()

    # 30. Same-revision full disclosure refines a historyless playlist even when
    # a retained private former appended an extra source suffix to held.sources.
    f30_first = make_mlb("f30-first", 300, dict(thin_sec, revision=rev_09, sources=[src_b]),
                         [old_occ], shared=shared_rec)
    f30_thin = make_mlb("f30-thin", 301, dict(thin_sec, revision=rev_2, base_revision=rev_09, sources=[src_a]),
                        full_controls[:1], parents=[f30_first])
    f30_full = make_mlb("f30-full", 302, active_section, full_controls, shared=shared_rec)
    f30_app = new_app("f30-refine-src-suffix")
    assert imp(f30_app, f30_first)["playlists"] == 1
    observe_occ(f30_app, occ_old, 575)
    assert imp(f30_app, f30_first, f30_thin)["playlists"] == 1
    f30_out = imp(f30_app, f30_full)
    assert f30_out["playlists"] == 1 and f30_out["proposals"] == 0, f30_out
    f30_export = base_dir / "f30-export.mzt"
    run(ctl, "export", "playlist", playlist_id, f30_export, env=f30_app.env)
    run(codec, f30_export, "--profile", "muzaiten")
    f30_dumped = [json.loads(line) for line in run(codec, "dump", f30_export, "--profile", "muzaiten").splitlines()]
    assert len([r for r in f30_dumped if "version" in r]) == 2, f30_dumped
    f30_app.folder = base_dir / "f30-fresh"
    f30_app.folder.mkdir(mode=0o700)
    for tag, st in [("live", read_state(core_path(f30_app))),
                    *zip(("r1", "r2"), restore_twice(f30_app, "f30-refine-src-suffix"))]:
        ret, hdr, places, hist, _ = st
        ids = [p[0] for p in places]
        assert ret is False and hdr["revision"] == rev_2 and hdr["sources"] == [src_a, src_b], (tag, ret, hdr)
        assert ids == [occ_active, occ_old, occ_former] and len(hist) == 8, (tag, ids, len(hist))
        by_id = {oid: body for oid, _, _, body in places}
        assert hdr["sources"][by_id[occ_active]["source"]["source"]] == src_a
        assert hdr["sources"][by_id[occ_old]["source"]["source"]] == src_b
        assert hdr["sources"][by_id[occ_former]["source"]["source"]] == src_a
        traces = [body for kind, _, body in hist if kind == "trace"]
        assert {t["episodes"][0]["id"]: ids[t["occurrence"]] for t in traces} == {ep_1: occ_active, ep_2: occ_former}

    # 31. An unrelated retained private former does not make a compatible
    # orders-only section appear to compete with its same-revision full disclosure.
    orders_controls = [
        deepcopy(full_controls[0]),
        deepcopy(full_controls[1]),
        {"revision": {"id": rev_1, "cause": "snapshot", "order": [0, 1]}},
        {"revision": {"id": rev_2, "cause": "remove", "order": [[0, 1]], "occurrence": 1}},
    ]
    for label, old_src in (("same-src", src_a), ("extra-src", src_b)):
        num_base = 310 if label == "same-src" else 315
        f31_first = make_mlb(f"f31-first-{label}", num_base, dict(thin_sec, revision=rev_09, sources=[old_src]),
                             [old_occ], shared=shared_rec)
        f31_orders = make_mlb(
            f"f31-orders-{label}", num_base + 1,
            dict(active_section, history="orders", base_revision=rev_09, sources=[src_a]),
            orders_controls, parents=[f31_first],
        )
        f31_full = make_mlb(f"f31-full-{label}", num_base + 2, active_section, full_controls, shared=shared_rec)
        f31_app = new_app(f"f31-{label}")
        assert imp(f31_app, f31_first)["playlists"] == 1
        observe_occ(f31_app, occ_old, 576 if label == "same-src" else 577)
        assert imp(f31_app, f31_first, f31_orders)["playlists"] == 1
        f31_out = imp(f31_app, f31_full)
        assert f31_out["playlists"] == 1 and f31_out["proposals"] == 0, (label, f31_out)
        f31_export = base_dir / f"f31-export-{label}.mzt"
        run(ctl, "export", "playlist", playlist_id, f31_export, env=f31_app.env)
        run(codec, f31_export, "--profile", "muzaiten")
        f31_dumped = [json.loads(line) for line in run(codec, "dump", f31_export, "--profile", "muzaiten").splitlines()]
        assert len([r for r in f31_dumped if "version" in r]) == 2, (label, f31_dumped)
        f31_app.folder = base_dir / f"f31-fresh-{label}"
        f31_app.folder.mkdir(mode=0o700)
        expected_srcs = [src_a] if label == "same-src" else [src_a, src_b]
        for tag, st in [("live", read_state(core_path(f31_app))),
                        *zip(("r1", "r2"), restore_twice(f31_app, f"f31-{label}"))]:
            ret, hdr, places, hist, _ = st
            ids = [p[0] for p in places]
            assert ret is False and hdr["revision"] == rev_2 and hdr["sources"] == expected_srcs, (label, tag, hdr)
            assert ids == [occ_active, occ_old, occ_former] and len(hist) == 8, (label, tag, ids, len(hist))
            traces = [body for kind, _, body in hist if kind == "trace"]
            assert {t["episodes"][0]["id"]: ids[t["occurrence"]] for t in traces} == {ep_1: occ_active, ep_2: occ_former}

    # 32. Valid same-revision anonymous baseline change ([0,1] -> [0]) before
    # retirement restores cleanly across both two-segment advance and fresh root.
    b32_root = make_mlb("f32-root", 320, active_section, full_controls, shared=shared_rec)
    b32_ctrls = deepcopy(full_controls)
    b32_ctrls[8]["baseline"]["order"] = [0]
    b32_desc = make_mlb("f32-desc", 321, dict(active_section, base_revision=rev_2), b32_ctrls, parents=[b32_root])
    b32_ret = make_mlb("f32-ret", 322, retired_sec(base=rev_2, rev=rev_2), parents=[b32_root, b32_desc])
    b32_app = new_app("f32-baseline")
    assert imp(b32_app, b32_root)["playlists"] == 1
    assert b32_app.write()["published"]
    assert imp(b32_app, b32_root, b32_desc)["playlists"] == 1
    assert imp(b32_app, b32_root, b32_desc, b32_ret)["playlists"] == 1
    b32_adv = b32_app.write()
    assert b32_adv["published"] and len(b32_adv["segments"]) == 2
    for tag, st in [("live", read_state(core_path(b32_app))),
                    *zip(("adv-r1", "adv-r2"), restore_twice(b32_app, "f32-adv", summary=b32_adv))]:
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_2 and [p[0] for p in places] == [occ_active, occ_former], (tag, ret, hdr, places)
        assert len(hist) == 8 and hist[6][0] == "baseline" and hist[6][2]["order"] == [0], (tag, hist)
    b32_app.folder = base_dir / "f32-fresh"
    b32_app.folder.mkdir(mode=0o700)
    for tag, st in zip(("fresh-r1", "fresh-r2"), restore_twice(b32_app, "f32-fresh")):
        ret, hdr, places, hist, _ = st
        assert ret is True and hdr["revision"] == rev_2 and [p[0] for p in places] == [occ_active, occ_former], (tag, ret, hdr, places)
        assert len(hist) == 8 and hist[6][0] == "baseline" and hist[6][2]["order"] == [0], (tag, hist)

    # 33. Own-library restore refuses a checkpoint whose portable extension
    # passage lacks its target (single historical proposal row removed, all
    # historical envelopes removed, or a chained extension target removed).
    p33_ext_prop = {"ext": {"id": make_id("ext", 330), "kind": "org.example.f33-prop/1",
                            "class": "personal", "about": [prop_1], "value": "prop-note"}}
    p33_ext_chain = {"ext": {"kind": "org.example.f33-chain/1", "class": "personal",
                             "about": [make_id("ext", 330)], "value": "chain-note"}}
    p33_full = make_mlb("f33-full", 330, active_section, full_controls, shared=[rec_row, p33_ext_chain, p33_ext_prop])
    p33_hl = make_mlb("f33-hl", 331, dict(thin_sec, revision=rev_77, base_revision=rev_2, sources=[src_a]),
                      [listen_next_occ], parents=[p33_full])
    for mode in ("drop-proposal-row", "drop-all-historical", "drop-chained-ext"):
        p33_app = new_app(f"f33-{mode}")
        assert imp(p33_app, p33_full)["playlists"] == 1
        assert imp(p33_app, p33_full, p33_hl)["playlists"] == 1
        p33_ckpt = p33_app.write()
        assert p33_ckpt["published"] and len(p33_ckpt["segments"]) == 1

        def strip_target(rows, current_mode=mode):
            out = []
            removed = 0
            for row in rows:
                ext = row.get("ext")
                if ext and ext["kind"] == "org.muzaiten.recovery-historical-section/1":
                    if current_mode == "drop-all-historical":
                        removed += 1
                        continue
                    if current_mode == "drop-proposal-row" and ext["value"].get("record") == "proposal":
                        removed += 1
                        continue
                if current_mode == "drop-chained-ext" and ext:
                    if ext.get("id") == make_id("ext", 330):
                        removed += 1
                        continue
                    if (ext["kind"] == "org.muzaiten.recovery-portable-passage/1"
                            and ext["value"].get("body", {}).get("id") == make_id("ext", 330)):
                        removed += 1
                        continue
                out.append(row)
            assert removed > 0, (current_mode, removed)
            return out

        tampered_ckpt = rewrite_tip(p33_app, p33_ckpt, strip_target)
        p33_dest = base_dir / f"f33-{mode}-refused"
        restore_pair(p33_app, tampered_ckpt, p33_dest, f"op-f33-{mode}",
                     status=1, contains="absent from the checkpoint")
        assert not (p33_dest / "data" / "generations").exists(), (mode, "must not install generation")

    # 34. A historical trace whose episode opens at a version that never observed
    # its occurrence is rejected with HIST-EPISODE at capture and restore.
    def mutate_former_trace_version(raw_cbor: bytes) -> bytes:
        # In the two-version fixture, former trace has {"episodes":[{"closed":1,"id":...,"version":0}],"occurrence":1}.
        needle = b"version\x00"
        assert needle in raw_cbor, raw_cbor
        return raw_cbor.replace(needle, b"version\x01", 1)

    h34_capture_app = new_app("f34-hist-capture")
    assert imp(h34_capture_app, h29_full)["playlists"] == 1
    assert imp(h34_capture_app, h29_full, h29_hl)["playlists"] == 1
    with closing(sqlite3.connect(core_path(h34_capture_app))) as db:
        with db:
            trace_rows = db.execute(
                "SELECT digest, seq, body FROM ops_portable_inert WHERE kind='trace' ORDER BY seq"
            ).fetchall()
            former_trace = next(r for r in trace_rows if ep_2.encode() in r[2])
            db.execute("UPDATE ops_portable_inert SET body=? WHERE digest=? AND seq=?",
                       (mutate_former_trace_version(former_trace[2]), former_trace[0], former_trace[1]))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    h34_capture_app.write(status=1, contains="HIST-EPISODE")

    h34_restore_app = new_app("f34-hist-restore")
    assert imp(h34_restore_app, h29_full)["playlists"] == 1
    assert imp(h34_restore_app, h29_full, h29_hl)["playlists"] == 1
    h34_ckpt = h34_restore_app.write()

    def mutate_hist_trace(rows):
        changed = False
        for row in rows:
            ext = row.get("ext")
            if (ext and ext["kind"] == "org.muzaiten.recovery-historical-section/1"
                    and ext["value"].get("record") == "trace"
                    and ext["value"]["body"].get("occurrence") == 1):
                ext["value"]["body"]["episodes"][0]["version"] = 1
                changed = True
        assert changed
        return rows

    h34_tampered = rewrite_tip(h34_restore_app, h34_ckpt, mutate_hist_trace)
    h34_dest = base_dir / "f34-hist-restore-refused"
    restore_pair(h34_restore_app, h34_tampered, h34_dest, "op-f34-hist", status=1, contains="HIST-EPISODE")
    assert not (h34_dest / "data" / "generations").exists()

    h34_ret_app = new_app("f34-ret-capture-refuse")
    assert imp(h34_ret_app, no_ext_full, no_ext_ret)["playlists"] == 1
    with closing(sqlite3.connect(core_path(h34_ret_app))) as db:
        with db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            trace_rows = db.execute(
                "SELECT seq, body FROM playlist_history WHERE playlist_rid=? AND kind='trace' ORDER BY seq",
                (rid,),
            ).fetchall()
            former_trace = next(r for r in trace_rows if ep_2.encode() in r[1])
            db.execute("UPDATE playlist_history SET body=? WHERE playlist_rid=? AND seq=?",
                       (mutate_former_trace_version(former_trace[1]), rid, former_trace[0]))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    h34_ret_app.write(status=1, contains="HIST-EPISODE")

    h34_ret_restore_app = new_app("f34-ret-restore-refuse")
    assert imp(h34_ret_restore_app, no_ext_full, no_ext_ret)["playlists"] == 1
    h34_ret_valid = h34_ret_restore_app.write()

    def mutate_retired_trace(rows):
        entries = []
        changed = False
        for row in rows:
            ext = row.get("ext")
            if ext and ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                val = ext["value"]
                raw_body = bytes.fromhex(val["body"]["$bytes"])
                if val.get("record") == "trace" and ep_2.encode() in raw_body:
                    raw_body = mutate_former_trace_version(raw_body)
                    val["body"]["$bytes"] = raw_body.hex()
                    changed = True
                entries.append((val["record"], val["sequence"], raw_body))
        assert changed
        new_snap = archive_snapshot_digest(entries)
        for row in rows:
            ext = row.get("ext")
            if not ext:
                continue
            if ext["kind"] == "org.muzaiten.recovery-section-archive/1":
                ext["value"]["snapshot"] = new_snap
            elif ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                ext["value"]["snapshot"] = new_snap
        return rows

    h34_ret_tampered = rewrite_tip(h34_ret_restore_app, h34_ret_valid, mutate_retired_trace)
    h34_ret_dest = base_dir / "f34-ret-restore-refused"
    restore_pair(h34_ret_restore_app, h34_ret_tampered, h34_ret_dest, "op-f34-ret", status=1, contains="HIST-EPISODE")
    assert not (h34_ret_dest / "data" / "generations").exists()
    inspect_lone_core(h34_ret_restore_app, h34_ret_tampered, "f34-ret-tampered", status=1, contains="HIST-EPISODE")

    # 35. Refining a historyless playlist with an identical two-slot source table
    # (or prefix / higher-multiplicity source table) preserves distinct source
    # slot coordinates instead of collapsing equal entries to slot 0.
    dup_ctrls = deepcopy(full_controls)
    dup_ctrls[1]["former"]["source"]["source"] = 1
    dup_ctrls[2]["version"]["sources"] = [0, 1]
    dup_ctrls[3]["version"]["sources"] = [0, 1]
    dup_full_sec = dict(active_section, sources=[src_a, src_a])
    dup_thin_sec = {k: v for k, v in dup_full_sec.items() if k != "history"}
    dup_full_doc = make_mlb("f35-dup-full", 350, dup_full_sec, dup_ctrls, shared=shared_rec)
    dup_thin_doc = make_mlb("f35-dup-thin", 351, dup_thin_sec, dup_ctrls[:1], shared=shared_rec)

    for mode in ("direct", "refine-equal", "refine-higher-mult"):
        d_app = new_app(f"f35-{mode}")
        if mode == "refine-equal":
            assert imp(d_app, dup_thin_doc)["playlists"] == 1
        elif mode == "refine-higher-mult":
            dup_one_doc = make_mlb("f35-dup-one", 352, dict(dup_thin_sec, sources=[src_a]),
                                   dup_ctrls[:1], shared=shared_rec)
            assert imp(d_app, dup_one_doc)["playlists"] == 1
        d_out = imp(d_app, dup_full_doc)
        assert d_out["playlists"] == 1 and d_out["proposals"] == 0, (mode, d_out)
        d_export = base_dir / f"f35-{mode}.mzt"
        run(ctl, "export", "playlist", playlist_id, d_export, env=d_app.env)
        run(codec, d_export, "--profile", "muzaiten")
        d_dumped = [json.loads(line) for line in run(codec, "dump", d_export, "--profile", "muzaiten").splitlines()]
        assert d_dumped[0]["header"]["sources"] == [src_a, src_a], (mode, d_dumped[0])
        versions = [r["version"]["sources"] for r in d_dumped if "version" in r]
        assert versions == [[0, 1], [0, 1]], (mode, versions)
        formers = [r["former"]["source"]["source"] for r in d_dumped if "former" in r]
        assert formers == [1], (mode, formers)

    # Also verify prefix preservation when a retained private former appends a
    # third distinct source entry ([src_a, src_a, src_b]).
    dup_priv_first = make_mlb("f35-priv-first", 353, dict(thin_sec, revision=rev_09, sources=[src_b]),
                              [old_occ], shared=shared_rec)
    dup_priv_thin = make_mlb("f35-priv-thin", 354, dict(dup_thin_sec, base_revision=rev_09),
                             dup_ctrls[:1], parents=[dup_priv_first])
    dp_app = new_app("f35-refine-prefix")
    assert imp(dp_app, dup_priv_first)["playlists"] == 1
    observe_occ(dp_app, occ_old, 580)
    assert imp(dp_app, dup_priv_first, dup_priv_thin)["playlists"] == 1
    dp_out = imp(dp_app, dup_full_doc)
    assert dp_out["playlists"] == 1 and dp_out["proposals"] == 0, dp_out
    dp_export = base_dir / "f35-refine-prefix.mzt"
    run(ctl, "export", "playlist", playlist_id, dp_export, env=dp_app.env)
    run(codec, dp_export, "--profile", "muzaiten")
    dp_dumped = [json.loads(line) for line in run(codec, "dump", dp_export, "--profile", "muzaiten").splitlines()]
    assert dp_dumped[0]["header"]["sources"] == [src_a, src_a, src_b], dp_dumped[0]
    assert [r["version"]["sources"] for r in dp_dumped if "version" in r] == [[0, 1], [0, 1]], dp_dumped
    assert [r["former"]["source"]["source"] for r in dp_dumped if "former" in r] == [1], dp_dumped

    # 36. Valid private MHM imports with extensions referencing a selected listen
    # and an external playlist or external occurrence advance, verify, restore
    # twice, inspect at_cut, and preserve the external identifiers, while missing
    # targets required by MHM are still refused.
    mhm_listener = make_id("listener", 360)
    mhm_history = make_id("history", 360)
    mhm_listen = make_id("listen", 360)
    mhm_rec = make_id("recording", 360)
    mhm_ext_playlist = make_id("playlist", 9360)
    mhm_ext_occ = make_id("occurrence", 9360)
    mhm_base_rows = [
        {"recording": {"id": mhm_rec, "title": "MHM Track"}},
        {"history": {"id": mhm_history, "listener": mhm_listener, "kind": "native"}},
        {"listen": {
            "id": mhm_listen, "history": mhm_history,
            "origin": "origin_00000000000000000000000001",
            "at": {"utc": 1000, "anchor": "start", "precision": "millisecond"},
            "recording": mhm_rec, "witness": "native-player",
        }},
    ]
    for label, ext_target, num in (
        ("ext-playlist", mhm_ext_playlist, 360),
        ("ext-occurrence", mhm_ext_occ, 361),
    ):
        mhm_ext_row = {"ext": {
            "id": make_id("ext", num),
            "kind": f"org.example.mhm-{label}/1",
            "class": "personal",
            "about": [mhm_listen, ext_target],
            "value": f"note-{label}",
        }}
        mhm_doc = make_mhm(f"f36-{label}", num, mhm_listener, mhm_history, [*mhm_base_rows, mhm_ext_row])
        mhm_app = new_app(f"f36-{label}")
        mhm_imp = imp(mhm_app, mhm_doc)
        assert mhm_imp["listens"] == 1 and mhm_imp["playlists"] == 0, (label, mhm_imp)
        mhm_ckpt = mhm_app.write()
        assert mhm_ckpt["published"] and len(mhm_ckpt["segments"]) == 1, (label, mhm_ckpt)
        assert mhm_app.verify(mhm_ckpt)["segments"] == mhm_ckpt["segments"]
        mhm_surv = inspect_lone_core(mhm_app, mhm_ckpt, f"f36-{label}")
        assert mhm_surv["relation"] == "at_cut" and mhm_surv["changes"] == [], (label, mhm_surv)

        mhm_dest_1 = base_dir / f"f36-{label}-restored-1"
        mhm_res_1 = restore_pair(mhm_app, mhm_ckpt, mhm_dest_1, f"op-f36-{label}-1")
        mhm_gen_1 = mhm_res_1["installed"]["installation"]
        mhm_rebackup = base_dir / f"f36-{label}-rebackup"
        mhm_rebackup.mkdir(mode=0o700)
        mhm_re_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(mhm_dest_1), MUZAITEN_STORE_GENERATION=mhm_gen_1)
        mhm_reckpt = json.loads(run(ctl, "checkpoint", "advance", mhm_rebackup, env=mhm_re_env))
        assert mhm_reckpt["published"] and len(mhm_reckpt["segments"]) == 1
        mhm_dest_2 = base_dir / f"f36-{label}-restored-2"
        mhm_re_tip = point(mhm_reckpt)
        mhm_res_2 = json.loads(run(
            ctl, "checkpoint", "restore", mhm_rebackup, *lineage(mhm_reckpt),
            mhm_re_tip["generation"], mhm_re_tip["sha256"],
            mhm_dest_2, f"op-f36-{label}-2", "--own-library", env=mhm_re_env,
        ))
        mhm_gen_2 = mhm_res_2["installed"]["installation"]
        for tag, db_path in (
            ("live", core_path(mhm_app)),
            ("r1", mhm_dest_1 / "data" / "generations" / mhm_gen_1 / "core.sqlite"),
            ("r2", mhm_dest_2 / "data" / "generations" / mhm_gen_2 / "core.sqlite"),
        ):
            with closing(sqlite3.connect(f"{db_path.as_uri()}?mode=ro", uri=True)) as db:
                targets = {
                    t for (t,) in db.execute(
                        "SELECT ti.public_id FROM ext_about a JOIN identity ti ON ti.rid=a.target_rid"
                    )
                }
                carriers = [
                    c for (c,) in db.execute("SELECT carrier FROM ops_portable_scope")
                ]
                passage_bodies = [
                    decode_cbor(b) for (b,) in db.execute("SELECT body FROM ops_portable_extension_source")
                ]
                assert {mhm_listen, ext_target} <= targets, (label, tag, targets)
                assert "mhm" in carriers, (label, tag, carriers)
                assert any(ext_target in p.get("about", []) for p in passage_bodies), (label, tag, passage_bodies)

    # Negative control: MHM extension targeting a missing required MHM record
    # (recording or listen) is refused at fresh capture, own restore, and survivor inspection.
    mhm_req_ext = {"ext": {
        "id": make_id("ext", 362),
        "kind": "org.example.mhm-req-rec/1",
        "class": "personal",
        "about": [mhm_listen, mhm_rec],
        "value": "note-rec",
    }}
    mhm_req_doc = make_mhm("f36-req-rec", 362, mhm_listener, mhm_history, [*mhm_base_rows, mhm_req_ext])
    mhm_neg_app = new_app("f36-req-neg")
    assert imp(mhm_neg_app, mhm_req_doc)["listens"] == 1
    mhm_neg_ckpt = mhm_neg_app.write()
    mhm_neg_tampered = rewrite_tip(
        mhm_neg_app, mhm_neg_ckpt,
        lambda rows: [
            (
                {**r, "listen": {k: v for k, v in r["listen"].items() if k != "recording"}}
                if "listen" in r and r["listen"]["id"] == mhm_listen
                else r
            )
            for r in rows
            if r.get("recording", {}).get("id") != mhm_rec
            and r.get("ext", {}).get("id") != make_id("ext", 362)
        ],
    )
    mhm_neg_dest = base_dir / "f36-req-neg-refused"
    restore_pair(mhm_neg_app, mhm_neg_tampered, mhm_neg_dest, "op-f36-neg", status=1, contains="Core owner is unheld")
    assert not (mhm_neg_dest / "data" / "generations").exists()
    inspect_lone_core(mhm_neg_app, mhm_neg_tampered, "f36-req-neg", status=1, contains="absent from the checkpoint")
    with closing(sqlite3.connect(core_path(mhm_neg_app))) as db:
        with db:
            db.execute("DELETE FROM entity WHERE rid=(SELECT rid FROM identity WHERE public_id=?)", (mhm_rec,))
            db.execute("DELETE FROM record WHERE rid=(SELECT rid FROM identity WHERE public_id=?)", (mhm_rec,))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    mhm_neg_app.folder = base_dir / "f36-req-neg-cap-ckpt"
    mhm_neg_app.folder.mkdir(mode=0o700)
    mhm_neg_app.write(status=1, contains="absent from the checkpoint")

    # Also verify a missing required MHM listen target is refused at closure in
    # restore and survivor inspection (and at fresh capture).
    mhm_listen_neg_app = new_app("f36-listen-neg")
    assert imp(mhm_listen_neg_app, mhm_req_doc)["listens"] == 1
    mhm_listen_ckpt = mhm_listen_neg_app.write()
    mhm_listen_tampered = rewrite_tip(
        mhm_listen_neg_app, mhm_listen_ckpt,
        lambda rows: [
            r for r in rows
            if r.get("listen", {}).get("id") != mhm_listen
            and r.get("ext", {}).get("id") != make_id("ext", 362)
        ],
    )
    mhm_listen_dest = base_dir / "f36-listen-neg-refused"
    restore_pair(mhm_listen_neg_app, mhm_listen_tampered, mhm_listen_dest, "op-f36-listen-neg",
                 status=1, contains="absent from the checkpoint")
    assert not (mhm_listen_dest / "data" / "generations").exists()
    inspect_lone_core(mhm_listen_neg_app, mhm_listen_tampered, "f36-listen-neg",
                      status=1, contains="absent from the checkpoint")

    # 37. A valid closed cycle of named extensions (A <-> B) anchored to a held
    # occurrence imports, captures, verifies, restores twice, and inspects
    # at_cut, while missing targets reachable from the cycle are still refused.
    cyc_a_id = make_id("ext", 370)
    cyc_b_id = make_id("ext", 371)
    cyc_exts = [
        {"ext": {"id": cyc_a_id, "kind": "org.example.f37-a/1", "class": "personal",
                 "about": [cyc_b_id, occ_active], "value": "cycle-a"}},
        {"ext": {"id": cyc_b_id, "kind": "org.example.f37-b/1", "class": "personal",
                 "about": [cyc_a_id], "value": "cycle-b"}},
    ]
    cyc_doc = make_mlb("f37-cycle", 370, thin_sec, full_controls[:1], shared=[rec_row, *cyc_exts])
    cyc_app = new_app("f37-cycle")
    assert imp(cyc_app, cyc_doc)["playlists"] == 1
    cyc_ckpt = cyc_app.write()
    assert cyc_ckpt["published"] and len(cyc_ckpt["segments"]) == 1
    cyc_dump = cyc_app.dump(cyc_ckpt)
    cyc_wire_ids = {r["id"]: r["about"] for r in records(cyc_dump, "ext") if r.get("id") in (cyc_a_id, cyc_b_id)}
    assert cyc_wire_ids == {cyc_a_id: [cyc_b_id, occ_active], cyc_b_id: [cyc_a_id]}, cyc_wire_ids
    cyc_surv = inspect_lone_core(cyc_app, cyc_ckpt, "f37-cycle")
    assert cyc_surv["relation"] == "at_cut" and cyc_surv["changes"] == [], cyc_surv
    for tag, st in zip(("r1", "r2"), restore_twice(cyc_app, "f37-cycle", summary=cyc_ckpt)):
        ret, hdr, places, hist, ext_targets = st
        assert ret is False and [p[0] for p in places] == [occ_active], (tag, ret, places)
        assert {cyc_a_id, cyc_b_id, occ_active} <= ext_targets, (tag, ext_targets)

    # Negative control: removing B from the checkpoint leaves A's cycle edge
    # dangling and is refused at both own restore and survivor inspection.
    cyc_tampered = rewrite_tip(
        cyc_app, cyc_ckpt,
        lambda rows: [
            r for r in rows
            if r.get("ext", {}).get("id") not in (cyc_a_id, cyc_b_id)
            and not (
                r.get("ext", {}).get("kind") == "org.muzaiten.recovery-portable-passage/1"
                and r["ext"]["value"].get("body", {}).get("id") == cyc_b_id
            )
        ],
    )
    cyc_neg_dest = base_dir / "f37-cycle-neg-refused"
    restore_pair(cyc_app, cyc_tampered, cyc_neg_dest, "op-f37-neg", status=1, contains="absent from the checkpoint")
    assert not (cyc_neg_dest / "data" / "generations").exists()
    inspect_lone_core(cyc_app, cyc_tampered, "f37-cycle-neg", status=1, contains="absent from the checkpoint")

    # 38. Removing the second version envelope from a competing order proposal
    # section (with or without contiguous renumbering) is refused at own
    # restore and survivor inspection, and deleting it in Core is refused at capture.
    p38_other = make_mlb("f38-other", 380, dict(thin_sec, revision=rev_77), [listen_next_occ], shared=shared_rec)
    p38_prop_ext = {"ext": {"kind": "org.example.f38-prop/1", "class": "personal",
                            "about": [prop_1], "value": "prop-note"}}
    p38_competing = make_mlb("f38-competing", 381, active_section, full_controls, shared=[rec_row, p38_prop_ext])
    for mode in ("drop-ver2", "drop-ver2-renumber"):
        p38_app = new_app(f"f38-{mode}")
        assert imp(p38_app, p38_other)["playlists"] == 1
        p38_imp = imp(p38_app, p38_competing)
        assert p38_imp["playlists"] == 0 and p38_imp["proposals"] == 1, (mode, p38_imp)
        p38_ckpt = p38_app.write()
        assert p38_ckpt["published"] and len(p38_ckpt["segments"]) == 1

        def strip_prop_ver2(rows, renumber=(mode == "drop-ver2-renumber")):
            removed_seq = None
            for row in rows:
                ext = row.get("ext")
                if ext and ext["kind"] == "org.muzaiten.recovery-portable-order-proposal/1":
                    val = ext["value"]
                    if val.get("record") == "version" and val.get("body", {}).get("id") == ver_2:
                        removed_seq = val["sequence"]
                        break
            assert removed_seq is not None, (mode, "version 31 proposal row not found")
            out = []
            for row in rows:
                ext = row.get("ext")
                if ext and ext["kind"] == "org.muzaiten.recovery-portable-order-proposal/1":
                    val = ext["value"]
                    if val.get("record") == "version" and val.get("body", {}).get("id") == ver_2:
                        continue
                    if renumber and val.get("sequence", -1) > removed_seq:
                        row = deepcopy(row)
                        row["ext"]["value"]["sequence"] = val["sequence"] - 1
                out.append(row)
            return out

        p38_tampered = rewrite_tip(p38_app, p38_ckpt, strip_prop_ver2)
        p38_dest = base_dir / f"f38-{mode}-refused"
        expected_err = "out of range" if mode == "drop-ver2-renumber" else "out of sequence"
        restore_pair(p38_app, p38_tampered, p38_dest, f"op-f38-{mode}", status=1, contains=expected_err)
        assert not (p38_dest / "data" / "generations").exists()
        inspect_lone_core(p38_app, p38_tampered, f"f38-{mode}", status=1, contains=expected_err)

    p38_cap_app = new_app("f38-capture-refuse")
    assert imp(p38_cap_app, p38_other)["playlists"] == 1
    assert imp(p38_cap_app, p38_competing)["proposals"] == 1
    with closing(sqlite3.connect(core_path(p38_cap_app))) as db:
        with db:
            ver_rows = db.execute(
                "SELECT playlist_rid, digest, seq, body FROM ops_portable_proposal_record WHERE kind='version' ORDER BY seq"
            ).fetchall()
            target_row = next(r for r in ver_rows if ver_2.encode() in r[3])
            db.execute(
                "DELETE FROM ops_portable_proposal_record WHERE playlist_rid=? AND digest=? AND seq=?",
                (target_row[0], target_row[1], target_row[2]),
            )
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    p38_cap_app.write(status=1, contains="out of sequence")

    # 39. Compacting a verified two-segment pre-manifest legacy chain retiring a
    # full-history playlist (both rowless and partial missing former 11) emits
    # the complete archive reconstructed from the active ancestor so the
    # compacted root verifies, inspects at_cut, and restores identically twice.
    f39_full = make_mlb("f39-full", 390, active_section, full_controls, shared=shared_rec)
    f39_ret = make_mlb("f39-ret", 391, retired_sec(), parents=[f39_full])
    for mode in ("rowless", "partial-no-former"):
        c39_app = new_app(f"f39-{mode}")
        assert imp(c39_app, f39_full)["playlists"] == 1
        c39_seg1 = c39_app.write()
        assert c39_seg1["published"] and len(c39_seg1["segments"]) == 1
        assert imp(c39_app, f39_full, f39_ret)["playlists"] == 1
        c39_seg2 = c39_app.write()
        assert c39_seg2["published"] and len(c39_seg2["segments"]) == 2

        def strip_legacy_tip(rows, drop_all=(mode == "rowless")):
            out = []
            for row in rows:
                ext = row.get("ext")
                if ext and ext["kind"] == "org.muzaiten.recovery-section-archive/1":
                    continue
                if ext and ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                    if drop_all or ext["value"].get("record") == "former":
                        continue
                    row = deepcopy(row)
                    row["ext"]["value"].pop("snapshot", None)
                out.append(row)
            return out

        c39_legacy = rewrite_tip(c39_app, c39_seg2, strip_legacy_tip)
        c39_compacted = c39_app.write("compact")
        assert c39_compacted["published"] and len(c39_compacted["segments"]) == 1, (mode, c39_compacted)
        assert c39_app.verify(c39_compacted)["segments"] == c39_compacted["segments"]
        c39_surv = inspect_lone_core(c39_app, c39_compacted, f"f39-{mode}")
        assert c39_surv["relation"] == "at_cut" and c39_surv["changes"] == [], (mode, c39_surv)
        for tag, st in zip(("r1", "r2"), restore_twice(c39_app, f"f39-{mode}", summary=c39_compacted)):
            assert_resolved_full_controls(
                st, f"f39-{mode}-{tag}",
                expected_places=[occ_active, occ_former],
                expected_sources=[src_a],
                expected_occ_sources={occ_active: src_a, occ_former: src_a},
            )

    # 40. Batched import refuses conflicting playlist-to-queue document kind
    # changes on the same playlist ID (matching staged import), and mismatched
    # proposal or persisted section header kinds are refused at capture,
    # own restore, lone-Core inspection, and lone-History inspection.
    f40_pl_base = make_mlb(
        "f40-pl-base", 400,
        dict(thin_sec, revision=rev_1),
        full_controls[:1], shared=shared_rec,
    )
    f40_q_stale = make_mlb(
        "f40-q-stale", 401,
        {"kind": "queue", "playlist": playlist_id, "revision": rev_77,
         "base_revision": rev_99, "name": "Conflicting queue", "sources": [src_a]},
        [listen_next_occ], parents=[f40_pl_base],
    )
    f40_staged_app = new_app("f40-staged")
    assert imp(f40_staged_app, f40_pl_base)["playlists"] == 1
    f40_staged_err = imp(f40_staged_app, f40_pl_base, f40_q_stale, status=1)
    assert f40_staged_err["code"] == "wrong-owner" and "another document kind" in f40_staged_err["error"], f40_staged_err
    f40_batched_app = new_app("f40-batched")
    f40_batched_err = imp(f40_batched_app, f40_pl_base, f40_q_stale, status=1)
    assert f40_batched_err["code"] == "wrong-owner" and "another document kind" in f40_batched_err["error"], f40_batched_err

    f40_prop_app = new_app("f40-prop-kind")
    assert imp(f40_prop_app, p38_other)["playlists"] == 1
    assert imp(f40_prop_app, p38_competing)["proposals"] == 1
    f40_ckpt = f40_prop_app.write()
    assert f40_ckpt["published"] and len(f40_ckpt["segments"]) == 1

    def flip_proposal_kind(rows):
        changed = False
        for row in rows:
            ext = row.get("ext")
            if (ext and ext["kind"] == "org.muzaiten.recovery-portable-order-proposal/1"
                    and ext["value"].get("record") == "header"):
                row["ext"]["value"]["body"]["kind"] = "queue"
                changed = True
        assert changed
        return rows

    f40_tampered = rewrite_tip(f40_prop_app, f40_ckpt, flip_proposal_kind)
    f40_dest = base_dir / "f40-prop-kind-refused"
    restore_pair(f40_prop_app, f40_tampered, f40_dest, "op-f40-prop", status=1, contains="proposal header")
    assert not (f40_dest / "data" / "generations").exists()
    inspect_lone_core(f40_prop_app, f40_tampered, "f40-prop-kind", status=1, contains="proposal header")
    inspect_lone_history(f40_prop_app, f40_tampered, "f40-prop-kind", status=1, contains="proposal header")

    f40_cap_app = new_app("f40-cap-prop-kind")
    assert imp(f40_cap_app, p38_other)["playlists"] == 1
    assert imp(f40_cap_app, p38_competing)["proposals"] == 1
    with closing(sqlite3.connect(core_path(f40_cap_app))) as db:
        with db:
            p_rid, p_dig, raw_hdr = db.execute(
                "SELECT playlist_rid, digest, header FROM ops_portable_proposal LIMIT 1"
            ).fetchone()
            hdr = decode_cbor(raw_hdr)
            hdr["kind"] = "queue"
            db.execute("UPDATE ops_portable_proposal SET header=? WHERE playlist_rid=? AND digest=?",
                       (encode_cbor_val(hdr), p_rid, p_dig))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f40_cap_app.write(status=1, contains="proposal header")

    f40_sec_app = new_app("f40-cap-sec-kind")
    assert imp(f40_sec_app, p38_other)["playlists"] == 1
    with closing(sqlite3.connect(core_path(f40_sec_app))) as db:
        with db:
            db.execute("UPDATE playlist SET kind='queue' WHERE playlist_rid=(SELECT rid FROM identity WHERE public_id=?)",
                       (playlist_id,))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f40_sec_app.write(status=1, contains="disagrees with its header")

    # 41. A native-valid private MLB carrying a named subjectless configuration
    # (stored in ops_portable_inert) and a personal note targeting that ID plus
    # a held occurrence succeeds across fresh capture, incremental advance,
    # compaction, two restores, and lone-Core / lone-History survivor inspection,
    # without promoting the configuration into active record/ext holdings.
    f41_cfg_id = make_id("ext", 410)
    f41_note_id = make_id("ext", 411)
    f41_cfg_row = {"ext": {"id": f41_cfg_id, "kind": "org.example.f41-cfg/1",
                           "class": "private", "value": {"mode": "strict"}}}
    f41_note_row = {"ext": {"id": f41_note_id, "kind": "org.example.f41-note/1",
                            "class": "personal", "about": [f41_cfg_id, occ_active],
                            "value": "note-about-cfg"}}
    f41_base = make_mlb("f41-base", 410, dict(thin_sec, revision=rev_1),
                        full_controls[:1], shared=shared_rec)
    f41_next = make_mlb("f41-next", 411, dict(thin_sec, revision=rev_2, base_revision=rev_1),
                        full_controls[:1], parents=[f41_base],
                        shared=[f41_cfg_row, f41_note_row])
    f41_fresh_doc = make_mlb("f41-fresh", 412, thin_sec, full_controls[:1],
                             shared=[rec_row, f41_cfg_row, f41_note_row])

    def assert_inert_cfg_state(db_path, tag):
        with closing(sqlite3.connect(f"{db_path.as_uri()}?mode=ro", uri=True)) as db:
            inert_exts = [
                decode_cbor(b) for (b,) in db.execute(
                    "SELECT body FROM ops_portable_inert WHERE kind='ext'"
                )
            ]
            named_inert = [e for e in inert_exts if e.get("id")]
            assert [e["id"] for e in named_inert] == [f41_cfg_id], (tag, named_inert)
            assert named_inert[0]["kind"] == "org.example.f41-cfg/1" and named_inert[0]["value"] == {"mode": "strict"}, (tag, named_inert)
            assert db.execute(
                "SELECT count(*) FROM record r JOIN identity i ON i.rid=r.rid WHERE i.public_id=?",
                (f41_cfg_id,),
            ).fetchone()[0] == 0, (tag, "inert config must not be in record")
            assert db.execute(
                "SELECT count(*) FROM ext e JOIN identity i ON i.rid=e.rid WHERE i.public_id=?",
                (f41_cfg_id,),
            ).fetchone()[0] == 0, (tag, "inert config must not be in ext")
            note_targets = {
                t for (t,) in db.execute(
                    "SELECT ti.public_id FROM ext_about a "
                    "JOIN identity ei ON ei.rid=a.ext_rid "
                    "JOIN identity ti ON ti.rid=a.target_rid WHERE ei.public_id=?",
                    (f41_note_id,),
                )
            }
            assert note_targets == {f41_cfg_id, occ_active}, (tag, note_targets)

    # 41a. Fresh capture, verify, restore twice, survivor inspection.
    f41_fresh_app = new_app("f41-fresh")
    assert imp(f41_fresh_app, f41_fresh_doc)["playlists"] == 1
    assert_inert_cfg_state(core_path(f41_fresh_app), "f41-fresh-live")
    f41_fresh_ckpt = f41_fresh_app.write()
    assert f41_fresh_ckpt["published"] and len(f41_fresh_ckpt["segments"]) == 1
    assert f41_fresh_app.verify(f41_fresh_ckpt)["segments"] == f41_fresh_ckpt["segments"]
    f41_fresh_dump = f41_fresh_app.dump(f41_fresh_ckpt)
    assert any(
        r["kind"] == "org.muzaiten.recovery-portable-inert-extension/1"
        and r["value"]["body"].get("id") == f41_cfg_id
        for r in records(f41_fresh_dump, "ext")
    ), f41_fresh_dump
    assert not any(r.get("id") == f41_cfg_id for r in records(f41_fresh_dump, "ext")), f41_fresh_dump
    for surv_fn, lbl in ((inspect_lone_core, "f41-fresh-core"), (inspect_lone_history, "f41-fresh-hist")):
        surv = surv_fn(f41_fresh_app, f41_fresh_ckpt, lbl)
        assert surv["relation"] == "at_cut" and surv["changes"] == [], (lbl, surv)

    f41_dest_1 = base_dir / "f41-fresh-r1"
    f41_res_1 = restore_pair(f41_fresh_app, f41_fresh_ckpt, f41_dest_1, "op-f41-r1")
    f41_gen_1 = f41_res_1["installed"]["installation"]
    assert_inert_cfg_state(f41_dest_1 / "data" / "generations" / f41_gen_1 / "core.sqlite", "f41-fresh-r1")
    f41_rebackup = base_dir / "f41-fresh-rebackup"
    f41_rebackup.mkdir(mode=0o700)
    f41_re_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f41_dest_1), MUZAITEN_STORE_GENERATION=f41_gen_1)
    f41_re_ckpt = json.loads(run(ctl, "checkpoint", "advance", f41_rebackup, env=f41_re_env))
    f41_dest_2 = base_dir / "f41-fresh-r2"
    f41_re_tip = point(f41_re_ckpt)
    f41_res_2 = json.loads(run(
        ctl, "checkpoint", "restore", f41_rebackup, *lineage(f41_re_ckpt),
        f41_re_tip["generation"], f41_re_tip["sha256"],
        f41_dest_2, "op-f41-r2", "--own-library", env=f41_re_env,
    ))
    assert_inert_cfg_state(
        f41_dest_2 / "data" / "generations" / f41_res_2["installed"]["installation"] / "core.sqlite",
        "f41-fresh-r2",
    )

    # 41b. Incremental advance from an earlier good checkpoint and compaction.
    f41_inc_app = new_app("f41-inc")
    assert imp(f41_inc_app, f41_base)["playlists"] == 1
    f41_seg1 = f41_inc_app.write()
    assert f41_seg1["published"] and len(f41_seg1["segments"]) == 1
    assert imp(f41_inc_app, f41_base, f41_next)["playlists"] == 1
    assert_inert_cfg_state(core_path(f41_inc_app), "f41-inc-live")
    f41_seg2 = f41_inc_app.write()
    assert f41_seg2["published"] and len(f41_seg2["segments"]) == 2
    assert f41_inc_app.verify(f41_seg2)["segments"] == f41_seg2["segments"]
    f41_inc_surv = inspect_lone_core(f41_inc_app, f41_seg2, "f41-inc-seg2")
    assert f41_inc_surv["relation"] == "at_cut" and f41_inc_surv["changes"] == [], f41_inc_surv
    f41_inc_compact = f41_inc_app.write("compact")
    assert f41_inc_compact["published"] and len(f41_inc_compact["segments"]) == 1
    assert f41_inc_app.verify(f41_inc_compact)["segments"] == f41_inc_compact["segments"]
    f41_inc_c_surv = inspect_lone_core(f41_inc_app, f41_inc_compact, "f41-inc-compact")
    assert f41_inc_c_surv["relation"] == "at_cut" and f41_inc_c_surv["changes"] == [], f41_inc_c_surv
    f41_inc_r1 = base_dir / "f41-inc-r1"
    f41_inc_res = restore_pair(f41_inc_app, f41_inc_compact, f41_inc_r1, "op-f41-inc-r1")
    assert_inert_cfg_state(
        f41_inc_r1 / "data" / "generations" / f41_inc_res["installed"]["installation"] / "core.sqlite",
        "f41-inc-compact-r1",
    )

    # 41c. Negative controls: stripping the inert extension envelope from the
    # cut is refused at restore and survivor inspection; deleting the inert
    # config in Core is refused at capture and reported divergent at inspection.
    f41_intact_folder = base_dir / "f41-fresh-ckpt-intact"
    shutil.copytree(f41_fresh_app.folder, f41_intact_folder, symlinks=True)
    f41_stripped = rewrite_tip(
        f41_fresh_app, f41_fresh_ckpt,
        lambda rows: [
            r for r in rows
            if r.get("ext", {}).get("kind") != "org.muzaiten.recovery-portable-inert-extension/1"
        ],
    )
    f41_neg_dest = base_dir / "f41-neg-refused"
    restore_pair(f41_fresh_app, f41_stripped, f41_neg_dest, "op-f41-neg", status=1, contains="absent from the checkpoint")
    assert not (f41_neg_dest / "data" / "generations").exists()
    inspect_lone_core(f41_fresh_app, f41_stripped, "f41-neg-core", status=1, contains="absent from the checkpoint")
    inspect_lone_history(f41_fresh_app, f41_stripped, "f41-neg-hist", status=1, contains="absent from the checkpoint")

    with closing(sqlite3.connect(core_path(f41_fresh_app))) as db:
        with db:
            db.execute("DELETE FROM ops_portable_inert WHERE kind='ext'")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f41_fresh_app.folder = f41_intact_folder
    f41_lost_surv = inspect_lone_core(f41_fresh_app, f41_fresh_ckpt, "f41-lost-inert")
    assert f41_lost_surv["relation"] == "divergent", f41_lost_surv
    assert any(
        c["record_type"] == "inert-extension" and c["kind"] == "missing_from_survivor"
        for c in f41_lost_surv["changes"]
    ), f41_lost_surv["changes"]
    f41_fresh_app.folder = base_dir / "f41-lost-cap-ckpt"
    f41_fresh_app.folder.mkdir(mode=0o700)
    f41_fresh_app.write(status=1, contains="absent from the checkpoint")

    # 42. An unheld typed recording reference inside a competing proposal or a
    # preserved historical section is refused at capture, own restore,
    # lone-Core inspection, and lone-History inspection.
    f42_missing_rec = make_id("recording", 991)
    f42_prop_app = new_app("f42-prop-rec")
    assert imp(f42_prop_app, p38_other)["playlists"] == 1
    assert imp(f42_prop_app, p38_competing)["proposals"] == 1
    f42_prop_ckpt = f42_prop_app.write()

    def corrupt_prop_recording(rows):
        changed = False
        for row in rows:
            ext = row.get("ext")
            if (ext and ext["kind"] == "org.muzaiten.recovery-portable-order-proposal/1"
                    and ext["value"].get("record") == "occurrence"):
                row["ext"]["value"]["body"]["recording"] = f42_missing_rec
                changed = True
        assert changed
        return rows

    f42_prop_tampered = rewrite_tip(f42_prop_app, f42_prop_ckpt, corrupt_prop_recording)
    f42_prop_dest = base_dir / "f42-prop-refused"
    restore_pair(f42_prop_app, f42_prop_tampered, f42_prop_dest, "op-f42-prop", status=1, contains="MLB-CLOSURE")
    assert not (f42_prop_dest / "data" / "generations").exists()
    inspect_lone_core(f42_prop_app, f42_prop_tampered, "f42-prop-core", status=1, contains="MLB-CLOSURE")
    inspect_lone_history(f42_prop_app, f42_prop_tampered, "f42-prop-hist", status=1, contains="MLB-CLOSURE")

    with closing(sqlite3.connect(core_path(f42_prop_app))) as db:
        with db:
            p_rid, p_dig, p_seq, p_body = db.execute(
                "SELECT playlist_rid, digest, seq, body FROM ops_portable_proposal_record WHERE kind='occurrence' LIMIT 1"
            ).fetchone()
            occ_obj = decode_cbor(p_body)
            occ_obj["recording"] = f42_missing_rec
            db.execute(
                "UPDATE ops_portable_proposal_record SET body=? WHERE playlist_rid=? AND digest=? AND seq=?",
                (encode_cbor_val(occ_obj), p_rid, p_dig, p_seq),
            )
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f42_prop_app.folder = base_dir / "f42-prop-cap-ckpt"
    f42_prop_app.folder.mkdir(mode=0o700)
    f42_prop_app.write(status=1, contains="MLB-CLOSURE")

    f42_hist_app = new_app("f42-hist-rec")
    assert imp(f42_hist_app, h29_full)["playlists"] == 1
    assert imp(f42_hist_app, h29_full, h29_hl)["playlists"] == 1
    f42_hist_ckpt = f42_hist_app.write()

    def corrupt_hist_recording(rows):
        changed = False
        for row in rows:
            ext = row.get("ext")
            if (ext and ext["kind"] == "org.muzaiten.recovery-historical-section/1"
                    and ext["value"].get("record") == "occurrence"):
                row["ext"]["value"]["body"]["recording"] = f42_missing_rec
                changed = True
        assert changed
        return rows

    f42_hist_tampered = rewrite_tip(f42_hist_app, f42_hist_ckpt, corrupt_hist_recording)
    f42_hist_dest = base_dir / "f42-hist-refused"
    restore_pair(f42_hist_app, f42_hist_tampered, f42_hist_dest, "op-f42-hist", status=1, contains="MLB-CLOSURE")
    assert not (f42_hist_dest / "data" / "generations").exists()
    inspect_lone_core(f42_hist_app, f42_hist_tampered, "f42-hist-core", status=1, contains="MLB-CLOSURE")
    inspect_lone_history(f42_hist_app, f42_hist_tampered, "f42-hist-hist", status=1, contains="MLB-CLOSURE")

    with closing(sqlite3.connect(core_path(f42_hist_app))) as db:
        with db:
            h_dig, h_seq, h_body = db.execute(
                "SELECT digest, seq, body FROM ops_portable_inert WHERE lower(hex(digest))=? AND kind='occurrence' LIMIT 1",
                (h29_full[1],),
            ).fetchone()
            occ_obj = decode_cbor(h_body)
            occ_obj["recording"] = f42_missing_rec
            db.execute("UPDATE ops_portable_inert SET body=? WHERE digest=? AND seq=?",
                       (encode_cbor_val(occ_obj), h_dig, h_seq))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f42_hist_app.folder = base_dir / "f42-hist-cap-ckpt"
    f42_hist_app.folder.mkdir(mode=0o700)
    f42_hist_app.write(status=1, contains="MLB-CLOSURE")

    # 43. Originating-carrier retirement rules for competing proposals reject
    # retired MZT proposals (both full-history and empty) with REC-SCHEMA and
    # retired non-empty MLB proposals with MLB-SECTION at capture, own restore,
    # lone-Core inspection, and lone-History inspection.
    f43_mzt_full = make_mzt(
        "f43-mzt-full",
        {"format": "mzt", "version": 1, "draft": 4, "profile": "private", "kind": "playlist",
         "playlist": playlist_id, "revision": rev_2, "name": "Full MZT proposal",
         "origin": "origin_00000000000000000000000001", "history": "full", "sources": [src_a]},
        [rec_row, *full_controls],
    )
    f43_mzt_empty = make_mzt(
        "f43-mzt-empty",
        {"format": "mzt", "version": 1, "draft": 4, "profile": "private", "kind": "playlist",
         "playlist": playlist_id, "revision": rev_99, "name": "Empty MZT proposal",
         "origin": "origin_00000000000000000000000001"},
        [],
    )
    for label, prop_doc, expected_code in (
        ("mzt-full", f43_mzt_full, "REC-SCHEMA"),
        ("mzt-empty", f43_mzt_empty, "REC-SCHEMA"),
        ("mlb-full", p38_competing, "MLB-SECTION"),
    ):
        f43_app = new_app(f"f43-{label}")
        assert imp(f43_app, p38_other)["playlists"] == 1
        assert imp(f43_app, prop_doc)["proposals"] == 1
        f43_ckpt = f43_app.write()
        assert f43_ckpt["published"] and len(f43_ckpt["segments"]) == 1

        def set_proposal_retired(rows):
            changed = False
            for row in rows:
                ext = row.get("ext")
                if (ext and ext["kind"] == "org.muzaiten.recovery-portable-order-proposal/1"
                        and ext["value"].get("record") == "header"):
                    row["ext"]["value"]["retired"] = True
                    changed = True
            assert changed
            return rows

        f43_tampered = rewrite_tip(f43_app, f43_ckpt, set_proposal_retired)
        f43_dest = base_dir / f"f43-{label}-refused"
        restore_pair(f43_app, f43_tampered, f43_dest, f"op-f43-{label}", status=1, contains=expected_code)
        assert not (f43_dest / "data" / "generations").exists()
        inspect_lone_core(f43_app, f43_tampered, f"f43-{label}-core", status=1, contains=expected_code)
        inspect_lone_history(f43_app, f43_tampered, f"f43-{label}-hist", status=1, contains=expected_code)

        # Also test SQLite retired=1 mutation (with and without header retired flag) at capture.
        with closing(sqlite3.connect(core_path(f43_app))) as db:
            with db:
                db.execute("UPDATE ops_portable_proposal SET retired=1")
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        f43_app.folder = base_dir / f"f43-{label}-cap-ckpt"
        f43_app.folder.mkdir(mode=0o700)
        f43_app.write(status=1, contains=expected_code)

    # 44. Archived retired and active section rows referencing an unheld
    # recording are refused with MLB-CLOSURE at own-library restore, lone-Core
    # inspection, and lone-History inspection for both manifest-backed and
    # pre-manifest legacy archives.
    f44_bad_rec = make_id("recording", 991)
    for legacy in (False, True):
        f44_base = make_mlb(f"f44-ret-root-{legacy}", 440 + int(legacy) * 2, active_section, full_controls, shared=shared_rec)
        f44_ret = make_mlb(f"f44-ret-tip-{legacy}", 441 + int(legacy) * 2, retired_sec(), parents=[f44_base])
        f44_app = new_app(f"f44-ret-{legacy}")
        assert imp(f44_app, f44_base, f44_ret)["playlists"] == 1
        f44_ck = f44_app.write()

        def tamper_retired_archive(rows, is_legacy=legacy):
            entries = []
            for row in rows:
                ext = row.get("ext", {})
                if ext.get("kind") != "org.muzaiten.recovery-retired-section-row/1" or ext.get("about") != [playlist_id]:
                    continue
                val = ext["value"]
                raw = bytes.fromhex(val["body"]["$bytes"])
                if val["record"] == "former":
                    assert RECORDING.encode() in raw
                    raw = raw.replace(RECORDING.encode(), f44_bad_rec.encode())
                    val["body"]["$bytes"] = raw.hex()
                entries.append((val["record"], val["sequence"], raw))
            snap = archive_snapshot_digest(entries)
            for row in rows:
                ext = row.get("ext", {})
                if ext.get("about") == [playlist_id] and ext.get("kind") in (
                    "org.muzaiten.recovery-section-archive/1",
                    "org.muzaiten.recovery-retired-section-row/1",
                ):
                    if is_legacy:
                        ext["value"].pop("snapshot", None)
                    else:
                        ext["value"]["snapshot"] = snap
            return [
                r for r in rows
                if not (
                    is_legacy
                    and r.get("ext", {}).get("about") == [playlist_id]
                    and r.get("ext", {}).get("kind") == "org.muzaiten.recovery-section-archive/1"
                )
            ]

        f44_tampered = rewrite_tip(f44_app, f44_ck, tamper_retired_archive)
        f44_dest = base_dir / f"f44-ret-refused-{legacy}"
        restore_pair(f44_app, f44_tampered, f44_dest, f"op-f44-ret-{legacy}", status=1, contains="MLB-CLOSURE")
        assert not (f44_dest / "data" / "generations").exists()
        inspect_lone_core(f44_app, f44_tampered, f"f44-ret-core-{legacy}", status=1, contains="MLB-CLOSURE")
        inspect_lone_history(f44_app, f44_tampered, f"f44-ret-hist-{legacy}", status=1, contains="MLB-CLOSURE")

    # Active playlist with a retained private former archived via recovery rows.
    f44_act_base = make_mlb("f44-act-base", 444, dict(thin_sec, revision=rev_09, sources=[src_a]), [old_occ], shared=shared_rec)
    f44_act_next = make_mlb("f44-act-next", 445, dict(thin_sec, revision=rev_2, base_revision=rev_09, sources=[src_a]),
                            full_controls[:1], parents=[f44_act_base])
    for legacy in (False, True):
        f44_act_app = new_app(f"f44-act-{legacy}")
        assert imp(f44_act_app, f44_act_base)["playlists"] == 1
        observe_occ(f44_act_app, occ_old, 644 + int(legacy))
        assert imp(f44_act_app, f44_act_base, f44_act_next)["playlists"] == 1
        f44_act_ck = f44_act_app.write()
        f44_act_tampered = rewrite_tip(
            f44_act_app, f44_act_ck,
            lambda rows, is_legacy=legacy: tamper_retired_archive(rows, is_legacy=is_legacy),
        )
        f44_act_dest = base_dir / f"f44-act-refused-{legacy}"
        restore_pair(f44_act_app, f44_act_tampered, f44_act_dest, f"op-f44-act-{legacy}", status=1, contains="MLB-CLOSURE")
        assert not (f44_act_dest / "data" / "generations").exists()
        inspect_lone_core(f44_act_app, f44_act_tampered, f"f44-act-core-{legacy}", status=1, contains="MLB-CLOSURE")
        inspect_lone_history(f44_act_app, f44_act_tampered, f"f44-act-hist-{legacy}", status=1, contains="MLB-CLOSURE")

    # 45. Compacting a multi-playlist ancestor segment materializes distinct
    # canonical recovery-historical-section/1 digests per playlist so restore
    # and re-backup preserve every protected proposal, while genuinely
    # contradictory historical section rows are refused identically by restore,
    # lone-Core inspection, and lone-History inspection.
    import re

    def shift_ids(value, offset):
        def repl(match):
            kind_name, digits = match.groups()
            if kind_name == "recording":
                return match.group(0)
            return make_id(kind_name, int(digits) + offset)
        return json.loads(re.sub(r"([a-z]+)_([0-9]{26})", repl, json.dumps(value)))

    def make_multi_chains(tag_prefix, num_base):
        chains = []
        saved_pl = playlist_id
        for idx in range(2):
            off = 100 * idx
            pl_i = shift_ids(saved_pl, off)
            hdr_i = shift_ids(active_section, off)
            ctrls_i = shift_ids(full_controls, off)
            cfg_i = shift_ids({"ext": {"id": make_id("ext", 540), "kind": "org.example.f45-cfg/1",
                                       "class": "private", "value": f"cfg-{idx}"}}, off)
            ext_i = shift_ids({"ext": {"kind": "org.example.f45-multi/1", "class": "personal",
                                       "about": [make_id("ext", 540), prop_1], "value": f"target-{idx}"}}, off)
            thin_i = {k: v for k, v in active_section.items() if k != "history"}
            thin_i.update(base_revision=rev_2, revision=rev_77)
            next_place = deepcopy(full_controls[0])
            next_place["occurrence"]["id"] = occ_other
            path_a = base_dir / f"{tag_prefix}-a-{idx}.mlb"
            gen_a = make_id("generation", num_base + 2 * idx)
            head_a = {
                "format": "mlb", "version": 1, "draft": 4, "profile": "private",
                "generation": gen_a, "origin": make_id("origin", 1),
                "created_at": (num_base + 2 * idx) * 100,
                "coverage": {"current_state": "complete", "causal_history": "partial"},
                "inventory": {"listeners": [], "histories": [], "playlists": [pl_i], "collections": []},
            }
            raw_a = "".join(
                json.dumps(r, separators=(",", ":")) + "\n"
                for r in [{"header": head_a}, rec_row, cfg_i, ext_i, {"section": hdr_i}, *ctrls_i]
            ).encode()
            dig_a = run(caller, path_a, "unused", "encode-mlb", input_bytes=raw_a).strip()
            run(codec, path_a, "--profile", "muzaiten")
            a_doc = (path_a, dig_a, gen_a)

            path_b = base_dir / f"{tag_prefix}-b-{idx}.mlb"
            gen_b = make_id("generation", num_base + 2 * idx + 1)
            head_b = {
                "format": "mlb", "version": 1, "draft": 4, "profile": "private",
                "generation": gen_b, "origin": make_id("origin", 1),
                "created_at": (num_base + 2 * idx + 1) * 100,
                "base": {"generation": gen_a, "sha256": {"$bytes": dig_a}},
                "coverage": {"current_state": "complete", "causal_history": "partial"},
                "inventory": {"listeners": [], "histories": [], "playlists": [pl_i], "collections": []},
            }
            raw_b = "".join(
                json.dumps(r, separators=(",", ":")) + "\n"
                for r in [{"header": head_b}, {"section": shift_ids(thin_i, off)}, *shift_ids([next_place], off)]
            ).encode()
            dig_b = run(caller, path_b, "unused", "encode-mlb", input_bytes=raw_b).strip()
            run(codec, path_b, "--base", path_a, "--profile", "muzaiten")
            chains.append((a_doc, (path_b, dig_b, gen_b)))
        return chains

    expected_f45_props = [make_id("proposal", 30), make_id("proposal", 130)]
    f45_chains = make_multi_chains("f45", 450)
    f45_app = new_app("f45-ancestor-compact")
    for a_doc, _ in f45_chains:
        assert imp(f45_app, a_doc)["playlists"] == 1
    f45_cut1 = f45_app.write()
    assert f45_cut1["published"] and len(f45_cut1["segments"]) == 1
    for a_doc, b_doc in f45_chains:
        assert imp(f45_app, a_doc, b_doc)["playlists"] == 1
    with closing(sqlite3.connect(core_path(f45_app))) as db:
        with db:
            for a_doc, _ in f45_chains:
                assert db.execute(
                    "DELETE FROM ops_portable_inert WHERE kind<>'ext' AND lower(hex(digest))=?",
                    (a_doc[1],),
                ).rowcount == 11
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f45_cut2 = f45_app.write()
    assert f45_cut2["published"] and len(f45_cut2["segments"]) == 2
    for surv_fn, lbl in ((inspect_lone_core, "f45-cut2-core"), (inspect_lone_history, "f45-cut2-hist")):
        rep = surv_fn(f45_app, f45_cut2, lbl)
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (lbl, rep)

    f45_compact = f45_app.write("compact")
    assert f45_compact["published"] and len(f45_app.verify(f45_compact)["segments"]) == 1
    f45_mat = [
        (e["about"][0], e["value"]["digest"], e["value"]["sequence"])
        for e in records(f45_app.dump(f45_compact), "ext")
        if e["kind"] == "org.muzaiten.recovery-historical-section/1" and e["value"]["record"] == "section"
    ]
    assert len(f45_mat) == 2 and len({item[1] for item in f45_mat}) == 2, f45_mat

    f45_dest = base_dir / "f45-restored-1"
    f45_res = restore_pair(f45_app, f45_compact, f45_dest, "op-f45-compact-r1")
    f45_r1_gen = f45_res["installed"]["installation"]
    f45_r1_core = f45_dest / "data" / "generations" / f45_r1_gen / "core.sqlite"
    with closing(sqlite3.connect(f45_r1_core)) as db:
        got_props = sorted(decode_cbor(b)["id"] for (b,) in db.execute(
            "SELECT body FROM ops_portable_inert WHERE kind='proposal'"
        ))
        assert got_props == expected_f45_props, got_props

    # Re-backup restored pair and confirm lone-Core and lone-History inspect at_cut
    # and a second restore preserves both proposals.
    f45_rebackup = base_dir / "f45-rebackup"
    f45_rebackup.mkdir(mode=0o700)
    f45_r1_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f45_dest), MUZAITEN_STORE_GENERATION=f45_r1_gen)
    f45_reck = json.loads(run(ctl, "checkpoint", "advance", f45_rebackup, env=f45_r1_env))
    assert f45_reck["published"] and len(f45_reck["segments"]) == 1
    f45_r1_app = Installation.__new__(Installation)
    f45_r1_app.profile = f45_dest
    f45_r1_app.folder = f45_rebackup
    f45_r1_app.generation = f45_r1_gen
    f45_r1_app.env = f45_r1_env
    for surv_fn, lbl in ((inspect_lone_core, "f45-r1-core"), (inspect_lone_history, "f45-r1-hist")):
        rep = surv_fn(f45_r1_app, f45_reck, lbl)
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (lbl, rep)
    f45_dest2 = base_dir / "f45-restored-2"
    f45_res2 = restore_pair(f45_r1_app, f45_reck, f45_dest2, "op-f45-compact-r2")
    with closing(sqlite3.connect(f45_dest2 / "data" / "generations" / f45_res2["installed"]["installation"] / "core.sqlite")) as db:
        got_props2 = sorted(decode_cbor(b)["id"] for (b,) in db.execute(
            "SELECT body FROM ops_portable_inert WHERE kind='proposal'"
        ))
        assert got_props2 == expected_f45_props, got_props2

    # Source Core (whose original inert rows were deleted) reports all 22
    # materialized rows missing from survivor while lone History reports at_cut.
    f45_src_core = inspect_lone_core(f45_app, f45_compact, "f45-src-core")
    assert f45_src_core["relation"] == "divergent" and len(f45_src_core["changes"]) == 22, f45_src_core
    f45_src_hist = inspect_lone_history(f45_app, f45_compact, "f45-src-hist")
    assert f45_src_hist["relation"] == "at_cut" and f45_src_hist["changes"] == [], f45_src_hist

    # With intact ops_portable_inert, multi-playlist compaction inspects at_cut
    # for both lone Core and lone History and restores both proposals.
    f45_intact_app = new_app("f45-intact-compact")
    for a_doc, _ in f45_chains:
        assert imp(f45_intact_app, a_doc)["playlists"] == 1
    assert f45_intact_app.write()["published"]
    for a_doc, b_doc in f45_chains:
        assert imp(f45_intact_app, a_doc, b_doc)["playlists"] == 1
    assert len(f45_intact_app.write()["segments"]) == 2
    f45_intact_compact = f45_intact_app.write("compact")
    assert f45_intact_compact["published"] and len(f45_intact_compact["segments"]) == 1
    for surv_fn, lbl in ((inspect_lone_core, "f45-intact-core"), (inspect_lone_history, "f45-intact-hist")):
        rep = surv_fn(f45_intact_app, f45_intact_compact, lbl)
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (lbl, rep)
    f45_intact_dest = base_dir / "f45-intact-restored"
    f45_intact_res = restore_pair(f45_intact_app, f45_intact_compact, f45_intact_dest, "op-f45-intact")
    with closing(sqlite3.connect(f45_intact_dest / "data" / "generations" / f45_intact_res["installed"]["installation"] / "core.sqlite")) as db:
        got_intact_props = sorted(decode_cbor(b)["id"] for (b,) in db.execute(
            "SELECT body FROM ops_portable_inert WHERE kind='proposal'"
        ))
        assert got_intact_props == expected_f45_props, got_intact_props

    # Negative control: colliding historical section digests across playlists
    # are refused identically by restore, lone-Core inspection, and lone-History inspection.
    colliding_digest = f45_mat[0][1]
    def force_hist_collision(rows):
        changed = 0
        for row in rows:
            ext = row.get("ext", {})
            if ext.get("kind") == "org.muzaiten.recovery-historical-section/1":
                ext["value"]["digest"] = colliding_digest
                changed += 1
        assert changed == 22, changed
        return rows

    f45_collided = rewrite_tip(f45_app, f45_compact, force_hist_collision)
    f45_col_dest = base_dir / "f45-collided-refused"
    restore_pair(f45_app, f45_collided, f45_col_dest, "op-f45-col",
                 status=1, contains="Contradictory recovery historical section row")
    assert not (f45_col_dest / "data" / "generations").exists()
    inspect_lone_core(f45_app, f45_collided, "f45-col-core",
                      status=1, contains="Contradictory recovery historical section row")
    inspect_lone_history(f45_app, f45_collided, "f45-col-hist",
                         status=1, contains="Contradictory recovery historical section row")

    # 46. Multiple distinct ops_portable_inert (kind='ext') passages sharing the
    # same ext.id across separate documents survive incremental checkpoints,
    # compaction, fresh checkpoints, restore, re-backup, and both lone-Core and
    # lone-History inspection in both forward and reverse import order.
    f46_cfg_id = make_id("ext", 910)
    def make_f46_doc(tag, num, value, pl_id, occ_id, rev_id):
        path = base_dir / f"{tag}.mlb"
        gen = make_id("generation", num)
        head = {
            "format": "mlb", "version": 1, "draft": 4, "profile": "private",
            "generation": gen, "origin": "origin_00000000000000000000000001",
            "created_at": num * 100,
            "coverage": {"current_state": "complete", "causal_history": "partial"},
            "inventory": {"listeners": [], "histories": [], "playlists": [pl_id], "collections": []},
        }
        sec_hdr = dict(thin_sec, playlist=pl_id, revision=rev_id)
        cfg = {"ext": {"kind": "org.example.f46-inert/1", "id": f46_cfg_id, "class": "private", "value": value}}
        note = {"ext": {"id": make_id("ext", num), "kind": "org.example.f46-note/1", "class": "personal",
                        "about": [f46_cfg_id, occ_id], "value": tag}}
        place = deepcopy(full_controls[0])
        place["occurrence"]["id"] = occ_id
        raw = "".join(
            json.dumps(r, separators=(",", ":")) + "\n"
            for r in [{"header": head}, rec_row, cfg, note, {"section": sec_hdr}, place]
        ).encode()
        dig = run(caller, path, "unused", "encode-mlb", input_bytes=raw).strip()
        run(codec, path, "--profile", "muzaiten")
        return path, dig, gen

    f46_first = make_f46_doc("f46-alpha", 460, "first", playlist_id, occ_active, rev_2)
    f46_second = make_f46_doc("f46-beta", 461, "second", make_id("playlist", 130), make_id("occurrence", 112), make_id("revision", 131))

    def read_f46_cfg_passages(db_path):
        with closing(sqlite3.connect(f"{db_path.as_uri()}?mode=ro", uri=True)) as db:
            return sorted(
                (dig, seq, decode_cbor(body).get("value"))
                for dig, seq, body in db.execute("SELECT lower(hex(digest)), seq, body FROM ops_portable_inert WHERE kind='ext'")
                if decode_cbor(body).get("id") == f46_cfg_id
            )

    for order_name, pair in (("forward", (f46_first, f46_second)), ("reverse", (f46_second, f46_first))):
        f46_app = new_app(f"f46-{order_name}")
        assert imp(f46_app, pair[0])["playlists"] == 1
        assert f46_app.write()["published"]
        assert imp(f46_app, pair[1])["playlists"] == 1
        src_passages = read_f46_cfg_passages(core_path(f46_app))
        assert [p[2] for p in src_passages] == ["first", "second"], (order_name, src_passages)

        f46_inc = f46_app.write()
        assert f46_inc["published"] and len(f46_app.verify(f46_inc)["segments"]) == 2
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f46_app, f46_inc, f"f46-{order_name}-inc-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (order_name, "inc", side, rep)
        f46_inc_dest = base_dir / f"f46-{order_name}-inc-r1"
        f46_inc_res = restore_pair(f46_app, f46_inc, f46_inc_dest, f"op-f46-{order_name}-inc")
        assert read_f46_cfg_passages(
            f46_inc_dest / "data" / "generations" / f46_inc_res["installed"]["installation"] / "core.sqlite"
        ) == src_passages

        f46_compact = f46_app.write("compact")
        assert f46_compact["published"] and len(f46_app.verify(f46_compact)["segments"]) == 1
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f46_app, f46_compact, f"f46-{order_name}-compact-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (order_name, "compact", side, rep)
        f46_compact_dest = base_dir / f"f46-{order_name}-compact-r1"
        f46_compact_res = restore_pair(f46_app, f46_compact, f46_compact_dest, f"op-f46-{order_name}-compact")
        assert read_f46_cfg_passages(
            f46_compact_dest / "data" / "generations" / f46_compact_res["installed"]["installation"] / "core.sqlite"
        ) == src_passages

        f46_fresh_folder = base_dir / f"f46-{order_name}-fresh-ckpt"
        f46_fresh_folder.mkdir(mode=0o700)
        f46_app.folder = f46_fresh_folder
        f46_fresh = f46_app.write()
        assert f46_fresh["published"] and len(f46_app.verify(f46_fresh)["segments"]) == 1
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f46_app, f46_fresh, f"f46-{order_name}-fresh-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (order_name, "fresh", side, rep)
        f46_fresh_dest = base_dir / f"f46-{order_name}-fresh-r1"
        f46_fresh_res = restore_pair(f46_app, f46_fresh, f46_fresh_dest, f"op-f46-{order_name}-fresh")
        f46_fresh_gen = f46_fresh_res["installed"]["installation"]
        assert read_f46_cfg_passages(f46_fresh_dest / "data" / "generations" / f46_fresh_gen / "core.sqlite") == src_passages
        # Re-backup and second restore also preserve both duplicate-id passages.
        f46_reb = base_dir / f"f46-{order_name}-fresh-reb"
        f46_reb.mkdir(mode=0o700)
        f46_re_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f46_fresh_dest), MUZAITEN_STORE_GENERATION=f46_fresh_gen)
        f46_re_ck = json.loads(run(ctl, "checkpoint", "advance", f46_reb, env=f46_re_env))
        f46_dest2 = base_dir / f"f46-{order_name}-fresh-r2"
        f46_re_tip = point(f46_re_ck)
        f46_res2 = json.loads(run(
            ctl, "checkpoint", "restore", f46_reb, *lineage(f46_re_ck),
            f46_re_tip["generation"], f46_re_tip["sha256"], f46_dest2,
            f"op-f46-{order_name}-fresh-r2", "--own-library", env=f46_re_env,
        ))
        assert read_f46_cfg_passages(
            f46_dest2 / "data" / "generations" / f46_res2["installed"]["installation"] / "core.sqlite"
        ) == src_passages

    # 47. Malformed recovery-portable-inert-extension/1 envelopes (wrong owner,
    # non-private class, negative sequence) are refused with parity across own
    # restore, lone-Core inspection, and lone-History inspection, and a mutated
    # persisted playlist.kind is refused identically by lone-Core inspection and
    # checkpoint advance.
    f47_app = new_app("f47-parity")
    f47_cfg_id = make_id("ext", 810)
    f47_cfg = {"ext": {"kind": "org.example.f47-cfg/1", "id": f47_cfg_id, "class": "private", "value": "settings"}}
    f47_note = {"ext": {"kind": "org.example.f47-note/1", "class": "personal",
                        "about": [f47_cfg_id, occ_active], "value": "use"}}
    f47_doc = make_mlb("f47-initial", 470, thin_sec, full_controls[:1], shared=[rec_row, f47_cfg, f47_note])
    assert imp(f47_app, f47_doc)["playlists"] == 1
    f47_ck = f47_app.write()
    f47_base_folder = f47_app.folder

    for mode, expected_err in (
        ("owner", "another checkpoint origin"),
        ("class", "Invalid recovery inert extension class"),
        ("sequence", "Invalid recovery inert extension sequence"),
        ("intact", None),
    ):
        clone_folder = base_dir / f"f47-{mode}-ckpt"
        shutil.copytree(f47_base_folder, clone_folder, symlinks=True)
        clone_app = Installation.__new__(Installation)
        clone_app.profile = f47_app.profile
        clone_app.folder = clone_folder
        clone_app.generation = f47_app.generation
        clone_app.env = f47_app.env

        def mutate_inert_env(rows, current_mode=mode):
            for row in rows:
                ext = row.get("ext", {})
                if ext.get("kind") == "org.muzaiten.recovery-portable-inert-extension/1":
                    if current_mode == "owner":
                        ext["about"] = [f47_ck["history_origin"]]
                    elif current_mode == "class":
                        ext["class"] = "personal"
                    elif current_mode == "sequence":
                        ext["value"]["sequence"] = -1
            return rows

        f47_mut = rewrite_tip(clone_app, f47_ck, mutate_inert_env)
        dest = base_dir / f"f47-restore-{mode}"
        if expected_err is not None:
            restore_pair(clone_app, f47_mut, dest, f"op-f47-{mode}", status=1, contains=expected_err)
            assert not (dest / "data" / "generations").exists()
            inspect_lone_core(clone_app, f47_mut, f"f47-{mode}-core", status=1, contains=expected_err)
            inspect_lone_history(clone_app, f47_mut, f"f47-{mode}-hist", status=1, contains=expected_err)
        else:
            assert restore_pair(clone_app, f47_mut, dest, f"op-f47-{mode}")["installed"]["installation"]
            for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
                rep = surv_fn(clone_app, f47_mut, f"f47-{mode}-{side}")
                assert rep["relation"] == "at_cut" and rep["changes"] == [], (mode, side, rep)

    with closing(sqlite3.connect(core_path(f47_app))) as db:
        with db:
            db.execute("UPDATE playlist SET kind='queue' WHERE playlist_rid=(SELECT rid FROM identity WHERE public_id=?)",
                       (playlist_id,))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    inspect_lone_core(f47_app, f47_ck, "f47-kind-changed", status=1, contains="disagrees with its header")
    f47_app.write(status=1, contains="disagrees with its header")

    # 48. Rollover on a 16-segment chain where superseded native full-history
    # section rows live only in segment 1 publishes a self-contained root that
    # restores both protected proposals and inspects at_cut on lone History.
    f48_app = new_app("f48-rollover-closure")
    for a_doc, _ in f45_chains:
        assert imp(f48_app, a_doc)["playlists"] == 1
    f48_seg1 = f48_app.write()
    assert f48_seg1["published"] and len(f48_seg1["segments"]) == 1
    for a_doc, b_doc in f45_chains:
        assert imp(f48_app, a_doc, b_doc)["playlists"] == 1
    with closing(sqlite3.connect(core_path(f48_app))) as db:
        with db:
            for a_doc, _ in f45_chains:
                assert db.execute(
                    "DELETE FROM ops_portable_inert WHERE kind<>'ext' AND lower(hex(digest))=?",
                    (a_doc[1],),
                ).rowcount == 11
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f48_cur = f48_app.write()
    assert f48_cur["published"] and len(f48_cur["segments"]) == 2
    for depth in range(3, 17):
        f48_app.call("append")
        f48_cur = f48_app.write()
        assert f48_cur["published"] and len(f48_cur["segments"]) == depth
    f48_app.call("append")
    assert f48_app.call("rollover", f48_app.folder).strip() == "published 1"
    f48_rolled = f48_app.verify(f48_seg1)
    assert len(f48_rolled["segments"]) == 1
    f48_rolled_dump = f48_app.dump(f48_rolled)
    assert sum(
        1 for e in records(f48_rolled_dump, "ext")
        if e["kind"] == "org.muzaiten.recovery-historical-section/1"
    ) == 22
    f48_hist_rep = inspect_lone_history(f48_app, f48_rolled, "f48-rolled-hist")
    assert f48_hist_rep["relation"] == "at_cut" and f48_hist_rep["changes"] == [], f48_hist_rep
    f48_dest1 = base_dir / "f48-rolled-r1"
    f48_res1 = restore_pair(f48_app, f48_rolled, f48_dest1, "op-f48-r1")
    f48_r1_gen = f48_res1["installed"]["installation"]
    with closing(sqlite3.connect(f48_dest1 / "data" / "generations" / f48_r1_gen / "core.sqlite")) as db:
        assert sorted(decode_cbor(b)["id"] for (b,) in db.execute(
            "SELECT body FROM ops_portable_inert WHERE kind='proposal'"
        )) == expected_f45_props
    f48_reb = base_dir / "f48-rebackup"
    f48_reb.mkdir(mode=0o700)
    f48_r1_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f48_dest1), MUZAITEN_STORE_GENERATION=f48_r1_gen)
    f48_reck = json.loads(run(ctl, "checkpoint", "advance", f48_reb, env=f48_r1_env))
    f48_r1_app = Installation.__new__(Installation)
    f48_r1_app.profile = f48_dest1
    f48_r1_app.folder = f48_reb
    f48_r1_app.generation = f48_r1_gen
    f48_r1_app.env = f48_r1_env
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f48_r1_app, f48_reck, f"f48-r1-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)

    # 49. Activating an independent checkpoint into a used installation with
    # --own-library --keep-separate preserves the prior installation's
    # ops_portable_inert historical proposal bodies so the activated generation's
    # first fresh advance succeeds and restores cleanly.
    f49_indep_ckpt = base_dir / "f49-indep-ckpt"
    f49_indep_ckpt.mkdir(mode=0o700)
    f49_indep = Installation(base_dir / "f49-indep-prof", f49_indep_ckpt)
    f49_indep_sum = f49_indep.write()
    f49_indep_tip = point(f49_indep_sum)

    f49_used = new_app("f49-used")
    for a_doc, _ in f45_chains:
        assert imp(f49_used, a_doc)["playlists"] == 1
    for a_doc, b_doc in f45_chains:
        assert imp(f49_used, a_doc, b_doc)["playlists"] == 1
    f49_used_ck = f49_used.write()
    assert sum(
        1 for e in records(f49_used.dump(f49_used_ck), "ext")
        if e["kind"] == "org.muzaiten.recovery-historical-section/1"
    ) == 22

    make_private_tree(f49_used.profile)
    f49_act = json.loads(run(
        ctl, "checkpoint", "activate", f49_indep_ckpt, *lineage(f49_indep_sum),
        f49_indep_tip["generation"], f49_indep_tip["sha256"],
        f49_used.profile, f49_used.generation, "op-f49-act",
        "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(f49_used.profile)),
    ))
    f49_new_gen = f49_act["installed"]["installation"]
    with closing(sqlite3.connect(f"{core_path(f49_used).as_uri()}?mode=ro", uri=True)) as prior_db:
        assert prior_db.execute(
            "SELECT count(*) FROM ops_portable_occurrence_owner WHERE substr(hex(id),1,22) <> hex('occurrence_')"
        ).fetchone()[0] == 0
        f49_prior_owners = set(prior_db.execute(
            "SELECT oi.public_id, pi.public_id FROM occurrence o "
            "JOIN identity oi ON oi.rid=o.occurrence_rid JOIN identity pi ON pi.rid=o.playlist_rid"
        ).fetchall())
        f49_prior_owners |= set(prior_db.execute("SELECT id, owner FROM ops_portable_occurrence_owner").fetchall())
    with closing(sqlite3.connect(f"{core_path(f49_indep).as_uri()}?mode=ro", uri=True)) as src_db:
        f49_src_owners = set(src_db.execute(
            "SELECT oi.public_id, pi.public_id FROM occurrence o "
            "JOIN identity oi ON oi.rid=o.occurrence_rid JOIN identity pi ON pi.rid=o.playlist_rid"
        ).fetchall())
        f49_src_owners |= set(src_db.execute("SELECT id, owner FROM ops_portable_occurrence_owner").fetchall())
    with closing(sqlite3.connect(
        f"{(f49_used.profile / 'data' / 'generations' / f49_new_gen / 'core.sqlite').as_uri()}?mode=ro",
        uri=True,
    )) as db:
        assert sorted(decode_cbor(b)["id"] for (b,) in db.execute(
            "SELECT body FROM ops_portable_inert WHERE kind='proposal'"
        )) == expected_f45_props
        assert db.execute(
            "SELECT count(*) FROM ops_portable_occurrence_owner WHERE substr(hex(id),1,22) <> hex('occurrence_')"
        ).fetchone()[0] == 0
        f49_act_owners = set(db.execute("SELECT id, owner FROM ops_portable_occurrence_owner").fetchall())
        assert f49_act_owners == (f49_prior_owners | f49_src_owners), (f49_act_owners, f49_prior_owners | f49_src_owners)
    f49_new_ckpt = base_dir / "f49-activated-ckpt"
    f49_new_ckpt.mkdir(mode=0o700)
    f49_new_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f49_used.profile), MUZAITEN_STORE_GENERATION=f49_new_gen)
    f49_adv = json.loads(run(ctl, "checkpoint", "advance", f49_new_ckpt, env=f49_new_env))
    assert f49_adv["published"] and len(f49_adv["segments"]) == 1
    f49_act_app = Installation.__new__(Installation)
    f49_act_app.profile = f49_used.profile
    f49_act_app.folder = f49_new_ckpt
    f49_act_app.generation = f49_new_gen
    f49_act_app.env = f49_new_env
    assert sum(
        1 for e in records(f49_act_app.dump(f49_adv), "ext")
        if e["kind"] == "org.muzaiten.recovery-historical-section/1"
    ) == 22
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f49_act_app, f49_adv, f"f49-act-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f49_r1 = base_dir / "f49-act-r1"
    f49_r1_res = restore_pair(f49_act_app, f49_adv, f49_r1, "op-f49-r1")
    with closing(sqlite3.connect(f49_r1 / "data" / "generations" / f49_r1_res["installed"]["installation"] / "core.sqlite")) as db:
        assert sorted(decode_cbor(b)["id"] for (b,) in db.execute(
            "SELECT body FROM ops_portable_inert WHERE kind='proposal'"
        )) == expected_f45_props

    # 50. Activating an independent checkpoint with a divergent order for a
    # historyless prior playlist that retains a private former partitions the
    # proposal cleanly (no former rows in the historyless proposal), preserves
    # the private former separately, and backs up and restores cleanly.
    f50_occ_9 = make_id("occurrence", 9)
    f50_occ_12 = make_id("occurrence", 12)
    f50_occ_77 = make_id("occurrence", 77)
    f50_rev_1 = make_id("revision", 501)
    f50_rev_2 = make_id("revision", 502)
    f50_rev_3 = make_id("revision", 503)
    f50_pl = make_id("playlist", 500)
    f50_note = {"ext": {"kind": "org.example.f50-note/1", "class": "personal",
                        "about": [f50_occ_9], "value": "about-occ-9"}}

    def make_f50_mlb(tag, num, rev, occ_id, *, base_rev=None, parents=(), shared=()):
        path = base_dir / f"{tag}.mlb"
        gen = make_id("generation", num)
        head = {
            "format": "mlb", "version": 1, "draft": 4, "profile": "private",
            "generation": gen, "origin": "origin_00000000000000000000000001",
            "created_at": num * 100,
            "coverage": {"current_state": "complete", "causal_history": "partial"},
            "inventory": {"listeners": [], "histories": [], "playlists": [f50_pl], "collections": []},
        }
        if parents:
            head["base"] = {"generation": parents[-1][2], "sha256": {"$bytes": parents[-1][1]}}
        sec = {"kind": "playlist", "playlist": f50_pl, "revision": rev, "name": f"Pl {tag}", "sources": [src_a]}
        if base_rev:
            sec["base_revision"] = base_rev
        place = deepcopy(full_controls[0])
        place["occurrence"]["id"] = occ_id
        raw = "".join(
            json.dumps(r, separators=(",", ":")) + "\n"
            for r in [{"header": head}, *shared, {"section": sec}, place]
        ).encode()
        dig = run(caller, path, "unused", "encode-mlb", input_bytes=raw).strip()
        base_args = [arg for p, _, _ in parents for arg in ("--base", p)]
        run(codec, path, *base_args, "--profile", "muzaiten")
        return path, dig, gen

    f50_doc1 = make_f50_mlb("f50-doc1", 501, f50_rev_1, f50_occ_9, shared=[rec_row, f50_note])
    f50_doc2 = make_f50_mlb("f50-doc2", 502, f50_rev_2, f50_occ_12, base_rev=f50_rev_1, parents=[f50_doc1])
    f50_doc_indep = make_f50_mlb("f50-indep", 503, f50_rev_3, f50_occ_77, shared=[rec_row])

    f50_used = new_app("f50-used")
    assert imp(f50_used, f50_doc1)["playlists"] == 1
    assert imp(f50_used, f50_doc1, f50_doc2)["playlists"] == 1
    assert imp(f49_indep, f50_doc_indep)["playlists"] == 1
    f50_src_sum = f49_indep.write()
    f50_src_tip = point(f50_src_sum)

    make_private_tree(f50_used.profile)
    f50_act = json.loads(run(
        ctl, "checkpoint", "activate", f49_indep_ckpt, *lineage(f50_src_sum),
        f50_src_tip["generation"], f50_src_tip["sha256"],
        f50_used.profile, f50_used.generation, "op-f50-act",
        "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(f50_used.profile)),
    ))
    f50_new_gen = f50_act["installed"]["installation"]
    with closing(sqlite3.connect(f50_used.profile / "data" / "generations" / f50_new_gen / "core.sqlite")) as db:
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (f50_pl,)).fetchone()[0]
        prop_kinds = [
            (k, decode_cbor(b)["id"])
            for k, b in db.execute(
                "SELECT kind, body FROM ops_portable_proposal_record WHERE playlist_rid=? ORDER BY seq",
                (pl_rid,),
            )
        ]
        assert prop_kinds == [("occurrence", f50_occ_12)], prop_kinds
        held_occs = db.execute(
            "SELECT i.public_id, o.current FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid "
            "WHERE o.playlist_rid=? ORDER BY o.current DESC, o.place, i.public_id",
            (pl_rid,),
        ).fetchall()
        assert held_occs == [(f50_occ_77, 1), (f50_occ_9, 0)], held_occs

    f50_new_ckpt = base_dir / "f50-activated-ckpt"
    f50_new_ckpt.mkdir(mode=0o700)
    f50_new_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f50_used.profile), MUZAITEN_STORE_GENERATION=f50_new_gen)
    f50_adv = json.loads(run(ctl, "checkpoint", "advance", f50_new_ckpt, env=f50_new_env))
    assert f50_adv["published"] and len(f50_adv["segments"]) == 1
    f50_act_app = Installation.__new__(Installation)
    f50_act_app.profile = f50_used.profile
    f50_act_app.folder = f50_new_ckpt
    f50_act_app.generation = f50_new_gen
    f50_act_app.env = f50_new_env
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f50_act_app, f50_adv, f"f50-act-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f50_r1 = base_dir / "f50-act-r1"
    f50_r1_res = restore_pair(f50_act_app, f50_adv, f50_r1, "op-f50-r1")
    with closing(sqlite3.connect(f50_r1 / "data" / "generations" / f50_r1_res["installed"]["installation"] / "core.sqlite")) as db:
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (f50_pl,)).fetchone()[0]
        assert db.execute(
            "SELECT i.public_id, o.current FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid "
            "WHERE o.playlist_rid=? ORDER BY o.current DESC, o.place, i.public_id",
            (pl_rid,),
        ).fetchall() == [(f50_occ_77, 1), (f50_occ_9, 0)]

    # 51. An active personal extension sharing the same ext.id as a referenced
    # inert configuration preserves both across fresh/incremental/compact backups,
    # restore, and lone-Core / lone-History survivor inspection in both import orders.
    f51_shared_id = make_id("ext", 810)
    f51_cfg_row = {"ext": {"kind": "org.example.f51-cfg/1", "id": f51_shared_id,
                           "class": "private", "value": "settings"}}
    f51_note_row = {"ext": {"id": make_id("ext", 811), "kind": "org.example.f51-note/1",
                            "class": "personal", "about": [f51_shared_id, occ_active], "value": "use-cfg"}}
    f51_active_row = {"ext": {"id": f51_shared_id, "kind": "org.example.f51-active/1",
                              "class": "personal", "about": [RECORDING], "value": "active-ext"}}
    f51_cfg_doc = make_mlb("f51-cfg", 510, thin_sec, full_controls[:1], shared=[rec_row, f51_cfg_row, f51_note_row])
    f51_act_pl = make_id("playlist", 511)
    f51_act_occ = make_id("occurrence", 511)
    f51_act_place = deepcopy(full_controls[0])
    f51_act_place["occurrence"]["id"] = f51_act_occ
    f51_act_path = base_dir / "f51-active.mlb"
    f51_act_gen = make_id("generation", 511)
    f51_act_head = {
        "format": "mlb", "version": 1, "draft": 4, "profile": "private",
        "generation": f51_act_gen, "origin": "origin_00000000000000000000000001",
        "created_at": 51100,
        "coverage": {"current_state": "complete", "causal_history": "partial"},
        "inventory": {"listeners": [], "histories": [], "playlists": [f51_act_pl], "collections": []},
    }
    f51_act_raw = "".join(
        json.dumps(r, separators=(",", ":")) + "\n"
        for r in [
            {"header": f51_act_head}, rec_row, f51_active_row,
            {"section": dict(thin_sec, playlist=f51_act_pl, revision=make_id("revision", 511))}, f51_act_place,
        ]
    ).encode()
    f51_act_dig = run(caller, f51_act_path, "unused", "encode-mlb", input_bytes=f51_act_raw).strip()
    run(codec, f51_act_path, "--profile", "muzaiten")
    f51_act_doc = (f51_act_path, f51_act_dig, f51_act_gen)

    def assert_f51_both_held(db_path, tag):
        with closing(sqlite3.connect(f"{db_path.as_uri()}?mode=ro", uri=True)) as db:
            active_bodies = [
                decode_cbor(b) for (b,) in db.execute(
                    "SELECT r.body FROM record r JOIN identity i ON i.rid=r.rid "
                    "WHERE i.public_id=? AND r.kind='ext'",
                    (f51_shared_id,),
                )
            ]
            inert_bodies = [
                decode_cbor(b) for (b,) in db.execute(
                    "SELECT body FROM ops_portable_inert WHERE kind='ext'"
                )
                if decode_cbor(b).get("id") == f51_shared_id
            ]
            assert len(active_bodies) == 1 and active_bodies[0]["value"] == "active-ext", (tag, active_bodies)
            assert len(inert_bodies) == 1 and inert_bodies[0]["value"] == "settings", (tag, inert_bodies)

    for order_name, pair in (("cfg-first", (f51_cfg_doc, f51_act_doc)), ("active-first", (f51_act_doc, f51_cfg_doc))):
        f51_app = new_app(f"f51-{order_name}")
        assert imp(f51_app, pair[0])["playlists"] == 1
        assert f51_app.write()["published"]
        assert imp(f51_app, pair[1])["playlists"] == 1
        assert_f51_both_held(core_path(f51_app), f"{order_name}-live")

        f51_inc = f51_app.write()
        assert f51_inc["published"] and len(f51_inc["segments"]) == 2
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f51_app, f51_inc, f"f51-{order_name}-inc-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (order_name, "inc", side, rep)

        f51_compact = f51_app.write("compact")
        assert f51_compact["published"] and len(f51_compact["segments"]) == 1
        assert any(
            e["kind"] == "org.muzaiten.recovery-portable-inert-extension/1"
            and e["value"]["body"].get("id") == f51_shared_id
            and e["value"]["body"].get("value") == "settings"
            for e in records(f51_app.dump(f51_compact), "ext")
        )
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f51_app, f51_compact, f"f51-{order_name}-compact-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (order_name, "compact", side, rep)
        f51_r_compact = base_dir / f"f51-{order_name}-compact-r1"
        f51_r_compact_res = restore_pair(f51_app, f51_compact, f51_r_compact, f"op-f51-{order_name}-compact")
        assert_f51_both_held(
            f51_r_compact / "data" / "generations" / f51_r_compact_res["installed"]["installation"] / "core.sqlite",
            f"{order_name}-compact-restored",
        )

        f51_fresh_dir = base_dir / f"f51-{order_name}-fresh-ckpt"
        f51_fresh_dir.mkdir(mode=0o700)
        f51_app.folder = f51_fresh_dir
        f51_fresh = f51_app.write()
        assert f51_fresh["published"] and len(f51_fresh["segments"]) == 1
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f51_app, f51_fresh, f"f51-{order_name}-fresh-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (order_name, "fresh", side, rep)
        f51_r_fresh = base_dir / f"f51-{order_name}-fresh-r1"
        f51_r_fresh_res = restore_pair(f51_app, f51_fresh, f51_r_fresh, f"op-f51-{order_name}-fresh")
        assert_f51_both_held(
            f51_r_fresh / "data" / "generations" / f51_r_fresh_res["installed"]["installation"] / "core.sqlite",
            f"{order_name}-fresh-restored",
        )

    # Negative control: deleting inert ext 810 while active ext 810 stays held
    # is detected by lone Core as a missing inert-extension divergence.
    with closing(sqlite3.connect(core_path(f51_app))) as db:
        with db:
            db.execute("DELETE FROM ops_portable_inert WHERE kind='ext'")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f51_div = inspect_lone_core(f51_app, f51_fresh, "f51-lost-inert")
    assert f51_div["relation"] == "divergent" and any(
        c["record_type"] == "inert-extension" and c["kind"] == "missing_from_survivor"
        for c in f51_div["changes"]
    ), f51_div

    # 52. Flipping a playlist section kind to queue in the tip of a two-segment
    # checkpoint is refused across verification, own restore, compaction,
    # lone-Core inspection, and lone-History inspection.
    f52_base = make_mlb("f52-base", 520, dict(thin_sec, revision=rev_1), full_controls[:1], shared=shared_rec)
    f52_next = make_mlb("f52-next", 521, dict(thin_sec, revision=rev_2, base_revision=rev_1, name="Renamed"),
                        full_controls[:1], parents=[f52_base])
    f52_app = new_app("f52-kind-flip")
    assert imp(f52_app, f52_base)["playlists"] == 1
    f52_seg1 = f52_app.write()
    assert f52_seg1["published"] and len(f52_seg1["segments"]) == 1
    assert imp(f52_app, f52_base, f52_next)["playlists"] == 1
    f52_seg2 = f52_app.write()
    assert f52_seg2["published"] and len(f52_seg2["segments"]) == 2

    f52_rows = [json.loads(line) for line in run(
        codec, "dump", *f52_app.with_base(f52_seg2), "--profile", "muzaiten"
    ).splitlines()]
    f52_mut_rows = []
    f52_flipped = False
    for row in f52_rows:
        if "trailer" in row:
            continue
        if "section" in row and row["section"]["playlist"] == playlist_id:
            row["section"]["kind"] = "queue"
            f52_flipped = True
        f52_mut_rows.append(row)
    assert f52_flipped
    f52_files = f52_app.files(f52_seg2)
    f52_new_sha = run(
        caller, f52_files[-1], "unused", "encode-mlb",
        input_bytes="".join(json.dumps(r, separators=(",", ":")) + "\n" for r in f52_mut_rows).encode(),
    ).strip()
    run(codec, f52_files[-1], "--base", f52_files[0], "--profile", "muzaiten")
    f52_manifest = f52_app.directory(f52_seg2) / "current.cbor"
    f52_manifest.write_bytes(f52_manifest.read_bytes().replace(
        bytes.fromhex(point(f52_seg2)["sha256"]), bytes.fromhex(f52_new_sha)
    ))
    f52_tampered = deepcopy(f52_seg2)
    f52_tampered["segments"][-1]["sha256"] = f52_new_sha
    f52_app.verify(f52_tampered, status=1, contains="changes playlist document kind")
    f52_dest = base_dir / "f52-flip-refused"
    restore_pair(f52_app, f52_tampered, f52_dest, "op-f52", status=1, contains="did not verify")
    assert not (f52_dest / "data" / "generations").exists()
    f52_app.write("compact", status=1, contains="changes playlist document kind")
    inspect_lone_core(f52_app, f52_tampered, "f52-core", status=1, contains="did not verify")
    inspect_lone_history(f52_app, f52_tampered, "f52-hist", status=1, contains="did not verify")

    # 53. Fresh capture refuses malformed inert and scoped extension coordinates
    # (negative inert seq, non-32-byte digest, invalid carrier 244, and seq=0
    # in ops_portable_extension_source) without publishing or silently coercing.
    for case_name, sql, expected_err in (
        ("inert-neg-seq", "UPDATE ops_portable_inert SET seq=-1 WHERE kind='ext'", "Invalid inert portable extension sequence"),
        ("inert-short-dig", "UPDATE ops_portable_inert SET digest=X'01' WHERE kind='ext'", "Invalid inert portable extension digest"),
        ("inert-bad-carrier", "UPDATE ops_portable_inert SET carrier=244 WHERE kind='ext'", "Invalid portable carrier"),
        ("passage-zero-seq", "UPDATE ops_portable_extension_source SET seq=0", "Invalid scoped recovery passage"),
        ("passage-short-dig", "PRAGMA foreign_keys=OFF; UPDATE ops_portable_scope SET digest=X'01'; UPDATE ops_portable_extension_source SET digest=X'01';", "Invalid scoped portable passage digest"),
    ):
        f53_app = new_app(f"f53-{case_name}")
        assert imp(f53_app, f47_doc)["playlists"] == 1
        with closing(sqlite3.connect(core_path(f53_app))) as db:
            db.executescript(sql)
            db.commit()
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        f53_app.write(status=1, contains=expected_err)

    # 54. Scoped passages with unsupported scope fields or contradictory
    # (digest, sequence) / (digest) records are refused identically by own
    # restore, compaction, lone-Core inspection, and lone-History inspection.
    def canonical_ext_key(row):
        def convert(v):
            if isinstance(v, dict):
                if list(v.keys()) == ["$bytes"] and isinstance(v["$bytes"], str):
                    return bytes.fromhex(v["$bytes"])
                return {k: convert(val) for k, val in v.items()}
            if isinstance(v, list):
                return [convert(x) for x in v]
            return v
        return (row["ext"]["kind"], encode_cbor_val(convert(row)))

    def sort_ext_rows(rows):
        ext_indices = [idx for idx, r in enumerate(rows) if "ext" in r]
        sorted_exts = sorted((rows[idx] for idx in ext_indices), key=canonical_ext_key)
        out = list(rows)
        for idx, ext_row in zip(ext_indices, sorted_exts):
            out[idx] = ext_row
        return out

    for case_name, expected_err in (
        ("bad-scope-field", "Invalid recovery passage scope"),
        ("conflict-record", "Recovery passage disagrees about its source record"),
        ("conflict-scope", "Recovery passage disagrees about its source scope"),
    ):
        f54_app = new_app(f"f54-{case_name}")
        assert imp(f54_app, f47_doc)["playlists"] == 1
        f54_ck = f54_app.write()

        def mutate_passage(rows, mode=case_name):
            out = []
            found = False
            for row in rows:
                out.append(row)
                ext = row.get("ext", {})
                if not found and ext.get("kind") == "org.muzaiten.recovery-portable-passage/1":
                    found = True
                    if mode == "bad-scope-field":
                        ext["value"]["scope"]["unsupported"] = "bad"
                    elif mode == "conflict-record":
                        dup = deepcopy(row)
                        dup["ext"]["value"]["body"]["value"] = "conflicting-body"
                        out.append(dup)
                    elif mode == "conflict-scope":
                        dup = deepcopy(row)
                        dup["ext"]["value"]["sequence"] = ext["value"]["sequence"] + 1
                        dup["ext"]["value"]["scope"]["origin"] = make_id("origin", 99)
                        out.append(dup)
            assert found
            return sort_ext_rows(out)

        f54_mut = rewrite_tip(f54_app, f54_ck, mutate_passage)
        f54_dest = base_dir / f"f54-{case_name}-refused"
        restore_pair(f54_app, f54_mut, f54_dest, f"op-f54-{case_name}", status=1, contains=expected_err)
        assert not (f54_dest / "data" / "generations").exists()
        f54_app.write("compact", status=1, contains=expected_err)
        inspect_lone_core(f54_app, f54_mut, f"f54-{case_name}-core", status=1, contains=expected_err)
        inspect_lone_history(f54_app, f54_mut, f"f54-{case_name}-hist", status=1, contains=expected_err)

    # 55. Conflicting duplicate rows or headers of an unapplied order proposal
    # are refused identically by own restore, compaction, lone-Core inspection,
    # and lone-History inspection.
    for case_name, expected_err in (
        ("conflict-row", "Contradictory recovery proposal row"),
        ("conflict-header", "Contradictory recovery proposal header"),
    ):
        f55_app = new_app(f"f55-{case_name}")
        assert imp(f55_app, p38_other)["playlists"] == 1
        assert imp(f55_app, p38_competing)["proposals"] == 1
        f55_ck = f55_app.write()
        assert f55_ck["published"] and len(f55_ck["segments"]) == 1

        def mutate_proposal(rows, mode=case_name):
            out = []
            found = False
            for row in rows:
                out.append(row)
                ext = row.get("ext", {})
                if found or ext.get("kind") != "org.muzaiten.recovery-portable-order-proposal/1":
                    continue
                if mode == "conflict-row" and ext["value"].get("record") == "occurrence":
                    dup = deepcopy(row)
                    dup["ext"]["value"]["body"]["display"]["title"] = "Zirst Light"
                    out.append(dup)
                    found = True
                elif mode == "conflict-header" and ext["value"].get("record") == "header":
                    dup = deepcopy(row)
                    dup["ext"]["value"]["body"]["name"] = "Conflicting Name"
                    out.append(dup)
                    found = True
            assert found
            return sort_ext_rows(out)

        f55_mut = rewrite_tip(f55_app, f55_ck, mutate_proposal)
        f55_dest = base_dir / f"f55-{case_name}-refused"
        restore_pair(f55_app, f55_mut, f55_dest, f"op-f55-{case_name}", status=1, contains=expected_err)
        assert not (f55_dest / "data" / "generations").exists()
        f55_app.write("compact", status=1, contains=expected_err)
        inspect_lone_core(f55_app, f55_mut, f"f55-{case_name}-core", status=1, contains=expected_err)
        inspect_lone_history(f55_app, f55_mut, f"f55-{case_name}-hist", status=1, contains=expected_err)

    # 56. Activation retains listen-referenced occurrences carried in divergent
    # prior playlists (with remapped source coordinates), preserves valid
    # occurrence ownership when copying existing prior proposals, and refuses
    # activation if a standard or recovery listen witness targets an absent
    # occurrence.
    f56_pl = make_id("playlist", 560)
    f56_occ_12 = make_id("occurrence", 561)
    f56_occ_77 = make_id("occurrence", 562)
    f56_rev_1 = make_id("revision", 561)
    f56_rev_2 = make_id("revision", 562)

    def make_f56_mlb(tag, num, rev, occ_id, src_entry):
        path = base_dir / f"{tag}.mlb"
        gen = make_id("generation", num)
        head = {
            "format": "mlb", "version": 1, "draft": 4, "profile": "private",
            "generation": gen, "origin": "origin_00000000000000000000000001",
            "created_at": num * 100,
            "coverage": {"current_state": "complete", "causal_history": "partial"},
            "inventory": {"listeners": [], "histories": [], "playlists": [f56_pl], "collections": []},
        }
        sec = {"kind": "playlist", "playlist": f56_pl, "revision": rev, "name": f"Pl {tag}", "sources": [src_entry]}
        place = deepcopy(full_controls[0])
        place["occurrence"]["id"] = occ_id
        raw = "".join(
            json.dumps(r, separators=(",", ":")) + "\n"
            for r in [{"header": head}, rec_row, {"section": sec}, place]
        ).encode()
        dig = run(caller, path, "unused", "encode-mlb", input_bytes=raw).strip()
        run(codec, path, "--profile", "muzaiten")
        return path, dig, gen

    f56_doc_used = make_f56_mlb("f56-used", 561, f56_rev_1, f56_occ_12, src_a)
    f56_doc_src = make_f56_mlb("f56-src", 562, f56_rev_2, f56_occ_77, src_b)

    f56_src_ckpt = base_dir / "f56-src-ckpt"
    f56_src_ckpt.mkdir(mode=0o700)
    f56_src = Installation(base_dir / "f56-src-prof", f56_src_ckpt)
    assert imp(f56_src, f56_doc_src)["playlists"] == 1
    f56_src_sum = f56_src.write()
    f56_src_tip = point(f56_src_sum)

    f56_used = new_app("f56-used")
    assert imp(f56_used, f56_doc_used)["playlists"] == 1
    # Also include an existing prior proposal so copying prior proposals checks
    # occurrence ownership without dangling string views.
    assert imp(f56_used, p38_other)["playlists"] == 1
    assert imp(f56_used, p38_competing)["proposals"] == 1
    f56_listen_id = f56_used.call("listen-place", f56_occ_12).strip()
    assert f56_listen_id.startswith("listen_"), f56_listen_id
    assert f56_used.write()["published"]

    # Negative control: a prior recovery witness contradicting a standard listen
    # (or referencing an absent occurrence) refuses activation before installing.
    f56_bad_prof = base_dir / "f56-bad-witness-prof"
    shutil.copytree(f56_used.profile, f56_bad_prof, ignore=shutil.ignore_patterns("*.lock"))
    make_private_tree(f56_bad_prof)
    with closing(sqlite3.connect(f56_bad_prof / "data" / "generations" / f56_used.generation / "history.sqlite")) as hdb:
        with hdb:
            hdb.execute(
                "INSERT INTO history_recovery_occurrence VALUES(?, ?)",
                (f56_listen_id, make_id("occurrence", 569)),
            )
        hdb.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    run(caller, f56_bad_prof, f56_used.generation, "append")
    run(
        ctl, "checkpoint", "activate", f56_src_ckpt, *lineage(f56_src_sum),
        f56_src_tip["generation"], f56_src_tip["sha256"],
        f56_bad_prof, f56_used.generation, "op-f56-bad-witness",
        "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(f56_bad_prof)),
        status=1, contains="contradictory occurrence witness",
    )

    # Also check a recovery witness on a listen with no standard occurrence
    # pointing to an absent occurrence refuses activation cleanly.
    f56_absent_prof = base_dir / "f56-absent-witness-prof"
    shutil.copytree(f56_used.profile, f56_absent_prof, ignore=shutil.ignore_patterns("*.lock"))
    make_private_tree(f56_absent_prof)
    with closing(sqlite3.connect(f56_absent_prof / "data" / "generations" / f56_used.generation / "history.sqlite")) as hdb:
        plain_listen = hdb.execute(
            "SELECT i.public_id FROM history_record r JOIN history_identity i USING(rid) "
            "WHERE r.kind='listen' AND i.public_id<>? LIMIT 1",
            (f56_listen_id,),
        ).fetchone()[0]
        with hdb:
            hdb.execute(
                "INSERT INTO history_recovery_occurrence VALUES(?, ?)",
                (plain_listen, make_id("occurrence", 569)),
            )
        hdb.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    run(caller, f56_absent_prof, f56_used.generation, "append")
    run(
        ctl, "checkpoint", "activate", f56_src_ckpt, *lineage(f56_src_sum),
        f56_src_tip["generation"], f56_src_tip["sha256"],
        f56_absent_prof, f56_used.generation, "op-f56-absent-witness",
        "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(f56_absent_prof)),
        status=1, contains="absent from the checkpoint",
    )

    make_private_tree(f56_used.profile)
    f56_act = json.loads(run(
        ctl, "checkpoint", "activate", f56_src_ckpt, *lineage(f56_src_sum),
        f56_src_tip["generation"], f56_src_tip["sha256"],
        f56_used.profile, f56_used.generation, "op-f56-act",
        "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(f56_used.profile)),
    ))
    f56_new_gen = f56_act["installed"]["installation"]
    with closing(sqlite3.connect(f56_used.profile / "data" / "generations" / f56_new_gen / "core.sqlite")) as db:
        assert db.execute(
            "SELECT count(*) FROM ops_portable_occurrence_owner WHERE substr(hex(id),1,22) <> hex('occurrence_')"
        ).fetchone()[0] == 0
        owners = set(db.execute("SELECT id, owner FROM ops_portable_occurrence_owner").fetchall())
        assert {(f56_occ_12, f56_pl), (f56_occ_77, f56_pl)} <= owners, owners
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (f56_pl,)).fetchone()[0]
        held_occs = [
            (oid, cur, decode_cbor(body))
            for oid, cur, body in db.execute(
                "SELECT i.public_id, o.current, o.body FROM occurrence o "
                "JOIN identity i ON i.rid=o.occurrence_rid WHERE o.playlist_rid=? "
                "ORDER BY o.current DESC, o.place, i.public_id",
                (pl_rid,),
            )
        ]
        assert [(oid, cur) for oid, cur, _ in held_occs] == [(f56_occ_77, 1), (f56_occ_12, 0)], held_occs
        hdr = decode_cbor(db.execute("SELECT header FROM playlist WHERE playlist_rid=?", (pl_rid,)).fetchone()[0])
        sources = hdr["sources"]
        assert sources == [src_b, src_a], sources
        assert sources[held_occs[0][2]["source"]["source"]] == src_b
        assert sources[held_occs[1][2]["source"]["source"]] == src_a

    f56_new_ckpt = base_dir / "f56-act-ckpt"
    f56_new_ckpt.mkdir(mode=0o700)
    f56_new_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f56_used.profile), MUZAITEN_STORE_GENERATION=f56_new_gen)
    f56_adv = json.loads(run(ctl, "checkpoint", "advance", f56_new_ckpt, env=f56_new_env))
    assert f56_adv["published"] and len(f56_adv["segments"]) == 1
    f56_act_app = Installation.__new__(Installation)
    f56_act_app.profile = f56_used.profile
    f56_act_app.folder = f56_new_ckpt
    f56_act_app.generation = f56_new_gen
    f56_act_app.env = f56_new_env
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f56_act_app, f56_adv, f"f56-act-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f56_r1 = base_dir / "f56-act-r1"
    f56_r1_res = restore_pair(f56_act_app, f56_adv, f56_r1, "op-f56-r1")
    with closing(sqlite3.connect(f56_r1 / "data" / "generations" / f56_r1_res["installed"]["installation"] / "core.sqlite")) as db:
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (f56_pl,)).fetchone()[0]
        assert db.execute(
            "SELECT i.public_id, o.current FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid "
            "WHERE o.playlist_rid=? ORDER BY o.current DESC, o.place, i.public_id",
            (pl_rid,),
        ).fetchall() == [(f56_occ_77, 1), (f56_occ_12, 0)]

    # 57. Activation at equal revision and current order reconciles compatible
    # full history from the prior playlist into the installed playlist and
    # preserves incompatible full history as a validated proposal.
    f57_full_doc = make_mlb("f57-full", 570, active_section, full_controls, shared=shared_rec)
    f57_hl_compat_sec = {k: v for k, v in active_section.items() if k != "history"}
    f57_hl_compat_doc = make_mlb("f57-hl-compat", 571, f57_hl_compat_sec, full_controls[:1], shared=shared_rec)
    f57_hl_incomp_sec = dict(f57_hl_compat_sec, sources=[src_b])
    f57_hl_incomp_doc = make_mlb("f57-hl-incomp", 572, f57_hl_incomp_sec, full_controls[:1], shared=shared_rec)

    f57_used = new_app("f57-used")
    assert imp(f57_used, f57_full_doc)["playlists"] == 1
    assert f57_used.write()["published"]

    # (a) Compatible historyless source reconciles all 8 prior control rows.
    f57_compat_ckpt = base_dir / "f57-compat-src-ckpt"
    f57_compat_ckpt.mkdir(mode=0o700)
    f57_compat_src = Installation(base_dir / "f57-compat-src-prof", f57_compat_ckpt)
    assert imp(f57_compat_src, f57_hl_compat_doc)["playlists"] == 1
    f57_compat_sum = f57_compat_src.write()
    f57_compat_tip = point(f57_compat_sum)

    f57_used_compat = base_dir / "f57-used-compat-prof"
    shutil.copytree(f57_used.profile, f57_used_compat, ignore=shutil.ignore_patterns("*.lock"))
    make_private_tree(f57_used_compat)
    f57_act_compat = json.loads(run(
        ctl, "checkpoint", "activate", f57_compat_ckpt, *lineage(f57_compat_sum),
        f57_compat_tip["generation"], f57_compat_tip["sha256"],
        f57_used_compat, f57_used.generation, "op-f57-compat",
        "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(f57_used_compat)),
    ))
    f57_compat_gen = f57_act_compat["installed"]["installation"]
    with closing(sqlite3.connect(f57_used_compat / "data" / "generations" / f57_compat_gen / "core.sqlite")) as db:
        assert db.execute(
            "SELECT count(*) FROM ops_portable_occurrence_owner WHERE substr(hex(id),1,22) <> hex('occurrence_')"
        ).fetchone()[0] == 0
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
        hdr = decode_cbor(db.execute("SELECT header FROM playlist WHERE playlist_rid=?", (pl_rid,)).fetchone()[0])
        assert hdr.get("history") == "full", hdr
        ctrl_rows = db.execute(
            "SELECT kind, record_id FROM playlist_history WHERE playlist_rid=? ORDER BY seq", (pl_rid,)
        ).fetchall()
        assert len(ctrl_rows) == 8 and ("version", ver_1) in ctrl_rows, ctrl_rows
        assert db.execute(
            "SELECT count(*) FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,)
        ).fetchone()[0] == 0
    f57_compat_adv_dir = base_dir / "f57-compat-adv-ckpt"
    f57_compat_adv_dir.mkdir(mode=0o700)
    f57_compat_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f57_used_compat), MUZAITEN_STORE_GENERATION=f57_compat_gen)
    f57_compat_adv = json.loads(run(ctl, "checkpoint", "advance", f57_compat_adv_dir, env=f57_compat_env))
    assert f57_compat_adv["published"] and len(f57_compat_adv["segments"]) == 1
    f57_compat_app = Installation.__new__(Installation)
    f57_compat_app.profile = f57_used_compat
    f57_compat_app.folder = f57_compat_adv_dir
    f57_compat_app.generation = f57_compat_gen
    f57_compat_app.env = f57_compat_env
    assert any(v["id"] == ver_1 for v in records(f57_compat_app.dump(f57_compat_adv), "version"))
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f57_compat_app, f57_compat_adv, f"f57-compat-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f57_compat_r1 = base_dir / "f57-compat-r1"
    f57_compat_r1_res = restore_pair(f57_compat_app, f57_compat_adv, f57_compat_r1, "op-f57-compat-r1")
    with closing(sqlite3.connect(
        f57_compat_r1 / "data" / "generations" / f57_compat_r1_res["installed"]["installation"] / "core.sqlite"
    )) as db:
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
        assert db.execute("SELECT count(*) FROM playlist_history WHERE playlist_rid=?", (pl_rid,)).fetchone()[0] == 8

    # (b) Incompatible source table at equal revision/order preserves the prior
    # full history as a validated portable order proposal.
    f57_incomp_ckpt = base_dir / "f57-incomp-src-ckpt"
    f57_incomp_ckpt.mkdir(mode=0o700)
    f57_incomp_src = Installation(base_dir / "f57-incomp-src-prof", f57_incomp_ckpt)
    assert imp(f57_incomp_src, f57_hl_incomp_doc)["playlists"] == 1
    f57_incomp_sum = f57_incomp_src.write()
    f57_incomp_tip = point(f57_incomp_sum)

    f57_used_incomp = base_dir / "f57-used-incomp-prof"
    shutil.copytree(f57_used.profile, f57_used_incomp, ignore=shutil.ignore_patterns("*.lock"))
    make_private_tree(f57_used_incomp)
    f57_act_incomp = json.loads(run(
        ctl, "checkpoint", "activate", f57_incomp_ckpt, *lineage(f57_incomp_sum),
        f57_incomp_tip["generation"], f57_incomp_tip["sha256"],
        f57_used_incomp, f57_used.generation, "op-f57-incomp",
        "--own-library", "--keep-separate",
        env=dict(os.environ, MUZAITEN_STATE_ROOT=str(f57_used_incomp)),
    ))
    f57_incomp_gen = f57_act_incomp["installed"]["installation"]
    with closing(sqlite3.connect(f57_used_incomp / "data" / "generations" / f57_incomp_gen / "core.sqlite")) as db:
        assert db.execute(
            "SELECT count(*) FROM ops_portable_occurrence_owner WHERE substr(hex(id),1,22) <> hex('occurrence_')"
        ).fetchone()[0] == 0
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
        prop_rows = [
            (k, decode_cbor(b).get("id"))
            for k, b in db.execute(
                "SELECT kind, body FROM ops_portable_proposal_record WHERE playlist_rid=? ORDER BY seq", (pl_rid,)
            )
        ]
        assert len(prop_rows) == 10 and ("version", ver_1) in prop_rows, prop_rows
    f57_incomp_adv_dir = base_dir / "f57-incomp-adv-ckpt"
    f57_incomp_adv_dir.mkdir(mode=0o700)
    f57_incomp_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f57_used_incomp), MUZAITEN_STORE_GENERATION=f57_incomp_gen)
    f57_incomp_adv = json.loads(run(ctl, "checkpoint", "advance", f57_incomp_adv_dir, env=f57_incomp_env))
    assert f57_incomp_adv["published"] and len(f57_incomp_adv["segments"]) == 1
    f57_incomp_app = Installation.__new__(Installation)
    f57_incomp_app.profile = f57_used_incomp
    f57_incomp_app.folder = f57_incomp_adv_dir
    f57_incomp_app.generation = f57_incomp_gen
    f57_incomp_app.env = f57_incomp_env
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f57_incomp_app, f57_incomp_adv, f"f57-incomp-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)

    # 58. Losing a previously protected inert configuration while its active
    # namesake survives is refused immediately on advance and on 16-segment
    # rollover, keeping the verified chain intact and restorable, while intact
    # 16-segment rollover preserves both bodies.
    f58_app = new_app("f58-rollover-inert")
    assert imp(f58_app, f51_cfg_doc)["playlists"] == 1
    assert imp(f58_app, f51_act_doc)["playlists"] == 1
    f58_seg1 = f58_app.write()
    assert f58_seg1["published"] and len(f58_seg1["segments"]) == 1

    # Immediate advance refusal on a copy that loses the inert config row.
    f58_imm_prof = base_dir / "f58-imm-prof"
    f58_imm_ckpt = base_dir / "f58-imm-ckpt"
    shutil.copytree(f58_app.profile, f58_imm_prof, ignore=shutil.ignore_patterns("*.lock"))
    shutil.copytree(f58_app.folder, f58_imm_ckpt, symlinks=True)
    make_private_tree(f58_imm_prof)
    f58_imm = Installation.__new__(Installation)
    f58_imm.profile = f58_imm_prof
    f58_imm.folder = f58_imm_ckpt
    f58_imm.generation = f58_app.generation
    f58_imm.env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f58_imm_prof), MUZAITEN_STORE_GENERATION=f58_imm.generation)
    with closing(sqlite3.connect(core_path(f58_imm))) as db:
        with db:
            assert db.execute("DELETE FROM ops_portable_inert WHERE kind='ext'").rowcount == 1
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f58_imm.call("append")
    f58_imm.write(status=1, contains="lost previously protected holdings")
    assert len(f58_imm.verify(f58_seg1)["segments"]) == 1

    # Cleanly advance to 16 segments with both bodies intact, then test both
    # intact rollover (succeeds, preserves both) and lost-inert rollover
    # (refuses and keeps the 16-segment verified chain restorable).
    f58_cur = f58_seg1
    for depth in range(2, 17):
        f58_app.call("append")
        f58_cur = f58_app.write()
        assert f58_cur["published"] and len(f58_cur["segments"]) == depth

    f58_lost_prof = base_dir / "f58-lost-roll-prof"
    f58_lost_ckpt = base_dir / "f58-lost-roll-ckpt"
    shutil.copytree(f58_app.profile, f58_lost_prof, ignore=shutil.ignore_patterns("*.lock"))
    shutil.copytree(f58_app.folder, f58_lost_ckpt, symlinks=True)
    make_private_tree(f58_lost_prof)
    f58_lost = Installation.__new__(Installation)
    f58_lost.profile = f58_lost_prof
    f58_lost.folder = f58_lost_ckpt
    f58_lost.generation = f58_app.generation
    f58_lost.env = dict(os.environ, MUZAITEN_STATE_ROOT=str(f58_lost_prof), MUZAITEN_STORE_GENERATION=f58_lost.generation)
    with closing(sqlite3.connect(core_path(f58_lost))) as db:
        with db:
            assert db.execute("DELETE FROM ops_portable_inert WHERE kind='ext'").rowcount == 1
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f58_lost.call("append")
    f58_lost.call("rollover", f58_lost.folder, status=1, contains="lost previously protected holdings")
    f58_still_16 = f58_lost.verify(f58_cur)
    assert len(f58_still_16["segments"]) == 16
    f58_lost_r1 = base_dir / "f58-lost-r1"
    f58_lost_r1_res = restore_pair(f58_lost, f58_still_16, f58_lost_r1, "op-f58-lost-r1")
    assert_f51_both_held(
        f58_lost_r1 / "data" / "generations" / f58_lost_r1_res["installed"]["installation"] / "core.sqlite",
        "f58-lost-preserved-16",
    )

    f58_app.call("append")
    assert f58_app.call("rollover", f58_app.folder).strip() == "published 1"
    f58_rolled = f58_app.verify(f58_seg1)
    assert len(f58_rolled["segments"]) == 1
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f58_app, f58_rolled, f"f58-rolled-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f58_ok_r1 = base_dir / "f58-ok-r1"
    f58_ok_r1_res = restore_pair(f58_app, f58_rolled, f58_ok_r1, "op-f58-ok-r1")
    assert_f51_both_held(
        f58_ok_r1 / "data" / "generations" / f58_ok_r1_res["installed"]["installation"] / "core.sqlite",
        "f58-intact-rolled",
    )

    # 59. Carrier-invalid scoped passage coordinates (playlist or selection on
    # MLB, or non-origin ID kind in origin) are refused identically by capture,
    # own restore, compaction, lone-Core inspection, and lone-History inspection.
    for case_name, expected_err in (
        ("mlb-playlist-scope", "Invalid catalogue source coordinates"),
        ("mlb-selection-scope", "Invalid recovery passage scope"),
        ("bad-origin-kind", "ID-KIND"),
    ):
        f59_app = new_app(f"f59-{case_name}")
        assert imp(f59_app, f47_doc)["playlists"] == 1
        f59_ck = f59_app.write()

        def mutate_scope_coord(rows, mode=case_name):
            out = []
            found = False
            for row in rows:
                ext = row.get("ext", {})
                if not found and ext.get("kind") == "org.muzaiten.recovery-portable-passage/1":
                    found = True
                    row = deepcopy(row)
                    scope = row["ext"]["value"]["scope"]
                    if mode == "mlb-playlist-scope":
                        scope["playlist"] = playlist_id
                    elif mode == "mlb-selection-scope":
                        scope["selection"] = {"histories": [], "listeners": []}
                    elif mode == "bad-origin-kind":
                        scope["origin"] = playlist_id
                out.append(row)
            assert found
            return sort_ext_rows(out)

        f59_mut = rewrite_tip(f59_app, f59_ck, mutate_scope_coord)
        f59_dest = base_dir / f"f59-{case_name}-refused"
        restore_pair(f59_app, f59_mut, f59_dest, f"op-f59-{case_name}", status=1, contains=expected_err)
        assert not (f59_dest / "data" / "generations").exists()
        f59_app.write("compact", status=1, contains=expected_err)
        inspect_lone_core(f59_app, f59_mut, f"f59-{case_name}-core", status=1, contains=expected_err)
        inspect_lone_history(f59_app, f59_mut, f"f59-{case_name}-hist", status=1, contains=expected_err)

    f59_cap = new_app("f59-capture-mlb-playlist")
    assert imp(f59_cap, f47_doc)["playlists"] == 1
    with closing(sqlite3.connect(core_path(f59_cap))) as db:
        row = db.execute("SELECT digest, scope FROM ops_portable_scope WHERE carrier='mlb'").fetchone()
        assert row is not None
        bad_scope = decode_cbor(row[1])
        bad_scope["playlist"] = playlist_id
        with db:
            db.execute("UPDATE ops_portable_scope SET scope=? WHERE digest=?", (encode_cbor_val(bad_scope), row[0]))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f59_cap.write(status=1, contains="Invalid catalogue source coordinates")

    # 60. Capture refuses an ops_portable_extension_source row whose digest no
    # longer joins ops_portable_scope (both short malformed digest and valid-length
    # missing scope digest) and refuses orphaned proposal records.
    for case_name, sql, expected_err in (
        ("orphan-short-dig",
         "PRAGMA foreign_keys=OFF; UPDATE ops_portable_extension_source SET digest=X'01';",
         "Invalid scoped portable passage digest"),
        ("orphan-missing-scope",
         "PRAGMA foreign_keys=OFF; UPDATE ops_portable_extension_source SET digest=unhex('0000000000000000000000000000000000000000000000000000000000000001');",
         "missing its source scope"),
    ):
        f60_app = new_app(f"f60-{case_name}")
        assert imp(f60_app, f47_doc)["playlists"] == 1
        with closing(sqlite3.connect(core_path(f60_app))) as db:
            db.executescript(sql)
            db.commit()
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        f60_app.write(status=1, contains=expected_err)

    f60_prop = new_app("f60-orphan-proposal-row")
    assert imp(f60_prop, p38_other)["playlists"] == 1
    assert imp(f60_prop, p38_competing)["proposals"] == 1
    with closing(sqlite3.connect(core_path(f60_prop))) as db:
        db.executescript(
            "PRAGMA foreign_keys=OFF; "
            "UPDATE ops_portable_proposal_record SET digest=X'01';"
        )
        db.commit()
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f60_prop.write(status=1, contains="no proposal header")

    # 61. Malformed value.generation and duplicate per-segment
    # recovery-section-archive/1 manifests are refused with parity across own
    # restore, compaction, lone-Core inspection, and lone-History inspection.
    for case_name, expected_err in (
        ("bad-gen-kind", "ID-KIND"),
        ("dup-manifest", "Duplicate archived section manifest in segment"),
    ):
        f61_app = new_app(f"f61-{case_name}")
        assert imp(f61_app, seg_first, seg_second, seg_last)["playlists"] == 1
        f61_ck = f61_app.write()
        assert f61_ck["published"] and len(f61_ck["segments"]) == 1

        def mutate_archive_manifest(rows, mode=case_name):
            out = []
            found = False
            for row in rows:
                ext = row.get("ext", {})
                if not found and ext.get("kind") == "org.muzaiten.recovery-section-archive/1":
                    found = True
                    if mode == "bad-gen-kind":
                        row = deepcopy(row)
                        row["ext"]["value"]["generation"] = playlist_id
                        out.append(row)
                    elif mode == "dup-manifest":
                        out.append(row)
                        dup = deepcopy(row)
                        dup["ext"]["value"]["generation"] = make_id("generation", 619)
                        out.append(dup)
                else:
                    out.append(row)
            assert found
            return sort_ext_rows(out)

        f61_mut = rewrite_tip(f61_app, f61_ck, mutate_archive_manifest)
        f61_dest = base_dir / f"f61-{case_name}-refused"
        restore_pair(f61_app, f61_mut, f61_dest, f"op-f61-{case_name}", status=1, contains=expected_err)
        assert not (f61_dest / "data" / "generations").exists()
        f61_app.write("compact", status=1, contains=expected_err)
        inspect_lone_core(f61_app, f61_mut, f"f61-{case_name}-core", status=1, contains=expected_err)
        inspect_lone_history(f61_app, f61_mut, f"f61-{case_name}-hist", status=1, contains=expected_err)

    # 62. Equal-revision/order activation compares full canonical control bodies:
    # strictly enriching prior trace metadata (such as trace.added_at) reconciles
    # into live playlist history, while conflicting trace metadata is preserved
    # as a validated competing order proposal across backup, survivor inspection,
    # compaction, and own restore.
    def activate_into(source_app, target_app, label, op_id):
        src_sum = source_app.write()
        src_tip = point(src_sum)
        make_private_tree(target_app.profile)
        act = json.loads(run(
            ctl, "checkpoint", "activate", source_app.folder, *lineage(src_sum),
            src_tip["generation"], src_tip["sha256"],
            target_app.profile, target_app.generation, op_id,
            "--own-library", "--keep-separate",
            env=dict(os.environ, MUZAITEN_STATE_ROOT=str(target_app.profile)),
        ))
        gen = act["installed"]["installation"]
        out_ckpt = base_dir / f"{label}-post-ckpt"
        out_ckpt.mkdir(mode=0o700)
        inst = Installation.__new__(Installation)
        inst.profile = target_app.profile
        inst.generation = gen
        inst.folder = out_ckpt
        inst.env = dict(os.environ, MUZAITEN_STATE_ROOT=str(target_app.profile), MUZAITEN_STORE_GENERATION=gen)
        return inst

    def fresh_source(label):
        ckpt = base_dir / f"{label}-ckpt"
        ckpt.mkdir(mode=0o700)
        return Installation(base_dir / f"{label}-profile", ckpt)

    f62_prior_controls = deepcopy(full_controls)
    f62_prior_controls[6]["trace"]["added_at"] = [
        {"episode": 0, "version": 0, "position": 1, "text": "prior-only timestamp"}
    ]
    f62_prior_doc = make_mlb("f62-prior", 620, active_section, f62_prior_controls, shared=shared_rec)
    f62_thin_doc = make_mlb("f62-thin", 621, active_section, full_controls, shared=shared_rec)

    f62_used_a = new_app("f62-used-a")
    f62_src_a = fresh_source("f62-src-a")
    assert imp(f62_used_a, f62_prior_doc)["playlists"] == 1
    assert imp(f62_src_a, f62_thin_doc)["playlists"] == 1
    assert f62_used_a.write()["published"]
    f62_inst_a = activate_into(f62_src_a, f62_used_a, "f62-a", "op-f62-a")
    with closing(sqlite3.connect(core_path(f62_inst_a))) as db:
        assert db.execute("SELECT count(*) FROM ops_portable_proposal_record").fetchone()[0] == 0
        assert db.execute(
            "SELECT count(*) FROM playlist_history WHERE instr(body, cast('prior-only timestamp' as blob)) > 0"
        ).fetchone()[0] == 1
    f62_sum_a = f62_inst_a.write()
    assert f62_sum_a["published"]
    assert any("prior-only timestamp" in str(r) for r in f62_inst_a.dump(f62_sum_a))
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f62_inst_a, f62_sum_a, f"f62-a-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f62_comp_a = f62_inst_a.write("compact")
    assert f62_comp_a["published"]
    f62_r_a = base_dir / "f62-a-restored"
    f62_rr_a = restore_pair(f62_inst_a, f62_comp_a, f62_r_a, "op-f62-a-restore")
    with closing(sqlite3.connect(
        f62_r_a / "data" / "generations" / f62_rr_a["installed"]["installation"] / "core.sqlite"
    )) as db:
        assert db.execute(
            "SELECT count(*) FROM playlist_history WHERE instr(body, cast('prior-only timestamp' as blob)) > 0"
        ).fetchone()[0] == 1

    f62_src_conflict_controls = deepcopy(full_controls)
    f62_src_conflict_controls[6]["trace"]["added_at"] = [
        {"episode": 0, "version": 0, "position": 1, "text": "source-only timestamp"}
    ]
    f62_src_conflict_doc = make_mlb("f62-src-conflict", 622, active_section, f62_src_conflict_controls, shared=shared_rec)
    f62_used_b = new_app("f62-used-b")
    f62_src_b = fresh_source("f62-src-b")
    assert imp(f62_used_b, f62_prior_doc)["playlists"] == 1
    assert imp(f62_src_b, f62_src_conflict_doc)["playlists"] == 1
    assert f62_used_b.write()["published"]
    f62_inst_b = activate_into(f62_src_b, f62_used_b, "f62-b", "op-f62-b")
    with closing(sqlite3.connect(core_path(f62_inst_b))) as db:
        assert db.execute(
            "SELECT count(*) FROM playlist_history WHERE instr(body, cast('source-only timestamp' as blob)) > 0"
        ).fetchone()[0] == 1
        assert db.execute(
            "SELECT count(*) FROM ops_portable_proposal_record WHERE instr(body, cast('prior-only timestamp' as blob)) > 0"
        ).fetchone()[0] == 1
    f62_sum_b = f62_inst_b.write()
    assert f62_sum_b["published"]
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f62_inst_b, f62_sum_b, f"f62-b-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f62_comp_b = f62_inst_b.write("compact")
    assert f62_comp_b["published"]
    f62_r_b = base_dir / "f62-b-restored"
    f62_rr_b = restore_pair(f62_inst_b, f62_comp_b, f62_r_b, "op-f62-b-restore")
    with closing(sqlite3.connect(
        f62_r_b / "data" / "generations" / f62_rr_b["installed"]["installation"] / "core.sqlite"
    )) as db:
        assert db.execute(
            "SELECT count(*) FROM playlist_history WHERE instr(body, cast('source-only timestamp' as blob)) > 0"
        ).fetchone()[0] == 1
        assert db.execute(
            "SELECT count(*) FROM ops_portable_proposal_record WHERE instr(body, cast('prior-only timestamp' as blob)) > 0"
        ).fetchone()[0] == 1

    # 63. Activating an active historyless checkpoint over a retired prior
    # playlist with archived full-history controls preserves all prior controls
    # (for both equal-revision and distinct-revision retirements) across
    # activation, backup, lone Core/History inspection, compaction, and restore.
    f63_other_sec = {k: v for k, v in active_section.items() if k != "history"}
    f63_other_sec["revision"] = rev_77
    f63_other_place = deepcopy(full_controls[0])
    f63_other_place["occurrence"]["id"] = occ_other
    f63_src_doc = make_mlb("f63-src", 630, f63_other_sec, [f63_other_place], shared=shared_rec)
    for case_name, ret_rev, doc_num in (("equal-rev", rev_2, 631), ("distinct-rev", rev_99, 633)):
        f63_used = new_app(f"f63-used-{case_name}")
        f63_src = fresh_source(f"f63-src-{case_name}")
        f63_prior = make_mlb(f"f63-prior-{case_name}", doc_num, active_section, full_controls, shared=shared_rec)
        f63_ret = make_mlb(f"f63-ret-{case_name}", doc_num + 1, retired_sec(rev=ret_rev), parents=[f63_prior])
        assert imp(f63_used, f63_prior, f63_ret)["playlists"] == 1
        assert f63_used.write()["published"]
        assert imp(f63_src, f63_src_doc)["playlists"] == 1

        f63_inst = activate_into(f63_src, f63_used, f"f63-{case_name}", f"op-f63-{case_name}")
        f63_post = f63_inst.write()
        assert f63_post["published"]
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f63_inst, f63_post, f"f63-{case_name}-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (case_name, side, rep)
        f63_comp = f63_inst.write("compact")
        assert f63_comp["published"]
        f63_dest = base_dir / f"f63-{case_name}-restored"
        f63_rr = restore_pair(f63_inst, f63_comp, f63_dest, f"op-f63-{case_name}-restore")
        for stage_label, db_path in (
            ("activated", core_path(f63_inst)),
            ("restored", f63_dest / "data" / "generations" / f63_rr["installed"]["installation"] / "core.sqlite"),
        ):
            with closing(sqlite3.connect(db_path)) as db:
                pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
                prop_headers = sorted(
                    (ret_flag, decode_cbor(hdr)["revision"])
                    for ret_flag, hdr in db.execute(
                        "SELECT retired, header FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,)
                    )
                )
                assert prop_headers == [(0, rev_2), (1, ret_rev)], (case_name, stage_label, prop_headers)
                prop_kinds = db.execute(
                    "SELECT kind, count(*) FROM ops_portable_proposal_record WHERE playlist_rid=? "
                    "GROUP BY kind ORDER BY kind",
                    (pl_rid,),
                ).fetchall()
                assert prop_kinds == [
                    ("baseline", 1), ("former", 1), ("occurrence", 1), ("proposal", 1),
                    ("revision", 2), ("trace", 2), ("version", 2),
                ], (case_name, stage_label, prop_kinds)
                assert db.execute(
                    "SELECT count(*) FROM ops_portable_proposal_record WHERE instr(body, cast(? as blob)) > 0",
                    (ep_1,),
                ).fetchone()[0] == 1, (case_name, stage_label)

    # 64. Contradictory or malformed org.muzaiten.recovery-listen-occurrence/1
    # witnesses are refused identically across own restore, compaction,
    # lone-Core inspection, and lone-History inspection.
    f64_doc = make_mlb("f64-base", 640, active_section, full_controls, shared=shared_rec)
    for case_name, make_envelopes, expected_err in (
        (
            "disagrees-standard",
            lambda lid, plain: [{
                "ext": {"class": "private", "kind": "org.muzaiten.recovery-listen-occurrence/1",
                        "about": [lid], "value": occ_other}
            }],
            "Recovery occurrence disagrees",
        ),
        (
            "absent-place",
            lambda lid, plain: [{
                "ext": {"class": "personal", "kind": "org.muzaiten.recovery-listen-occurrence/1",
                        "about": [plain], "value": occ_other}
            }],
            "Recovery occurrence has no held place",
        ),
        (
            "duplicate-contradictory",
            lambda lid, plain: [
                {"ext": {"class": "personal", "kind": "org.muzaiten.recovery-listen-occurrence/1",
                         "about": [plain], "value": occ_active}},
                {"ext": {"class": "personal", "kind": "org.muzaiten.recovery-listen-occurrence/1",
                         "about": [plain], "value": occ_former}},
            ],
            "contradictory occurrence witnesses",
        ),
        (
            "missing-class",
            lambda lid, plain: [{
                "ext": {"kind": "org.muzaiten.recovery-listen-occurrence/1",
                        "about": [plain], "value": occ_active}
            }],
            "Invalid recovery occurrence witness class",
        ),
        (
            "multi-subject",
            lambda lid, plain: [{
                "ext": {"class": "personal", "kind": "org.muzaiten.recovery-listen-occurrence/1",
                        "about": [plain, lid], "value": occ_active}
            }],
            "Recovery extension needs one subject",
        ),
        (
            "bad-subject-kind",
            lambda lid, plain: [{
                "ext": {"class": "personal", "kind": "org.muzaiten.recovery-listen-occurrence/1",
                        "about": [playlist_id], "value": occ_active}
            }],
            "ID-KIND",
        ),
        (
            "bad-value-kind",
            lambda lid, plain: [{
                "ext": {"class": "personal", "kind": "org.muzaiten.recovery-listen-occurrence/1",
                        "about": [plain], "value": playlist_id}
            }],
            "ID-KIND",
        ),
    ):
        f64_app = new_app(f"f64-{case_name}")
        assert imp(f64_app, f64_doc)["playlists"] == 1
        f64_lid = f64_app.call("listen-place", occ_active).strip()
        with closing(sqlite3.connect(core_path(f64_app).with_name("history.sqlite"))) as hdb:
            f64_plain = hdb.execute(
                "SELECT i.public_id FROM history_record r JOIN history_identity i USING(rid) "
                "WHERE r.kind='listen' AND i.public_id<>? LIMIT 1",
                (f64_lid,),
            ).fetchone()[0]
        f64_ck = f64_app.write()
        assert f64_ck["published"]

        def inject_witness(rows, envs=make_envelopes(f64_lid, f64_plain)):
            idx = next(i for i, r in enumerate(rows) if "section" in r)
            out = list(rows[:idx]) + list(envs) + list(rows[idx:])
            return sort_ext_rows(out)

        f64_bad = rewrite_tip(f64_app, f64_ck, inject_witness)
        f64_dest = base_dir / f"f64-{case_name}-refused"
        restore_pair(f64_app, f64_bad, f64_dest, f"op-f64-{case_name}", status=1, contains=expected_err)
        assert not (f64_dest / "data" / "generations").exists()
        f64_app.write("compact", status=1, contains=expected_err)
        inspect_lone_core(f64_app, f64_bad, f"f64-{case_name}-core", status=1, contains=expected_err)
        inspect_lone_history(f64_app, f64_bad, f"f64-{case_name}-hist", status=1, contains=expected_err)

    # 65. Merging source tables preserves duplicate source slot indices instead
    # of collapsing slot 1 onto slot 0 across activation, backup, survivor
    # inspection, compaction, and own restore.
    f65_used_sec = {k: v for k, v in active_section.items() if k != "history"}
    f65_used_sec["sources"] = [src_a, src_a]
    f65_prior_places = deepcopy(full_controls[:1])
    f65_prior_places[0]["occurrence"]["source"]["source"] = 1
    f65_used_doc = make_mlb("f65-used", 650, f65_used_sec, f65_prior_places, shared=shared_rec)
    f65_new_places = deepcopy(full_controls[:1])
    f65_new_places[0]["occurrence"]["id"] = occ_other

    for case_name, target_sources, doc_num in (
        ("same-dup-table", [src_a, src_a], 651),
        ("shorter-table", [src_a], 652),
    ):
        f65_used = new_app(f"f65-used-{case_name}")
        f65_src = fresh_source(f"f65-src-{case_name}")
        assert imp(f65_used, f65_used_doc)["playlists"] == 1
        assert f65_used.call("listen-place", occ_active).strip().startswith("listen_")
        assert f65_used.write()["published"]
        f65_src_sec = dict(f65_used_sec, revision=rev_77, sources=target_sources)
        f65_src_doc = make_mlb(f"f65-src-{case_name}", doc_num, f65_src_sec, f65_new_places, shared=shared_rec)
        assert imp(f65_src, f65_src_doc)["playlists"] == 1

        f65_inst = activate_into(f65_src, f65_used, f"f65-{case_name}", f"op-f65-{case_name}")
        f65_post = f65_inst.write()
        assert f65_post["published"]
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f65_inst, f65_post, f"f65-{case_name}-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (case_name, side, rep)
        f65_comp = f65_inst.write("compact")
        assert f65_comp["published"]
        f65_dest = base_dir / f"f65-{case_name}-restored"
        f65_rr = restore_pair(f65_inst, f65_comp, f65_dest, f"op-f65-{case_name}-restore")
        for stage_label, db_path in (
            ("activated", core_path(f65_inst)),
            ("restored", f65_dest / "data" / "generations" / f65_rr["installed"]["installation"] / "core.sqlite"),
        ):
            st = read_state(db_path)
            assert st[1]["sources"] == [src_a, src_a], (case_name, stage_label, st[1]["sources"])
            occ_slots = [(oid, cur, body["source"]) for oid, cur, _, body in st[2]]
            assert occ_slots == [
                (occ_other, 1, {"row": "r-1", "source": 0}),
                (occ_active, 0, {"row": "r-1", "source": 1}),
            ], (case_name, stage_label, occ_slots)

    # 66. Equal-revision activation reconciles compatible orders and full
    # playlist histories in both directions without spurious competing
    # proposals, while genuinely conflicting orders histories still preserve a
    # validated competing proposal across backup, survivor inspection,
    # compaction, and own restore.
    f66_orders_controls = [
        deepcopy(full_controls[0]),
        deepcopy(full_controls[1]),
        {"revision": {"id": rev_1, "cause": "snapshot", "order": [0, 1]}},
        deepcopy(full_controls[5]),
    ]
    f66_full_doc = make_mlb("f66-full", 660, active_section, full_controls, shared=shared_rec)
    f66_orders_doc = make_mlb(
        "f66-orders", 661, dict(active_section, history="orders"), f66_orders_controls, shared=shared_rec
    )
    f66_expected_full_kinds = [
        ("baseline", 1), ("proposal", 1), ("revision", 2), ("trace", 2), ("version", 2),
    ]
    for label, selected_doc, used_doc in (
        ("up", f66_orders_doc, f66_full_doc),
        ("down", f66_full_doc, f66_orders_doc),
    ):
        f66_src = fresh_source(f"f66-src-{label}")
        f66_used = new_app(f"f66-used-{label}")
        assert imp(f66_src, selected_doc)["playlists"] == 1
        assert imp(f66_used, used_doc)["playlists"] == 1
        assert f66_used.write()["published"]
        f66_inst = activate_into(f66_src, f66_used, f"f66-{label}", f"op-f66-{label}")
        f66_post = f66_inst.write()
        assert f66_post["published"]
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f66_inst, f66_post, f"f66-{label}-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (label, side, rep)
        f66_comp = f66_inst.write("compact")
        assert f66_comp["published"]
        f66_dest = base_dir / f"f66-{label}-restored"
        f66_rr = restore_pair(f66_inst, f66_comp, f66_dest, f"op-f66-{label}-restore")
        for stage_label, db_path in (
            ("activated", core_path(f66_inst)),
            ("restored", f66_dest / "data" / "generations" / f66_rr["installed"]["installation"] / "core.sqlite"),
        ):
            with closing(sqlite3.connect(db_path)) as db:
                pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
                hdr = decode_cbor(db.execute("SELECT header FROM playlist WHERE playlist_rid=?", (pl_rid,)).fetchone()[0])
                assert hdr.get("history") == "full", (label, stage_label, hdr)
                ctrl_kinds = db.execute(
                    "SELECT kind, count(*) FROM playlist_history WHERE playlist_rid=? GROUP BY kind ORDER BY kind",
                    (pl_rid,),
                ).fetchall()
                assert ctrl_kinds == f66_expected_full_kinds, (label, stage_label, ctrl_kinds)
                assert db.execute(
                    "SELECT count(*) FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,)
                ).fetchone()[0] == 0, (label, stage_label)

    # Negative control: conflicting intermediate revision order/cause in an orders
    # playlist at the same final revision still preserves a competing proposal.
    f66_rev_move = make_id("revision", 662)
    f66_conflict_orders_controls = [
        deepcopy(full_controls[0]),
        deepcopy(full_controls[1]),
        {"revision": {"id": rev_1, "cause": "snapshot", "order": [0, 1]}},
        {"revision": {"id": f66_rev_move, "cause": "move", "order": [[1, 1], [0, 1]], "occurrence": 1}},
        {"revision": {"id": rev_2, "cause": "remove", "order": [[1, 1]], "occurrence": 1}},
    ]
    f66_conflict_orders_doc = make_mlb(
        "f66-conflict-orders", 662, dict(active_section, history="orders"),
        f66_conflict_orders_controls, shared=shared_rec,
    )
    for label, selected_doc, used_doc, expected_hist, expected_ctrl_kinds, expected_prop_kinds in (
        (
            "conflict-up",
            f66_conflict_orders_doc,
            f66_full_doc,
            "orders",
            [("revision", 3)],
            [("baseline", 1), ("former", 1), ("occurrence", 1), ("proposal", 1),
             ("revision", 2), ("trace", 2), ("version", 2)],
        ),
        (
            "conflict-down",
            f66_full_doc,
            f66_conflict_orders_doc,
            "full",
            f66_expected_full_kinds,
            [("former", 1), ("occurrence", 1), ("revision", 3)],
        ),
    ):
        f66_src = fresh_source(f"f66-src-{label}")
        f66_used = new_app(f"f66-used-{label}")
        assert imp(f66_src, selected_doc)["playlists"] == 1
        assert imp(f66_used, used_doc)["playlists"] == 1
        assert f66_used.write()["published"]
        f66_inst = activate_into(f66_src, f66_used, f"f66-{label}", f"op-f66-{label}")
        f66_post = f66_inst.write()
        assert f66_post["published"]
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f66_inst, f66_post, f"f66-{label}-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (label, side, rep)
        f66_comp = f66_inst.write("compact")
        assert f66_comp["published"]
        f66_dest = base_dir / f"f66-{label}-restored"
        f66_rr = restore_pair(f66_inst, f66_comp, f66_dest, f"op-f66-{label}-restore")
        for stage_label, db_path in (
            ("activated", core_path(f66_inst)),
            ("restored", f66_dest / "data" / "generations" / f66_rr["installed"]["installation"] / "core.sqlite"),
        ):
            with closing(sqlite3.connect(db_path)) as db:
                pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
                hdr = decode_cbor(db.execute("SELECT header FROM playlist WHERE playlist_rid=?", (pl_rid,)).fetchone()[0])
                assert hdr.get("history") == expected_hist, (label, stage_label, hdr)
                ctrl_kinds = db.execute(
                    "SELECT kind, count(*) FROM playlist_history WHERE playlist_rid=? GROUP BY kind ORDER BY kind",
                    (pl_rid,),
                ).fetchall()
                assert ctrl_kinds == expected_ctrl_kinds, (label, stage_label, ctrl_kinds)
                prop_rows = db.execute(
                    "SELECT retired FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,)
                ).fetchall()
                assert prop_rows == [(0,)], (label, stage_label, prop_rows)
                prop_kinds = db.execute(
                    "SELECT kind, count(*) FROM ops_portable_proposal_record WHERE playlist_rid=? "
                    "GROUP BY kind ORDER BY kind",
                    (pl_rid,),
                ).fetchall()
                assert prop_kinds == expected_prop_kinds, (label, stage_label, prop_kinds)

    # 67. Invalid MHM scope.selection shapes (unsorted, duplicate, wrong ID kind,
    # missing required keys) are refused identically across capture, own restore,
    # compaction, lone-Core inspection, and lone-History inspection.
    f67_listener_2 = make_id("listener", 361)
    assert mhm_listener < f67_listener_2
    f67_ext = {"ext": {
        "id": make_id("ext", 670),
        "kind": "org.example.f67-mhm/1",
        "class": "personal",
        "about": [mhm_listen],
        "value": "mhm-scope-check",
    }}
    f67_doc = make_mhm("f67-mhm", 670, mhm_listener, mhm_history, [*mhm_base_rows, f67_ext])
    for case_name, bad_selection, expected_err in (
        ("unsorted-listeners", {"listeners": [f67_listener_2, mhm_listener], "histories": [mhm_history]},
         "Invalid recovery passage scope"),
        ("dup-histories", {"listeners": [mhm_listener], "histories": [mhm_history, mhm_history]},
         "Invalid recovery passage scope"),
        ("bad-listener-kind", {"listeners": [playlist_id], "histories": [mhm_history]},
         "ID-KIND"),
        ("missing-histories", {"listeners": [mhm_listener]},
         "Invalid recovery passage scope"),
    ):
        f67_app = new_app(f"f67-{case_name}")
        assert imp(f67_app, f67_doc)["listens"] == 1
        f67_ck = f67_app.write()
        assert f67_ck["published"]

        def mutate_mhm_selection(rows, sel=bad_selection):
            out = []
            found = False
            for row in rows:
                ext = row.get("ext", {})
                if not found and ext.get("kind") == "org.muzaiten.recovery-portable-passage/1":
                    found = True
                    row = deepcopy(row)
                    row["ext"]["value"]["scope"]["selection"] = sel
                out.append(row)
            assert found
            return sort_ext_rows(out)

        f67_mut = rewrite_tip(f67_app, f67_ck, mutate_mhm_selection)
        f67_dest = base_dir / f"f67-{case_name}-refused"
        restore_pair(f67_app, f67_mut, f67_dest, f"op-f67-{case_name}", status=1, contains=expected_err)
        assert not (f67_dest / "data" / "generations").exists()
        f67_app.write("compact", status=1, contains=expected_err)
        inspect_lone_core(f67_app, f67_mut, f"f67-{case_name}-core", status=1, contains=expected_err)
        inspect_lone_history(f67_app, f67_mut, f"f67-{case_name}-hist", status=1, contains=expected_err)

        with closing(sqlite3.connect(core_path(f67_app))) as db:
            row = db.execute("SELECT digest, scope FROM ops_portable_scope WHERE carrier='mhm'").fetchone()
            assert row is not None
            bad_scope = decode_cbor(row[1])
            bad_scope["selection"] = bad_selection
            with db:
                db.execute("UPDATE ops_portable_scope SET scope=? WHERE digest=?",
                           (encode_cbor_val(bad_scope), row[0]))
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        f67_cap_dir = base_dir / f"f67-{case_name}-cap"
        f67_cap_dir.mkdir(mode=0o700)
        f67_app.folder = f67_cap_dir
        f67_app.write(status=1, contains=expected_err)

    # 68. Native-valid MLB sections with explicit null history behave
    # identically to omitted history across activation, competing-proposal
    # capture, lone Core/History inspection, compaction, and own restore.
    f68_null_doc = make_mlb("f68-null-hist", 680, dict(active_section, history=None), [full_controls[0]], shared=shared_rec)
    f68_other_sec = {k: v for k, v in active_section.items() if k != "history"}
    f68_other_place = deepcopy(full_controls[0])
    f68_other_place["occurrence"]["id"] = occ_other
    f68_other_doc = make_mlb("f68-other", 681, dict(f68_other_sec, revision=rev_77), [f68_other_place], shared=shared_rec)

    f68_used = new_app("f68-null-used")
    f68_src = fresh_source("f68-other-src")
    assert imp(f68_used, f68_null_doc)["playlists"] == 1
    assert imp(f68_src, f68_other_doc)["playlists"] == 1
    assert f68_used.write()["published"]
    f68_inst = activate_into(f68_src, f68_used, "f68-act", "op-f68-act")
    f68_post = f68_inst.write()
    assert f68_post["published"]
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f68_inst, f68_post, f"f68-act-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f68_comp = f68_inst.write("compact")
    assert f68_comp["published"]
    f68_dest = base_dir / "f68-act-restored"
    f68_rr = restore_pair(f68_inst, f68_comp, f68_dest, "op-f68-act-restore")
    for stage_label, db_path in (
        ("activated", core_path(f68_inst)),
        ("restored", f68_dest / "data" / "generations" / f68_rr["installed"]["installation"] / "core.sqlite"),
    ):
        with closing(sqlite3.connect(db_path)) as db:
            pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            prop_hdrs = [
                decode_cbor(hdr)
                for (hdr,) in db.execute("SELECT header FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,))
            ]
            assert len(prop_hdrs) == 1 and prop_hdrs[0].get("history") is None, (stage_label, prop_hdrs)

    f68_prop_app = new_app("f68-competing")
    assert imp(f68_prop_app, f68_other_doc)["playlists"] == 1
    assert imp(f68_prop_app, f68_null_doc)["proposals"] == 1
    f68_prop_ck = f68_prop_app.write()
    assert f68_prop_ck["published"]
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f68_prop_app, f68_prop_ck, f"f68-prop-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f68_prop_comp = f68_prop_app.write("compact")
    assert f68_prop_comp["published"]
    f68_prop_dest = base_dir / "f68-prop-restored"
    f68_prop_rr = restore_pair(f68_prop_app, f68_prop_comp, f68_prop_dest, "op-f68-prop-restore")
    with closing(sqlite3.connect(
        f68_prop_dest / "data" / "generations" / f68_prop_rr["installed"]["installation"] / "core.sqlite"
    )) as db:
        pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
        assert db.execute("SELECT count(*) FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,)).fetchone()[0] == 1

    # 69. Equal-revision activation reconciles compatible additive trace.added_at
    # observations (superset and disjoint union) in both directions without
    # creating competing proposals, while conflicting observations on the same
    # coordinate still preserve a competing proposal.
    f69_first = {"episode": 0, "version": 0, "position": 1, "text": "first observation"}
    f69_second = {"episode": 0, "version": 1, "position": 1, "text": "second observation"}
    f69_conflict = {"episode": 0, "version": 1, "position": 1, "text": "conflicting observation"}
    f69_thin_ctrls = deepcopy(full_controls)
    f69_thin_ctrls[6]["trace"]["added_at"] = [f69_first]
    f69_rich_ctrls = deepcopy(full_controls)
    f69_rich_ctrls[6]["trace"]["added_at"] = [f69_first, f69_second]
    f69_second_ctrls = deepcopy(full_controls)
    f69_second_ctrls[6]["trace"]["added_at"] = [f69_second]
    f69_conflict_ctrls = deepcopy(full_controls)
    f69_conflict_ctrls[6]["trace"]["added_at"] = [f69_first, f69_conflict]
    f69_thin_doc = make_mlb("f69-thin", 690, active_section, f69_thin_ctrls, shared=shared_rec)
    f69_rich_doc = make_mlb("f69-rich", 691, active_section, f69_rich_ctrls, shared=shared_rec)
    f69_second_doc = make_mlb("f69-second", 692, active_section, f69_second_ctrls, shared=shared_rec)
    f69_conflict_doc = make_mlb("f69-conflict", 693, active_section, f69_conflict_ctrls, shared=shared_rec)

    for label, sdoc, udoc in (
        ("up", f69_thin_doc, f69_rich_doc),
        ("down", f69_rich_doc, f69_thin_doc),
        ("mutual-up", f69_thin_doc, f69_second_doc),
        ("mutual-down", f69_second_doc, f69_thin_doc),
    ):
        f69_src = fresh_source(f"f69-src-{label}")
        f69_used = new_app(f"f69-used-{label}")
        assert imp(f69_src, sdoc)["playlists"] == 1
        assert imp(f69_used, udoc)["playlists"] == 1
        assert f69_used.write()["published"]
        f69_inst = activate_into(f69_src, f69_used, f"f69-{label}", f"op-f69-{label}")
        f69_post = f69_inst.write()
        assert f69_post["published"]
        for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
            rep = surv_fn(f69_inst, f69_post, f"f69-{label}-{side}")
            assert rep["relation"] == "at_cut" and rep["changes"] == [], (label, side, rep)
        f69_comp = f69_inst.write("compact")
        assert f69_comp["published"]
        f69_dest = base_dir / f"f69-{label}-restored"
        f69_rr = restore_pair(f69_inst, f69_comp, f69_dest, f"op-f69-{label}-restore")
        for stage_label, db_path in (
            ("activated", core_path(f69_inst)),
            ("restored", f69_dest / "data" / "generations" / f69_rr["installed"]["installation"] / "core.sqlite"),
        ):
            with closing(sqlite3.connect(db_path)) as db:
                pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
                assert db.execute(
                    "SELECT count(*) FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,)
                ).fetchone()[0] == 0, (label, stage_label)
            live_added = [b["added_at"] for _, _, b in read_state(db_path)[3] if "added_at" in b]
            assert live_added == [[f69_first, f69_second]], (label, stage_label, live_added)

    f69_c_src = fresh_source("f69-src-conflict")
    f69_c_used = new_app("f69-used-conflict")
    assert imp(f69_c_src, f69_rich_doc)["playlists"] == 1
    assert imp(f69_c_used, f69_conflict_doc)["playlists"] == 1
    assert f69_c_used.write()["published"]
    f69_c_inst = activate_into(f69_c_src, f69_c_used, "f69-conflict", "op-f69-conflict")
    f69_c_post = f69_c_inst.write()
    assert f69_c_post["published"]
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f69_c_inst, f69_c_post, f"f69-conflict-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f69_c_comp = f69_c_inst.write("compact")
    assert f69_c_comp["published"]
    f69_c_dest = base_dir / "f69-conflict-restored"
    f69_c_rr = restore_pair(f69_c_inst, f69_c_comp, f69_c_dest, "op-f69-conflict-restore")
    for stage_label, db_path in (
        ("activated", core_path(f69_c_inst)),
        ("restored", f69_c_dest / "data" / "generations" / f69_c_rr["installed"]["installation"] / "core.sqlite"),
    ):
        with closing(sqlite3.connect(db_path)) as db:
            pl_rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (playlist_id,)).fetchone()[0]
            assert db.execute(
                "SELECT count(*) FROM ops_portable_proposal WHERE playlist_rid=?", (pl_rid,)
            ).fetchone()[0] == 1, stage_label
            assert db.execute(
                "SELECT count(*) FROM ops_portable_proposal_record WHERE instr(body, cast('conflicting observation' as blob)) > 0"
            ).fetchone()[0] == 1, stage_label

    # 70. Capture refuses a scoped extension passage whose body contradicts the
    # held wire extension sharing its identity under ADAPTER-IMMUTABLE.
    f70_sec = {k: v for k, v in active_section.items() if k != "history"}
    f70_ext = {"ext": {
        "id": make_id("ext", 700),
        "kind": "org.example.f70-scoped/1",
        "class": "personal",
        "about": [occ_active],
        "value": "original",
    }}
    f70_doc = make_mlb("f70-ext", 700, f70_sec, full_controls[:1], shared=[rec_row, f70_ext])
    f70_app = new_app("f70-mismatch")
    assert imp(f70_app, f70_doc)["playlists"] == 1
    with closing(sqlite3.connect(core_path(f70_app))) as db:
        raw = db.execute("SELECT body FROM ops_portable_extension_source").fetchone()[0]
        body = decode_cbor(raw)
        body["value"] = "changed"
        with db:
            db.execute("UPDATE ops_portable_extension_source SET body=?", (encode_cbor_val(body),))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f70_app.write(status=1, contains="ADAPTER-IMMUTABLE")

    # 71. Capture refuses a local occurrence row whose CBOR body identity
    # disagrees with its joined identity.public_id for both active and retired
    # playlists instead of publishing an unrestorable listen witness.
    f71_sec = {k: v for k, v in active_section.items() if k != "history"}
    f71_doc = make_mlb("f71-occ", 710, f71_sec, full_controls[:1], shared=shared_rec)
    f71_ret = make_mlb("f71-ret", 711, retired_sec(), parents=[f71_doc])
    for case_name, docs in (("active", (f71_doc,)), ("retired", (f71_doc, f71_ret))):
        f71_app = new_app(f"f71-{case_name}")
        assert imp(f71_app, *docs)["playlists"] == 1
        assert f71_app.call("listen-place", occ_active).strip().startswith("listen_")
        with closing(sqlite3.connect(core_path(f71_app))) as db:
            rid = db.execute("SELECT rid FROM identity WHERE public_id=?", (occ_active,)).fetchone()[0]
            raw = db.execute("SELECT body FROM occurrence WHERE occurrence_rid=?", (rid,)).fetchone()[0]
            body = decode_cbor(raw)
            body["id"] = occ_other
            with db:
                db.execute("UPDATE occurrence SET body=? WHERE occurrence_rid=?", (encode_cbor_val(body), rid))
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        f71_app.write(status=1, contains="Playlist occurrence body disagrees with its identity")

    # 72. Non-empty MHM scopes missing required selection or generation fields
    # are refused identically across capture, own restore, compaction,
    # lone-Core inspection, and lone-History inspection, while an empty legacy
    # migrated scope map remains accepted.
    for case_name, drop_key in (("missing-selection", "selection"), ("missing-generation", "generation")):
        f72_app = new_app(f"f72-{case_name}")
        assert imp(f72_app, f67_doc)["listens"] == 1
        f72_ck = f72_app.write()
        assert f72_ck["published"]

        def drop_mhm_scope_key(rows, key=drop_key):
            out = []
            found = False
            for row in rows:
                ext = row.get("ext", {})
                if not found and ext.get("kind") == "org.muzaiten.recovery-portable-passage/1":
                    found = True
                    row = deepcopy(row)
                    del row["ext"]["value"]["scope"][key]
                out.append(row)
            assert found
            return sort_ext_rows(out)

        f72_mut = rewrite_tip(f72_app, f72_ck, drop_mhm_scope_key)
        f72_dest = base_dir / f"f72-{case_name}-refused"
        restore_pair(f72_app, f72_mut, f72_dest, f"op-f72-{case_name}",
                     status=1, contains="Invalid recovery passage scope")
        assert not (f72_dest / "data" / "generations").exists()
        f72_app.write("compact", status=1, contains="Invalid recovery passage scope")
        inspect_lone_core(f72_app, f72_mut, f"f72-{case_name}-core",
                          status=1, contains="Invalid recovery passage scope")
        inspect_lone_history(f72_app, f72_mut, f"f72-{case_name}-hist",
                             status=1, contains="Invalid recovery passage scope")

        with closing(sqlite3.connect(core_path(f72_app))) as db:
            row = db.execute("SELECT digest, scope FROM ops_portable_scope WHERE carrier='mhm'").fetchone()
            assert row is not None
            bad_scope = decode_cbor(row[1])
            del bad_scope[drop_key]
            with db:
                db.execute("UPDATE ops_portable_scope SET scope=? WHERE digest=?",
                           (encode_cbor_val(bad_scope), row[0]))
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        f72_cap_dir = base_dir / f"f72-{case_name}-cap"
        f72_cap_dir.mkdir(mode=0o700)
        f72_app.folder = f72_cap_dir
        f72_app.write(status=1, contains="Invalid recovery passage scope")

    f72_empty = new_app("f72-empty-legacy-scope")
    assert imp(f72_empty, f67_doc)["listens"] == 1
    with closing(sqlite3.connect(core_path(f72_empty))) as db:
        row = db.execute("SELECT digest FROM ops_portable_scope WHERE carrier='mhm'").fetchone()
        assert row is not None
        with db:
            db.execute("UPDATE ops_portable_scope SET scope=? WHERE digest=?", (encode_cbor_val({}), row[0]))
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    f72_empty_ck = f72_empty.write()
    assert f72_empty_ck["published"]
    for surv_fn, side in ((inspect_lone_core, "core"), (inspect_lone_history, "hist")):
        rep = surv_fn(f72_empty, f72_empty_ck, f"f72-empty-{side}")
        assert rep["relation"] == "at_cut" and rep["changes"] == [], (side, rep)
    f72_empty_comp = f72_empty.write("compact")
    assert f72_empty_comp["published"]
    f72_empty_dest = base_dir / "f72-empty-restored"
    f72_empty_rr = restore_pair(f72_empty, f72_empty_comp, f72_empty_dest, "op-f72-empty")
    with closing(sqlite3.connect(
        f72_empty_dest / "data" / "generations" / f72_empty_rr["installed"]["installation"] / "core.sqlite"
    )) as db:
        assert db.execute("SELECT hex(scope) FROM ops_portable_scope WHERE carrier='mhm'").fetchall() == [("A0",)]

    print("Verified archive manifests, historical contexts, listen witnesses, source provenance, batched import retention, history refinement, empty retirements, and full-history native reorder")


with TemporaryDirectory(prefix="checkpoint-") as temporary:
    root = Path(temporary)
    fixture(root)
    if not landing:
        restored_cut(root)
        disclosed_listen_places(root)
        uncompactable(root)
        retired_section_extensions(root)
        retired_section_lineage_and_archive_integrity(root)
        interrupted_first_root(root)
        concurrent_publishers(root)
        used_activation_and_reconciliation(root)
