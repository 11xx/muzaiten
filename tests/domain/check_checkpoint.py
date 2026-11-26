"""Exercise the actual isolated writer, domain commands and a fresh CLI reader."""

import fcntl
import json
import os
from pathlib import Path
import select
import shutil
import signal
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory
import time


caller, core, ctl, codec = map(Path, sys.argv[1:5])
extra_args = sys.argv[5:]
landing = "--landing" in extra_args
app_bin = next((Path(arg) for arg in extra_args if arg != "--landing"), ctl.with_name("muzaiten"))
RECORDING = "recording_00000000000000000000000001"
PORTABLE_LISTENER = "listener_00000000000000000000000001"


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

    # An aged runtime lock file must not be treated as time-stale (setStaleLockTime(0)).
    state_b = app_b.profile / "state"
    state_b.mkdir(mode=0o700, exist_ok=True)
    lock_b = state_b / "muzaiten.lock"
    lock_body = f"{os.getpid()}\nmuzaiten\nforeign-host.invalid\n"
    lock_b.write_text(lock_body)
    old_time = time.time() - 120
    os.utime(lock_b, (old_time, old_time))
    try:
        run(*base_act, "op-aged-lock", "--own-library", "--link-listeners", env=env_b,
            status=4, contains="active muzaiten instance")
        assert lock_b.is_file() and lock_b.read_text() == lock_body
    finally:
        lock_b.unlink(missing_ok=True)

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


def encode_cbor_uint(value):
    if value < 24:
        return bytes([value])
    if value < 256:
        return bytes([0x18, value])
    if value < 65536:
        return bytes([0x19]) + value.to_bytes(2, "big")
    if value < (1 << 32):
        return bytes([0x1a]) + value.to_bytes(4, "big")
    return bytes([0x1b]) + value.to_bytes(8, "big")


def encode_cbor_text(value):
    raw = value.encode("utf-8")
    if len(raw) < 24:
        return bytes([0x60 + len(raw)]) + raw
    if len(raw) < 256:
        return bytes([0x78, len(raw)]) + raw
    return bytes([0x79]) + len(raw).to_bytes(2, "big") + raw


def encode_selected_cbor(generation_id, operation, prior_generation=None):
    entries = [
        (encode_cbor_text("version"), b"\x01"),
        (encode_cbor_text("generation"), encode_cbor_text(generation_id)),
        (encode_cbor_text("operation"), encode_cbor_text(operation)),
    ]
    if prior_generation is not None:
        entries.append((encode_cbor_text("prior_generation"), encode_cbor_text(prior_generation)))
    entries.sort(key=lambda item: item[0])
    return bytes([0xa0 + len(entries)]) + b"".join(k + v for k, v in entries)


def encode_used_stage_owner_cbor(stage, dev, ino, prior_generation, operation, staged_cut=None):
    entries = [
        (encode_cbor_text("version"), encode_cbor_uint(1)),
        (encode_cbor_text("kind"), encode_cbor_text("used-generation")),
        (encode_cbor_text("stage"), encode_cbor_text(stage)),
        (encode_cbor_text("dev"), encode_cbor_uint(dev)),
        (encode_cbor_text("ino"), encode_cbor_uint(ino)),
        (encode_cbor_text("prior_generation"), encode_cbor_text(prior_generation)),
        (encode_cbor_text("operation"), encode_cbor_text(operation)),
    ]
    if staged_cut is not None:
        core_f, hist_f, core_seq, core_tok, hist_seq, hist_tok = staged_cut
        entries.extend([
            (encode_cbor_text("core_frontier"), encode_cbor_uint(core_f)),
            (encode_cbor_text("history_frontier"), encode_cbor_uint(hist_f)),
            (encode_cbor_text("core_stamp_serial"), encode_cbor_uint(core_seq)),
            (encode_cbor_text("core_stamp_token"), encode_cbor_text(core_tok)),
            (encode_cbor_text("history_stamp_serial"), encode_cbor_uint(hist_seq)),
            (encode_cbor_text("history_stamp_token"), encode_cbor_text(hist_tok)),
        ])
    entries.sort(key=lambda item: item[0])
    head = bytes([0xa0 + len(entries)]) if len(entries) < 24 else bytes([0xb8, len(entries)])
    return head + b"".join(k + v for k, v in entries)


def read_staged_cut(gen_dir):
    def read_one(db_file, meta_table):
        with sqlite3.connect(f"file:{db_file}?mode=ro", uri=True) as conn:
            frontier = conn.execute(f"SELECT frontier FROM {meta_table} WHERE singleton=1").fetchone()[0]
            row = conn.execute("SELECT serial, token FROM ops_stamp ORDER BY serial DESC LIMIT 1").fetchone()
            return (frontier, row[0], row[1]) if row else (frontier, 0, "")
    cf, cs, ct = read_one(gen_dir / "core.sqlite", "core_meta")
    hf, hs, ht = read_one(gen_dir / "history.sqlite", "history_meta")
    return (cf, hf, cs, ct, hs, ht)


def replace_cbor_text_field(raw, key, old, new):
    target = encode_cbor_text(key) + encode_cbor_text(old)
    assert raw.count(target) == 1, (key, old)
    return raw.replace(target, encode_cbor_text(key) + encode_cbor_text(new))


def decode_cbor(raw, offset=0):
    head = raw[offset]
    major = head >> 5
    info = head & 0x1F
    offset += 1
    if info < 24:
        arg = info
    elif info == 24:
        arg = raw[offset]
        offset += 1
    elif info == 25:
        arg = int.from_bytes(raw[offset:offset + 2], "big")
        offset += 2
    elif info == 26:
        arg = int.from_bytes(raw[offset:offset + 4], "big")
        offset += 4
    elif info == 27:
        arg = int.from_bytes(raw[offset:offset + 8], "big")
        offset += 8
    else:
        raise ValueError(f"Unsupported CBOR info {info}")
    if major == 0:
        return arg, offset
    if major == 2:
        return raw[offset:offset + arg], offset + arg
    if major == 3:
        return raw[offset:offset + arg].decode("utf-8"), offset + arg
    if major == 4:
        items = []
        for _ in range(arg):
            item, offset = decode_cbor(raw, offset)
            items.append(item)
        return items, offset
    if major == 5:
        mapping = {}
        for _ in range(arg):
            key, offset = decode_cbor(raw, offset)
            val, offset = decode_cbor(raw, offset)
            mapping[key] = val
        return mapping, offset
    if major == 7:
        if info == 20:
            return False, offset
        if info == 21:
            return True, offset
        if info == 22:
            return None, offset
    raise ValueError(f"Unsupported CBOR major {major}/{info}")


def encode_cbor_head(major, value):
    prefix = major << 5
    if value < 24:
        return bytes([prefix | value])
    if value < 256:
        return bytes([prefix | 24, value])
    if value < 65536:
        return bytes([prefix | 25]) + value.to_bytes(2, "big")
    if value < (1 << 32):
        return bytes([prefix | 26]) + value.to_bytes(4, "big")
    return bytes([prefix | 27]) + value.to_bytes(8, "big")


def encode_cbor_value(value):
    if isinstance(value, bool):
        return b"\xf5" if value else b"\xf4"
    if value is None:
        return b"\xf6"
    if isinstance(value, int):
        assert value >= 0
        return encode_cbor_head(0, value)
    if isinstance(value, (bytes, bytearray)):
        return encode_cbor_head(2, len(value)) + bytes(value)
    if isinstance(value, str):
        raw = value.encode("utf-8")
        return encode_cbor_head(3, len(raw)) + raw
    if isinstance(value, list):
        return encode_cbor_head(4, len(value)) + b"".join(encode_cbor_value(item) for item in value)
    if isinstance(value, dict):
        entries = [(encode_cbor_value(k), encode_cbor_value(v)) for k, v in value.items()]
        entries.sort(key=lambda item: item[0])
        return encode_cbor_head(5, len(entries)) + b"".join(k + v for k, v in entries)
    raise TypeError(f"Unsupported CBOR type {type(value)}")


def decode_cbor_map(raw):
    value, end = decode_cbor(raw, 0)
    assert end == len(raw) and isinstance(value, dict)
    return value


def snapshot_tree(directory):
    out = {}
    for entry in sorted(directory.rglob("*")):
        st = entry.lstat()
        value = os.readlink(entry) if entry.is_symlink() else (entry.read_bytes() if entry.is_file() else None)
        out[str(entry.relative_to(directory))] = (st.st_ino, st.st_mode, value)
    return out


def check_storage(profile, selector, status=0):
    env = dict(os.environ, QT_QPA_PLATFORM="offscreen", MUZAITEN_STATE_ROOT=str(profile),
               MUZAITEN_STORE_GENERATION=selector)
    result = subprocess.run([str(app_bin), "--check-storage"], env=env, capture_output=True, timeout=35)
    assert result.returncode == status, (profile, selector, result)
    if status == 0:
        assert json.loads(result.stdout.decode())["ok"] is True, result.stdout
    return result


