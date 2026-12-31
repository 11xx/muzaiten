#!/usr/bin/env python3
"""Write a synthetic music library for scan measurements.

The same seed and file count give the same bytes, paths and modification
times. All names are invented. Every valid file holds decodable audio. The
manifest beside the music lists each file, whether a scanner should index it
and the tags it carries.

    library.py create DIR --files 100000 --seed 1
"""

from __future__ import annotations

import argparse
import base64
import functools
import hashlib
import json
import multiprocessing
import os
from pathlib import Path
import random
import shutil
import struct
import uuid
import zlib

FORMAT = 1
EPOCH = 1_600_000_000
AUDIO_SUFFIXES = {".flac", ".mp3", ".opus", ".wav"}
MIB = 1024 * 1024

# Each script pairs written syllables with a Latin reading, which supplies the
# sort name of an artist whose name is not in Latin letters.
SCRIPTS = {
    "latin": [(s, s) for s in "ba ce di fo gu ha je ki lo mu na pe ri so tu va we xi yo zu "
              "bran cor del fen gast hol jor kes lin mor".split()],
    "accented": list(zip("bá çe dí fø gü hå jé kî lõ mū ñà pë rï sö tú vã wé xì ýo žu".split(),
                         "ba ce di fo gu ha je ki lo mu na pe ri so tu va we xi yo zu".split())),
    "cyrillic": list(zip("ба ве ги до жу за ки ло мя ню по ры се ту фа хо".split(),
                         "ba ve gi do zhu za ki lo mya nyu po ry se tu fa kho".split())),
    "greek": list(zip("βα γε δι ζο θη κα λυ μω νε ξι πα ρο σι τα φω χη".split(),
                      "va ge di zo thi ka ly mo ne xi pa ro si ta fo chi".split())),
    "arabic": list(zip("با تي جو دا را سي عا في قا لو ما نو ها وا يا".split(),
                       "ba ti ju da ra si aa fi qa lu ma nu ha wa ya".split())),
    "hebrew": list(zip("בא גי דו הא זו חי טל כי לו מא ני סו פא צי רו".split(),
                       "ba gi do ha zu hi tal ki lo ma ni su pa tzi ru".split())),
    "kana": list(zip("あ か さ た な は ま や ら わ き し ち に ひ み り".split(),
                     "a ka sa ta na ha ma ya ra wa ki shi chi ni hi mi ri".split())),
    "kanji": list(zip("山 川 林 森 石 原 田 中 村 野 島 本 木 水 空 月".split(),
                      "yama kawa hayashi mori ishi hara ta naka mura no shima moto ki mizu sora tsuki".split())),
    "hangul": list(zip("가 나 다 라 마 바 사 아 자 차 카 타 파 하".split(),
                       "ga na da ra ma ba sa a ja cha ka ta pa ha".split())),
    "devanagari": list(zip("का ती दू ने पा मी रो ला वी शा सु हे".split(),
                           "kaa tii duu ne paa mii ro laa vii shaa su he".split())),
    "thai": list(zip("กา ขี คู ดา ตี นา ปู มา รี ลา".split(),
                     "kaa khii khuu daa tii naa puu maa rii laa".split())),
}
SCRIPT_WEIGHTS = [("latin", 60), ("accented", 10), ("cyrillic", 7), ("greek", 2), ("arabic", 3),
                  ("hebrew", 2), ("kana", 4), ("kanji", 5), ("hangul", 4), ("devanagari", 2), ("thai", 1)]
SPACED = {"kana": "", "kanji": "", "thai": ""}
GENRES = ("Ambient", "Bossa nova", "Chamber", "Cumbia", "Dub", "Electronic", "Fado", "Folk", "Funk",
          "Highlife", "Jazz", "Metal", "Musique concrète", "Polka", "Post-rock", "Reggae", "Samba",
          "Shoegaze", "Soul", "Synth-pop", "Tango", "Techno", "演歌", "Шансон")
FORMATS = [("flac", 50), ("mp3", 32), ("opus", 12), ("wav", 6)]
BROKEN = ("empty", "header-only", "noise", "text", "cut-short")


