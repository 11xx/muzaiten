"""Generate synthetic media and compare a parity adapter's observations."""

import argparse
from copy import deepcopy
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def wav(title, recording, samples, rating=None):
    def chunk(kind, payload):
        padding = b"\0" if len(payload) % 2 else b""
        return kind + struct.pack("<I", len(payload)) + payload + padding

    def frame(kind, payload):
        return kind + struct.pack(">I", len(payload)) + b"\0\0" + payload

    # ID3v2.3 frames in a RIFF WAVE chunk. The encoding byte is Latin-1.
    frames = frame(b"TIT2", b"\0" + title) + frame(b"TPE1", b"\0Fixture Artist")
    frames += frame(b"TALB", b"\0Fixture Album") + frame(b"TYER", b"\0" + b"2024")
    frames += frame(b"UFID", b"http://musicbrainz.org\0" + recording)
    if rating is not None:
        frames += frame(b"TXXX", b"\0RATING\0" + rating)
    size = bytes((len(frames) >> shift) & 0x7f for shift in (21, 14, 7, 0))
    id3 = b"ID3\x03\x00\x00" + size + frames

    fmt = struct.pack("<HHIIHH", 1, 1, 8000, 16000, 2, 16)
    pcm = struct.pack("<4h", *samples) * 4000
    return chunk(b"RIFF", b"WAVE" + chunk(b"fmt ", fmt) + chunk(b"data", pcm) + chunk(b"ID3 ", id3))


def generate_music(music):
    music.mkdir()
    chorus = wav(b"Chorus", b"00000000-0000-4000-8000-000000000001", (0, 40, 0, -40), b"87")
    (music / "chorus.wav").write_bytes(chorus)
    (music / "chorus-copy.wav").write_bytes(chorus)
    (music / "interlude.wav").write_bytes(
        wav(b"Interlude", b"00000000-0000-4000-8000-000000000002", (0, 80, 0, -80)))


def run_adapter(adapter):
    with tempfile.TemporaryDirectory(dir="/dev/shm", prefix="mzp-") as directory:
        root = Path(directory)
        for name in ("app", "cache", "config", "data", "state", "run", "tmp", "bin"):
            (root / name).mkdir(mode=0o700)
        music = root / "music"
        generate_music(music)
        env = {
            "PATH": "/usr/bin:/bin", "LANG": "C.UTF-8", "TZ": "UTC", "QT_QPA_PLATFORM": "offscreen",
            "MUZAITEN_STATE_ROOT": str(root / "app"), "MUZAITEN_DEMO_SILENT_AUDIO": "1",
            "XDG_CACHE_HOME": str(root / "cache"), "XDG_CONFIG_HOME": str(root / "config"),
            "XDG_DATA_HOME": str(root / "data"), "XDG_STATE_HOME": str(root / "state"),
            "XDG_CONFIG_DIRS": str(root / "config"), "XDG_DATA_DIRS": str(root / "data"),
            "XDG_RUNTIME_DIR": str(root / "run"), "TMPDIR": str(root / "tmp"),
            "DBUS_SYSTEM_BUS_ADDRESS": f"unix:path={root}/run/no-system-bus",
        }
        result = subprocess.run([
            "unshare", "--user", "--map-current-user", "--net", "--pid", "--fork", "--kill-child",
            "--", "dbus-run-session", "--", "env", f"PATH={root / 'bin'}", str(adapter), str(music),
        ], env=env, cwd=root, check=True, stdout=subprocess.PIPE, timeout=35)
        return json.loads(result.stdout)


def differences(expected, actual, field=""):
    if type(expected) is type(actual) is dict:
        for key in sorted(expected.keys() | actual.keys()):
            path = f"{field}.{key}" if field else key
            if key not in actual:
                yield path, "field is missing"
            elif key not in expected:
                yield path, f"unexpected field {actual[key]!r}"
            else:
                yield from differences(expected[key], actual[key], path)
    elif type(expected) is type(actual) is list:
        if len(expected) != len(actual):
            yield f"{field}.length", f"expected {len(expected)}, observed {len(actual)}"
        for i, (want, got) in enumerate(zip(expected, actual)):
            yield from differences(want, got, f"{field}[{i}]")
    elif type(expected) is not type(actual) or expected != actual:
        yield field, f"expected {expected!r}, observed {actual!r}"


def check_negative_controls(expected, observed):
    # Mutate adapter observations before comparison. Each fault must fail at its
    # predicted field on a run whose unmodified observations already matched.
    controls = (
        ("collapse two playlist occurrences into one ID", "playlist.rows[2].occurrence",
         lambda value: value["playlist"]["rows"][2].update(occurrence="first-chorus")),
        ("sort saved queue by path", "queue.saved[0].paths[1]",
         lambda value: value["queue"]["saved"][0]["paths"].sort()),
        ("drop the older play of the same file", "history.plays.length",
         lambda value: value["history"]["plays"].pop()),
        ("use the rounded rating as the raw tag", "rating.raw_tag",
         lambda value: value["rating"].update(raw_tag=str(value["rating"]["effective"]))),
        ("apply an individual file's radio flag to its copy", "flags.per_file_after_reopen.chorus-copy.wav.never_radio",
         lambda value: value["flags"]["per_file_after_reopen"]["chorus-copy.wav"].update(never_radio=True)),
        ("leave out the absent lookup position", "library.length",
         lambda value: value["library"].pop(1)),
    )
    for name, field, mutate in controls:
        faulty = deepcopy(observed)
        mutate(faulty)
        errors = dict(differences(expected, faulty))
        if field not in errors:
            raise ValueError(f"control {name!r} did not fail at {field}: {errors}")
        print(f"Rejected {name}: {field}: {errors[field]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("expected", type=Path)
    parser.add_argument("adapter", type=Path)
    parser.add_argument("--negative-controls", action="store_true", help="exercise the legacy comparison controls")
    parser.add_argument("--show", action="store_true", help="print observations after a passing comparison")
    args = parser.parse_args()
    expected = json.loads(args.expected.read_text(encoding="utf-8"))
    adapter = args.adapter.resolve(strict=True)
    for run in (1, 2):
        observed = run_adapter(adapter)
        if errors := list(differences(expected, observed)):
            for field, message in errors:
                print(f"root {run}: {field}: {message}", file=sys.stderr)
            return 1
    print("Both independent roots matched the expected observations.")
    if args.negative_controls:
        check_negative_controls(expected, observed)
    if args.show:
        print(json.dumps(observed, indent=2, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(f"legacy parity: {error}")
