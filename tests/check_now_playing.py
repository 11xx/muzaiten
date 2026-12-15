"""Exercise Now Playing through the launcher, desktop protocol and real runtime.

    tools/test-session build python3 -IBu tests/check_now_playing.py build [--core] [--studio]

The default checks legacy storage. --core stages the synthetic paired stores
and verifies saved likes. --studio exercises fullscreen pins and material
editing on a developer build instead of the transport checks. Requires Xvfb, xauth, xdotool and FFmpeg.
For screenshots, pass a writable directory as the first argument to
tools/test-session and after --capture. Only screenshot collection requires
ImageMagick.
"""
import argparse
from contextlib import contextmanager
import gzip
import hashlib
import json
import os
from pathlib import Path
import struct
import subprocess as sp
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_umber_ipc import UnixJsonClient, is_valid_jxl, write_minimal_png


def until(description, read, ready):
    deadline = time.monotonic() + 10
    while True:
        value = read()
        if ready(value):
            return value
        if time.monotonic() > deadline:
            raise TimeoutError(f"{description}, last observation {str(value)[:1200]}")
        time.sleep(.04)


def select_core():
    fixtures = Path(__file__).resolve().parent / "domain/fixtures"
    source = json.loads((fixtures / "pair-r5-v7.json").read_text())["sources"]
    profile = Path(os.environ["MUZAITEN_STATE_ROOT"])
    pair = profile / "data" / "generations" / source["generation"]
    for directory in (profile, profile / "data", pair.parent, pair):
        directory.mkdir(mode=0o700)
    for name, witness in source["witnesses"].items():
        store = gzip.decompress((fixtures / f"{name}.r5-v7-sources.gz").read_bytes())
        assert hashlib.sha256(store).hexdigest() == source["sha256"][name]
        for path, data in ((pair / name, store), (pair / (name + ".accepted"), witness.encode())):
            path.write_bytes(data)
            path.chmod(0o600)
    os.environ["MUZAITEN_STORE_GENERATION"] = source["generation"]


def fixture(music):
    files = []
    tracks = [("Sunset Line", "Tides"), ("Wild Bloom", "Flora"), ("Open Water", "Horizon"),
              ("Nightfall", "Nocturne"), ("Wild Bloom", "Wilds"), ("Echoes", "Refrain")]
    for i, (title, album) in enumerate(tracks):
        path = music / str(i) / (title + ".flac")
        path.parent.mkdir(parents=True)
        sp.run(["ffmpeg", "-v", "error", "-nostdin", "-f", "lavfi", "-i",
                f"sine=frequency={220 + 110 * i}:duration=60", "-metadata", "title=" + title,
                "-metadata", "artist=Gossamer", "-metadata", "album=" + album, path], check=True, timeout=15)
        files.append(path)
    write_minimal_png(files[-1].parent / "cover.png")
    return files


def xdo(*args):
    return sp.check_output(["xdotool", *map(str, args)], text=True, timeout=5).strip()


def capture(name, window):
    if options.capture:
        sp.run(["magick", "import", "-window", window, options.capture / (name + ".png")],
               timeout=10, check=True)


def ctl(*args):
    result = sp.run([cli, "--json", *args], stdout=sp.PIPE, timeout=22)
    assert result.returncode == 0, (args, result.stdout)
    reply = json.loads(result.stdout)
    assert reply["ok"], reply
    return reply