def pick(rng: random.Random, weighted):
    names, weights = zip(*weighted)
    return rng.choices(names, weights)[0]


def words(rng: random.Random, script: str, count: int) -> tuple[str, str]:
    written, latin = [], []
    for _ in range(count):
        parts = [rng.choice(SCRIPTS[script]) for _ in range(rng.randint(2, 4))]
        first, second = "".join(p[0] for p in parts), "".join(p[1] for p in parts)
        written.append(first[:1].upper() + first[1:])
        latin.append(second[:1].upper() + second[1:])
    return SPACED.get(script, " ").join(written), " ".join(latin)


def make_artist(rng: random.Random, number: int) -> dict:
    script = pick(rng, SCRIPT_WEIGHTS)
    count = rng.randint(8, 14) if rng.random() < 0.01 else rng.randint(1, 3)
    name, latin = words(rng, script, count)
    # The number keeps two artists from sharing one name by accident.
    if script in ("latin", "accented"):
        name = f"{name} {number}"
    else:
        name = f"{name}{number}"
    last = latin.split(" ")
    sort = f"{last[-1]}, {' '.join(last[:-1])} {number}" if len(last) > 1 else f"{latin} {number}"
    return {"name": name, "sort": sort, "script": script, "mbid": make_uuid(rng), "songs": 0}


def make_uuid(rng: random.Random) -> str:
    return str(uuid.UUID(int=rng.getrandbits(128), version=4))


def safe(name: str, limit: int = 180) -> str:
    """Make one path component of at most `limit` bytes."""
    name = name.replace("/", "-").strip(". ") or "Untitled"
    return name.encode()[:limit].decode(errors="ignore").strip()


