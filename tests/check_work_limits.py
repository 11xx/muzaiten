"""Count the work behind common actions and compare it with tests/work_limits.json.

Run with tools/test-session BUILD python3 -IB tests/check_work_limits.py CLI COUNTER.

Every limit is an upper bound on a count: rows and operations of SQLite,
bytes on disk, pictures shown or wakeups for each second that really passed. A
slow or busy machine does the same work or less of it, so it cannot fail here.
"""
import json
import mmap
import os
from pathlib import Path
import re
import socket
import struct
import subprocess as sp
import sys
import tempfile
import time

SONGS = 1200
CORE_SONGS = 240
SPAN = 6

if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR")) != (
        "/tmp/home", "/tmp/profile", "/tmp/run") or not os.getenv("DBUS_SESSION_BUS_ADDRESS"):
    sys.exit("Run inside tools/test-session with a private bus.")
cli, counter = Path(sys.argv[1]), Path(sys.argv[2])
limits = json.loads(Path(__file__).with_name("work_limits.json").read_text())


def tagged_wave(path, seconds, **tags):
    """A silent file with an ID3 chunk, so that no audio library is needed."""
    frames = b"".join(
        name.encode() + struct.pack(">IH", len(text.encode()) + 1, 0) + b"\x03" + text.encode()
        for name, text in tags.items())
    size = len(frames)
    head = b"ID3\x04\x00\x00" + bytes(size >> shift & 0x7F for shift in (21, 14, 7, 0))
    # Frame sizes in ID3 2.4 use seven bits a byte. Every text here is shorter.
    chunk = head + frames
    chunk += b"\0" * (len(chunk) % 2)
    samples = bytes(8000 * seconds)
    body = (b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 8000, 8000, 1, 8)
            + b"data" + struct.pack("<I", len(samples)) + b"\x80" * len(samples)
            + b"id3 " + struct.pack("<I", len(chunk)) + chunk)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def make_music(root, count):
    for index in range(count):
        album = index // 12
        tagged_wave(root / f"Set {album}" / f"{index % 12 + 1:02}.wav", 1,
                    TIT2=f"Variation {index * 7919 % count}", TPE1=f"Soloist {album % 40}",
                    TALB=f"Recordings {album}", TRCK=f"{index % 12 + 1}/12", TDRC=str(1960 + album % 60))
    tagged_wave(root / "Long" / "01.wav", 240, TIT2="Four minutes", TPE1="Soloist", TALB="Long", TRCK="1/1")


class Counts:
    names = "rows", "steps", "writes", "frames"

    def __init__(self, path):
        path.write_bytes(bytes(32))
        self.path = path
        with path.open("r+b") as file:
            self.map = mmap.mmap(file.fileno(), 32)

    def environment(self):
        return dict(os.environ, LD_PRELOAD=str(counter), MUZAITEN_WORK_COUNTS=str(self.path))

    def read(self):
        return dict(zip(self.names, struct.unpack("4Q", self.map[:])))


