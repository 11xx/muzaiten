"""Sound analysis of a library kept in Core: scanned songs, carried-over songs and older results."""

from contextlib import closing
import json
import math
import os
from pathlib import Path
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest
import wave

# The runtime is a symlink whose name selects the program, so no path is resolved.
FEATURES, SCANNER, RUNTIME, CONTRACT = (Path(os.path.abspath(arg)) for arg in sys.argv[1:5])
del sys.argv[1:5]
argv, sys.argv = sys.argv, [sys.argv[0], str(FEATURES), str(RUNTIME), str(CONTRACT)]
sys.path.insert(0, str(Path(__file__).resolve().parent / "bridge"))
# Named through the module, so that unittest does not collect its cases here.
import check_migrated_playback as migrated
sys.argv = argv


def tone(path, frequency):
    rate = 22050
    samples = (int(12000 * math.sin(2 * math.pi * frequency * i / rate) * (0.6 + 0.4 * math.sin(i / 900)))
               for i in range(rate * 4))
    with wave.open(str(path), "wb") as audio:
        audio.setnchannels(1)
        audio.setsampwidth(2)
        audio.setframerate(rate)
        audio.writeframes(b"".join(struct.pack("<h", value) for value in samples))


def rows(store):
    with closing(sqlite3.connect(store.as_uri() + "?mode=ro", uri=True)) as db:
        return {path: (status, group, sound) for path, status, group, sound in db.execute(
            "SELECT path, status, content_group_id, decode_hash FROM files")}


def features(env, *args, code=0):
    result = subprocess.run([str(FEATURES), "features", *map(str, args)], env=env, capture_output=True, text=True,
                            timeout=60)
    if result.returncode != code:
        raise AssertionError(f"{args}: exit {result.returncode}, expected {code}\n{result.stderr}")
    return result


def refresh(env, *args):
    return json.loads(features(env, "refresh", "--no-semantic", "--jobs", 1, "--json", *args).stdout)


