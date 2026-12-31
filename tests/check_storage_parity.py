"""Both storages answer the same requests alike, apart from the differences listed in KNOWN.

Two runtimes hold the same generated music, one on the older storage and one on Core. Each request goes to
both, and the replies are compared field by field. A new difference fails, and so does a listed one that is
gone, so KNOWN stays the exact distance between the two. Add a request to STEPS to cover more.

Run with: tools/test-session BUILD python3 -IB tests/check_storage_parity.py ABSOLUTE_CLI [--list]
"""
import json
import os
from pathlib import Path
import re
import socket
import subprocess as sp
import sys
import tempfile
import time

cli = Path(sys.argv[1])

# Title, artist, album artist, album, date, genre, track number. The last two songs lack most tags.
SONGS = [
    ("Glass Harbour", "Mira Vell", "Mira Vell", "Low Tides", "1998", "Ambient", "1"),
    ("Second Lantern", "Mira Vell", "Mira Vell", "Low Tides", "1998", "Ambient", "2"),
    ("Night Ferry", "Mira Vell & Tom Arrow", "Mira Vell", "Low Tides", "1998", "Ambient; Drone", "3"),
    ("Paper Moons", "The Quiet Ferns", "The Quiet Ferns", "Moss", "2011-04-02", "Folk", "1"),
    ("Björk Hollow", "The Quiet Ferns", "The Quiet Ferns", "Moss", "2011-04-02", "Folk", "2"),
    ("Untuned", "Ola Brandt", "Various Artists", "Odd Rooms", "2005", "Jazz", "1"),
    ("Corridor", "Pia Moss", "Various Artists", "Odd Rooms", "2005", "Jazz", "2"),
    ("Corridor", "Pia Moss", "Pia Moss", "Corridor (Single)", "2004", "Jazz", "1"),
    ("Zeta", "Ola Brandt", "Ola Brandt", "", "", "", ""),
    ("", "", "", "", "", "", ""),
]
TAGS = ("title", "artist", "album_artist", "album", "date", "genre", "track")

# Differences that are there today, as "command field" patterns, by reason.
KNOWN = {
    "Core cannot do this": [
        r"rate-album \.ok",  # Only a release with a MusicBrainz ID can be rated.
        r"library-remove-missing \.ok",  # Asks for a new scan first.
    ],
    "The older storage cannot do this": [
        r"prefer \.ok", r"rating-review-list \.ok", r"\S+ .*\.preference", r"checkpoints-list \.recovery_status\..*",
        r"status \.portable_annotations",
    ],
    "Core keeps a genre tag with several genres as one genre": [
        r"library-artists \.artists\[\]\.name", r"library-track-details \.(track\.)?genres?(\[\]|\.length)?",
        r"genre-curation-status \..*",
    ],
    "Songs without an album or artist get other names, and another place when sorted": [
        r"library-tracks \.tracks\[\]\.(album|album_artist|artist|title|path|parent_dir|date|duration|track_number|"
        r"bitrate_kbps|rating|effective_rating|has_user_rating|user_rating)",
        r"library-albums \.albums\[\]\.(title|album_artist|representative_path|average_rating|effective_rating|"
        r"has_user_rating|user_rating)",
    ],
    "Core does not record this": [
        r"library-roots-list \.roots\[\]\.(last_scanned_at|track_count)", r"playlist-tracks \.items\[\]\.added_at",
        r"playback-resume-status \..*", r"library-scan-status \.last_outcome\..*",
    ],
    "The storages name a playlist and an edit in other ways": [
        r"playlist-\S+ \.(id|item_ids|is_core|playlist\.is_core)", r"playlists-list \.playlists\[\]\..*",
        r"rate \.ratingEdit\..*",
    ],
    "A reply that Core sends later skips the common ending of a command": [
        r"\S+ \.(actor_id|at_epoch|effect_watermark|incarnation|play_instance_id)",
    ],
}

