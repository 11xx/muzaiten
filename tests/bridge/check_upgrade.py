"""One call takes an old profile to a selected Core and History pair."""

import hashlib
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
sys.path.insert(0, str(Path(__file__).resolve().parent))
CTL = Path(sys.argv.pop(1)).resolve()
APP = Path(os.path.abspath(sys.argv.pop(1)))
CONTRACT, CALLER, FAULTS = (Path(sys.argv.pop(1)).resolve() for _ in range(3))
import legacy_fixture
import upgrade_profile as profile
from audio_fixture import rated_flac
from check_umber_ipc import UnixJsonClient, wait_for_runtime_ready
from upgrade_profile import RELEASES, call, connect, content, originals, pairs, seed, store, tree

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

        env = profile.environment(self.root, MUZAITEN_STORE_GENERATION=outcome["generation"])
        suffix = hashlib.sha1(str(self.root / "state").encode()).hexdigest()[:8]
        socket = Path(env["XDG_RUNTIME_DIR"]) / f"muzaiten-{suffix}.sock"
        with subprocess.Popen([APP], env=env) as player:
            try:
                wait_for_runtime_ready(socket, player)
                with UnixJsonClient(str(socket)) as client:
                    def request(command, **args):
                        return client.request({"command": command, "args": args})
                    request("hello", client_id="upgrade-test", actor_id="upgrade-test", access_tier="admin")
                    audio, radio = request("audio-profile-status"), request("radio-status")
                    ranking = request("ranking-config-get")
            finally:
                player.terminate()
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
        for release, versions in RELEASES.items():
            with self.subTest(release=release):
                self.root = self.trial / release
                self.selected = self.root / "data/generations/selected.cbor"
                self.seed(versions)
                checked = self.run_upgrade("--check", status="ready")
                for (name, found), version in zip(((n, checked["stores"][n]) for n in profile.STORES), versions):
                    self.assertEqual((found["present"], found["schema"]), (version is not None, version or 0), name)
                self.assertEqual(originals(self.root), self.before)
                outcome = self.run_upgrade(status="upgraded")
                self.equal_counts(outcome, profile.expected_counts(versions))
                content(self.root)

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

    def test_reviewed_adoption_is_left_alone(self):
        self.seed()
        generations = self.root / "data/generations"
        generations.mkdir(mode=0o700)
        receipt = generations / ".legacy-adoption.json"
        receipt.write_text(json.dumps({"generation": "x", "input": {"operation": "by-hand"}}))
        outcome = self.run_upgrade("--requested", status="refused", reason="reviewed-adoption")
        self.assertIn("legacy-bridge confirm", outcome["detail"])
        self.assertTrue(receipt.exists())
        self.assertFalse(self.area.exists())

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
                       "rating_source='musicbee-compatible' WHERE path=?",
                       (info.st_size, int(info.st_mtime), str(song)))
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
