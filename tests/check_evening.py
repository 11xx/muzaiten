#!/usr/bin/env python3
"""An evening with the player: a real window, real keys and generated songs.

A listener finds songs with Search from the keyboard, plays songs of different formats, saves the queue as a
playlist and over it, gives one star, starts Radio from that song and restarts the player.

Run with: tools/test-session BUILD python3 -IB tests/check_evening.py RUNTIME CLI
"""

import os
import subprocess
import sys
import tempfile
import time
from pathlib import Path

if not os.getenv("DISPLAY"):
    os.execvp("xvfb-run", ["xvfb-run", "-a", "-s", "-screen 0 1440x900x24 -nolisten tcp -extension GLX -noreset",
                           sys.executable, "-IB", *sys.argv])
try:
    from Xlib import XK, X, display
    from Xlib.ext import xtest
except ImportError as missing:
    print("skipped:", missing)
    sys.exit(77)

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import isolated_env
from check_moved_songs import Player

ARTISTS = ("Mira Vell", "Pia Moss", "The Quiet Ferns", "Glass Harbour")
RATES = (44100, 48000, 96000, 22050)
TITLES = ("Lantern", "Corridor", "Paper Moons", "Ferry", "Low Tide")


def until(check, what: str, seconds: float = 20):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if found := check():
            return found
        time.sleep(0.05)
    raise AssertionError(what)


def make_songs(music: Path) -> dict[str, Path]:
    """Twenty short songs. Songs that follow each other differ in rate, channels and codec."""
    songs, jobs = {}, []
    for number in range(20):
        artist, title = ARTISTS[number % 4], f"{TITLES[number // 4]} {number}"
        codec = ("flac", "mp3", "flac", "ogg")[number % 4]
        path = music / artist / f"{number:02}.{codec}"
        path.parent.mkdir(parents=True, exist_ok=True)
        songs[title] = path
        jobs.append(subprocess.Popen(
            ["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"anoisesrc=d=3:seed={number}:a=0.1:r={RATES[number % 4]}",
             "-ac", str(1 + number % 2), "-metadata", f"title={title}", "-metadata", f"artist={artist}",
             "-metadata", f"album=Album of {artist}", "-metadata", "genre=Ambient",
             "-metadata", f"track={number}", str(path)]))
    assert not any(job.wait(60) for job in jobs), "ffmpeg could not make the songs"
    return songs


class Keyboard:
    def __init__(self) -> None:
        self.x = display.Display()

    def window(self):
        for window in self.x.screen().root.query_tree().children:
            if window.get_attributes().map_state == X.IsViewable and window.get_wm_name() == "Muzaiten":
                return window
        return None

    def focus(self) -> None:
        until(self.window, "The window did not open").set_input_focus(X.RevertToParent, X.CurrentTime)
        self.x.sync()

    def press(self, *keys: str) -> None:
        for key in keys:
            code = self.x.keysym_to_keycode(XK.string_to_keysym(key))
            for event in (X.KeyPress, X.KeyRelease):
                xtest.fake_input(self.x, event, code)
                self.x.sync()
            time.sleep(0.03)


