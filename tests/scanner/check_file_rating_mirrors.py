"""Qualify the isolated Core read and supervised staging on generated audio."""

import argparse
import base64
import hashlib
import json
from pathlib import Path
import random
import struct
import subprocess
import tempfile
import zlib


FORMATS = {"flac": "flac", "mp3": "libmp3lame", "opus": "libopus", "ogg": "libvorbis"}
OGG_FORMATS = ("opus", "ogg")
TAG_KEYS = {"RATING", "FMPS_RATING"}


def output(*args):
    return subprocess.run(args, check=True, stdout=subprocess.PIPE).stdout


def ffmpeg(*args):
    return output("ffmpeg", "-v", "error", "-nostdin", *args)


def png(color, size=(2, 1)):
    def chunk(kind, data):
        return struct.pack("!I", len(data)) + kind + data + struct.pack("!I", zlib.crc32(kind + data))

    width, height = size
    pixels = b"".join(b"\x00" + color[row * width * 3 : (row + 1) * width * 3] for row in range(height))
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack("!2I5B", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(pixels, level=0)) + chunk(b"IEND", b""))


def media(path, rating=None, fmps=None, cover=None, duration=0.2, frequency=431):
    fmt = path.suffix[1:]
    source = f"aevalsrc=0.6*sin(2*PI*{frequency}*t)|0.2*cos(2*PI*713*t):s=48000:d={duration}:c=stereo"
    args = ["-f", "lavfi", "-i", source, "-map", "0:a:0", "-threads", "1",
            "-c:a", FORMATS.get(fmt, "pcm_s16le")]
    if cover and fmt in OGG_FORMATS:
        image = cover.read_bytes()
        picture = struct.pack("!II", 3, 9) + b"image/png" + struct.pack("!5I", 0, 0, 0, 24, 0)
        picture += struct.pack("!I", len(image)) + image
        args += ["-metadata", "METADATA_BLOCK_PICTURE=" + base64.b64encode(picture).decode()]
    elif cover:
        args[4:4] = ["-i", cover]
        args += ["-map", "1:v:0", "-c:v", "copy", "-disposition:v", "attached_pic"]
    args += ["-metadata", "title=Unrelated title", "-metadata", "composer=Unrelated composer",
             "-metadata", "comment=Private sentinel"]
    if rating is not None:
        args += ["-metadata", f"RATING={rating}"]
    if fmps is not None:
        args += ["-metadata", f"FMPS_RATING={fmps}"]
    ffmpeg(*args, path)


def flac_comments(path, entries):
    """Append literal fixture values, including blanks dropped by tag APIs."""
    data = path.read_bytes()
    assert data.startswith(b"fLaC")
    i = 4
    while i < len(data):
        end = i + 4 + int.from_bytes(data[i + 1:i + 4], "big")
        if data[i] & 127 == 4:
            start = i + 4
            count_at = start + 4 + struct.unpack_from("<I", data, start)[0]
            count, = struct.unpack_from("<I", data, count_at)
            payload = data[start:count_at] + struct.pack("<I", count + len(entries)) + data[count_at + 4:end]
            payload += b"".join(struct.pack("<I", len(entry)) + entry for entry in entries)
            path.write_bytes(data[:i + 1] + len(payload).to_bytes(3, "big") + payload + data[end:])
            return
        i = end
    raise AssertionError("No native FLAC comments")


def syncsafe(size):
    return bytes((size >> shift) & 127 for shift in (21, 14, 7, 0))


def unsyncsafe(data):
    return sum(value << shift for value, shift in zip(data, (21, 14, 7, 0), strict=True))


def mp3_unusual(path):
    """Insert private and player-specific frames into the FFmpeg ID3v2.4 fixture."""
    data = path.read_bytes()
    assert data[:6] == b"ID3\x04\x00\x00"
    end = 10 + unsyncsafe(data[6:10])
    frame = 10
    while frame < end and data[frame] != 0:
        frame += 10 + unsyncsafe(data[frame + 4:frame + 8])
    fixtures = {
        b"PRIV": b"example.invalid\x00opaque\x00payload\xff",
        b"POPM": b"legacy@example.invalid\x00\xb1\0\0\0\x07",
        b"TXXX": b"\x03private-values\x00alpha\x00beta\x00alpha",
    }
    inserted = [key + syncsafe(len(value)) + b"\0\0" + value for key, value in fixtures.items()]
    tags = data[10:frame] + b"".join(inserted) + data[frame:end]
    path.write_bytes(data[:6] + syncsafe(len(tags)) + tags + data[end:])
    return b"".join(inserted)


