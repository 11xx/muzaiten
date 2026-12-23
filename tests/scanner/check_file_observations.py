"""Exercise generated local media through lazy fill, private evidence and sharing."""

import argparse
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


EXTENSION = "org.muzaiten.file-tags"
PREFIX = "00000000-0000-4000-8000-0000000000"


def files(root, caller):
    root.mkdir()
    for name, encoder in (
        ("B0.flac", "flac"), ("B0.mp3", "libmp3lame"), ("B0.opus", "libopus"),
        ("H0.wav", "pcm_s16le"), ("untagged.wav", "pcm_s16le"),
        ("ambiguous.flac", "flac"), ("large.flac", "flac"),
    ):
        subprocess.run(
            ["ffmpeg", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
             "-t", "0.30", "-map_metadata", "-1", "-threads", "1", "-c:a", encoder, root / name],
            check=True, timeout=15,
        )
    subprocess.run([caller, "tag", root], check=True, timeout=10)


def states(root):
    return {file.name: (hashlib.sha256(file.read_bytes()).hexdigest(), file.stat().st_mtime_ns)
            for file in root.iterdir()}


def read_rows(path):
    return [json.loads(line) for line in path.read_text().splitlines()]


def select(rows, kind):
    return [row[kind] for row in rows if kind in row]


def observations(rows, subject):
    return [e for e in select(rows, "evidence") if e["subject"].rsplit("_", 1)[0] == subject]


def observation(rows, subject):
    result, = observations(rows, subject)
    return result["value"]


def archive(rows):
    return observation(rows, "recording")["extensions"][EXTENSION]


def rating(rows, expected):
    assert archive(rows)["tags"]["RATING"] == expected, "exact raw rating values"


def distinct_credit_subjects(rows):
    performer, = observation(rows, "recording")["fields"]["credits"]
    album_artist, = observation(rows, "release")["fields"]["credits"]
    assert performer["artist"] != album_artist["artist"], "separate performer and album artist assignments"
    artists = {e["subject"]: e["value"]["fields"]["identifiers"] for e in observations(rows, "artist")}
    assert artists[performer["artist"]] == ["musicbrainz-artist:" + PREFIX + "21"], "performer code bound to its slot"
    assert artists[album_artist["artist"]] == ["musicbrainz-artist:" + PREFIX + "22"], "album artist code bound to its slot"


def residual_frames(rows, covered, retained):
    tags = archive(rows)["tags"]
    repeated = sorted(tags.keys() & set(covered))
    assert not repeated, "typed frames duplicated in residual: " + ", ".join(repeated)
    missing = [key for key, values in retained.items() if tags.get(key) != values]
    assert not missing, "residual frames lost or changed: " + ", ".join(missing)


def inspect_bindings(out, h0, flac):
    performer = read_rows(out / "H0.wav.performer.mzt.jsonl")
    unbound = read_rows(out / "H0.wav.unbound.mzt.jsonl")
    partial = read_rows(out / "B0.flac.partial.mzt.jsonl")
    performer_frames = {"ARTIST": ["Fixture Performer"], "MUSICBRAINZ_ARTISTID": [PREFIX + "21"]}
    album_frames = {"ALBUMARTIST": ["Fixture Album Artist"], "MUSICBRAINZ_ALBUMARTISTID": [PREFIX + "22"]}
    residual_frames(h0, performer_frames.keys() | album_frames.keys(), {})
    residual_frames(performer, performer_frames, album_frames)
    residual_frames(unbound, (), performer_frames | album_frames)
    assert observation(performer, "recording")["fields"] == observation(h0, "recording")["fields"]
    assert len(observations(performer, "artist")) == 1 and not observations(unbound, "artist")
    assert archive(performer)["artist_identifiers"] == {"performers": "observed", "album_artists": "scoped-unbound"}
    assert archive(unbound)["artist_identifiers"] == {"performers": "scoped-unbound", "album_artists": "scoped-unbound"}
    assert "credits" not in observation(unbound, "recording")["fields"]
    for rows in performer, unbound:
        assert "credits" not in observation(rows, "release")["fields"]
    residual_frames(partial, album_frames, {
        "ARTISTS": ["First", "Second", "First"],
        "ARTIST": ["First feat. Second & First"],
        "MUSICBRAINZ_ARTISTID": [PREFIX + "21", PREFIX + "22"],
    })
    assert "credits" not in observation(partial, "recording")["fields"]
    assert observation(partial, "release")["fields"] == observation(flac, "release")["fields"]
    assert archive(partial)["credit_binding"]["performers"] == "unbound"


