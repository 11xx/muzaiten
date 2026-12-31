"""Control a private player through the MPD bridge, the way an MPD client does."""

from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import (  # noqa: E402
    UnixJsonClient, isolated_env, make_silent_wav, wait_for_runtime_ready, wrap_dbus)

BRIDGE = Path(__file__).resolve().parents[1] / "tools/mpd-bridge/muzaiten-mpd"


class Mpd:
    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(10)
        self.socket.connect(str(path))
        self.file = self.socket.makefile("rwb")
        assert self.file.readline().startswith(b"OK MPD ")

    def send(self, text):
        self.file.write(text.encode() + b"\n")
        self.file.flush()

    def answer(self):
        rows = []
        while True:
            line = self.file.readline().decode().rstrip("\n")
            assert line or rows, "the bridge closed"
            if line == "OK" or line.startswith("ACK "):
                return rows, line
            rows.append(line)
            if line.startswith("binary: "):
                rows.append(self.file.read(int(line[8:]) + 1)[:-1])

    def ask(self, text, refused=None):
        self.send(text)
        rows, end = self.answer()
        assert (end == "OK") if refused is None else (end.startswith("ACK") and refused in end), (text, rows, end)
        return rows

    def fields(self, text):
        return dict(row.split(": ", 1) for row in self.ask(text))


