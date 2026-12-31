"""End-to-end ordinary split-XDG checkpoint successor preview, activation, and startup."""

from contextlib import closing, contextmanager
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

CTL = Path(sys.argv[1]).resolve()
APP = Path(os.path.abspath(sys.argv[2]))
CONTRACT = Path(sys.argv[3]).resolve()
CALLER = Path(sys.argv[4]).resolve()
del sys.argv[1:5]

sys.path.insert(0, str(Path(__file__).resolve().parent / "bridge"))
import legacy_fixture


def make_split_xdg(base: Path):
    dirs = {}
    for key in ("data", "state", "cache", "config", "runtime"):
        path = base / f"xdg-{key}"
        path.mkdir(mode=0o700 if key == "runtime" else 0o755)
        dirs[key] = path
    env = {
        k: v for k, v in os.environ.items()
        if not k.startswith("MUZAITEN_")
    }
    env.update(
        QT_QPA_PLATFORM="offscreen",
        QT_QPA_PLATFORMTHEME="",
        MUZAITEN_DEMO_SILENT_AUDIO="1",
        LISTENBRAINZ_TOKEN="",
        LASTFM_API_KEY="",
        LASTFM_SHARED_SECRET="",
        XDG_DATA_HOME=str(dirs["data"]),
        XDG_STATE_HOME=str(dirs["state"]),
        XDG_CACHE_HOME=str(dirs["cache"]),
        XDG_CONFIG_HOME=str(dirs["config"]),
        XDG_RUNTIME_DIR=str(dirs["runtime"]),
        XDG_DATA_DIRS=str(base / "system-data"),
    )
    app_dirs = {
        key: dirs[key] / "muzaiten"
        for key in ("data", "state", "cache", "config")
    }
    return dirs, app_dirs, env