def inspect_grid(out):
    covered = read_rows(out / "covered.mzt.jsonl")
    fields = observation(covered, "recording")["fields"]
    assert fields == {
        "title": "Track", "duration_ms": fields["duration_ms"], "version": "Version", "copyright": "Rights",
        "explicit": True, "language": "eng",
        "alternates": [{"kind": "sort", "text": "Track sort"}] * 2
        + [{"kind": "transliteration", "text": "Track alt"}],
        "identifiers": ["isrc:USABC2400001", "isrc:USABC2400002"],
        "contributors": [{"name": name, "roles": [{"role": role}]} for name, role in (
            ("Conductor", "conductor"), ("Arranger", "arranger"), ("Producer", "producer"),
            ("Engineer", "engineer"), ("Mixer", "mixer"), ("Mastering", "mastering"), ("Remixer", "remixer"))],
    }
    assert observation(covered, "release")["fields"] == {
        "title": "Release", "released": "2020-02", "original_released": "1999", "labels": ["Imprint"],
        "genres": ["First", "Second", "First"], "catalogue_numbers": ["CAT-2", "CAT-1"],
        "release_types": ["album", "compilation"], "country": "GB", "identifiers": ["barcode:0036000291452"],
        "alternates": [{"kind": "sort", "text": "Release sort"}, {"kind": "transliteration", "text": "Release alt"}],
    }
    assert observation(covered, "track")["fields"] == {"title": "Track", "medium_format": "CD"}
    assert observation(covered, "work")["fields"] == {
        "identifiers": ["musicbrainz-work:" + PREFIX + "25"],
        "contributors": [{"name": "Lyricist", "roles": [{"role": "lyricist"}]},
                         {"name": "Writer", "roles": [{"role": "writer"}]}],
    }
    medium, = select(covered, "release")[0]["media"]
    assert medium["position"] == 2 and medium["tracks"][0]["position"] == 3
    assert archive(covered)["tags"] == {"DISCTOTAL": ["3"], "TOTALTRACKS": ["11"]}

    residual = read_rows(out / "residual.mzt.jsonl")
    fields = observation(residual, "recording")["fields"]
    assert fields["genres"] == ["Pop", "Pop"] and len(fields["contributors"]) == 9
    assert {"version", "language", "replaygain"}.isdisjoint(fields)
    assert fields["alternates"] == observation(covered, "recording")["fields"]["alternates"]
    assert fields["identifiers"] == ["isrc:USABC2400001", "isrc:USABC2400002",
                                     "musicbrainz-recording:" + PREFIX + "20", "musicbrainz-recording:" + PREFIX + "21"]
    release = observation(residual, "release")["fields"]
    assert release["labels"] == ["Label"] and release["original_released"] == "2001-06-12"
    assert release["catalogue_numbers"] == ["CAT-2", "CAT-1"] and release["release_types"] == ["album"]
    assert release["credits"][0]["name"] == "Album artist"
    assert not (observations(residual, "track") or observations(residual, "release_group")
                or observations(residual, "artist"))
    assert "media" not in select(residual, "release")[0]
    assert archive(covered)["artist_identifiers"]["performers"] == "absent"
    assert archive(residual)["artist_identifiers"]["performers"] == "raw-only"
    assert archive(residual)["tags"] == {
        "VERSION": [], "LANGUAGE": ["bad-length"], "ORIGINALYEAR": ["1999"], "PUBLISHER": ["Imprint"],
        "GENRE": ["Pop", "", "Pop"], "CATALOGNUMBER": ["CAT-2", "CAT-1", "CAT-2"], "RELEASETYPE": ["album", " ", "album"],
        "TITLESORT": ["Track sort", "", "Track sort"], "ISRC": ["USABC2400002", "US-ABC-24-00001"],
        "MUSICBRAINZ_TRACKID": [PREFIX + "20"], "MUSICBRAINZ_RECORDINGID": [PREFIX + "21"],
        "MUSICBRAINZ_RELEASEGROUPID": [PREFIX + "2a", PREFIX + "2b"],
        "REPLAYGAIN_TRACK_GAIN": ["+1.0 dB"], "REPLAYGAIN_TRACK_PEAK": ["-0.1"],
        "DISCNUMBER": [" 02 "], "TRACKNUMBER": ["03"], "TRACK": ["3"], "DISCTOTAL": ["1"],
        "TOTALTRACKS": ["11"], "MEDIA": ["CD"], "RATING": [""], "FMPS_RATING": [], "MUSICBRAINZ_ARTISTID": [],
        "PERFORMER": ["Guest (keys)", "", "Guest (keys)"],
        "ALBUM ARTIST": ["Different display"], "MUSICBRAINZ_ALBUMARTISTID": [PREFIX + "22"],
    }