def make_plan(files: int, seed: int) -> list[dict]:
    """Choose albums until they hold exactly `files` audio files."""
    rng = random.Random(f"muzaiten-library:{FORMAT}:{seed}:{files}")
    # A handful of artists own thousands of songs in a large library. Most
    # have one or two releases.
    large = [make_artist(rng, n) for n in range(6)]
    shares = [32, 24, 18, 12, 8, 6]
    small: list[dict] = []
    guests = [make_artist(rng, 100 + n) for n in range(max(4, files // 200))]
    albums: list[dict] = []
    left = files
    while left > 0:
        roll = rng.random()
        if roll < 0.14:
            artist = rng.choices(large, shares)[0]
        elif roll < 0.60 or not small:
            artist = make_artist(rng, 10_000 + len(small))
            small.append(artist)
        else:
            artist = rng.choice(small)
        shape = rng.random()
        if shape < 0.18:
            discs = [rng.randint(1, 2)]
        elif shape < 0.40:
            discs = [rng.randint(3, 6)]
        elif shape < 0.92:
            discs = [rng.randint(8, 16)]
        else:
            discs = [rng.randint(8, 18) for _ in range(rng.randint(2, 4))]
        wanted = sum(discs)
        if wanted > left:
            discs, wanted = [left], left
        left -= wanted
        artist["songs"] += wanted
        album = {"id": len(albums), "artist": artist, "discs": discs, "seed": f"{seed}:{len(albums)}",
                 "compilation": wanted > 6 and rng.random() < 0.04, "guests": rng.sample(guests, 4)}
        copies = [a for a in albums[-400:] if "copy_of" not in a and sum(a["discs"]) == wanted]
        # Some releases sit in the library twice, byte for byte.
        if len(albums) > 20 and copies and rng.random() < 0.05:
            source = rng.choice(copies)
            album = {**source, "id": len(albums), "copy_of": source["id"]}
        albums.append(album)
    return albums


def album_tracks(album: dict) -> list[dict]:
    rng = random.Random(f"muzaiten-album:{FORMAT}:{album['seed']}")
    artist = album["artist"]
    script = artist["script"] if rng.random() < 0.8 else "latin"
    title, _ = words(rng, script, rng.randint(1, 4))
    title = f"{title} {album['seed'].split(':')[1]}"
    year = rng.randint(1958, 2024)
    kind = pick(rng, FORMATS)
    genres = rng.sample(GENRES, rng.choices((0, 1, 2, 3), (6, 60, 24, 10))[0])
    identified = rng.random() < 0.4
    release, label = make_uuid(rng), words(rng, "latin", 2)[0]
    picture = png(rng, rng.randint(48, 112)) if rng.random() < 0.3 else None
    owner = "Various Artists" if album["compilation"] else artist["name"]
    folder = f"{safe(owner)}/{year} - {safe(title, 150)}"
    if "copy_of" in album:
        folder = f"Copies/{album['id']}/{folder}"
    tracks = []
    for disc, count in enumerate(album["discs"], 1):
        for number in range(1, count + 1):
            name, _ = words(rng, script, rng.randint(30, 60) if rng.random() < 0.02 else rng.randint(1, 5))
            performers = [rng.choice(album["guests"])] if album["compilation"] else [artist]
            if rng.random() < 0.12:
                performers = performers + [g for g in rng.sample(album["guests"], rng.randint(1, 2))
                                           if g not in performers]
            tags: dict[str, list[str]] = {
                "TITLE": [name], "ALBUM": [title], "ALBUMARTIST": [owner],
                "ARTIST": [" feat. ".join([performers[0]["name"], ", ".join(p["name"] for p in performers[1:])])
                           if len(performers) > 1 else performers[0]["name"]],
                "TRACKNUMBER": [f"{number}/{count}"], "DATE": [str(year)],
            }
            if len(performers) > 1:
                tags["ARTISTS"] = [p["name"] for p in performers]
            if performers[0]["script"] not in ("latin", "accented"):
                tags["ARTISTSORT"] = [performers[0]["sort"]]
                if not album["compilation"]:
                    tags["ALBUMARTISTSORT"] = [artist["sort"]]
            if len(album["discs"]) > 1:
                tags["DISCNUMBER"] = [f"{disc}/{len(album['discs'])}"]
            if genres:
                tags["GENRE"] = genres
            if album["compilation"]:
                tags["COMPILATION"] = ["1"]
            if identified:
                tags["MUSICBRAINZ_ALBUMID"] = [release]
                tags["MUSICBRAINZ_TRACKID"] = [make_uuid(rng)]
                tags["MUSICBRAINZ_ARTISTID"] = [p["mbid"] for p in performers]
                tags["LABEL"] = [label]
            if rng.random() < 0.35:
                tags["COMMENT"] = [words(rng, "latin", rng.randint(3, 40))[0]]
            if rng.random() < 0.08:
                tags["LYRICS"] = ["\n".join(words(rng, script, 6)[0] for _ in range(rng.randint(8, 50)))]
            place = f"{folder}/CD{disc}" if len(album["discs"]) > 1 else folder
            tracks.append({"path": f"{place}/{number:02d} - {safe(name)}.{kind}", "format": kind, "tags": tags,
                           "picture": picture, "level": rng.getrandbits(32), "frames": rng.randint(8, 24),
                           "mtime": (EPOCH + rng.randrange(100_000_000)) * 10**9 + rng.randrange(10**9)})
    # Damage is chosen per file so that a broken file has healthy neighbours.
    damage = random.Random(f"muzaiten-damage:{FORMAT}:{album['seed']}")
    for track in tracks:
        if damage.random() < 0.005:
            track["broken"] = damage.choice(BROKEN)
            if track["broken"] == "header-only" and kind != "flac":
                track["broken"] = "noise"
    return tracks


@functools.lru_cache(maxsize=8)
def _crc_table(width: int, poly: int) -> tuple[int, ...]:
    table = []
    top, mask = 1 << (width - 1), (1 << width) - 1
    for byte in range(256):
        value = byte << (width - 8)
        for _ in range(8):
            value = ((value << 1) ^ poly if value & top else value << 1) & mask
        table.append(value)
    return tuple(table)


def crc8(data: bytes) -> int:
    table, value = _crc_table(8, 0x07), 0
    for byte in data:
        value = table[value ^ byte]
    return value


def crc16(data: bytes) -> int:
    table, value = _crc_table(16, 0x8005), 0
    for byte in data:
        value = ((value << 8) & 0xFFFF) ^ table[(value >> 8) ^ byte]
    return value


_REVERSED = bytes(int(f"{n:08b}"[::-1], 2) for n in range(256))


def ogg_crc(data: bytes) -> int:
    # Ogg uses the CRC-32 polynomial without bit reflection, starting at zero.
    reflected = zlib.crc32(data.translate(_REVERSED), 0xFFFFFFFF) ^ 0xFFFFFFFF
    return int(f"{reflected:032b}"[::-1], 2)


def png(rng: random.Random, side: int) -> bytes:
    rows = b"".join(b"\0" + rng.randbytes(side * 3) for _ in range(side))

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", side, side, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b""))


def flac_picture(image: bytes) -> bytes:
    side = struct.unpack(">I", image[16:20])[0]
    mime = b"image/png"
    return (struct.pack(">II", 3, len(mime)) + mime + struct.pack(">I", 0)
            + struct.pack(">IIIII", side, side, 24, 0, len(image)) + image)


def vorbis_comment(tags: dict[str, list[str]]) -> bytes:
    vendor = b"muzaiten scan benchmark"
    fields = [f"{key}={value}".encode() for key, values in tags.items() for value in values]
    return (struct.pack("<I", len(vendor)) + vendor + struct.pack("<I", len(fields))
            + b"".join(struct.pack("<I", len(f)) + f for f in fields))


def flac(tags: dict, picture: bytes | None, level: int, frames: int, audio: bool = True) -> bytes:
    block = 4096
    left, right = level & 0xFFFF, level >> 16
    sound = struct.pack("<HH", left, right) * (block * frames)
    digest = hashlib.md5(sound, usedforsecurity=False).digest()
    packed = (44100 << 44) | (1 << 41) | (15 << 36) | (block * frames)
    info = struct.pack(">HH", block, block) + b"\0" * 6 + packed.to_bytes(8, "big") + digest
    blocks = [(0, info), (4, vorbis_comment(tags))]
    if picture:
        blocks.append((6, flac_picture(picture)))
    blocks.append((1, b"\0" * 1024))
    out = [b"fLaC"]
    for index, (kind, body) in enumerate(blocks):
        last = 0x80 if index == len(blocks) - 1 else 0
        out.append(bytes([last | kind]) + len(body).to_bytes(3, "big") + body)
    # Two constant subframes describe one block of 4096 samples.
    body = b"\0" + struct.pack(">H", left) + b"\0" + struct.pack(">H", right)
    for number in range(frames if audio else 0):
        header = b"\xff\xf8\xc9\x18" + bytes([number])
        frame = header + bytes([crc8(header)]) + body
        out.append(frame + struct.pack(">H", crc16(frame)))
    return b"".join(out)


ID3_FRAMES = {"TITLE": "TIT2", "ALBUM": "TALB", "ALBUMARTIST": "TPE2", "ARTIST": "TPE1", "TRACKNUMBER": "TRCK",
              "DATE": "TDRC", "DISCNUMBER": "TPOS", "GENRE": "TCON", "ARTISTSORT": "TSOP",
              "ALBUMARTISTSORT": "TSO2", "COMPILATION": "TCMP", "LABEL": "TPUB"}
ID3_NAMES = {"MUSICBRAINZ_ALBUMID": "MusicBrainz Album Id", "MUSICBRAINZ_ARTISTID": "MusicBrainz Artist Id"}


def id3(tags: dict, picture: bytes | None) -> bytes:
    def size(value: int) -> bytes:
        return bytes((value >> shift) & 0x7F for shift in (21, 14, 7, 0))

    def frame(name: str, body: bytes) -> bytes:
        return name.encode() + size(len(body)) + b"\0\0" + body

    out = []
    for key, values in tags.items():
        text = "\0".join(values).encode()
        if key in ID3_FRAMES:
            out.append(frame(ID3_FRAMES[key], b"\x03" + text))
        elif key == "COMMENT":
            out.append(frame("COMM", b"\x03eng\0" + text))
        elif key == "LYRICS":
            out.append(frame("USLT", b"\x03eng\0" + text))
        elif key == "MUSICBRAINZ_TRACKID":
            out.append(frame("UFID", b"http://musicbrainz.org\0" + text))
        else:
            out.append(frame("TXXX", b"\x03" + ID3_NAMES.get(key, key).encode() + b"\0" + text))
    if picture:
        out.append(frame("APIC", b"\x03image/png\0\x03\0" + picture))
    body = b"".join(out)
    return b"ID3\x04\0\0" + size(len(body)) + body


def mp3(tags: dict, picture: bytes | None, frames: int) -> bytes:
    # Layer III frames at 32 kbit/s with empty side information are silent.
    return id3(tags, picture) + (b"\xff\xfb\x10\x00" + b"\0" * 100) * (frames * 3)


def ogg_pages(packets: list[bytes], serial: int, sequence: int, granule: int, flags: int) -> tuple[bytes, int]:
    lacing, body = [], b"".join(packets)
    for packet in packets:
        lacing += [255] * (len(packet) // 255) + [len(packet) % 255]
    out, at, first = [], 0, True
    for start in range(0, len(lacing), 255):
        part = lacing[start:start + 255]
        size, last = sum(part), start + 255 >= len(lacing)
        kind = (flags & 0x02 if first else 0) | (flags & 0x04 if last else 0) | (0 if first else 0x01)
        ends = any(value < 255 for value in part)
        head = (b"OggS\0" + bytes([kind]) + struct.pack("<qII", granule if ends else -1, serial, sequence))
        rest = bytes([len(part)]) + bytes(part) + body[at:at + size]
        crc = ogg_crc(head + b"\0\0\0\0" + rest)
        out.append(head + struct.pack("<I", crc) + rest)
        at, first, sequence = at + size, False, sequence + 1
    return b"".join(out), sequence


def opus(tags: dict, picture: bytes | None, level: int, frames: int) -> bytes:
    if picture:
        tags = {**tags, "METADATA_BLOCK_PICTURE": [base64.b64encode(flac_picture(picture)).decode()]}
    count = frames * 4
    head = b"OpusHead" + struct.pack("<BBHIhB", 1, 2, 312, 48000, 0, 0)
    first, sequence = ogg_pages([head], level, 0, 0, 0x02)
    comments, sequence = ogg_pages([b"OpusTags" + vorbis_comment(tags)], level, sequence, 0, 0)
    # The three-byte packet is 20 ms of coded stereo silence.
    audio, _ = ogg_pages([b"\xfc\xff\xfe"] * count, level, sequence, 960 * count, 0x04)
    return first + comments + audio


def wav(tags: dict, picture: bytes | None, level: int, frames: int) -> bytes:
    # Small bytes only. FFmpeg takes PCM that repeats the start of an AAC frame
    # for AAC and then finds nothing to decode.
    sound = struct.pack("<I", level & 0x3F3F3F3F) * (1024 * frames)
    tag = id3(tags, picture)
    tag += b"\0" * (len(tag) % 2)
    body = (b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 2, 44100, 176400, 4, 16)
            + b"data" + struct.pack("<I", len(sound)) + sound + b"id3 " + struct.pack("<I", len(tag)) + tag)
    return b"RIFF" + struct.pack("<I", len(body)) + body


def encode(track: dict) -> bytes:
    tags, picture, level, frames = track["tags"], track["picture"], track["level"], track["frames"]
    broken = track.get("broken")
    if broken == "empty":
        return b""
    if broken == "noise":
        # Without 0xFF bytes there is no place where an MP3 frame could start.
        return random.Random(level).randbytes(4096).replace(b"\xff", b"\0")
    if broken == "text":
        return b"This is a note that was saved with the wrong name.\n" * 20
    if broken == "header-only":
        return flac(tags, None, level, frames, audio=False)
    if track["format"] == "flac":
        data = flac(tags, picture, level, frames)
    elif track["format"] == "mp3":
        data = mp3(tags, picture, frames)
    elif track["format"] == "opus":
        data = opus(tags, picture, level, frames)
    else:
        data = wav(tags, picture, level, frames)
    # A download that stopped early ends before any audio.
    return data[:36] if broken == "cut-short" else data


def write_file(path: Path, data: bytes, mtime: int) -> None:
    path.write_bytes(data)
    os.utime(path, ns=(mtime, mtime))


def write_album(music: Path, album: dict) -> list[dict]:
    rows, folders = [], set()
    for track in album_tracks(album):
        path = music / track["path"]
        if path.parent not in folders:
            path.parent.mkdir(parents=True, exist_ok=True)
            folders.add(path.parent)
            if album["id"] % 3 == 0:
                # Files that are not audio must be passed over.
                (path.parent / "notes.txt").write_text("Invented notes.\n")
        data = encode(track)
        write_file(path, data, track["mtime"])
        rows.append({"path": track["path"], "album_id": album["id"], "format": track["format"],
                     "broken": track.get("broken"), "bytes": len(data),
                     "sha256": hashlib.sha256(data).hexdigest(), "tags": track["tags"]})
    return rows


def summarize(rows: list[dict], files: int, seed: int) -> dict:
    digest = hashlib.sha256()
    for row in sorted(rows, key=lambda r: r["path"].encode()):
        digest.update(f"{row['path']}\0{row['sha256']}\n".encode())
    broken: dict[str, int] = {}
    formats: dict[str, int] = {}
    for row in rows:
        if row["broken"]:
            broken[row["broken"]] = broken.get(row["broken"], 0) + 1
        formats[row["format"]] = formats.get(row["format"], 0) + 1
    return {"format": FORMAT, "seed": seed, "files": files, "valid": files - sum(broken.values()),
            "broken": broken, "formats": formats, "bytes": sum(row["bytes"] for row in rows),
            "digest": digest.hexdigest()}


def create(destination: Path, files: int, seed: int, jobs: int) -> dict:
    if files < 1:
        raise SystemExit("--files must be at least 1")
    music = destination / "music"
    if destination.exists() and any(destination.iterdir()):
        raise SystemExit(f"{destination} is not empty. Choose a new directory.")
    # Small files round up to whole blocks, so reserve more than their size.
    destination.mkdir(parents=True, exist_ok=True)
    needed = files * 40 * 1024
    if shutil.disk_usage(destination).free < needed:
        raise SystemExit(f"{files} files need about {needed // MIB} MiB of free space")
    music.mkdir()
    albums = make_plan(files, seed)
    rows: list[dict] = []
    with multiprocessing.Pool(jobs) as pool:
        for written in pool.imap(functools.partial(write_album, music), albums, chunksize=8):
            rows += written
    if len({row["path"] for row in rows}) != files:
        raise SystemExit("Two songs were given one path")
    with (destination / "manifest.jsonl").open("w", encoding="utf-8") as out:
        for row in rows:
            out.write(json.dumps(row, ensure_ascii=False, separators=(",", ":")) + "\n")
    summary = summarize(rows, files, seed)
    (destination / "library.json").write_text(json.dumps(summary, indent=2) + "\n")
    return summary


def read_manifest(destination: Path) -> tuple[dict, list[dict]]:
    summary = json.loads((destination / "library.json").read_text())
    if summary["format"] != FORMAT:
        raise SystemExit("This library was written by another version of the generator")
    with (destination / "manifest.jsonl").open(encoding="utf-8") as rows:
        return summary, [json.loads(line) for line in rows]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest="command", required=True)
    make = commands.add_parser("create", help="write a library into an empty directory")
    make.add_argument("directory", type=Path)
    make.add_argument("--files", type=int, default=100_000)
    make.add_argument("--seed", type=int, default=1)
    make.add_argument("--jobs", type=int, default=os.cpu_count())
    options = parser.parse_args()
    print(json.dumps(create(options.directory, options.files, options.seed, options.jobs), indent=2))


if __name__ == "__main__":
    main()