class Evening:
    def __init__(self, runtime: Path, cli: Path, root: Path) -> None:
        self.runtime, self.cli, self.root = runtime, cli, root
        self.env = isolated_env(root)[0] | {
            "MUZAITEN_STATE_ROOT": str(root / "profile"), "MUZAITEN_STORE_GENERATION": "core",
            "SDL_VIDEO_DRIVER": "x11", "SDL_RENDER_DRIVER": "software", "SDL_AUDIO_DRIVER": "dummy",
            "LIBGL_ALWAYS_SOFTWARE": "1", "MUZAITEN_DEMO_SILENT_AUDIO": "1"}
        self.player = Player(runtime, root)

    def section(self) -> str:
        reply = subprocess.run([self.cli, "--json", "ui", "state"], env=self.env, capture_output=True, text=True)
        return reply.stdout.partition('"section":"')[2].partition('"')[0]

    def queue(self) -> list[str]:
        return [track["title"] for track in self.player.do("queue-slice", offset=0, limit=200)["tracks"]]

    def playlist(self, key: dict) -> list[str]:
        return [row["track"]["title"] for row in self.player.do("playlist-tracks", limit=200, **key)["items"]]

    def find_with_the_keyboard(self, songs: dict[str, Path]) -> None:
        keys = Keyboard()
        with subprocess.Popen([self.cli, "gui", "--no-start-runtime", "--backend", "cpu", "--no-tray", "--view",
                               "library"], env=self.env, stderr=subprocess.DEVNULL) as window:
            try:
                until(lambda: self.section() == "library", "The library did not open")
                keys.focus()
                keys.press("4")
                until(lambda: self.section() == "search", "4 did not open Search")
                keys.press(*"ferry", "space", "1", "2")
                # Nothing was clicked: the text has to reach the box and Enter the song that was found.
                until(lambda: keys.press("Return") or time.sleep(0.4) or self.queue(), "Enter queued nothing")
                assert set(self.queue()) == {"Ferry 12"}, self.queue()
                keys.press("Escape", "Escape", "2")
                until(lambda: self.section() == "library", "Escape, Escape, 2 did not lead back to Library")
                keys.press("4")
                until(lambda: self.section() == "search", "4 did not open Search again")
                reply = subprocess.run([self.cli, "--json", "navigate", "queue", "--wait"], env=self.env,
                                       capture_output=True, text=True)
                assert reply.returncode == 0, ("A command could not change the page", reply.stdout)
            finally:
                window.terminate()
                window.wait(15)
        self.player.do("queue-clear")

    def play_through(self, songs: dict[str, Path]) -> None:
        paths = list(songs.values())[:5]
        files = [path.name for path in paths]
        self.player.do("queue-append", paths=[str(path) for path in paths])
        before = self.player.do("history-list", limit=50)["total"]
        self.player.do("queue-jump", index=0)
        heard, start = [], time.monotonic()

        def ended() -> bool:
            status = self.player.do("status")
            title = Path(status.get("file", {}).get("path") or "").name
            state = status["playback"]["state"]
            if state == "playing" and title and title not in heard:
                heard.append(title)
            return state == "stopped" and len(heard) == len(files)
        until(ended, f"Not every song played: {heard}", 60)
        spent = time.monotonic() - start
        assert heard == files, heard
        assert spent > 3 * len(files) - 1.5, f"Songs were cut short: {spent:.1f} s"
        until(lambda: self.player.do("history-list", limit=50)["total"] == before + len(files),
              "Not every song became one listen")

    def save_over_the_playlist(self, songs: dict[str, Path]) -> dict:
        titles = list(songs)
        self.player.do("playlist-create", name="Evening", paths=[str(songs[title]) for title in titles[:4]])
        entry, = [item for item in self.player.do("playlists-list")["playlists"] if item["name"] == "Evening"]
        key = {"core_id": entry["core_id"]}
        self.player.do("playlist-play", index=0, **key)
        self.player.do("pause")
        self.player.do("queue-remove", rows=[1])
        self.player.do("queue-append", paths=[str(songs[titles[9]]), str(songs[titles[0]])])
        wanted = [titles[0], titles[2], titles[3], titles[9], titles[0]]
        assert self.queue() == wanted, self.queue()
        self.player.do("queue-playlist-sync", direction="queue_to_playlist", **key)
        assert until(lambda: self.playlist(key), "The playlist is empty") == wanted, self.playlist(key)
        # The delayed queue save can come between. The refusal changes nothing.
        self.player.retry("playlist-undo", **key)
        assert self.playlist(key) == titles[:4], self.playlist(key)
        self.player.retry("playlist-redo", **key)
        assert self.playlist(key) == wanted, self.playlist(key)
        return {"key": key, "titles": wanted}

    def radio_from_one_star(self, songs: dict[str, Path]) -> None:
        seed, disliked = songs["Lantern 0"], songs["Lantern 1"]
        self.player.rate(seed, 20)
        self.player.rate(disliked, 20)
        self.player.wait_for_written_ratings()
        self.player.do("queue-clear")
        self.player.retry("radio-toggle", seed_paths=[str(seed)])
        picked = until(lambda: len(rows := self.queue()) > 3 and rows, "Radio picked no songs")
        assert len(set(picked)) == len(picked), picked
        self.player.do("radio-toggle")
        self.player.do("pause")

    def restart(self, songs: dict[str, Path], saved: dict) -> None:
        self.player.ask("runtime-shutdown")
        self.player.process.wait(20)
        self.player = Player(self.runtime, self.root)
        assert self.playlist(saved["key"]) == saved["titles"], self.playlist(saved["key"])
        rows = {track["title"]: track.get("effective_rating", track.get("rating"))
                for track in self.player.do("library-tracks", limit=100, offset=0)["tracks"]}
        assert len(rows) == len(songs) and rows["Lantern 0"] == rows["Lantern 1"] == 20, rows


def main() -> None:
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).absolute()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as temp:
        root = Path(temp)
        songs = make_songs(root / "Music")
        evening = Evening(runtime, cli, root)
        try:
            evening.player.do("library-roots-add", path=str(root / "Music"), scan_enabled=True, library_enabled=True)
            evening.player.scan()
            for step in (evening.find_with_the_keyboard, evening.play_through):
                step(songs)
                print("ok:", step.__name__.replace("_", " "), flush=True)
            saved = evening.save_over_the_playlist(songs)
            print("ok: save over the playlist", flush=True)
            evening.radio_from_one_star(songs)
            print("ok: radio from one star", flush=True)
            evening.restart(songs, saved)
            print("ok: restart", flush=True)
        finally:
            evening.player.ask("runtime-shutdown")
            evening.player.process.wait(20)


if __name__ == "__main__":
    main()
