"""Verify LocalBindingReader::move byte-budget invariants across FLAC, WAV, and ID3 paths.

Takes ~2 s because it drives 11 full DomainCoordinator + ScanPipeline + LocalBindingReader::move
scenarios against sparse 32 MiB+ fixtures in a single coordinator process to verify:
- Two-candidate shared move budget witness (cap - 112 ID3 FLAC + cap + 4096 ID3 FLAC)
  qualifies without hitting ReadLimit.
- Two-candidate shared move refusal witness (65,510-byte ID3 FLAC + cap + 4096 non-FLAC)
  refuses with ReadLimit before streaming the oversized body.
- Per-path byte accounting for plain FLAC, WAV (rename and retag), ID3-prefixed FLAC
  under 64 KiB, ID3-prefixed FLAC straddling/over 64 KiB, and over-limit files (plain
  FLAC, ID3-prefixed FLAC, and non-FLAC).
"""

import json
import os
from pathlib import Path
from struct import pack
import subprocess
import sys
from tempfile import TemporaryDirectory

CAP = 32 * 1024 * 1024
RATE = 8000
FRAMES = 8000
WHEN = 1_700_000_000_123_456_789


def run(*args):
    result = subprocess.run(args, capture_output=True, timeout=25)
    assert result.returncode == 0, (args, result.stdout, result.stderr)
    return result.stdout


def chunk(name, body):
    return name + pack("<I", len(body)) + body + b"\0" * (len(body) % 2)


def wave_audio():
    return b"".join(pack("<hh", sample, 0)
                    for sample in (2000 if index % 6 < 3 else -2000 for index in range(FRAMES)))


def write_wave(path, *, comment=b"Original"):
    info = chunk(b"LIST", b"INFO" + chunk(b"INAM", b"Fixture\0")
                 + chunk(b"IART", b"Artist\0") + chunk(b"IPRD", b"Fixture Edition\0")
                 + chunk(b"ICRD", b"2020\0") + chunk(b"ITRK", b"1\0") + chunk(b"ICMT", comment + b"\0"))
    payload = chunk(b"fmt ", pack("<HHIIHH", 1, 2, RATE, RATE * 4, 4, 16)) + chunk(b"JUNK", b"padding")
    path.write_bytes(chunk(b"RIFF", b"WAVE" + payload + info + chunk(b"data", wave_audio())))
    os.utime(path, ns=(WHEN, WHEN))


def make_flac_bytes(scratch, name, *, frequency=440, title="Fixture"):
    out = scratch / name
    run("ffmpeg", "-nostdin", "-v", "error", "-y",
        "-f", "lavfi", "-i", f"sine=frequency={frequency}:sample_rate=44100:duration=1",
        "-ac", "2", "-c:a", "flac",
        "-metadata", f"TITLE={title}",
        "-metadata", "ARTIST=Artist",
        "-metadata", "ALBUM=Fixture Edition",
        "-metadata", "DATE=2020",
        "-metadata", "TRACKNUMBER=1",
        str(out))
    data = out.read_bytes()
    assert data[:4] == b"fLaC"
    return data


def write_bytes(path, data):
    path.write_bytes(data)
    os.utime(path, ns=(WHEN, WHEN))


def write_id3_flac(path, flac_bytes, *, padding=None, total_size=None):
    if total_size is not None:
        padding = total_size - 10 - len(flac_bytes)
    assert padding is not None and padding >= 0
    syncsafe = bytes((padding >> shift) & 0x7F for shift in (21, 14, 7, 0))
    with path.open("wb") as handle:
        handle.write(b"ID3\x04\x00\x00" + syncsafe)
        handle.seek(10 + padding)
        handle.write(flac_bytes)
    os.utime(path, ns=(WHEN, WHEN))


def write_padded_plain_flac(path, flac_bytes, *, total_size):
    """Insert FLAC PADDING metadata blocks so the file stays a valid plain FLAC above total_size."""
    assert flac_bytes[:4] == b"fLaC"
    pos = 4
    blocks = []
    while True:
        header = flac_bytes[pos:pos + 4]
        last = bool(header[0] & 0x80)
        kind = header[0] & 0x7F
        length = (header[1] << 16) | (header[2] << 8) | header[3]
        body = flac_bytes[pos + 4:pos + 4 + length]
        blocks.append((kind, body))
        pos += 4 + length
        if last:
            break
    audio_frames = flac_bytes[pos:]
    extra = total_size - len(flac_bytes)
    assert extra > 4

    max_block_body = 16_000_000
    pad_bodies = []
    remaining = extra
    while remaining > 0:
        assert remaining >= 4
        body_len = min(max_block_body, remaining - 4)
        if remaining - (4 + body_len) in (1, 2, 3):
            body_len -= 4
        pad_bodies.append(body_len)
        remaining -= 4 + body_len

    with path.open("wb") as handle:
        handle.write(b"fLaC")
        for kind, body in blocks:
            handle.write(bytes([kind, (len(body) >> 16) & 0xFF, (len(body) >> 8) & 0xFF, len(body) & 0xFF]))
            handle.write(body)
        for index, body_len in enumerate(pad_bodies):
            kind = 0x81 if index == len(pad_bodies) - 1 else 0x01
            handle.write(bytes([kind, (body_len >> 16) & 0xFF, (body_len >> 8) & 0xFF, body_len & 0xFF]))
            handle.seek(body_len, os.SEEK_CUR)
        handle.write(audio_frames)
    os.utime(path, ns=(WHEN, WHEN))
    assert path.stat().st_size == total_size