def run_cmd(*args, env, expected=0, contains=None):
    result = subprocess.run(
        [str(a) for a in args],
        env=env,
        capture_output=True,
        text=True,
        timeout=45,
    )
    if result.returncode != expected:
        raise AssertionError(
            f"Expected exit {expected}, got {result.returncode} for {args}\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    if contains is not None:
        combined = result.stdout + result.stderr
        if contains not in combined:
            raise AssertionError(f"Expected {contains!r} in output:\n{combined}")
    return result


@contextmanager
def running_ordinary_app(env):
    proc = subprocess.Popen(
        [str(APP)],
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
    )
    try:
        deadline = time.monotonic() + 20.0
        last = None
        while time.monotonic() < deadline:
            if proc.poll() is not None:
                out, err = proc.communicate(timeout=5)
                raise AssertionError(f"muzaiten exited early ({proc.returncode}): {out}\n{err}")
            probe = subprocess.run(
                [str(CTL), "--json", "status"],
                env=env,
                capture_output=True,
                text=True,
                timeout=5,
            )
            if probe.returncode == 0:
                last = json.loads(probe.stdout)
                break
            time.sleep(0.15)
        if last is None:
            raise AssertionError("Timed out waiting for ordinary muzaiten IPC socket")
        yield proc, last
    finally:
        if proc.poll() is None:
            subprocess.run([str(CTL), "quit"], env=env, capture_output=True, text=True, timeout=10)
            try:
                proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        if proc.stdout is not None:
            proc.stdout.close()
        if proc.stderr is not None:
            proc.stderr.close()


def make_uuidv7_typeid(prefix: str, seq: int) -> str:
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


def fingerprint(root: Path):
    out = {}
    for path in sorted(root.rglob("*")):
        rel = str(path.relative_to(root))
        if path.is_symlink():
            out[rel] = ("link", os.readlink(path))
        elif path.is_file():
            out[rel] = ("file", path.read_bytes())
        elif path.is_dir():
            out[rel] = ("dir", path.stat().st_mode & 0o777)
    return out


class OrdinaryCheckpointSuccessorTest(unittest.TestCase):
    def test_adopted_split_xdg_ordinary_checkpoint_successor_end_to_end(self):
        with tempfile.TemporaryDirectory(prefix="ordinary-adopted-xdg-") as tmp:
            base = Path(tmp)
            _, app_dirs, env = make_split_xdg(base)
            # Keep standard 0755 permissions on the 4 distinct XDG app directories.
            for key in ("state", "cache", "config"):
                app_dirs[key].mkdir(mode=0o755, parents=True)

            legacy_fixture.seed(CONTRACT, app_dirs["data"])
            app_dirs["data"].chmod(0o755)
            (app_dirs["data"] / ".synthetic-legacy-bridge").unlink()
            (app_dirs["data"] / "observations.json").unlink()
            shutil.move(app_dirs["data"] / "state.sqlite", app_dirs["state"] / "state.sqlite")
            originals_before = {
                name: (app_dirs["data"] / name).read_bytes()
                for name in ("library.sqlite", "playlists.sqlite", "history.sqlite")
            }
            originals_before["state.sqlite"] = (app_dirs["state"] / "state.sqlite").read_bytes()

            workspace = base / "workspace"
            workspace.mkdir(mode=0o700)
            legacy_env = dict(env, MUZAITEN_STORE_GENERATION="legacy")
            bridge_cmd = [CTL, "--json", "legacy-bridge"]

            inspected = json.loads(run_cmd(*bridge_cmd, "inspect", env=legacy_env).stdout)
            source_digest = inspected["source_digest"]
            prepared = json.loads(
                run_cmd(*bridge_cmd, "prepare", workspace, "ordinary-adopt", source_digest, env=legacy_env).stdout
            )
            adopted = prepared["generation"]
            self.assertTrue(prepared["reviewable"])
            confirmed = json.loads(
                run_cmd(
                    *bridge_cmd, "confirm", workspace, "ordinary-adopt", source_digest,
                    prepared["preparation_digest"], "--prior", "legacy",
                    env=legacy_env,
                ).stdout
            )
            self.assertEqual(confirmed["selected"], adopted)
            self.assertEqual(confirmed["delivery"], "local-ledger")

            # Ordinary split-XDG startup succeeds without MUZAITEN_STATE_ROOT or MUZAITEN_STORE_GENERATION.
            storage = json.loads(run_cmd(APP, "--check-storage", env=env).stdout)
            self.assertTrue(storage["ok"], storage)

            # Edit the adopted ordinary installation and publish a verified recovery point.
            run_cmd(CTL, "--json", "genre-alias", "set", "before-checkpoint", "canonical-before", env=env)
            recovery = base / "recovery"
            recovery.mkdir(mode=0o700)
            cp = json.loads(run_cmd(CTL, "checkpoint", "advance", recovery, env=env).stdout)
            self.assertTrue(cp["published"])
            tip = cp["segments"][-1]
            choice = [
                recovery,
                cp["installation"],
                cp["core_origin"],
                cp["history_origin"],
                tip["generation"],
                tip["sha256"],
            ]

            # Record a post-checkpoint edit that must stay preserved in the prior adopted generation.
            run_cmd(CTL, "--json", "genre-alias", "set", "after-checkpoint", "canonical-after", env=env)

            # Safety refusals:
            # 1. Passing the ordinary data dir as an explicit isolated path is refused.
            run_cmd(
                CTL, "checkpoint", "preview", *choice, app_dirs["data"],
                env=env, expected=1, contains="overlaps the ordinary profile",
            )
            # 2. Passing --ordinary while MUZAITEN_STATE_ROOT or MUZAITEN_DATA_DIR is set is refused.
            isolated_other = base / "other-isolated"
            isolated_other.mkdir(mode=0o700)
            run_cmd(
                CTL, "checkpoint", "preview", *choice, "--ordinary",
                env=dict(env, MUZAITEN_STATE_ROOT=str(isolated_other)),
                expected=1, contains="Cannot use --ordinary",
            )
            run_cmd(
                CTL, "checkpoint", "preview", *choice, "--ordinary",
                env=dict(env, MUZAITEN_DATA_DIR=str(isolated_other / "data")),
                expected=1, contains="Cannot use --ordinary",
            )
            # 3. Recovery directory overlapping any of the 4 XDG dirs is refused.
            nested_recovery = app_dirs["cache"] / "nested-recovery"
            nested_recovery.mkdir(mode=0o700)
            run_cmd(
                CTL, "checkpoint", "preview", nested_recovery,
                cp["installation"], cp["core_origin"], cp["history_origin"],
                tip["generation"], tip["sha256"], "--ordinary",
                env=env, expected=1, contains="overlaps",
            )

            # Offline successor preview against the split-XDG ordinary installation.
            preview = json.loads(run_cmd(CTL, "checkpoint", "preview", *choice, "--ordinary", env=env).stdout)
            self.assertEqual(preview["prior_generation"], adopted)
            self.assertEqual(preview["legacy_adoption"], adopted)
            self.assertEqual(preview["genre_curation"], "replace_prior")
            self.assertFalse(preview["requires_reconciliation_choice"])

            # Activation refuses while an ordinary desktop instance holds the installation.
            with running_ordinary_app(env) as (_, status):
                self.assertTrue(status["ok"])
                self.assertEqual(status["generation"], adopted)
                run_cmd(
                    CTL, "checkpoint", "activate", *choice, "--ordinary",
                    adopted, "op-ord-busy", "--own-library", "--bridge-successor", adopted,
                    env=env, expected=4,
                )

            # Activation without --bridge-successor is refused for legacy-managed ordinary installations.
            run_cmd(
                CTL, "checkpoint", "activate", *choice, "--ordinary",
                adopted, "op-ord-no-flag", "--own-library",
                env=env, expected=1, contains="legacy-bridge",
            )

            # Confirmed offline activation publishes a successor and preserves prior edits & delivery ledger.
            activate_cmd = [
                CTL, "checkpoint", "activate", *choice, "--ordinary",
                adopted, "op-ord-succ-1", "--own-library", "--bridge-successor", adopted,
            ]
            activated = json.loads(run_cmd(*activate_cmd, env=env).stdout)
            self.assertFalse(activated["replayed"])
            successor = activated["installed"]["installation"]
            self.assertNotEqual(successor, adopted)

            # Successor receipt binds to the ordinary installation path (profile.data).
            succ_receipt = json.loads(
                (app_dirs["data"] / "generations" / successor / ".legacy-successor.json").read_text()
            )
            self.assertEqual(succ_receipt["home"], str(app_dirs["data"]))
            self.assertEqual(succ_receipt["anchor"], adopted)

            # Exact retry replays; stale confirmation against adopted with a new op ID is refused.
            self.assertEqual(json.loads(run_cmd(*activate_cmd, env=env).stdout), dict(activated, replayed=True))
            run_cmd(
                CTL, "checkpoint", "activate", *choice, "--ordinary",
                adopted, "op-ord-stale", "--own-library", "--bridge-successor", adopted,
                env=env, expected=1, contains="stale",
            )

            # Reopen via ordinary CLI & desktop without MUZAITEN_STATE_ROOT or MUZAITEN_STORE_GENERATION.
            self.assertTrue(json.loads(run_cmd(APP, "--check-storage", env=env).stdout)["ok"])
            succ_aliases = json.loads(run_cmd(CTL, "--json", "genre-alias", "list", env=env).stdout)
            self.assertEqual(succ_aliases, [{"alias": "before-checkpoint", "canonical": "canonical-before"}])

            # Prior edits remain preserved in the adopted generation.
            prior_aliases = json.loads(
                run_cmd(
                    CTL, "--json", "genre-alias", "list",
                    env=dict(env, MUZAITEN_STORE_GENERATION=adopted),
                ).stdout
            )
            self.assertEqual(
                prior_aliases,
                [
                    {"alias": "after-checkpoint", "canonical": "canonical-after"},
                    {"alias": "before-checkpoint", "canonical": "canonical-before"},
                ],
            )

            # Delivery ledger remains confined to this ordinary installation's bridge-runtime.
            ledger = app_dirs["data"] / "generations" / adopted / "bridge-runtime" / "state" / "scrobble-delivery.sqlite"
            self.assertTrue(ledger.is_file())
            self.assertFalse((app_dirs["state"] / "scrobble-delivery.sqlite").exists())

            # A settled adoption opens in a second ordinary profile, through its successor and
            # without the old databases. An unsettled one is refused by the storage check and
            # the checkpoint preview.
            clone_base = base / "copied-ordinary"
            clone_base.mkdir(mode=0o700)
            _, clone_dirs, clone_env = make_split_xdg(clone_base)
            for key in ("data", "state", "cache", "config"):
                shutil.copytree(app_dirs[key], clone_dirs[key])
            for old in (*clone_dirs["data"].glob("*.sqlite*"), *clone_dirs["state"].glob("state.sqlite*")):
                old.unlink()
            run_cmd(APP, "--check-storage", env=clone_env)
            self.assertEqual(json.loads(run_cmd(CTL, "--json", "genre-alias", "list", env=clone_env).stdout), succ_aliases)
            run_cmd(CTL, "checkpoint", "preview", *choice, "--ordinary", env=clone_env)
            (clone_dirs["data"] / "generations/.legacy-settled.json").unlink()
            run_cmd(APP, "--check-storage", env=clone_env, expected=2)
            run_cmd(CTL, "checkpoint", "preview", *choice, "--ordinary", env=clone_env, expected=1)

            # Launch the real desktop app on the activated ordinary split-XDG successor.
            with running_ordinary_app(env) as (_, live_status):
                self.assertTrue(live_status["ok"])
                self.assertEqual(live_status["generation"], successor)
                self.assertEqual(live_status["playback"]["state"], "stopped")

            # Publish a new checkpoint from the activated successor once closed.
            cp2 = json.loads(run_cmd(CTL, "checkpoint", "advance", recovery, env=env).stdout)
            self.assertEqual(cp2["installation"], successor)

            # Legacy rollback refuses to replace a checkpoint successor.
            run_cmd(
                *bridge_cmd, "rollback", workspace, "ordinary-adopt", source_digest,
                prepared["preparation_digest"], "--prior", "legacy",
                env=legacy_env, expected=2, contains="current selector differs",
            )

            # Chain a second successor (adopted -> successor -> successor2) on the ordinary split-XDG profile.
            tip2 = cp2["segments"][-1]
            choice2 = [
                recovery,
                cp2["installation"],
                cp2["core_origin"],
                cp2["history_origin"],
                tip2["generation"],
                tip2["sha256"],
            ]
            preview2 = json.loads(run_cmd(CTL, "checkpoint", "preview", *choice2, "--ordinary", env=env).stdout)
            self.assertEqual(preview2["prior_generation"], successor)
            self.assertEqual(preview2["legacy_adoption"], adopted)
            activated2 = json.loads(
                run_cmd(
                    CTL, "checkpoint", "activate", *choice2, "--ordinary",
                    successor, "op-ord-succ-2", "--own-library", "--bridge-successor", adopted,
                    env=env,
                ).stdout
            )
            successor2 = activated2["installed"]["installation"]
            self.assertNotIn(successor2, (adopted, successor))
            self.assertTrue(json.loads(run_cmd(APP, "--check-storage", env=env).stdout)["ok"])

            # Original legacy files stayed untouched throughout.
            for name, content in originals_before.items():
                folder = app_dirs["state"] if name == "state.sqlite" else app_dirs["data"]
                self.assertEqual((folder / name).read_bytes(), content)

    def test_non_legacy_split_xdg_ordinary_selection_and_recovery_independent_of_bridge(self):
        """Ordinary split-XDG selection, preview, activation, and startup work with zero legacy files."""
        with tempfile.TemporaryDirectory(prefix="ordinary-nonlegacy-xdg-") as tmp:
            base = Path(tmp)

            # Seed a clean checkpoint source in a disposable isolated profile.
            source_root = base / "source-isolated"
            source_root.mkdir(mode=0o700)
            source_gen = make_uuidv7_typeid("localgen", 11)
            source_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(source_root), MUZAITEN_STORE_GENERATION=source_gen)
            run_cmd(CALLER, source_root, source_gen, "seed", env=source_env)
            run_cmd(CTL, "genre-alias", "set", "source-genre", "canonical-source", env=source_env)
            recovery = base / "recovery-nonlegacy"
            recovery.mkdir(mode=0o700)
            cp = json.loads(run_cmd(CTL, "checkpoint", "advance", recovery, env=source_env).stdout)
            self.assertTrue(cp["published"])
            tip = cp["segments"][-1]
            choice = [
                recovery,
                cp["installation"],
                cp["core_origin"],
                cp["history_origin"],
                tip["generation"],
                tip["sha256"],
            ]

            # Build an ordinary split-XDG installation with ZERO legacy DBs and ZERO .legacy-adoption.json.
            _, app_dirs, env = make_split_xdg(base)
            for key in ("data", "state", "cache", "config"):
                app_dirs[key].mkdir(mode=0o755, parents=True)

            # Initialize a non-legacy root generation g0 in an isolated staging dir, then place it into
            # the ordinary split-XDG generations directory (modeling a non-legacy native generation).
            seed_stage = base / "ordinary-g0-seed"
            seed_stage.mkdir(mode=0o700)
            g0 = make_uuidv7_typeid("localgen", 22)
            g0_env = dict(os.environ, MUZAITEN_STATE_ROOT=str(seed_stage), MUZAITEN_STORE_GENERATION=g0)
            run_cmd(CALLER, seed_stage, g0, "seed", env=g0_env)
            run_cmd(CTL, "genre-alias", "set", "prior-ordinary", "canonical-prior", env=g0_env)

            ord_gens = app_dirs["data"] / "generations"
            ord_gens.mkdir(mode=0o700)
            shutil.move(str(seed_stage / "data" / "generations" / g0), str(ord_gens / g0))
            self.assertFalse((ord_gens / ".legacy-adoption.json").exists())
            self.assertFalse((app_dirs["data"] / "library.sqlite").exists())

            # Before selected.cbor exists, preview requires --prior-generation; passing it succeeds without legacy_adoption.
            run_cmd(
                CTL, "checkpoint", "preview", *choice, "--ordinary",
                env=env, expected=1, contains="--prior-generation",
            )
            preview = json.loads(
                run_cmd(
                    CTL, "checkpoint", "preview", *choice, "--ordinary",
                    "--prior-generation", g0, env=env,
                ).stdout
            )
            self.assertEqual(preview["prior_generation"], g0)
            self.assertNotIn("legacy_adoption", preview)
            self.assertTrue(preview["requires_reconciliation_choice"])
            self.assertTrue(preview["link_eligible"])

            # Passing --bridge-successor on a non-legacy ordinary profile is refused.
            run_cmd(
                CTL, "checkpoint", "activate", *choice, "--ordinary",
                g0, "op-nl-bad-bridge", "--own-library", "--link-listeners", "--bridge-successor", g0,
                env=env, expected=1, contains="no reviewed legacy adoption",
            )

            # Activate g0 -> g1 cleanly on the non-legacy ordinary split-XDG installation.
            act1_cmd = [
                CTL, "checkpoint", "activate", *choice, "--ordinary",
                g0, "op-nl-ord-1", "--own-library", "--link-listeners",
            ]
            act1 = json.loads(run_cmd(*act1_cmd, env=env).stdout)
            self.assertFalse(act1["replayed"])
            g1 = act1["installed"]["installation"]
            self.assertNotEqual(g1, g0)
            self.assertFalse((ord_gens / ".legacy-adoption.json").exists())
            self.assertFalse((ord_gens / g1 / ".legacy-successor.json").exists())

            # Reopen via ordinary storage check, CLI, and live desktop with ZERO legacy artifacts!
            storage = json.loads(run_cmd(APP, "--check-storage", env=env).stdout)
            self.assertTrue(storage["ok"], storage)
            self.assertEqual(
                json.loads(run_cmd(CTL, "--json", "genre-alias", "list", env=env).stdout),
                [{"alias": "source-genre", "canonical": "canonical-source"}],
            )
            run_cmd(CTL, "--json", "genre-alias", "set", "ordinary-live-edit", "canonical-live", env=env)

            # Prior generation g0 in the validated lineage stays inspectable; unrelated stray generation is refused.
            self.assertEqual(
                json.loads(
                    run_cmd(
                        CTL, "--json", "genre-alias", "list",
                        env=dict(env, MUZAITEN_STORE_GENERATION=g0),
                    ).stdout
                ),
                [{"alias": "prior-ordinary", "canonical": "canonical-prior"}],
            )
            stray_gen = make_uuidv7_typeid("localgen", 99)
            shutil.copytree(ord_gens / g0, ord_gens / stray_gen)
            os.chmod(ord_gens / stray_gen, 0o700)
            run_cmd(
                APP, "--check-storage",
                env=dict(env, MUZAITEN_STORE_GENERATION=stray_gen),
                expected=2, contains="not in the selected lineage",
            )
            shutil.rmtree(ord_gens / stray_gen)

            # Launch actual desktop app against this non-legacy ordinary split-XDG profile.
            with running_ordinary_app(env) as (_, live_status):
                self.assertTrue(live_status["ok"])
                self.assertEqual(live_status["generation"], g1)
                self.assertEqual(live_status["playback"]["state"], "stopped")
                # While running, offline activation against this non-legacy ordinary installation must refuse Busy.
                run_cmd(
                    CTL, "checkpoint", "activate", *choice, "--ordinary",
                    g1, "op-nl-busy", "--own-library",
                    env=env, expected=4,
                )

            # Publish a checkpoint from this non-legacy ordinary installation once closed.
            cp_ord = json.loads(run_cmd(CTL, "checkpoint", "advance", recovery, env=env).stdout)
            self.assertEqual(cp_ord["installation"], g1)

            # Chain g1 -> g2 via --ordinary without --prior-generation and without any legacy bridge.
            tip_ord = cp_ord["segments"][-1]
            choice_ord = [
                recovery,
                cp_ord["installation"],
                cp_ord["core_origin"],
                cp_ord["history_origin"],
                tip_ord["generation"],
                tip_ord["sha256"],
            ]
            preview2 = json.loads(run_cmd(CTL, "checkpoint", "preview", *choice_ord, "--ordinary", env=env).stdout)
            self.assertEqual(preview2["prior_generation"], g1)
            self.assertNotIn("legacy_adoption", preview2)
            act2 = json.loads(
                run_cmd(
                    CTL, "checkpoint", "activate", *choice_ord, "--ordinary",
                    g1, "op-nl-ord-2", "--own-library",
                    env=env,
                ).stdout
            )
            g2 = act2["installed"]["installation"]
            self.assertNotIn(g2, (g0, g1))
            self.assertTrue(json.loads(run_cmd(APP, "--check-storage", env=env).stdout)["ok"])
            # Exact replay of g2 succeeds.
            self.assertEqual(
                json.loads(
                    run_cmd(
                        CTL, "checkpoint", "activate", *choice_ord, "--ordinary",
                        g1, "op-nl-ord-2", "--own-library",
                        env=env,
                    ).stdout
                ),
                dict(act2, replayed=True),
            )

            # Deleting selected.cbor while activation receipts exist must refuse preview & activate.
            sel_path = ord_gens / "selected.cbor"
            saved_sel = sel_path.read_bytes()
            sel_path.unlink()
            try:
                run_cmd(
                    CTL, "checkpoint", "preview", *choice_ord, "--ordinary",
                    "--prior-generation", g1, env=env, expected=1, contains="Selected store generation pointer is missing",
                )
            finally:
                sel_path.write_bytes(saved_sel)
                sel_path.chmod(0o600)
            self.assertTrue(json.loads(run_cmd(APP, "--check-storage", env=env).stdout)["ok"])


if __name__ == "__main__":
    unittest.main()