class CoreAnalysis(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="features-core-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.media = self.root / "media"
        self.media.mkdir()
        self.profile = self.root / "profile"
        self.store = self.profile / "data/features.sqlite"
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")}
        # An installed helper or model cache of the account takes no part.
        self.env.update(MUZAITEN_STATE_ROOT=str(self.profile), MUZAITEN_DEMO_SILENT_AUDIO="1",
                        HOME=str(self.root / "home"), XDG_CACHE_HOME=str(self.root / "home/cache"),
                        XDG_DATA_HOME=str(self.root / "home/data"))
        self.requests = self.root / "requests"
        self.provider = self.root / "provider"
        self.provider.write_text(f"""#!{sys.executable}
import json, sys
request = json.load(sys.stdin)
with open({str(self.requests)!r}, "a") as log:
    print(request["operation"], file=log)
result = {{"capability": "clap", "protocol_versions": [1], "operations": ["capabilities", "model-download"]}}
print(json.dumps({{"protocol_version": 1, "request_id": request["request_id"], "event": "result", "result": result}}))
""")
        self.provider.chmod(0o755)

    def scan(self):
        """Create a Core library and scan the media folder into it. The older library gets no song."""
        result = subprocess.run([str(SCANNER), "--rating-publication-init", str(self.profile), str(self.media)],
                                env=self.env, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.generation = result.stdout.splitlines()[-1]
        self.env["MUZAITEN_STORE_GENERATION"] = self.generation
        with closing(sqlite3.connect(self.profile / "data/library.sqlite")) as older:
            self.assertEqual(older.execute("SELECT count(*) FROM tracks").fetchone(), (0,))

    def rescan(self):
        subprocess.run([str(SCANNER), "--rating-publication-rescan", str(self.profile), self.generation, str(self.media)],
                       env=self.env, capture_output=True, check=True, timeout=60)

    def test_song_known_only_to_core(self):
        first, second = self.media / "First light.wav", self.media / "Slow tide.wav"
        tone(first, 220)
        tone(second, 330)
        self.scan()
        report = refresh(self.env)
        self.assertEqual((report["scanned"], report["failed"]), (2, 0), report)
        analyzed = rows(self.store)
        self.assertEqual({path: status for path, (status, _, _) in analyzed.items()},
                         {str(first): "ok", str(second): "ok"})

        status = json.loads(features(self.env, "status", "--json").stdout)
        self.assertEqual(status["files"], 2, status)
        features(self.env, "status", "--semantic-only", "--provider", self.provider, "--json")
        features(self.env, "doctor", "--provider", self.provider, "--json")

        # The desktop names the stores of the profile that it opened.
        data = self.profile / "data"
        named = ("--library", data / "library.sqlite", "--state", self.profile / "state/state.sqlite",
                 "--features", self.store)
        report = refresh(self.env, *named)
        self.assertEqual((report["scanned"], report["skipped"]), (0, 2), report)

        third = self.media / "Paper lantern.wav"
        tone(third, 440)
        self.rescan()
        self.assertEqual(refresh(self.env, *named)["scanned"], 1)
        self.assertEqual({path: row for path, row in rows(self.store).items() if path != str(third)}, analyzed)

    def test_limit_follows_path_order(self):
        for name in ("c.wav", "a.wav", "b.wav"):
            tone(self.media / name, 200 + 20 * ord(name[0]))
        self.scan()
        self.assertEqual(refresh(self.env, "--limit", 2)["scanned"], 2)
        self.assertEqual(sorted(rows(self.store)), [str(self.media / name) for name in ("a.wav", "b.wav")])

    def test_another_library_file_is_read_as_given(self):
        song, other = self.media / "Core song.wav", self.root / "Older song.wav"
        tone(song, 260)
        tone(other, 390)
        self.scan()
        library = self.profile / "copy.sqlite"
        with closing(sqlite3.connect(library)) as db, db:
            db.execute("CREATE TABLE tracks(path TEXT, file_mtime INTEGER, file_size INTEGER, missing INTEGER,"
                       " scan_error TEXT, duration_ms INTEGER)")
            stat = other.stat()
            db.execute("INSERT INTO tracks VALUES(?,?,?,0,NULL,4000)", (str(other), int(stat.st_mtime), stat.st_size))
        self.assertEqual(refresh(self.env, "--library", library)["scanned"], 1)
        self.assertEqual(list(rows(self.store)), [str(other)])
        # A database that is read is never the one that is written.
        state = self.profile / "other-state.sqlite"
        state.write_bytes(library.read_bytes())
        for read in (("--library", library), ("--library", library, "--state", state)):
            before = read[-1].read_bytes()
            result = subprocess.run([str(FEATURES), "features", "refresh", "--no-semantic", *map(str, read),
                                     "--features", str(read[-1])], env=self.env, capture_output=True, text=True, timeout=60)
            self.assertNotEqual(result.returncode, 0, result)
            self.assertEqual(read[-1].read_bytes(), before)

    def test_pack_exchange(self):
        tone(self.media / "Glass orchard.wav", 280)
        self.scan()
        refresh(self.env)
        pack = self.root / "sound.jsonl"
        exported = json.loads(features(self.env, "pack", "export", pack, "--json").stdout)
        self.assertEqual(exported["exported"], 1, exported)
        imported = json.loads(features(self.env, "pack", "import", pack, "--dry-run", "--json").stdout)
        self.assertEqual(imported["operation"], "import", imported)

    def test_analysis_never_writes_into_another_store(self):
        tone(self.media / "Tin river.wav", 310)
        self.scan()
        data = self.profile / "data"
        alias = self.profile / "features-link.sqlite"
        os.link(self.profile / "state/state.sqlite", alias)
        core = next((data / "generations" / self.generation).glob("*.sqlite"))
        for other in (self.profile / "state/state.sqlite", data / "library.sqlite", alias, core):
            before = other.read_bytes()
            result = subprocess.run([str(FEATURES), "features", "refresh", "--no-semantic", "--features", str(other)],
                                    env=self.env, capture_output=True, text=True, timeout=60)
            self.assertNotEqual(result.returncode, 0, other)
            self.assertEqual(other.read_bytes(), before, other)

    def test_download_reaches_the_provider(self):
        tone(self.media / "Copper rain.wav", 300)
        self.scan()
        features(self.env, "model", "download", "--provider", self.provider, "--json")
        self.assertIn("model-download", self.requests.read_text().split())


class CarriedOverAnalysis(unittest.TestCase):
    def test_older_results_survive_the_change_of_storage(self):
        with migrated.LegacyCutover().fixture() as case:
            song, _ = migrated.use_real_media(case)
            store = case.data / "features.sqlite"
            older = dict(case.env, MUZAITEN_STORE_GENERATION="legacy")
            refresh(older)
            before = rows(store)[str(song)]
            self.assertEqual(before[0], "ok")

            case.prepare("features")
            case.cutover("confirm")
            report = refresh(case.selected())
            self.assertEqual((report["scanned"], report["skipped"]), (0, 1), report)
            self.assertEqual(rows(store)[str(song)], before)

            # A carried-over song that was never analyzed is still a candidate.
            store.unlink()
            for suffix in ("-wal", "-shm"):
                Path(str(store) + suffix).unlink(missing_ok=True)
            report = refresh(case.selected())
            self.assertEqual((report["scanned"], report["failed"]), (1, 0), report)
            self.assertEqual(list(rows(store)), [str(song)])


    def test_ordinary_profile_named_by_the_desktop(self):
        with migrated.LegacyCutover().fixture() as case:
            env = {k: v for k, v in case.env.items() if not k.startswith("MUZAITEN_")}
            for category in ("data", "state", "config", "cache"):
                home = case.root / f"xdg-{category}"
                home.mkdir()
                env[f"XDG_{category.upper()}_HOME"] = str(home)
                source = case.root / category
                if source.exists():
                    source.rename(home / "muzaiten")
                else:
                    (home / "muzaiten").mkdir()
            case.env = env
            case.data, case.state = (Path(env[f"XDG_{name}_HOME"]) / "muzaiten" for name in ("DATA", "STATE"))
            case.library, case.history = case.data / "library.sqlite", case.data / "history.sqlite"
            song, _ = migrated.use_real_media(case)
            case.prepare("ordinary-features")
            generation = case.data / "generations" / case.cutover("confirm")["selected"]
            store = case.data / "features.sqlite"
            private = generation / "bridge-runtime"
            named = ("--library", private / "data/library.sqlite", "--state", private / "state/state.sqlite",
                     "--features", store)
            report = refresh(env, *named)
            self.assertEqual((report["scanned"], report["failed"]), (1, 0), report)
            self.assertEqual(list(rows(store)), [str(song)])
            features(env, "status", "--semantic-only", "--state", private / "state/state.sqlite", "--json")
            refused = features(env, "refresh", "--library", case.library, "--no-semantic", code=2)
            self.assertIn("differs from the adopted installation", refused.stderr)


if __name__ == "__main__":
    if shutil.which("ffmpeg") is None:
        # CTest reports this exit status as a skip.
        print("SKIP: ffmpeg is not installed")
        sys.exit(77)
    unittest.main()