def chapter_offsets(root, caller):
    def packet(path):
        data = json.loads(output("ffprobe", "-v", "error", "-select_streams", "a:0",
                                 "-show_entries", "packet=pos", "-of", "json", path))
        return int(data["packets"][3]["pos"])

    def call(mode, source, dest):
        return json.loads(output(caller, mode, source, "87", dest))["status"]

    for padding in (0, 256):
        source = root / f"chapters-{padding}.mp3"
        media(source)
        raw = source.read_bytes()
        tag_end = 10 + unsyncsafe(raw[6:10])
        frames_end = 10
        while frames_end < tag_end and raw[frames_end]:
            frames_end += 10 + unsyncsafe(raw[frames_end + 4:frames_end + 8])
        frames = raw[10:frames_end]
        element = b"chapter-one\0"
        payload = element + struct.pack(">IIII", 78, 150, 0, 0xffffffff)
        chapter_size = 10 + len(payload)
        size = len(frames) + chapter_size + padding
        position = packet(source) + size + 10 - tag_end
        payload = element + struct.pack(">IIII", 78, 150, position, 0xffffffff)
        chapter = b"CHAP" + syncsafe(len(payload)) + b"\0\0" + payload
        source.write_bytes(raw[:6] + syncsafe(size) + frames + chapter + bytes(padding) + raw[tag_end:])
        assert packet(source) == position
        stage = root / f"chapters-{padding}-stage.mp3"
        status = call("prepare", source, stage)
        if not padding:
            assert status == "unsupported" and not stage.exists(), "Unpadded rating edit moved chapter audio"
            continue
        assert status == "staged" and chapter in stage.read_bytes() and packet(stage) == position
        # A separately prepared result can contain the right rating and an unmodified
        # CHAP frame, yet place its fourth MPEG packet at a different byte offset.
        raw = stage.read_bytes()
        tag_end = 10 + unsyncsafe(raw[6:10])
        shifted = root / "shifted-chapter.mp3"
        shifted.write_bytes(raw[:6] + syncsafe(tag_end - 10 + 32) + raw[10:tag_end] + bytes(32) + raw[tag_end:])
        assert chapter in shifted.read_bytes() and packet(shifted) == position + 32
        assert call("verify", source, shifted) == "preservation-mismatch"


def frames_without_offsets(root, caller):
    """Rate MP3 files without padding whose extra frame holds no file position."""
    fixtures = {
        b"UFID": b"http://identifier.invalid\0" + b"7" * 36,
        b"RVA2": b"track\0\x01\xfe\x00\x10\x40\x00",
        b"MCDI": bytes(range(40)),
        b"PCNT": b"\0\0\0\x07",
        b"IPLS": b"\0producer\0Juniper Vale\0",
        b"MVNM": b"\0Second movement",
    }
    source, dest = root / "frame.mp3", root / "frame-stage.mp3"
    media(source, "85")
    raw = source.read_bytes()
    end, frames_end = 10 + unsyncsafe(raw[6:10]), 10
    while frames_end < end and raw[frames_end]:
        frames_end += 10 + unsyncsafe(raw[frames_end + 4:frames_end + 8])
    for name, payload in fixtures.items():
        frame = name + syncsafe(len(payload)) + b"\0\0" + payload
        tags = raw[10:frames_end] + frame
        source.write_bytes(raw[:6] + syncsafe(len(tags)) + tags + raw[end:])
        result = json.loads(output(caller, "prepare", source, "100", dest))
        assert result["status"] == "staged", (name, result)
        assert frame in dest.read_bytes() and dest.read_bytes().endswith(raw[end:])
        dest.unlink()