def non_legacy_selection_and_portable_listener(root):
    # Prepare two genuine source checkpoints plus a listener-omitted checkpoint.
    folder_a = root / "nl-src-a"
    folder_a.mkdir(mode=0o700)
    app_a = Installation(root / "nl-prof-a", folder_a)
    app_a.call("edit-restored-rating")
    sum_a = app_a.write()

    folder_b = root / "nl-src-b"
    folder_b.mkdir(mode=0o700)
    app_b = Installation(root / "nl-prof-b", folder_b)
    app_b.call("edit-restored-rating")
    sum_b = app_b.write()
    tip_b = point(sum_b)

    folder_omitted = root / "nl-src-omitted"
    folder_omitted.mkdir(mode=0o700)
    src_ns = app_a.directory(sum_a)
    dst_ns = folder_omitted / src_ns.name
    omitted_sha = run(caller, "strip-listener", src_ns, dst_ns).strip()
    omitted_gen = point(sum_a)["generation"]
    no_store_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(root / "nl-absent"),
                        MUZAITEN_STORE_GENERATION="unavailable")
    verified_omitted = json.loads(run(ctl, "checkpoint", "verify", folder_omitted, *lineage(sum_a), env=no_store_env))
    assert verified_omitted["local_listener"] is None
    assert point(verified_omitted) == {"generation": omitted_gen, "sha256": omitted_sha}

    def selected_env(profile, selector="selected"):
        return dict(os.environ, MUZAITEN_STATE_ROOT=str(profile), MUZAITEN_STORE_GENERATION=selector)

    def alias_list(profile, selector="selected"):
        return json.loads(run(ctl, "--json", "genre-alias", "list", env=selected_env(profile, selector)))

    # 1a. Locally minted UUIDv7 local listener with a portable non-UUIDv7 reconciled listener.
    prof_rec = root / "nl-portable-reconciled"
    fresh_rec = restore_pair(app_b, sum_b, prof_rec, "op-fresh-rec")
    g0_rec = fresh_rec["installed"]["installation"]
    act_rec_cmd = [ctl, "checkpoint", "activate", folder_omitted, *lineage(sum_a), omitted_gen, omitted_sha,
                   prof_rec, g0_rec, "op-portable-rec", "--own-library", "--link-listeners",
                   "--listener", PORTABLE_LISTENER]
    act_rec = json.loads(run(*act_rec_cmd, env=selected_env(prof_rec, "selected")))
    assert act_rec["local_listener"] == sum_b["local_listener"]
    assert act_rec["reconciled_listener"] == PORTABLE_LISTENER and not act_rec["replayed"]
    g1_rec = act_rec["installed"]["installation"]
    assert json.loads(run(*act_rec_cmd, env=selected_env(prof_rec, "selected"))) == dict(act_rec, replayed=True)
    check_storage(prof_rec, "selected", status=0)
    run(ctl, "genre-alias", "set", "portable-rec", "canonical-rec", env=selected_env(prof_rec, "selected"))
    expected_rec = [{"alias": "portable-rec", "canonical": "canonical-rec"}]
    assert alias_list(prof_rec, "selected") == expected_rec
    assert alias_list(prof_rec, g1_rec) == expected_rec
    assert json.loads(run(*act_rec_cmd, env=selected_env(prof_rec, "selected"))) == dict(act_rec, replayed=True)

    # 1b. Freshly restored portable non-UUIDv7 local listener followed by activation.
    prof_local = root / "nl-portable-local"
    fresh_local = json.loads(run(
        ctl, "checkpoint", "restore", folder_omitted, *lineage(sum_a), omitted_gen, omitted_sha,
        prof_local, "op-fresh-portable-local", "--own-library", "--listener", PORTABLE_LISTENER,
        env=no_store_env,
    ))
    assert fresh_local["local_listener"] == PORTABLE_LISTENER
    g0_local = fresh_local["installed"]["installation"]
    check_storage(prof_local, "selected", status=0)
    run(ctl, "genre-alias", "set", "fresh-portable", "canonical-fresh", env=selected_env(prof_local, "selected"))
    assert alias_list(prof_local, "selected") == [{"alias": "fresh-portable", "canonical": "canonical-fresh"}]

    act_local_cmd = [ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
                     prof_local, g0_local, "op-act-portable-local", "--own-library", "--link-listeners"]
    act_local = json.loads(run(*act_local_cmd, env=selected_env(prof_local, "selected")))
    assert act_local["local_listener"] == PORTABLE_LISTENER
    assert act_local["reconciled_listener"] == sum_b["local_listener"] and not act_local["replayed"]
    g1_local = act_local["installed"]["installation"]
    assert json.loads(run(*act_local_cmd, env=selected_env(prof_local, "selected"))) == dict(act_local, replayed=True)
    check_storage(prof_local, "selected", status=0)
    run(ctl, "genre-alias", "set", "portable-local", "canonical-local", env=selected_env(prof_local, "selected"))
    assert {"alias": "portable-local", "canonical": "canonical-local"} in alias_list(prof_local, "selected")
    assert {"alias": "portable-local", "canonical": "canonical-local"} in alias_list(prof_local, g1_local)
    assert json.loads(run(*act_local_cmd, env=selected_env(prof_local, "selected"))) == dict(act_local, replayed=True)

    # 2. Non-legacy fresh restore positive control and stripped prior_generation refusal.
    prof_nl = root / "nl-consistency"
    fresh_nl = restore_pair(app_a, sum_a, prof_nl, "op-fresh-nl")
    g0 = fresh_nl["installed"]["installation"]
    gens_dir = prof_nl / "data/generations"
    pointer = gens_dir / "selected.cbor"
    assert pointer.read_bytes() == encode_selected_cbor(g0, "op-fresh-nl")
    fresh_receipt = gens_dir / g0 / "activation-receipt.cbor"
    assert not fresh_receipt.exists()

    # Legitimate fresh restore without prior_generation or activation-receipt.cbor opens and writes cleanly.
    check_storage(prof_nl, "selected", status=0)
    run(ctl, "genre-alias", "set", "fresh-keep", "canonical-keep", env=selected_env(prof_nl, "selected"))
    assert alias_list(prof_nl, "selected") == [{"alias": "fresh-keep", "canonical": "canonical-keep"}]

    # A stray corrupt or symlinked activation-receipt.cbor on a fresh restore must refuse selected access.
    fresh_receipt.write_bytes(b"corrupt-receipt")
    fresh_receipt.chmod(0o600)
    check_storage(prof_nl, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-stray", "canonical-blocked",
        env=selected_env(prof_nl, "selected"), status=1)
    assert fresh_receipt.read_bytes() == b"corrupt-receipt"
    fresh_receipt.unlink()
    fresh_receipt.symlink_to(gens_dir / "dangling-target")
    check_storage(prof_nl, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-symlink", "canonical-blocked",
        env=selected_env(prof_nl, "selected"), status=1)
    fresh_receipt.unlink()
    check_storage(prof_nl, "selected", status=0)

    # Perform a genuine non-legacy activation (g0 -> g1).
    act_nl_cmd = [ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
                  prof_nl, g0, "op-nl-act", "--own-library", "--link-listeners"]
    act_nl = json.loads(run(*act_nl_cmd, env=selected_env(prof_nl, "selected")))
    g1 = act_nl["installed"]["installation"]
    assert g1 != g0 and not act_nl["replayed"]
    valid_selected = pointer.read_bytes()
    assert valid_selected == encode_selected_cbor(g1, "op-nl-act", g0)
    act_receipt = gens_dir / g1 / "activation-receipt.cbor"
    valid_receipt = act_receipt.read_bytes()
    check_storage(prof_nl, "selected", status=0)
    assert json.loads(run(*act_nl_cmd, env=selected_env(prof_nl, "selected"))) == dict(act_nl, replayed=True)

    # Removing only prior_generation from selected.cbor must refuse selected storage checks,
    # selected writes, and replay while leaving files untouched.
    stripped_selected = encode_selected_cbor(g1, "op-nl-act")
    pointer.write_bytes(stripped_selected)
    pointer.chmod(0o600)
    check_storage(prof_nl, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-no-prior", "should-fail",
        env=selected_env(prof_nl, "selected"), status=1)
    assert all(row["alias"] != "blocked-no-prior" for row in alias_list(prof_nl, g1))
    run(*act_nl_cmd, env=selected_env(prof_nl, "selected"), status=1)
    assert pointer.read_bytes() == stripped_selected
    assert act_receipt.read_bytes() == valid_receipt

    # Restoring genuine selected.cbor restores selected startup, writes, and replay.
    pointer.write_bytes(valid_selected)
    pointer.chmod(0o600)
    check_storage(prof_nl, "selected", status=0)
    run(ctl, "genre-alias", "set", "restored-ok", "canonical-ok", env=selected_env(prof_nl, "selected"))
    assert {"alias": "restored-ok", "canonical": "canonical-ok"} in alias_list(prof_nl, g1)
    assert json.loads(run(*act_nl_cmd, env=selected_env(prof_nl, "selected"))) == dict(act_nl, replayed=True)

    # 3. Fresh checkpoint activate against an inconsistent non-legacy selected.cbor must refuse
    # and preserve selected.cbor, activation-receipt.cbor, and the generations directory untouched.
    before_entries = sorted(p.name for p in gens_dir.iterdir())
    for label, bad_selected in (
        ("tampered-op", encode_selected_cbor(g1, "op-tampered", g0)),
        ("stripped-prior", stripped_selected),
    ):
        pointer.write_bytes(bad_selected)
        pointer.chmod(0o600)
        check_storage(prof_nl, "selected", status=2)
        run(ctl, "checkpoint", "preview", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
            prof_nl, env=selected_env(prof_nl, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
            prof_nl, g1, f"op-fresh-{label}", "--own-library", "--link-listeners",
            env=selected_env(prof_nl, "selected"), status=1)
        assert pointer.read_bytes() == bad_selected
        assert act_receipt.read_bytes() == valid_receipt
        assert sorted(p.name for p in gens_dir.iterdir()) == before_entries

    # Restoring genuine selected.cbor allows a fresh chained activation to succeed.
    pointer.write_bytes(valid_selected)
    pointer.chmod(0o600)
    chained_cmd = [ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
                   prof_nl, g1, "op-chained-after-restore", "--own-library", "--link-listeners"]
    chained = json.loads(run(*chained_cmd, env=selected_env(prof_nl, "selected")))
    g2 = chained["installed"]["installation"]
    assert g2 != g1 and not chained["replayed"]
    check_storage(prof_nl, "selected", status=0)
    assert json.loads(run(*chained_cmd, env=selected_env(prof_nl, "selected"))) == dict(chained, replayed=True)

    # 4. Inconsistent listener reconciliation fields in activation-receipt.cbor must refuse
    # selection, writes, preview, replay, and fresh activation without altering staged files.
    prof_inv = root / "nl-reconcile-explicit"
    fresh_inv = restore_pair(app_b, sum_b, prof_inv, "op-fresh-inv")
    g0_inv = fresh_inv["installed"]["installation"]
    inv_act_cmd = [ctl, "checkpoint", "activate", folder_omitted, *lineage(sum_a), omitted_gen, omitted_sha,
                   prof_inv, g0_inv, "op-explicit-inv", "--own-library", "--link-listeners",
                   "--listener", PORTABLE_LISTENER]
    inv_act = json.loads(run(*inv_act_cmd, env=selected_env(prof_inv, "selected")))
    g1_inv = inv_act["installed"]["installation"]
    inv_gens = prof_inv / "data/generations"
    inv_receipt = inv_gens / g1_inv / "activation-receipt.cbor"
    inv_raw = inv_receipt.read_bytes()
    inv_stage = inv_gens / ".selected.cbor.tmp"
    inv_stage.write_bytes((inv_gens / "selected.cbor").read_bytes())
    inv_stage.chmod(0o600)
    for label, substituted in (("absent", ""), ("local", sum_b["local_listener"])):
        inv_receipt.write_bytes(replace_cbor_text_field(inv_raw, "reconciled_listener", PORTABLE_LISTENER, substituted))
        inv_receipt.chmod(0o600)
        before_inv = snapshot_tree(inv_gens)
        check_storage(prof_inv, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-rec-{label}", "should-fail",
            env=selected_env(prof_inv, "selected"), status=1)
        assert all(row["alias"] != f"blocked-rec-{label}" for row in alias_list(prof_inv, g1_inv))
        run(ctl, "checkpoint", "preview", folder_omitted, *lineage(sum_a), omitted_gen, omitted_sha,
            prof_inv, "--listener", PORTABLE_LISTENER, env=selected_env(prof_inv, "selected"), status=1)
        run(*inv_act_cmd, env=selected_env(prof_inv, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_omitted, *lineage(sum_a), omitted_gen, omitted_sha,
            prof_inv, g1_inv, f"op-adv-{label}", "--own-library", "--link-listeners",
            "--listener", PORTABLE_LISTENER, env=selected_env(prof_inv, "selected"), status=1)
        assert snapshot_tree(inv_gens) == before_inv
    inv_receipt.write_bytes(inv_raw)
    inv_receipt.chmod(0o600)
    check_storage(prof_inv, "selected", status=0)
    replayed_inv = json.loads(run(*inv_act_cmd, env=selected_env(prof_inv, "selected")))
    assert replayed_inv == dict(inv_act, replayed=True)
    assert not inv_stage.exists()

    # Non-linking activation receipts must keep reconciled_listener (and for keep-separate,
    # explicit_listener) empty.
    prof_sep = root / "nl-reconcile-sep"
    g0_sep = restore_pair(app_b, sum_b, prof_sep, "op-fresh-sep")["installed"]["installation"]
    sep_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), point(sum_a)["generation"],
               point(sum_a)["sha256"], prof_sep, g0_sep, "op-sep-inv", "--own-library", "--keep-separate"]
    sep_act = json.loads(run(*sep_cmd, env=selected_env(prof_sep, "selected")))
    g1_sep = sep_act["installed"]["installation"]
    sep_receipt = prof_sep / "data/generations" / g1_sep / "activation-receipt.cbor"
    sep_raw = sep_receipt.read_bytes()
    for field in ("reconciled_listener", "explicit_listener"):
        sep_receipt.write_bytes(replace_cbor_text_field(sep_raw, field, "", PORTABLE_LISTENER))
        sep_receipt.chmod(0o600)
        check_storage(prof_sep, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-sep-{field}", "should-fail",
            env=selected_env(prof_sep, "selected"), status=1)
        assert all(row["alias"] != f"blocked-sep-{field}" for row in alias_list(prof_sep, g1_sep))
        run(*sep_cmd, env=selected_env(prof_sep, "selected"), status=1)
    sep_receipt.write_bytes(sep_raw)
    sep_receipt.chmod(0o600)
    check_storage(prof_sep, "selected", status=0)
    assert json.loads(run(*sep_cmd, env=selected_env(prof_sep, "selected"))) == dict(sep_act, replayed=True)

    # Same-listener activations permit both none (with empty reconciled_listener) and explicit
    # --link-listeners (with reconciled_listener equal to local_listener), while rejecting
    # reconciled_listener on a none receipt.
    prof_same = root / "nl-reconcile-same"
    g0_same = restore_pair(app_a, sum_a, prof_same, "op-fresh-same")["installed"]["installation"]
    same_none_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), point(sum_a)["generation"],
                     point(sum_a)["sha256"], prof_same, g0_same, "op-same-none", "--own-library"]
    same_none = json.loads(run(*same_none_cmd, env=selected_env(prof_same, "selected")))
    assert same_none["reconciliation"] == "none" and same_none["reconciled_listener"] is None
    g1_same = same_none["installed"]["installation"]
    same_receipt = prof_same / "data/generations" / g1_same / "activation-receipt.cbor"
    same_raw = same_receipt.read_bytes()
    same_receipt.write_bytes(replace_cbor_text_field(same_raw, "reconciled_listener", "", sum_a["local_listener"]))
    same_receipt.chmod(0o600)
    check_storage(prof_same, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-none-rec", "should-fail",
        env=selected_env(prof_same, "selected"), status=1)
    run(*same_none_cmd, env=selected_env(prof_same, "selected"), status=1)
    same_receipt.write_bytes(same_raw)
    same_receipt.chmod(0o600)
    check_storage(prof_same, "selected", status=0)
    assert json.loads(run(*same_none_cmd, env=selected_env(prof_same, "selected"))) == dict(same_none, replayed=True)

    same_link_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), point(sum_a)["generation"],
                     point(sum_a)["sha256"], prof_same, g1_same, "op-same-link", "--own-library", "--link-listeners"]
    same_link = json.loads(run(*same_link_cmd, env=selected_env(prof_same, "selected")))
    assert same_link["reconciliation"] == "link" and same_link["reconciled_listener"] == sum_a["local_listener"]
    check_storage(prof_same, "selected", status=0)
    run(ctl, "genre-alias", "set", "same-link-ok", "canonical-same", env=selected_env(prof_same, "selected"))
    assert {"alias": "same-link-ok", "canonical": "canonical-same"} in alias_list(prof_same, "selected")
    assert json.loads(run(*same_link_cmd, env=selected_env(prof_same, "selected"))) == dict(same_link, replayed=True)

    # 5. Fresh-restore root receipt cross-check against selected.cbor and operation-ID reuse.
    prof_fresh = root / "nl-fresh-root-receipt"
    fresh_root = restore_pair(app_b, sum_b, prof_fresh, "op-fresh-root")
    g0_fresh = fresh_root["installed"]["installation"]
    fresh_gens = prof_fresh / "data/generations"
    fresh_pointer = fresh_gens / "selected.cbor"
    fresh_root_receipt = prof_fresh / "checkpoint-restore.cbor"
    orig_fresh_pointer = fresh_pointer.read_bytes()
    orig_root_receipt = fresh_root_receipt.read_bytes()
    assert orig_fresh_pointer == encode_selected_cbor(g0_fresh, "op-fresh-root")
    assert not (fresh_gens / g0_fresh / "activation-receipt.cbor").exists()

    fresh_stage = fresh_gens / ".selected.cbor.tmp"
    fresh_stage.write_bytes(orig_fresh_pointer)
    fresh_stage.chmod(0o600)

    # Changing selected.cbor's operation on a fresh restore must refuse storage checks, writes,
    # preview, and activation reuse of the original restore operation ID.
    mismatched_pointer = encode_selected_cbor(g0_fresh, "op-fresh-mismatched")
    fresh_pointer.write_bytes(mismatched_pointer)
    fresh_pointer.chmod(0o600)
    before_fresh = snapshot_tree(fresh_gens)
    check_storage(prof_fresh, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-fresh-op", "should-fail",
        env=selected_env(prof_fresh, "selected"), status=1)
    assert all(row["alias"] != "blocked-fresh-op" for row in alias_list(prof_fresh, g0_fresh))
    run(ctl, "checkpoint", "preview", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        prof_fresh, env=selected_env(prof_fresh, "selected"), status=1)
    run(ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        prof_fresh, g0_fresh, "op-fresh-root", "--own-library",
        env=selected_env(prof_fresh, "selected"), status=1)
    assert snapshot_tree(fresh_gens) == before_fresh
    assert fresh_root_receipt.read_bytes() == orig_root_receipt

    # Corrupt, symlinked, or non-private checkpoint-restore.cbor must also refuse selection.
    fresh_pointer.write_bytes(orig_fresh_pointer)
    fresh_pointer.chmod(0o600)
    for label in ("corrupt", "symlink", "wrong-mode"):
        if label == "corrupt":
            fresh_root_receipt.write_bytes(b"corrupt-restore-receipt")
            fresh_root_receipt.chmod(0o600)
        elif label == "symlink":
            fresh_root_receipt.unlink()
            fresh_root_receipt.symlink_to("missing-restore-receipt")
        else:
            fresh_root_receipt.chmod(0o644)
        before_rr = snapshot_tree(fresh_gens)
        check_storage(prof_fresh, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-rr-{label}", "should-fail",
            env=selected_env(prof_fresh, "selected"), status=1)
        assert all(row["alias"] != f"blocked-rr-{label}" for row in alias_list(prof_fresh, g0_fresh))
        run(ctl, "checkpoint", "preview", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
            prof_fresh, env=selected_env(prof_fresh, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
            prof_fresh, g0_fresh, f"op-rr-{label}", "--own-library",
            env=selected_env(prof_fresh, "selected"), status=1)
        assert snapshot_tree(fresh_gens) == before_rr
        if fresh_root_receipt.is_symlink():
            fresh_root_receipt.unlink()
        fresh_root_receipt.write_bytes(orig_root_receipt)
        fresh_root_receipt.chmod(0o600)

    # 6. Missing or unpopulated selected generation directory must refuse before reclaiming
    # a pending .selected.cbor.tmp.
    missing_gen = run(core, "mint").strip()
    fresh_pointer.write_bytes(encode_selected_cbor(missing_gen, "op-fresh-root"))
    fresh_pointer.chmod(0o600)
    before_missing = snapshot_tree(fresh_gens)
    check_storage(prof_fresh, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-missing-gen", "should-fail",
        env=selected_env(prof_fresh, "selected"), status=1)
    run(ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        prof_fresh, missing_gen, "op-missing-gen", "--own-library",
        env=selected_env(prof_fresh, "selected"), status=1)
    assert snapshot_tree(fresh_gens) == before_missing
    assert fresh_stage.is_file()

    empty_gen = run(core, "mint").strip()
    (fresh_gens / empty_gen).mkdir(mode=0o700)
    fresh_pointer.write_bytes(encode_selected_cbor(empty_gen, "op-fresh-root"))
    fresh_pointer.chmod(0o600)
    before_empty = snapshot_tree(fresh_gens)
    check_storage(prof_fresh, "selected", status=2)
    run(ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        prof_fresh, empty_gen, "op-empty-gen", "--own-library",
        env=selected_env(prof_fresh, "selected"), status=1)
    assert snapshot_tree(fresh_gens) == before_empty
    assert fresh_stage.is_file()
    (fresh_gens / empty_gen).rmdir()

    # Restoring the genuine fresh-restore pointer allows activation, cleans the pending stage,
    # and still blocks reuse of the initial restore operation ID in later chained activations.
    fresh_pointer.write_bytes(orig_fresh_pointer)
    fresh_pointer.chmod(0o600)
    check_storage(prof_fresh, "selected", status=0)
    first_after_fresh = json.loads(run(
        ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        prof_fresh, g0_fresh, "op-after-fresh-root", "--own-library",
        env=selected_env(prof_fresh, "selected"),
    ))
    g1_fresh = first_after_fresh["installed"]["installation"]
    assert g1_fresh != g0_fresh and not first_after_fresh["replayed"]
    assert not fresh_stage.exists()
    before_reuse = snapshot_tree(fresh_gens)
    run(ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        prof_fresh, g1_fresh, "op-fresh-root", "--own-library",
        env=selected_env(prof_fresh, "selected"), status=1, contains="initial restore")
    assert snapshot_tree(fresh_gens) == before_reuse

    # 7. Implicit --link-listeners replay must bind reconciled_listener to the pinned checkpoint's
    # verified listener before accepting replay or reclaiming .selected.cbor.tmp.
    tip_a = point(sum_a)
    prof_imp = root / "nl-implicit-link-replay"
    g0_imp = restore_pair(app_b, sum_b, prof_imp, "op-imp-fresh")["installed"]["installation"]
    imp_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
               prof_imp, g0_imp, "op-imp-link", "--own-library", "--link-listeners"]
    imp_act = json.loads(run(*imp_cmd, env=selected_env(prof_imp, "selected")))
    assert imp_act["local_listener"] == sum_b["local_listener"]
    assert imp_act["reconciled_listener"] == sum_a["local_listener"] and not imp_act["replayed"]
    g1_imp = imp_act["installed"]["installation"]
    imp_gens = prof_imp / "data/generations"
    imp_receipt = imp_gens / g1_imp / "activation-receipt.cbor"
    imp_raw = imp_receipt.read_bytes()
    imp_stage = imp_gens / ".selected.cbor.tmp"
    imp_stage.write_bytes((imp_gens / "selected.cbor").read_bytes())
    imp_stage.chmod(0o600)
    for substituted in (sum_b["local_listener"], PORTABLE_LISTENER):
        imp_receipt.write_bytes(replace_cbor_text_field(
            imp_raw, "reconciled_listener", sum_a["local_listener"], substituted))
        imp_receipt.chmod(0o600)
        before_imp = snapshot_tree(imp_gens)
        run(*imp_cmd, env=selected_env(prof_imp, "selected"), status=1)
        assert snapshot_tree(imp_gens) == before_imp
        assert imp_stage.is_file()
    imp_receipt.write_bytes(imp_raw)
    imp_receipt.chmod(0o600)
    replayed_imp = json.loads(run(*imp_cmd, env=selected_env(prof_imp, "selected")))
    assert replayed_imp == dict(imp_act, replayed=True)
    assert not imp_stage.exists()

    # 8. Replacing checkpoint-restore.cbor with a foreign or damaged root receipt after a chained
    # activation must refuse selection, preview, replay, and operation-ID reuse while preserving
    # staged files; genuine pre-existing installations without a fresh-restore receipt still work.
    prof_rb = root / "nl-root-receipt-binding"
    g0_rb = restore_pair(app_b, sum_b, prof_rb, "restore-original")["installed"]["installation"]
    rb_succ_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                   prof_rb, g0_rb, "op-rb-succ", "--own-library", "--link-listeners"]
    rb_succ = json.loads(run(*rb_succ_cmd, env=selected_env(prof_rb, "selected")))
    g1_rb = rb_succ["installed"]["installation"]
    rb_gens = prof_rb / "data/generations"
    rb_root_receipt = prof_rb / "checkpoint-restore.cbor"
    orig_rb_receipt = rb_root_receipt.read_bytes()
    rb_stage = rb_gens / ".selected.cbor.tmp"
    rb_stage.write_bytes((rb_gens / "selected.cbor").read_bytes())
    rb_stage.chmod(0o600)

    before_rb_reuse = snapshot_tree(rb_gens)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_rb, g1_rb, "restore-original", "--own-library", "--link-listeners",
        env=selected_env(prof_rb, "selected"), status=1, contains="initial restore")
    assert snapshot_tree(rb_gens) == before_rb_reuse
    assert rb_stage.is_file()

    prof_foreign_rr = root / "nl-foreign-root-restore"
    foreign_rr = restore_pair(app_b, sum_b, prof_foreign_rr, "op-foreign-restore")
    assert foreign_rr["installed"]["installation"] != g0_rb
    foreign_rr_bytes = (prof_foreign_rr / "checkpoint-restore.cbor").read_bytes()

    for label in ("foreign", "corrupt", "symlink", "wrong-mode"):
        if rb_root_receipt.is_symlink():
            rb_root_receipt.unlink()
        if label == "foreign":
            rb_root_receipt.write_bytes(foreign_rr_bytes)
            rb_root_receipt.chmod(0o600)
        elif label == "corrupt":
            rb_root_receipt.write_bytes(b"corrupt-root-receipt")
            rb_root_receipt.chmod(0o600)
        elif label == "symlink":
            rb_root_receipt.unlink()
            rb_root_receipt.symlink_to("missing-root-receipt")
        else:
            rb_root_receipt.write_bytes(orig_rb_receipt)
            rb_root_receipt.chmod(0o644)
        before_rb = snapshot_tree(rb_gens)
        check_storage(prof_rb, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-rb-{label}", "should-fail",
            env=selected_env(prof_rb, "selected"), status=1)
        assert all(row["alias"] != f"blocked-rb-{label}" for row in alias_list(prof_rb, g1_rb))
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_rb, env=selected_env(prof_rb, "selected"), status=1)
        run(*rb_succ_cmd, env=selected_env(prof_rb, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_rb, g1_rb, "restore-original", "--own-library", "--link-listeners",
            env=selected_env(prof_rb, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_rb, g1_rb, f"op-rb-new-{label}", "--own-library", "--link-listeners",
            env=selected_env(prof_rb, "selected"), status=1)
        assert snapshot_tree(rb_gens) == before_rb
        assert rb_stage.is_file()

    if rb_root_receipt.is_symlink():
        rb_root_receipt.unlink()
    rb_root_receipt.write_bytes(orig_rb_receipt)
    rb_root_receipt.chmod(0o600)
    check_storage(prof_rb, "selected", status=0)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_rb, g1_rb, "restore-original", "--own-library", "--link-listeners",
        env=selected_env(prof_rb, "selected"), status=1, contains="initial restore")
    assert rb_stage.is_file()
    rb_next = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_rb, g1_rb, "op-rb-valid-next", "--own-library", "--link-listeners",
        env=selected_env(prof_rb, "selected"),
    ))
    assert rb_next["installed"]["installation"] != g1_rb and not rb_next["replayed"]
    assert not rb_stage.exists()

    # 9. Deleting selected.cbor on a profile with existing restore or activation receipts must refuse
    # preview and activation without reclaiming .selected.cbor.tmp or minting a duplicate generation,
    # while preserving genuine first activation on an unselected installation without receipts.
    prof_ms = root / "nl-missing-selector"
    g0_ms = restore_pair(app_b, sum_b, prof_ms, "op-ms-fresh")["installed"]["installation"]
    ms_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              prof_ms, g0_ms, "stable-op", "--own-library", "--link-listeners"]
    ms_act = json.loads(run(*ms_cmd, env=selected_env(prof_ms, "selected")))
    g1_ms = ms_act["installed"]["installation"]
    assert g1_ms != g0_ms and not ms_act["replayed"]
    assert json.loads(run(*ms_cmd, env=selected_env(prof_ms, "selected"))) == dict(ms_act, replayed=True)

    ms_gens = prof_ms / "data/generations"
    ms_pointer = ms_gens / "selected.cbor"
    valid_ms_pointer = ms_pointer.read_bytes()
    ms_stage = ms_gens / ".selected.cbor.tmp"
    ms_stage.write_bytes(valid_ms_pointer)
    ms_stage.chmod(0o600)
    ms_pointer.unlink()

    before_ms = snapshot_tree(ms_gens)
    check_storage(prof_ms, "selected", status=2)
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_ms, "--prior-generation", g0_ms, env=selected_env(prof_ms, "selected"),
        status=1, contains="Selected store generation pointer is missing")
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_ms, env=selected_env(prof_ms, "selected"),
        status=1, contains="Selected store generation pointer is missing")
    run(*ms_cmd, env=selected_env(prof_ms, "selected"),
        status=1, contains="Selected store generation pointer is missing")
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_ms, g0_ms, "op-ms-distinct", "--own-library", "--link-listeners",
        env=selected_env(prof_ms, "selected"), status=1, contains="Selected store generation pointer is missing")
    assert snapshot_tree(ms_gens) == before_ms
    assert ms_stage.is_file()

    # Restoring selected.cbor restores exact replay and reclaims .selected.cbor.tmp.
    ms_pointer.write_bytes(valid_ms_pointer)
    ms_pointer.chmod(0o600)
    check_storage(prof_ms, "selected", status=0)
    assert json.loads(run(*ms_cmd, env=selected_env(prof_ms, "selected"))) == dict(ms_act, replayed=True)
    assert not ms_stage.exists()

    # Missing selected.cbor on a fresh-restored profile with no activation receipts yet (including
    # when checkpoint-restore.cbor is corrupt) must also refuse before reclaiming .selected.cbor.tmp.
    prof_fms = root / "nl-fresh-missing-selector"
    g0_fms = restore_pair(app_b, sum_b, prof_fms, "op-fms-fresh")["installed"]["installation"]
    fms_gens = prof_fms / "data/generations"
    fms_pointer = fms_gens / "selected.cbor"
    fms_stage = fms_gens / ".selected.cbor.tmp"
    fms_stage.write_bytes(fms_pointer.read_bytes())
    fms_stage.chmod(0o600)
    fms_pointer.unlink()
    for corrupt_rr in (False, True):
        if corrupt_rr:
            (prof_fms / "checkpoint-restore.cbor").write_bytes(b"corrupt-restore")
            (prof_fms / "checkpoint-restore.cbor").chmod(0o600)
        before_fms = snapshot_tree(fms_gens)
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_fms, "--prior-generation", g0_fms, env=selected_env(prof_fms, "selected"),
            status=1, contains="Selected store generation pointer is missing")
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_fms, g0_fms, "op-fms-act", "--own-library", "--link-listeners",
            env=selected_env(prof_fms, "selected"), status=1, contains="Selected store generation pointer is missing")
        assert snapshot_tree(fms_gens) == before_fms
        assert fms_stage.is_file()

    # Genuine unselected installation without checkpoint-restore.cbor or activation-receipt.cbor:
    # first activation and chained activation succeed, and deleting selected.cbor afterward refuses
    # because the activation receipt proves a selector was published.
    pre_folder = root / "nl-pre-unused-folder"
    pre_folder.mkdir(mode=0o700)
    pre_app = Installation(root / "nl-preexisting-unselected", pre_folder)
    assert not (pre_app.profile / "checkpoint-restore.cbor").exists()
    assert not (pre_app.profile / "data/generations/selected.cbor").exists()
    pre_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(pre_app.profile))
    pre_preview = json.loads(run(
        ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pre_app.profile, "--prior-generation", pre_app.generation, env=pre_env,
    ))
    assert pre_preview["prior_generation"] == pre_app.generation
    pre_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
               pre_app.profile, pre_app.generation, "op-pre-first", "--own-library", "--link-listeners"]
    pre_first = json.loads(run(*pre_cmd, env=pre_env))
    g1_pre = pre_first["installed"]["installation"]
    assert g1_pre != pre_app.generation and not pre_first["replayed"]
    check_storage(pre_app.profile, "selected", status=0)

    # Deleting selected.cbor with only an activation-receipt.cbor present (no checkpoint-restore.cbor)
    # must refuse preview and retry without reclaiming .selected.cbor.tmp or minting a duplicate.
    pre_gens = pre_app.profile / "data/generations"
    pre_pointer = pre_gens / "selected.cbor"
    valid_pre_pointer = pre_pointer.read_bytes()
    pre_stage = pre_gens / ".selected.cbor.tmp"
    pre_stage.write_bytes(valid_pre_pointer)
    pre_stage.chmod(0o600)
    pre_pointer.unlink()
    before_pre_missing = snapshot_tree(pre_gens)
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pre_app.profile, "--prior-generation", pre_app.generation, env=pre_env,
        status=1, contains="Selected store generation pointer is missing")
    run(*pre_cmd, env=pre_env, status=1, contains="Selected store generation pointer is missing")
    assert snapshot_tree(pre_gens) == before_pre_missing
    assert pre_stage.is_file()

    # Restoring selected.cbor allows replay, chained activation, and still blocks operation reuse.
    pre_pointer.write_bytes(valid_pre_pointer)
    pre_pointer.chmod(0o600)
    assert json.loads(run(*pre_cmd, env=pre_env)) == dict(pre_first, replayed=True)
    assert not pre_stage.exists()
    pre_second = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pre_app.profile, g1_pre, "op-pre-second", "--own-library", "--link-listeners", env=pre_env,
    ))
    g2_pre = pre_second["installed"]["installation"]
    assert g2_pre != g1_pre and not pre_second["replayed"]
    check_storage(pre_app.profile, "selected", status=0)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pre_app.profile, g2_pre, "op-pre-first", "--own-library", "--link-listeners", env=pre_env,
        status=1, contains="earlier generation")

    # 10. Explicit --listener replay succeeds when only the external checkpoint folder is offline,
    # while wrong or omitted listener arguments still refuse.
    ex_folder = root / "nl-ex-unused-folder"
    ex_folder.mkdir(mode=0o700)
    ex_app = Installation(root / "nl-explicit-offline", ex_folder)
    ex_env = selected_env(ex_app.profile, "selected")
    ex_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              ex_app.profile, ex_app.generation, "op-explicit-offline", "--own-library", "--link-listeners",
              "--listener", sum_a["local_listener"]]
    ex_genuine = json.loads(run(*ex_cmd, env=ex_env))
    assert not ex_genuine["replayed"]
    assert json.loads(run(*ex_cmd, env=ex_env)) == dict(ex_genuine, replayed=True)
    offline_a = folder_a.with_name("nl-src-a-offline")
    folder_a.rename(offline_a)
    try:
        assert json.loads(run(*ex_cmd, env=ex_env)) == dict(ex_genuine, replayed=True)
        run(*ex_cmd[:-2], env=ex_env, status=1)
        run(*ex_cmd[:-1], PORTABLE_LISTENER, env=ex_env, status=1)
    finally:
        offline_a.rename(folder_a)
    assert json.loads(run(*ex_cmd, env=ex_env)) == dict(ex_genuine, replayed=True)

    # 11. Tampering only core_origin, history_origin, or listener in checkpoint-restore.cbor
    # must refuse startup, selected writes, preview, activation replay, and new activations
    # while leaving .selected.cbor.tmp intact, both at the root and after a chained successor.
    prof_rm = root / "nl-root-meta-binding"
    fr_rm = restore_pair(app_b, sum_b, prof_rm, "op-rm-root")
    g0_rm = fr_rm["installed"]["installation"]
    rm_gens = prof_rm / "data/generations"
    rm_receipt = prof_rm / "checkpoint-restore.cbor"
    orig_rm_receipt = rm_receipt.read_bytes()
    rm_stage = rm_gens / ".selected.cbor.tmp"
    rm_stage.write_bytes((rm_gens / "selected.cbor").read_bytes())
    rm_stage.chmod(0o600)

    # First verify refusal directly on the fresh-restore root before any successor activation.
    from_core = fr_rm["installed"]["core_origin"]
    assert orig_rm_receipt.count(from_core.encode()) == 1
    rm_receipt.write_bytes(orig_rm_receipt.replace(from_core.encode(), sum_a["core_origin"].encode()))
    rm_receipt.chmod(0o600)
    before_rm_root = snapshot_tree(rm_gens)
    check_storage(prof_rm, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-root-core", "should-fail",
        env=selected_env(prof_rm, "selected"), status=1)
    assert all(row["alias"] != "blocked-root-core" for row in alias_list(prof_rm, g0_rm))
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_rm, env=selected_env(prof_rm, "selected"), status=1)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_rm, g0_rm, "op-rm-blocked", "--own-library", "--link-listeners",
        env=selected_env(prof_rm, "selected"), status=1)
    assert snapshot_tree(rm_gens) == before_rm_root
    assert rm_stage.is_file()

    # Restore original receipt, activate a chained successor g1, and test all three root fields.
    rm_receipt.write_bytes(orig_rm_receipt)
    rm_receipt.chmod(0o600)
    rm_succ_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                   prof_rm, g0_rm, "op-rm-succ", "--own-library", "--link-listeners"]
    rm_succ = json.loads(run(*rm_succ_cmd, env=selected_env(prof_rm, "selected")))
    g1_rm = rm_succ["installed"]["installation"]
    assert not rm_stage.exists()
    rm_stage.write_bytes((rm_gens / "selected.cbor").read_bytes())
    rm_stage.chmod(0o600)

    for label, old_val, new_val in (
        ("core-origin", fr_rm["installed"]["core_origin"], sum_a["core_origin"]),
        ("history-origin", fr_rm["installed"]["history_origin"], sum_a["history_origin"]),
        ("listener", fr_rm["local_listener"], PORTABLE_LISTENER),
    ):
        assert old_val != new_val and orig_rm_receipt.count(old_val.encode()) == 1
        rm_receipt.write_bytes(orig_rm_receipt.replace(old_val.encode(), new_val.encode()))
        rm_receipt.chmod(0o600)
        before_rm = snapshot_tree(rm_gens)
        restore_pair(app_b, sum_b, prof_rm, "op-rm-root", status=1, contains="does not match the installed pair")
        check_storage(prof_rm, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-rm-{label}", "should-fail",
            env=selected_env(prof_rm, "selected"), status=1)
        assert all(row["alias"] != f"blocked-rm-{label}" for row in alias_list(prof_rm, g1_rm))
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_rm, env=selected_env(prof_rm, "selected"), status=1)
        run(*rm_succ_cmd, env=selected_env(prof_rm, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_rm, g1_rm, f"op-rm-new-{label}", "--own-library", "--link-listeners",
            env=selected_env(prof_rm, "selected"), status=1)
        assert snapshot_tree(rm_gens) == before_rm
        assert rm_stage.is_file()

    rm_receipt.write_bytes(orig_rm_receipt)
    rm_receipt.chmod(0o600)
    check_storage(prof_rm, "selected", status=0)
    assert restore_pair(app_b, sum_b, prof_rm, "op-rm-root")["replayed"] is True
    assert json.loads(run(*rm_succ_cmd, env=selected_env(prof_rm, "selected"))) == dict(rm_succ, replayed=True)
    assert not rm_stage.exists()

    # 12. Retained .muzaiten-restore.owner must preserve a published generation when selected.cbor
    # is lost (both without writes and with post-publish writes, even if .selected.cbor.tmp exists),
    # while still reclaiming a provably unpublished before-publish stage cleanly.
    as_folder = root / "nl-after-sync-unused"
    as_folder.mkdir(mode=0o700)
    as_app = Installation(root / "nl-after-sync", as_folder)
    as_env = selected_env(as_app.profile, "selected")
    as_gens = as_app.profile / "data/generations"
    as_pointer = as_gens / "selected.cbor"
    as_stage = as_gens / ".selected.cbor.tmp"
    as_owner = as_gens / ".muzaiten-restore.owner"
    as_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              as_app.profile, as_app.generation, "op-after-sync", "--own-library", "--link-listeners"]
    as_act = json.loads(run(*as_cmd, env=as_env))
    g1_as = as_act["installed"]["installation"]
    g1_as_dir = as_gens / g1_as
    g1_as_stat = os.lstat(g1_as_dir)
    g1_as_cut = read_staged_cut(g1_as_dir)
    as_owner.write_bytes(encode_used_stage_owner_cbor(
        g1_as, g1_as_stat.st_dev, g1_as_stat.st_ino, as_app.generation, "op-after-sync", g1_as_cut))
    as_owner.chmod(0o600)
    valid_as_pointer = as_pointer.read_bytes()

    # 12a. After-sync retained owner without user writes: missing .selected.cbor.tmp proves publication happened.
    as_pointer.unlink()
    before_as_clean = snapshot_tree(as_gens)
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        as_app.profile, "--prior-generation", as_app.generation, env=as_env,
        status=1, contains="Selected store generation pointer is missing")
    run(*as_cmd, env=as_env, status=1, contains="Selected store generation pointer is missing")
    assert snapshot_tree(as_gens) == before_as_clean
    assert g1_as_dir.is_dir()

    # 12b. After-sync retained owner with user writes: survives missing selected.cbor even with .selected.cbor.tmp.
    as_pointer.write_bytes(valid_as_pointer)
    as_pointer.chmod(0o600)
    check_storage(as_app.profile, "selected", status=0)
    run(ctl, "genre-alias", "set", "published-edit", "must-survive", env=as_env)
    assert {"alias": "published-edit", "canonical": "must-survive"} in alias_list(as_app.profile, "selected")
    assert as_owner.is_file()
    as_pointer.unlink()
    for with_temp in (False, True):
        if with_temp:
            as_stage.write_bytes(valid_as_pointer)
            as_stage.chmod(0o600)
        before_as_dirty = snapshot_tree(as_gens)
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            as_app.profile, "--prior-generation", as_app.generation, env=as_env,
            status=1, contains="Selected store generation pointer is missing")
        run(*as_cmd, env=as_env, status=1, contains="Selected store generation pointer is missing")
        assert snapshot_tree(as_gens) == before_as_dirty
        assert g1_as_dir.is_dir()
        run(ctl, "--json", "genre-alias", "list", env=selected_env(as_app.profile, g1_as),
            status=1, contains="unfinished restore stage")
    as_stage.unlink(missing_ok=True)

    # Restoring selected.cbor recovers exact replay, removes retained owner, and keeps published-edit.
    as_pointer.write_bytes(valid_as_pointer)
    as_pointer.chmod(0o600)
    assert json.loads(run(*as_cmd, env=as_env)) == dict(as_act, replayed=True)
    assert not as_owner.exists()
    assert {"alias": "published-edit", "canonical": "must-survive"} in alias_list(as_app.profile, "selected")

    # 12c. Before-publish crash state (matching .muzaiten-restore.owner + .selected.cbor.tmp +
    # zero post-staging store writes) still allows preview and reclaims the unpublished stage on retry.
    bp_folder = root / "nl-before-publish-unused"
    bp_folder.mkdir(mode=0o700)
    bp_app = Installation(root / "nl-before-publish", bp_folder)
    bp_env = selected_env(bp_app.profile, "selected")
    bp_gens = bp_app.profile / "data/generations"
    bp_pointer = bp_gens / "selected.cbor"
    bp_stage = bp_gens / ".selected.cbor.tmp"
    bp_owner = bp_gens / ".muzaiten-restore.owner"
    bp_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              bp_app.profile, bp_app.generation, "op-before-publish", "--own-library", "--link-listeners"]
    bp_first = json.loads(run(*bp_cmd, env=bp_env))
    g1_bp = bp_first["installed"]["installation"]
    g1_bp_dir = bp_gens / g1_bp
    g1_bp_stat = os.lstat(g1_bp_dir)
    g1_bp_cut = read_staged_cut(g1_bp_dir)
    bp_owner.write_bytes(encode_used_stage_owner_cbor(
        g1_bp, g1_bp_stat.st_dev, g1_bp_stat.st_ino, bp_app.generation, "op-before-publish", g1_bp_cut))
    bp_owner.chmod(0o600)
    bp_pointer.rename(bp_stage)
    assert not bp_pointer.exists() and bp_stage.is_file() and bp_owner.is_file()

    bp_preview = json.loads(run(
        ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        bp_app.profile, "--prior-generation", bp_app.generation, env=bp_env,
    ))
    assert bp_preview["prior_generation"] == bp_app.generation
    bp_retry = json.loads(run(*bp_cmd, env=bp_env))
    assert not bp_retry["replayed"]
    assert bp_retry["installed"]["installation"] != g1_bp
    assert not g1_bp_dir.exists() and not bp_owner.exists() and not bp_stage.exists()
    assert bp_pointer.is_file()

    # 13. Missing selected.cbor on explicit-prior and inferred-prior preview must refuse before
    # inspecting or staging the checkpoint source (verified with the checkpoint folder offline).
    ex_gens = ex_app.profile / "data/generations"
    ex_pointer = ex_gens / "selected.cbor"
    ex_stage = ex_gens / ".selected.cbor.tmp"
    saved_ex_pointer = ex_pointer.read_bytes()
    ex_stage.write_bytes(saved_ex_pointer)
    ex_stage.chmod(0o600)
    ex_pointer.unlink()
    before_ex_missing = snapshot_tree(ex_gens)
    folder_a.rename(offline_a)
    try:
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            ex_app.profile, "--prior-generation", ex_app.generation, env=ex_env,
            status=1, contains="Selected store generation pointer is missing")
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            ex_app.profile, env=ex_env,
            status=1, contains="Selected store generation pointer is missing")
    finally:
        offline_a.rename(folder_a)
    assert snapshot_tree(ex_gens) == before_ex_missing
    assert ex_stage.is_file()
    ex_pointer.write_bytes(saved_ex_pointer)
    ex_pointer.chmod(0o600)

    # 14. Unpublished restore stages are blocked from external opening by StoreGeneration::select
    # AND direct DomainCoordinator writers, and reclaiming a promoted staged generation acquires
    # its exclusive generation lease before checking stagedCut and holds that lease through atomic
    # quarantine and deletion.
    def assert_lock_held(lock_file):
        with open(lock_file, "r+b") as handle:
            try:
                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                return
            fcntl.flock(handle.fileno(), fcntl.LOCK_UN)
            raise AssertionError(f"Expected exclusive lease on {lock_file}")

    def simulate_pre_guard_write(gens_dir, prof_dir, gen_id, cmd_name="append"):
        # Simulate a writer that predates the .muzaiten-restore.owner guard by moving the
        # ownership file aside only for the direct write, then restoring it intact.
        owner_file = gens_dir / ".muzaiten-restore.owner"
        saved_owner = owner_file.read_bytes()
        owner_file.unlink()
        try:
            run(caller, prof_dir, gen_id, cmd_name)
        finally:
            owner_file.write_bytes(saved_owner)
            owner_file.chmod(0o600)

    # 14a. First activation stopped after promotion and before selector publish: BOTH external CLI
    # and direct DomainCoordinator refuse opening the unpublished stage, and a simulated pre-guard
    # direct write advancing the cut causes retry to refuse while preserving the generation and write.
    r1_folder = root / "nl-race-first-unused"
    r1_folder.mkdir(mode=0o700)
    r1_app = Installation(root / "nl-race-first", r1_folder)
    r1_env = selected_env(r1_app.profile, "selected")
    r1_gens = r1_app.profile / "data/generations"
    r1_existing = {p.name for p in r1_gens.iterdir() if p.is_dir()}
    run(caller, "activate-phase", "interrupt", "after-stage-promote",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        r1_app.profile, r1_app.generation, "op-race-first", "link",
        env=r1_env, status=-signal.SIGKILL)
    r1_new = [p.name for p in r1_gens.iterdir() if p.is_dir() and p.name not in r1_existing]
    assert len(r1_new) == 1
    g1_r1 = r1_new[0]
    assert not g1_r1.startswith(".")
    assert not (r1_gens / f".muzaiten-stage-{g1_r1}").exists()
    assert not (r1_gens / "selected.cbor").exists()
    assert (r1_gens / ".selected.cbor.tmp").is_file()
    assert (r1_gens / ".muzaiten-restore.owner").is_file()
    assert (r1_gens / g1_r1 / "activation-receipt.cbor").is_file()
    check_storage(r1_app.profile, g1_r1, status=2)
    run(ctl, "genre-alias", "set", "race-before-first", "keep-first",
        env=selected_env(r1_app.profile, g1_r1), status=1, contains="unfinished restore stage")
    run(ctl, "--json", "genre-alias", "list",
        env=selected_env(r1_app.profile, g1_r1), status=1, contains="unfinished restore stage")
    run(caller, r1_app.profile, g1_r1, "append",
        status=1, contains="unfinished restore stage")
    cut_before_r1 = read_staged_cut(r1_gens / g1_r1)
    simulate_pre_guard_write(r1_gens, r1_app.profile, g1_r1, "append")
    cut_after_r1 = read_staged_cut(r1_gens / g1_r1)
    assert cut_after_r1 != cut_before_r1
    before_r1 = snapshot_tree(r1_gens)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        r1_app.profile, r1_app.generation, "op-race-first", "--own-library", "--link-listeners",
        env=r1_env, status=1)
    assert snapshot_tree(r1_gens) == before_r1
    assert read_staged_cut(r1_gens / g1_r1) == cut_after_r1

    # 14b. Chained activation (selected.cbor present) exercises both the unpublished-stage refusal
    # (CLI + direct DomainCoordinator) and reclaim's exclusive generation lease on both sides of the
    # lock: busy while held, holding LOCK_EX during quarantine/deletion, and refusing if a pre-guard
    # writer advances the cut.
    prof_r2 = root / "nl-race-chained"
    g0_r2 = restore_pair(app_b, sum_b, prof_r2, "op-r2-root")["installed"]["installation"]
    r2_env = selected_env(prof_r2, "selected")
    r2_gens = prof_r2 / "data/generations"
    r2_existing = {p.name for p in r2_gens.iterdir() if p.is_dir()}
    run(caller, "activate-phase", "interrupt", "after-stage-promote",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_r2, g0_r2, "op-r2-chain", "link",
        env=r2_env, status=-signal.SIGKILL)
    r2_new = [p.name for p in r2_gens.iterdir() if p.is_dir() and p.name not in r2_existing]
    assert len(r2_new) == 1
    g1_r2 = r2_new[0]
    assert not g1_r2.startswith(".")
    assert (r2_gens / "selected.cbor").read_bytes() == encode_selected_cbor(g0_r2, "op-r2-root")
    assert (r2_gens / ".selected.cbor.tmp").is_file()
    assert (r2_gens / ".muzaiten-restore.owner").is_file()
    assert (r2_gens / g1_r2 / "activation-receipt.cbor").is_file()
    check_storage(prof_r2, g1_r2, status=2)
    run(ctl, "genre-alias", "set", "race-blocked-cli", "must-fail",
        env=selected_env(prof_r2, g1_r2), status=1, contains="unfinished restore stage")
    run(caller, prof_r2, g1_r2, "append",
        status=1, contains="unfinished restore stage")
    # The already-selected prior generation remains readable and writable.
    check_storage(prof_r2, "selected", status=0)

    with open(r2_gens / f"{g1_r2}.lock", "r+b") as external_lock:
        fcntl.flock(external_lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        try:
            run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                prof_r2, g0_r2, "op-r2-chain", "--own-library", "--link-listeners",
                env=r2_env, status=4)
            assert (r2_gens / g1_r2).is_dir()
        finally:
            fcntl.flock(external_lock.fileno(), fcntl.LOCK_UN)

    # Pause retry right after reclaim acquires the exclusive lease and verifies stagedCut:
    # external CLI and direct DomainCoordinator refuse with unfinished restore stage, the OS
    # exclusive generation lease is held, and resuming retry removes the staged generation cleanly.
    with subprocess.Popen(
        [caller, "activate-phase", "pause", "before-reclaim-delete",
         folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
         prof_r2, g0_r2, "op-r2-chain", "link"],
        env=r2_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as paused_reclaim:
        try:
            assert select.select([paused_reclaim.stdout], [], [], 15)[0]
            assert paused_reclaim.stdout.readline() == b"paused\n"
            assert_lock_held(r2_gens / f"{g1_r2}.lock")
            run(ctl, "genre-alias", "set", "race-during-lock", "must-fail",
                env=selected_env(prof_r2, g1_r2), status=1, contains="unfinished restore stage")
            run(caller, prof_r2, g1_r2, "edit-restored-rating",
                status=1, contains="unfinished restore stage")
            paused_reclaim.stdin.write(b"\n")
            paused_reclaim.stdin.flush()
            out, err = paused_reclaim.communicate(timeout=35)
            assert paused_reclaim.returncode == 0, (out, err)
            r2_retry = json.loads(out.decode())
        finally:
            if paused_reclaim.poll() is None:
                paused_reclaim.kill()
                paused_reclaim.communicate(timeout=15)
    g2_r2 = r2_retry["installed"]["installation"]
    assert not r2_retry["replayed"] and g2_r2 != g1_r2
    assert not (r2_gens / g1_r2).exists()
    assert not (r2_gens / f".muzaiten-reclaim-{g1_r2}").exists()
    assert not (r2_gens / ".muzaiten-restore.owner").exists()
    assert not (r2_gens / ".selected.cbor.tmp").exists()
    assert all(row["alias"] != "race-during-lock" for row in alias_list(prof_r2, "selected"))

    # A simulated pre-guard write committing to the promoted staged generation BEFORE reclaim
    # acquires the exclusive lease must cause retry to refuse and preserve the generation and write.
    r2_existing2 = {p.name for p in r2_gens.iterdir() if p.is_dir()}
    run(caller, "activate-phase", "interrupt", "after-stage-promote",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_r2, g2_r2, "op-r2-chain2", "link",
        env=r2_env, status=-signal.SIGKILL)
    r2_new2 = [p.name for p in r2_gens.iterdir() if p.is_dir() and p.name not in r2_existing2]
    assert len(r2_new2) == 1
    g3_r2 = r2_new2[0]
    run(ctl, "genre-alias", "set", "race-before-chained", "keep-chained",
        env=selected_env(prof_r2, g3_r2), status=1, contains="unfinished restore stage")
    run(caller, prof_r2, g3_r2, "edit-restored-rating",
        status=1, contains="unfinished restore stage")
    cut_before_r2 = read_staged_cut(r2_gens / g3_r2)
    simulate_pre_guard_write(r2_gens, prof_r2, g3_r2, "edit-restored-rating")
    cut_after_r2 = read_staged_cut(r2_gens / g3_r2)
    assert cut_after_r2 != cut_before_r2
    before_r2_second = snapshot_tree(r2_gens)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_r2, g2_r2, "op-r2-chain2", "--own-library", "--link-listeners",
        env=r2_env, status=1)
    assert snapshot_tree(r2_gens) == before_r2_second
    assert read_staged_cut(r2_gens / g3_r2) == cut_after_r2

    # 15. Retained owner with stagedCut must preserve a published generation even if BOTH
    # selected.cbor and activation-receipt.cbor are removed (both clean and with user writes).
    nr_folder = root / "nl-no-receipt-unused"
    nr_folder.mkdir(mode=0o700)
    nr_app = Installation(root / "nl-no-receipt", nr_folder)
    nr_env = selected_env(nr_app.profile, "selected")
    nr_gens = nr_app.profile / "data/generations"
    nr_pointer = nr_gens / "selected.cbor"
    nr_stage = nr_gens / ".selected.cbor.tmp"
    nr_owner = nr_gens / ".muzaiten-restore.owner"
    nr_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              nr_app.profile, nr_app.generation, "op-no-receipt", "--own-library", "--link-listeners"]
    nr_act = json.loads(run(*nr_cmd, env=nr_env))
    g1_nr = nr_act["installed"]["installation"]
    g1_nr_dir = nr_gens / g1_nr
    g1_nr_stat = os.lstat(g1_nr_dir)
    g1_nr_cut = read_staged_cut(g1_nr_dir)
    nr_owner.write_bytes(encode_used_stage_owner_cbor(
        g1_nr, g1_nr_stat.st_dev, g1_nr_stat.st_ino, nr_app.generation, "op-no-receipt", g1_nr_cut))
    nr_owner.chmod(0o600)
    valid_nr_pointer = nr_pointer.read_bytes()
    nr_receipt_path = g1_nr_dir / "activation-receipt.cbor"
    valid_nr_receipt = nr_receipt_path.read_bytes()

    # 15a. Clean after-sync retained owner with both selected.cbor and activation-receipt.cbor removed.
    nr_pointer.unlink()
    nr_receipt_path.unlink()
    before_nr_clean = snapshot_tree(nr_gens)
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        nr_app.profile, "--prior-generation", nr_app.generation, env=nr_env,
        status=1, contains="Selected store generation pointer is missing")
    run(*nr_cmd, env=nr_env, status=1, contains="Selected store generation pointer is missing")
    assert snapshot_tree(nr_gens) == before_nr_clean
    assert g1_nr_dir.is_dir()

    # 15b. After-sync retained owner with committed user write and both selected.cbor and
    # activation-receipt.cbor removed (with and without .selected.cbor.tmp present).
    nr_pointer.write_bytes(valid_nr_pointer)
    nr_pointer.chmod(0o600)
    nr_receipt_path.write_bytes(valid_nr_receipt)
    nr_receipt_path.chmod(0o600)
    check_storage(nr_app.profile, "selected", status=0)
    run(ctl, "genre-alias", "set", "survive-no-receipt", "must-survive", env=nr_env)
    assert {"alias": "survive-no-receipt", "canonical": "must-survive"} in alias_list(nr_app.profile, "selected")
    nr_pointer.unlink()
    nr_receipt_path.unlink()
    for with_temp in (False, True):
        if with_temp:
            nr_stage.write_bytes(valid_nr_pointer)
            nr_stage.chmod(0o600)
        before_nr_dirty = snapshot_tree(nr_gens)
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            nr_app.profile, "--prior-generation", nr_app.generation, env=nr_env,
            status=1, contains="Selected store generation pointer is missing")
        run(*nr_cmd, env=nr_env, status=1, contains="Selected store generation pointer is missing")
        assert snapshot_tree(nr_gens) == before_nr_dirty
        assert g1_nr_dir.is_dir()
        run(ctl, "--json", "genre-alias", "list", env=selected_env(nr_app.profile, g1_nr),
            status=1, contains="unfinished restore stage")
    nr_stage.unlink(missing_ok=True)
    nr_pointer.write_bytes(valid_nr_pointer)
    nr_pointer.chmod(0o600)
    nr_receipt_path.write_bytes(valid_nr_receipt)
    nr_receipt_path.chmod(0o600)
    assert json.loads(run(*nr_cmd, env=nr_env)) == dict(nr_act, replayed=True)
    assert not nr_owner.exists()
    assert {"alias": "survive-no-receipt", "canonical": "must-survive"} in alias_list(nr_app.profile, "selected")

    # 16. Interrupting activation at receipt publication and stage promotion boundaries allows
    # preview and exact retry to recover and reclaim cleanly, keeping pre-promotion stages inside
    # the private .muzaiten-stage-<gen> namespace.
    for phase_label in ("before-receipt-publish", "after-receipt-publish", "after-stage-promote"):
        rp_folder = root / f"nl-{phase_label}-unused"
        rp_folder.mkdir(mode=0o700)
        rp_app = Installation(root / f"nl-{phase_label}", rp_folder)
        rp_env = selected_env(rp_app.profile, "selected")
        rp_gens = rp_app.profile / "data/generations"
        rp_existing = {p.name for p in rp_gens.iterdir() if p.is_dir()}
        rp_op = f"op-{phase_label}"
        run(caller, "activate-phase", "interrupt", phase_label,
            folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            rp_app.profile, rp_app.generation, rp_op, "link",
            env=rp_env, status=-signal.SIGKILL)
        rp_new = [p.name for p in rp_gens.iterdir() if p.is_dir() and p.name not in rp_existing]
        assert len(rp_new) == 1
        rp_owner_map = decode_cbor_map((rp_gens / ".muzaiten-restore.owner").read_bytes())
        g1_rp = rp_owner_map["stage"]
        if phase_label == "after-stage-promote":
            assert rp_new[0] == g1_rp
            assert not (rp_gens / f".muzaiten-stage-{g1_rp}").exists()
            g1_rp_dir = rp_gens / g1_rp
        else:
            assert rp_new[0] == f".muzaiten-stage-{g1_rp}"
            assert not (rp_gens / g1_rp).exists()
            g1_rp_dir = rp_gens / f".muzaiten-stage-{g1_rp}"
        assert not (rp_gens / "selected.cbor").exists()
        assert (rp_gens / ".selected.cbor.tmp").is_file()
        assert (rp_gens / ".muzaiten-restore.owner").is_file()
        if phase_label == "before-receipt-publish":
            tmp_receipt = g1_rp_dir / ".activation-receipt.cbor.tmp"
            assert tmp_receipt.is_file() and tmp_receipt.stat().st_size == 0
            assert not (g1_rp_dir / "activation-receipt.cbor").exists()
        else:
            assert (g1_rp_dir / "activation-receipt.cbor").is_file()
            assert (g1_rp_dir / "activation-receipt.cbor").stat().st_size > 0
            assert not (g1_rp_dir / ".activation-receipt.cbor.tmp").exists()
        rp_preview = json.loads(run(
            ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            rp_app.profile, "--prior-generation", rp_app.generation, env=rp_env,
        ))
        assert rp_preview["prior_generation"] == rp_app.generation
        rp_retry = json.loads(run(
            ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            rp_app.profile, rp_app.generation, rp_op, "--own-library", "--link-listeners",
            env=rp_env,
        ))
        assert not rp_retry["replayed"] and rp_retry["installed"]["installation"] != g1_rp
        assert not g1_rp_dir.exists()
        assert not (rp_gens / g1_rp).exists()
        assert not (rp_gens / f".muzaiten-stage-{g1_rp}").exists()
        assert not (rp_gens / ".muzaiten-restore.owner").exists()
        assert not (rp_gens / ".selected.cbor.tmp").exists()
        assert (rp_gens / "selected.cbor").is_file()
        check_storage(rp_app.profile, "selected", status=0)

    # 17. Editing only operation in checkpoint-restore.cbor (or removing checkpoint-restore.cbor)
    # after a chained successor exists must refuse storage checks, selected writes, preview,
    # replay, and reuse of the original restore operation while preserving .selected.cbor.tmp.
    prof_op = root / "nl-root-op-binding"
    fr_op = restore_pair(app_b, sum_b, prof_op, "root-op-a")
    g0_op = fr_op["installed"]["installation"]
    op_succ_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                   prof_op, g0_op, "op-succ-1", "--own-library", "--link-listeners"]
    op_succ = json.loads(run(*op_succ_cmd, env=selected_env(prof_op, "selected")))
    g1_op = op_succ["installed"]["installation"]
    op_gens = prof_op / "data/generations"
    op_root_receipt = prof_op / "checkpoint-restore.cbor"
    orig_op_receipt = op_root_receipt.read_bytes()
    op_stage = op_gens / ".selected.cbor.tmp"
    op_stage.write_bytes((op_gens / "selected.cbor").read_bytes())
    op_stage.chmod(0o600)

    for label in ("edited-op", "deleted-receipt"):
        if label == "edited-op":
            op_root_receipt.write_bytes(replace_cbor_text_field(
                orig_op_receipt, "operation", "root-op-a", "root-op-b"))
            op_root_receipt.chmod(0o600)
        else:
            op_root_receipt.unlink()
        before_op = snapshot_tree(op_gens)
        check_storage(prof_op, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-{label}", "should-fail",
            env=selected_env(prof_op, "selected"), status=1)
        assert all(row["alias"] != f"blocked-{label}" for row in alias_list(prof_op, g1_op))
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_op, env=selected_env(prof_op, "selected"), status=1)
        run(*op_succ_cmd, env=selected_env(prof_op, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_op, g1_op, "root-op-a", "--own-library", "--link-listeners",
            env=selected_env(prof_op, "selected"), status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            prof_op, g1_op, f"op-fresh-{label}", "--own-library", "--link-listeners",
            env=selected_env(prof_op, "selected"), status=1)
        assert snapshot_tree(op_gens) == before_op
        assert op_stage.is_file()

    op_root_receipt.write_bytes(orig_op_receipt)
    op_root_receipt.chmod(0o600)
    check_storage(prof_op, "selected", status=0)
    run(ctl, "genre-alias", "set", "restored-op-ok", "canonical-op-ok", env=selected_env(prof_op, "selected"))
    assert {"alias": "restored-op-ok", "canonical": "canonical-op-ok"} in alias_list(prof_op, "selected")
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        prof_op, g1_op, "root-op-a", "--own-library", "--link-listeners",
        env=selected_env(prof_op, "selected"), status=1, contains="initial restore")
    assert op_stage.is_file()
    assert json.loads(run(*op_succ_cmd, env=selected_env(prof_op, "selected"))) == dict(op_succ, replayed=True)
    assert not op_stage.exists()

    # 18. An external checkpoint mount parent with chmod 000 must not break explicit --listener
    # replay or mask missing-selector diagnosis on preview or activate.
    mount_parent = root / "nl-mount-parent"
    mount_parent.mkdir(mode=0o700)
    mount_src = mount_parent / "checkpoints"
    shutil.copytree(folder_a, mount_src, symlinks=True)
    mp_folder = root / "nl-mp-unused"
    mp_folder.mkdir(mode=0o700)
    mp_app = Installation(root / "nl-mount-denied", mp_folder)
    mp_env = selected_env(mp_app.profile, "selected")
    mp_cmd = [ctl, "checkpoint", "activate", mount_src, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              mp_app.profile, mp_app.generation, "op-mount-explicit", "--own-library", "--link-listeners",
              "--listener", sum_a["local_listener"]]
    mp_act = json.loads(run(*mp_cmd, env=mp_env))
    assert not mp_act["replayed"]
    assert json.loads(run(*mp_cmd, env=mp_env)) == dict(mp_act, replayed=True)

    mp_gens = mp_app.profile / "data/generations"
    mp_pointer = mp_gens / "selected.cbor"
    saved_mp_pointer = mp_pointer.read_bytes()
    mp_stage = mp_gens / ".selected.cbor.tmp"
    os.chmod(mount_parent, 0o000)
    try:
        assert json.loads(run(*mp_cmd, env=mp_env)) == dict(mp_act, replayed=True)
        run(*mp_cmd[:-2], env=mp_env, status=1)
        run(*mp_cmd[:-1], PORTABLE_LISTENER, env=mp_env, status=1)

        mp_stage.write_bytes(saved_mp_pointer)
        mp_stage.chmod(0o600)
        mp_pointer.unlink()
        before_mp_missing = snapshot_tree(mp_gens)
        run(ctl, "checkpoint", "preview", mount_src, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            mp_app.profile, "--prior-generation", mp_app.generation, env=mp_env,
            status=1, contains="Selected store generation pointer is missing")
        run(ctl, "checkpoint", "preview", mount_src, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            mp_app.profile, env=mp_env,
            status=1, contains="Selected store generation pointer is missing")
        run(*mp_cmd, env=mp_env, status=1, contains="Selected store generation pointer is missing")
        assert snapshot_tree(mp_gens) == before_mp_missing
        assert mp_stage.is_file()

        mp_pointer.write_bytes(saved_mp_pointer)
        mp_pointer.chmod(0o600)
        assert json.loads(run(*mp_cmd, env=mp_env)) == dict(mp_act, replayed=True)
        assert not mp_stage.exists()
    finally:
        os.chmod(mount_parent, 0o700)

    # 19. Unpublished-stage refusal, private creation namespace, and atomic quarantine recovery
    # across pre-cut and reclaim crash states.
    # 19a. Interruption before stagedCut is recorded leaves the new generation inside the private
    # .muzaiten-stage-<gen> directory (absent from the public GenerationId namespace), so neither
    # StoreGeneration::select nor direct DomainCoordinator writers nor pre-guard binaries can open
    # or mutate <gen>, while exact retry reclaims the private stage cleanly.
    pc_prof = root / "nl-pre-cut-crash"
    g0_pc = restore_pair(app_b, sum_b, pc_prof, "op-pc-root")["installed"]["installation"]
    pc_env = selected_env(pc_prof, "selected")
    pc_gens = pc_prof / "data/generations"
    pc_existing = {p.name for p in pc_gens.iterdir() if p.is_dir()}
    run(caller, "activate-phase", "interrupt", "before-staged-cut-record",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pc_prof, g0_pc, "op-pc-act", "link",
        env=pc_env, status=-signal.SIGKILL)
    pc_new = [p.name for p in pc_gens.iterdir() if p.is_dir() and p.name not in pc_existing]
    pc_owner_map = decode_cbor_map((pc_gens / ".muzaiten-restore.owner").read_bytes())
    g1_pc = pc_owner_map["stage"]
    assert pc_new == [f".muzaiten-stage-{g1_pc}"]
    assert not (pc_gens / g1_pc).exists()
    assert "core_frontier" not in pc_owner_map
    assert (pc_gens / ".selected.cbor.tmp").is_file()
    check_storage(pc_prof, g1_pc, status=2)
    run(ctl, "genre-alias", "set", "blocked-pre-cut", "must-fail",
        env=selected_env(pc_prof, g1_pc), status=1, contains="unfinished restore stage")
    run(ctl, "--json", "genre-alias", "list",
        env=selected_env(pc_prof, g1_pc), status=1, contains="unfinished restore stage")
    run(caller, pc_prof, g1_pc, "append", status=1, contains="unfinished restore stage")
    # Also verify a direct DomainCoordinator open cannot find <newGen> even if a pre-guard
    # caller ignored .muzaiten-restore.owner: <newGen> does not exist in generations/.
    pc_owner_bytes = (pc_gens / ".muzaiten-restore.owner").read_bytes()
    (pc_gens / ".muzaiten-restore.owner").unlink()
    try:
        run(caller, pc_prof, g1_pc, "append", status=1, contains="Cannot find")
    finally:
        (pc_gens / ".muzaiten-restore.owner").write_bytes(pc_owner_bytes)
        (pc_gens / ".muzaiten-restore.owner").chmod(0o600)
    check_storage(pc_prof, "selected", status=0)
    pc_retry = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pc_prof, g0_pc, "op-pc-act", "--own-library", "--link-listeners", env=pc_env,
    ))
    assert not pc_retry["replayed"] and pc_retry["installed"]["installation"] != g1_pc
    assert not (pc_gens / g1_pc).exists() and not (pc_gens / f".muzaiten-stage-{g1_pc}").exists()
    assert not (pc_gens / f".muzaiten-reclaim-{g1_pc}").exists()
    assert not (pc_gens / ".muzaiten-restore.owner").exists() and not (pc_gens / ".selected.cbor.tmp").exists()
    check_storage(pc_prof, "selected", status=0)

    # A populated generation already sitting in the public GenerationId namespace without a
    # durable stagedCut in .muzaiten-restore.owner must NEVER be deleted on retry.
    pc_pub_prof = root / "nl-pre-cut-public-refuse"
    g0_pcp = restore_pair(app_b, sum_b, pc_pub_prof, "op-pcp-root")["installed"]["installation"]
    pcp_env = selected_env(pc_pub_prof, "selected")
    pcp_gens = pc_pub_prof / "data/generations"
    run(caller, "activate-phase", "interrupt", "before-staged-cut-record",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pc_pub_prof, g0_pcp, "op-pcp-act", "link",
        env=pcp_env, status=-signal.SIGKILL)
    pcp_owner_map = decode_cbor_map((pcp_gens / ".muzaiten-restore.owner").read_bytes())
    g1_pcp = pcp_owner_map["stage"]
    (pcp_gens / f".muzaiten-stage-{g1_pcp}").rename(pcp_gens / g1_pcp)
    before_pcp = snapshot_tree(pcp_gens)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pc_pub_prof, g0_pcp, "op-pcp-act", "--own-library", "--link-listeners",
        env=pcp_env, status=1, contains="durable staged cut")
    assert snapshot_tree(pcp_gens) == before_pcp
    assert (pcp_gens / g1_pcp).is_dir()

    # 19b. Interruption during reclaim right after atomic namespace quarantine (both before and
    # after marking reclaiming=true in .muzaiten-restore.owner) leaves the stage outside the
    # generation namespace and recovers cleanly on preview and exact retry (both unselected and chained).
    for reclaim_phase in ("after-reclaim-quarantine", "after-reclaim-owner-marked"):
        for unselected_first in (True, False):
            tag = f"{reclaim_phase}-{'first' if unselected_first else 'chained'}"
            if unselected_first:
                rq_unused = root / f"nl-rq-{tag}-unused"
                rq_unused.mkdir(mode=0o700)
                rq_app = Installation(root / f"nl-rq-{tag}", rq_unused)
                rq_prof = rq_app.profile
                rq_prior = rq_app.generation
            else:
                rq_prof = root / f"nl-rq-{tag}"
                rq_prior = restore_pair(app_b, sum_b, rq_prof, f"op-rq-root-{tag}")["installed"]["installation"]
            rq_env = selected_env(rq_prof, "selected")
            rq_gens = rq_prof / "data/generations"
            rq_existing = {p.name for p in rq_gens.iterdir() if p.is_dir()}
            rq_op = f"op-rq-{tag}"
            run(caller, "activate-phase", "interrupt", "after-stage-promote",
                folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                rq_prof, rq_prior, rq_op, "link",
                env=rq_env, status=-signal.SIGKILL)
            rq_new = [p.name for p in rq_gens.iterdir() if p.is_dir() and p.name not in rq_existing]
            assert len(rq_new) == 1
            g1_rq = rq_new[0]

            run(caller, "activate-phase", "interrupt", reclaim_phase,
                folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                rq_prof, rq_prior, rq_op, "link",
                env=rq_env, status=-signal.SIGKILL)
            assert not (rq_gens / g1_rq).exists()
            assert (rq_gens / f".muzaiten-reclaim-{g1_rq}").is_dir()
            rq_owner_map = decode_cbor_map((rq_gens / ".muzaiten-restore.owner").read_bytes())
            assert rq_owner_map["stage"] == g1_rq and "core_frontier" in rq_owner_map
            if reclaim_phase == "after-reclaim-owner-marked":
                assert rq_owner_map.get("reclaiming") is True
            else:
                assert "reclaiming" not in rq_owner_map
            run(ctl, "genre-alias", "set", "blocked-quarantined", "must-fail",
                env=selected_env(rq_prof, g1_rq), status=1, contains="unfinished restore stage")

            rq_preview_cmd = [ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"],
                              tip_a["sha256"], rq_prof]
            if unselected_first:
                rq_preview_cmd += ["--prior-generation", rq_prior]
            rq_prev = json.loads(run(*rq_preview_cmd, env=rq_env))
            assert rq_prev["prior_generation"] == rq_prior

            rq_done = json.loads(run(
                ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                rq_prof, rq_prior, rq_op, "--own-library", "--link-listeners", env=rq_env,
            ))
            assert not rq_done["replayed"] and rq_done["installed"]["installation"] != g1_rq
            assert not (rq_gens / g1_rq).exists()
            assert not (rq_gens / f".muzaiten-reclaim-{g1_rq}").exists()
            assert not (rq_gens / ".muzaiten-restore.owner").exists()
            assert not (rq_gens / ".selected.cbor.tmp").exists()
            check_storage(rq_prof, "selected", status=0)

    # 20. Unbroken exclusive GenerationLease and private staging namespace through verification.
    bv_prof = root / "nl-before-verify-lease"
    g0_bv = restore_pair(app_b, sum_b, bv_prof, "op-bv-root")["installed"]["installation"]
    bv_env = selected_env(bv_prof, "selected")
    bv_gens = bv_prof / "data/generations"
    bv_existing = {p.name for p in bv_gens.iterdir() if p.is_dir()}
    with subprocess.Popen(
        [caller, "activate-phase", "pause", "before-verify-new-stage",
         folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
         bv_prof, g0_bv, "op-bv-act", "link"],
        env=bv_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as paused_verify:
        try:
            assert select.select([paused_verify.stdout], [], [], 15)[0]
            assert paused_verify.stdout.readline() == b"paused\n"
            bv_new = [p.name for p in bv_gens.iterdir() if p.is_dir() and p.name not in bv_existing]
            bv_owner_map = decode_cbor_map((bv_gens / ".muzaiten-restore.owner").read_bytes())
            g1_bv = bv_owner_map["stage"]
            assert bv_new == [f".muzaiten-stage-{g1_bv}"]
            assert not (bv_gens / g1_bv).exists()
            assert_lock_held(bv_gens / f"{g1_bv}.lock")
            run(ctl, "genre-alias", "set", "blocked-before-verify", "must-fail",
                env=selected_env(bv_prof, g1_bv), status=1, contains="unfinished restore stage")
            run(caller, bv_prof, g1_bv, "edit-restored-rating",
                status=1, contains="unfinished restore stage")
            paused_verify.stdin.write(b"\n")
            paused_verify.stdin.flush()
            out, err = paused_verify.communicate(timeout=35)
            assert paused_verify.returncode == 0, (out, err)
            bv_done = json.loads(out.decode())
            assert bv_done["installed"]["installation"] == g1_bv and not bv_done["replayed"]
        finally:
            if paused_verify.poll() is None:
                paused_verify.kill()
                paused_verify.communicate(timeout=15)
    check_storage(bv_prof, "selected", status=0)

    # 21. Cancellation after stage promotion retains the original exclusive lease continuously
    # into staging teardown so no external or direct writer can commit before directory removal.
    cc_prof = root / "nl-cancel-cleanup-lease"
    g0_cc = restore_pair(app_b, sum_b, cc_prof, "op-cc-root")["installed"]["installation"]
    cc_env = selected_env(cc_prof, "selected")
    cc_gens = cc_prof / "data/generations"
    cc_existing = {p.name for p in cc_gens.iterdir() if p.is_dir()}
    with subprocess.Popen(
        [caller, "activate-phase", "cancel-pause-cleanup", "after-stage-promote",
         folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
         cc_prof, g0_cc, "op-cc-act", "link"],
        env=cc_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as paused_cancel:
        try:
            assert select.select([paused_cancel.stdout], [], [], 15)[0]
            assert paused_cancel.stdout.readline() == b"paused\n"
            cc_new = [p.name for p in cc_gens.iterdir() if p.is_dir() and p.name not in cc_existing]
            assert len(cc_new) == 1
            g1_cc = cc_new[0]
            assert not g1_cc.startswith(".")
            assert (cc_gens / g1_cc / "activation-receipt.cbor").is_file()
            assert (cc_gens / ".muzaiten-restore.owner").is_file()
            assert_lock_held(cc_gens / f"{g1_cc}.lock")
            run(ctl, "genre-alias", "set", "blocked-cancel-cleanup", "must-fail",
                env=selected_env(cc_prof, g1_cc), status=1, contains="unfinished restore stage")
            run(caller, cc_prof, g1_cc, "edit-restored-rating",
                status=1, contains="unfinished restore stage")
            paused_cancel.stdin.write(b"\n")
            paused_cancel.stdin.flush()
            out, err = paused_cancel.communicate(timeout=35)
            assert paused_cancel.returncode == 130, (paused_cancel.returncode, out, err)
        finally:
            if paused_cancel.poll() is None:
                paused_cancel.kill()
                paused_cancel.communicate(timeout=15)
    assert not (cc_gens / g1_cc).exists()
    assert not (cc_gens / f".muzaiten-stage-{g1_cc}").exists()
    assert not (cc_gens / f".muzaiten-reclaim-{g1_cc}").exists()
    assert not (cc_gens / ".muzaiten-restore.owner").exists()
    assert not (cc_gens / ".selected.cbor.tmp").exists()
    assert (cc_gens / "selected.cbor").read_bytes() == encode_selected_cbor(g0_cc, "op-cc-root")
    check_storage(cc_prof, "selected", status=0)

    # 22. Version-1 activation receipts (without prior_operation) remain readable, writable,
    # replayable, and upgradable to version-2 successors, while version-2 receipts strictly
    # require canonical prior_operation matching their predecessor and root receipt.
    v1_prof = root / "nl-version1-compat"
    fr_v1 = restore_pair(app_b, sum_b, v1_prof, "op-v1-root")
    g0_v1 = fr_v1["installed"]["installation"]
    v1_env = selected_env(v1_prof, "selected")
    v1_act_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                  v1_prof, g0_v1, "op-v1-succ", "--own-library", "--link-listeners"]
    v1_act = json.loads(run(*v1_act_cmd, env=v1_env))
    g1_v1 = v1_act["installed"]["installation"]
    v1_gens = v1_prof / "data/generations"
    v1_receipt_path = v1_gens / g1_v1 / "activation-receipt.cbor"
    v2_receipt_bytes = v1_receipt_path.read_bytes()
    v2_map = decode_cbor_map(v2_receipt_bytes)
    assert v2_map["version"] == 2 and v2_map["prior_operation"] == "op-v1-root"

    # Reject a version-2 receipt with prior_operation stripped or altered.
    v2_no_prior = dict(v2_map)
    del v2_no_prior["prior_operation"]
    v2_wrong_prior = dict(v2_map, prior_operation="op-v1-wrong")
    for label, bad_map in (("v2-missing-prior-op", v2_no_prior), ("v2-wrong-prior-op", v2_wrong_prior)):
        v1_receipt_path.write_bytes(encode_cbor_value(bad_map))
        v1_receipt_path.chmod(0o600)
        check_storage(v1_prof, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-{label}", "should-fail", env=v1_env, status=1)
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            v1_prof, env=v1_env, status=1)
        run(*v1_act_cmd, env=v1_env, status=1)

    # Reject a version-1 receipt that illegally carries prior_operation.
    v1_with_prior = dict(v2_map, version=1)
    v1_receipt_path.write_bytes(encode_cbor_value(v1_with_prior))
    v1_receipt_path.chmod(0o600)
    check_storage(v1_prof, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-v1-with-prior", "should-fail", env=v1_env, status=1)

    # Install a genuine version-1 canonical receipt (no prior_operation): startup checks,
    # selected writes, exact replay, root-op reuse refusal, and chained v2 activation all work.
    v1_genuine_map = dict(v2_no_prior, version=1)
    v1_receipt_path.write_bytes(encode_cbor_value(v1_genuine_map))
    v1_receipt_path.chmod(0o600)
    check_storage(v1_prof, "selected", status=0)
    run(ctl, "genre-alias", "set", "v1-upgrade-alias", "v1-canonical", env=v1_env)
    assert {"alias": "v1-upgrade-alias", "canonical": "v1-canonical"} in alias_list(v1_prof, "selected")
    assert json.loads(run(*v1_act_cmd, env=v1_env)) == dict(v1_act, replayed=True)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        v1_prof, g1_v1, "op-v1-root", "--own-library", "--link-listeners",
        env=v1_env, status=1, contains="initial restore")

    v2_chained = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        v1_prof, g1_v1, "op-v2-after-v1", "--own-library", "--link-listeners", env=v1_env,
    ))
    g2_v1 = v2_chained["installed"]["installation"]
    assert not v2_chained["replayed"] and g2_v1 != g1_v1
    g2_map = decode_cbor_map((v1_gens / g2_v1 / "activation-receipt.cbor").read_bytes())
    assert g2_map["version"] == 2 and g2_map["prior_operation"] == "op-v1-succ"
    check_storage(v1_prof, "selected", status=0)
    run(ctl, "genre-alias", "set", "v2-after-v1-alias", "v2-canonical", env=v1_env)
    assert {"alias": "v2-after-v1-alias", "canonical": "v2-canonical"} in alias_list(v1_prof, "selected")

    # 23. Removing only checkpoint-restore.cbor from a fresh-restore root before any successor
    # must refuse storage checks, selected writes, preview, and first successor activation without
    # switching selected.cbor or reclaiming .selected.cbor.tmp.
    mr_prof = root / "nl-missing-root-receipt"
    fr_mr = restore_pair(app_b, sum_b, mr_prof, "op-mr-root")
    g0_mr = fr_mr["installed"]["installation"]
    mr_env = selected_env(mr_prof, "selected")
    mr_gens = mr_prof / "data/generations"
    mr_receipt = mr_prof / "checkpoint-restore.cbor"
    orig_mr_receipt = mr_receipt.read_bytes()
    mr_stage = mr_gens / ".selected.cbor.tmp"
    mr_stage.write_bytes((mr_gens / "selected.cbor").read_bytes())
    mr_stage.chmod(0o600)

    mr_receipt.unlink()
    before_mr = snapshot_tree(mr_gens)
    check_storage(mr_prof, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-missing-root", "should-fail", env=mr_env, status=1)
    assert all(row["alias"] != "blocked-missing-root" for row in alias_list(mr_prof, g0_mr))
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        mr_prof, env=mr_env, status=1)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        mr_prof, g0_mr, "op-mr-first-succ", "--own-library", "--link-listeners",
        env=mr_env, status=1)
    assert snapshot_tree(mr_gens) == before_mr
    assert mr_stage.is_file()
    assert (mr_gens / "selected.cbor").read_bytes() == encode_selected_cbor(g0_mr, "op-mr-root")

    # Restoring checkpoint-restore.cbor restores checks, selected writes, and first successor activation.
    mr_receipt.write_bytes(orig_mr_receipt)
    mr_receipt.chmod(0o600)
    check_storage(mr_prof, "selected", status=0)
    mr_succ = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        mr_prof, g0_mr, "op-mr-first-succ", "--own-library", "--link-listeners", env=mr_env,
    ))
    assert not mr_succ["replayed"] and mr_succ["installed"]["installation"] != g0_mr
    assert not mr_stage.exists()
    check_storage(mr_prof, "selected", status=0)
    # Also confirm the earlier genuine unselected-root installation wrote a version-2 receipt without prior_operation.
    pre_v2_map = decode_cbor_map((pre_gens / g1_pre / "activation-receipt.cbor").read_bytes())
    assert pre_v2_map["version"] == 2 and "prior_operation" not in pre_v2_map

    def make_uuidv7_typeid(prefix, seq):
        alphabet = "0123456789abcdefghjkmnpqrstvwxyz"
        raw = bytearray(16)
        raw[0:6] = (1_700_000_000_000 + seq).to_bytes(6, "big")
        raw[6] = 0x70 | ((seq >> 8) & 0x0F)
        raw[7] = seq & 0xFF
        raw[8] = 0x80 | ((seq >> 16) & 0x3F)
        raw[9:16] = seq.to_bytes(7, "big")
        pending = 0
        bits = 2
        chars = []
        for byte in raw:
            pending = (pending << 8) | byte
            bits += 8
            while bits >= 5:
                bits -= 5
                chars.append(alphabet[(pending >> bits) & 31])
        return f"{prefix}_{''.join(chars)}"

    # 24. Modifying installed origins or local_listener in a v2 activation-receipt.cbor
    # (on either the selected head or an existing ancestor) must refuse storage checks,
    # selected writes, preview, exact replay, and fresh successor activation.
    id_prof = root / "nl-installed-identity"
    g0_id = restore_pair(app_b, sum_b, id_prof, "op-id-root")["installed"]["installation"]
    id_env = selected_env(id_prof, "selected")
    id_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              id_prof, g0_id, "op-id-succ1", "--own-library", "--link-listeners"]
    id_act = json.loads(run(*id_cmd, env=id_env))
    g1_id = id_act["installed"]["installation"]
    id_gens = id_prof / "data/generations"
    id_receipt_path = id_gens / g1_id / "activation-receipt.cbor"
    orig_id_receipt = id_receipt_path.read_bytes()
    id_map = decode_cbor_map(orig_id_receipt)
    distinct_origin_a = make_uuidv7_typeid("origin", 9001)
    distinct_origin_b = make_uuidv7_typeid("origin", 9002)

    for label, mutated in (
        ("installed-core-eq-source", dict(id_map, installed=[id_map["installed"][0], id_map["source"][1], id_map["installed"][2]])),
        ("installed-core-foreign", dict(id_map, installed=[id_map["installed"][0], distinct_origin_a, id_map["installed"][2]])),
        ("installed-history-foreign", dict(id_map, installed=[id_map["installed"][0], id_map["installed"][1], distinct_origin_b])),
        ("local-listener-foreign", dict(id_map, local_listener=PORTABLE_LISTENER)),
    ):
        id_receipt_path.write_bytes(encode_cbor_value(mutated))
        id_receipt_path.chmod(0o600)
        before_id = snapshot_tree(id_gens)
        check_storage(id_prof, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-{label}", "should-fail", env=id_env, status=1)
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            id_prof, env=id_env, status=1)
        run(*id_cmd, env=id_env, status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            id_prof, g1_id, f"op-id-fresh-{label}", "--own-library", "--link-listeners",
            env=id_env, status=1)
        assert snapshot_tree(id_gens) == before_id

    id_receipt_path.write_bytes(orig_id_receipt)
    id_receipt_path.chmod(0o600)
    check_storage(id_prof, "selected", status=0)
    assert json.loads(run(*id_cmd, env=id_env)) == dict(id_act, replayed=True)
    # Write on g1 so it carries a real native accepted-write witness before chaining g2.
    run(ctl, "genre-alias", "set", "g1-witness-alias", "g1-witness-canonical", env=id_env)

    # Also chain g0 -> g1 -> g2 and verify tampering installed[1] on ancestor g1 refuses cleanly.
    id_cmd2 = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
               id_prof, g1_id, "op-id-succ2", "--own-library", "--link-listeners"]
    id_act2 = json.loads(run(*id_cmd2, env=id_env))
    g2_id = id_act2["installed"]["installation"]
    id_receipt_path.write_bytes(encode_cbor_value(
        dict(id_map, installed=[id_map["installed"][0], distinct_origin_a, id_map["installed"][2]])))
    id_receipt_path.chmod(0o600)
    before_id_anc = snapshot_tree(id_gens)
    check_storage(id_prof, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-anc-id", "should-fail", env=id_env, status=1)
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        id_prof, env=id_env, status=1)
    run(*id_cmd2, env=id_env, status=1)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        id_prof, g2_id, "op-id-succ3", "--own-library", "--link-listeners", env=id_env, status=1)
    assert snapshot_tree(id_gens) == before_id_anc
    id_receipt_path.write_bytes(orig_id_receipt)
    id_receipt_path.chmod(0o600)
    check_storage(id_prof, "selected", status=0)

    # 24b. An incomplete ancestor store pair (only one of core.sqlite / history.sqlite present)
    # or an invalid ancestor store file mode (group-writable core.sqlite) must NOT suppress
    # ancestor identity verification or allow storage checks, writes, preview, replay, or activation.
    g1_id_dir = id_gens / g1_id
    g1_core = g1_id_dir / "core.sqlite"
    g1_history = g1_id_dir / "history.sqlite"
    g1_core_orig_mode = g1_core.stat().st_mode & 0o777
    tampered_g1_receipt = encode_cbor_value(
        dict(id_map, installed=[id_map["installed"][0], distinct_origin_a, id_map["installed"][2]]))
    aside_history = root / "g1-id-history-aside.sqlite"
    aside_core = root / "g1-id-core-aside.sqlite"

    for receipt_label, receipt_bytes in (("contradictory", tampered_g1_receipt), ("valid", orig_id_receipt)):
        id_receipt_path.write_bytes(receipt_bytes)
        id_receipt_path.chmod(0o600)

        # (a) Partial pair: move only history.sqlite aside, then only core.sqlite aside.
        for missing_label, src_db, aside_db in (
            ("missing-history", g1_history, aside_history),
            ("missing-core", g1_core, aside_core),
        ):
            src_db.rename(aside_db)
            try:
                before_partial = snapshot_tree(id_gens)
                check_storage(id_prof, "selected", status=2)
                run(ctl, "genre-alias", "set", f"blocked-{receipt_label}-{missing_label}", "should-fail",
                    env=id_env, status=1)
                run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                    id_prof, env=id_env, status=1)
                run(*id_cmd2, env=id_env, status=1)
                run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                    id_prof, g2_id, f"op-id-partial-{receipt_label}-{missing_label}", "--own-library", "--link-listeners",
                    env=id_env, status=1)
                assert snapshot_tree(id_gens) == before_partial
            finally:
                aside_db.rename(src_db)

        # (b) Both files present, but ancestor core.sqlite is group-writable (0o660).
        g1_core.chmod(0o660)
        try:
            before_mode = snapshot_tree(id_gens)
            check_storage(id_prof, "selected", status=2)
            run(ctl, "genre-alias", "set", f"blocked-{receipt_label}-gw", "should-fail", env=id_env, status=1)
            run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                id_prof, env=id_env, status=1)
            run(*id_cmd2, env=id_env, status=1)
            run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                id_prof, g2_id, f"op-id-gw-{receipt_label}", "--own-library", "--link-listeners",
                env=id_env, status=1)
            assert snapshot_tree(id_gens) == before_mode
        finally:
            g1_core.chmod(g1_core_orig_mode)

    id_receipt_path.write_bytes(orig_id_receipt)
    id_receipt_path.chmod(0o600)
    check_storage(id_prof, "selected", status=0)
    assert json.loads(run(*id_cmd2, env=id_env)) == dict(id_act2, replayed=True)

    # 24c. An ancestor with any surviving store sidecar (including .accepted, .accepted.*,
    # or SQLite master journals) without both databases must NOT be treated as receipt-only.
    assert (g1_id_dir / "core.sqlite.accepted").is_file()
    g1_aside_dir = root / "g1-id-store-aside"
    g1_aside_dir.mkdir(mode=0o700)
    moved_g1_files = []
    for entry in sorted(g1_id_dir.iterdir()):
        if entry.name == "activation-receipt.cbor":
            continue
        dest = g1_aside_dir / entry.name
        entry.rename(dest)
        moved_g1_files.append((entry.name, dest))
    try:
        assert [p.name for p in g1_id_dir.iterdir()] == ["activation-receipt.cbor"]
        # Positive control: a genuinely receipt-only ancestor still passes storage checks.
        check_storage(id_prof, "selected", status=0)

        for receipt_label, receipt_bytes in (("contradictory", tampered_g1_receipt), ("valid", orig_id_receipt)):
            id_receipt_path.write_bytes(receipt_bytes)
            id_receipt_path.chmod(0o600)
            sidecar_cases = (
                ("core-accepted", "core.sqlite.accepted", (g1_aside_dir / "core.sqlite.accepted").read_bytes()),
                ("history-accepted", "history.sqlite.accepted", b"origin_01m00000000000000000000001\n1\ntoken\n"),
                ("core-accepted-stage", "core.sqlite.accepted.stage", b"staged-witness\n"),
                ("history-master-journal", "history.sqlite-mj123456", b"master-journal"),
            )
            for sc_label, sc_name, sc_bytes in sidecar_cases:
                sc_path = g1_id_dir / sc_name
                sc_path.write_bytes(sc_bytes)
                sc_path.chmod(0o600)
                try:
                    before_sc = snapshot_tree(id_gens)
                    check_storage(id_prof, "selected", status=2)
                    run(ctl, "genre-alias", "set", f"blocked-sc-{receipt_label}-{sc_label}", "should-fail",
                        env=id_env, status=1)
                    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                        id_prof, env=id_env, status=1)
                    run(*id_cmd2, env=id_env, status=1)
                    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                        id_prof, g2_id, f"op-id-sc-{receipt_label}-{sc_label}", "--own-library", "--link-listeners",
                        env=id_env, status=1)
                    assert snapshot_tree(id_gens) == before_sc
                finally:
                    sc_path.unlink()
    finally:
        for name, aside in moved_g1_files:
            aside.rename(g1_id_dir / name)
        id_receipt_path.write_bytes(orig_id_receipt)
        id_receipt_path.chmod(0o600)

    # A group-writable accepted-write witness on an ancestor must also be refused.
    g1_core_acc = g1_id_dir / "core.sqlite.accepted"
    g1_acc_mode = g1_core_acc.stat().st_mode & 0o777
    g1_core_acc.chmod(0o660)
    try:
        check_storage(id_prof, "selected", status=2)
    finally:
        g1_core_acc.chmod(g1_acc_mode)
    check_storage(id_prof, "selected", status=0)
    assert json.loads(run(*id_cmd2, env=id_env)) == dict(id_act2, replayed=True)

    # 25. Non-legacy lineage depth limit (1024 activation hops): hop 1023 -> 1024 publishes cleanly
    # and passes --check-storage, selected writes, and replay; attempting hop 1025 is refused by
    # both preview and activate before staging or switching selected.cbor.
    dp_prof = root / "nl-depth-limit"
    g0_dp = restore_pair(app_b, sum_b, dp_prof, "op-dp-0")["installed"]["installation"]
    dp_env = selected_env(dp_prof, "selected")
    dp_gens = dp_prof / "data/generations"
    dp_act1 = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        dp_prof, g0_dp, "op-dp-1023", "--own-library", "--link-listeners", env=dp_env,
    ))
    g1023_dp = dp_act1["installed"]["installation"]
    dp_tip_receipt_path = dp_gens / g1023_dp / "activation-receipt.cbor"
    dp_template = decode_cbor_map(dp_tip_receipt_path.read_bytes())
    prev_gen = g0_dp
    prev_op = "op-dp-0"
    for hop in range(1, 1023):
        hop_gen = make_uuidv7_typeid("localgen", 20000 + hop)
        hop_op = f"op-dp-{hop}"
        hop_dir = dp_gens / hop_gen
        hop_dir.mkdir(mode=0o700)
        hop_map = dict(
            dp_template,
            operation=hop_op,
            prior_generation=prev_gen,
            prior_operation=prev_op,
            installed=[
                hop_gen,
                make_uuidv7_typeid("origin", 30000 + hop * 2),
                make_uuidv7_typeid("origin", 30000 + hop * 2 + 1),
            ],
        )
        hop_receipt = hop_dir / "activation-receipt.cbor"
        hop_receipt.write_bytes(encode_cbor_value(hop_map))
        hop_receipt.chmod(0o600)
        prev_gen = hop_gen
        prev_op = hop_op
    dp_tip_map = dict(dp_template, prior_generation=prev_gen, prior_operation=prev_op)
    dp_tip_receipt_path.write_bytes(encode_cbor_value(dp_tip_map))
    dp_tip_receipt_path.chmod(0o600)
    dp_pointer = dp_gens / "selected.cbor"
    dp_pointer.write_bytes(encode_selected_cbor(g1023_dp, "op-dp-1023", prev_gen))
    dp_pointer.chmod(0o600)

    # Depth 1023 passes storage checks and preview; publishing hop 1024 succeeds and stays readable.
    check_storage(dp_prof, "selected", status=0)
    dp_prev_1023 = json.loads(run(
        ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        dp_prof, env=dp_env,
    ))
    assert dp_prev_1023["prior_generation"] == g1023_dp
    dp_cmd_1024 = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                   dp_prof, g1023_dp, "op-dp-1024", "--own-library", "--link-listeners"]
    dp_act_1024 = json.loads(run(*dp_cmd_1024, env=dp_env))
    g1024_dp = dp_act_1024["installed"]["installation"]
    assert not dp_act_1024["replayed"] and g1024_dp != g1023_dp
    check_storage(dp_prof, "selected", status=0)
    run(ctl, "genre-alias", "set", "depth-1024-ok", "canonical-1024", env=dp_env)
    assert {"alias": "depth-1024-ok", "canonical": "canonical-1024"} in alias_list(dp_prof, "selected")
    assert json.loads(run(*dp_cmd_1024, env=dp_env)) == dict(dp_act_1024, replayed=True)

    # Attempting hop 1025 is refused by both preview and activate without modifying selected.cbor.
    before_dp_1025 = dp_pointer.read_bytes()
    run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        dp_prof, env=dp_env, status=3, contains="maximum depth")
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        dp_prof, g1024_dp, "op-dp-1025", "--own-library", "--link-listeners",
        env=dp_env, status=3, contains="maximum depth")
    assert dp_pointer.read_bytes() == before_dp_1025
    assert not (dp_gens / ".muzaiten-restore.owner").exists()
    assert not (dp_gens / ".selected.cbor.tmp").exists()
    check_storage(dp_prof, "selected", status=0)

    # 26. Reappearing stale staging records for an earlier published ancestor in the selected
    # lineage must be refused instead of reclaiming the published ancestor directory.
    pa_prof = root / "nl-protected-ancestor-reclaim"
    g0_pa = restore_pair(app_b, sum_b, pa_prof, "op-pa-root")["installed"]["installation"]
    pa_env = selected_env(pa_prof, "selected")
    pa_gens = pa_prof / "data/generations"
    pa_owner = pa_gens / ".muzaiten-restore.owner"
    pa_temp_sel = pa_gens / ".selected.cbor.tmp"
    pa_pointer = pa_gens / "selected.cbor"

    with subprocess.Popen(
        [caller, "activate-phase", "pause", "after-stage-promote",
         folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
         pa_prof, g0_pa, "op-pa-g1", "link"],
        env=pa_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as paused_g1:
        try:
            assert select.select([paused_g1.stdout], [], [], 15)[0]
            assert paused_g1.stdout.readline() == b"paused\n"
            saved_g1_owner = pa_owner.read_bytes()
            saved_g1_temp_sel = pa_temp_sel.read_bytes()
            paused_g1.stdin.write(b"\n")
            paused_g1.stdin.flush()
            out, err = paused_g1.communicate(timeout=35)
            assert paused_g1.returncode == 0, (out, err)
            pa_g1_act = json.loads(out.decode())
            g1_pa = pa_g1_act["installed"]["installation"]
            assert not pa_g1_act["replayed"]
        finally:
            if paused_g1.poll() is None:
                paused_g1.kill()
                paused_g1.communicate(timeout=15)

    assert not pa_owner.exists() and not pa_temp_sel.exists()
    pa_g2_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                 pa_prof, g1_pa, "op-pa-g2", "--own-library", "--link-listeners"]
    pa_g2_act = json.loads(run(*pa_g2_cmd, env=pa_env))
    g2_pa = pa_g2_act["installed"]["installation"]
    assert not pa_g2_act["replayed"] and g2_pa not in (g0_pa, g1_pa)
    check_storage(pa_prof, "selected", status=0)

    # Restore the exact stale staging owner and temporary selector saved for published G1.
    pa_owner.write_bytes(saved_g1_owner)
    pa_owner.chmod(0o600)
    pa_temp_sel.write_bytes(saved_g1_temp_sel)
    pa_temp_sel.chmod(0o600)
    check_storage(pa_prof, "selected", status=0)
    before_pa_g1 = snapshot_tree(pa_gens)

    # Both fresh G3 activation and exact G2 replay must refuse and preserve G1, G2, and selected.cbor.
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pa_prof, g2_pa, "op-pa-g3", "--own-library", "--link-listeners",
        env=pa_env, status=1, contains="published generation in the selected lineage")
    run(*pa_g2_cmd, env=pa_env, status=1, contains="published generation in the selected lineage")
    assert snapshot_tree(pa_gens) == before_pa_g1
    assert (pa_gens / g1_pa / "activation-receipt.cbor").is_file()
    assert (pa_gens / g2_pa / "activation-receipt.cbor").is_file()
    assert pa_pointer.read_bytes() == encode_selected_cbor(g2_pa, "op-pa-g2", g1_pa)
    check_storage(pa_prof, "selected", status=0)

    # Also protect the root generation G0 if a stale owner record points to it.
    g0_pa_stat = os.lstat(pa_gens / g0_pa)
    pa_owner.write_bytes(encode_used_stage_owner_cbor(
        g0_pa, g0_pa_stat.st_dev, g0_pa_stat.st_ino, g1_pa, "op-pa-stale-root"))
    pa_owner.chmod(0o600)
    before_pa_g0 = snapshot_tree(pa_gens)
    run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pa_prof, g2_pa, "op-pa-g3-root", "--own-library", "--link-listeners",
        env=pa_env, status=1, contains="published generation in the selected lineage")
    assert snapshot_tree(pa_gens) == before_pa_g0
    check_storage(pa_prof, "selected", status=0)

    # Removing the stale recovery files restores clean G2 replay and fresh G3 activation.
    pa_owner.unlink()
    pa_temp_sel.unlink()
    assert json.loads(run(*pa_g2_cmd, env=pa_env)) == dict(pa_g2_act, replayed=True)
    with subprocess.Popen(
        [caller, "activate-phase", "pause", "after-stage-promote",
         folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
         pa_prof, g2_pa, "op-pa-g3", "link"],
        env=pa_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as paused_g3:
        try:
            assert select.select([paused_g3.stdout], [], [], 15)[0]
            assert paused_g3.stdout.readline() == b"paused\n"
            saved_g3_owner = pa_owner.read_bytes()
            saved_g3_temp_sel = pa_temp_sel.read_bytes()
            paused_g3.stdin.write(b"\n")
            paused_g3.stdin.flush()
            out, err = paused_g3.communicate(timeout=35)
            assert paused_g3.returncode == 0, (out, err)
            pa_g3_act = json.loads(out.decode())
            g3_pa = pa_g3_act["installed"]["installation"]
            assert not pa_g3_act["replayed"]
        finally:
            if paused_g3.poll() is None:
                paused_g3.kill()
                paused_g3.communicate(timeout=15)
    assert g3_pa not in (g0_pa, g1_pa, g2_pa)
    check_storage(pa_prof, "selected", status=0)

    # 26b. Post-publication replay with a matching published owner must validate
    # .muzaiten-restore.owner.tmp and .selected.cbor.tmp before clearing any recovery evidence.
    pa_owner_tmp = pa_gens / ".muzaiten-restore.owner.tmp"
    pa_g3_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                 pa_prof, g2_pa, "op-pa-g3", "--own-library", "--link-listeners"]
    unrelated_tmp_bytes = b"unrelated-temp-owner-bytes"

    # (a) Non-private (0o644) .muzaiten-restore.owner.tmp alongside authentic matching owner and valid .selected.cbor.tmp.
    pa_owner.write_bytes(saved_g3_owner)
    pa_owner.chmod(0o600)
    pa_temp_sel.write_bytes(saved_g3_temp_sel)
    pa_temp_sel.chmod(0o600)
    pa_owner_tmp.write_bytes(unrelated_tmp_bytes)
    pa_owner_tmp.chmod(0o644)
    before_bad_owner_tmp = snapshot_tree(pa_gens)
    run(*pa_g3_cmd, env=pa_env, status=1, contains="Unexpected file in interrupted restore staging directory")
    assert snapshot_tree(pa_gens) == before_bad_owner_tmp
    assert pa_owner_tmp.read_bytes() == unrelated_tmp_bytes
    assert (pa_owner_tmp.stat().st_mode & 0o777) == 0o644
    assert pa_owner.read_bytes() == saved_g3_owner
    assert pa_temp_sel.read_bytes() == saved_g3_temp_sel

    # (b) Symlink at .muzaiten-restore.owner.tmp alongside authentic matching owner.
    pa_owner_tmp.unlink()
    outside_target = root / "pa-outside-owner-tmp"
    outside_target.write_bytes(b"outside-data")
    pa_owner_tmp.symlink_to(outside_target)
    run(*pa_g3_cmd, env=pa_env, status=1, contains="Unexpected file in interrupted restore staging directory")
    assert pa_owner_tmp.is_symlink() and os.readlink(pa_owner_tmp) == str(outside_target)
    assert pa_owner.read_bytes() == saved_g3_owner
    assert pa_temp_sel.read_bytes() == saved_g3_temp_sel
    assert outside_target.read_bytes() == b"outside-data"
    pa_owner_tmp.unlink()

    # (c) Valid 0o600 .muzaiten-restore.owner.tmp alongside non-private (0o644) or
    # mode-0700/0400 .selected.cbor.tmp and .muzaiten-restore.owner.tmp must refuse.
    pa_owner_tmp.write_bytes(saved_g3_owner)
    pa_owner_tmp.chmod(0o600)
    for bad_mode in (0o644, 0o700, 0o400):
        pa_temp_sel.chmod(bad_mode)
        before_bad_sel_tmp = snapshot_tree(pa_gens)
        run(*pa_g3_cmd, env=pa_env, status=1, contains="Unexpected file in interrupted restore staging directory")
        assert snapshot_tree(pa_gens) == before_bad_sel_tmp
        assert pa_owner.read_bytes() == saved_g3_owner
        assert pa_owner_tmp.read_bytes() == saved_g3_owner
        assert (pa_temp_sel.stat().st_mode & 0o777) == bad_mode
    pa_temp_sel.chmod(0o600)
    for bad_mode in (0o700, 0o400):
        pa_owner_tmp.chmod(bad_mode)
        before_bad_owner_mode = snapshot_tree(pa_gens)
        run(*pa_g3_cmd, env=pa_env, status=1, contains="Unexpected file in interrupted restore staging directory")
        assert snapshot_tree(pa_gens) == before_bad_owner_mode
        assert (pa_owner_tmp.stat().st_mode & 0o777) == bad_mode
    pa_owner_tmp.chmod(0o600)

    # (d) Restoring strict 0o600 permissions on recovery temp files allows replay to clean them cleanly.
    pa_g3_replayed = json.loads(run(*pa_g3_cmd, env=pa_env))
    assert pa_g3_replayed["replayed"] is True
    assert pa_g3_replayed["operation"] == "op-pa-g3"
    assert pa_g3_replayed["prior_generation"] == g2_pa
    assert pa_g3_replayed["installed"] == pa_g3_act["installed"]
    assert not pa_owner.exists() and not pa_owner_tmp.exists() and not pa_temp_sel.exists()
    check_storage(pa_prof, "selected", status=0)

    # 27. Fresh-profile restore stage reclaim must reject unexpected temp selectors
    # (including .selected.cbor.tmp), unexpected activation files, wildcard-named backup
    # files (e.g. core.sqlite.accepted.operator-backup, -mj*), and any non-0600
    # (including 0644, 0700, 0400) staged file BEFORE unlinking any staged entry or clearing ownership.
    fs_parent = root / "nl-fresh-stage-reclaim"
    fs_parent.mkdir(mode=0o700)
    fs_target = fs_parent / "target"
    fs_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              fs_target, "op-fresh-stage-reclaim", "--own-library"]
    fs_initial = json.loads(run(*fs_cmd, env=no_store_env))
    fs_gen = fs_initial["installed"]["installation"]
    fs_stage = fs_parent / f".muzaiten-restore-{fs_gen}"
    fs_target.rename(fs_stage)
    fs_stage_stat = os.lstat(fs_stage)
    fs_owner = fs_parent / ".muzaiten-restore.owner"
    fs_cf, fs_hf, fs_cs, fs_ct, fs_hs, fs_ht = read_staged_cut(fs_stage / "data/generations" / fs_gen)
    fs_owner_without_cut = encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": fs_stage.name,
        "dev": fs_stage_stat.st_dev,
        "ino": fs_stage_stat.st_ino,
        "target": fs_target.name,
        "generation": fs_gen,
        "operation": "op-fresh-stage-reclaim",
    })
    fs_owner_bytes = encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": fs_stage.name,
        "dev": fs_stage_stat.st_dev,
        "ino": fs_stage_stat.st_ino,
        "target": fs_target.name,
        "generation": fs_gen,
        "operation": "op-fresh-stage-reclaim",
        "core_frontier": fs_cf,
        "history_frontier": fs_hf,
        "core_stamp_serial": fs_cs,
        "core_stamp_token": fs_ct,
        "history_stamp_serial": fs_hs,
        "history_stamp_token": fs_ht,
    })

    # (a0) An interrupted fresh stage holding checkpoint-restore.cbor/selected.cbor without
    # a durable stagedCut in .muzaiten-restore.owner must refuse reclaim.
    fs_owner.write_bytes(fs_owner_without_cut)
    fs_owner.chmod(0o600)
    before_no_cut = snapshot_tree(fs_parent)
    run(*fs_cmd, env=no_store_env, status=1, contains="durable staged cut")
    assert not fs_target.exists()
    assert snapshot_tree(fs_parent) == before_no_cut

    fs_owner.write_bytes(fs_owner_bytes)
    fs_owner.chmod(0o600)

    # (a) Mode-0644 .selected.cbor.tmp under <stage>/data/generations must refuse and preserve
    # the entire interrupted stage, .selected.cbor.tmp, and .muzaiten-restore.owner untouched.
    fs_gens = fs_stage / "data/generations"
    fs_tmp_sel = fs_gens / ".selected.cbor.tmp"
    fs_tmp_sel.write_bytes(b"unrelated-fresh-temp-selector")
    fs_tmp_sel.chmod(0o644)
    before_fs_0644 = snapshot_tree(fs_parent)
    run(*fs_cmd, env=no_store_env, status=1)
    assert not fs_target.exists()
    assert snapshot_tree(fs_parent) == before_fs_0644
    assert fs_tmp_sel.read_bytes() == b"unrelated-fresh-temp-selector"
    assert (fs_tmp_sel.stat().st_mode & 0o777) == 0o644
    assert fs_owner.read_bytes() == fs_owner_bytes

    # (b) Even mode-0600 .selected.cbor.tmp is unexpected in a fresh-profile stage and must refuse.
    fs_tmp_sel.chmod(0o600)
    before_fs_0600 = snapshot_tree(fs_parent)
    run(*fs_cmd, env=no_store_env, status=1, contains="Unexpected file in interrupted restore generations directory")
    assert not fs_target.exists()
    assert snapshot_tree(fs_parent) == before_fs_0600
    fs_tmp_sel.unlink()

    # (c) Any non-0600 mode (0644, 0700, 0400) on legitimate files nested anywhere inside
    # the stage (or on .muzaiten-restore.owner.tmp) must refuse before any unlinking occurs.
    for nested_file in (
        fs_gens / "selected.cbor",
        fs_stage / "checkpoint-restore.cbor",
        fs_gens / fs_gen / "core.sqlite",
    ):
        orig_mode = nested_file.stat().st_mode & 0o777
        for bad_mode in (0o644, 0o700, 0o400):
            nested_file.chmod(bad_mode)
            try:
                before_nested = snapshot_tree(fs_parent)
                run(*fs_cmd, env=no_store_env, status=1, contains="Unexpected file in interrupted restore staging directory")
                assert not fs_target.exists()
                assert snapshot_tree(fs_parent) == before_nested
                assert (nested_file.stat().st_mode & 0o777) == bad_mode
            finally:
                nested_file.chmod(orig_mode)

    fs_owner_tmp = fs_parent / ".muzaiten-restore.owner.tmp"
    for bad_mode in (0o644, 0o700, 0o400):
        fs_owner_tmp.write_bytes(b"stray-owner-temp")
        fs_owner_tmp.chmod(bad_mode)
        try:
            before_owner_tmp = snapshot_tree(fs_parent)
            run(*fs_cmd, env=no_store_env, status=1, contains="Unexpected file in interrupted restore staging directory")
            assert not fs_target.exists()
            assert snapshot_tree(fs_parent) == before_owner_tmp
        finally:
            fs_owner_tmp.unlink()

    # (d) Unexpected activation receipt, stray profile file, and wildcard-named backup or
    # master-journal files (e.g. core.sqlite.accepted.operator-backup, history.sqlite-mj123456,
    # core.sqlite.lock) inside the fresh stage must refuse before any unlinking occurs.
    for stray_file in (
        fs_gens / fs_gen / "activation-receipt.cbor",
        fs_gens / fs_gen / "core.sqlite.accepted.operator-backup",
        fs_gens / fs_gen / "history.sqlite-mj123456",
        fs_gens / fs_gen / "core.sqlite.lock",
        fs_stage / "state/stray-file",
    ):
        stray_file.write_bytes(b"unexpected-fresh-stage-entry")
        stray_file.chmod(0o600)
        try:
            before_stray = snapshot_tree(fs_parent)
            run(*fs_cmd, env=no_store_env, status=1)
            assert not fs_target.exists()
            assert snapshot_tree(fs_parent) == before_stray
            assert stray_file.read_bytes() == b"unexpected-fresh-stage-entry"
        finally:
            stray_file.unlink()

    # (e) Positive control: once only authentic 0600/0700 fresh-stage contents remain, retry
    # reclaims the interrupted stage cleanly and publishes a valid replacement profile.
    fs_recovered = json.loads(run(*fs_cmd, env=no_store_env))
    assert not fs_recovered["replayed"]
    assert fs_recovered["installed"]["installation"] != fs_gen
    assert fs_target.is_dir() and not fs_stage.exists() and not fs_owner.exists()
    check_storage(fs_target, "selected", status=0)

    # 27b. Used-stage reclaim must ALSO refuse and preserve the interrupted stage when
    # unrecognized wildcard-named files (core.sqlite.accepted.operator-backup, -mj*) exist inside it.
    us_prof = root / "nl-used-stage-wildcard-guard"
    g0_us = restore_pair(app_b, sum_b, us_prof, "op-us-root")["installed"]["installation"]
    us_env = selected_env(us_prof, "selected")
    us_gens = us_prof / "data/generations"
    run(caller, "activate-phase", "interrupt", "before-staged-cut-record",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        us_prof, g0_us, "op-us-interrupted", "link",
        env=us_env, status=-signal.SIGKILL)
    us_owner_map = decode_cbor_map((us_gens / ".muzaiten-restore.owner").read_bytes())
    us_stage_dir = us_gens / f".muzaiten-stage-{us_owner_map['stage']}"
    assert us_stage_dir.is_dir()
    for stray_name in ("core.sqlite.accepted.operator-backup", "history.sqlite-mj987654"):
        stray = us_stage_dir / stray_name
        stray.write_bytes(b"operator-backup-keep")
        stray.chmod(0o600)
        try:
            before_us = snapshot_tree(us_gens)
            run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                us_prof, g0_us, "op-us-retry", "--own-library", "--link-listeners", env=us_env, status=1)
            assert snapshot_tree(us_gens) == before_us
            assert stray.read_bytes() == b"operator-backup-keep"
        finally:
            stray.unlink()
    us_recovered = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        us_prof, g0_us, "op-us-retry", "--own-library", "--link-listeners", env=us_env,
    ))
    assert not us_recovered["replayed"] and not us_stage_dir.exists()
    check_storage(us_prof, "selected", status=0)

    # 28. Receipt decoders must validate canonical source installation (localgen_...),
    # source/installed origins (origin_...), and recovery-point generation (generation_...)
    # across both fresh-restore and activation receipts before storage checks, replay,
    # preview, or successor publication, while preserving valid offline replay.
    ci_prof = root / "nl-canonical-receipt-ids"
    ci_restore_cmd = [ctl, "checkpoint", "restore", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
                      ci_prof, "op-ci-root", "--own-library"]
    ci_root = json.loads(run(*ci_restore_cmd, env=no_store_env))
    g0_ci = ci_root["installed"]["installation"]
    ci_env = selected_env(ci_prof, "selected")
    ci_gens = ci_prof / "data/generations"
    ci_root_receipt_path = ci_prof / "checkpoint-restore.cbor"
    orig_ci_root_receipt = ci_root_receipt_path.read_bytes()
    ci_root_map = decode_cbor_map(orig_ci_root_receipt)
    src_b_inst, src_b_core, src_b_hist = ci_root_map["source"]
    inst_ci_core = ci_root_map["installed"][1]

    fresh_mutations = (
        ("fresh-bad-point-gen", dict(ci_root_map, generation="invalid"),
         [src_b_inst, src_b_core, src_b_hist], "invalid"),
        ("fresh-wrong-prefix-gen", dict(ci_root_map, generation=src_b_inst),
         [src_b_inst, src_b_core, src_b_hist], src_b_inst),
        ("fresh-bad-source-inst", dict(ci_root_map, source=["invalid", src_b_core, src_b_hist]),
         ["invalid", src_b_core, src_b_hist], tip_b["generation"]),
        ("fresh-bad-source-core", dict(ci_root_map, source=[src_b_inst, "invalid", src_b_hist]),
         [src_b_inst, "invalid", src_b_hist], tip_b["generation"]),
        ("fresh-bad-source-hist", dict(ci_root_map, source=[src_b_inst, src_b_core, "invalid"]),
         [src_b_inst, src_b_core, "invalid"], tip_b["generation"]),
        ("fresh-dup-source-origin", dict(ci_root_map, source=[src_b_inst, src_b_core, src_b_core]),
         [src_b_inst, src_b_core, src_b_core], tip_b["generation"]),
        ("fresh-source-eq-installed-origin", dict(ci_root_map, source=[src_b_inst, inst_ci_core, src_b_hist]),
         [src_b_inst, inst_ci_core, src_b_hist], tip_b["generation"]),
    )
    for label, mutated, match_lineage, match_gen in fresh_mutations:
        ci_root_receipt_path.write_bytes(encode_cbor_value(mutated))
        ci_root_receipt_path.chmod(0o600)
        before_ci = snapshot_tree(ci_gens)
        check_storage(ci_prof, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-{label}", "should-fail", env=ci_env, status=1)
        run(ctl, "checkpoint", "restore", folder_b, *match_lineage, match_gen, tip_b["sha256"],
            ci_prof, "op-ci-root", "--own-library", env=no_store_env, status=1)
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            ci_prof, env=ci_env, status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            ci_prof, g0_ci, f"op-ci-succ-{label}", "--own-library", "--link-listeners", env=ci_env, status=1)
        assert snapshot_tree(ci_gens) == before_ci

    # Restore valid fresh-restore receipt and confirm offline replay still succeeds.
    ci_root_receipt_path.write_bytes(orig_ci_root_receipt)
    ci_root_receipt_path.chmod(0o600)
    check_storage(ci_prof, "selected", status=0)
    offline_b = folder_b.with_name("nl-src-b-offline")
    folder_b.rename(offline_b)
    try:
        assert json.loads(run(*ci_restore_cmd, env=no_store_env)) == dict(ci_root, replayed=True)
    finally:
        offline_b.rename(folder_b)

    # Activate g0 -> g1 with explicit --listener so offline replay is supported.
    ci_act1_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                   ci_prof, g0_ci, "op-ci-act1", "--own-library", "--link-listeners",
                   "--listener", sum_a["local_listener"]]
    ci_act1 = json.loads(run(*ci_act1_cmd, env=ci_env))
    g1_ci = ci_act1["installed"]["installation"]
    ci_act1_receipt_path = ci_gens / g1_ci / "activation-receipt.cbor"
    orig_ci_act1_receipt = ci_act1_receipt_path.read_bytes()
    ci_act1_map = decode_cbor_map(orig_ci_act1_receipt)
    src_a_inst, src_a_core, src_a_hist = ci_act1_map["source"]

    act_mutations = (
        ("act-bad-point-gen", dict(ci_act1_map, generation="invalid"),
         [src_a_inst, src_a_core, src_a_hist], "invalid"),
        ("act-wrong-prefix-gen", dict(ci_act1_map, generation=src_a_inst),
         [src_a_inst, src_a_core, src_a_hist], src_a_inst),
        ("act-bad-source-inst", dict(ci_act1_map, source=["invalid", src_a_core, src_a_hist]),
         ["invalid", src_a_core, src_a_hist], tip_a["generation"]),
        ("act-bad-source-core", dict(ci_act1_map, source=[src_a_inst, "invalid", src_a_hist]),
         [src_a_inst, "invalid", src_a_hist], tip_a["generation"]),
        ("act-bad-source-hist", dict(ci_act1_map, source=[src_a_inst, src_a_core, "invalid"]),
         [src_a_inst, src_a_core, "invalid"], tip_a["generation"]),
    )
    for label, mutated, match_lineage, match_gen in act_mutations:
        ci_act1_receipt_path.write_bytes(encode_cbor_value(mutated))
        ci_act1_receipt_path.chmod(0o600)
        before_act = snapshot_tree(ci_gens)
        check_storage(ci_prof, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-{label}", "should-fail", env=ci_env, status=1)
        run(ctl, "checkpoint", "activate", folder_a, *match_lineage, match_gen, tip_a["sha256"],
            ci_prof, g0_ci, "op-ci-act1", "--own-library", "--link-listeners",
            "--listener", sum_a["local_listener"], env=ci_env, status=1)
        run(ctl, "checkpoint", "preview", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            ci_prof, env=ci_env, status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            ci_prof, g1_ci, f"op-ci-succ2-{label}", "--own-library", "--link-listeners", env=ci_env, status=1)
        assert snapshot_tree(ci_gens) == before_act

    # Restore valid activation receipt and confirm offline replay still succeeds.
    ci_act1_receipt_path.write_bytes(orig_ci_act1_receipt)
    ci_act1_receipt_path.chmod(0o600)
    check_storage(ci_prof, "selected", status=0)
    offline_a2 = folder_a.with_name("nl-src-a-offline-ci")
    folder_a.rename(offline_a2)
    try:
        assert json.loads(run(*ci_act1_cmd, env=ci_env)) == dict(ci_act1, replayed=True)
    finally:
        offline_a2.rename(folder_a)

    # Chain g1 -> g2 and verify non-canonical source/point identifiers on ancestor g1 also refuse.
    ci_act2_cmd = [ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                   ci_prof, g1_ci, "op-ci-act2", "--own-library", "--link-listeners",
                   "--listener", sum_a["local_listener"]]
    ci_act2 = json.loads(run(*ci_act2_cmd, env=ci_env))
    g2_ci = ci_act2["installed"]["installation"]
    for label, mutated in (
        ("anc-bad-point-gen", dict(ci_act1_map, generation="invalid")),
        ("anc-bad-source-inst", dict(ci_act1_map, source=["invalid", src_a_core, src_a_hist])),
    ):
        ci_act1_receipt_path.write_bytes(encode_cbor_value(mutated))
        ci_act1_receipt_path.chmod(0o600)
        before_anc = snapshot_tree(ci_gens)
        check_storage(ci_prof, "selected", status=2)
        run(ctl, "genre-alias", "set", f"blocked-{label}", "should-fail", env=ci_env, status=1)
        run(*ci_act2_cmd, env=ci_env, status=1)
        run(ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            ci_prof, g2_ci, f"op-ci-act3-{label}", "--own-library", "--link-listeners", env=ci_env, status=1)
        assert snapshot_tree(ci_gens) == before_anc
    ci_act1_receipt_path.write_bytes(orig_ci_act1_receipt)
    ci_act1_receipt_path.chmod(0o600)
    check_storage(ci_prof, "selected", status=0)
    assert json.loads(run(*ci_act2_cmd, env=ci_env)) == dict(ci_act2, replayed=True)

    # 29. Interrupted native fresh checkpoint restore killed at final publication must fence
    # writers from opening the unpublished stage AND refuse to reclaim any stage containing
    # acknowledged post-restore writes, while still reclaiming untouched interrupted stages.
    fw_parent = root / "nl-fresh-write-fence"
    fw_parent.mkdir(mode=0o700)
    fw_target = fw_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fw_target, "op-fw-restore",
        env=no_store_env, status=-signal.SIGKILL)
    assert not fw_target.exists()
    fw_owner = fw_parent / ".muzaiten-restore.owner"
    assert fw_owner.is_file()
    fw_owner_map = decode_cbor_map(fw_owner.read_bytes())
    assert fw_owner_map["kind"] == "fresh-profile" and "core_frontier" in fw_owner_map
    fw_stage = fw_parent / fw_owner_map["stage"]
    fw_gen = fw_owner_map["generation"]
    assert fw_stage.is_dir()

    # Layer 1(a): writers, storage checks, and desktop startup pointing directly at the unpublished
    # fresh stage must be refused across ALL external selection modes (unset, legacy, selected,
    # and explicit localgen ID) as well as direct DomainCoordinator and checkpoint preview/activate.
    before_fw_fence = snapshot_tree(fw_parent)
    fw_unset_env = {k: v for k, v in os.environ.items() if k != "MUZAITEN_STORE_GENERATION"}
    fw_unset_env.update(QT_QPA_PLATFORM="offscreen", MUZAITEN_STATE_ROOT=str(fw_stage),
                        MUZAITEN_DEMO_SILENT_AUDIO="1")
    for sel_label, fw_stage_env in (
        ("unset", fw_unset_env),
        ("legacy", dict(fw_unset_env, MUZAITEN_STORE_GENERATION="legacy")),
        ("selected", dict(fw_unset_env, MUZAITEN_STORE_GENERATION="selected")),
        ("explicit", dict(fw_unset_env, MUZAITEN_STORE_GENERATION=fw_gen)),
    ):
        chk = subprocess.run([str(app_bin), "--check-storage"], env=fw_stage_env, capture_output=True, timeout=35)
        assert chk.returncode == 2, (sel_label, chk)
        assert b"unpublished fresh restore stage" in (chk.stdout + chk.stderr), (sel_label, chk)
        demo = subprocess.run([str(app_bin), "--demo-screens", str(root / f"blocked-fw-demo-{sel_label}")],
                              env=fw_stage_env, capture_output=True, timeout=35)
        assert demo.returncode == 2, (sel_label, demo)
        assert b"unpublished fresh restore stage" in (demo.stdout + demo.stderr), (sel_label, demo)
        run(ctl, "genre-alias", "set", "recovered", f"value-{sel_label}",
            env=fw_stage_env, status=1, contains="unpublished fresh restore stage")
    for forbidden in ("data/library.sqlite", "data/history.sqlite", "data/playlists.sqlite", "state/state.sqlite"):
        assert not (fw_stage / forbidden).exists(), forbidden
    run(caller, fw_stage, fw_gen, "append", env=selected_env(fw_stage, fw_gen),
        status=1, contains="unpublished fresh restore stage")
    run(ctl, "checkpoint", "preview", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        fw_stage, env=selected_env(fw_stage, "selected"), status=1, contains="unpublished fresh restore stage")
    run(ctl, "checkpoint", "activate", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        fw_stage, fw_gen, "op-fw-act-blocked", "--own-library", "--link-listeners",
        env=selected_env(fw_stage, "selected"), status=1, contains="unpublished fresh restore stage")
    assert snapshot_tree(fw_parent) == before_fw_fence

    # Layer 1(b): even if an external or older writer committed a post-restore write inside
    # the interrupted stage, retrying the original restore MUST refuse to reclaim it and
    # preserve both the stage and the committed write untouched.
    saved_fw_owner = fw_owner.read_bytes()
    fw_owner.unlink()
    try:
        run(ctl, "genre-alias", "set", "recovered", "value", env=selected_env(fw_stage, "selected"))
        assert {"alias": "recovered", "canonical": "value"} in alias_list(fw_stage, "selected")
    finally:
        fw_owner.write_bytes(saved_fw_owner)
        fw_owner.chmod(0o600)
    before_fw_retry = snapshot_tree(fw_parent)
    run(ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fw_target, "op-fw-restore", "--own-library", env=no_store_env, status=1, contains="post-restore writes")
    assert not fw_target.exists()
    assert snapshot_tree(fw_parent) == before_fw_retry

    # Positive control: an untouched fresh stage killed right before final publication
    # reclaims cleanly on retry and publishes a healthy replacement profile.
    fw_clean_parent = root / "nl-fresh-clean-retry"
    fw_clean_parent.mkdir(mode=0o700)
    fw_clean_target = fw_clean_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fw_clean_target, "op-fw-clean",
        env=no_store_env, status=-signal.SIGKILL)
    assert not fw_clean_target.exists() and (fw_clean_parent / ".muzaiten-restore.owner").is_file()
    fw_clean_res = json.loads(run(
        ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fw_clean_target, "op-fw-clean", "--own-library", env=no_store_env,
    ))
    assert not fw_clean_res["replayed"]
    assert fw_clean_target.is_dir() and not (fw_clean_parent / ".muzaiten-restore.owner").exists()
    check_storage(fw_clean_target, "selected", status=0)

    # 30. A recoverable hot SQLite rollback journal on Core or History must NOT cause
    # MUZAITEN_STORE_GENERATION=selected to claim receipt mismatch; selected writers must
    # validate the recovered identity on a private scratch copy and recover the hot journal,
    # while genuine receipt mismatches with a hot journal remain refused untouched.
    hj_prof = root / "nl-hot-journal-selected"
    hj_res = restore_pair(app_b, sum_b, hj_prof, "op-hj-root")
    hj_gen = hj_res["installed"]["installation"]
    hj_env = selected_env(hj_prof, "selected")
    run(ctl, "genre-alias", "set", "before-hot", "clean-before", env=hj_env)
    hj_core = hj_prof / "data/generations" / hj_gen / "core.sqlite"
    hj_history = hj_prof / "data/generations" / hj_gen / "history.sqlite"

    spill_hot_journal = """
import os, sqlite3, sys
db_path, table_name = sys.argv[1], sys.argv[2]
conn = sqlite3.connect(db_path)
conn.execute("PRAGMA journal_mode=DELETE")
conn.execute("PRAGMA cache_size=1")
conn.execute("PRAGMA synchronous=FULL")
conn.execute("BEGIN IMMEDIATE")
if table_name == "core_meta":
    conn.execute("UPDATE core_meta SET writer_origin='origin_tampered_uncommitted' WHERE singleton=1")
else:
    conn.execute("UPDATE history_meta SET writer_origin='origin_tampered_uncommitted' WHERE singleton=1")
conn.execute("CREATE TEMP TABLE _t(x BLOB)")
# Also create and fill a real table page spill inside main so dirty pages flush to disk.
conn.execute("CREATE TABLE _hot_spill(id INTEGER PRIMARY KEY, pad BLOB)")
blob = b"Z" * 3500
for i in range(64):
    conn.execute("INSERT INTO _hot_spill VALUES(?, ?)", (i, blob))
os._exit(0)
"""
    # (a) Hot rollback journal on Core with spilled uncommitted core_meta mutation:
    # selected writer must recover cleanly instead of failing with receipt mismatch.
    run(sys.executable, "-c", spill_hot_journal, hj_core, "core_meta")
    hj_core_journal = hj_core.with_name("core.sqlite-journal")
    assert hj_core_journal.is_file() and hj_core_journal.stat().st_size > 0
    # Negative control first: tampering the receipt while the hot journal is present must
    # still refuse WITHOUT touching core.sqlite or core.sqlite-journal.
    hj_receipt_path = hj_prof / "checkpoint-restore.cbor"
    orig_hj_receipt = hj_receipt_path.read_bytes()
    hj_receipt_map = decode_cbor_map(orig_hj_receipt)
    hj_receipt_path.write_bytes(encode_cbor_value(dict(
        hj_receipt_map,
        installed=[hj_receipt_map["installed"][0], make_uuidv7_typeid("origin", 99123), hj_receipt_map["installed"][2]],
    )))
    hj_receipt_path.chmod(0o600)
    core_before_tampered = hj_core.read_bytes()
    journal_before_tampered = hj_core_journal.read_bytes()
    run(ctl, "genre-alias", "set", "blocked-hot-mismatch", "should-fail", env=hj_env, status=1)
    assert hj_core.read_bytes() == core_before_tampered
    assert hj_core_journal.read_bytes() == journal_before_tampered

    # Restoring the authentic receipt lets selected writer recover the hot Core journal cleanly.
    hj_receipt_path.write_bytes(orig_hj_receipt)
    hj_receipt_path.chmod(0o600)
    run(ctl, "genre-alias", "set", "after-hot-core", "recovered-core", env=hj_env)
    hj_aliases = alias_list(hj_prof, "selected")
    assert {"alias": "before-hot", "canonical": "clean-before"} in hj_aliases
    assert {"alias": "after-hot-core", "canonical": "recovered-core"} in hj_aliases
    check_storage(hj_prof, "selected", status=0)

    # (b) Hot rollback journal on History with spilled uncommitted history_meta mutation:
    run(sys.executable, "-c", spill_hot_journal, hj_history, "history_meta")
    hj_hist_journal = hj_history.with_name("history.sqlite-journal")
    assert hj_hist_journal.is_file() and hj_hist_journal.stat().st_size > 0
    run(ctl, "genre-alias", "set", "after-hot-hist", "recovered-hist", env=hj_env)
    assert {"alias": "after-hot-hist", "canonical": "recovered-hist"} in alias_list(hj_prof, "selected")
    check_storage(hj_prof, "selected", status=0)

    # (c) Hot rollback journal on an activation successor (g0 -> g1):
    hj_act = json.loads(run(
        ctl, "checkpoint", "activate", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        hj_prof, hj_gen, "op-hj-act1", "--own-library", "--link-listeners", env=hj_env,
    ))
    hj_g1 = hj_act["installed"]["installation"]
    hj_g1_core = hj_prof / "data/generations" / hj_g1 / "core.sqlite"
    run(sys.executable, "-c", spill_hot_journal, hj_g1_core, "core_meta")
    assert hj_g1_core.with_name("core.sqlite-journal").is_file()
    run(ctl, "genre-alias", "set", "after-hot-act", "recovered-act", env=hj_env)
    assert {"alias": "after-hot-act", "canonical": "recovered-act"} in alias_list(hj_prof, "selected")
    check_storage(hj_prof, "selected", status=0)

    # 31. No-cut fresh stage reclaim must NEVER skip write-history checks when -journal or -wal
    # exists, and must NEVER fall through to deletion if either store fails to open: require
    # affirmative positive proof from BOTH stores on private scratch copies before reclaiming.
    nc_parent = root / "nl-nocut-journal-preserve"
    nc_parent.mkdir(mode=0o700)
    nc_target = nc_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        nc_target, "op-nc-journal", env=no_store_env, status=-signal.SIGKILL)
    nc_owner = nc_parent / ".muzaiten-restore.owner"
    nc_owner_map = decode_cbor_map(nc_owner.read_bytes())
    nc_stage = nc_parent / nc_owner_map["stage"]
    nc_gen = nc_owner_map["generation"]
    nc_gen_dir = nc_stage / "data/generations" / nc_gen
    nc_stage_stat = os.lstat(nc_stage)
    nc_owner_nocut = encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": nc_stage.name,
        "dev": nc_stage_stat.st_dev,
        "ino": nc_stage_stat.st_ino,
        "target": nc_target.name,
        "generation": nc_gen,
        "operation": "op-nc-journal",
    })
    # Model an older fresh restore interrupted before writing checkpoint-restore.cbor / selected.cbor
    # (authentic owner without stagedCut).
    (nc_stage / "checkpoint-restore.cbor").unlink()
    (nc_stage / "data/generations/selected.cbor").unlink()

    # (a) Older writer commits genre-alias set prior=value and leaves a 0-byte TRUNCATE
    # core.sqlite-journal beside core.sqlite: retry MUST refuse and keep prior=value intact.
    nc_owner.unlink()
    try:
        run(ctl, "genre-alias", "set", "prior", "value", env=selected_env(nc_stage, nc_gen))
        assert {"alias": "prior", "canonical": "value"} in alias_list(nc_stage, nc_gen)
    finally:
        nc_owner.write_bytes(nc_owner_nocut)
        nc_owner.chmod(0o600)
    nc_core = nc_gen_dir / "core.sqlite"
    db = sqlite3.connect(nc_core)
    try:
        assert db.execute("PRAGMA journal_mode=TRUNCATE").fetchone() == ("truncate",)
        db.execute("BEGIN IMMEDIATE")
        db.execute("UPDATE core_meta SET frontier=frontier WHERE singleton=1")
        db.commit()
    finally:
        db.close()
    nc_core_journal = nc_gen_dir / "core.sqlite-journal"
    assert nc_core_journal.is_file() and nc_core_journal.stat().st_size == 0
    nc_core_journal.chmod(0o600)
    nc_core.chmod(0o600)
    nc_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              nc_target, "op-nc-journal", "--own-library"]
    before_nc_trunc = snapshot_tree(nc_parent)
    run(*nc_cmd, env=no_store_env, status=1, contains="post-restore writes")
    assert not nc_target.exists()
    assert snapshot_tree(nc_parent) == before_nc_trunc

    # (a2) Uncheckpointed WAL carrying a post-restore write on a no-cut stage must also refuse
    # retry and keep the stage untouched.
    nc_wal_parent = root / "nl-nocut-wal-preserve"
    nc_wal_parent.mkdir(mode=0o700)
    nc_wal_target = nc_wal_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        nc_wal_target, "op-nc-wal", env=no_store_env, status=-signal.SIGKILL)
    nc_wal_owner = nc_wal_parent / ".muzaiten-restore.owner"
    nc_wal_map = decode_cbor_map(nc_wal_owner.read_bytes())
    nc_wal_stage = nc_wal_parent / nc_wal_map["stage"]
    nc_wal_gen = nc_wal_map["generation"]
    nc_wal_stat = os.lstat(nc_wal_stage)
    (nc_wal_stage / "checkpoint-restore.cbor").unlink()
    (nc_wal_stage / "data/generations/selected.cbor").unlink()
    nc_wal_core = nc_wal_stage / "data/generations" / nc_wal_gen / "core.sqlite"
    run(sys.executable, "-c", """
import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("PRAGMA journal_mode=WAL")
db.execute("PRAGMA wal_autocheckpoint=0")
db.execute("INSERT INTO ops_stamp(token) VALUES('uncheckpointed-wal-write')")
db.commit()
os._exit(0)
""", nc_wal_core)
    nc_wal_file = nc_wal_core.with_name("core.sqlite-wal")
    assert nc_wal_file.is_file() and nc_wal_file.stat().st_size > 0
    for f in (nc_wal_core, nc_wal_file, nc_wal_core.with_name("core.sqlite-shm")):
        if f.exists():
            f.chmod(0o600)
    nc_wal_owner.write_bytes(encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": nc_wal_stage.name,
        "dev": nc_wal_stat.st_dev,
        "ino": nc_wal_stat.st_ino,
        "target": nc_wal_target.name,
        "generation": nc_wal_gen,
        "operation": "op-nc-wal",
    }))
    nc_wal_owner.chmod(0o600)
    before_nc_wal = snapshot_tree(nc_wal_parent)
    run(ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        nc_wal_target, "op-nc-wal", "--own-library", env=no_store_env, status=1, contains="post-restore writes")
    assert not nc_wal_target.exists()
    assert snapshot_tree(nc_wal_parent) == before_nc_wal

    # Confirm the committed write prior=value actually survived in the retained stage.
    nc_owner.unlink()
    try:
        nc_core_journal.unlink()
        assert {"alias": "prior", "canonical": "value"} in alias_list(nc_stage, nc_gen)
    finally:
        nc_owner.write_bytes(nc_owner_nocut)
        nc_owner.chmod(0o600)

    # (b) Corrupt/unopenable core.sqlite or history.sqlite on an otherwise untouched no-cut
    # stage must refuse (never falling through to deletion), while a genuinely untouched no-cut
    # fresh stage (even with a 0-byte TRUNCATE core.sqlite-journal) reclaims cleanly.
    nc_clean_parent = root / "nl-nocut-clean-journal"
    nc_clean_parent.mkdir(mode=0o700)
    nc_clean_target = nc_clean_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        nc_clean_target, "op-nc-clean", env=no_store_env, status=-signal.SIGKILL)
    nc_clean_owner = nc_clean_parent / ".muzaiten-restore.owner"
    nc_clean_map = decode_cbor_map(nc_clean_owner.read_bytes())
    nc_clean_stage = nc_clean_parent / nc_clean_map["stage"]
    nc_clean_gen = nc_clean_map["generation"]
    nc_clean_stat = os.lstat(nc_clean_stage)
    (nc_clean_stage / "checkpoint-restore.cbor").unlink()
    (nc_clean_stage / "data/generations/selected.cbor").unlink()
    nc_clean_core = nc_clean_stage / "data/generations" / nc_clean_gen / "core.sqlite"
    nc_clean_history = nc_clean_stage / "data/generations" / nc_clean_gen / "history.sqlite"
    db = sqlite3.connect(nc_clean_core)
    try:
        assert db.execute("PRAGMA journal_mode=TRUNCATE").fetchone() == ("truncate",)
        db.execute("BEGIN IMMEDIATE")
        db.execute("UPDATE core_meta SET frontier=frontier WHERE singleton=1")
        db.commit()
    finally:
        db.close()
    nc_clean_core.chmod(0o600)
    nc_clean_core.with_name("core.sqlite-journal").chmod(0o600)
    nc_clean_owner.write_bytes(encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": nc_clean_stage.name,
        "dev": nc_clean_stat.st_dev,
        "ino": nc_clean_stat.st_ino,
        "target": nc_clean_target.name,
        "generation": nc_clean_gen,
        "operation": "op-nc-clean",
    }))
    nc_clean_owner.chmod(0o600)
    nc_clean_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                    nc_clean_target, "op-nc-clean", "--own-library"]
    for corrupt_target in (nc_clean_core, nc_clean_history):
        orig_bytes = corrupt_target.read_bytes()
        try:
            corrupt_target.write_bytes(b"corrupt-no-cut-store")
            corrupt_target.chmod(0o600)
            before_nc_corrupt = snapshot_tree(nc_clean_parent)
            run(*nc_clean_cmd, env=no_store_env, status=1, contains="cannot be verified disposable")
            assert not nc_clean_target.exists()
            assert snapshot_tree(nc_clean_parent) == before_nc_corrupt
        finally:
            corrupt_target.write_bytes(orig_bytes)
            corrupt_target.chmod(0o600)
    nc_clean_res = json.loads(run(*nc_clean_cmd, env=no_store_env))
    assert not nc_clean_res["replayed"]
    assert nc_clean_target.is_dir() and not nc_clean_stage.exists() and not nc_clean_owner.exists()
    check_storage(nc_clean_target, "selected", status=0)

    # 32. Fresh-stage reclaim MUST atomically quarantine <stage>/data/generations/<gen> to
    # .reclaiming-<gen> while holding the generation lease BEFORE persisting reclaiming=true
    # or unlinking any file, closing the window for older writers while keeping mid-unlink
    # retries resumable.
    # (a) Interrupt at after-reclaim-owner-marked: confirm <gen> is already quarantined to
    # .reclaiming-<gen>, older writers (without .muzaiten-restore.owner) CANNOT open <gen>
    # via selected or explicit generation ID, strict preflight still rejects unsafe files
    # inside .reclaiming-<gen>, and ordinary retry finishes removing a partially unlinked stage.
    fr_rec_parent = root / "nl-fresh-reclaim-mid-unlink"
    fr_rec_parent.mkdir(mode=0o700)
    fr_rec_target = fr_rec_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_rec_target, "op-fr-reclaim-mid", env=no_store_env, status=-signal.SIGKILL)
    run(caller, "fresh-restore-phase", "interrupt", "after-reclaim-owner-marked",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_rec_target, "op-fr-reclaim-mid", env=no_store_env, status=-signal.SIGKILL)
    fr_rec_owner = fr_rec_parent / ".muzaiten-restore.owner"
    fr_rec_owner_bytes = fr_rec_owner.read_bytes()
    fr_rec_map = decode_cbor_map(fr_rec_owner_bytes)
    assert fr_rec_map.get("reclaiming") is True
    fr_rec_stage = fr_rec_parent / fr_rec_map["stage"]
    fr_rec_gen = fr_rec_map["generation"]
    fr_rec_public_dir = fr_rec_stage / "data/generations" / fr_rec_gen
    fr_rec_gen_dir = fr_rec_stage / "data/generations" / f".reclaiming-{fr_rec_gen}"
    assert not fr_rec_public_dir.exists()
    assert fr_rec_gen_dir.is_dir()

    # Even if an older writer ignores .muzaiten-restore.owner, the quarantined generation
    # cannot be addressed via selected or explicit generation ID.
    fr_rec_owner.unlink()
    try:
        run(ctl, "genre-alias", "set", "aftermark", "verified",
            env=selected_env(fr_rec_stage, "selected"), status=1)
        run(ctl, "genre-alias", "set", "aftermark", "verified",
            env=selected_env(fr_rec_stage, fr_rec_gen), status=1)
    finally:
        fr_rec_owner.write_bytes(fr_rec_owner_bytes)
        fr_rec_owner.chmod(0o600)

    (fr_rec_gen_dir / "core.sqlite").unlink()
    fr_rec_wal = fr_rec_gen_dir / "core.sqlite-wal"
    fr_rec_wal.write_bytes(b"leftover-wal-after-eio")
    fr_rec_wal.chmod(0o600)

    # External access to the reclaiming stage remains fenced across all selection modes.
    for sel in ("legacy", "selected", fr_rec_gen):
        check_storage(fr_rec_stage, sel, status=2)
    # Strict preflight still rejects non-0600 or unexpected files inside the reclaiming stage.
    fr_rec_wal.chmod(0o644)
    before_bad_reclaim = snapshot_tree(fr_rec_parent)
    fr_rec_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                  fr_rec_target, "op-fr-reclaim-mid", "--own-library"]
    run(*fr_rec_cmd, env=no_store_env, status=1, contains="Unexpected file in interrupted restore staging directory")
    assert not fr_rec_target.exists()
    assert snapshot_tree(fr_rec_parent) == before_bad_reclaim
    fr_rec_wal.chmod(0o600)

    # Ordinary fault-free retry finishes reclaiming the partially unlinked stage cleanly.
    fr_rec_done = json.loads(run(*fr_rec_cmd, env=no_store_env))
    assert not fr_rec_done["replayed"]
    assert fr_rec_done["installed"]["installation"] != fr_rec_gen
    assert fr_rec_target.is_dir() and not fr_rec_stage.exists() and not fr_rec_owner.exists()
    check_storage(fr_rec_target, "selected", status=0)

    # (a2) Interrupt right after atomic quarantine rename (before reclaiming=true is written):
    # <gen> is already gone, .reclaiming-<gen> exists, and retry finishes cleanly.
    fr_quar_parent = root / "nl-fresh-reclaim-quarantine"
    fr_quar_parent.mkdir(mode=0o700)
    fr_quar_target = fr_quar_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_quar_target, "op-fr-quarantine", env=no_store_env, status=-signal.SIGKILL)
    run(caller, "fresh-restore-phase", "interrupt", "after-reclaim-quarantine",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_quar_target, "op-fr-quarantine", env=no_store_env, status=-signal.SIGKILL)
    fr_quar_owner = fr_quar_parent / ".muzaiten-restore.owner"
    fr_quar_map = decode_cbor_map(fr_quar_owner.read_bytes())
    assert "reclaiming" not in fr_quar_map
    fr_quar_stage = fr_quar_parent / fr_quar_map["stage"]
    fr_quar_gen = fr_quar_map["generation"]
    assert not (fr_quar_stage / "data/generations" / fr_quar_gen).exists()
    assert (fr_quar_stage / "data/generations" / f".reclaiming-{fr_quar_gen}").is_dir()
    fr_quar_done = json.loads(run(
        ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_quar_target, "op-fr-quarantine", "--own-library", env=no_store_env,
    ))
    assert not fr_quar_done["replayed"]
    assert fr_quar_target.is_dir() and not fr_quar_stage.exists() and not fr_quar_owner.exists()
    check_storage(fr_quar_target, "selected", status=0)

    # (a3) Even if reclaiming=true was somehow set before atomic quarantine while <gen> still
    # exists, an older writer's commit MUST still be detected and preserved on retry.
    fr_preq_parent = root / "nl-fresh-reclaim-prequarantine"
    fr_preq_parent.mkdir(mode=0o700)
    fr_preq_target = fr_preq_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_preq_target, "op-fr-preq", env=no_store_env, status=-signal.SIGKILL)
    fr_preq_owner = fr_preq_parent / ".muzaiten-restore.owner"
    fr_preq_map = decode_cbor_map(fr_preq_owner.read_bytes())
    fr_preq_stage = fr_preq_parent / fr_preq_map["stage"]
    fr_preq_gen = fr_preq_map["generation"]
    fr_preq_owner.unlink()
    try:
        run(ctl, "genre-alias", "set", "before-quarantine", "kept", env=selected_env(fr_preq_stage, fr_preq_gen))
    finally:
        fr_preq_owner.write_bytes(encode_cbor_value(dict(fr_preq_map, reclaiming=True)))
        fr_preq_owner.chmod(0o600)
    before_fr_preq = snapshot_tree(fr_preq_parent)
    run(ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_preq_target, "op-fr-preq", "--own-library", env=no_store_env, status=1, contains="post-restore writes")
    assert not fr_preq_target.exists()
    assert snapshot_tree(fr_preq_parent) == before_fr_preq
    fr_preq_owner.unlink()
    assert {"alias": "before-quarantine", "canonical": "kept"} in alias_list(fr_preq_stage, fr_preq_gen)

    # (b) Real SIGKILL right after the very first file unlink during fresh-stage reclaim:
    # subsequent ordinary retry completes cleanly and publishes a healthy replacement profile.
    fr_kill_parent = root / "nl-fresh-reclaim-first-unlink"
    fr_kill_parent.mkdir(mode=0o700)
    fr_kill_target = fr_kill_parent / "target"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_kill_target, "op-fr-first-unlink", env=no_store_env, status=-signal.SIGKILL)
    fr_kill_owner = fr_kill_parent / ".muzaiten-restore.owner"
    fr_kill_stage = fr_kill_parent / decode_cbor_map(fr_kill_owner.read_bytes())["stage"]
    files_before_kill = [p for p in fr_kill_stage.rglob("*") if p.is_file()]
    run(caller, "fresh-restore-phase", "interrupt", "after-reclaim-first-unlink",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_kill_target, "op-fr-first-unlink", env=no_store_env, status=-signal.SIGKILL)
    assert fr_kill_stage.is_dir() and fr_kill_owner.is_file()
    assert decode_cbor_map(fr_kill_owner.read_bytes()).get("reclaiming") is True
    files_after_kill = [p for p in fr_kill_stage.rglob("*") if p.is_file()]
    assert len(files_after_kill) < len(files_before_kill)
    fr_kill_done = json.loads(run(
        ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        fr_kill_target, "op-fr-first-unlink", "--own-library", env=no_store_env,
    ))
    assert not fr_kill_done["replayed"]
    assert fr_kill_target.is_dir() and not fr_kill_stage.exists() and not fr_kill_owner.exists()
    check_storage(fr_kill_target, "selected", status=0)

    # 33. A refused read-only identity check on a cleanly closed WAL-mode DB (no -wal, no -shm)
    # must create ZERO -wal or -shm sidecars in the real generation directory.
    cw_prof = root / "nl-clean-wal-no-sidecar"
    cw_res = restore_pair(app_b, sum_b, cw_prof, "op-cw-root")
    cw_gen = cw_res["installed"]["installation"]
    cw_gen_dir = cw_prof / "data/generations" / cw_gen
    for db_name in ("core.sqlite", "history.sqlite"):
        db_file = cw_gen_dir / db_name
        db = sqlite3.connect(db_file)
        try:
            assert db.execute("PRAGMA journal_mode=WAL").fetchone() == ("wal",)
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchall()
        finally:
            db.close()
        for suffix in ("-wal", "-shm", "-journal"):
            side = cw_gen_dir / (db_name + suffix)
            if side.exists():
                side.unlink()
        header = db_file.read_bytes()[:100]
        assert header[18] == 2 and header[19] == 2, (db_name, header[18:20])
    cw_receipt = cw_prof / "checkpoint-restore.cbor"
    orig_cw_receipt = cw_receipt.read_bytes()
    cw_map = decode_cbor_map(orig_cw_receipt)
    cw_receipt.write_bytes(encode_cbor_value(dict(
        cw_map,
        installed=[cw_map["installed"][0], make_uuidv7_typeid("origin", 99456), cw_map["installed"][2]],
    )))
    cw_receipt.chmod(0o600)
    before_cw = snapshot_tree(cw_gen_dir)
    assert not list(cw_gen_dir.glob("*-wal")) and not list(cw_gen_dir.glob("*-shm"))
    check_storage(cw_prof, "selected", status=2)
    run(ctl, "genre-alias", "set", "blocked-clean-wal", "should-fail",
        env=selected_env(cw_prof, "selected"), status=1)
    assert not list(cw_gen_dir.glob("*-wal")) and not list(cw_gen_dir.glob("*-shm"))
    assert snapshot_tree(cw_gen_dir) == before_cw
    cw_receipt.write_bytes(orig_cw_receipt)
    cw_receipt.chmod(0o600)
    check_storage(cw_prof, "selected", status=0)

    # 34. Pre-import no-cut fresh stage (interrupted right after pair initialization, before
    # checkpoint import): an older-writer genre-alias commit (ops_stamp == 2, 0 commands, 0 pair
    # events) must NEVER be misclassified as the missing restore import; retry must refuse and
    # preserve the alias, while an untouched pre-import no-cut stage still reclaims cleanly.
    pre_imp_parent = root / "nl-preimport-nocut"
    pre_imp_parent.mkdir(mode=0o700)
    pre_imp_target = pre_imp_parent / "target"
    pre_imp_gen = run(core, "mint").strip()
    pre_imp_stage = pre_imp_parent / f".muzaiten-restore-{pre_imp_gen}"
    pre_imp_stage.mkdir(mode=0o700)
    run(caller, pre_imp_stage, pre_imp_gen, "init-only", env=selected_env(pre_imp_stage, pre_imp_gen))
    pre_imp_gen_dir = pre_imp_stage / "data/generations" / pre_imp_gen
    pre_imp_stat = os.lstat(pre_imp_stage)
    pre_imp_owner = pre_imp_parent / ".muzaiten-restore.owner"
    pre_imp_owner_bytes = encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": pre_imp_stage.name,
        "dev": pre_imp_stat.st_dev,
        "ino": pre_imp_stat.st_ino,
        "target": pre_imp_target.name,
        "generation": pre_imp_gen,
        "operation": "op-preimport-alias",
    })
    # Older writer commits genre-alias set aftercrash older on the pre-import pair (stamp 1 -> 2).
    run(ctl, "genre-alias", "set", "aftercrash", "older", env=selected_env(pre_imp_stage, pre_imp_gen))
    assert {"alias": "aftercrash", "canonical": "older"} in alias_list(pre_imp_stage, pre_imp_gen)
    with sqlite3.connect(pre_imp_gen_dir / "core.sqlite") as db:
        assert db.execute("SELECT count(*) FROM ops_command").fetchone() == (0,)
        assert db.execute("SELECT count(*) FROM ops_pair_event").fetchone() == (0,)
        assert db.execute("SELECT max(serial) FROM ops_stamp").fetchone() == (2,)
        assert db.execute("SELECT count(*) FROM principal_trust WHERE basis='predecessor'").fetchone() == (0,)
    pre_imp_owner.write_bytes(pre_imp_owner_bytes)
    pre_imp_owner.chmod(0o600)
    before_pre_imp = snapshot_tree(pre_imp_parent)
    run(ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pre_imp_target, "op-preimport-alias", "--own-library", env=no_store_env, status=1, contains="post-restore writes")
    assert not pre_imp_target.exists()
    assert snapshot_tree(pre_imp_parent) == before_pre_imp
    pre_imp_owner.unlink()
    assert {"alias": "aftercrash", "canonical": "older"} in alias_list(pre_imp_stage, pre_imp_gen)

    # Positive control: untouched pre-import no-cut stage (stamp == 1, frontier == 0) reclaims cleanly.
    pre_clean_parent = root / "nl-preimport-nocut-clean"
    pre_clean_parent.mkdir(mode=0o700)
    pre_clean_target = pre_clean_parent / "target"
    pre_clean_gen = run(core, "mint").strip()
    pre_clean_stage = pre_clean_parent / f".muzaiten-restore-{pre_clean_gen}"
    pre_clean_stage.mkdir(mode=0o700)
    run(caller, pre_clean_stage, pre_clean_gen, "init-only", env=selected_env(pre_clean_stage, pre_clean_gen))
    pre_clean_stat = os.lstat(pre_clean_stage)
    pre_clean_owner = pre_clean_parent / ".muzaiten-restore.owner"
    pre_clean_owner.write_bytes(encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": pre_clean_stage.name,
        "dev": pre_clean_stat.st_dev,
        "ino": pre_clean_stat.st_ino,
        "target": pre_clean_target.name,
        "generation": pre_clean_gen,
        "operation": "op-preimport-clean",
    }))
    pre_clean_owner.chmod(0o600)
    pre_clean_done = json.loads(run(
        ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        pre_clean_target, "op-preimport-clean", "--own-library", env=no_store_env,
    ))
    assert not pre_clean_done["replayed"]
    assert pre_clean_target.is_dir() and not pre_clean_stage.exists() and not pre_clean_owner.exists()
    check_storage(pre_clean_target, "selected", status=0)

    # 35. First-initialization 0-byte SQLite DB + genuine 512-byte rollback journal (Core or History)
    # must reclaim cleanly instead of stranding fresh restore, while corrupt/garbage journals and
    # non-empty corrupt DBs remain refused.
    def make_preinit_journal(magic_bytes, initial_pages=0, page_count=0):
        hdr = bytearray(512)
        hdr[0:8] = magic_bytes
        hdr[8:12] = page_count.to_bytes(4, "big")
        hdr[12:16] = b"\x11\x22\x33\x44"
        hdr[16:20] = initial_pages.to_bytes(4, "big")
        hdr[20:24] = (512).to_bytes(4, "big")
        hdr[24:28] = (4096).to_bytes(4, "big")
        return bytes(hdr)

    sqlite_journal_magic = bytes([0xd9, 0xd5, 0x05, 0xf9, 0x20, 0xa1, 0x63, 0xd7])
    for label, which_db, j_magic, include_phase in (
        ("core-fdatasync-magic", "core", sqlite_journal_magic, True),
        ("core-pre-sync-zeros", "core", b"\x00" * 8, False),
        ("history-fdatasync-magic", "history", sqlite_journal_magic, True),
    ):
        pi_parent = root / f"nl-preinit-{label}"
        pi_parent.mkdir(mode=0o700)
        pi_target = pi_parent / "target"
        pi_gen = run(core, "mint").strip()
        pi_stage = pi_parent / f".muzaiten-restore-{pi_gen}"
        pi_gen_dir = pi_stage / "data/generations" / pi_gen
        if which_db == "core":
            pi_gen_dir.mkdir(parents=True, mode=0o700)
            for d in (pi_stage, pi_stage / "data", pi_stage / "data/generations", pi_gen_dir):
                d.chmod(0o700)
            pi_lock = pi_stage / "data/generations" / f"{pi_gen}.lock"
            pi_lock.write_bytes(b"")
            pi_lock.chmod(0o600)
            (pi_gen_dir / "core.sqlite").write_bytes(b"")
            (pi_gen_dir / "core.sqlite").chmod(0o600)
            bad_journal = pi_gen_dir / "core.sqlite-journal"
        else:
            pi_stage.mkdir(mode=0o700)
            run(caller, pi_stage, pi_gen, "init-only", env=selected_env(pi_stage, pi_gen))
            for f in ("core.sqlite.accepted", "history.sqlite.accepted",
                      "core.sqlite-wal", "core.sqlite-shm", "history.sqlite-wal", "history.sqlite-shm"):
                p = pi_gen_dir / f
                if p.exists():
                    p.unlink()
            with sqlite3.connect(pi_gen_dir / "core.sqlite") as db:
                db.execute("DELETE FROM ops_stamp")
                db.execute("DELETE FROM ops_pair_progress")
                db.commit()
            (pi_gen_dir / "core.sqlite").chmod(0o600)
            (pi_gen_dir / "history.sqlite").write_bytes(b"")
            (pi_gen_dir / "history.sqlite").chmod(0o600)
            bad_journal = pi_gen_dir / "history.sqlite-journal"
        pi_stat = os.lstat(pi_stage)
        pi_owner_doc = {
            "version": 1,
            "kind": "fresh-profile",
            "stage": pi_stage.name,
            "dev": pi_stat.st_dev,
            "ino": pi_stat.st_ino,
            "target": pi_target.name,
            "generation": pi_gen,
            "operation": f"op-pi-{label}",
        }
        if include_phase:
            pi_owner_doc["phase"] = "initializing"
        pi_owner = pi_parent / ".muzaiten-restore.owner"
        pi_owner.write_bytes(encode_cbor_value(pi_owner_doc))
        pi_owner.chmod(0o600)
        pi_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                  pi_target, f"op-pi-{label}", "--own-library"]

        # Negative control: garbage rollback journal next to 0-byte DB must refuse.
        bad_journal.write_bytes(b"not-a-sqlite-rollback-journal" + b"\x00" * 483)
        bad_journal.chmod(0o600)
        before_bad_pi = snapshot_tree(pi_parent)
        run(*pi_cmd, env=no_store_env, status=1, contains="cannot be verified disposable")
        assert not pi_target.exists() and snapshot_tree(pi_parent) == before_bad_pi

        # Genuine 512-byte SQLite pre-init rollback journal reclaims cleanly.
        bad_journal.write_bytes(make_preinit_journal(j_magic))
        bad_journal.chmod(0o600)
        pi_done = json.loads(run(*pi_cmd, env=no_store_env))
        assert not pi_done["replayed"]
        assert pi_target.is_dir() and not pi_stage.exists() and not pi_owner.exists()
        check_storage(pi_target, "selected", status=0)

    # 36. Genuine producer temporary files inside a fresh stage recover cleanly:
    # (a) 0600 history.sqlite.accepted.tmp / core.sqlite.accepted.tmp (while 0644 refuses);
    # (b) real mode-0644 SQLite super-journal core.sqlite-mj7F238792E containing the stage's
    #     NUL-terminated member journal paths (while synthetic/foreign/0664 -mj* refuses).
    wt_parent = root / "nl-witness-and-superjournal"
    wt_parent.mkdir(mode=0o700)
    wt_target = wt_parent / "target"
    wt_gen = run(core, "mint").strip()
    wt_stage = wt_parent / f".muzaiten-restore-{wt_gen}"
    wt_stage.mkdir(mode=0o700)
    run(caller, wt_stage, wt_gen, "init-only", env=selected_env(wt_stage, wt_gen))
    wt_gen_dir = wt_stage / "data/generations" / wt_gen
    wt_stat = os.lstat(wt_stage)
    wt_owner = wt_parent / ".muzaiten-restore.owner"
    wt_owner.write_bytes(encode_cbor_value({
        "version": 1,
        "kind": "fresh-profile",
        "stage": wt_stage.name,
        "dev": wt_stat.st_dev,
        "ino": wt_stat.st_ino,
        "target": wt_target.name,
        "generation": wt_gen,
        "operation": "op-wt-recover",
        "phase": "initializing",
    }))
    wt_owner.chmod(0o600)
    wt_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              wt_target, "op-wt-recover", "--own-library"]

    # Non-0600 witness temp refuses and keeps stage intact.
    wt_tmp = wt_gen_dir / "history.sqlite.accepted.tmp"
    wt_tmp.write_bytes(b"partial-witness\n")
    wt_tmp.chmod(0o644)
    before_wt_bad = snapshot_tree(wt_parent)
    run(*wt_cmd, env=no_store_env, status=1, contains="Unexpected file in interrupted restore staging directory")
    assert snapshot_tree(wt_parent) == before_wt_bad
    wt_tmp.chmod(0o600)

    # Synthetic/foreign/writable super-journals refuse and keep stage intact.
    wt_mj = wt_gen_dir / "core.sqlite-mj7F238792E"
    for bad_mj_bytes, bad_mj_mode in (
        (b"synthetic-not-journal-paths\x00", 0o644),
        (f"{root}/other/core.sqlite-journal\x00".encode(), 0o644),
        (f"{wt_gen_dir}/core.sqlite-journal\x00{wt_gen_dir}/history.sqlite-journal\x00".encode(), 0o664),
        (f"{wt_gen_dir}/core.sqlite-journal\x00{wt_gen_dir}/history.sqlite-journal\x00".encode(), 0o755),
    ):
        wt_mj.write_bytes(bad_mj_bytes)
        wt_mj.chmod(bad_mj_mode)
        before_mj_bad = snapshot_tree(wt_parent)
        run(*wt_cmd, env=no_store_env, status=1, contains="Unexpected file in interrupted restore staging directory")
        assert snapshot_tree(wt_parent) == before_mj_bad

    # Genuine mode-0644 SQLite super-journal for THIS exact stage + 0600 witness temp + member journals
    # in DELETE rollback mode recover cleanly on ordinary retry.
    for db_name in ("core.sqlite", "history.sqlite"):
        db_file = wt_gen_dir / db_name
        with sqlite3.connect(db_file) as db:
            assert db.execute("PRAGMA journal_mode=DELETE").fetchone() == ("delete",)
        db_file.chmod(0o600)
        for side in ("-wal", "-shm"):
            p = wt_gen_dir / (db_name + side)
            if p.exists():
                p.unlink()
    for member_j in ("core.sqlite-journal", "history.sqlite-journal"):
        jfile = wt_gen_dir / member_j
        jfile.write_bytes(make_preinit_journal(b"\x00" * 8))
        jfile.chmod(0o600)
    wt_mj.write_bytes(f"{wt_gen_dir}/core.sqlite-journal\x00{wt_gen_dir}/history.sqlite-journal\x00".encode())
    wt_mj.chmod(0o644)
    wt_done = json.loads(run(*wt_cmd, env=no_store_env))
    assert not wt_done["replayed"]
    assert wt_target.is_dir() and not wt_stage.exists() and not wt_owner.exists()
    check_storage(wt_target, "selected", status=0)

    # 37. Atomic metadata staging inside fresh restore: 0-byte/partial 0600
    # .checkpoint-restore.cbor.tmp or .staged-selected.cbor.tmp alongside durable stagedCut
    # recovers cleanly, while non-0600 temps, duplicate temp+final, or 0-byte final files refuse.
    for meta_label, remove_final, temp_rel, final_rel in (
        ("receipt-tmp", "checkpoint-restore.cbor", ".checkpoint-restore.cbor.tmp", "checkpoint-restore.cbor"),
        ("selected-tmp", "data/generations/selected.cbor", "data/generations/.staged-selected.cbor.tmp", "data/generations/selected.cbor"),
    ):
        mt_parent = root / f"nl-atomic-meta-{meta_label}"
        mt_parent.mkdir(mode=0o700)
        mt_target = mt_parent / "target"
        run(caller, "fresh-restore-phase", "interrupt", "before-publish",
            folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
            mt_target, f"op-mt-{meta_label}", env=no_store_env, status=-signal.SIGKILL)
        mt_owner = mt_parent / ".muzaiten-restore.owner"
        mt_stage = mt_parent / decode_cbor_map(mt_owner.read_bytes())["stage"]
        mt_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                  mt_target, f"op-mt-{meta_label}", "--own-library"]

        # Duplicate temp alongside existing final file refuses.
        mt_temp = mt_stage / temp_rel
        mt_temp.write_bytes(b"")
        mt_temp.chmod(0o600)
        before_dup = snapshot_tree(mt_parent)
        run(*mt_cmd, env=no_store_env, status=1)
        assert snapshot_tree(mt_parent) == before_dup

        # Remove final file (modeling kill during temp write before atomic rename).
        (mt_stage / remove_final).unlink()
        # Mode-0644 temp file refuses.
        mt_temp.chmod(0o644)
        before_mode = snapshot_tree(mt_parent)
        run(*mt_cmd, env=no_store_env, status=1, contains="Unexpected file in interrupted restore staging directory")
        assert snapshot_tree(mt_parent) == before_mode

        # Mode-0600 0-byte temp file recovers cleanly.
        mt_temp.chmod(0o600)
        mt_done = json.loads(run(*mt_cmd, env=no_store_env))
        assert not mt_done["replayed"]
        assert mt_target.is_dir() and not mt_stage.exists() and not mt_owner.exists()
        check_storage(mt_target, "selected", status=0)

    # 38. A valid restored Core database larger than 1 GiB must remain available to selected
    # --check-storage both when an idle WAL reader holds a read transaction (0-byte -wal +
    # 32 KiB -shm) and when a live WAL transaction has uncheckpointed frames beside -shm.
    big_prof = root / "nl-large-wal-reader"
    try:
        big_res = restore_pair(app_b, sum_b, big_prof, "op-big-wal")
        big_gen = big_res["installed"]["installation"]
        big_core = big_prof / "data/generations" / big_gen / "core.sqlite"
        with sqlite3.connect(big_core) as db:
            db.execute("PRAGMA synchronous=OFF")
            db.execute("PRAGMA journal_mode=MEMORY")
            db.execute("CREATE TABLE _pad(b BLOB)")
            db.executemany("INSERT INTO _pad VALUES(zeroblob(1048576))", [() for _ in range(1030)])
            db.execute("DROP TABLE _pad")
            db.commit()
            assert db.execute("PRAGMA journal_mode=WAL").fetchone() == ("wal",)
            db.execute("PRAGMA wal_checkpoint(TRUNCATE)").fetchall()
        big_core.chmod(0o600)
        assert big_core.stat().st_size > (1 << 30), big_core.stat().st_size
        for side in ("core.sqlite-wal", "core.sqlite-shm"):
            p = big_core.with_name(side)
            if p.exists():
                p.unlink()
        check_storage(big_prof, "selected", status=0)
        assert not big_core.with_name("core.sqlite-wal").exists()
        assert not big_core.with_name("core.sqlite-shm").exists()

        # Hold an idle WAL read transaction on core_meta (0-byte -wal + 32 KiB -shm).
        reader = subprocess.Popen(
            [sys.executable, "-c", """
import sqlite3, sys
conn = sqlite3.connect(sys.argv[1])
conn.execute("BEGIN")
assert conn.execute("SELECT local_generation FROM core_meta WHERE singleton=1").fetchone() is not None
print("ready", flush=True)
sys.stdin.readline()
conn.close()
""", str(big_core)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            assert reader.stdout.readline().strip() == "ready"
            wal_path = big_core.with_name("core.sqlite-wal")
            shm_path = big_core.with_name("core.sqlite-shm")
            assert wal_path.is_file() and wal_path.stat().st_size == 0
            assert shm_path.is_file() and shm_path.stat().st_size >= 32768
            check_storage(big_prof, "selected", status=0)
        finally:
            reader.stdin.write("\n")
            reader.stdin.flush()
            reader.communicate(timeout=15)
            assert reader.returncode == 0

        # Hold an uncheckpointed live WAL frame alongside -shm (non-empty -wal + 32 KiB -shm).
        wal_holder = subprocess.Popen(
            [sys.executable, "-c", """
import sqlite3, sys
conn = sqlite3.connect(sys.argv[1], isolation_level=None)
conn.execute("PRAGMA wal_autocheckpoint=0")
conn.execute("BEGIN IMMEDIATE")
conn.execute("UPDATE core_meta SET frontier=frontier+1 WHERE singleton=1")
conn.execute("COMMIT")
conn.execute("BEGIN IMMEDIATE")
conn.execute("UPDATE core_meta SET frontier=frontier-1 WHERE singleton=1")
conn.execute("COMMIT")
conn.execute("BEGIN")
assert conn.execute("SELECT local_generation FROM core_meta WHERE singleton=1").fetchone() is not None
print("ready", flush=True)
sys.stdin.readline()
conn.execute("COMMIT")
conn.close()
""", str(big_core)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            assert wal_holder.stdout.readline().strip() == "ready"
            wal_path = big_core.with_name("core.sqlite-wal")
            shm_path = big_core.with_name("core.sqlite-shm")
            assert wal_path.is_file() and wal_path.stat().st_size > 0
            assert shm_path.is_file() and shm_path.stat().st_size >= 32768
            check_storage(big_prof, "selected", status=0)
        finally:
            wal_holder.stdin.write("\n")
            wal_holder.stdin.flush()
            wal_holder.communicate(timeout=15)
            assert wal_holder.returncode == 0
    finally:
        shutil.rmtree(big_prof, ignore_errors=True)


with TemporaryDirectory(prefix="checkpoint-") as temporary:
    root = Path(temporary)
    fixture(root)
    if not landing:
        restored_cut(root)
        disclosed_listen_places(root)
        uncompactable(root)
        interrupted_first_root(root)
        concurrent_publishers(root)
        used_activation_and_reconciliation(root)
        non_legacy_selection_and_portable_listener(root)