def picture(path, side=64):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 2, 0, 0, 0))
                     + chunk(b"IDAT", zlib.compress((b"\0" + b"\xc8\x1e\x3c" * side) * side)) + chunk(b"IEND", b""))


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-mpd-") as scratch:
        root = Path(scratch).resolve()
        env, state_root, sock = isolated_env(root)
        songs = [root / "music" / name for name in ('Boats/01 "Low" Tide.wav', "Boats/02 Harbour.wav", "Ferry.wav")]
        for song in songs:
            song.parent.mkdir(parents=True, exist_ok=True)
            make_silent_wav(song, duration_sec=30)
        picture(songs[0].parent / "cover.png")
        names = [str(song)[1:] for song in songs]
        player = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(state_root)]), env=env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        bridges = []

        def bridge(name, *words):
            command = [sys.executable, "-IB", BRIDGE, "--player", sock, "--listen", root / name, *words]
            bridges.append(subprocess.Popen(command, env=env, stdout=subprocess.PIPE, text=True))
            assert "listening" in bridges[-1].stdout.readline()
            return Mpd(root / name)

        try:
            wait_for_runtime_ready(sock, player)
            with UnixJsonClient(str(sock)) as client:
                assert client.request({"command": "library-roots-add", "args": {"path": str(root / "music")}})[0]["ok"]
                client.request({"command": "library-scan-start"})
                deadline = time.monotonic() + 20
                while client.request({"command": "library-tracks"})[0]["total_count"] < 3:
                    assert time.monotonic() < deadline, "the scan did not finish"
                    time.sleep(.1)
                client.request({"command": "playlist-create", "args": {"name": "Evening", "paths": [str(songs[2])]}})
            mpd = bridge("mpd")
            assert [row[6:] for row in mpd.ask("listall") if row.startswith("file: ")] == sorted(names)
            folder = names[0].rsplit("/", 1)[0]
            assert f"directory: {folder}" in mpd.ask(f'lsinfo "{names[2].rsplit("/", 1)[0]}"')
            quoted = names[0].replace('"', '\\"')
            assert f"file: {names[0]}" in mpd.ask(f'lsinfo "{quoted}"')
            assert mpd.ask('search title "harb"')[0] == f"file: {names[1]}"
            assert mpd.ask('find title "harb"') == [] and mpd.ask("find title Ferry")
            assert mpd.ask("find \"(title == 'Ferry')\"")[0] == f"file: {names[2]}"
            assert mpd.ask("list title") == ['Title: 01 "Low" Tide', "Title: 02 Harbour", "Title: Ferry"]
            mpd.ask("find colour blue", refused="Unknown filter")
            mpd.ask("dance", refused="unknown command")
            mpd.ask('add "nowhere"', refused="No such directory")
            browser = Mpd(root / "mpd")
            browser.send("POST / HTTP/1.1\r\nHost: 127.0.0.1:6600\r\n\r\nsetvol 1\r")
            assert browser.file.read() == b"" and mpd.fields("status")["volume"] == "100"

            waiting = Mpd(root / "mpd")
            waiting.send("idle playlist")
            mpd.ask(f'add "{folder}"')
            assert waiting.answer() == (["changed: playlist"], "OK")
            identity = mpd.fields(f'addid "{names[2]}"')["Id"]
            mpd.ask(f"playid {identity}")
            deadline = time.monotonic() + 10
            while (status := mpd.fields("status"))["state"] != "play" or "songid" not in status:
                assert time.monotonic() < deadline, status
                time.sleep(.05)
            assert (status["songid"], status["song"], status["playlistlength"]) == (identity, "2", "3"), status
            assert mpd.fields("currentsong")["Title"] == "Ferry"
            waiting.ask("ping")
            waiting.send("idle mixer")
            mpd.ask("command_list_ok_begin\nsetvol 30\nseekcur 12\nrepeat 1\ncommand_list_end")
            assert waiting.answer() == (["changed: mixer"], "OK")
            assert (mpd.fields("status")["volume"], mpd.fields("status")["repeat"]) == ("30", "1")
            deadline = time.monotonic() + 5
            while float(mpd.fields("status")["elapsed"]) < 12:
                assert time.monotonic() < deadline, "the seek did not land"
                time.sleep(.3)
                mpd.ask("seekcur 12")  # The player can drop a seek in the first moments of a song.
            waiting.send("idle stored_playlist")
            waiting.send("noidle")
            assert waiting.answer()[1] == "OK"

            mpd.ask("move 2 0")
            assert mpd.fields("playlistinfo 0")["Id"] == identity
            mpd.ask(f"deleteid {identity}")
            mpd.ask(f"playid {identity}", refused="No such song")
            assert mpd.fields("status")["playlistlength"] == "2"
            mpd.ask("command_list_begin\nclear\nload Evening\nload Morning\nclear\ncommand_list_end", refused="[50@2]")
            assert mpd.fields("playlistinfo")["file"] == names[2]
            image, size = b"", None
            while size is None or len(image) < size:
                rows = mpd.ask(f'albumart "{quoted}" {len(image)}')
                size = int(rows[0][6:])
                image += rows[-1]
            assert image.startswith(b"\xff\xd8") or image.startswith(b"\x89PNG"), image[:8]
            (root / "private").mkdir()
            picture(root / "private" / "cover.png")
            for name in (names[2], str(root / "private" / "x.wav")[1:]):
                mpd.ask(f'albumart "{name}" 0', refused="No file exists")

            (root / "secret").write_text("tide\n")
            locked = bridge("locked", "--password-file", str(root / "secret"))
            locked.ask("status", refused="permission")
            locked.ask("password ebb", refused="incorrect")
            locked.ask("password tide")
            assert locked.fields("status")["playlistlength"] == "1"
            open_ = subprocess.run([sys.executable, "-IB", BRIDGE, "--player", sock, "--listen", "0.0.0.0:0"], env=env,
                                   capture_output=True, text=True, timeout=10)
            assert open_.returncode and "--password-file" in open_.stderr, open_
        finally:
            subprocess.run([cli, "--state-root", state_root, "runtime", "stop"], env=env, check=False)
            player.wait(10)
            closed = None
            if len(bridges) > 1:
                closed = mpd.ask("status", refused="not running")
            for process in bridges:
                process.terminate()
                process.wait(10)
        assert closed == []
        print("an MPD client can browse, play, follow and see covers")


if __name__ == "__main__":
    main()
