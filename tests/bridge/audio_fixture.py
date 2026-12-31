"""Audio files with rating tags of a chosen value."""

from pathlib import Path
import struct


def rated_flac(path, rating):
    original = (Path(__file__).parent / "fixtures/01.flac").read_bytes()
    assert original[:4] == b"fLaC"
    offset = 4
    blocks = []
    while True:
        flags = original[offset]
        size = int.from_bytes(original[offset + 1:offset + 4], "big")
        body = original[offset + 4:offset + 4 + size]
        blocks.append((flags & 127, body))
        offset += 4 + size
        if flags & 128:
            break
    vendor = b"legacy preparation fixture"
    comment = f"RATING={rating}".encode()
    vorbis = struct.pack("<I", len(vendor)) + vendor + struct.pack("<II", 1, len(comment)) + comment
    blocks = [(kind, body) for kind, body in blocks if kind != 4] + [(4, vorbis)]
    path.write_bytes(b"fLaC" + b"".join(bytes([kind | (128 if i == len(blocks) - 1 else 0)])
        + len(body).to_bytes(3, "big") + body for i, (kind, body) in enumerate(blocks)) + original[offset:])
    path.chmod(0o400)
