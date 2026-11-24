"""Qualify selected genre edits, private recovery and ordinary import through product callers."""

from contextlib import closing
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory
import time


seed, core, ctl, codec, desktop = map(Path, sys.argv[1:6])
options = sys.argv[6:]
frontier_only = options == ["--frontier-only"]
restore_consumer = Path(options[1]) if options[:1] == ["--restore-consumer"] else ctl
reference = Path(options[1]) if options[:1] == ["--reference"] else None
os.umask(0o077)
kind = "org.muzaiten.recovery-genre-settings/1"
unrelated = "private-marker-genre-fixture-unrelated"

initial = {"aliases": [["bossa", "bossa nova"], ["électro pop", "synth pop"]],
           "ignored": ["bossa nova", "synth pop"]}
edited = {"aliases": [["électro pop", "electronic"]], "ignored": ["electronic"]}
empty = {"aliases": [], "ignored": []}


def run(*args, env=None):
    result = subprocess.run(args, env=env, text=True, capture_output=True, timeout=15)
    assert result.returncode == 0, (args, result.stdout, result.stderr)
    return result.stdout


def cli(env, *args):
    return json.loads(run(ctl, "--json", *args, env=env))


def env_for(profile, generation):
    return os.environ | {"MUZAITEN_STATE_ROOT": str(profile), "MUZAITEN_STORE_GENERATION": generation}


def initialize(profile):
    generation = run(core, "mint").strip()
    run(seed, profile, generation, "seed")
    return env_for(profile, generation)


def genre_settings(env):
    aliases = [[row["alias"], row["canonical"]] for row in cli(env, "genre-alias", "list")]
    return {"aliases": aliases, "ignored": cli(env, "radio-genre", "list")}


def selection(env, expected):
    actual = genre_settings(env)
    assert actual["aliases"] == expected["aliases"], ("native alias view differs from the selected cut", actual, expected)
    assert actual["ignored"] == expected["ignored"], ("native radio exclusions differ from the selected cut", actual, expected)


def lineage(point):
    return [point[k] for k in ("installation", "core_origin", "history_origin")]


def files(folder, point):
    namespace = folder / "_".join(lineage(point))
    return [namespace / (segment["generation"] + ".mlb") for segment in point["segments"]]


def ancestry(paths):
    return [arg for p in paths[:-1] for arg in ("--base", p)]


def inspect(paths, payload):
    args = paths[-1], *ancestry(paths), "--profile", "muzaiten"
    run(codec, *args)
    output = run(codec, "dump", *args)
    outputs = [output]
    if reference:
        profile = reference.parents[1] / "profiles/org.muzaiten"
        run(reference, "check", paths[-1], *ancestry(paths), "--profile", profile)
        outputs.append(run(reference, "dump", paths[-1], *ancestry(paths)))
    expected = [] if payload is None else [{"kind": kind, "class": "private", "value": payload}]
    for twin in outputs:
        matches = [row["ext"] for row in map(json.loads, twin.splitlines()) if row.get("ext", {}).get("kind") == kind]
        assert matches == expected, matches
        assert unrelated not in twin
    assert all(unrelated.encode() not in path.read_bytes() for path in paths)


def restore(folder, point, target, expected, *, present=True, retired=False):
    tip = point["segments"][-1]
    args = ("checkpoint", "restore", folder, *lineage(point), tip["generation"], tip["sha256"], target,
            "genre-proof", "--own-library", *(("--accept-prefix",) if retired else ()))
    receipt = json.loads(run(restore_consumer, "--json", *args))
    assert receipt["tip"] == tip and not receipt["replayed"]
    assert json.loads(run(restore_consumer, "--json", *args)) == (receipt | {"replayed": True})
    installed = receipt["installed"]["installation"]
    assert installed != point["installation"]
    assert not (target / "data/library.sqlite").exists(), "restore unexpectedly installed a legacy library"
    selection(env_for(target, installed), expected)
    database = target / "data/generations" / installed / "core.sqlite"
    with closing(sqlite3.connect(database.as_uri() + "?mode=ro", uri=True)) as db:
        assert db.execute("SELECT count(*) FROM ops_genre_settings").fetchone() == (int(present),)
    return env_for(target, installed)