# Never the same twice, or different by nature: identities, clocks and counters.
VOLATILE = re.compile(r"(_id|_ids|\.id|_key|\.key|revision|watermark|epoch|incarnation|generation|_us|_at|_ms|mtime|"
                      r"_token|basis|autoplay_run|profile|legacy_path|actor_id|deduplicated|file_size)$")
# What only Core knows about a song, a playlist or the library.
CORE_ONLY = re.compile(r"\.(generation|portable|portable\..*|source_(file|version|album|track)|\w*recording_id|"
                       r"release_id|\w*core_id|occurrence_ids?)$")


def make_songs(folder, songs):
    for i, song in enumerate(songs):
        path = folder / (song[3] or "loose") / f"{i:02} song.flac"
        path.parent.mkdir(parents=True, exist_ok=True)
        tags = [part for tag, value in zip(TAGS, song) if value for part in ("-metadata", f"{tag}={value}")]
        sp.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"sine=frequency={200 + i * 30}:duration={3 + i}",
                "-ac", "2", *tags, path], check=True, timeout=30)


class Runtime:
    def __init__(self, name, root, generation):
        self.name = name
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")} | {
            "MUZAITEN_STATE_ROOT": str(root), "MUZAITEN_STORE_GENERATION": generation,
            "MUZAITEN_DEMO_SILENT_AUDIO": "1", "MUZAITEN_AUDIO_SINK": "fakesink"}
        started = self.command("runtime", "start", "--wait")
        self.peer = socket.socket(socket.AF_UNIX)
        self.peer.settimeout(20)
        self.peer.connect(started["runtime_socket"])
        self.replies = self.peer.makefile("rb")
        self.sent = 0

    def command(self, *arguments):
        result = sp.run([cli, "--json", *arguments], env=self.env, capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, (self.name, arguments, result.stdout, result.stderr)
        return json.loads(result.stdout)

    def ask(self, name, /, **args):
        self.sent += 1
        self.peer.sendall(json.dumps({"request_id": self.sent, "command": name, "args": args}).encode() + b"\n")
        while (reply := json.loads(self.replies.readline())).get("request_id") != self.sent:
            pass
        return reply

    def playlist(self, name):
        """The arguments that name a playlist, which differ between the storages."""
        found = next(p for p in self.ask("playlists-list")["playlists"] if p["name"] == name)
        return {"core_id": found["core_id"], "core_playlist_id": found["core_id"]} if found.get("core_id") \
            else {"id": found["id"], "playlist_id": found["id"]}

    def scan(self, folder, songs):
        self.ask("library-roots-add", path=str(folder), scan_enabled=True, library_enabled=True)
        self.ask("library-scan-start", force=True)
        deadline = time.monotonic() + 30
        while self.ask("library-tracks", limit=100)["total_count"] != songs or self.busy():
            assert time.monotonic() < deadline, f"The {self.name} storage did not finish its scan"
            time.sleep(0.1)

    def busy(self):
        status = self.ask("library-scan-status")
        return status["running"] or not status["idle"]

    def stop(self):
        self.peer.close()
        self.command("runtime", "stop", "--wait")


def fields(value, path=""):
    if isinstance(value, dict):
        for key, child in value.items():
            place = f"{path}.{key}"
            if VOLATILE.search(place):
                yield place, "none" if child in (None, "", 0, -1, [], {}) else "some"
            else:
                yield from fields(child, place)
    elif isinstance(value, list):
        yield f"{path}.length", len(value)
        for i, child in enumerate(value):
            yield from fields(child, f"{path}[{i}]")
    else:
        yield path, round(value, 1) if isinstance(value, float) else value


def differences(name, older, core):
    if older["ok"] != core["ok"]:
        yield ".ok", older.get("error", "done"), core.get("error", "done")
        return
    if name != "status":  # Many replies repeat the whole status.
        older, core = ({k: v for k, v in reply.items() if k != "status"} for reply in (older, core))
    older, core = dict(fields(older)), dict(fields(core))
    for place in sorted(older.keys() | core.keys()):
        a, b = older.get(place, "absent"), core.get(place, "absent")
        if a != b and not (a in ("absent", "none") and CORE_ONLY.search(place)):
            yield re.sub(r"\[\d+\]", "[]", place), a, b


def steps(song, music):
    """Each request, with arguments or a function that gives them for one runtime."""
    evening, morning, dawn = (lambda rt, name=name: rt.playlist(name) for name in ("Evening", "Morning", "Dawn"))
    add = lambda which, *songs: lambda rt: which(rt) | {"paths": [song[i] for i in songs]}
    for name in ("status", "queue", "queue-slice", "queue-history", "library-artists", "library-albums",
                 "library-roots-list", "library-scan-status", "artwork-cache-status", "playback-resume-status",
                 "playlists-list", "queue-snapshots-list", "files-roots", "history-list", "history-stats",
                 "scrobblers-status", "rating-review-list", "duplicate-copies-list", "radio-status",
                 "radio-profiles-list", "taste-profile-status", "ranking-config-get", "genre-curation-status",
                 "analysis-status", "semantic-search-status", "checkpoints-list", "search-status"):
        yield name, {}
    for order in ("title", "artist", "album", "date", "duration", "rating", "track_number", "date_added"):
        for descending in (False, True):
            yield "library-tracks", {"sort": order, "descending": descending}
    for text in ("corridor", "MOSS", "bjork", "year:2005", "rating:>3", "genre:drone"):
        yield "library-tracks", {"filter": text}
        yield "search-query", {"query": text}
        yield "search", {"query": text}
    for group in ("album_artist", "artist", "genre", "year", "folder"):
        yield "library-artists", {"group_mode": group}
        yield "library-albums", {"group_mode": group}
    for i in (2, 7, 9):
        yield "library-track-details", {"path": song[i]}
        yield "artwork-resolve", {"path": song[i]}
    yield "files-list", {"directory": str(music)}
    yield "files-list", {"directory": str(music / "Moss")}
    yield "files-list", {"mode": "system", "directory": str(music / "Moss")}

    yield "rate", {"path": song[3], "rating": 60}
    yield "rate", {"path": song[7], "rating": 80}
    yield "prefer", {"path": song[3], "preference": "like"}
    yield "rate-album", {"album_title": "Moss", "album_artist": "The Quiet Ferns", "rating": 80}
    yield "track-flags-set", {"path": song[4], "never_radio": True}
    yield "track-flags-get", {"path": song[4]}
    yield "library-tracks", {"sort": "title"}
    yield "library-tracks", {"sort": "rating"}
    yield "search-query", {"query": "rating:>3"}
    yield "library-albums", {}

    yield "playlist-create", {"name": "Evening"}
    yield "playlist-create", {"name": "Morning"}
    yield "playlist-create", {"name": "Morning"}
    yield "playlist-create", {"name": ""}
    yield "playlist-add-items", add(evening, 0, 3, 0)
    yield "playlist-add-items", add(morning, 1, 2, 1, 5)
    yield "playlist-tracks", morning
    yield "playlist-rename", lambda rt: morning(rt) | {"name": "Dawn"}
    yield "playlist-remove-duplicates", dawn
    yield "playlist-undo", dawn
    yield "playlist-redo", dawn
    yield "playlist-tracks", dawn
    yield "playlist-play", dawn
    yield "queue", {}
    yield "queue-append", {"paths": [song[7], song[8]]}
    yield "queue-play-next", {"paths": [song[6]]}
    yield "queue-remove", {"index": 2}
    yield "queue-move", {"from": 0, "to": 2}
    yield "queue-undo", {}
    yield "queue-undo", {}
    yield "queue-redo", {}
    yield "queue", {}
    yield "queue-playlist-diff", {}
    yield "queue-snapshot-save-as", {"name": "Kept"}
    yield "queue-snapshots-list", {}
    yield "queue-clear", {}
    yield "queue-undo", {}
    yield "repeat", {"mode": "all"}
    yield "pause", {}
    yield "stop", {}
    yield "status", {}
    yield "playlist-delete", dawn
    yield "playlists-list", {}
    yield "genre-curation-set", {"alias": "folk", "canonical": "acoustic"}
    yield "genre-curation-status", {}
    yield "library-artists", {"group_mode": "genre"}
    yield "library-remove-missing", {}


def convert(root, workspace, seed):
    """Core profiles come from the reviewed conversion of an older one."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("MUZAITEN_")} | {
        "MUZAITEN_STATE_ROOT": str(root), "MUZAITEN_STORE_GENERATION": "legacy"}

    def bridge(verb, *arguments):
        result = sp.run([cli, "--json", "legacy-bridge", verb, *arguments], env=env, capture_output=True, text=True, timeout=60)
        assert result.returncode == 0, (verb, result.stdout, result.stderr)
        return json.loads(result.stdout)

    source = bridge("inspect")["source_digest"]
    prepared = bridge("prepare", workspace, "parity", source, "--media-root", seed)["preparation_digest"]
    bridge("confirm", workspace, "parity", source, prepared, "--prior", "legacy", "--media-root", seed)


def main():
    found, alike, total, runtimes = {}, 0, 0, []
    with tempfile.TemporaryDirectory(prefix="storage-parity-") as scratch:
        scratch = Path(scratch)
        music, seed, workspace = scratch / "music", scratch / "seed", scratch / "workspace"
        make_songs(music, SONGS)
        make_songs(seed, SONGS[:1])
        workspace.mkdir(mode=0o700)
        # An empty library cannot be converted, so both start with one song from a folder that is then removed.
        for name in ("older", "core"):
            first = Runtime(name, scratch / name, "legacy")
            first.scan(seed, 1)
            first.stop()
        convert(scratch / "core", workspace, seed)
        try:
            for name, generation in (("older", "legacy"), ("core", "selected")):
                runtime = Runtime(name, scratch / name, generation)
                runtimes.append(runtime)
                runtime.ask("library-roots-remove", path=str(seed))
                (seed / "Low Tides/00 song.flac").unlink(missing_ok=True)
                runtime.scan(music, len(SONGS))
            older, core = runtimes
            song = sorted((t["path"] for t in older.ask("library-tracks", limit=100)["tracks"]), key=lambda p: Path(p).name)
            for name, args in steps(song, music):
                replies = [rt.ask(name, **(args(rt) if callable(args) else args)) for rt in runtimes]
                time.sleep(0.3 if name in ("rate", "rate-album", "playlist-play", "genre-curation-set") else 0)
                shown = {} if callable(args) else {k: str(v).replace(str(scratch), "") for k, v in args.items()}
                differing = list(differences(name, *replies))
                total += 1
                alike += not differing
                for place, a, b in differing:
                    found.setdefault(f"{name} {place}", (shown, str(a).replace(str(scratch), ""), str(b).replace(str(scratch), "")))
        finally:
            for runtime in runtimes:
                runtime.stop()

    reasons = {reason: [re.compile(p) for p in patterns] for reason, patterns in KNOWN.items()}
    explained = {key: next((r for r, ps in reasons.items() if any(p.fullmatch(key) for p in ps)), None) for key in found}
    if "--list" in sys.argv:
        for key, (args, a, b) in found.items():
            print(f"{explained[key] or 'NEW'}: {key} {args or ''}: older {a[:80]!r}, core {b[:80]!r}")
    problems = [f"New difference: {key} {found[key][0] or ''}: older {found[key][1][:80]!r}, core {found[key][2][:80]!r}"
                for key, reason in explained.items() if reason is None]
    problems += [f"Good: nothing matches {p.pattern!r} any more. Take it out of {reason!r}"
                 for reason, patterns in reasons.items() for p in patterns if not any(p.fullmatch(key) for key in found)]
    if problems:
        sys.exit("\n".join(problems))
    print(f"PASS {alike} of {total} requests are answered alike, the others differ in {len(found)} known fields")


main()
