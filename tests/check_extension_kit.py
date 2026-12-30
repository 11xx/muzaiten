"""The extension kit: its generated extension, its verdicts, and the same extension in the real player."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import isolated_env, wait_for_runtime_ready, wrap_dbus  # noqa: E402

KIT = Path(__file__).resolve().parents[1] / "tools/extension-kit/extension-dev"

PLAYABLE = '''#!/usr/bin/env python3
import wave
from muzaiten_extension import Extension, item, stream

ext = Extension()
song = ext.directory("data") / "song.wav"
with wave.open(str(song), "wb") as out:
    out.setnchannels(1)
    out.setsampwidth(2)
    out.setframerate(8000)
    out.writeframes(bytes(8000 * 2 * 20))


@ext.action("stations")
def stations(input):
    print("a stray print stays out of the protocol")
    return [item("one", title="Offline Song", artist="The Paper Boats")]


@ext.resolve
def resolve(key, purpose):
    return stream(song.as_uri(), codec="pcm")


@ext.report
def report(event):
    with (ext.directory("state") / "events").open("a") as out:
        print(event["kind"], file=out)


ext.run()
'''


def kit(*words, status=0):
    done = subprocess.run([sys.executable, "-IB", KIT, *words], capture_output=True, text=True, timeout=30)
    assert done.returncode == status, (words, done)
    return done.stdout + done.stderr


def edit(path, old, new):
    text = path.read_text()
    assert old in text, (path, old)
    path.write_text(text.replace(old, new))


def verdicts(root):
    source = root / "radio"
    kit("new", "example.radio", source)
    assert "not empty" in kit("new", "example.radio", source, status=1)
    assert "no problems" in kit("check", source)
    assert kit("run", source).count("ok ") == 4

    helper, manifest = source / "helper.py", source / "example.radio.extension.json"
    good_helper, good_manifest = helper.read_text(), manifest.read_text()
    edit(helper, "STATIONS[key]", "STATIONS[missing]")
    shown = kit("run", source, status=1)
    assert "NameError" in shown and "FAIL resolve groove" in shown
    for old, new, expected in (
        ("https://radio.example/groove.mp3", "http://radio.example/groove.mp3", "must be https"),
        ("https://radio.example/groove.mp3", "file:///etc/hostname", "must be inside"),
        ("ext.run()", "raise SystemExit(3)", "stopped with status 3"),
        ("ext.run()", "ext._out.write('debug\\n'); ext._out.flush(); ext.run()", "only protocol messages"),
        ('@ext.action("stations")', '@ext.action("station")', 'no action "station"'),
    ):
        helper.write_text(good_helper)
        edit(helper, old, new)
        assert expected in kit("run", source, status=1), expected
    helper.write_text(good_helper)

    broken = json.loads(good_manifest)
    broken.update(name="", version=1, capabilities=["actions", "secrets", "accounts"], executable="./missing",
                  actions=[{"id": "A", "label": "", "placement": "menu"}])
    manifest.write_text(json.dumps(broken))
    shown = kit("check", source, status=1)
    for field in ("name:", "version:", "executable:", '"secrets"', '"accounts"', "actions[0].id", "actions[0].label",
                  "actions[0].placement", "actions[0].input"):
        assert field in shown, (field, shown)


def play(root, runtime, cli):
    env, state_root, sock = isolated_env(root / "player")
    source = root / "playable"
    kit("new", "example.kit", source)
    (source / "helper.py").write_text(PLAYABLE)
    edit(source / "example.kit.extension.json", '"media.resolve"', '"media.resolve", "playback.report"')
    assert "ok   report ended" in kit("run", source)
    env["MUZAITEN_EXTENSIONS_PATH"] = str(source)

    def ctl(*words):
        done = subprocess.run([cli, "--state-root", state_root, "--json", *words], env=env, capture_output=True,
                              text=True, timeout=10)
        assert done.returncode == 0, (words, done)
        return json.loads(done.stdout)

    def wait_for(read, what):
        end = time.monotonic() + 10
        while time.monotonic() < end:
            if read():
                return
            time.sleep(.05)
        raise AssertionError(f"timed out waiting for {what}: {ctl('extensions', 'status')}")

    player = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(state_root)]), env=env,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wait_for_runtime_ready(sock, player)
        ctl("extensions", "enable", "example.kit")
        ctl("extensions", "invoke", "example.kit", "stations")
        wait_for(lambda: [row["title"] for row in ctl("queue")["tracks"]] == ["Offline Song"], "the song")
        ctl("jump", "0")
        wait_for(lambda: ctl("status")["playback"]["elapsed"] > .3, "sound")
        events = state_root / "state/extensions/example.kit/events"
        wait_for(lambda: events.exists() and "started" in events.read_text().split(), "a playback report")
    finally:
        subprocess.run([cli, "--state-root", state_root, "runtime", "stop"], env=env, timeout=20,
                       stdout=subprocess.DEVNULL)
        player.wait(10)


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-kit-") as scratch:
        root = Path(scratch).resolve()
        verdicts(root)
        play(root, runtime, cli)
    print("kit verdicts and playback match")


if __name__ == "__main__":
    main()