def live_edit(log_path, env, other=None):
    with log_path.open("wb") as log, subprocess.Popen([desktop], env=env, stdout=log, stderr=log) as app:
        try:
            for _ in range(100):
                status = subprocess.run([ctl, "--json", "status"], capture_output=True, env=env, timeout=3)
                if status.returncode == 0:
                    break
                assert app.poll() is None, log_path.read_text()
                time.sleep(0.04)
            else:
                raise AssertionError("Desktop owner unavailable")
            assert cli(env, "radio-genre", "ignore", " ÉLECTRO   POP ")["genre"] == "electronic"
            if other:
                wrong = subprocess.run([ctl, "genre-alias", "set", "wrong", "owner"], env=other,
                                       text=True, capture_output=True, timeout=5)
                assert wrong.returncode == 1 and "different store generation" in wrong.stderr, wrong
        finally:
            app.terminate()
            app.wait(timeout=15)


with TemporaryDirectory(prefix="checkpoint-genres-") as scratch:
    root = Path(scratch)
    source = root / "source"
    env = initialize(source)
    legacy = env_for(source, "legacy")
    library = source / "data/library.sqlite"
    library.touch()
    cli(legacy, "genre-alias", "set", "legacy alias", "legacy target")
    cli(legacy, "radio-genre", "ignore", "legacy noise")
    legacy_settings = genre_settings(legacy)
    assert ["legacy alias", "legacy target"] in legacy_settings["aliases"]
    assert "legacy noise" in legacy_settings["ignored"]
    with closing(sqlite3.connect(library)) as db, db:
        db.execute("INSERT INTO app_settings VALUES(?, ?, datetime('now'))", ("private.unrelated", unrelated))

    checkpoints, old = root / "checkpoints", root / "old"
    checkpoints.mkdir(mode=0o700)
    old.mkdir(mode=0o700)
    absent = cli(env, "checkpoint", "advance", old)

    cli(env, "genre-alias", "set", " ÉLECTRO   POP ", " Synth   Pop ")
    cli(env, "genre-alias", "set", "Bossa", "Bossa  Nova")
    cli(env, "radio-genre", "ignore", " ÉLECTRO Pop ")
    cli(env, "radio-genre", "ignore", "Bossa")
    first = cli(env, "checkpoint", "advance", checkpoints)
    cli(env, "genre-alias", "set", "Électro Pop", "Electronic")
    if frontier_only:
        advance = cli(env, "checkpoint", "advance", checkpoints)
        assert advance["published"] and len(advance["segments"]) == 2, "settings-only edit reused the published cut"
        sys.exit(0)

    assert first["published"] and len(first["segments"]) == 1
    inspect(files(checkpoints, first), initial)
    inspect(files(old, absent), None)
    assert first["core_frontier"] == str(int(absent["core_frontier"]) + 4)
    assert first["history_frontier"] == absent["history_frontier"]
    assert first["pair_frontier"] == absent["pair_frontier"]

    other = initialize(source)
    selection(other, empty)
    cli(other, "genre-alias", "set", "sibling alias", "sibling target")
    cli(other, "radio-genre", "ignore", "sibling noise")
    cli(env, "radio-genre", "unignore", "synth pop")
    cli(env, "radio-genre", "unignore", "BOSSA")
    cli(env, "genre-alias", "remove", "Bossa")
    live_edit(root / "source-desktop.log", env, other)
    selection(other, {"aliases": [["sibling alias", "sibling target"]], "ignored": ["sibling noise"]})
    selection(legacy, legacy_settings)
    selection(env, edited)

    second = cli(env, "checkpoint", "advance", checkpoints)
    assert second["published"] and len(second["segments"]) == 2, "settings-only edit reused the published cut"
    assert second["core_frontier"] == str(int(first["core_frontier"]) + 5)
    assert second["history_frontier"] == first["history_frontier"]
    assert second["pair_frontier"] == first["pair_frontier"]
    cli(env, "genre-alias", "set", " Électro Pop ", " Electronic ")
    assert not cli(env, "checkpoint", "advance", checkpoints)["published"], "no-op edit dirtied the cut"
    assert cli(None, "checkpoint", "verify", checkpoints, *lineage(second))["segments"] == second["segments"]
    paths = files(checkpoints, second)
    inspect(paths, edited)

    recipient = initialize(root / "recipient")
    cli(recipient, "genre-alias", "set", "Électro Pop", "Recipient target")
    cli(recipient, "radio-genre", "ignore", "Recipient noise")
    imported = cli(recipient, "import", paths[-1], *ancestry(paths))
    assert imported["playlists"] > 0
    selection(recipient, {"aliases": [["électro pop", "recipient target"]], "ignored": ["recipient noise"]})

    compact = cli(env, "checkpoint", "compact", checkpoints)
    assert compact["published"] and len(compact["segments"]) == 1
    assert compact["core_frontier"] == second["core_frontier"]
    inspect(files(checkpoints, compact), edited)
    sharing = root / "sharing.mlb"
    cli(env, "export", "library", sharing, "--sharing")
    shared = run(codec, "dump", sharing, "--profile", "muzaiten")
    assert json.loads(shared.splitlines()[0])["header"]["profile"] == "sharing"
    assert kind not in shared and "électro pop" not in shared and unrelated not in shared

    cli(env, "genre-alias", "remove", "Électro Pop")
    cli(env, "radio-genre", "unignore", "Electronic")
    cleared = cli(env, "checkpoint", "advance", checkpoints)
    inspect(files(checkpoints, cleared), empty)

    # An older backup can omit genre curation; a captured empty set is an explicit clear.
    for label, folder, point, disposition, expected in (
        ("absent", old, absent, "keep_prior", {"aliases": [["local", "target"]], "ignored": ["noise"]}),
        ("cleared", checkpoints, cleared, "replace_prior", empty),
    ):
        used = root / ("used-" + label)
        current = restore(old, absent, used, empty, present=False)
        cli(current, "genre-alias", "set", "local", "target")
        cli(current, "radio-genre", "ignore", "noise")
        previous = current["MUZAITEN_STORE_GENERATION"]
        tip = point["segments"][-1]
        choice = (folder, *lineage(point), tip["generation"], tip["sha256"], used)
        preview = cli(None, "checkpoint", "preview", *choice, "--prior-generation", previous)
        activated = cli(None, "checkpoint", "activate", *choice, previous, "recover-genre",
                        "--own-library", "--keep-separate")
        selection(env_for(used, activated["installed"]["installation"]), expected)
        assert preview["genre_curation"] == disposition
        selection(current, {"aliases": [["local", "target"]], "ignored": ["noise"]})

    source.rename(root / "disconnected")
    assert not source.exists()
    delta_env = restore(checkpoints, second, root / "delta", edited, retired=True)
    live_edit(root / "restored-desktop.log", delta_env)
    selection(delta_env, edited)
    restore(checkpoints, compact, root / "compact", edited, retired=True)
    restore(old, absent, root / "uncaptured", empty, present=False)
    restored = restore(checkpoints, cleared, root / "cleared", empty)
    # Reuse the restored owner to verify its explicit empty payload is captured.
    reopened = root / "reopened-checkpoints"
    reopened.mkdir(mode=0o700)
    published = cli(restored, "checkpoint", "advance", reopened)
    inspect(files(reopened, published), empty)

    print("Verified private genre root, settings-only delta, compaction, cold restore, clearing and import isolation")