def exercise_studio(classic, visible, tree, stale, paused):
    profile = Path(os.environ["MUZAITEN_STATE_ROOT"])
    pins = profile / "state/umber/pins-glasswave.json"
    materials = profile / "config/now-playing"
    glass = materials / "glasswave.material"
    sleeve = materials / "sleeve.material"
    rows = "water reflection caustics amber edge tint lens response motion".split()
    defaults = dict.fromkeys(rows, 100)

    def open_player():
        xdo("windowfocus", "--sync", classic, "key", "F11")
        _, nodes = tree("now-playing", lambda n: n["now/toggle"]["label"] == "Play")
        assert nodes["now/switch"]["label"] == "Switch to Sleeve"
        window, = set(visible()) - {classic}
        xdo("windowfocus", "--sync", window)
        x, y, w, h = nodes["now/toggle"]["box"]
        return window, (round(x + w / 2), round(y + h / 2)), nodes["now/window"]["box"][2:]

    def unchanged():
        current = ctl("status")
        assert current["play_instance_id"] == paused["play_instance_id"], current
        assert current["track"]["occurrence_id"] == paused["track"]["occurrence_id"], current
        for field in ("state", "volume", "repeat", "shuffle"):
            assert current["playback"][field] == paused["playback"][field], current
        assert abs(current["playback"]["elapsed"] - paused["playback"]["elapsed"]) < .5, current

    def pixels(x, y, w, h):
        return sp.check_output([
            "ffmpeg", "-v", "error", "-nostdin", "-f", "x11grab", "-probesize", "32", "-draw_mouse", "0",
            "-window_id", window, "-video_size", f"{w}x{h}", "-i", f"{os.environ['DISPLAY']}+{x},{y}",
            "-frames:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"], timeout=5)

    def banner():
        # Wait for the pin banner so the reopened marks are laid out before hit testing.
        strip = pixels(width // 2 - 48, 12, 96, 10)
        return sum(r > 185 and g < 90 and b > 90 for r, g, b in struct.iter_unpack("BBB", strip)) > 100

    def annotate(text, expected):
        revision, _ = tree("now-playing")
        xdo("key", "F9")
        until("pin banner", banner, bool)
        stale(revision)
        xdo("mousemove", "--window", window, *orb, "click", 1)
        until("pin capture", pins.exists, bool)
        unchanged()
        xdo("type", "--delay", 35, text)
        capture("pin-card" if text == expected else "pin-reopened", window)
        xdo("key", "Return")
        data = until("saved pin", lambda: json.loads(pins.read_text()),
                     lambda d: len(d["pins"]) == 1 and d["pins"][0]["text"] == expected)
        assert data["format"] == "umber-pins/1"
        xdo("key", "F9")
        until("pin mode closed", banner, lambda shown: not shown)
        unchanged()
        return data["pins"][0]

    def saved(path, expected):
        def read():
            if not path.exists():
                return None
            settings = {}
            for line in path.read_text().splitlines():
                if line and not line.startswith("#"):
                    key, value = line.split("=", 1)
                    settings[key] = int(value)
            return settings
        until(f"{path.name} {expected}", read, lambda actual: actual == expected)

    def water():
        # Only sample the scene, excluding the editor on the right.
        return hashlib.sha256(pixels(0, height // 3, width // 2, height // 4)).hexdigest()

    window, orb, (width, height) = open_player()
    pin = annotate("play pin", "play pin")
    assert (pin["view"], pin["theme"], pin["node_label"]) == ("now-playing", "glasswave", "Play orb"), pin
    assert pin["node_id"] and abs(pin["u"] - .5) < .02 and abs(pin["v"] - .5) < .02, pin
    assert (pin["shot_w"], pin["shot_h"]) == (width, height), pin
    shot, frame = Path(pin["shot_png"]), Path(pin["shot_umbf"])
    assert shot.parent == frame.parent == pins.parent and shot == frame.with_suffix(".jxl"), pin
    assert frame.suffix == ".umbf" and frame.stat().st_size > width * height * 4
    assert shot.stat().st_size > 64 and is_valid_jxl(shot.read_bytes())
    with frame.open("rb") as stream:
        magic, _, _, w, h, _, images, _, frames = struct.unpack("<4s8I", stream.read(36))
    assert (magic, w, h, images, frames) == (b"UMBF", width, height, 1, 1)
    print("Pinned the Play orb with a note, JPEG XL and a fullscreen Umber frame")

    revision, _ = tree("now-playing")
    xdo("key", "F12")
    initial = water()
    until("moving water", water, lambda digest: digest != initial)
    xdo("key", "f", "Right")
    edited = dict(defaults, water=105)
    saved(glass, edited)
    stale(revision)
    frozen = until("frozen water", water, lambda digest: water() == digest)
    capture("studio-glasswave", window)
    xdo("key", "b")
    before = until("original ripples", water, lambda digest: digest != frozen and water() == digest)
    saved(glass, edited)
    xdo("key", "b")
    until("edited ripples", water, lambda digest: digest == frozen)
    xdo("key", "ctrl+z")
    saved(glass, defaults)
    until("undo on screen", water, lambda digest: digest == before)
    xdo("key", "ctrl+y")
    saved(glass, edited)
    until("redo on screen", water, lambda digest: digest == frozen)
    xdo("key", *(["Down", "Right"] * (len(rows) - 1)))
    saved(glass, dict.fromkeys(rows, 105))
    xdo("key", "r")
    saved(glass, defaults)
    xdo("mousemove", "--window", window, *orb, "click", 1, "key", "Right")
    saved(glass, dict(defaults, amber=105))
    unchanged()
    xdo("key", "r", "a", "Right")
    saved(glass, edited)
    print("All Glasswave sliders saved. Freeze, Before, Undo and Redo matched rendered water. Reset restored defaults")

    xdo("key", "Escape", "2")
    tree("now-playing", lambda n: n["now/switch"]["label"] == "Switch to Glasswave")
    xdo("key", "F12", "Left")
    saved(sleeve, dict(edge=95, tint=100, motion=100))
    saved(glass, edited)
    capture("studio-sleeve", window)
    unchanged()
    xdo("key", "Escape", "1")
    tree("now-playing", lambda n: n["now/switch"]["label"] == "Switch to Sleeve")
    xdo("key", "Escape")
    tree("queue")

    window, orb, (width, height) = open_player()
    reopened = annotate(" saved", "play pin saved")
    assert reopened == dict(pin, text="play pin saved"), reopened
    xdo("key", "F12", "Right")
    saved(glass, dict(defaults, water=110))
    saved(sleeve, dict(edge=95, tint=100, motion=100))
    xdo("key", "Escape", "Escape")
    tree("queue")
    unchanged()
    print("Reopened the same pin and persisted material. Sleeve stayed separate and transport stayed paused")


def exercise(host, desktop, runtime, files):
    def rpc(command, **args):
        reply = runtime.request(dict(command=command, args=args))
        assert reply["ok"], reply
        return reply

    def request(op, **args):
        reply = desktop.request(dict(id=1, op=op, **args))
        assert reply["id"] == 1, reply
        if op == "inspect.tree" and reply.get("error", {}).get("name") == "unavailable":
            return {}
        assert reply["ok"], (op, args, reply)
        return reply["result"]

    def tree(screen, ready=lambda nodes: True):
        def inspect():
            frame = request("inspect.tree")
            nodes = {n["id"]: n["described"] for n in frame.get("nodes", ())}
            return frame.get("screen"), frame.get("revision"), nodes
        _, revision, nodes = until(screen, inspect, lambda v: v[0] == screen and ready(v[2]))
        return revision, nodes

    def activate(node):
        request("act.activate", node=node)

    def stale(revision):
        reply = desktop.request(dict(id=2, op="act.key", key="Escape", revision=revision))
        assert not reply["ok"] and reply["error"]["name"] == "unavailable", reply

    def status(**fields):
        return until(str(fields), lambda: ctl("status"),
                     lambda s: all(s["playback"][k] == v for k, v in fields.items()))

    def queue():
        return [t["occurrence_id"] for t in ctl("queue")["tracks"]]

    def cards(nodes):
        return [key for key in nodes if key.startswith("now/play[")]

    def visible():
        return xdo("search", "--onlyvisible", "--pid", host.pid).split()

    def point(node, fraction=.5):
        x, y, w, h = node["box"]
        return round(x + fraction * w), round(y + h / 2)

    @contextmanager
    def drag(start, end):
        xdo("mousemove", "--window", window, *start, "mousedown", 1)
        try:
            until("pointer press", rest, lambda settled: not settled)
            xdo("mousemove", "--window", window, *end)
            assert not rest()
            yield
        finally:
            xdo("mouseup", 1)

    def rest():
        return request("observe.rest", within=0)["rest"]

    def preference(index):
        result = rpc("personal-annotation-inspect", path=str(files[index]))
        assert result["recording"] == tracks[index]["recording_id"], result
        group = result["preference"]
        assert not group["conflict"] and len(group["values"]) <= 1, group
        return group["values"][0] if group["values"] else {}

    def heart(liked):
        def matches(node):
            return (node and node["label"] == ("Unlike" if liked else "Like")
                    and "Disabled" not in node["flags"] and ("Checked" in node["flags"]) == liked)
        until(f"heart checked={liked}", lambda: tree(now)[1].get("now/like"), matches)

    request("hello", protocol="mahaf-protocol/1")
    hello = rpc("hello", client_id="now-playing-check", actor_id="now-playing-check", access_tier="admin")
    if options.core:
        assert hello["generation"] == os.environ["MUZAITEN_STORE_GENERATION"], hello
    now = "now-playing"
    tree("queue", lambda n: "frame/tab[queue]" in n)
    classic_window, = visible()
    xdo("windowfocus", "--sync", classic_window, "key", "F11")
    _, empty = tree(now, lambda n: n["now/title"]["label"] == "Nothing playing")
    assert not cards(empty) and "Disabled" in empty["now/toggle"]["flags"]
    assert "Disabled" in empty["now/seek"]["flags"]
    activate("now/queue")
    tree("queue", lambda n: "frame/tab[queue]" in n)
    xdo("windowfocus", "--sync", classic_window)
    print("Empty queue keeps Play and Seek disabled, Open queue returns to Classic")
    rpc("library-roots-add", path=str(files[0].parent.parent))
    rpc("library-scan-start")
    scan = until("media scan", lambda: rpc("library-scan-status"), lambda s: s["idle"])
    assert not scan["last_outcome"]["error"] and not scan["last_outcome"]["canceled"], scan
    ctl("volume", "44")
    ctl("enqueue", "--play", *files)
    active = status(state="playing", can_seek=True, volume=44)
    ctl("seek", "0:17")
    until("initial seek", lambda: ctl("status")["playback"]["elapsed"], lambda t: t >= 16.5)
    tracks = ctl("queue")["tracks"]
    assert all(t["local_library"] for t in tracks), tracks
    original = [t["occurrence_id"] for t in tracks]
    assert len(original) == len(set(original)) == len(files)
    assert active["output"]["transport"] == "silent" and active["track"]["occurrence_id"] == original[0]
    assert active["track"]["title"] == files[0].stem
    classic_window, = visible()
    if options.studio:
        ctl("pause")
        exercise_studio(classic_window, visible, tree, stale, status(state="paused"))
        assert queue() == original
        return
    revision, classic = tree("queue", lambda n: "frame/menu[1]" in n)
    assert classic["frame/menu[1]"]["label"] == "View"
    activate("frame/menu[1]")
    _, menu = tree("queue", lambda n: any(k.startswith("menu/action[") for k in n))
    item, = [k for k, n in menu.items() if k.startswith("menu/action[") and n["label"] == "Now Playing"]
    activate(item)
    print("View > Now Playing dispatched from Classic")
    entering, controls = tree(now, lambda n: len(cards(n)) == len(files) - 1 and n["now/toggle"]["label"] == "Pause")
    assert entering > revision and controls["now/title"]["label"] == files[0].stem
    assert "Gossamer" in controls["now/byline"]["label"]
    assert controls["now/volume"]["value"] == "44%"
    assert controls["now/switch"]["label"] == "Switch to Sleeve"
    assert active["portable_annotations"] is options.core
    if not options.core:
        assert "now/like" not in controls or "Disabled" in controls["now/like"]["flags"]
    stale(revision)
    window, = set(visible()) - {classic_window}
    geometry = dict(line.split("=", 1) for line in xdo("getwindowgeometry", "--shell", window).splitlines())
    assert controls["now/window"]["box"] == [0, 0, int(geometry["WIDTH"]), int(geometry["HEIGHT"])]
    print("Now Playing window", controls["now/window"]["box"])
    xdo("windowfocus", "--sync", window)
    xdo("mousemove", "--window", window, 2, 2)

    def sample():
        return rpc("playback-spectrum", occurrence_id=original[0], play_instance_id=active["play_instance_id"])

    first = until("live audio", sample, lambda s: s["available"])
    second = until("successive audio frame", sample, lambda s: s["available"] and s["sequence"] != first["sequence"])
    assert second["occurrence_id"] == original[0] and second["play_instance_id"] == active["play_instance_id"]
    assert len(second["bands"]) == 32 and max(second["bands"]) > 0 and second["level"] > 0
    print("Live playback with matching spectrum frames", first["sequence"], second["sequence"])
    capture("glasswave", window)
    activate("now/switch")
    _, sleeve = tree(now, lambda n: n["now/switch"]["label"] == "Switch to Glasswave")
    assert sleeve["now/title"]["box"] != controls["now/title"]["box"]
    xdo("mousemove", "--window", window, 8, 2)
    capture("sleeve", window)
    activate("now/toggle")
    paused = status(state="paused")["playback"]
    tree(now, lambda n: n["now/toggle"]["label"] == "Play")
    assert not sample()["available"]
    activate("now/volume")
    status(volume=49)
    tree(now, lambda n: n["now/volume"]["value"] == "49%")
    activate("now/seek")
    until("five-second seek", lambda: ctl("status")["playback"]["elapsed"],
          lambda seconds: abs(seconds - paused["elapsed"] - 5) < .5)
    _, controls = tree(now)
    seek = controls["now/seek"]
    with drag(point(seek, .2), point(seek)):
        assert abs(ctl("status")["playback"]["elapsed"] - paused["elapsed"] - 5) < .5
    until("midpoint seek", lambda: ctl("status")["playback"]["elapsed"], lambda s: abs(s - 30) < .5)
    print("Switched presentation, paused, raised volume and sought by keyboard and pointer")

    _, controls = tree(now, lambda n: len(cards(n)) == 5 and "Shift+Left" in n[cards(n)[0]]["note"])
    rows = cards(controls)
    assert controls[rows[0]]["label"] == controls[rows[3]]["label"] == "Play Wild Bloom"
    source, target = point(controls[rows[1]]), point(controls[rows[0]])
    with drag(source, target):
        xdo("key", "Escape")
        until("cancelled card drag", rest, lambda settled: settled)
    tree(now, lambda n: cards(n) == rows)
    assert queue() == original
    with drag(source, target):
        assert queue() == original
        capture("held-card", window)
    moved = original.copy()
    moved[1], moved[2] = moved[2], moved[1]
    until("queue drop", queue, lambda ids: ids == moved)
    swapped = [rows[1], rows[0], *rows[2:]]
    tree(now, lambda n: cards(n) == swapped and "Shift+Right" in n[rows[1]]["note"])
    request("act.focus", node=rows[1])
    request("act.key", key="Shift+Right")
    until("keyboard reorder", queue, lambda ids: ids == original)
    tree(now, lambda n: cards(n) == rows and "Shift+Left" in n[rows[0]]["note"])
    activate(rows[3])
    jump = until("second matching title", lambda: ctl("status"),
                 lambda s: s["track"]["occurrence_id"] == original[4] and s["playback"]["state"] == "playing")
    assert jump["queue"]["current_index"] == 4 and queue() == original and not sample()["available"]
    leaving, _ = tree(now, lambda n: n["now/title"]["label"] == "Wild Bloom" and len(cards(n)) == 1)
    print("Confirmed held and committed drag, keyboard reorder and jump to the second matching occurrence")

    xdo("key", "Escape")
    restored, nodes = tree("queue", lambda n: "frame/tab[queue]" in n)
    assert restored > leaving and nodes["frame/window"]["box"] == classic["frame/window"]["box"]
    assert visible() == [classic_window]
    stale(leaving)
    xdo("windowfocus", "--sync", classic_window, "key", "F11")
    _, reopened = tree(now, lambda n: n["now/title"]["label"] == "Wild Bloom" and n["now/volume"]["value"] == "49%")
    assert reopened["now/switch"]["label"] == sleeve["now/switch"]["label"]
    assert status(state="playing")["play_instance_id"] == jump["play_instance_id"]
    for label in ("Resume motion", "Reduce motion"):
        activate("now/motion")
        tree(now, lambda n: n["now/motion"]["label"] == label)
    for field, modes in (("repeat", ("all", "one", "off")), ("shuffle", ("queue", "off"))):
        for mode in modes:
            activate("now/" + field)
            status(**{field: mode})
            if field == "repeat":
                tree(now, lambda n: n["now/repeat"]["value"].lower() == mode)
            else:
                tree(now, lambda n: ("Checked" in n["now/shuffle"]["flags"]) == (mode != "off"))
    print("Motion, repeat and shuffle controls updated")
    if options.core:
        # The earlier same-title recording is an independent negative control.
        assert tracks[1]["recording_id"] != tracks[4]["recording_id"]
        assert not any(preference(i) for i in (1, 4, 5))
        heart(False)
        activate("now/like")
        saved = until("saved like", lambda: preference(4), lambda v: v.get("value") == "like")
        assert saved["state"] == "set" and not preference(1) and not preference(5)
        heart(True)
        print("Liked only the second matching recording")
    for action, index in (("now/next", 5), ("now/previous", 4)):
        activate(action)
        until(action, lambda: ctl("status")["track"]["occurrence_id"], lambda occurrence: occurrence == original[index])
        tree(now, lambda n: n["now/title"]["label"] == files[index].stem)
        if options.core:
            assert preference(index) == (saved if index == 4 else {})
            heart(index == 4)
    if options.core:
        activate("now/switch")
        tree(now, lambda n: n["now/switch"]["label"] == "Switch to Sleeve")
        heart(True)
        activate("now/like")
        cleared = until("cleared like", lambda: preference(4), lambda v: v.get("state") == "cleared")
        assert cleared["id"] != saved["id"] and cleared["value"] is None
        assert not preference(1) and not preference(5)
        heart(False)
        activate("now/switch")
        tree(now, lambda n: n["now/switch"]["label"] == "Switch to Glasswave")
        heart(False)
        print("Like survived navigation, stayed scoped to one recording and cleared in both presentations")
    activate("now/exit")
    tree("queue", lambda n: "frame/tab[queue]" in n)
    assert visible() == [classic_window] and ctl("ui", "state")["section"] == "queue"
    assert status(state="playing")["track"]["occurrence_id"] == original[4]
    print("Escape restored Classic, F11 reopened Now Playing, and exit preserved playback")
    ctl("stop")
    status(state="stopped")
    xdo("windowfocus", "--sync", classic_window, "key", "F11")
    _, stopped = tree(now, lambda n: n["now/toggle"]["label"] == "Play queue")
    assert stopped["now/title"]["label"] == "Ready to play"
    assert "Disabled" not in stopped["now/toggle"]["flags"] and not cards(stopped)
    activate("now/toggle")
    status(state="playing")
    tree(now, lambda n: n["now/toggle"]["label"] == "Pause")
    assert queue() == original
    activate("now/exit")
    tree("queue", lambda n: "frame/tab[queue]" in n)
    print("Play queue restarts the stopped queue without replacing any occurrences")


def run():
    if options.core:
        select_core()
    files = fixture(Path.home() / "music")
    endpoint = Path(os.environ["XDG_RUNTIME_DIR"]) / "desktop.sock"
    env = dict(os.environ, MUZAITEN_AUDIO_SINK="fakesink", SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy",
               SDL_RENDER_DRIVER="software", LIBGL_ALWAYS_SOFTWARE="1")
    args = [cli, "gui", "--no-tray", "--backend", options.backend, "--view", "queue",
            "--protocol", endpoint, "--size", "1200x750"]
    if options.capture:
        args.append("--verbose")
    with sp.Popen(args, env=env) as host:
        try:
            ctl("startup", "--wait", "first_meaningful_frame", "--timeout", "15000")
            owner = ctl("instance", "--wait")
            assert owner["pid"] == host.pid and owner["owns_runtime"] and owner["null_sink"], owner
            with UnixJsonClient(str(endpoint)) as desktop, UnixJsonClient(owner["runtime_socket"]) as runtime:
                exercise(host, desktop, runtime, files)
            receipt = ctl("quit", "--wait", "--timeout", "15000")
            assert receipt["pid"] == host.pid and receipt["exited"] and receipt["exit_code"] == 0, receipt
            assert host.wait(2) == 0 and not endpoint.exists() and not Path(owner["runtime_socket"]).exists()
        finally:
            if host.poll() is None:
                host.terminate()
                try:
                    host.wait(10)
                except sp.TimeoutExpired:
                    host.kill()
    print("PASS Now Playing through Muzaiten and Umber")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--core", action="store_true")
    parser.add_argument("--studio", action="store_true")
    parser.add_argument("--capture", type=Path)
    parser.add_argument("--backend", default="cpu", choices=("cpu", "vulkan"))
    options = parser.parse_args()
    private = (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR"),
               os.getenv("MUZAITEN_DEMO_SILENT_AUDIO")) == ("/tmp/home", "/tmp/profile", "/tmp/run", "1")
    if not __debug__ or not private or not os.getenv("DBUS_SESSION_BUS_ADDRESS"):
        parser.error("Run under tools/test-session with assertions enabled.")
    cli = options.build.resolve() / "muzaiten"
    if not all(cli.with_name(name).is_file() for name in ("muzaiten", "muzaiten-umber", "muzaiten-runtime")):
        parser.error("Expected the launcher, Umber and runtime in the supplied build directory.")
    if not os.getenv("DISPLAY"):
        Path("/tmp/.X11-unix").mkdir(mode=0o1777, exist_ok=True)
        os.execvp("xvfb-run", ["xvfb-run", "-a", "-s", "-screen 0 1600x900x24 -nolisten tcp -extension GLX",
                                sys.executable, "-IBu", *sys.argv])
    run()
