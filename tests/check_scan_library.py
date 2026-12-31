"""Check the synthetic library that the scan benchmark generates.

Equal seeds must give equal bytes, paths and times. Every file listed as valid
must hold a decodable audio frame and its tags. No file listed as broken may
decode. The benchmark's edits must leave the library as it was.
"""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parent.parent / "tools/scan-benchmark"
sys.dont_write_bytecode = True
sys.path.insert(0, str(TOOLS))
import library  # noqa: E402
import run  # noqa: E402

FILES = 1500


def decodes(path: Path) -> bool:
    done = subprocess.run(["ffmpeg", "-v", "quiet", "-nostdin", "-i", str(path), "-map", "0:a:0",
                           "-frames:a", "1", "-f", "s16le", "-"], capture_output=True, check=False)
    return bool(done.stdout)


def snapshot(music: Path) -> dict[str, tuple[int, bytes]]:
    return {str(p.relative_to(music)): (p.stat().st_mtime_ns, p.read_bytes())
            for p in music.rglob("*") if p.is_file()}


class ScanLibraryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.area = Path(tempfile.mkdtemp(prefix="scan-library-"))
        cls.addClassCleanup(shutil.rmtree, cls.area)
        cls.root = cls.area / "one"
        cls.summary = library.create(cls.root, FILES, 7, 2)
        _, cls.rows = library.read_manifest(cls.root)
        cls.music = cls.root / "music"

    def test_seed_decides_every_byte(self) -> None:
        again = library.create(self.area / "again", FILES, 7, 1)
        self.assertEqual(again, self.summary)
        self.assertEqual({p: t for p, (t, _) in snapshot(self.area / "again/music").items() if not p.endswith(".txt")},
                         {p: t for p, (t, _) in snapshot(self.music).items() if not p.endswith(".txt")})
        other = library.create(self.area / "other", FILES, 8, 2)
        self.assertNotEqual(other["digest"], self.summary["digest"])

    def test_manifest_lists_every_audio_file(self) -> None:
        on_disk = {str(p.relative_to(self.music)) for p in self.music.rglob("*")
                   if p.suffix in library.AUDIO_SUFFIXES}
        self.assertEqual(on_disk, {row["path"] for row in self.rows})
        self.assertEqual(len(on_disk), FILES)
        self.assertEqual(self.summary["valid"], sum(not row["broken"] for row in self.rows))

    def test_audio_decodes_exactly_where_promised(self) -> None:
        chosen = [row for row in self.rows if row["broken"]] + self.rows[::10]
        with ThreadPoolExecutor(os.cpu_count()) as pool:
            results = list(pool.map(lambda row: decodes(self.music / row["path"]), chosen))
        wrong = [row["path"] for row, ok in zip(chosen, results) if ok == bool(row["broken"])]
        self.assertEqual(wrong, [])
        # One file of every damaged kind, whatever the seed happened to pick.
        track = next(t for t in library.album_tracks(library.make_plan(FILES, 7)[0]))
        for kind in library.BROKEN:
            for suffix in ("flac", "mp3", "opus", "wav"):
                path = self.area / f"{kind}.{suffix}"
                path.write_bytes(library.encode({**track, "format": suffix, "broken": kind, "picture": None}))
                self.assertFalse(decodes(path), path.name)
        # Bytes 56 E0 start an AAC frame. FFmpeg must still see plain PCM.
        path = self.area / "sync.wav"
        path.write_bytes(library.encode({**track, "format": "wav", "broken": None, "level": 0xCFC9E056,
                                          "picture": None}))
        self.assertTrue(decodes(path))

    def test_tags_are_readable(self) -> None:
        for suffix, keys in (("flac", ("format",)), ("mp3", ("format",)), ("opus", ("streams", 0)), ("wav", ("format",))):
            row = next(r for r in self.rows if r["format"] == suffix and not r["broken"] and "GENRE" in r["tags"])
            done = subprocess.run(["ffprobe", "-v", "quiet", "-of", "json", "-show_format", "-show_streams",
                                   str(self.music / row["path"])], capture_output=True, check=True)
            found = json.loads(done.stdout)
            for key in keys:
                found = found[key]
            tags = {name.upper(): value for name, value in found["tags"].items()}
            for name in ("TITLE", "ALBUM", "ARTIST"):
                self.assertEqual(tags[name], row["tags"][name][0], suffix)

    def test_library_is_varied(self) -> None:
        plan = library.make_plan(100_000, 1)
        owners: dict[str, int] = {}
        for album in plan:
            owners[album["artist"]["name"]] = owners.get(album["artist"]["name"], 0) + sum(album["discs"])
        self.assertEqual(sum(owners.values()), 100_000)
        self.assertGreaterEqual(sum(songs > 1000 for songs in owners.values()), 3)
        self.assertGreater(sum(songs < 10 for songs in owners.values()), 1000)
        self.assertTrue(any("copy_of" in album for album in plan))
        self.assertTrue(any(len(album["discs"]) > 1 for album in plan))
        for tag in ("ARTISTSORT", "ARTISTS", "LYRICS", "DISCNUMBER"):
            self.assertTrue(any(tag in row["tags"] for row in self.rows), tag)
        self.assertTrue(any(len(row["tags"].get("GENRE", ())) > 1 for row in self.rows))
        self.assertTrue(any(not row["tags"]["TITLE"][0].isascii() for row in self.rows))

    def test_benchmark_edits_are_undone(self) -> None:
        before = snapshot(self.music)
        changes = run.Changes(self.music, self.rows, 7)
        changes.add_album()
        self.assertGreater(len(snapshot(self.music)), len(before))
        changes.edit_files()
        self.assertEqual(sum(title.startswith("Edited song") for title in changes.valid.values()), 10)
        changes.move_folder()
        for path in changes.valid:
            self.assertTrue((self.music / path).is_file(), path)
        changes.restore()
        self.assertEqual(snapshot(self.music), before)


if __name__ == "__main__":
    unittest.main()