def id3_prefixed_flac(root, caller):
    def invoke(mode, path, *args):
        return json.loads(output(caller, mode, path, *args))

    base = root / "id3-base.flac"
    media(base, "85", "0.85")
    raw_flac = base.read_bytes()
    assert raw_flac.startswith(b"fLaC")

    title_payload = b"\x03Wrapped title"
    frame = b"TIT2" + struct.pack("!I", len(title_payload)) + b"\x00\x00" + title_payload
    v23_body = frame + bytes(16)
    v23_path = root / "id3v23-wrapped.flac"
    v23_path.write_bytes(b"ID3\x03\x00\x00" + syncsafe(len(v23_body)) + v23_body + raw_flac)
    obs_v23 = invoke("observe", v23_path)
    assert (obs_v23["status"], obs_v23["exact"], obs_v23["fields"]) == (
        "exact", 85, rating_fields("85", "0.85")), obs_v23
    for edit in ("87", "clear"):
        stage = root / f"id3v23-stage-{edit}.flac"
        res = invoke("prepare", v23_path, edit, stage)
        assert res["status"] == "unsupported" and not stage.exists(), (edit, res)

    v22_body = b"TT2" + (len(title_payload)).to_bytes(3, "big") + title_payload + bytes(8)
    v22_path = root / "id3v22-wrapped.flac"
    v22_path.write_bytes(b"ID3\x02\x00\x00" + syncsafe(len(v22_body)) + v22_body + raw_flac)
    obs_v22 = invoke("observe", v22_path)
    assert (obs_v22["status"], obs_v22["exact"], obs_v22["fields"]) == (
        "exact", 85, rating_fields("85", "0.85")), obs_v22
    stage_v22 = root / "id3v22-stage.flac"
    res_v22 = invoke("prepare", v22_path, "87", stage_v22)
    assert res_v22["status"] == "unsupported" and not stage_v22.exists(), res_v22

    v24_frame = b"TIT2" + syncsafe(len(title_payload)) + b"\x00\x00" + title_payload
    v24_footer = b"3DI\x04\x00\x10" + syncsafe(len(v24_frame))
    v24_path = root / "id3v24-footer-wrapped.flac"
    v24_path.write_bytes(b"ID3\x04\x00\x10" + syncsafe(len(v24_frame)) + v24_frame + v24_footer + raw_flac)
    obs_v24 = invoke("observe", v24_path)
    assert (obs_v24["status"], obs_v24["exact"], obs_v24["fields"]) == (
        "exact", 85, rating_fields("85", "0.85")), obs_v24
    stage_v24 = root / "id3v24-stage.flac"
    res_v24 = invoke("prepare", v24_path, "87", stage_v24)
    assert res_v24["status"] == "unsupported" and not stage_v24.exists(), res_v24

    for label, prefix in [
        ("bad-syncsafe", b"ID3\x03\x00\x00\x00\x00\x80\x00" + bytes(16)),
        ("bad-version-ff", b"ID3\xff\x00\x00\x00\x00\x00\x00"),
        ("bad-version-5", b"ID3\x05\x00\x00" + syncsafe(len(v23_body)) + v23_body),
        ("bad-v22-reserved-flag", b"ID3\x02\x00\x20" + syncsafe(len(v22_body)) + v22_body),
        ("bad-v23-reserved-0x10-footer", b"ID3\x03\x00\x10" + syncsafe(len(v23_body)) + v23_body
         + b"3DI\x03\x00\x10" + syncsafe(len(v23_body))),
        ("bad-v24-reserved-flag", b"ID3\x04\x00\x08" + syncsafe(len(v24_frame)) + v24_frame),
        ("bad-v24-footer-magic", b"ID3\x04\x00\x10" + syncsafe(len(v24_frame)) + v24_frame
         + b"XYZ\x04\x00\x10" + syncsafe(len(v24_frame))),
        ("bad-v24-footer-major", b"ID3\x04\x00\x10" + syncsafe(len(v24_frame)) + v24_frame
         + b"3DI\x03\x00\x10" + syncsafe(len(v24_frame))),
        ("bad-v24-footer-minor", b"ID3\x04\x00\x10" + syncsafe(len(v24_frame)) + v24_frame
         + b"3DI\x04\x01\x10" + syncsafe(len(v24_frame))),
        ("bad-v24-footer-flags", b"ID3\x04\x00\x10" + syncsafe(len(v24_frame)) + v24_frame
         + b"3DI\x04\x00\x00" + syncsafe(len(v24_frame))),
        ("bad-v24-footer-size", b"ID3\x04\x00\x10" + syncsafe(len(v24_frame)) + v24_frame
         + b"3DI\x04\x00\x10" + syncsafe(len(v24_frame) + 1)),
    ]:
        bad = root / f"id3-{label}.flac"
        bad.write_bytes(prefix + raw_flac)
        obs = invoke("observe", bad)
        assert obs["status"] == "unsupported" and obs["exact"] is None, (label, obs)
        stage = root / f"id3-{label}-stage.flac"
        res = invoke("prepare", bad, "87", stage)
        assert res["status"] == "unsupported" and not stage.exists(), (label, res)

    bad_v23_no_footer = root / "id3-bad-v23-reserved-0x10-no-footer.flac"
    bad_v23_no_footer.write_bytes(b"ID3\x03\x00\x10" + syncsafe(len(v23_body)) + v23_body + raw_flac)
    probed_v23 = invoke("probe", bad_v23_no_footer)
    assert probed_v23["status"] in ("refused", "unsupported") and probed_v23.get("exact") is None, probed_v23

    sparse_unframed = root / "sparse-64m-no-flac-magic.flac"
    try:
        with sparse_unframed.open("wb") as handle:
            handle.truncate(64 << 20)
        probed = invoke("probe", sparse_unframed)
        assert probed["status"] == "refused", probed
        assert probed["scan"]["read"] < 256 * 1024, probed
        assert probed["scan"]["readCalls"] < 64, probed
    finally:
        if sparse_unframed.exists():
            sparse_unframed.unlink()

    oversized_body = (16 << 20) + 16
    oversized = root / "id3-oversized.flac"
    try:
        oversized.write_bytes(b"ID3\x03\x00\x00" + syncsafe(oversized_body) + bytes(oversized_body) + raw_flac)
        obs = invoke("observe", oversized)
        assert obs["status"] == "unsupported", obs
        stage = root / "id3-oversized-stage.flac"
        res = invoke("prepare", oversized, "87", stage)
        assert res["status"] == "unsupported" and not stage.exists(), res
    finally:
        if oversized.exists():
            oversized.unlink()

    no_magic = root / "id3-no-flac-magic.flac"
    no_magic.write_bytes(b"ID3\x03\x00\x00" + syncsafe(4) + b"1234NOPE" + raw_flac)
    obs = invoke("observe", no_magic)
    assert obs["status"] == "unsupported", obs
    stage = root / "id3-no-flac-magic-stage.flac"
    res = invoke("prepare", no_magic, "87", stage)
    assert res["status"] == "unsupported" and not stage.exists(), res


