"""Exercise the actual isolated writer, domain commands and a fresh CLI reader."""

from contextlib import closing
import fcntl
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
import time


caller, core, ctl, codec = map(Path, sys.argv[1:5])
extra_args = sys.argv[5:]
landing = "--landing" in extra_args
app_bin = next((Path(os.path.abspath(arg)) for arg in extra_args if arg != "--landing"), ctl.with_name("muzaiten-runtime"))
RECORDING = "recording_00000000000000000000000001"
PORTABLE_LISTENER = "listener_00000000000000000000000001"


def run(*args, env=None, status=0, contains=None, input_bytes=None):
    result = subprocess.run(args, env=env, input=input_bytes, capture_output=True, timeout=35)
    assert result.returncode == status, (args, result)
    if contains:
        # A refusal under --json is an object on standard output.
        assert contains.encode() in (result.stdout if "--json" in args else result.stderr), (args, result)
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


def copied_folder(root):
    # File managers, cloud storage and "cp -r" set the default modes on a copy.
    folder = root / "copied-source"
    folder.mkdir(mode=0o700)
    app = Installation(root / "copied-profile", folder)
    app.write()
    app.call("append")
    saved = app.write()
    copy = root / "copied"
    shutil.copytree(folder, copy, symlinks=True)

    def modes(directory, file):
        for path in (copy, *copy.rglob("*")):
            if not path.is_symlink():
                path.chmod(directory if path.is_dir() else file)

    app.folder = copy
    absent = dict(os.environ, MUZAITEN_STATE_ROOT=str(root / "copied-absent"), MUZAITEN_STORE_GENERATION="unavailable")
    modes(0o755, 0o644)
    found, = json.loads(run(ctl, "checkpoint", "discover", copy, env=absent))["lineages"]
    assert found["current"] == "verified" and [entry["tip"] for entry in found["points"]] == [point(saved)], found
    assert app.verify(saved)["segments"] == saved["segments"]
    restored = restore_pair(app, saved, root / "copied-restored", "from-copy")
    assert restored["tip"] == point(saved)

    modes(0o775, 0o664)
    run(ctl, "checkpoint", "discover", copy, env=absent, status=1, contains="Other users can change the checkpoint directory")
    modes(0o755, 0o664)
    found, = json.loads(run(ctl, "checkpoint", "discover", copy, env=absent))["lineages"]
    assert found["current"] == "damaged" and "Other users can change" in found["issue"], found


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

    # A held runtime lock keeps its owner however old the file is and whatever it records.
    state_b = app_b.profile / "state"
    state_b.mkdir(mode=0o700, exist_ok=True)
    lock_b = state_b / "muzaiten.lock"
    lock_body = f"{os.getpid()}\nmuzaiten\nforeign-host.invalid\n"
    lock_b.write_text(lock_body)
    old_time = time.time() - 120
    os.utime(lock_b, (old_time, old_time))
    with lock_b.open() as owner:
        fcntl.flock(owner, fcntl.LOCK_EX)
        run(*base_act, "op-aged-lock", "--own-library", "--link-listeners", env=env_b,
            status=4, contains="active muzaiten instance")
        assert lock_b.is_file() and lock_b.read_text() == lock_body
        lock_b.unlink()

    # Confirmed --link-listeners activates a fresh generation, preserves prior, replays, and rejects stale confirmation.
    linked = json.loads(run(*base_act, "op-link", "--own-library", "--link-listeners", env=env_b))
    assert linked["reconciliation"] == "link" and linked["reconciled_listener"] == listener_a and not linked["replayed"]
    new_gen = linked["installed"]["installation"]
    assert new_gen != app_b.generation and (app_b.profile / "data/generations" / app_b.generation / "core.sqlite").is_file()
    assert json.loads(run(*base_act, "op-link", "--own-library", "--link-listeners", env=env_b)) == dict(linked, replayed=True)
    run(*base_act, "op-stale", "--own-library", "--link-listeners", env=env_b, status=1, contains="stale")
    linked_canon = run(core, app_b.profile, new_gen, "canonical", "same-listener", listener_b)
    assert f"member {listener_a}" in linked_canon and f"member {listener_b}" in linked_canon

    # Listens recorded by the library that stays in use remain its own. Listens from the checkpoint do not become so.
    def own_listens(generation):
        with sqlite3.connect(app_b.profile / "data/generations" / generation / "history.sqlite") as db:
            return db.execute("""SELECT t.public_id,s.event_id IS NOT NULL FROM history_timeline t
                LEFT JOIN history_runtime s ON s.event_id=t.public_id AND s.kind='native-snapshot'
                WHERE t.locally_recorded=1 ORDER BY t.public_id""").fetchall()
    prior_listens = own_listens(app_b.generation)
    assert prior_listens and all(held for _, held in prior_listens)
    assert own_listens(new_gen) == prior_listens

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
    value = decode_cbor(raw)
    assert isinstance(value, dict)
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

    def historical_writer_env(profile, selector):
        # A pre-projection writer leaves only its acknowledged database edit in the stage.
        return dict(selected_env(profile, selector), MZT_DISABLE_MMAP_PROJECTIONS="1")

    def initialize_staged_pair(stage, generation):
        run(caller, stage, generation, "init-only", env=historical_writer_env(stage, generation))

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
        demo = subprocess.run([str(app_bin), "--startup-probe"],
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
        run(ctl, "genre-alias", "set", "recovered", "value", env=historical_writer_env(fw_stage, "selected"))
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
        run(ctl, "genre-alias", "set", "prior", "value", env=historical_writer_env(nc_stage, nc_gen))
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
        run(ctl, "genre-alias", "set", "before-quarantine", "kept", env=historical_writer_env(fr_preq_stage, fr_preq_gen))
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
    initialize_staged_pair(pre_imp_stage, pre_imp_gen)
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
    run(ctl, "genre-alias", "set", "aftercrash", "older", env=historical_writer_env(pre_imp_stage, pre_imp_gen))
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
    initialize_staged_pair(pre_clean_stage, pre_clean_gen)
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
            initialize_staged_pair(pi_stage, pi_gen)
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
    initialize_staged_pair(wt_stage, wt_gen)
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

    # 39. Abandoned private restore staging reclaim: verify all five isolation and
    # durability scenarios under real SIGKILL interruptions and live contention:
    # (1) ordinary retry after abandoned staging, (2) multiple destinations sharing
    # a parent directory with per-destination ownership and fencing, (3) live
    # concurrent attempt refusal, (4) unrelated neighboring directories and symlink
    # safety, and (5) post-rename retry preserving the original receipt.
    # Scenario 1: ordinary retry after simulated SIGKILL before final rename.
    s1_parent = root / "fresh-reclaim-s1"
    s1_parent.mkdir(mode=0o700)
    s1_target = s1_parent / "ordinary-dest"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s1_target, "op-s1-ordinary", env=no_store_env, status=-signal.SIGKILL)
    assert not s1_target.exists()
    s1_owner = s1_parent / ".muzaiten-restore.owner"
    assert s1_owner.is_file()
    s1_stage = s1_parent / decode_cbor_map(s1_owner.read_bytes())["stage"]
    assert s1_stage.is_dir()
    s1_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
              s1_target, "op-s1-ordinary", "--own-library"]
    s1_recovered = json.loads(run(*s1_cmd, env=no_store_env))
    assert not s1_recovered["replayed"]
    assert s1_target.is_dir() and not s1_stage.exists() and not s1_owner.exists()
    check_storage(s1_target, "selected", status=0)

    # Scenario 2: multiple destinations sharing one parent directory reclaim ONLY
    # their own abandoned staging and never disturb sibling destinations' stages
    # or published profiles, while fencing per-target stages from external writers.
    s2_parent = root / "fresh-reclaim-s2-shared"
    s2_parent.mkdir(mode=0o700)
    s2_dest_a = s2_parent / "dest-a"
    s2_dest_b = s2_parent / "dest-b"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s2_dest_a, "op-s2-a", env=no_store_env, status=-signal.SIGKILL)
    assert not s2_dest_a.exists()
    s2_owner_a = s2_parent / ".muzaiten-restore.owner"
    assert s2_owner_a.is_file()
    s2_map_a = decode_cbor_map(s2_owner_a.read_bytes())
    assert s2_map_a["target"] == "dest-a"
    s2_stage_a = s2_parent / s2_map_a["stage"]
    assert s2_stage_a.is_dir()
    s2_owner_a_bytes = s2_owner_a.read_bytes()
    s2_stage_a_tree = snapshot_tree(s2_stage_a)

    # Interrupt dest-b in the same parent: must use a per-target owner slot and leave dest-a untouched.
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        s2_dest_b, "op-s2-b", env=no_store_env, status=-signal.SIGKILL)
    assert not s2_dest_b.exists()
    assert s2_owner_a.read_bytes() == s2_owner_a_bytes
    assert snapshot_tree(s2_stage_a) == s2_stage_a_tree
    s2_owner_b = s2_parent / f".muzaiten-restore.owner.{hashlib.sha256(b'dest-b').hexdigest()[:32]}"
    assert s2_owner_b.is_file()
    s2_map_b = decode_cbor_map(s2_owner_b.read_bytes())
    assert s2_map_b["target"] == "dest-b"
    s2_stage_b = s2_parent / s2_map_b["stage"]
    s2_gen_b = s2_map_b["generation"]
    assert s2_stage_b.is_dir() and s2_stage_b != s2_stage_a

    # Per-target staged directory must also be fenced from external writers and storage checks.
    s2_stage_b_env = selected_env(s2_stage_b, "selected")
    s2_chk = subprocess.run([str(app_bin), "--check-storage"], env=s2_stage_b_env, capture_output=True, timeout=35)
    assert s2_chk.returncode == 2 and b"unpublished fresh restore stage" in (s2_chk.stdout + s2_chk.stderr)
    run(caller, s2_stage_b, s2_gen_b, "append", env=selected_env(s2_stage_b, s2_gen_b),
        status=1, contains="unpublished fresh restore stage")

    # Retry dest-b: reclaims ONLY dest-b's stage/owner and leaves dest-a's stage/owner untouched.
    s2_cmd_b = [ctl, "checkpoint", "restore", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
                s2_dest_b, "op-s2-b", "--own-library"]
    s2_pub_b = json.loads(run(*s2_cmd_b, env=no_store_env))
    assert not s2_pub_b["replayed"]
    assert s2_dest_b.is_dir() and not s2_stage_b.exists() and not s2_owner_b.exists()
    assert s2_owner_a.read_bytes() == s2_owner_a_bytes
    assert snapshot_tree(s2_stage_a) == s2_stage_a_tree
    check_storage(s2_dest_b, "selected", status=0)

    # Replay dest-b while dest-a still has an abandoned stage: preserves both dest-b receipt and dest-a stage.
    s2_b_receipt = (s2_dest_b / "checkpoint-restore.cbor").read_bytes()
    s2_b_tree = snapshot_tree(s2_dest_b)
    assert json.loads(run(*s2_cmd_b, env=no_store_env)) == dict(s2_pub_b, replayed=True)
    assert (s2_dest_b / "checkpoint-restore.cbor").read_bytes() == s2_b_receipt
    assert s2_owner_a.read_bytes() == s2_owner_a_bytes
    assert snapshot_tree(s2_stage_a) == s2_stage_a_tree

    # Now retry dest-a: reclaims ONLY dest-a's stage/owner and leaves published dest-b untouched.
    s2_cmd_a = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                s2_dest_a, "op-s2-a", "--own-library"]
    s2_pub_a = json.loads(run(*s2_cmd_a, env=no_store_env))
    assert not s2_pub_a["replayed"]
    assert s2_dest_a.is_dir() and not s2_stage_a.exists() and not s2_owner_a.exists()
    assert snapshot_tree(s2_dest_b) == s2_b_tree
    check_storage(s2_dest_a, "selected", status=0)

    # Scenario 3: live concurrent restore attempt must NOT be reclaimed; concurrent callers
    # for the same destination or a sibling destination fail with exit 4 (Busy).
    s3_parent = root / "fresh-reclaim-s3-live"
    s3_parent.mkdir(mode=0o700)
    s3_dest = s3_parent / "live-dest"
    s3_sibling = s3_parent / "sibling-dest"
    with subprocess.Popen(
        [caller, "fresh-restore-phase", "pause", "before-publish",
         folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
         s3_dest, "op-s3-live"],
        env=no_store_env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
    ) as live_restore:
        try:
            assert select.select([live_restore.stdout], [], [], 20)[0]
            assert live_restore.stdout.readline() == b"paused\n"
            s3_owner = s3_parent / ".muzaiten-restore.owner"
            assert s3_owner.is_file()
            s3_stage = s3_parent / decode_cbor_map(s3_owner.read_bytes())["stage"]
            assert s3_stage.is_dir()
            before_s3 = snapshot_tree(s3_parent)

            run(ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                s3_dest, "op-s3-live", "--own-library", env=no_store_env, status=4, contains="busy")
            run(ctl, "checkpoint", "restore", folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
                s3_sibling, "op-s3-sibling", "--own-library", env=no_store_env, status=4, contains="busy")
            assert snapshot_tree(s3_parent) == before_s3
            assert s3_stage.is_dir() and s3_owner.is_file()

            live_restore.stdin.write(b"\n")
            live_restore.stdin.flush()
            out, err = live_restore.communicate(timeout=35)
            assert live_restore.returncode == 0, (out, err)
            s3_outcome = json.loads(out.decode())
            assert not s3_outcome["replayed"]
        finally:
            if live_restore.poll() is None:
                live_restore.kill()
                live_restore.communicate(timeout=15)
    assert s3_dest.is_dir() and not s3_sibling.exists() and not (s3_parent / ".muzaiten-restore.owner").exists()
    check_storage(s3_dest, "selected", status=0)

    # Scenario 4: unrelated neighboring directories (ordinary, dot-prefixed, and symlinked)
    # stay untouched across abandoned staging reclaim, and symlinked stages are refused
    # without following or modifying their targets.
    s4_parent = root / "fresh-reclaim-s4-neighbors"
    s4_parent.mkdir(mode=0o700)
    s4_outside = root / "fresh-reclaim-s4-outside"
    s4_outside.mkdir(mode=0o700)
    (s4_outside / "secret.txt").write_bytes(b"outside-secret-untouched")
    s4_plain_neighbor = s4_parent / "unrelated-neighbor"
    s4_plain_neighbor.mkdir(mode=0o755)
    (s4_plain_neighbor / "note.txt").write_bytes(b"keep-plain-neighbor")
    s4_dot_neighbor = s4_parent / ".muzaiten-restore-unrelated"
    s4_dot_neighbor.mkdir(mode=0o700)
    (s4_dot_neighbor / "keep.dat").write_bytes(b"keep-dot-neighbor")
    s4_link_neighbor = s4_parent / ".muzaiten-restore-link"
    s4_link_neighbor.symlink_to(s4_outside)

    s4_plain_snap = snapshot_tree(s4_plain_neighbor)
    s4_dot_snap = snapshot_tree(s4_dot_neighbor)
    s4_outside_snap = snapshot_tree(s4_outside)

    s4_target = s4_parent / "dest-clean"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s4_target, "op-s4-clean", env=no_store_env, status=-signal.SIGKILL)
    s4_clean = json.loads(run(
        ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s4_target, "op-s4-clean", "--own-library", env=no_store_env,
    ))
    assert not s4_clean["replayed"] and s4_target.is_dir()
    assert snapshot_tree(s4_plain_neighbor) == s4_plain_snap
    assert snapshot_tree(s4_dot_neighbor) == s4_dot_snap
    assert s4_link_neighbor.is_symlink() and os.readlink(s4_link_neighbor) == str(s4_outside)
    assert snapshot_tree(s4_outside) == s4_outside_snap

    # Symlink replacing an abandoned staging directory or nested directory must refuse without following.
    s4_sym_target = s4_parent / "dest-symlink-guard"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s4_sym_target, "op-s4-sym", env=no_store_env, status=-signal.SIGKILL)
    s4_sym_owner = s4_parent / ".muzaiten-restore.owner"
    s4_sym_stage = s4_parent / decode_cbor_map(s4_sym_owner.read_bytes())["stage"]
    s4_sym_backup = root / "fresh-reclaim-s4-stage-backup"
    s4_sym_stage.rename(s4_sym_backup)
    s4_sym_stage.symlink_to(s4_outside)
    run(ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s4_sym_target, "op-s4-sym", "--own-library", env=no_store_env, status=1)
    assert not s4_sym_target.exists()
    assert s4_sym_stage.is_symlink() and snapshot_tree(s4_outside) == s4_outside_snap
    s4_sym_stage.unlink()
    s4_sym_backup.rename(s4_sym_stage)
    s4_state_dir = s4_sym_stage / "state"
    s4_state_dir.rmdir()
    s4_state_dir.symlink_to(s4_outside)
    run(ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s4_sym_target, "op-s4-sym", "--own-library", env=no_store_env, status=1)
    assert not s4_sym_target.exists()
    assert s4_state_dir.is_symlink() and snapshot_tree(s4_outside) == s4_outside_snap
    s4_state_dir.unlink()
    s4_state_dir.mkdir(mode=0o700)
    s4_sym_done = json.loads(run(
        ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s4_sym_target, "op-s4-sym", "--own-library", env=no_store_env,
    ))
    assert not s4_sym_done["replayed"] and s4_sym_target.is_dir()
    assert snapshot_tree(s4_outside) == s4_outside_snap

    # Scenario 5: post-rename retry preserves the original receipt (both after normal
    # completion and after SIGKILL right after renameat2 before owner cleanup, in both
    # primary and per-target owner slots).
    s5_parent = root / "fresh-reclaim-s5-post-rename"
    s5_parent.mkdir(mode=0o700)
    s5_primary = s5_parent / "post-primary"
    run(caller, "fresh-restore-phase", "interrupt", "after-publish-before-owner-clear",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s5_primary, "op-s5-primary", env=no_store_env, status=-signal.SIGKILL)
    assert s5_primary.is_dir()
    s5_primary_owner = s5_parent / ".muzaiten-restore.owner"
    assert s5_primary_owner.is_file()
    s5_primary_receipt_bytes = (s5_primary / "checkpoint-restore.cbor").read_bytes()
    s5_primary_receipt_map = decode_cbor_map(s5_primary_receipt_bytes)

    s5_primary_cmd = [ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
                      s5_primary, "op-s5-primary", "--own-library"]
    s5_primary_replayed = json.loads(run(*s5_primary_cmd, env=no_store_env))
    assert s5_primary_replayed["replayed"] is True
    assert s5_primary_replayed["installed"]["installation"] == s5_primary_receipt_map["installed"][0]
    assert (s5_primary / "checkpoint-restore.cbor").read_bytes() == s5_primary_receipt_bytes
    assert not s5_primary_owner.exists()
    check_storage(s5_primary, "selected", status=0)

    # Also verify post-rename crash in a scoped per-target owner slot while another
    # destination holds the primary owner slot.
    s5_other = s5_parent / "other-abandoned"
    run(caller, "fresh-restore-phase", "interrupt", "before-publish",
        folder_b, *lineage(sum_b), tip_b["generation"], tip_b["sha256"],
        s5_other, "op-s5-other", env=no_store_env, status=-signal.SIGKILL)
    s5_other_owner = s5_parent / ".muzaiten-restore.owner"
    s5_other_owner_bytes = s5_other_owner.read_bytes()
    s5_other_stage = s5_parent / decode_cbor_map(s5_other_owner_bytes)["stage"]
    s5_other_stage_tree = snapshot_tree(s5_other_stage)

    s5_scoped = s5_parent / "post-scoped"
    run(caller, "fresh-restore-phase", "interrupt", "after-publish-before-owner-clear",
        folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s5_scoped, "op-s5-scoped", env=no_store_env, status=-signal.SIGKILL)
    assert s5_scoped.is_dir()
    s5_scoped_owner = s5_parent / f".muzaiten-restore.owner.{hashlib.sha256(b'post-scoped').hexdigest()[:32]}"
    assert s5_scoped_owner.is_file()
    s5_scoped_receipt_bytes = (s5_scoped / "checkpoint-restore.cbor").read_bytes()
    s5_scoped_receipt_map = decode_cbor_map(s5_scoped_receipt_bytes)

    s5_scoped_replayed = json.loads(run(
        ctl, "checkpoint", "restore", folder_a, *lineage(sum_a), tip_a["generation"], tip_a["sha256"],
        s5_scoped, "op-s5-scoped", "--own-library", env=no_store_env,
    ))
    assert s5_scoped_replayed["replayed"] is True
    assert s5_scoped_replayed["installed"]["installation"] == s5_scoped_receipt_map["installed"][0]
    assert (s5_scoped / "checkpoint-restore.cbor").read_bytes() == s5_scoped_receipt_bytes
    assert not s5_scoped_owner.exists()
    assert s5_other_owner.read_bytes() == s5_other_owner_bytes
    assert snapshot_tree(s5_other_stage) == s5_other_stage_tree
    check_storage(s5_scoped, "selected", status=0)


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
        {"header": {"format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
        {"header": {"format": "mzt", "version": 1, "draft": 6, "profile": "private", "kind": "playlist",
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
        {"header": {"format": "mzt", "version": 1, "draft": 6, "profile": "private", "kind": "queue",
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
        {"header": {"format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
        {"header": {"format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
            "draft": 6,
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
            "draft": 6,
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
        {"format": "mzt", "version": 1, "draft": 6, "profile": "private", "kind": "playlist",
         "playlist": playlist_id, "revision": rev_2, "name": "Full MZT proposal",
         "origin": "origin_00000000000000000000000001", "history": "full", "sources": [src_a]},
        [rec_row, *full_controls],
    )
    f43_mzt_empty = make_mzt(
        "f43-mzt-empty",
        {"format": "mzt", "version": 1, "draft": 6, "profile": "private", "kind": "playlist",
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
                "format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
                "format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
            "format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
        assert sorted(p[2] for p in src_passages) == ["first", "second"], (order_name, src_passages)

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
            "format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
        "format": "mlb", "version": 1, "draft": 6, "profile": "private",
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
            "format": "mlb", "version": 1, "draft": 6, "profile": "private",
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


def bounded_memory_used_preview_and_activation(root):
    # Small multi-segment checkpoint (with a disclosed listen repeated across
    # segments plus shared and source-only listens) evaluated against both a
    # small and a large prior History verifies exact listen/listener counts
    # without unbounded memory growth proportional to prior History size.
    src_folder = root / "bounded-preview-src-ckpt"
    src_folder.mkdir(mode=0o700)
    src = Installation(root / "bounded-preview-src", src_folder)
    seed_rows = src.dump(src.write())
    sample_listen = next(row for row in records(seed_rows, "listen") if "occurrence" in row)
    ext_history_id = sample_listen["history"]
    ext_listener_id = next(row["listener"] for row in records(seed_rows, "history") if row["id"] == ext_history_id)
    local_listener_id = run(core, src.profile, src.generation, "meta").split()[1]
    assert local_listener_id != ext_listener_id

    disclosed_id = "listen_00000000000000000000000088"
    withheld_body = dict(sample_listen, id=disclosed_id, occurrence={"$withheld": "private"})
    disclosed_body = dict(sample_listen, id=disclosed_id)
    src.call("observe-listen", "bounded-withhold", json.dumps(withheld_body))

    # Copy the profile before adding source-only changes so both prior stores
    # share the 3 baseline listens (1 native on local_listener + 2 on ext_listener).
    small_prior = root / "bounded-prior-small"
    large_prior = root / "bounded-prior-large"
    shutil.copytree(src.profile, small_prior)
    shutil.copytree(src.profile, large_prior)

    # Publish a 2-segment source checkpoint where disclosed_id appears in both
    # segments and one extra native listen exists only in the source checkpoint.
    ckpt_dir = root / "bounded-src-chain"
    ckpt_dir.mkdir(mode=0o700)
    src.folder = ckpt_dir
    cut1 = src.write()
    src.call("observe-listen", "bounded-disclose", json.dumps(disclosed_body))
    src.call("append")
    cut2 = src.write()
    assert len(cut2["segments"]) == 2
    tip = point(cut2)

    # Seed 100 listens into small_prior and 40,000 listens into large_prior.
    run(caller, small_prior, src.generation, "scale", "100")
    run(caller, large_prior, src.generation, "scale", "40000")

    def preview_with_rusage(target_profile):
        env = dict(os.environ, MUZAITEN_STATE_ROOT=str(target_profile))
        cmd = [
            str(ctl), "checkpoint", "preview", str(ckpt_dir), *lineage(cut2),
            tip["generation"], tip["sha256"], str(target_profile),
            "--prior-generation", src.generation,
        ]
        # Spawn through a fresh tiny Python process so the long-lived test
        # runner's own RSS never masks the child's Linux wait4 rusage.
        helper = (
            "import json, os, subprocess, sys\n"
            "p = subprocess.Popen(sys.argv[1:], stdout=subprocess.PIPE, stderr=subprocess.PIPE)\n"
            "out = p.stdout.read()\n"
            "err = p.stderr.read()\n"
            "p.stdout.close(); p.stderr.close()\n"
            "_, st, ru = os.wait4(p.pid, 0)\n"
            "if not (os.WIFEXITED(st) and os.WEXITSTATUS(st) == 0) or err:\n"
            "    sys.stderr.buffer.write(err)\n"
            "    sys.exit(os.WEXITSTATUS(st) if os.WIFEXITED(st) else 1)\n"
            "print(json.dumps({'maxrss_kib': ru.ru_maxrss, 'minflt': ru.ru_minflt, 'preview': json.loads(out.decode())}))\n"
        )
        measured = subprocess.run(
            [sys.executable, "-c", helper, *cmd],
            env=env, capture_output=True, timeout=60,
        )
        assert measured.returncode == 0 and not measured.stderr, (cmd, measured)
        payload = json.loads(measured.stdout.decode())
        return payload["preview"], payload["maxrss_kib"], payload["minflt"]

    small_preview, small_rss_kib, small_minflt = preview_with_rusage(small_prior)
    large_preview, large_rss_kib, large_minflt = preview_with_rusage(large_prior)

    for label, preview, extra_prior in (
        ("small", small_preview, 100),
        ("large", large_preview, 40000),
    ):
        assert preview["listens"]["prior"] == 3 + extra_prior, (label, preview)
        assert preview["listens"]["source"] == 4, (label, preview)
        assert preview["listens"]["merged"] == 3 + extra_prior + 1, (label, preview)
        local_by_id = {entry["listener"]: entry["listens"] for entry in preview["local_listeners"]}
        src_by_id = {entry["listener"]: entry["listens"] for entry in preview["source_listeners"]}
        assert local_by_id[local_listener_id] == 1 + extra_prior, (label, local_by_id)
        assert local_by_id[ext_listener_id] == 2, (label, local_by_id)
        assert src_by_id[local_listener_id] == 2, (label, src_by_id)
        assert src_by_id[ext_listener_id] == 2, (label, src_by_id)

    rss_delta_kib = large_rss_kib - small_rss_kib
    minflt_delta = large_minflt - small_minflt
    print(
        f"bounded_preview_usage small_rss_kib={small_rss_kib} large_rss_kib={large_rss_kib} "
        f"rss_delta_kib={rss_delta_kib} small_minflt={small_minflt} large_minflt={large_minflt} "
        f"minflt_delta={minflt_delta}",
        flush=True,
    )
    assert small_rss_kib < 128 * 1024, f"Unexpectedly large baseline preview RSS: {small_rss_kib} KiB"
    assert rss_delta_kib < 24 * 1024, f"Preview RSS grew unboundedly with prior History: {rss_delta_kib} KiB"
    assert minflt_delta < 1200, f"Preview anonymous heap faults grew with prior History: {minflt_delta}"

    # Activation on the large prior History also evaluates the same preview path
    # and produces the exact merged listen count.
    large_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(large_prior))
    act_result = subprocess.run(
        [
            str(ctl), "checkpoint", "activate", str(ckpt_dir), *lineage(cut2),
            tip["generation"], tip["sha256"], str(large_prior), src.generation,
            "op-bounded-large", "--own-library",
        ],
        env=large_env, capture_output=True, timeout=120,
    )
    assert act_result.returncode == 0 and not act_result.stderr, act_result
    activated = json.loads(act_result.stdout.decode())
    new_gen = activated["installed"]["installation"]
    with closing(sqlite3.connect(large_prior / "data" / "generations" / new_gen / "history.sqlite")) as hdb:
        assert hdb.execute("SELECT count(*) FROM history_listen").fetchone()[0] == 40004


def publication_segment_mutation_refused(root):
    # Mutating or replacing the staged or newly linked segment during
    # BeforeSegment, SegmentDurable, BeforeManifest, or ManifestVisible must
    # refuse publication and leave the preceding verified point discoverable.
    for phase_name, phase_num, mutation, expected_err in (
        ("before-segment-replace-identical", "1", "replace-identical", b"replaced before publication"),
        ("before-segment-mutate-inplace", "1", "stage-inplace", b"changed during publication"),
        ("segment-durable-inplace", "2", "inplace", b"changed during publication"),
        ("before-manifest-replace", "3", "replace", b"changed during publication"),
        ("manifest-visible-inplace", "4", "inplace", b"changed during publication"),
    ):
        folder = root / f"pub-mut-{phase_name}"
        folder.mkdir(mode=0o700)
        app = Installation(root / f"pub-mut-prof-{phase_name}", folder)
        first = app.write()
        ns = app.directory(first)
        first_seg = point(first)["generation"] + ".mlb"
        app.call("append")

        with subprocess.Popen(
            [str(caller), str(app.profile), app.generation, "pause", str(folder), phase_num],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        ) as proc:
            try:
                assert select.select([proc.stdout], [], [], 15)[0] and proc.stdout.readline() == b"paused\n"
                if phase_num == "1":
                    pending_dir = ns / ".checkpoint-pending-v1"
                    staged_files = list(pending_dir.glob(".mdm-stage-*"))
                    assert len(staged_files) == 1, (phase_name, staged_files)
                    target = staged_files[0]
                    if mutation == "replace-identical":
                        raw = target.read_bytes()
                        replacement = pending_dir / ".replacement-stage"
                        replacement.write_bytes(raw)
                        replacement.chmod(0o600)
                        os.replace(replacement, target)
                    else:
                        st = target.stat()
                        raw = bytearray(target.read_bytes())
                        raw[len(raw) // 2] ^= 0xFF
                        target.write_bytes(bytes(raw))
                        os.utime(target, ns=(st.st_atime_ns, st.st_mtime_ns))
                else:
                    new_segments = [p for p in ns.glob("generation_*.mlb") if p.name != first_seg]
                    assert len(new_segments) == 1, (phase_name, new_segments)
                    target = new_segments[0]
                    if mutation == "inplace":
                        st = target.stat()
                        raw = bytearray(target.read_bytes())
                        raw[len(raw) // 2] ^= 0xFF
                        target.write_bytes(bytes(raw))
                        os.utime(target, ns=(st.st_atime_ns, st.st_mtime_ns))
                    else:
                        raw = bytearray(target.read_bytes())
                        raw[len(raw) // 2] ^= 0xFF
                        replacement = target.with_suffix(".replaced")
                        replacement.write_bytes(bytes(raw))
                        replacement.chmod(0o600)
                        os.replace(replacement, target)
                proc.stdin.write(b"\n")
                proc.stdin.flush()
                _, err = proc.communicate(timeout=30)
                assert proc.returncode != 0, (phase_name, err)
                assert expected_err in err, (phase_name, err)
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate(timeout=15)

        absent = root / f"pub-mut-absent-{phase_name}"
        disc_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(absent), MUZAITEN_STORE_GENERATION="unavailable")
        report = json.loads(run(ctl, "checkpoint", "discover", folder, env=disc_env))
        found, = report["lineages"]
        recovered, = found["points"]
        assert recovered["tip"] == point(first), (phase_name, found)
        if phase_num in ("1", "2", "3"):
            assert found["current"] == "verified" and recovered["kind"] == "current", (phase_name, found)
        else:
            assert found["current"] == "damaged" and recovered["kind"] == "retained", (phase_name, found)


def draft4_stored_headers_migration_and_checkpoint_advance(root):
    # v31 stores holding Draft 4 playlist.header and ops_portable_proposal.header
    # must succeed on read-only checkpoint advance, migrate both to Draft 5 on writable open
    # (schema 32), and keep external Draft 4 .mzt imports strictly refused with DRAFT-MISMATCH.
    folder = root / "draft4-headers-ckpt"
    folder.mkdir(mode=0o700)
    app = Installation(root / "draft4-headers-prof", folder)

    rec_id = RECORDING
    pl_id = "playlist_00000000000000000000000042"
    occ_a = "occurrence_00000000000000000000000042"
    occ_b = "occurrence_00000000000000000000000043"
    rev_a = "revision_00000000000000000000000042"
    rev_b = "revision_00000000000000000000000043"
    base_rev = "revision_00000000000000000000000099"
    origin_a = "origin_00000000000000000000000042"
    origin_b = "origin_00000000000000000000000043"

    def encode_doc(path, verb, rows):
        payload = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rows).encode()
        run(caller, path, "unused", verb, input_bytes=payload)
        return path

    mzt_a = encode_doc(root / "draft4-mig-a.mzt", "encode-mzt", [
        {"header": {
            "format": "mzt", "version": 1, "draft": 6, "profile": "private",
            "playlist": pl_id, "kind": "playlist", "revision": rev_a,
            "name": "Draft 4 migration playlist", "origin": origin_a,
        }},
        {"recording": {"id": rec_id, "title": "Seed"}},
        {"occurrence": {"id": occ_a, "recording": rec_id, "status": "resolved", "display": {"title": "Seed"}}},
    ])
    mzt_b = encode_doc(root / "draft4-mig-b.mzt", "encode-mzt", [
        {"header": {
            "format": "mzt", "version": 1, "draft": 6, "profile": "private",
            "playlist": pl_id, "kind": "playlist", "revision": rev_b, "base_revision": base_rev,
            "name": "Competing proposal", "origin": origin_b,
        }},
        {"recording": {"id": rec_id, "title": "Seed"}},
        {"occurrence": {"id": occ_b, "recording": rec_id, "status": "resolved", "display": {"title": "Seed"}}},
    ])
    run(codec, mzt_a, "--profile", "muzaiten")
    run(codec, mzt_b, "--profile", "muzaiten")
    assert json.loads(run(ctl, "--json", "import", mzt_a, env=app.env))["playlists"] == 1
    assert json.loads(run(ctl, "--json", "import", mzt_b, env=app.env))["proposals"] == 1

    core_db = app.profile / "data" / "generations" / app.generation / "core.sqlite"
    with closing(sqlite3.connect(core_db)) as db:
        with db:
            pl_rows = db.execute("SELECT playlist_rid, header FROM playlist").fetchall()
            assert pl_rows
            for rid, raw in pl_rows:
                hdr = decode_cbor(raw)
                hdr["draft"] = 4
                db.execute("UPDATE playlist SET header=? WHERE playlist_rid=?", (encode_cbor_value(hdr), rid))
            prop_rows = db.execute("SELECT playlist_rid, digest, header FROM ops_portable_proposal").fetchall()
            assert prop_rows
            for rid, dig, raw in prop_rows:
                hdr = decode_cbor(raw)
                hdr["draft"] = 5
                db.execute(
                    "UPDATE ops_portable_proposal SET header=? WHERE playlist_rid=? AND digest=?",
                    (encode_cbor_value(hdr), rid, dig),
                )
            db.execute("DROP TABLE IF EXISTS ops_retired_listing_owner")
            for index in ("ops_track_owner_release", "occurrence_recording", "occurrence_bound",
                          "ops_rating_act_recording",
                          "ops_binding_restore_target", "ops_binding_restore_recording"):
                db.execute(f"DROP INDEX IF EXISTS {index}")
            db.execute("DROP TABLE IF EXISTS ops_observation_identity_conversion")
            db.execute("DROP TABLE IF EXISTS ops_observation_identity_v29_retired")
            db.execute("DROP TABLE IF EXISTS ops_artwork_index")
            db.execute("PRAGMA user_version=31")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")

    # Read-only checkpoint advance on the un-upgraded v31 store succeeds and writes Draft 6 headers.
    first = app.write()
    assert first["published"] and len(first["segments"]) == 1
    assert app.verify(first)["segments"] == first["segments"]
    dumped = app.dump(first)
    prop_headers = [
        r["ext"]["value"]["body"] for r in dumped
        if "ext" in r and r["ext"]["kind"] == "org.muzaiten.recovery-portable-order-proposal/1"
        and r["ext"]["value"].get("record") == "header"
    ]
    assert prop_headers and all(h["draft"] == 6 for h in prop_headers), prop_headers

    # Writable open upgrades schema 31 -> 35 and rewrites stored Draft 4 & Draft 5 headers to Draft 6.
    app.call("append")
    with closing(sqlite3.connect(f"{core_db.as_uri()}?mode=ro", uri=True)) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (35,)
        for (raw,) in db.execute("SELECT header FROM playlist").fetchall():
            assert decode_cbor(raw)["draft"] == 6
        for (raw,) in db.execute("SELECT header FROM ops_portable_proposal").fetchall():
            assert decode_cbor(raw)["draft"] == 6

    second = app.write()
    assert second["published"] and len(second["segments"]) == 2
    assert app.verify(second)["segments"] == second["segments"]

    # External incoming Draft 4 .mzt files remain strictly refused with DRAFT-MISMATCH.
    ext_draft4 = encode_doc(root / "external-draft4.mzt", "encode-mzt", [
        {"header": {
            "format": "mzt", "version": 1, "draft": 4, "profile": "private",
            "playlist": "playlist_00000000000000000000000044", "kind": "playlist",
            "revision": "revision_00000000000000000000000044",
            "name": "External Draft 4", "origin": origin_a,
        }},
        {"recording": {"id": rec_id, "title": "Seed"}},
        {"occurrence": {"id": "occurrence_00000000000000000000000044", "recording": rec_id,
                        "status": "resolved", "display": {"title": "Seed"}}},
    ])
    refused = run(ctl, "--json", "import", ext_draft4, env=app.env, status=1)
    assert "DRAFT-MISMATCH" in refused or "DRAFT-MISMATCH" in str(refused), refused


def prior_draft_recovery_checkpoint_rollover(root):
    # When a recovery namespace's current.cbor points to a Draft 4 segment,
    # compact refuses cleanly, discovery/restore keep refusing DRAFT-MISMATCH, and
    # advance/rollover retain the prior Draft 4 manifest+segment untouched on disk
    # while publishing a fresh standalone Draft 5 root.
    for verb in ("advance", "rollover"):
        folder = root / f"draft4-ckpt-{verb}"
        folder.mkdir(mode=0o700)
        app = Installation(root / f"draft4-ckpt-prof-{verb}", folder)
        first = app.write()
        assert first["published"] and len(first["segments"]) == 1

        ns = app.directory(first)
        old_seg = point(first)
        old_seg_path = app.files(first)[0]
        rows = [r for r in app.dump(first) if "trailer" not in r]
        assert rows[0]["header"]["draft"] == 6
        rows[0]["header"]["draft"] = 5
        payload = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rows).encode()
        draft4_sha = run(caller, old_seg_path, "unused", "encode-mlb", input_bytes=payload).strip()
        manifest_path = ns / "current.cbor"
        manifest_bytes = manifest_path.read_bytes().replace(
            bytes.fromhex(old_seg["sha256"]), bytes.fromhex(draft4_sha)
        )
        manifest_path.write_bytes(manifest_bytes)
        draft4_seg_bytes = old_seg_path.read_bytes()

        # Compact refuses incompatible-draft recovery checkpoints with a clear message.
        app.write("compact", status=1, contains="incompatible draft format")

        # Discovery and restore strictly refuse Draft 4 recovery backups.
        absent = root / f"draft4-ckpt-absent-{verb}"
        no_prof = dict(os.environ, MUZAITEN_STATE_ROOT=str(absent), MUZAITEN_STORE_GENERATION="unavailable")
        disc = json.loads(run(ctl, "checkpoint", "discover", folder, env=no_prof))
        found, = disc["lineages"]
        assert found["current"] == "damaged" and "DRAFT-MISMATCH" in found["issue"], found
        assert found["points"] == [], found
        restore_dest = root / f"draft4-ckpt-restore-{verb}"
        run(
            ctl, "checkpoint", "restore", folder, *lineage(first),
            old_seg["generation"], draft4_sha, restore_dest, f"op-draft4-{verb}", "--own-library",
            env=no_prof, status=1, contains="did not verify",
        )

        # Advance / rollover cleanly rolls over to a fresh standalone Draft 5 root
        # while retaining the old Draft 4 manifest and segment intact on disk.
        if verb == "advance":
            fresh = app.write("advance")
            assert fresh["published"] and len(fresh["segments"]) == 1, fresh
        else:
            assert app.call("rollover", folder).strip() == "published 1"
            fresh = app.verify(first)
            assert len(fresh["segments"]) == 1, fresh
        assert point(fresh)["generation"] != old_seg["generation"]
        assert app.verify(fresh)["segments"] == fresh["segments"]
        fresh_rows = app.dump(fresh)
        assert records(fresh_rows, "header")[0]["draft"] == 6
        assert old_seg_path.read_bytes() == draft4_seg_bytes
        retained_manifest = ns / (old_seg["generation"] + ".cbor")
        assert retained_manifest.exists() and retained_manifest.read_bytes() == manifest_bytes

        # Post-rollover discovery sees only the fresh Draft 5 lineage as verified.
        disc_after = json.loads(run(ctl, "checkpoint", "discover", folder, env=no_prof))
        found_after, = disc_after["lineages"]
        assert found_after["current"] == "verified", found_after
        recovered_after, = found_after["points"]
        assert recovered_after["tip"] == point(fresh) and recovered_after["kind"] == "current", found_after


with TemporaryDirectory(prefix="checkpoint-") as temporary:
    root = Path(temporary)
    fixture(root)
    if not landing:
        restored_cut(root)
        copied_folder(root)
        disclosed_listen_places(root)
        uncompactable(root)
        retired_section_extensions(root)
        retired_section_lineage_and_archive_integrity(root)
        interrupted_first_root(root)
        concurrent_publishers(root)
        used_activation_and_reconciliation(root)
        non_legacy_selection_and_portable_listener(root)
        bounded_memory_used_preview_and_activation(root)
        publication_segment_mutation_refused(root)
        draft4_stored_headers_migration_and_checkpoint_advance(root)
        prior_draft_recovery_checkpoint_rollover(root)