def inspect(out, music):
    print("Negative controls expect rejection of keep-all, drop-known, quantized ratings and swapped artist IDs.", flush=True)
    file_ids = set()
    evidence_ids = set()
    for source in sorted(music.iterdir()):
        name = source.name
        rows = read_rows(out / (name + ".mzt.jsonl"))
        shared = read_rows(out / (name + ".mzt.share.jsonl"))
        file, = select(rows, "file")
        assert file["id"] not in file_ids
        file_ids.add(file["id"])
        assert file["locator"] == str(source) and file["size"] == source.stat().st_size
        assert file["format"]["org.muzaiten.scanner-audio"]["sample_rate_hz"] > 0
        assert select(rows, "header")[0]["draft"] == 6
        for e in select(rows, "evidence"):
            assert e["id"] not in evidence_ids
            evidence_ids.add(e["id"])
            assert e["kind"] == "private-metadata/1" and e["class"] == "private"
            assert e["method"] == "observed" and e["attribution"] == {"scope": "private"} and e["at"] == -123
            assert e["value"]["source"] == {"file": file["id"]}
            assert e["origin"].startswith("origin_")
        assert not (select(rows, "link") or select(rows, "annotation"))
        assert not (select(shared, "file") or select(shared, "evidence"))
        assert select(shared, "occurrence") == select(rows, "occurrence")
        assert select(shared, "recording") == select(rows, "recording")
        assert str(music) not in json.dumps(shared) and EXTENSION not in json.dumps(shared)

        raw = archive(rows)
        assert raw["capture"] == "taglib-property-map" and raw["version"] == 1
        tags = raw["tags"]
        recording = observation(rows, "recording")["fields"]
        assert recording["duration_ms"] > 0
        assert set(recording).isdisjoint({"released", "track", "position", "album"})
        if name == "untagged.wav":
            assert set(recording) == {"duration_ms"} and "RATING" not in tags
            assert raw["credit_binding"]["performers"] == "no-credit-slots"
            assert not (select(rows, "artist") or select(rows, "release"))
        elif name == "ambiguous.flac":
            assert "title" not in recording and "credits" not in recording
            unresolved = {
                "TITLE": ["Version A", "Version B"], "TRACKNUMBER": ["9/2"], "DISCNUMBER": ["1"], "DISC": ["2"],
                "ISWC": ["T-034.524.680-1", "T0000000010"], "MUSICBRAINZ_ARTISTID": [PREFIX + "21"],
                "MUSICBRAINZ_RELEASETRACKID": [PREFIX + "23"],
            }
            residual_frames(rows, ("ALBUM",), unresolved)
            faulty = deepcopy(rows)
            for key in unresolved:
                del archive(faulty)["tags"][key]
            rejected(lambda: residual_frames(faulty, ("ALBUM",), unresolved),
                     "residual frames lost or changed: TITLE, TRACKNUMBER, DISCNUMBER, DISC, ISWC, "
                     "MUSICBRAINZ_ARTISTID, MUSICBRAINZ_RELEASETRACKID")
            assert not observations(rows, "work")
            assert raw["track_structure"] == "unresolved" and not observations(rows, "track")
            assert "media" not in select(rows, "release")[0]
            rating(rows, ["unrated"])
        elif name == "H0.wav":
            assert recording["title"] == "Credits witness"
            assert recording["identifiers"] == ["musicbrainz-recording:" + PREFIX + "20"]
            represented = {
                "TITLE": ["Credits witness"], "ALBUM": ["Fixture Edition"],
                "ARTIST": ["Fixture Performer"], "ALBUMARTIST": ["Fixture Album Artist"],
                "MUSICBRAINZ_TRACKID": [PREFIX + "20"], "MUSICBRAINZ_ARTISTID": [PREFIX + "21"],
                "MUSICBRAINZ_ALBUMARTISTID": [PREFIX + "22"],
            }
            residual_frames(rows, represented, {})
            faulty = deepcopy(rows)
            archive(faulty)["tags"].update(represented)
            rejected(lambda: residual_frames(faulty, represented, {}),
                     "typed frames duplicated in residual: ALBUM, ALBUMARTIST, ARTIST, MUSICBRAINZ_ALBUMARTISTID, "
                     "MUSICBRAINZ_ARTISTID, MUSICBRAINZ_TRACKID, TITLE")
            h0_rows = rows
            assert "RATING" not in tags and "media" not in select(rows, "release")[0]
            distinct_credit_subjects(rows)

            faulty = deepcopy(rows)
            first = observation(faulty, "recording")["fields"]["credits"][0]
            second = observation(faulty, "release")["fields"]["credits"][0]
            first["artist"], second["artist"] = second["artist"], first["artist"]
            rejected(lambda: distinct_credit_subjects(faulty), "performer code bound to its slot")
        else:
            release = observation(rows, "release")["fields"]
            assert release["title"] == "Fixture Edition" and release["released"] == "2024-02-29"
            assert "original_released" not in release and tags["ORIGINALDATE"] == ["2023-02-29"]
            assert release["labels"] == ["Fixture Label"]
            residual_frames(rows, ("TITLE", "ALBUM", "GENRE", "DATE", "LABEL", "MUSICBRAINZ_TRACKID",
                                   "MUSICBRAINZ_RELEASETRACKID", "ARTIST", "ALBUMARTIST", "MUSICBRAINZ_ALBUMARTISTID"),
                            {"TRACKNUMBER": ["3/11"], "DISCNUMBER": ["2/3"]})
            medium, = select(rows, "release")[0]["media"]
            assert medium["position"] == 2
            track, = medium["tracks"]
            assert track.keys() == {"id", "position"} and track["position"] == 3
            assert track["id"] == observations(rows, "track")[0]["subject"]
            assert observation(rows, "track")["fields"]["identifiers"] == [
                "musicbrainz-release-track:" + PREFIX + "23"]
            assert recording["title"] == "Fixture Track"
            assert recording["genres"] == ["Pop", "Jazz", "Pop"]
            if name == "B0.opus":
                assert observation(rows, "work")["fields"] == {"identifiers": ["iswc:T0345246801"]}
                assert "ISWC" not in tags
            if name == "B0.mp3":
                rating(rows, ["87"])
                assert tags["MYSTERY_TAG"] == ["raw-only fixture"]
                distinct_credit_subjects(rows)
            else:
                rating(rows, ["85", "bad", "87"])
                assert tags["FMPS_RATING"] == ["0.850001"]
            if name.endswith(".flac"):
                assert recording["identifiers"] == [
                    "isrc:USABC2400001", "isrc:USABC2400002", "musicbrainz-recording:" + PREFIX + "20"]
                residual_frames(rows, ("ARTISTS", "WORK", "COMPOSER", "PERFORMER", "MEDIA", "BARCODE",
                                       "REPLAYGAIN_TRACK_GAIN", "REPLAYGAIN_TRACK_PEAK", "REPLAYGAIN_ALBUM_GAIN",
                                       "REPLAYGAIN_ALBUM_PEAK", "MUSICBRAINZ_RELEASEID", "MUSICBRAINZ_RELEASEGROUPID"),
                                {"ISRC": ["US-ABC-24-00001", "USABC2400002", "usabc2400001", "malformed"]})
                assert recording["replaygain"] == {"gain_db": "2.50", "peak": "0.89"}
                assert release["replaygain"] == {"gain_db": "-3.125", "peak": "1.02"}
                assert release["identifiers"] == ["barcode:0036000291452", "musicbrainz-release:" + PREFIX + "24"]
                assert observation(rows, "release_group")["fields"]["identifiers"] == [
                    "musicbrainz-release-group:" + PREFIX + "2a"]
                assert [c["name"] for c in recording["credits"]] == ["First", "Second", "First"]
                assert [c.get("join") for c in recording["credits"]] == [" feat. ", " & ", None]
                assert raw["credit_binding"]["performers"] == "bound-names-only"
                assert len(observations(rows, "artist")) == 1
                assert tags["MUSICBRAINZ_ARTISTID"] == [PREFIX + "21", PREFIX + "22"]
                assert recording["contributors"] == [
                    {"name": "Guest", "roles": [{"role": "performer", "text": "viola"}]},
                    {"name": "Guest", "roles": [{"role": "performer", "text": "keys"}]},
                ]
                assert observation(rows, "work")["fields"]["contributors"] == [
                    {"name": name, "roles": [{"role": "composer"}]} for name in ("Name A", "Name B")]
                assert observation(rows, "track")["fields"]["medium_format"] == "Digital Media"
                if name == "large.flac":
                    assert len(tags["MYSTERY_TAG"][0]) == 96 * 1024
                else:
                    assert tags["MYSTERY_TAG"] == ["raw-only fixture", "second", "raw-only fixture"]
                    flac_rows = rows
                    faulty = deepcopy(rows)
                    archive(faulty)["tags"]["RATING"] = ["90"]
                    rejected(lambda: rating(faulty, ["85", "bad", "87"]), "exact raw rating values")
    inspect_bindings(out, h0_rows, flac_rows)
    inspect_grid(out)
    print("Verified native private draft-6 and sharing, lazy fill, residual frames across bindings and isolated admission.")