def ogg_crc(page):
    crc = 0
    for octet in page:
        crc ^= octet << 24
        for _ in range(8):
            crc = (crc << 1 ^ (0x04c11db7 if crc & 0x80000000 else 0)) & 0xffffffff
    return crc


def ogg_pages(data):
    """Split a stream into (granule, number, lacing, start of page, end of page)."""
    pages, at = [], 0
    while at < len(data):
        assert data[at:at + 5] == b"OggS\0"
        granule, _, number, crc, count = struct.unpack_from("<qIIIB", data, at + 6)
        lacing = data[at + 27:at + 27 + count]
        end = at + 27 + count + sum(lacing)
        assert ogg_crc(data[at:at + 22] + bytes(4) + data[at + 26:end]) == crc
        pages.append((granule, number, lacing, at, end))
        at = end
    return pages


def vorbis_header_pages(root, caller):
    """Rate Vorbis files whose comment and setup headers are laid out in different ways."""
    def prepare(source, edit, dest):
        return json.loads(output(caller, "prepare", source, edit, dest))["status"]

    def headers(data):
        """Return the comment and setup packets and the offset of the first audio page."""
        packets, packet = [], b""
        for _, _, lacing, start, end in ogg_pages(data):
            at = start + 27 + len(lacing)
            for size in lacing:
                packet += data[at:at + size]
                at += size
                if size < 255:
                    packets.append(packet)
                    packet = b""
            if len(packets) >= 3:
                assert len(packets) == 3 and not packet
                return packets[1], packets[2], end
        raise AssertionError("No Vorbis headers")

    def relayed(data, counts, granule):
        """Lay the comment and setup packets out over pages with the given segment counts."""
        comment, setup, audio = headers(data)
        first = ogg_pages(data)[0][4]
        lacing = b"".join(b"\xff" * (len(p) // 255) + bytes([len(p) % 255]) for p in (comment, setup))
        assert sum(counts) < len(lacing) <= sum(counts) + 255
        body, result, continued = comment + setup, data[:first], 0
        for number, count in enumerate([*counts, len(lacing)], 1):
            laced, lacing = lacing[:count], lacing[count:]
            size = sum(laced)
            page = (b"OggS\0" + bytes([continued]) + struct.pack("<q", 0 if min(laced) < 255 else granule)
                    + data[14:18] + struct.pack("<II", number, 0) + bytes([len(laced)]) + laced + body[:size])
            result += page[:22] + struct.pack("<I", ogg_crc(page)) + page[26:]
            body, continued = body[size:], int(laced[-1] == 255)
        offset = len(counts) + 1
        for page_granule, number, laced, start, end in ogg_pages(data):
            if start < audio:
                shift = offset - number
                continue
            page = data[start:start + 18] + struct.pack("<II", number + shift, 0) + data[start + 26:end]
            result += page[:22] + struct.pack("<I", ogg_crc(page)) + page[26:]
        return result

    plain = root / "vorbis-plain.ogg"
    media(plain, "85", "0.85")
    data = plain.read_bytes()
    comment, setup, audio = headers(data)
    pcm = ffmpeg("-i", plain, "-map", "0:a:0", "-f", "hash", "-hash", "sha256", "-")
    assert comment[-1] == 1
    for name, counts, granule in [("one-page", [], -1), ("split-comment", [1], -1), ("zero-granule", [1], 0),
                                  ("many-pages", [1, 1, 2, 1], -1)]:
        source = root / f"vorbis-{name}.ogg"
        source.write_bytes(relayed(data, counts, granule))
        for edit, rating in [("87", b"RATING=87"), ("clear", None)]:
            stage = root / f"vorbis-{name}-{edit}.ogg"
            assert prepare(source, edit, stage) == "staged", (name, edit)
            edited = stage.read_bytes()
            new_comment, new_setup, new_audio = headers(edited)
            assert new_setup == setup and new_comment[-1] == 1
            assert (rating is None or rating in new_comment) and b"RATING=85" not in new_comment
            assert edited[new_audio:] == source.read_bytes()[headers(source.read_bytes())[2]:]
            assert [page[1] for page in ogg_pages(edited)] == list(range(len(ogg_pages(source.read_bytes()))))
            assert ffmpeg("-i", stage, "-map", "0:a:0", "-f", "hash", "-hash", "sha256", "-") == pcm


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def tags(path):
    data = json.loads(output("ffprobe", "-v", "error", "-show_format", "-show_streams", "-of", "json", path))
    result = {key.upper(): value for key, value in data["format"].get("tags", {}).items()}
    for stream in data["streams"]:
        if stream["codec_type"] == "audio":
            result.update({key.upper(): value for key, value in stream.get("tags", {}).items()})
    return result


def sentinels(path):
    # Decode every sample of both channels in their original layout and rate.
    audio = json.loads(output("ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
                              "stream=channels,channel_layout,sample_rate", "-of", "json", path))
    assert audio["streams"][0]["channels"] == 2
    pcm = ffmpeg("-i", path, "-map", "0:a:0", "-c:a", "pcm_s32le", "-f", "hash", "-hash", "sha256", "-")
    artwork = ffmpeg("-i", path, "-map", "0:v:0", "-c:v", "copy", "-frames:v", "1", "-f", "image2pipe", "-")
    assert artwork.startswith(b"\x89PNG\r\n\x1a\n") and pcm.startswith(b"SHA256=")
    other = {key: value for key, value in tags(path).items() if key not in TAG_KEYS}
    assert other["TITLE"] == "Unrelated title"
    return audio, pcm, artwork, other


def rating_fields(rating=None, fmps=None):
    return {"rating": None if rating is None else [rating], "fmps": None if fmps is None else [fmps]}


def check(root, caller, core):
    media_root, stage_root = root / "media", root / "stage"
    media_root.mkdir()
    stage_root.mkdir()
    cover = root / "cover.png"
    cover.write_bytes(png(bytes((10, 20, 30, 60, 40, 11))))
    big_cover = root / "big.png"
    big_cover.write_bytes(png(random.Random(60).randbytes(144 * 180 * 3), (144, 180)))

    def invoke(mode, path, *args):
        return json.loads(output(caller, mode, path, *args))

    def prepare(src, value, dest, status, expected=None):
        result = invoke("prepare", src, str(value), dest)
        assert result["status"] == status, (src.name, value, result, status)
        if expected is not None:
            assert result["fields"] == expected == result["intended"], (src.name, value, result, expected)
        return result

    chapter_offsets(stage_root, caller)
    vorbis_header_pages(stage_root, caller)
    frames_without_offsets(stage_root, caller)
    id3_prefixed_flac(stage_root, caller)

    # The caller sees exact values on restart without writing a tag or an annotation.
    expected_core = {}
    for fmt in FORMATS:
        source = media_root / f"base.{fmt}"
        media(source, "85", "0.85", big_cover if fmt in OGG_FORMATS else cover)
        if fmt == "mp3":
            id3 = mp3_unusual(source)
        expected_core[source.name] = dict(exact=85, **rating_fields("85", "0.85"))
        observed = invoke("observe", source)
        assert (observed["exact"], observed["legacy"]) == (85, 90), observed
        assert observed["fields"] == rating_fields("85", "0.85")
        historical = invoke("legacy-archive", source)
        assert historical == dict(status="unsupported", exact=None, legacy=90, stream=None, fields=observed["fields"]), historical
        old_native = invoke("bool-only-archive", source)
        assert old_native["fields"] == observed["fields"]
        assert (old_native["status"], old_native["exact"], old_native["stream"]) == (
            ("stream-scoped", None, None) if fmt == "opus" else ("exact", 85, None)), old_native

    for name, score, raw, fmps in [("zero", 0, "0", "0.00"), ("low", 1, None, "0.010"),
                                   ("odd", 87, "87", None), ("high", 99, "99", None),
                                   ("full", 100, "100", "1.00"), ("missing", None, None, None)]:
        source = media_root / f"{name}.flac"
        media(source, raw, fmps)
        expected_core[source.name] = dict(exact=score, **rating_fields(raw, fmps))

    for name, comments, state, rating, fmps, exact in [
        ("conflict", [b"rating=85", b"RATING=", b"Rating=87", b"RATING=87", b"FMPS_RATING=0.85"],
         "ambiguous", ["85", "", "87", "87"], ["0.85"], None),
        ("repeat", [b"RATING=085", b"RATING=85"], "exact", ["085", "85"], None, 85),
        ("malformed", [b"RATING=", b"RATING=unknown", b"FMPS_RATING=0.85"],
         "invalid", ["", "unknown"], ["0.85"], None),
        ("unrealizable", [b"FMPS_RATING=0.875"], "unsupported", None, ["0.875"], None),
        ("out-of-range", [b"RATING=101", b"FMPS_RATING=NaN"], "invalid", ["101"], ["NaN"], None),
    ]:
        source = media_root / f"{name}.flac"
        media(source)
        flac_comments(source, comments)
        observed = invoke("observe", source)
        assert (observed["status"], observed["fields"]) == (state, {"rating": rating, "fmps": fmps}), observed
        expected_core[source.name] = dict(exact=exact, rating=rating, fmps=fmps)

    spelling = media_root / "spelling.flac"
    media(spelling, "087", "0.8700")
    expected_core[spelling.name] = dict(exact=87, **rating_fields("087", "0.8700"))
    unused_spelling = stage_root / "spelling.flac"
    prepare(spelling, 87, unused_spelling, "already-matching", rating_fields("087", "0.8700"))
    assert not unused_spelling.exists()

    for name, first_rating, next_rating, duration in [
        ("conflicting-stream", "40", "90", 0.2),
        ("missing-first", None, "90", 0.2),
        ("equal-stream", "40", "40", 0.2),
        ("late-next-stream", "40", "90", 120),
    ]:
        first, second = stage_root / "first.opus", stage_root / "second.opus"
        media(first, first_rating, duration=duration)
        media(second, next_rating, frequency=912)
        only = invoke("observe", first)
        assert only["status"] == ("exact" if first_rating else "missing") and only["stream"] is not None, only
        chained = media_root / f"{name}.opus"
        chained.write_bytes(first.read_bytes() + second.read_bytes())
        first.unlink()
        second.unlink()
        scoped = invoke("observe", chained)
        assert (scoped["status"], scoped["exact"], scoped["stream"], scoped["fields"]) == (
            "stream-scoped", None, only["stream"], rating_fields(first_rating)), scoped
        expected_core[chained.name] = dict(exact=None, **rating_fields(first_rating))
        prepare(chained, 87, stage_root / "unusable.opus", "unsupported")

    originals = {path: sha(path) for path in media_root.iterdir()}
    if core is not None:
        rows = json.loads(output(core, "--file-rating-scan", media_root).splitlines()[-1])
        assert rows == expected_core, (rows, expected_core)

    for fmt in FORMATS:
        source = media_root / f"base.{fmt}"
        sent = sentinels(source)
        edited = stage_root / f"edited.{fmt}"
        witness = prepare(source, 87, edited, "staged", rating_fields("87", "0.87"))
        assert not witness["scan"]["written"] and not witness["capture"]["written"]
        assert witness["prepare"]["written"] == edited.stat().st_size
        assert tags(edited)["RATING"] == "87" and tags(edited)["FMPS_RATING"] == "0.87"
        assert sha(source) != sha(edited) and sentinels(edited) == sent
        if fmt == "mp3":
            assert id3 in edited.read_bytes(), "Ordered private, POPM and multi-value TXXX frames changed"

        unused = stage_root / f"unused.{fmt}"
        no_op = prepare(edited, 87, unused, "already-matching", rating_fields("87", "0.87"))
        assert not unused.exists() and not no_op["prepare"]["written"]
        assert prepare(source, 87, edited, "stage-unavailable")["status"] == "stage-unavailable"
        assert prepare(source, 110, unused, "invalid-edit")["status"] == "invalid-edit"
        assert invoke("stale", source, "87", unused)["status"] == "stale-source"

        zero = stage_root / f"zero.{fmt}"
        prepare(edited, 0, zero, "staged", rating_fields("0", "0.00"))
        assert tags(zero)["RATING"] == "0" and tags(zero)["FMPS_RATING"] == "0.00" and sentinels(zero) == sent
        cleared = stage_root / f"clear.{fmt}"
        prepare(zero, "clear", cleared, "staged", rating_fields())
        assert TAG_KEYS.isdisjoint(tags(cleared)) and sentinels(cleared) == sent
        before = sha(cleared)
        prepare(cleared, "clear", unused, "already-matching", rating_fields())
        assert not unused.exists() and sha(cleared) == before
        filled = stage_root / f"filled.{fmt}"
        prepare(cleared, 100, filled, "staged", rating_fields("100"))
        assert tags(filled)["RATING"] == "100" and "FMPS_RATING" not in tags(filled)
        assert sentinels(filled) == sent

    for name in ("malformed", "conflict"):
        old = media_root / f"{name}.flac"
        prepare(old, "clear", stage_root / f"{name}-clear.flac", "staged", rating_fields())
        prepare(old, 87, stage_root / f"{name}-set.flac", "staged", rating_fields("87", "0.87"))

    source = media_root / "base.flac"
    correct = (stage_root / "edited.flac").read_bytes()
    assert correct.count(cover.read_bytes()) == 1
    for name, old, replacement, status in [
        ("title", b"Unrelated title", b"Unrelated other", "preservation-mismatch"),
        ("cover", cover.read_bytes(), png(bytes((30, 20, 10, 60, 40, 11))), "preservation-mismatch"),
        ("fmps", b"FMPS_RATING=0.87", b"FMPS_RATING=0.85", "rating-mismatch"),
    ]:
        candidate = stage_root / f"wrong-{name}.flac"
        assert len(old) == len(replacement) and correct.count(old) == 1, name
        candidate.write_bytes(correct.replace(old, replacement))
        assert invoke("verify", source, "87", candidate)["status"] == status, name

    wrong_audio = stage_root / "wrong-audio.flac"
    media(wrong_audio, "87", "0.87", cover, frequency=911)
    assert sentinels(wrong_audio)[1] != sentinels(source)[1]
    assert invoke("verify", source, "87", wrong_audio)["status"] == "preservation-mismatch"

    chained = stage_root / "chained.opus"
    stream = (media_root / "base.opus").read_bytes()
    different_serial = stage_root / "middle.opus"
    media(different_serial, "85")
    chained.write_bytes(stream + different_serial.read_bytes() + stream)
    chain_observation = invoke("observe", chained)
    assert (chain_observation["status"], chain_observation["exact"], chain_observation["fields"]) == (
        "stream-scoped", None, rating_fields("85", "0.85")), chain_observation
    prepare(chained, 87, stage_root / "unused.opus", "unsupported")
    wave = stage_root / "outside.wav"
    media(wave, "85", None)
    assert invoke("observe", wave)["status"] == "unsupported"
    prepare(wave, 87, stage_root / "unused.wav", "unsupported")
    symlink = stage_root / "symlink.flac"
    symlink.symlink_to(source)
    prepare(source, 87, symlink, "stage-unavailable")
    assert symlink.is_symlink() and originals == {path: sha(path) for path in media_root.iterdir()}
    large_artwork(stage_root, caller)
    print("Exact staging, audio and image preservation, and mismatched output checks passed")
    if core is not None:
        print("Isolated Core read, restart, and no-annotation checks passed")


def large_artwork(root, caller):
    """Read songs whose embedded pictures take more than the usual read limit."""
    picture = png(random.Random(7).randbytes(2000 * 1700 * 3), (2000, 1700))
    song = root / "large-artwork.flac"
    media(song, "85", "0.85")
    raw = song.read_bytes()
    first = 8 + int.from_bytes(raw[5:8], "big")
    blocks = b""
    for kind in (3, 4, 5):
        body = struct.pack("!II", kind, 9) + b"image/png" + struct.pack("!5I", 0, 2000, 1700, 24, 0)
        body += struct.pack("!I", len(picture)) + picture
        blocks += b"\x06" + len(body).to_bytes(3, "big") + body
    song.write_bytes(raw[:first] + blocks + raw[first:])
    assert song.stat().st_size > 28 << 20
    result = json.loads(output(caller, "observe", song))
    assert result["legacy"] == 90, result
    song.unlink()

    song = root / "large-artwork.mp3"
    media(song, "85")
    raw = song.read_bytes()
    size = unsyncsafe(raw[6:10])
    frames = b""
    for kind in (b"\x03", b"\x04", b"\x05"):
        body = b"\0image/png\0" + kind + b"\0" + picture
        frames += b"APIC" + syncsafe(len(body)) + b"\0\0" + body
    song.write_bytes(raw[:6] + syncsafe(size + len(frames)) + frames + raw[10:])
    result = json.loads(output(caller, "observe", song))
    assert result["legacy"] == 90, result
    song.unlink()


def measure(root, caller):
    for duration in (0.2, 360):
        source = root / f"measure-{duration}.flac"
        stage = root / f"stage-{duration}.flac"
        media(source, "85", "0.85", duration=duration)
        for label, edit, target in (("rewrite", "87", stage), ("matching", "85", root / "unused.flac")):
            result = json.loads(output(caller, "prepare", source, edit, target))
            print(json.dumps({"duration": duration, "bytes": source.stat().st_size, "case": label, **result}))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("caller", type=Path)
    parser.add_argument("core", type=Path, nargs="?")
    parser.add_argument("--measure", action="store_true")
    parser.add_argument("--scratch", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="file-rating-", dir=args.scratch) as directory:
        if args.measure:
            measure(Path(directory), args.caller.resolve())
        else:
            check(Path(directory), args.caller.resolve(), args.core.resolve() if args.core else None)


if __name__ == "__main__":
    main()
