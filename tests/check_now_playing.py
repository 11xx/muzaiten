"""Exercise Now Playing through the launcher, desktop protocol and real runtime.

    tools/test-session build python3 -IBu tests/check_now_playing.py build [--core] [--studio]

The default checks design selection and transport on legacy storage.
--core stages the synthetic paired stores and verifies saved likes.
--studio exercises pins, editable designs and package exchange on a
developer build instead of transport. Requires Xvfb, xauth, xdotool and FFmpeg.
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


def until(description, read, ready, timeout=10):
    deadline = time.monotonic() + timeout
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


def pixels(window, x, y, w, h):
    return sp.check_output([
        "ffmpeg", "-v", "error", "-nostdin", "-f", "x11grab", "-probesize", "32", "-draw_mouse", "0",
        "-window_id", window, "-video_size", f"{w}x{h}", "-i", f"{os.environ['DISPLAY']}+{x},{y}",
        "-frames:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"], timeout=5)


def previews(window, nodes):
    # The placeholder is a muted gradient with a caption. A rendered
    # miniature contains detailed artwork within the card's inner region.
    for key, node in nodes.items():
        if not key.startswith("now/design["):
            continue
        x, y, w, h = node["box"]
        crop = (x + w // 10, y + h // 10, w * 8 // 10, h * 6 // 10)
        until(f"rendered preview for {key}",
              lambda: len(set(struct.iter_unpack("BBB", pixels(window, *crop)))), lambda colors: colors > 512)


def ctl(*args):
    result = sp.run([cli, "--json", *args], stdout=sp.PIPE, timeout=22)
    assert result.returncode == 0, (args, result.stdout)
    reply = json.loads(result.stdout)
    assert reply["ok"], reply
    return reply


def design(tree, title):
    return tree("now-playing", lambda n: n["now/switch"]["label"] == f"Choose design, {title}")[1]


def picker(tree, design_id, *, focus=None, quality=None):
    def matches(nodes):
        selected = {k for k, n in nodes.items() if "Selected" in n["flags"]}
        return (f"now/design[{design_id}]" in selected
                and (quality is None or f"now/quality[{quality}]" in selected)
                and (focus is None or "Focused" in nodes.get(focus, {}).get("flags", ())))

    revision, nodes = tree("now-picker", matches)
    root = nodes["now/picker"]
    assert root["kind"] == "Dialog" and root["label"] == "Choose design" and "Modal" in root["flags"]
    assert "now/toggle" not in nodes and "now/seek" not in nodes
    assert sum("Focused" in n["flags"] for n in nodes.values()) == 1
    for prefix in ("now/design[", "now/quality["):
        assert sum("Selected" in n["flags"] for k, n in nodes.items() if k.startswith(prefix)) == 1
    return revision, nodes


def exercise_picker(window, tree, request, stale, point):
    previous, _ = tree("now-playing")
    request("act.key", key="F10")
    picker(tree, "glasswave")
    request("act.key", key="F10")
    tree("now-playing")
    request("act.activate", node="now/switch")
    glass = "now/design[glasswave]"
    sleeve = "now/design[sleeve]"
    revision, nodes = picker(tree, "glasswave", focus=glass, quality="auto")
    stale(previous)
    choices = {key: n["label"] for key, n in nodes.items() if key.startswith("now/design[")}
    assert choices == {f"now/design[{s.lower()}]": s for s in ("Glasswave", "Sleeve", "Groove", "Aurora")}
    assert {"now/import", "now/export", "now/reload", "now/done"} <= nodes.keys()
    previews(window, nodes)
    capture("designs", window)
    request("act.key", key="Right")
    picker(tree, "glasswave", focus=sleeve)
    stale(revision)
    xdo("key", "Return")
    picker(tree, "sleeve", focus=sleeve)
    for quality in ("50", "75", "full", "auto"):
        key = f"now/quality[{quality}]"
        request("act.activate", node=key)
        revision, _ = picker(tree, "sleeve", focus=key, quality=quality)
    request("act.activate", node="now/done")
    controls = design(tree, "Sleeve")
    stale(revision)

    xdo("mousemove", "--window", window, *point(controls["now/switch"]), "click", 1)
    _, nodes = picker(tree, "sleeve", focus=sleeve)
    xdo("mousemove", "--window", window, *point(nodes["now/design[groove]"]), "click", 1)
    picker(tree, "groove")
    xdo("key", "Escape")
    grove = design(tree, "Groove")
    dial = "now/adjust[studio_light]"
    assert grove[dial]["value"] == "50%"
    request("act.activate", node=dial)
    _, updated = tree("now-playing", lambda n: n.get(dial, {}).get("value") == "55%")
    xdo("mousemove", "--window", window, *point(updated[dial]), "click", 5)
    tree("now-playing", lambda n: n.get(dial, {}).get("value") == "50%")
    xdo("mousemove", "--window", window, 2, 2)
    capture("groove", window)
    for key, title in (("v", "Aurora"), ("1", "Glasswave"), ("3", "Groove"), ("4", "Aurora"), ("2", "Sleeve")):
        xdo("key", key)
        controls = design(tree, title)
        if key == "v":
            capture("aurora", window)
    xdo("key", "F10")
    picker(tree, "sleeve", focus=sleeve)
    request("act.focus", node=glass)
    picker(tree, "sleeve", focus=glass)
    xdo("key", "F10")
    print("Design picker reported focus and selection separately. Mouse, keyboard and quality controls worked")
    return design(tree, "Sleeve")


def design_directory():
    return Path(os.environ["MUZAITEN_STATE_ROOT"]) / "config/now-playing"


def install_variant(window, tree, stale, activate, base):
    designs = design_directory()
    xdo("key", "F10")
    picker(tree, base.lower())
    activate("now/export")
    tree("now-picker", lambda n: "now/copy" in n)
    exported, = (designs / "exports").glob("*.ushpack")
    variant = exported.stem
    installed = designs / "packages" / exported.name
    package = exported.read_bytes()
    assert package and not installed.exists()
    activate("now/import")
    revision, entry = tree("now-picker", lambda n: "now/path" in n)
    assert set(entry) == {"now/picker", "now/path", "now/install", "now/cancel"}
    assert entry["now/picker"]["label"] == "Import a design"
    assert entry["now/path"]["kind"] == "Field" and "Focused" in entry["now/path"]["flags"]
    broken = Path.home() / "damaged.ushpack"
    broken.write_bytes(package[:20])
    xdo("type", "--delay", 12, str(broken))
    xdo("key", "Return")
    _, error = tree("now-picker", lambda n: "Import failed" in n["now/picker"]["note"])
    assert str(broken) not in str(error) and not installed.exists()
    stale(revision)
    xdo("type", "--delay", 12, str(exported))
    xdo("key", "Return")
    _, variants = picker(tree, variant)
    assert installed.read_bytes() == package and (designs / "selected").read_text() == variant
    assert "now/design[glasswave]" not in variants
    title = variants[f"now/design[{variant}]"]["label"]
    assert title and title != base
    previews(window, variants)
    capture("installed-variant", window)
    activate("now/design-previous")
    tree("now-picker", lambda n: "now/design[glasswave]" in n)
    xdo("key", "Page_Down")
    picker(tree, variant)
    activate("now/import")
    tree("now-picker", lambda n: "now/path" in n)
    xdo("type", "--delay", 12, str(exported))
    xdo("key", "Return")
    tree("now-picker", lambda n: "Import failed" in n["now/picker"]["note"])
    assert installed.read_bytes() == package
    xdo("key", "Escape")
    picker(tree, variant)
    activate("now/done")
    design(tree, title)
    print("Installed a variant from its typed path and rejected damaged and duplicate packages")
    return variant, title, package


def check_replay(frame, pin, source, paused, package):
    meta = json.loads(frame.with_suffix(".replay.json").read_text())
    assert meta["format"] == "ushpar-replay/1" and meta["package"] == package
    assert meta["renderer"] == options.backend, meta["renderer"]
    assert meta["site"] == "play" and meta["style"] == pin["theme"]
    assert int(meta["node_id"]) == pin["node_id"]
    assert (meta["width"], meta["height"]) == (pin["shot_w"], pin["shot_h"])
    signals = meta["signals"]
    assert not signals["playing"] and abs(signals["volume"] * 100 - paused["playback"]["volume"]) < .01
    assert abs(signals["elapsed"] - paused["playback"]["elapsed"]) < .5
    bindings = {v["bind"]: v for v in meta["scene_properties"] if "bind" in v}
    assert bindings["key"]["inputs"]["warm"] == signals["warm"]
    assert any(v.get("param") == "amber" for v in meta["properties"])
    for prop in meta["properties"] + meta["scene_properties"]:
        start = prop["offset"]
        assert source[start:start + prop["length"]] == prop["source"].encode()
    data = gzip.decompress(frame.with_suffix(".replay").read_bytes())
    header = struct.Struct("=8s8IQd")
    magic, _, _, length, count, w, h, quarters, vk, digest, clock = header.unpack_from(data)
    assert magic == b"USHPIN1\0" and data[header.size:header.size + length] == source
    assert (count, w, h, quarters, bool(vk)) == (len(signals), meta["width"], meta["height"],
                                                 meta["scale"] * 4, meta["renderer"] == "vulkan")
    assert clock == meta["clock"] and f"{digest:016x}" == meta["source_hash"]
    assert len(data) > w * h * 4 + header.size + length


def exercise_studio(classic, visible, tree, stale, paused, activate):
    profile = Path(os.environ["MUZAITEN_STATE_ROOT"])
    pins = profile / "state/umber/pins-glasswave.json"
    designs = design_directory()
    glass = designs / "glasswave.ush"
    sleeve = designs / "sleeve.ush"

    def open_player(title="Glasswave"):
        xdo("windowfocus", "--sync", classic, "key", "F11")
        _, nodes = tree("now-playing", lambda n: n["now/toggle"]["label"] == "Play")
        assert nodes["now/switch"]["label"] == f"Choose design, {title}"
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

    def banner():
        # Wait for the pin banner so the reopened marks are laid out before hit testing.
        strip = pixels(window, width // 2 - 48, 12, 96, 10)
        return sum(r > 185 and g < 90 and b > 90 for r, g, b in struct.iter_unpack("BBB", strip)) > 100

    def annotate(text, expected, capture_name):
        revision, _ = tree("now-playing")
        xdo("key", "F9")
        until("pin banner", banner, bool)
        stale(revision)
        xdo("mousemove", "--window", window, *orb, "click", 1)
        until("pin capture", pins.exists, bool)
        unchanged()
        xdo("type", "--delay", 35, text)
        capture(capture_name, window)
        xdo("key", "Return")
        data = until("saved pin", lambda: json.loads(pins.read_text()),
                     lambda d: len(d["pins"]) == 1 and d["pins"][0]["text"] == expected)
        assert data["format"] == "umber-pins/1"
        xdo("key", "F9")
        until("pin mode closed", banner, lambda shown: not shown)
        unchanged()
        return data["pins"][0]

    def saved(path, expected):
        until(f"saved {path.name}", lambda: path.read_text() if path.exists() else None,
              lambda actual: actual == expected)

    def water():
        # Only sample the scene, excluding the editor on the right.
        return hashlib.sha256(pixels(window, 0, height // 3, width // 2, height // 4)).hexdigest()

    window, orb, (width, height) = open_player()
    pin = annotate("play pin", "play pin", "pin-card")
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
    source = frame.with_suffix(".ush").read_bytes()
    check_replay(frame, pin, source, paused, "glasswave")
    defaults = source.decode()
    rows = []
    for line in defaults.splitlines():
        parts = line.split()
        if parts[:1] == ["site"]:
            site = parts[1]
        elif parts[:1] in (["param"], ["bind"]):
            rows.append(f"{site}.{parts[1]}")
    print("Pinned Play with a note, JPEG XL, Umber frame, editable source and matching replay inputs")

    revision, _ = tree("now-playing")
    xdo("key", "F12")
    initial = water()
    until("moving water", water, lambda digest: digest != initial)
    xdo("key", "f", "Right")
    edited = defaults.replace("param water 1 ", "param water 1.05 ")
    assert edited != defaults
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
    # Follow the authored row order, including any intervening bindings.
    sliders = {"water.reflection", "water.caustics", "play.amber", "cover.edge", "cover.tint",
               "lens.lens", "scene.response", "scene.motion"}
    changed = edited
    keys = []
    for row in rows[1:]:
        keys.append("Down")
        if row in sliders:
            keys.append("Right")
            name = row.split(".")[1]
            changed = changed.replace(f"param {name} 1 ", f"param {name} 1.05 ", 1)
            sliders.remove(row)
        if not sliders:
            break
    assert not sliders, sliders
    xdo("key", *keys)
    saved(glass, changed)
    xdo("key", "r")
    saved(glass, defaults)
    xdo("mousemove", "--window", window, *orb, "click", 1, "key", "Right")
    amber = defaults.replace("param amber 1 ", "param amber 1.05 ")
    saved(glass, amber)

    def orb_pixels():
        return hashlib.sha256(pixels(window, orb[0] - 45, orb[1] - 45, 90, 90)).digest()

    origin = until("selected orb", orb_pixels, lambda digest: orb_pixels() == digest)
    xdo("mousemove", "--window", window, *orb, "mousedown", 1)
    try:
        xdo("mousemove", "--window", window, orb[0] + 80, orb[1] - 30)
        until("held layout preview", orb_pixels, lambda digest: digest != origin)
        assert glass.read_text() == amber
        capture("held-orb", window)
    finally:
        xdo("mouseup", 1)
    moved = until("committed orb position", glass.read_text, lambda text: text != amber)
    play = moved.split("site play ", 1)[1].split("site ", 1)[0]
    assert "param x 0 " not in play and "param y -" in play
    xdo("key", "ctrl+z")
    saved(glass, amber)
    unchanged()
    xdo("key", "r", "a", "Right")
    saved(glass, edited)
    xdo("key", "Home", *(["Down"] * rows.index("scene.key")), "Return")
    xdo("type", "--delay", 20, "mix(")
    xdo("key", "Return", "ctrl+a")
    assert glass.read_text() == edited
    expression = "mix(warm, cool, 0.5)"
    xdo("type", "--delay", 20, expression)
    xdo("key", "Return")
    old = next(line for line in edited.splitlines() if line.strip().startswith("bind key = "))
    bound = edited.replace(old, old.split("=")[0] + "= " + expression)
    saved(glass, bound)
    xdo("key", "ctrl+z")
    saved(glass, edited)
    xdo("key", "ctrl+y")
    saved(glass, bound)
    print("Checked sliders, invalid and valid expressions, Reset, Undo, Redo and frozen pixels")

    xdo("key", "Escape", "2")
    design(tree, "Sleeve")
    xdo("key", "F12", "Left")
    sleeve_edit = until("Sleeve edge", lambda: sleeve.read_text() if sleeve.exists() else "",
                        lambda text: "param edge 0.95 " in text)
    assert sleeve_edit.startswith("ushpar 1 player sleeve\n") and "param tint 1 " in sleeve_edit
    saved(glass, bound)
    capture("studio-sleeve", window)
    unchanged()
    xdo("key", "Escape", "1")
    design(tree, "Glasswave")
    xdo("key", "Escape")
    tree("queue")

    window, orb, (width, height) = open_player()
    reopened = annotate(" saved", "play pin saved", "pin-reopened")
    assert reopened == dict(pin, text="play pin saved"), reopened
    assert frame.with_suffix(".ush").read_bytes() == source
    xdo("key", "F12", "Right")
    final = bound.replace("param water 1.05 ", "param water 1.1 ")
    saved(glass, final)
    saved(sleeve, sleeve_edit)
    xdo("key", "Escape")
    design(tree, "Glasswave")
    unchanged()
    print("Reopened the same pin and persisted source. Sleeve stayed separate and transport stayed paused")

    variant, title, package = install_variant(window, tree, stale, activate, "Glasswave")
    xdo("key", "Escape")
    tree("queue")
    window, orb, (width, height) = open_player(title)
    pins = pins.with_name(f"pins-glasswave-{variant}.json")
    variant_pin = annotate("variant", "variant", "pin-variant")
    assert variant_pin["view"] == f"now-playing/{variant}"
    variant_frame = Path(variant_pin["shot_umbf"])
    variant_source = variant_frame.with_suffix(".ush").read_bytes()
    check_replay(variant_frame, variant_pin, variant_source, paused, variant)
    assert variant_source.decode().splitlines()[2:] == final.splitlines()[2:]
    unchanged()
    print("Reopened the edited variant with separate pins and its own replay")

    override = designs / f"{variant}.ush"
    xdo("key", "F12", "Right")
    expected = until("variant edit", lambda: override.read_text() if override.exists() else "",
                     lambda text: "param water 1.15" in text)
    external = "// Edited outside Studio\n" + expected
    override.write_text(external)
    xdo("key", "Right", "Escape")
    design(tree, title)
    assert override.read_text() == external
    xdo("key", "F10")
    picker(tree, variant)
    activate("now/reload")
    tree("now-picker", lambda n: "Could not reload" in n["now/picker"]["note"])
    activate("now/done")
    design(tree, title)
    xdo("key", "F12", "ctrl+z", "Escape")
    design(tree, title)
    xdo("key", "F10")
    picker(tree, variant)
    activate("now/reload")
    tree("now-picker", lambda n: "Reloaded from disk" in n["now/picker"]["note"])
    activate("now/done")
    design(tree, title)
    xdo("key", "F12", "Right")
    until("external edit retained", override.read_text,
          lambda text: text.startswith("// Edited outside Studio\n") and "param water 1.2" in text)
    assert (designs / "packages" / f"{variant}.ushpack").read_bytes() == package
    assert (designs / "exports" / f"{variant}.ushpack").read_bytes() == package
    saved(glass, final)
    xdo("key", "Escape", "Escape")
    tree("queue")
    unchanged()
    print("A stale edit could not overwrite the file. Undo and Reload adopted the external source")


def exercise(host, desktop, runtime, files):
    def rpc(command, **args):
        reply = runtime.request(dict(command=command, args=args))
        assert reply["ok"], reply
        return reply

    # Software Vulkan can compile on the first submit after the window reopens.
    # That submit can fall between inspection and activation.
    inspection_timeout = 25 if options.backend == "vulkan" else 10

    def request(op, **args):
        can_compile = op == "inspect.tree" or (op == "act.activate" and options.backend == "vulkan")
        reply = desktop.request(dict(id=1, op=op, **args), timeout=inspection_timeout if can_compile else 8)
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
        _, revision, nodes = until(screen, inspect, lambda v: v[0] == screen and ready(v[2]), inspection_timeout)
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
        exercise_studio(classic_window, visible, tree, stale, status(state="paused"), activate)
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
    assert controls["now/switch"]["label"] == "Choose design, Glasswave"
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
    sleeve = exercise_picker(window, tree, request, stale, point)
    assert status(state="playing")["play_instance_id"] == active["play_instance_id"] and queue() == original
    assert sleeve["now/title"]["box"] != controls["now/title"]["box"]
    xdo("mousemove", "--window", window, 8, 2)
    capture("sleeve", window)
    activate("now/toggle")
    paused = status(state="paused")["playback"]
    tree(now, lambda n: n["now/toggle"]["label"] == "Play")
    assert not sample()["available"]
    if not options.core:
        _, title, _ = install_variant(window, tree, stale, activate, "Sleeve")
        activate("now/motion")
        _, reduced = tree(now, lambda n: n["now/motion"]["label"] == "Resume motion")
        assert reduced["now/switch"]["label"] == f"Choose design, {title}"
        activate("now/motion")
        tree(now, lambda n: n["now/motion"]["label"] == "Reduce motion")
        xdo("key", "2")
        design(tree, "Sleeve")
        assert status(state="paused")["play_instance_id"] == active["play_instance_id"]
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
        picker(tree, "sleeve")
        activate("now/design[glasswave]")
        picker(tree, "glasswave")
        activate("now/done")
        design(tree, "Glasswave")
        heart(True)
        activate("now/like")
        cleared = until("cleared like", lambda: preference(4), lambda v: v.get("state") == "cleared")
        assert cleared["id"] != saved["id"] and cleared["value"] is None
        assert not preference(1) and not preference(5)
        heart(False)
        activate("now/switch")
        picker(tree, "glasswave")
        activate("now/design[sleeve]")
        picker(tree, "sleeve")
        activate("now/done")
        design(tree, "Sleeve")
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