def rejected(operation, reason):
    try:
        operation()
    except AssertionError as error:
        if str(error) == reason:
            print("Rejected faulty observation at " + reason)
            return
        raise
    raise AssertionError("Fault escaped assertion " + reason)


def run(root, args):
    music, out = root / "music", root / "out"
    out.mkdir()
    files(music, args.caller)
    before = states(music)
    command = [args.caller, "scan", music, out]
    if args.measure:
        command.append("--measure")
    if args.trace:
        trace = root / "media-open.trace"
        command = ["strace", "-f", "-qq", "-e", "trace=open,openat,openat2,creat", "-o", trace, *command]
    result = subprocess.run(command, check=True, stdout=subprocess.PIPE, text=True, timeout=40)
    print(result.stdout, end="")
    for format in ("flac", "mp3", "opus"):
        assert f"B0.{format} legacy-rating 90" in result.stdout
    assert states(music) == before, "media digest or mtime changed"
    if args.trace:
        opens = [line for line in trace.read_text().splitlines()
                 if str(music) + "/" in line and any(f".{ext}\"" in line for ext in ("wav", "flac", "mp3", "opus"))]
        assert all(sum(str(path) in line for line in opens) == 1 for path in music.iterdir()), opens
        writes = sum(bool(re.search(r"O_(WRONLY|RDWR|CREAT|TRUNC)|\bcreat\(", line)) for line in opens)
        assert writes == 0, f"{writes} media write opens"
        print(f"Media opens across scanner and observer: {len(opens)} read, {writes} write")
        trace.unlink()
    inspect(out, music)
    if args.reference:
        for name in ("B0.flac.mzt", "B0.flac.mzt.share", "H0.wav.mzt", "covered.mzt", "residual.mzt", "H0.wav.unbound.mzt"):
            document = out / name
            subprocess.run([args.reference, "check", document], check=True, timeout=10)
            output = subprocess.check_output([args.reference, "dump", document], text=True, timeout=10)
            assert [json.loads(line) for line in output.splitlines()] == read_rows(out / (name + ".jsonl"))
        public = out / "public-policy.json"
        public.write_text('{"included":[]}\n')
        reference_share = out / "reference.mzt"
        subprocess.run([args.reference, "project", out / "B0.flac.mzt", reference_share, "--policy", public],
                       check=True, timeout=10)
        projected = subprocess.check_output([args.reference, "dump", reference_share], text=True, timeout=10)
        rows = [json.loads(line) for line in projected.splitlines()]
        native = read_rows(out / "B0.flac.mzt.share.jsonl")
        assert not (select(rows, "file") or select(rows, "evidence"))
        assert select(rows, "occurrence") == select(native, "occurrence")
        assert select(rows, "recording") == select(native, "recording")
        assert str(music) not in projected and EXTENSION not in projected
        print("Reference mdcheck matched native typed fields, ordered residual arrays and ordinary sharing.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("caller", type=Path)
    parser.add_argument("--reference", type=Path)
    parser.add_argument("--trace", action="store_true")
    parser.add_argument("--measure", action="store_true")
    parser.add_argument("--work-root", type=Path)
    args = parser.parse_args()
    if args.work_root:
        run(args.work_root, args)
    else:
        with tempfile.TemporaryDirectory(prefix="file-observations-") as temp:
            run(Path(temp), args)


if __name__ == "__main__":
    main()