class Player:
    def __init__(self, counts, profile, **environment):
        # Other tests may run beside this one, so the profile and the socket are its own.
        run = profile.with_name("run")
        run.mkdir(0o700, exist_ok=True)
        environment |= {"MUZAITEN_STATE_ROOT": str(profile), "XDG_RUNTIME_DIR": str(run),
                        "MUZAITEN_DEMO_SILENT_AUDIO": "1", "MUZAITEN_AUDIO_SINK": "fakesink"}
        self.process = sp.Popen([cli.with_name("muzaiten-runtime")], env=counts.environment() | environment)
        self.counts = counts
        self.peer = socket.socket(socket.AF_UNIX)
        self.peer.settimeout(60)
        deadline = time.monotonic() + 60
        while True:
            assert self.process.poll() is None and time.monotonic() < deadline, "The player did not start"
            found = list(run.glob("*.sock"))
            try:
                self.path = found[0]
                self.peer.connect(str(self.path))
                break
            except (IndexError, OSError):
                time.sleep(0.05)
        self.stream = self.peer.makefile("rb")
        self.until("runtime-info", lambda reply: reply.get("startup_complete", True))

    def ask(self, command, **args):
        self.peer.sendall(json.dumps({"command": command, "args": args}).encode() + b"\n")
        while "ok" not in (reply := json.loads(self.stream.readline())):
            pass
        assert reply["ok"], (command, reply)
        return reply

    def until(self, command, ready, limit=300):
        deadline = time.monotonic() + limit
        while not ready(reply := self.ask(command)):
            assert time.monotonic() < deadline, (command, reply)
            time.sleep(0.1)
        return reply

    def settle(self):
        """Wait until no background work reads or writes the library any more."""
        quiet = 0
        before = self.counts.read()
        while quiet < 5:
            time.sleep(0.2)
            now = self.counts.read()
            quiet = quiet + 1 if now["rows"] == before["rows"] and now["writes"] == before["writes"] else 0
            before = now

    def cost(self, command, **args):
        self.settle()
        before = self.counts.read()
        reply = self.ask(command, **args)
        after = self.counts.read()
        return reply, {name: after[name] - before[name] for name in after}

    def scan(self, music):
        """Scan a folder for the first time and return how many statements wrote."""
        self.ask("library-roots-add", path=str(music))
        self.settle()
        before = self.counts.read()["writes"]
        self.ask("library-scan-start")
        self.until("library-scan-status", lambda r: not r.get("running") and not r.get("scan_settling")
                   and not r.get("scan_pending_fill_count") and r.get("last_outcome"))
        self.settle()
        return self.counts.read()["writes"] - before

    def stop(self):
        self.peer.close()
        self.process.terminate()
        self.process.wait(30)


def wakeups(process, name=""):
    """How often the threads of a process whose name starts with `name` slept and came back."""
    total = 0
    for task in Path(f"/proc/{process.pid}/task").iterdir():
        try:
            status = (task / "status").read_text()
        except OSError:
            continue  # The thread has just ended.
        if status.startswith(f"Name:\t{name}"):
            total += int(re.search(r"^voluntary_ctxt_switches:\s*(\d+)", status, re.M)[1])
    return total


def a_second(read):
    begin, start = read(), time.monotonic()
    time.sleep(SPAN)
    return (read() - begin) / (time.monotonic() - start)


def make_core_profile(scratch):
    """An empty library in the Core storage, made the way a person moves to it."""
    environment = dict(os.environ, MUZAITEN_STATE_ROOT=str(scratch / "profile"))

    def run(*args):
        result = sp.run([cli, "--json", "legacy-bridge", *args], env=environment, capture_output=True, timeout=60)
        assert result.returncode == 0, result
        return json.loads(result.stdout)
    sp.run([cli.with_name("muzaiten-runtime"), "--startup-probe"], env=environment, check=True, timeout=60,
           stdout=sp.DEVNULL)
    workspace = scratch / "workspace"
    workspace.mkdir(0o700)
    source = run("inspect", "--scratch", str(scratch / "inspect"))["source_digest"]
    prepared = run("prepare", str(workspace), "limits", source)["preparation_digest"]
    run("confirm", str(workspace), "limits", source, prepared, "--prior", "legacy")


def measure_core(scratch):
    scratch.mkdir()
    make_music(scratch / "music", CORE_SONGS)
    make_core_profile(scratch)

    def size():
        return sum(p.stat().st_size for p in (scratch / "profile").rglob("core.sqlite"))
    empty = size()
    assert empty, "There is no Core library"
    player = Player(Counts(scratch / "counts"), scratch / "profile", MUZAITEN_STORE_GENERATION="selected")
    try:
        writes = player.scan(scratch / "music")
        assert player.ask("library-tracks", offset=0, limit=1)["total_count"] == CORE_SONGS + 1
    finally:
        player.stop()
    return {"statements that write for each song of a first Core scan": writes / CORE_SONGS,
            "bytes on disk for each song in the Core storage": (size() - empty) / CORE_SONGS}


