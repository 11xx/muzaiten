"""One call takes an old profile to a selected Core and History pair."""

from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
CTL = Path(sys.argv.pop(1)).resolve()
APP = Path(os.path.abspath(sys.argv.pop(1)))
CONTRACT, CALLER, FAULTS, RETURN = (Path(sys.argv.pop(1)).resolve() for _ in range(4))
import legacy_fixture
import upgrade_profile as profile
from audio_fixture import rated_flac
from check_umber_ipc import UnixJsonClient, wait_for_runtime_ready
from upgrade_profile import RELEASES, call, connect, content, decode, originals, pairs, seed, store, tree

NEWEST = RELEASES["2026.9.11"]
PHASES = ("copy", "migrate", "convert", "verify", "switch")


class Upgrade(unittest.TestCase):
    def setUp(self):
        self.trial = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="legacy-upgrade-")))
        self.root = self.trial / "profile"
        self.media = self.trial / "music"
        self.selected = self.root / "data/generations/selected.cbor"
        self.area = self.root / "data/legacy-upgrade"

    def seed(self, versions=NEWEST):
        seed(self.root, versions, self.media)
        self.before = originals(self.root)

    def run_upgrade(self, *options, status, reason=None, **extra):
        outcome = call(CALLER, self.root, *options, **extra)
        self.assertEqual((outcome["status"], outcome.get("reason")), (status, reason), outcome)
        self.assertEqual({name: digest for name, digest in originals(self.root).items() if name in self.before}, self.before)
        self.assertEqual(self.selected.exists(), status in ("upgraded", "already-on-core"))
        return outcome

    def cli(self, *arguments, expected=0, **extra):
        result = subprocess.run([CTL, *arguments], env=profile.environment(self.root, **extra),
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, expected, (arguments, result.stdout, result.stderr))
        return result

    @contextmanager
    def player(self, generation):
        """A running player and how to ask it."""
        env = profile.environment(self.root, MUZAITEN_STORE_GENERATION=generation)
        suffix = hashlib.sha1(str(self.root / "state").encode()).hexdigest()[:8]
        socket = Path(env["XDG_RUNTIME_DIR"]) / f"muzaiten-{suffix}.sock"
        with subprocess.Popen([APP], env=env) as player:
            try:
                wait_for_runtime_ready(socket, player)
                with UnixJsonClient(str(socket)) as client:
                    def request(command, **args):
                        for _ in range(100):
                            reply = client.request({"command": command, "args": args})
                            # The player's own background writes came first, so a client asks again.
                            if "frontier does not match" not in reply.get("error", ""):
                                break
                            time.sleep(0.05)
                        self.assertTrue(reply["ok"], reply)
                        return reply
                    request("hello", client_id="upgrade-test", actor_id="upgrade-test", access_tier="admin")
                    yield request
            finally:
                player.terminate()

    def equal_counts(self, outcome, expected):
        counts = {name: (count["original"], count["converted"]) for name, count in outcome["counts"].items()}
        self.assertEqual({name: counts[name] for name in expected}, {name: (n, n) for name, n in expected.items()})
        for name, (original, converted) in counts.items():
            self.assertEqual(original, converted, name)

    def test_command_needs_no_answers(self):
        self.root.mkdir(mode=0o700)
        legacy_fixture.seed(CONTRACT, self.root / "data")
        (self.root / "data/.synthetic-legacy-bridge").unlink()
        (self.root / "state").mkdir(mode=0o700)
        shutil.move(self.root / "data/state.sqlite", self.root / "state/state.sqlite")
        self.before = originals(self.root)
        files = tree(self.root)
        checked = json.loads(self.cli("--json", "legacy-bridge", "upgrade", "--check").stdout)
        self.assertEqual(checked["status"], "ready")
        self.assertGreater(checked["space_needed"], 64 << 20)
        self.assertGreater(checked["space_available"], checked["space_needed"])
        self.assertEqual(tree(self.root), files)
        self.assertIn("The upgrade can start.\nFree space: needs ", self.cli("legacy-bridge", "upgrade", "--check").stdout)
        self.assertEqual(tree(self.root), files)

        outcome = json.loads(self.cli("--json", "legacy-bridge", "upgrade").stdout)
        self.assertEqual(outcome["status"], "upgraded")
        self.equal_counts(outcome, {"files": 11, "ratings": 6, "never_radio": 1, "no_learn": 1, "playlists": 1,
                                    "playlist_places": 4, "queue_places": 5})
        self.assertEqual(originals(self.root), self.before)
        # The player and the commands open the selected pair.
        started = subprocess.run([APP, "--check-storage"], capture_output=True, text=True, timeout=60,
                                 env=profile.environment(self.root, MUZAITEN_STORE_GENERATION=outcome["generation"]))
        self.assertEqual(started.returncode, 0, started)
        facts = json.loads(self.cli("--json", "legacy-bridge", "facts", MUZAITEN_STORE_GENERATION=outcome["generation"]).stdout)
        self.assertTrue(facts["ok"])
        content(self.root)
        # Only what a later command names is kept.
        operation = outcome["operation"]
        self.assertEqual(sorted(str(p.relative_to(self.area)) for p in self.area.rglob("*") if p.is_file()),
                         ["workspace/.legacy-lineage.sqlite", f"workspace/prepared-{operation}/legacy-preparation.json"])
        self.assertIn("already on the new storage", self.cli("legacy-bridge", "upgrade").stdout)
        self.assertEqual(json.loads(self.cli("--json", "legacy-bridge", "upgrade", "--check").stdout)["status"], "already-on-core")
        self.cli("legacy-bridge", "upgrade", "--other", expected=1)

    def test_player_and_radio_settings_are_carried(self):
        self.seed()
        carried = {
            "playback.replayGainMode": "album", "playback.replayGainPreampDb": "-3.50", "playback.crossfadeMs": "1500",
            "playback.gapless": "0", "playback.bufferMs": "450", "playback.resampleRate": "96000", "playback.dsdMode": "dop",
            "playback.profile": '{"mode":"shared","readAheadMb":7}', "playback.resumeSettings": '{"enabled":true}',
            "radio.batchSize": "17", "radio.refillThreshold": "4", "radio.exploration": "37", "radio.anchorMode": "drift",
            "radio.scoringWeights": '{"artistMatch":0.125}', "recovery.folder": str(self.trial / "recovery"),
            "search.ranking": json.dumps({"excludes": [{"scope": "path", "glob": "*/demos/*"}]}),
            "lastfm.username": "synthetic-listener", "somebody.elses.setting": "kept",
        }
        left_out = {"lastfm.sessionKey", "lastfm.sharedSecret", "lastfm.apiKey", "listenbrainz.token",
                    "scrobble.destination.12345678-1234-4234-8234-111111111111.token", "somebody.elses.Password",
                    "startup.legacyStamp", "core.binding"}
        with connect(store(self.root, "library")) as db, db:
            db.execute("DELETE FROM app_settings")
            db.executemany("INSERT INTO app_settings VALUES(?,?,'2026-01-02')",
                           [*carried.items(), *((key, "synthetic-private-value") for key in left_out)])
            db.execute("INSERT INTO radio_weight_profiles VALUES('Evening','{\"artistMatch\":0.5}','2026-01-02')")
        self.before = originals(self.root)
        lost = self.run_upgrade("--requested", "--lose", "playback.crossfadeMs", status="failed", reason="counts-differ")
        self.assertIn("(playback.crossfadeMs would be lost)", lost["detail"])
        outcome = self.run_upgrade("--requested", status="upgraded")
        self.equal_counts(outcome, {"library_settings": len(carried), "radio_weight_profiles": 1, "settings": 1})

        with self.player(outcome["generation"]) as request:
            audio, radio = request("audio-profile-status"), request("radio-status")
            ranking = request("ranking-config-get")
        self.assertEqual([audio[key] for key in ("replaygain_mode", "replaygain_preamp_db", "crossfade_ms", "gapless",
                                                 "buffer_ms", "resample_rate", "dsd_mode", "read_ahead_mb")],
                         ["album", -3.5, 1500, False, 450, 96000, "dop", 7])
        self.assertEqual([radio[key] for key in ("batch_size", "refill_threshold", "exploration", "anchor_mode")],
                         [17, 4, 37, "drift"])
        self.assertEqual([rule["glob"] for rule in ranking["excludes"]], ["*/demos/*"])
        (pair,) = pairs(self.root)
        with connect(pair / "bridge-runtime/data/library.sqlite") as db:
            held = dict(db.execute("SELECT key,value FROM app_settings"))
            self.assertEqual({key: held.get(key) for key in carried}, carried)
            self.assertFalse(left_out & held.keys())
            self.assertNotIn("synthetic-private-value", held.values())
            self.assertEqual(db.execute("SELECT name FROM radio_weight_profiles").fetchall(), [("Evening",)])

    def test_every_released_schema(self):
        songs = [f"{self.media}/{number}.flac" for number in range(1, 6)]
        for release, versions in RELEASES.items():
            with self.subTest(release=release):
                self.root = self.trial / release
                self.area = self.root / "data/legacy-upgrade"
                self.selected = self.root / "data/generations/selected.cbor"
                self.seed(versions)
                checked = self.run_upgrade("--check", status="ready")
                for (name, found), version in zip(((n, checked["stores"][n]) for n in profile.STORES), versions):
                    self.assertEqual((found["present"], found["schema"]), (version is not None, version or 0), name)
                self.assertEqual(originals(self.root), self.before)
                outcome = self.run_upgrade(status="upgraded")
                self.equal_counts(outcome, profile.expected_counts(versions))
                settings = dict(content(self.root)["settings"])
                if versions[3] is not None:
                    self.assertEqual(settings["window.size"], "large")
                    continue
                early = profile.early_settings(versions[0], songs)
                queue = early.pop("queue.state", None)
                self.assertEqual({key: settings.get(key) for key in early}, early)
                if queue:
                    self.assertEqual(self.current_queue(), ([songs[3], songs[0], songs[2]], 1, 2))

    def test_folder_of_the_first_releases(self):
        data = self.trial / "share"
        self.root = data / "11xx/muzaiten"
        self.root.parent.mkdir(parents=True)
        self.seed(RELEASES["2026.05.25"])
        (self.root / "state").rmdir()
        env = {key: value for key, value in os.environ.items() if not key.startswith("MUZAITEN_")} | {"XDG_DATA_HOME": str(data)}
        result = subprocess.run([CTL, "--state-root", self.root, "--json", "legacy-bridge", "upgrade"], env=env,
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(json.loads(result.stdout)["status"], "upgraded", result)
        content(self.root)

    def test_named_command_opens_the_new_library(self):
        self.root = self.trial / "listener's profile"
        self.selected = self.root / "data/generations/selected.cbor"
        self.seed(RELEASES["2026.05.25"])
        env = {key: value for key, value in os.environ.items() if not key.startswith("MUZAITEN_")}
        for _ in range(2):  # A repeated request names it too.
            said = subprocess.run([CTL, "--state-root", self.root, "legacy-bridge", "upgrade"], env=env,
                                  capture_output=True, text=True, timeout=60)
            self.assertEqual(said.returncode, 0, said)
            (command,) = re.findall(r"^Open it with: (.* muzaiten .* gui)$", said.stdout, re.M)
        guide = (Path(__file__).resolve().parents[2] / "docs/cli.md").read_text()
        self.assertIn(command.split(" --state-root")[0] + " --state-root ~/.local/share/11xx/muzaiten gui\n", guide)

        def shell(arguments):
            line = command.replace(" muzaiten ", f" {CTL} ").removesuffix("gui") + arguments
            result = subprocess.run(["bash", "-c", line], env=env, capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, (line, result))
            return result.stdout

        # The desktop starts the same runtime for this profile.
        shell("runtime start")
        try:
            shell("volume 37")
            self.assertEqual(shell("queue").count("\n"), 3)
        finally:
            shell("runtime stop")
        (pair,) = pairs(self.root)
        with connect(pair / "bridge-runtime/state/state.sqlite") as db:
            self.assertEqual(db.execute("SELECT value FROM settings WHERE key='volume'").fetchall(), [("37",)])
        self.assertEqual({name: digest for name, digest in originals(self.root).items() if name in self.before}, self.before)

    def test_profile_without_a_library(self):
        self.before = {}
        self.root.mkdir(mode=0o700)
        self.assertEqual(self.run_upgrade(status="nothing-to-upgrade")["detail"], "There is no old library in this profile.")
        self.assertEqual(tree(self.root), [])
        self.seed()
        store(self.root, "library").unlink()
        del self.before["library.sqlite"]
        self.run_upgrade(status="refused", reason="library-missing")

    def test_newer_schema_is_named(self):
        for name, table in (("library", "schema_migrations"), ("history", "meta")):
            self.root = self.trial / name
            self.selected = self.root / "data/generations/selected.cbor"
            self.seed()
            with connect(store(self.root, name)) as db, db:
                db.execute("INSERT INTO schema_migrations VALUES(99,'x')" if table == "schema_migrations"
                           else "UPDATE meta SET value='99' WHERE key='schemaVersion'")
            self.before = originals(self.root)
            outcome = self.run_upgrade(status="refused", reason="newer-schema")
            self.assertIn(f"The {name} database has schema 99", outcome["detail"])
            self.assertFalse(self.area.exists())

    def test_uncheckpointed_changes_are_carried(self):
        self.seed()
        closed = {name: store(self.root, name) for name in ("library", "history")}
        for name, path in closed.items():
            held = sqlite3.connect(path)
            held.execute("PRAGMA journal_mode=WAL")
            held.execute("PRAGMA wal_autocheckpoint=0")
            with held:
                held.execute("UPDATE user_track_ratings SET rating_0_100=33" if name == "library"
                             else "INSERT INTO listens(id,listened_at,title,artist,track_json) VALUES(9,5,'t','a','{}')")
            # What a crash leaves: the main file and its WAL, without a clean close.
            kept = {suffix: Path(f"{path}{suffix}").read_bytes() for suffix in ("", "-wal")}
            held.close()
            for suffix, data in kept.items():
                Path(f"{path}{suffix}").write_bytes(data)
        self.before = originals(self.root)
        self.assertIn("library.sqlite-wal", self.before)
        files = tree(self.root)
        self.run_upgrade("--check", status="ready")
        self.assertEqual(originals(self.root), self.before)
        self.assertEqual(tree(self.root), files)
        self.equal_counts(self.run_upgrade(status="upgraded"), {"ratings": 2, "listens": 5})

    def test_space_is_checked_first(self):
        self.seed()
        files = tree(self.root)
        extra = {"preload": FAULTS, "UPGRADE_FAULT_FREE": str(30 << 20)}
        checked = self.run_upgrade("--check", status="refused", reason="space", **extra)
        self.assertRegex(checked["detail"], r"^The upgrade needs \d+ MB of free space in .* and finds 30 MB\.$")
        self.run_upgrade(status="refused", reason="space", **extra)
        self.assertEqual(tree(self.root), files)
        # A refusal is not a failure: the next start looks again.
        self.run_upgrade(status="upgraded")

    def test_estimate_is_enough(self):
        # The first releases had only the library. The other stores are created.
        for release in ("2026.05.23", "2026.9.11"):
            with self.subTest(release=release):
                self.root = self.trial / release
                self.selected = self.root / "data/generations/selected.cbor"
                self.seed(RELEASES[release])
                needed = self.run_upgrade("--check", status="ready")["space_needed"]
                extra = {"preload": FAULTS, "UPGRADE_FAULT_FREE": str(-(-needed // 4096) * 4096)}
                self.run_upgrade("--check", status="ready", **extra)
                self.run_upgrade(status="upgraded", **extra)

    def test_space_of_the_state_folder_is_checked(self):
        self.seed(RELEASES["2026.05.23"])
        extra = {"preload": FAULTS, "UPGRADE_FAULT_FREE": "4096", "UPGRADE_FAULT_FREE_BELOW": str(self.root / "state")}
        for options in ((), ("--check",)):
            outcome = self.run_upgrade(*options, status="refused", reason="space", **extra)
            self.assertIn(f"free space in {self.root / 'state'} and finds", outcome["detail"])
        self.run_upgrade(status="upgraded")

    def test_missing_space_is_never_remembered(self):
        self.seed()
        self.assertIsNone(call(CALLER, self.root, "--kill", "clean"))
        self.selected.unlink()
        (self.root / "data/generations/.legacy-settled.json").unlink(missing_ok=True)
        # The state of a switch that ended before it was published. Finishing it needs a private copy again.
        state = self.area / "state.json"
        recorded = json.loads(state.read_text())
        recorded["conversion"]["runtime"] = "unpublished"
        state.write_text(json.dumps(recorded))
        for free in (30 << 20, 1 << 20):
            self.run_upgrade(status="refused", reason="space", preload=FAULTS, UPGRADE_FAULT_FREE=str(free))
        self.assertNotIn("failure", json.loads((self.area / "state.json").read_text()))
        self.run_upgrade(status="upgraded")
        content(self.root)

    def test_own_leftovers_are_removed_before_space_is_measured(self):
        self.seed()
        needed = self.run_upgrade("--check", status="ready")["space_needed"]
        self.assertIsNone(call(CALLER, self.root, "--kill", "verify"))
        workspace = self.area / "workspace"
        used = sum(path.lstat().st_blocks * 512 for path in workspace.rglob("*"))
        self.assertGreater(used, 1 << 20)
        # What the working files hold counts as free, because a run removes them.
        self.run_upgrade("--check", status="ready", preload=FAULTS, UPGRADE_FAULT_FREE=str(needed - used + 8192))
        self.run_upgrade(status="refused", reason="space", preload=FAULTS, UPGRADE_FAULT_FREE=str(30 << 20))
        self.assertFalse(workspace.exists())
        self.run_upgrade(status="upgraded")

    def test_busy_profile_waits(self):
        self.seed()
        held = sqlite3.connect(store(self.root, "history"))
        held.execute("BEGIN EXCLUSIVE")
        self.run_upgrade(status="refused", reason="busy")
        held.rollback()
        held.close()
        result = subprocess.run([CALLER, "--together"], env=profile.environment(self.root),
                                capture_output=True, text=True, timeout=60)
        outcomes = [json.loads(line) for line in result.stdout.splitlines()]
        self.assertEqual(len(outcomes), 2, result)
        self.assertIn("upgraded", [outcome["status"] for outcome in outcomes])
        for outcome in outcomes:
            self.assertTrue(outcome["status"] in ("upgraded", "already-on-core") or outcome["reason"] == "busy", outcome)
        content(self.root)

    def test_stop_and_kill_in_every_phase(self):
        self.seed(RELEASES["2026.06.11"])
        reference = None
        kept = self.trial / "kept"
        self.root.rename(kept)
        for option in ("--stop", "--kill"):
            for phase in PHASES + (("clean",) if option == "--kill" else ()):
                with self.subTest(option=option, phase=phase):
                    shutil.rmtree(self.root, ignore_errors=True)
                    shutil.copytree(kept, self.root)
                    outcome = call(CALLER, self.root, option, phase)
                    self.assertEqual(outcome and outcome["status"], "stopped" if option == "--stop" else None)
                    if option == "--stop":
                        self.assertFalse(self.selected.exists())
                        self.assertEqual(pairs(self.root), [])
                        self.assertFalse((self.root / "data/generations/.legacy-adoption.json").exists())
                    final = call(CALLER, self.root)
                    self.assertEqual(final["status"], "already-on-core" if phase == "clean" else "upgraded", final)
                    found = content(self.root)
                    reference = reference or found
                    self.assertEqual(found, reference)
                    self.assertEqual({n: d for n, d in originals(self.root).items() if n in self.before}, self.before)

    def test_difference_stops_the_switch_and_is_remembered(self):
        rows = {
            "library.sqlite": ("INSERT INTO user_track_ratings VALUES('/elsewhere.flac',40,'x')", "2 ratings instead of 3"),
            "playlists.sqlite": ("INSERT INTO playlists(id,name,created_at,updated_at) VALUES(9,'More',1,1)", "1 playlists instead of 2"),
            "history.sqlite": ("DELETE FROM listens WHERE id=4", "4 listens instead of 3"),
            "state.sqlite": ("DELETE FROM settings WHERE key='queue.state'", "3 queue places instead of 0"),
        }
        self.seed()
        for name, (change, said) in rows.items():
            with self.subTest(store=name):
                outcome = self.run_upgrade("--requested", "--spoil", name, change, status="failed", reason="counts-differ")
                self.assertIn(said, outcome["detail"])
                self.assertEqual(pairs(self.root), [])
                self.assertFalse((self.area / "workspace").exists())
        # The next start does not repeat it. A request or another version does.
        again = self.run_upgrade(status="failed", reason="counts-differ")
        self.assertIn(said, again["detail"])
        self.assertNotIn("counts", again)
        self.run_upgrade("--check", status="failed", reason="counts-differ")
        state = self.area / "state.json"
        recorded = json.loads(state.read_text())
        recorded["failure"]["version"] = "another version"
        state.write_text(json.dumps(recorded))
        self.run_upgrade("--check", status="ready")
        self.run_upgrade(status="upgraded")
        self.assertFalse(state.exists())

    def test_repeated_crashes_end_in_a_recorded_failure(self):
        self.seed()
        for _ in range(3):
            self.assertIsNone(call(CALLER, self.root, "--kill", "switch"))
        self.run_upgrade(status="failed", reason="interrupted")
        self.run_upgrade(status="failed", reason="interrupted")
        self.assertFalse((self.root / "data/generations/.legacy-adoption.json").exists())
        self.run_upgrade("--requested", status="upgraded")

    def test_choice_for_the_old_storage(self):
        self.seed()
        self.assertEqual(subprocess.run([CALLER, "--choose-old"], env=profile.environment(self.root)).returncode, 0)
        self.run_upgrade(status="stays-on-old-storage")
        self.run_upgrade("--check", status="stays-on-old-storage")
        self.run_upgrade("--requested", status="upgraded")

    def edit_in_player(self, generation, song, rating, playlist):
        with self.player(generation) as request:
            request("rate", path=self.songs[song], rating=rating)
            request("playlist-create", name=playlist, paths=[self.songs[song]])

    def edits(self):
        """The ratings and playlists that the older library holds."""
        with connect(store(self.root, "library")) as library, connect(store(self.root, "playlists")) as playlists:
            ratings = dict(library.execute("SELECT track_path,rating_0_100 FROM user_track_ratings"))
            return ([ratings.get(song) for song in self.songs[:3]],
                    {name for (name,) in playlists.execute("SELECT name FROM playlists")} & {"First", "Second", "Third"})

    def seed_for_return(self):
        self.seed()
        self.media.mkdir()
        self.songs = [str(self.media / f"{n}.flac") for n in range(1, 4)]
        with connect(store(self.root, "library")) as db, db:
            for song in map(Path, self.songs):
                rated_flac(song, "0")
                db.execute("UPDATE tracks SET file_size=?,file_mtime=? WHERE path=?",
                           (song.stat().st_size, int(song.stat().st_mtime), str(song)))
        self.before = originals(self.root)
        self.run_upgrade(status="upgraded")
        self.edit_in_player("selected", 0, 20, "First")

    def test_every_edit_survives_the_way_back_and_another_upgrade(self):
        self.seed_for_return()
        self.cli("legacy-bridge", "go-back")
        self.assertEqual(self.edits()[0][0], 20)
        self.edit_in_player("legacy", 1, 60, "Second")
        self.before = originals(self.root)
        files = tree(self.root)
        self.run_upgrade(status="stays-on-old-storage")
        self.run_upgrade("--check", status="stays-on-old-storage")
        self.assertEqual(tree(self.root), files)
        self.run_upgrade("--requested", "--check", status="ready")
        self.run_upgrade("--requested", status="upgraded")
        self.edit_in_player("selected", 2, 40, "Third")
        self.cli("legacy-bridge", "go-back")
        self.assertEqual(self.edits(), ([20, 60, 40], {"First", "Second", "Third"}))
        self.before = originals(self.root)
        self.run_upgrade(status="stays-on-old-storage")
        self.assertEqual(len(list((self.root / "data").glob("go-back-*/generations"))), 2)

    def test_interrupted_return_is_finished_first(self):
        note = self.root / "data/legacy-return.json"

        def stop_return(step):
            stopped = subprocess.run([RETURN, "stopAt"], capture_output=True, text=True, timeout=60, env=profile.environment(
                self.root, MUZAITEN_RETURN_STEP=step, MUZAITEN_RETURN_ACTION="kill"))
            self.assertEqual(stopped.returncode, -9, stopped)
            self.assertFalse(json.loads(note.read_text()).get("complete"))

        def refused(*options):
            before = profile.fingerprint(self.root / "data")
            outcome = call(CALLER, self.root, *options)
            self.assertEqual((outcome["status"], outcome["reason"]), ("refused", "interrupted-return"), outcome)
            self.assertIn("go-back again", outcome["detail"])
            self.assertEqual(profile.fingerprint(self.root / "data"), before)

        self.seed_for_return()
        # Before its switch the newer library is still selected.
        stop_return("library-set-aside")
        for options in ((), ("--check",), ("--requested",)):
            refused(*options)
        # After it the older library is in use, with the changes.
        stop_return("switched")
        self.assertEqual(self.edits(), ([20, 55, None], {"First"}))
        self.before = originals(self.root)
        self.run_upgrade(status="stays-on-old-storage")
        # Without its folder the record proves nothing.
        (archive,) = (self.root / "data").glob("go-back-*/generations")
        archive.parent.rename(self.trial / "away")
        self.run_upgrade(status="stays-on-old-storage")
        refused("--requested")
        (self.trial / "away").rename(archive.parent)
        self.run_upgrade("--requested", status="upgraded")
        self.assertTrue(json.loads(note.read_text())["complete"])
        self.edit_in_player("selected", 1, 60, "Second")
        self.cli("legacy-bridge", "go-back")
        self.assertEqual(self.edits(), ([20, 60, None], {"First", "Second"}))

    def edit_everything(self):
        """What a listener does with the new library, and the older player with the old one."""
        (pair,) = pairs(self.root)
        with connect(pair / "bridge-runtime/data/library.sqlite") as db, db:
            self.assertEqual(db.execute("UPDATE app_settings SET value='mine' WHERE key='library.view'").rowcount, 1)
        with connect(store(self.root, "library")) as db, db:
            db.execute("UPDATE user_track_ratings SET rating_0_100=33")
        self.before = originals(self.root)
        return pair

    def assert_kept(self, pair, reason="unproven-switch", checks=True):
        before = profile.fingerprint(self.root / "data/generations")
        for arguments in ((), ("--requested",)) + ((("--check",),) if checks else ()):
            outcome = call(CALLER, self.root, *arguments)
            self.assertEqual((outcome["status"], outcome.get("reason")), ("refused", reason), outcome)
            self.assertIn(str(self.root / "data/generations"), outcome["detail"])
            self.assertEqual(profile.fingerprint(self.root / "data/generations"), before)
        self.assertEqual(pairs(self.root), [pair])

    def test_used_pair_without_its_pointer_is_kept(self):
        # A run that ended after the switch leaves the driver's own record of it behind.
        for case in ("finished", "unsettled", "no receipt", "ended early", "runtime only", "pair only", "no phase", "odd phase"):
            with self.subTest(case=case):
                self.root = self.trial / case
                self.selected = self.root / "data/generations/selected.cbor"
                self.area = self.root / "data/legacy-upgrade"
                self.seed()
                early = case not in ("finished", "unsettled", "no receipt")
                self.assertEqual(call(CALLER, self.root, *(("--kill", "clean") if early else ())) is None, early)
                pair = pairs(self.root)[0]
                if case == "pair only":
                    with connect(pair / "history.sqlite") as db, db:
                        db.execute("CREATE TABLE mine(x)")
                elif case == "runtime only":
                    with connect(pair / "bridge-runtime/state/state.sqlite") as db, db:
                        db.execute("INSERT INTO settings VALUES('mine','1','x')")
                else:
                    self.edit_everything()
                self.selected.unlink()
                if case != "finished":
                    (self.root / "data/generations/.legacy-settled.json").unlink(missing_ok=True)
                if case == "no receipt":
                    (self.root / "data/generations/.legacy-adoption.json").unlink()
                if case.endswith("phase"):
                    state = self.area / "state.json"
                    recorded = json.loads(state.read_text())
                    del recorded["conversion"]["runtime"]
                    if case == "odd phase":
                        recorded["conversion"]["runtime"] = 0
                    state.write_text(json.dumps(recorded))
                # Only a run reads the whole pair.
                self.assert_kept(pair, checks=case != "pair only")

    def test_unused_pair_of_a_begun_switch_is_replaced(self):
        self.seed()
        self.assertIsNone(call(CALLER, self.root, "--kill", "clean"))
        self.selected.unlink()
        (self.root / "data/generations/.legacy-settled.json").unlink(missing_ok=True)
        self.run_upgrade(status="upgraded")
        content(self.root)

    def test_busy_pair_is_not_taken_back(self):
        self.seed()
        self.assertIsNone(call(CALLER, self.root, "--kill", "clean"))
        self.selected.unlink()
        (self.root / "data/generations/.legacy-settled.json").unlink(missing_ok=True)
        (pair,) = pairs(self.root)
        with open(self.root / f"data/generations/{pair.name}.lock", "r+") as lease:
            fcntl.flock(lease, fcntl.LOCK_EX)
            self.run_upgrade(status="refused", reason="busy")
            self.assertEqual(pairs(self.root), [pair])
        self.run_upgrade(status="upgraded")
        content(self.root)

    def test_half_written_stage_needs_its_record(self):
        def spoiled(stage, record):
            # What a crash between two writes of a new store leaves.
            core = next(stage.rglob("core.sqlite"))
            core.write_bytes(core.read_bytes()[:5000])
            (stage / "half-written.tmp").write_bytes(b"x")
            return ()

        def missing(stage, record):
            record.unlink()
            return stage,

        def half_written(stage, record):
            record.write_bytes(record.read_bytes()[:40])
            return stage, record

        def empty(stage, record):
            record.write_bytes(b"")
            return stage, record

        def replaced(stage, record):
            stage.rename(self.trial / "moved")
            shutil.copytree(self.trial / "moved", stage)
            shutil.rmtree(self.trial / "moved")
            return stage, record

        def forgotten(stage, record):
            (self.area / "state.json").unlink()
            return stage, record

        for case in (spoiled, missing, half_written, empty, replaced, forgotten):
            with self.subTest(case=case.__name__):
                self.root = self.trial / case.__name__
                self.area = self.root / "data/legacy-upgrade"
                self.selected = self.root / "data/generations/selected.cbor"
                self.seed()
                self.assertIsNone(call(CALLER, self.root, "--kill", "verify"))
                (stage,) = self.area.glob("workspace/.muzaiten-restore-localgen_*")
                kept = case(stage, self.area / "workspace/.muzaiten-restore.owner")
                before = profile.fingerprint(stage) if kept else None
                outcome = self.run_upgrade(status="upgraded")
                content(self.root)
                left = outcome.get("left_alone", [])
                self.assertEqual(len(left), len(kept), left)
                if kept:
                    self.assertIn(str(stage), left)
                    self.assertEqual(profile.fingerprint(stage), before)
                else:
                    self.assertFalse(list(self.area.glob("workspace/.muzaiten-restore*")))
                self.run_upgrade(status="already-on-core", reason="not-checked")

    def test_reviewed_operation_with_a_similar_name_is_left_alone(self):
        self.seed()
        workspace = self.trial / "reviewed"
        workspace.mkdir(mode=0o700)
        command = ("--json", "legacy-bridge")
        digest = json.loads(self.cli(*command, "inspect").stdout)["source_digest"]
        prepared = json.loads(self.cli(*command, "prepare", workspace, "upgrade-jazz", digest).stdout)
        confirm = (*command, "confirm", workspace, "upgrade-jazz", digest, prepared["preparation_digest"], "--prior", "legacy")
        self.cli(*confirm)
        # The state of a confirmation that ended just before it published the selection.
        self.selected.unlink()
        (self.root / "data/generations/.legacy-settled.json").unlink(missing_ok=True)
        (pair,) = pairs(self.root)
        self.assert_kept(pair, "reviewed-adoption")
        self.assertIn("legacy-bridge confirm", call(CALLER, self.root)["detail"])
        self.assertFalse(self.area.exists())
        self.assertEqual(json.loads(self.cli(*confirm).stdout)["selected"], pair.name)

    def test_damaged_selection_is_reported(self):
        def truncated(selected):
            selected.write_bytes(b"truncated")

        def dangling(selected):
            selected.unlink()
            selected.symlink_to(self.trial / "nowhere")

        def conflicting(selected):
            shutil.copy2(selected, selected.with_name(".legacy-rollback.cbor"))

        def pair_missing(selected):
            pairs(self.root)[0].rename(self.trial / "elsewhere")

        def core_unreadable(selected):
            (pairs(self.root)[0] / "core.sqlite").write_bytes(b"not a database" * 100)

        def ledger_missing(selected):
            (pairs(self.root)[0] / "bridge-runtime/state/scrobble-delivery.sqlite").rename(self.trial / "ledger")

        def runtime_library_missing(selected):
            (pairs(self.root)[0] / "bridge-runtime/data/library.sqlite").rename(self.trial / "library")

        def runtime_state_missing(selected):
            (pairs(self.root)[0] / "bridge-runtime/state/state.sqlite").rename(self.trial / "state")

        for damage in (truncated, dangling, conflicting, pair_missing, core_unreadable, ledger_missing,
                       runtime_library_missing, runtime_state_missing):
            with self.subTest(damage=damage.__name__):
                self.root = self.trial / damage.__name__
                self.selected = self.root / "data/generations/selected.cbor"
                self.seed()
                # The working files of this upgrade still wait for their removal.
                self.assertIsNone(call(CALLER, self.root, "--kill", "clean"))
                self.edit_everything()
                damage(self.selected)
                before = profile.fingerprint(self.root)
                for option in ((), ("--requested",), ("--check",)):
                    outcome = call(CALLER, self.root, *option)
                    self.assertEqual((outcome["status"], outcome.get("reason")), ("refused", "damaged-selection"), outcome)
                    self.assertIn(str(self.root / "data"), outcome["detail"])
                self.assertEqual(profile.fingerprint(self.root), before)

    def test_pair_that_does_not_open_is_not_called_checked(self):
        self.seed()
        self.assertIsNone(call(CALLER, self.root, "--kill", "clean"))
        (pair,) = pairs(self.root)
        # A last reader that leaves takes the WAL index along.
        with connect(pair / "core.sqlite") as db:
            db.execute("SELECT count(*) FROM sqlite_master").fetchall()
        before = profile.fingerprint(self.root)
        for option in ((), ("--requested",), ("--check",)):
            outcome = self.run_upgrade(*option, status="already-on-core", reason="not-checked")
            self.assertIn("could not be checked", outcome["detail"])
            self.assertEqual(profile.fingerprint(self.root), before)

    def test_working_folder_is_checked_before_it_is_cleaned(self):
        elsewhere = self.trial / "elsewhere"

        def linked(workspace):
            workspace.symlink_to(elsewhere)

        def shared(workspace):
            workspace.mkdir()
            workspace.chmod(0o755)
            (workspace / ".legacy-lineage.sqlite").write_bytes(b"mine")

        def registry_folder(workspace):
            (workspace / ".legacy-lineage.sqlite").mkdir(parents=True)
            (workspace / ".legacy-lineage.sqlite/keep").write_bytes(b"mine")
            workspace.chmod(0o700)

        def registry_link(workspace):
            workspace.mkdir(mode=0o700)
            (workspace / ".legacy-lineage.sqlite-journal").symlink_to(elsewhere / "keep")

        elsewhere.mkdir(mode=0o700)
        for name in (".legacy-lineage.sqlite", "keep"):
            (elsewhere / name).write_bytes(b"mine")
        kept = profile.fingerprint(elsewhere)
        for case in (linked, shared, registry_folder, registry_link):
            for finished in (False, True):
                with self.subTest(case=case.__name__, finished=finished):
                    self.root = self.trial / f"{case.__name__}-{finished}"
                    self.area = self.root / "data/legacy-upgrade"
                    self.selected = self.root / "data/generations/selected.cbor"
                    self.seed()
                    workspace = self.area / "workspace"
                    if finished:
                        self.assertIsNone(call(CALLER, self.root, "--kill", "clean"))
                        shutil.rmtree(workspace)
                    else:
                        self.area.mkdir(mode=0o700)
                    case(workspace)
                    before = profile.fingerprint(workspace)
                    if finished:
                        self.run_upgrade(status="already-on-core")
                    else:
                        outcome = self.run_upgrade(status="refused", reason="unsafe-profile")
                        self.assertIn(str(workspace), outcome["detail"])
                    self.assertEqual(profile.fingerprint(workspace), before)
                    self.assertEqual(profile.fingerprint(elsewhere), kept)

    def test_profile_in_the_working_area_is_kept(self):
        places = {name: self.trial / "own" / name for name in ("data", "state", "cache", "config")}
        ordinary = {f"XDG_{name.upper()}_HOME": str(path) for name, path in places.items()}
        env = {key: value for key, value in os.environ.items() if not key.startswith("MUZAITEN_")} | ordinary

        def upgrade(**extra):
            result = subprocess.run([CTL, "--json", "legacy-bridge", "upgrade"], env=env | extra,
                                    capture_output=True, text=True, timeout=60)
            return json.loads(result.stdout)

        area = places["data"] / "muzaiten/legacy-upgrade"
        nested = area / "workspace/test-library"
        nested.parent.mkdir(parents=True, mode=0o700)
        for parent in (places["data"] / "muzaiten", area, area / "workspace"):
            parent.chmod(0o700)
        seed(nested, NEWEST, self.media)
        refused = upgrade(MUZAITEN_STATE_ROOT=str(nested))
        self.assertEqual((refused["status"], refused["reason"]), ("refused", "unsafe-profile"), refused)
        # A name of the kind that the upgrade uses proves nothing either.
        foreign = area / "workspace/prepared-upgrade-01234567-89ab-4cde-8f01-23456789abcd"
        shutil.copytree(nested, foreign)
        before = profile.fingerprint(nested), profile.fingerprint(foreign)
        seed(self.root, NEWEST, self.media)
        for name in ("library", "playlists", "history"):
            shutil.move(store(self.root, name), places["data"] / "muzaiten")
        (places["state"] / "muzaiten").mkdir(parents=True, mode=0o700)
        shutil.move(store(self.root, "state"), places["state"] / "muzaiten")
        outcome = upgrade()
        self.assertEqual(outcome["status"], "upgraded", outcome)
        self.assertEqual((profile.fingerprint(nested), profile.fingerprint(foreign)), before)
        self.assertEqual(outcome["left_alone"], [str(foreign), str(nested)])

    def current_queue(self):
        """The songs of the current queue in order, the place that plays and the place for the next addition."""
        (pair,) = pairs(self.root)
        with connect(pair / "core.sqlite") as core, connect(self.area / "workspace/.legacy-lineage.sqlite") as lineage:
            paths = dict(lineage.execute("SELECT id,coordinate FROM assigned WHERE kind='file'"))
            cursor = core.execute("SELECT current_index,play_next_index FROM ops_queue_doc WHERE role='current'").fetchone()
            places = core.execute("""SELECT i.public_id FROM occurrence o JOIN identity i ON i.rid=o.bound_to_rid
                JOIN ops_queue_doc q USING(playlist_rid) WHERE q.role='current' AND o.current=1 ORDER BY o.place""")
            return [paths[file] for (file,) in places], *cursor

    def test_damaged_database_is_refused_by_name(self):
        cases = [("2026.07.07", "library", table) for table in ("user_track_ratings", "app_settings", "tracks", "content_group_pins")]
        cases += [("2026.07.07", "history", "listens"), ("2026.08.19", "history", "listen_deliveries"),
                  ("2026.06.11", "playlists", "playlist_items"), ("2026.05.24", "library", "app_settings"),
                  ("2026.05.29", "library", "track_metadata"), ("2026.9.11", "state", "settings")]
        cases += [("2026.07.07", name, None) for name in profile.STORES]
        for number, (release, name, table) in enumerate(cases):
            with self.subTest(release=release, store=name, table=table):
                self.root = self.trial / str(number)
                self.selected = self.root / "data/generations/selected.cbor"
                self.seed(RELEASES[release])
                damaged = store(self.root, name)
                if table:
                    with connect(damaged) as db, db:
                        db.execute(f"DROP TABLE {table}")
                else:
                    damaged.write_bytes(b"")
                self.before = originals(self.root)
                for option in ("--check", "--requested"):
                    outcome = self.run_upgrade(option, status="refused", reason=f"{name}-database")
                    self.assertIn(str(damaged), outcome["detail"])
                    self.assertIn(table or "empty", outcome["detail"])
                self.assertFalse((self.root / "data/legacy-upgrade").exists())

    def test_journal_without_its_database_is_seen_by_the_check(self):
        for suffix in ("-wal", "-shm", "-journal"):
            with self.subTest(suffix=suffix):
                self.root = self.trial / suffix
                self.selected = self.root / "data/generations/selected.cbor"
                self.seed(RELEASES["2026.07.07"])
                history = store(self.root, "history")
                history.rename(f"{history}{suffix}")
                self.before = originals(self.root)
                for option in ("--check", "--requested"):
                    outcome = self.run_upgrade(option, status="refused", reason="history-database")
                    self.assertIn("its journal is present", outcome["detail"])

    def test_long_queue_is_carried(self):
        self.seed()
        places = [{"path": f"{self.media}/{number % 5 + 1}.flac", "title": f"Song {number}", "artistName": "An artist",
                   "albumTitle": "An album with a name of ordinary length", "durationMs": 180_000} for number in range(35_000)]
        value = json.dumps({"queueId": "current", "tracks": places})
        self.assertGreater(len(value), 5 << 20)
        with connect(store(self.root, "state")) as db, db:
            db.execute("UPDATE settings SET value=? WHERE key='queue.state'", (value,))
        self.before = originals(self.root)
        self.equal_counts(self.run_upgrade(status="upgraded"), {"queue_places": 35_000})

    def test_oversized_queue_place_is_refused(self):
        self.seed()
        place = {"path": f"{self.media}/1.flac", "title": "x" * (5 << 20)}
        with connect(store(self.root, "state")) as db, db:
            db.execute("UPDATE settings SET value=? WHERE key='queue.state'", (json.dumps({"tracks": [place]}),))
        self.before = originals(self.root)
        self.assertIn("record limit", self.run_upgrade(status="failed", reason="storage")["detail"])

    def test_setting_names_are_matched_by_whole_words(self):
        carried = {"search.tokenizer", "ui.secretary", "keyboard.passwordless", "monkey.api", "playback.cookiecutter"}
        left_out = {"example.api-key", "example.session-key", "example.apiKey", "example.api_key", "example.APIKEY",
                    "example.session.key", "example.accesstoken", "example.auth-tokens", "example.clientSecret",
                    "example.private-key", "example.Credentials", "example.pass-phrase"}
        self.seed()
        with connect(store(self.root, "library")) as db, db:
            db.executemany("INSERT INTO app_settings VALUES(?,'synthetic','x')", [(key,) for key in carried | left_out])
        self.before = originals(self.root)
        self.run_upgrade(status="upgraded")
        (pair,) = pairs(self.root)
        with connect(pair / "bridge-runtime/data/library.sqlite") as db:
            held = {key for (key,) in db.execute("SELECT key FROM app_settings")}
        self.assertEqual((carried - held, left_out & held), (set(), set()))

    def test_a_replaced_file_gives_no_exact_rating(self):
        self.media.mkdir()
        songs = {number: self.media / f"{number}.flac" for number in (3, 4)}
        for song in songs.values():
            rated_flac(song, "85")
        self.seed()
        scanned = int(songs[4].stat().st_ctime) + 1
        with connect(store(self.root, "library")) as db, db:
            for number, song in songs.items():
                info = song.stat()
                db.execute("UPDATE tracks SET file_size=?,file_mtime=?,codec='flac',rating_0_100=90,scanned_at="
                           "datetime(?,'unixepoch'),rating_source='musicbee-compatible' WHERE id=?",
                           (info.st_size, int(info.st_mtime), scanned, number))
        time.sleep(max(0, scanned + 1.1 - time.time()))
        # Another song of the same size, moved over the scanned one with the same time.
        other, info = self.media / "other.flac", songs[3].stat()
        rated_flac(other, "94")
        os.utime(other, ns=(info.st_atime_ns, info.st_mtime_ns))
        other.rename(songs[3])
        self.before = originals(self.root)
        self.assertEqual(songs[3].stat().st_size, info.st_size)
        self.run_upgrade(status="upgraded")
        (pair,) = pairs(self.root)
        with connect(pair / "core.sqlite") as core, connect(self.area / "workspace/.legacy-lineage.sqlite") as lineage:
            ratings = {}
            for number in (1, 2, 3, 4):
                (subject,) = lineage.execute("SELECT id FROM assigned WHERE kind='recording' AND coordinate=?",
                                             (f"{self.media}/{number}.flac",)).fetchone()
                ratings[number] = [decode(body)["value"] for (body,) in core.execute("""SELECT r.body FROM annotation_key k
                    JOIN annotation_head h USING(k) JOIN record r ON r.rid=h.rid JOIN identity i ON i.rid=k.subject_rid
                    WHERE k.kind='rating/1' AND i.public_id=?""", (subject,))]
        self.assertEqual(ratings, {1: [80], 2: [55], 3: [], 4: [85]})

    def test_delivery_ledger_grows_with_the_history(self):
        self.seed()
        with connect(store(self.root, "history")) as db, db:
            snapshot = json.dumps({"path": f"{self.media}/1.flac", "title": "Song", "artist": "a" * 4_000_000})
            for number in range(100, 107):
                db.execute("INSERT INTO listens(id,listened_at,title,artist,track_json) VALUES(?,?,'Song','An artist',?)",
                           (number, number, snapshot))
                db.executemany("INSERT INTO listen_deliveries(listen_id,destination_id,sent) VALUES(?,?,1)",
                               ((number, f"synthetic-{destination}") for destination in range(20)))
        self.before = originals(self.root)
        self.run_upgrade(status="upgraded")
        (pair,) = pairs(self.root)
        self.assertGreater((pair / "bridge-runtime/state/scrobble-delivery.sqlite").stat().st_size, 512 << 20)

    def test_present_folders_are_read_and_absent_ones_never_block(self):
        self.seed()
        self.media.mkdir()
        # The second song has a tag and no rating of its own in the library.
        song = self.media / "3.flac"
        rated_flac(song, "85")
        info = song.stat()
        gone = self.trial / "unplugged"
        with connect(store(self.root, "library")) as db, db:
            db.execute("UPDATE tracks SET file_size=?,file_mtime=?,codec='flac',rating_0_100=90,"
                       "scanned_at=datetime(?,'unixepoch'),rating_source='musicbee-compatible' WHERE path=?",
                       (info.st_size, int(info.st_mtime), int(info.st_ctime) + 1, str(song)))
            for path in (gone, self.trial / "empty mount"):
                db.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,'x')", (str(path),))
            db.execute("INSERT INTO tracks(id,path,parent_dir,filename,file_size,file_mtime,scanned_at)"
                       " VALUES(9,?,?,'away.flac',10,10,'x')", (str(gone / "away.flac"), str(gone)))
        (self.trial / "empty mount").mkdir()
        self.before = originals(self.root)
        outcome = self.run_upgrade(status="upgraded")
        self.assertEqual(outcome["absent_folders"], [str(gone), str(self.trial / "empty mount")])
        self.equal_counts(outcome, {"files": 6})
        (pair,) = pairs(self.root)
        with connect(pair / "core.sqlite") as core:
            self.assertEqual(core.execute("SELECT count(*) FROM evidence WHERE kind='org.muzaiten.raw-rating/1'").fetchone(), (1,))
            self.assertEqual(core.execute("""SELECT count(*) FROM annotation_head h JOIN annotation_key k USING(k)
                WHERE k.kind='rating/1'""").fetchone(), (3,))
        after = song.stat()
        self.assertEqual((after.st_size, after.st_mtime_ns, after.st_ino), (info.st_size, info.st_mtime_ns, info.st_ino))


if __name__ == "__main__":
    unittest.main()