def main():
    caller = Path(sys.argv[1]).resolve()
    with TemporaryDirectory(prefix="local-binding-budget-", dir=caller.parent) as tmp:
        scratch = Path(tmp)
        area = scratch / "cases"
        flac_main = make_flac_bytes(scratch, "main.flac", frequency=440, title="Fixture")
        flac_decoy = make_flac_bytes(scratch, "decoy.flac", frequency=660, title="Decoy")

        def setup(name):
            root = area / name / "root"
            staged = area / name / "staged"
            root.mkdir(parents=True)
            staged.mkdir(parents=True)
            return root, staged

        # 1. WAV rename
        root, staged = setup("wav")
        write_wave(root / "old.wav")
        write_wave(staged / "new.wav")
        wav_size = (staged / "new.wav").stat().st_size

        # 2. WAV retag (whole-file digest differs, wavePcm runs)
        root, staged = setup("wav-retag")
        write_wave(root / "old.wav")
        write_wave(staged / "new.wav", comment=b"Retagged without changing mix")
        wav_retag_size = (staged / "new.wav").stat().st_size

        # 3. Plain FLAC under limit
        root, staged = setup("plain-flac")
        write_bytes(root / "old.flac", flac_main)
        write_bytes(staged / "new.flac", flac_main)
        plain_flac_size = len(flac_main)

        # 4. ID3-prefixed FLAC with ID3 prefix under 64 KiB
        root, staged = setup("id3-under-64k")
        write_bytes(root / "old.flac", flac_main)
        write_id3_flac(staged / "new.flac", flac_main, padding=1024)
        id3_under_size = (staged / "new.flac").stat().st_size

        # 5. ID3-prefixed FLAC with ID3 prefix straddling the 64 KiB chunk boundary
        root, staged = setup("id3-straddle-64k")
        write_bytes(root / "old.flac", flac_main)
        write_id3_flac(staged / "new.flac", flac_main, padding=65520 - 10)
        id3_straddle_size = (staged / "new.flac").stat().st_size

        # 6. ID3-prefixed FLAC with ID3 prefix over 64 KiB
        root, staged = setup("id3-over-64k")
        write_bytes(root / "old.flac", flac_main)
        write_id3_flac(staged / "new.flac", flac_main, padding=70 * 1024)
        id3_over_size = (staged / "new.flac").stat().st_size

        # 7. Plain FLAC over the 32 MiB binding limit
        root, staged = setup("over-limit-plain-flac")
        write_bytes(root / "old.flac", flac_main)
        write_padded_plain_flac(staged / "new.flac", flac_main, total_size=CAP + 4096)

        # 8. ID3-prefixed FLAC over the 32 MiB binding limit
        root, staged = setup("over-limit-id3-flac")
        write_bytes(root / "old.flac", flac_main)
        write_id3_flac(staged / "new.flac", flac_main, total_size=CAP + 4096)

        # 9. Non-FLAC file over the 32 MiB binding limit
        root, staged = setup("over-limit-non-flac")
        write_wave(root / "old.wav")
        non_flac = staged / "new.wav"
        with non_flac.open("wb") as handle:
            handle.truncate(CAP + 4096)
        os.utime(non_flac, ns=(WHEN, WHEN))

        # 10. Two-candidate shared move budget witness:
        #     cap - 112 ID3-prefixed FLAC + cap + 4096 ID3-prefixed FLAC share one 32 MiB budget.
        root, staged = setup("shared-id3-budget")
        write_bytes(root / "old.flac", flac_main)
        write_id3_flac(staged / "a-first.flac", flac_decoy, total_size=CAP - 112)
        write_id3_flac(staged / "b-second.flac", flac_main, total_size=CAP + 4096)

        # 11. Two-candidate shared move refusal witness:
        #     65,510-byte ID3-prefixed FLAC + cap + 4096 non-FLAC share one 32 MiB budget.
        root, staged = setup("shared-id3-non-flac-read-limit")
        write_bytes(root / "old.flac", flac_main)
        shared_first_size = 64 * 1024 - 26
        write_id3_flac(staged / "a-first.flac", flac_decoy, total_size=shared_first_size)
        shared_non_flac = staged / "b-second.wav"
        with shared_non_flac.open("wb") as handle:
            handle.truncate(CAP + 4096)
        os.utime(shared_non_flac, ns=(WHEN, WHEN))

        cases = [
            "wav", "wav-retag", "plain-flac",
            "id3-under-64k", "id3-straddle-64k", "id3-over-64k",
            "over-limit-plain-flac", "over-limit-id3-flac", "over-limit-non-flac",
            "shared-id3-budget", "shared-id3-non-flac-read-limit",
        ]
        generation = run(caller, "mint").decode().strip()
        results = json.loads(run(caller, scratch / "profile", generation, "binding-budget", area, *cases))
        summary = {
            name: {
                "status": results[name]["status"],
                "basis": results[name].get("basis"),
                "bytes": results[name]["bytes"],
            }
            for name in cases
        }
        print("Local binding byte accounting", json.dumps(summary, sort_keys=True), flush=True)

        # Shared budget invariant: (cap - 112) + 52 = cap - 60 <= cap - 8 without ReadLimit.
        shared = results["shared-id3-budget"]
        assert shared["status"] == "qualified", shared
        assert shared["basis"] == "flac-streaminfo-md5/1", shared
        assert shared["bytes"] <= CAP - 8, shared

        # Shared budget refusal: reads the 65,510-byte ID3 FLAC and the 10-byte non-FLAC probe,
        # then refuses with ReadLimit before streaming the oversized body.
        shared_limit = results["shared-id3-non-flac-read-limit"]
        assert shared_limit["status"] == "read-limit", shared_limit
        assert shared_limit["bytes"] == shared_first_size + 10, shared_limit

        # Over-limit ID3-prefixed FLAC reads the 10-byte ID3 prefix plus 42-byte FLAC header (52 bytes).
        assert results["over-limit-id3-flac"]["status"] == "qualified", results["over-limit-id3-flac"]
        assert results["over-limit-id3-flac"]["basis"] == "flac-streaminfo-md5/1", results["over-limit-id3-flac"]
        assert results["over-limit-id3-flac"]["bytes"] <= 52, results["over-limit-id3-flac"]

        # Over-limit plain FLAC reuses the 10-byte prefix and reads 32 more bytes (42 bytes total).
        assert results["over-limit-plain-flac"]["status"] == "qualified", results["over-limit-plain-flac"]
        assert results["over-limit-plain-flac"]["basis"] == "flac-streaminfo-md5/1", results["over-limit-plain-flac"]
        assert results["over-limit-plain-flac"]["bytes"] == 42 <= 52, results["over-limit-plain-flac"]

        # Over-limit non-FLAC probes 10 bytes, then refuses with ReadLimit before streaming the body.
        assert results["over-limit-non-flac"]["status"] == "read-limit", results["over-limit-non-flac"]
        assert results["over-limit-non-flac"]["bytes"] == 10, results["over-limit-non-flac"]

        # Files within the binding limit capture FLAC STREAMINFO during the whole-file sha256 pass.
        assert results["wav"]["status"] == "qualified", results["wav"]
        assert results["wav"]["bytes"] == wav_size < wav_size + 52, results["wav"]

        # WAV retag reads the whole file, 64 bytes of RIFF/chunk headers (StereoWave::payload), and PCM data.
        wav_pcm_bytes = len(wave_audio())
        wav_retag_exact = wav_retag_size + 64 + wav_pcm_bytes
        wav_retag_upper = wav_retag_exact + 52
        assert results["wav-retag"]["status"] == "qualified", results["wav-retag"]
        assert results["wav-retag"]["basis"] == "wave-stereo-pcm16le-sha256/1", results["wav-retag"]
        assert results["wav-retag"]["bytes"] == wav_retag_exact < wav_retag_upper, results["wav-retag"]

        assert results["plain-flac"]["status"] == "qualified", results["plain-flac"]
        assert results["plain-flac"]["bytes"] == plain_flac_size < plain_flac_size + 52, results["plain-flac"]

        assert results["id3-under-64k"]["status"] == "qualified", results["id3-under-64k"]
        assert results["id3-under-64k"]["basis"] == "flac-streaminfo-md5/1", results["id3-under-64k"]
        assert results["id3-under-64k"]["bytes"] == id3_under_size < id3_under_size + 52, results["id3-under-64k"]

        assert results["id3-straddle-64k"]["status"] == "qualified", results["id3-straddle-64k"]
        assert results["id3-straddle-64k"]["basis"] == "flac-streaminfo-md5/1", results["id3-straddle-64k"]
        assert results["id3-straddle-64k"]["bytes"] == id3_straddle_size < id3_straddle_size + 52, results["id3-straddle-64k"]

        assert results["id3-over-64k"]["status"] == "qualified", results["id3-over-64k"]
        assert results["id3-over-64k"]["basis"] == "flac-streaminfo-md5/1", results["id3-over-64k"]
        assert results["id3-over-64k"]["bytes"] == id3_over_size < id3_over_size + 52, results["id3-over-64k"]


if __name__ == "__main__":
    main()