def measure(scratch):
    found = {}
    scratch.mkdir()
    music = scratch / "m"
    make_music(music, SONGS)
    player = Player(Counts(scratch / "player"), scratch / "profile")
    desktop = None
    try:
        found["statements that write for each song of a first scan"] = player.scan(music) / SONGS

        page = {"group_mode": "album_artist", "sort": "title", "dir": "asc", "limit": 50}
        first, _ = player.cost("library-tracks", offset=0, **page)
        assert first["total_count"] == SONGS + 1 and len(first["tracks"]) == 50, first["total_count"]
        second, work = player.cost("library-tracks", offset=50, **page)
        assert len({track["path"] for track in first["tracks"] + second["tracks"]}) == 100, "The pages overlap"
        found["rows read for the next 50 songs of 1201"] = work["rows"]
        found["SQLite operations for the next 50 songs of 1201"] = work["steps"]
        _, work = player.cost("search-query", query="variation 11", limit=50)
        found["rows read for a search"] = work["rows"]

        library = sum(p.stat().st_size for p in (scratch / "profile").rglob("library.sqlite*"))
        found["bytes on disk for each song"] = library / SONGS

        found["wakeups a second of a player at rest"] = a_second(lambda: wakeups(player.process))
        # SDL looks for events every millisecond on this display, so only its
        # pictures count and not its wakeups.
        screen = Counts(scratch / "screen")
        desktop = sp.Popen([cli.with_name("muzaiten-umber"), "--socket", str(player.path), "--no-tray",
                            "--backend", "cpu", "--size", "1280x800"],
                           env=screen.environment() | {"MUZAITEN_STATE_ROOT": str(scratch / "profile"),
                                                       "SDL_VIDEO_DRIVER": "offscreen", "SDL_AUDIO_DRIVER": "dummy"})
        deadline = time.monotonic() + 60
        while screen.read()["frames"] == 0:
            assert desktop.poll() is None and time.monotonic() < deadline, "The desktop showed nothing"
            time.sleep(0.1)
        time.sleep(3)
        found["pictures a second of a desktop at rest"] = a_second(lambda: screen.read()["frames"])

        # The path of this song fits its label. A longer one scrolls for as long as
        # the song plays, and then the desktop draws as often as the display allows.
        track, = player.ask("library-tracks", filter="Four minutes", limit=5, offset=0,
                            group_mode="album_artist")["tracks"]
        player.ask("queue-replace", paths=[track["path"]], play=True)
        player.ask("play")

        def position():
            return player.ask("status")["timebase"].get("position_ms", 0)
        while position() < 1000:
            time.sleep(0.1)
        found["pictures a second while a 4 minute song plays"] = a_second(lambda: screen.read()["frames"])
        begin = position()
        found["wakeups a second of the player's own threads while playing"] = a_second(
            lambda: wakeups(player.process, "muzaiten"))
        assert position() > begin, "The song did not play while its work was counted"
    finally:
        if desktop:
            desktop.terminate()
            desktop.wait(30)
        player.stop()
    return found


with tempfile.TemporaryDirectory(prefix="limits-") as scratch:
    found = measure(Path(scratch) / "a") | measure_core(Path(scratch) / "b")
assert found.keys() == limits.keys(), found.keys() ^ limits.keys()
over = [name for name, value in found.items() if value > limits[name]]
for name, value in found.items():
    note = "OVER THE LIMIT" if name in over else "the limit can come down" if value < limits[name] / 2 else ""
    print(f"{value:12.1f} of {limits[name]:<8} {name}  {note}".rstrip())
sys.exit(f"{len(over)} of {len(found)} counts passed their limit" if over else 0)
