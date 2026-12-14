"""Test-only legacy bridge and verified private draft-5 specimen."""

import argparse
from collections import defaultdict
from contextlib import ExitStack
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
from urllib.parse import unquote, urlsplit
from uuid import UUID

sys.path.insert(0, str(Path(__file__).resolve().parent))
from bucket import qualify
from capture import capture, open_copies, private_directory, require
from ratings import reconstruct, sqlite_utc

ALPHABET = "0123456789abcdefghjkmnpqrstvwxyz"
MEDIA_ROOT = Path("/synthetic-media")
ORDER = ("recording", "file", "history", "listen", "evidence", "link", "annotation")


def twin(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":"))


def canonical_bytes(value):
    return json.dumps(value, ensure_ascii=False, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()


def content_key(value):
    return sha256(canonical_bytes(value)).hexdigest()


def invoke(binary, *args, data=None):
    result = subprocess.run([binary, *args], input=data, capture_output=True, timeout=25)
    require(result.returncode == 0, result.stderr.decode().strip() or f"{binary.name} failed")
    return result.stdout


def typed(prefix, number):
    return prefix + "_" + "".join(ALPHABET[(number >> shift) & 31] for shift in range(125, -1, -5))


def local_file(value):
    uri = urlsplit(value)
    if uri.scheme:
        require(uri.scheme == "file" and not (uri.netloc or uri.query or uri.fragment),
                f"unsupported path/URI: {value}")
        value = unquote(uri.path, errors="strict")
    path = Path(value)
    require(path.is_absolute() and ".." not in path.parts and MEDIA_ROOT in path.parents,
            f"out-of-scope path: {value}")
    return path


def local_path(value):
    return local_file(value).as_uri()


def captured_media(media, value):
    path = media / local_file(value).relative_to(MEDIA_ROOT)
    require(path.is_file(), f"missing captured media: {value}")
    return path


def rows(db, query):
    return list(db.execute(query))


class Bundle:
    def __init__(self, lineage):
        self.seed = UUID(lineage)
        require(self.seed.version == 7, "expected synthetic lineage")
        self.origin = self.identity("origin", "bridge")
        self.listener = self.identity("listener", "legacy-owner")
        self.evidence_counts = defaultdict(int)
        self.records = defaultdict(list)
        self.sections = {}
        self.paths = {}

    def identity(self, prefix, key):
        entropy = int.from_bytes(sha256(twin([prefix, key]).encode() + self.seed.bytes).digest()[:10], "big")
        timestamp = self.seed.int >> 80
        bits = timestamp << 80 | 7 << 76 | (entropy >> 64 & 0xFFF) << 64 | 2 << 62 | (entropy & ((1 << 62) - 1))
        return typed(prefix, bits)

    def add(self, record_kind, key, **body):
        if record_kind in ("link", "annotation"):
            key = [key, content_key(body)]
        identifier = self.identity(record_kind, key)
        self.records[record_kind].append(dict(id=identifier, **body))
        return identifier

    def evidence(self, subject, kind, value, *, at=0):
        reading = content_key([subject, kind, at, value])
        occurrence = self.evidence_counts[reading]
        self.evidence_counts[reading] += 1
        return self.add("evidence", [reading, occurrence], subject=subject, kind=kind, value=value,
                        origin=self.origin, at=at, method="native-bridge", attribution={}, **{"class": "private"})

    def link(self, source, target, relation, state):
        return self.add("link", [relation, source, target], to=target, relation=relation, state=state, at=0,
                        origin=self.origin, supersedes=[], rule="org.muzaiten.legacy-bridge/1", **{"from": source})

    def rating(self, subject, key, value, at, parents=(), *, edit=False):
        body = {"listener": self.listener, "subject": subject, "kind": "rating/1", "at": at,
                "origin": self.origin, "supersedes": list(parents), "state": "set" if value is not None else "cleared"}
        if value is not None:
            body["value"] = value
        if edit:
            body["edit"] = self.identity("edit", [key, subject, at, value])
        return self.add("annotation", key, **body)

    def track(self, row, captured):
        path = row["path"]
        uri = local_path(path)
        require(uri not in self.paths, f"ambiguous path/URI assignment: {path}")
        name = row["title"] or row["filename"]
        duration = row["duration_ms"]
        recording = self.add("recording", uri, title=name, **({"duration_ms": duration} if duration else {}))
        file = self.add("file", uri, locator=uri, size=row["file_size"], mtime=row["file_mtime"],
                        format={"org.muzaiten.codec": row["codec"] or "unknown"})
        self.paths[uri] = {"recording": recording, "file": file}
        self.link(file, recording, "file-of", "accepted")
        self.evidence(recording, "org.muzaiten.library-row/1",
                      {"table": "library.tracks", "columns": dict(row) | captured})
        if row["rating_0_100"] is not None:
            self.evidence(recording, "org.muzaiten.tag-rating/1",
                          {"rating": row["rating_0_100"], "source": row["rating_source"]})
        if row["musicbrainz_recording_id"]:
            self.link(recording, "musicbrainz-recording:" + row["musicbrainz_recording_id"],
                      "identified-by", "candidate")

    def lookup(self, path):
        uri = local_path(path)
        require(uri in self.paths, f"unassigned legacy path: {path}")
        return self.paths[uri]

    def subject(self, path):
        return self.lookup(path)["recording"]

    def file(self, path):
        return self.lookup(path)["file"]

    def section(self, key, kind, items, **fields):
        identifier = self.identity("playlist", key)
        require(identifier not in self.sections, "duplicate section identity")
        revision = self.identity("revision", [key, content_key([kind, fields, items])])
        section = {"playlist": identifier, "revision": revision, "kind": kind, **fields}
        self.sections[identifier] = [{"section": section}, *({'occurrence': item} for item in items)]
        return identifier

    def occurrence(self, key, path, display, status="resolved", *, legacy_table=None, legacy_row=None,
                   comment=None, comment_at=0):
        occ_id = self.identity("occurrence", key)
        body = {"id": occ_id, "display": display, "status": status, "recording": None}
        if path and status == "resolved":
            body.update(recording=self.subject(path), bound_to=self.file(path))
        if path or legacy_row is not None:
            columns = dict(legacy_row) if legacy_row is not None else {}
            if path and "path" not in columns:
                columns["path"] = path
            self.evidence(occ_id, "org.muzaiten.library-row/1",
                          {"table": legacy_table or "legacy.occurrence", "columns": columns})
        if comment:
            self.add("annotation", ["comment", key], listener=self.listener, subject=occ_id,
                     kind="comment/1", state="set", value=comment, origin=self.origin,
                     supersedes=[], at=comment_at)
        return body

    def document(self):
        header = {"format": "mlb", "draft": 6, "version": 1, "profile": "private", "origin": self.origin,
                  "inventory": {"listeners": [self.listener], "collections": [],
                                "histories": sorted(row["id"] for row in self.records["history"]),
                                "playlists": sorted(self.sections)},
                  "coverage": {"current_state": "partial", "causal_history": "partial"},
                  "omissions": [{"kind": "other"}]}
        digest = sha256(canonical_bytes(header))
        for record in self.body_records():
            digest.update(b"\n")
            digest.update(canonical_bytes(record))
        header["generation"] = self.identity("generation", digest.hexdigest())
        yield {"header": header}
        yield from self.body_records()

    def body_records(self):
        for kind in ORDER:
            for row in sorted(self.records[kind], key=lambda item: item["id"]):
                yield {kind: row}
        for playlist in sorted(self.sections):
            yield from self.sections[playlist]


def by_path(db, table, builder, order="track_path"):
    grouped = defaultdict(list)
    for row in rows(db, f"SELECT * FROM {table} ORDER BY {order}"):
        uri = local_path(row["track_path"])
        builder.lookup(uri)
        grouped[uri].append(row)
    return grouped


def singleton(grouped, uri):
    values = grouped.get(uri, [])
    require(len(values) <= 1, "duplicate mutable legacy rows")
    return values[0] if values else None


def map_library(builder, library, history, observations, media, native):
    tracks = rows(library, "SELECT * FROM tracks ORDER BY path")
    require(bool(tracks), "synthetic library is empty")
    buckets = defaultdict(list)
    releases = {row["id"]: row["musicbrainz_release_group_id"] for row in
                rows(library, "SELECT id,musicbrainz_release_group_id FROM albums")}
    for track in tracks:
        path = media / local_file(track["path"]).relative_to(MEDIA_ROOT)
        tags = json.loads(invoke(native, "tags", path)) if path.is_file() and not track["scan_error"] else {}
        if track["musicbrainz_recording_id"]:
            require(tags.get("MUSICBRAINZ_TRACKID") == track["musicbrainz_recording_id"],
                    "synthetic on-disk MBID differs from captured scan")
        builder.track(track, {"genre_tags": tags.get("GENRE", []), "media_tags": tags.get("MEDIA", []),
                              "musicbrainz_release_group_id": releases.get(track["album_id"])})
        if track["musicbrainz_recording_id"]:
            key = "musicbrainz-recording:" + track["musicbrainz_recording_id"]
            buckets[key].append({"id": builder.subject(track["path"]), "key": key,
                                 "duration_ms": track["duration_ms"]})
    candidates = {key: qualify(copies, ()) for key, copies in sorted(buckets.items())}
    for key, decision in candidates.items():
        builder.evidence(decision["members"][0], "org.muzaiten.mbid-bucket/1",
                         {"key": key, "members": decision["members"], "reasons": decision["reasons"]})
    actual = {local_path(track["path"]): track for track in tracks}
    events = by_path(history, "rating_events", builder, "id")
    current = by_path(library, "user_track_ratings", builder)
    pending = by_path(library, "pending_track_rating_writes", builder)
    flags = by_path(library, "user_track_flags", builder)
    tags = {}
    for path, tag in observations.items():
        uri = local_path(path)
        builder.lookup(uri)
        require(uri not in tags and set(tag) <= {"text", "scale", "key", "completion"},
                "ambiguous raw observation")
        props = json.loads(invoke(native, "tags", captured_media(media, path)))
        require(props.get(tag["key"]) == tag["text"], "synthetic raw rating differs from captured tag")
        tags[uri] = tag

    report = {}
    for uri, track in sorted(actual.items()):
        report[uri] = reconstruct(builder, uri, track, events.get(uri, []), singleton(current, uri),
                                  singleton(pending, uri), tags.get(uri))
        flag = singleton(flags, uri)
        if flag:
            for column, subject in (("never_radio", builder.subject(uri)), ("no_learn", builder.subject(uri))):
                builder.add("annotation", [column, uri], listener=builder.listener, subject=subject,
                            kind="org.muzaiten." + column.replace("_", "-") + "/1", state="set",
                            value=bool(flag[column]), origin=builder.origin, supersedes=[],
                            at=sqlite_utc(flag["updated_at"]), **{"class": "personal"})
            builder.evidence(builder.subject(uri), "org.muzaiten.library-row/1",
                             {"table": "library.user_track_flags", "columns": dict(flag)})
    for row in rows(library, "SELECT * FROM content_group_pins ORDER BY content_group_id"):
        subject = builder.file(row["pinned_path"])
        builder.add("annotation", ["content-pin", row["content_group_id"]], listener=builder.listener,
                    subject=subject, kind="org.muzaiten.content-pin/1", state="set", value=True,
                    origin=builder.origin, supersedes=[], at=sqlite_utc(row["updated_at"]), **{"class": "personal"})
        builder.evidence(subject, "org.muzaiten.library-row/1",
                         {"table": "library.content_group_pins", "columns": dict(row)})
    return report, candidates


def map_playlists(builder, playlists):
    result = {}
    for record in rows(playlists, "SELECT * FROM playlists ORDER BY id"):
        key = record["id"]
        found = playlists.execute("SELECT * FROM playlist_items WHERE playlist_id=? ORDER BY ordinal", (key,))
        items = []
        previous = None
        for row in found:
            ordinal = row["ordinal"]
            require(previous is None or ordinal > previous, "duplicate playlist ordinal")
            previous = ordinal
            display = {field: row[field + "_snapshot"] for field in ("title", "artist", "album")
                       if row[field + "_snapshot"] is not None}
            display["duration_ms"] = row["duration_ms"]
            status = {"matched": "resolved", "approximate": "resolved", "missing": "missing",
                      "pending": "unresolved", "multi": "unresolved"}.get(row["status"])
            require(status is not None and (status != "resolved" or row["track_path"]), "unsupported playlist item")
            comment_at = row["modified_at"] or row["added_at"] or 0
            items.append(builder.occurrence(["playlist", row["id"]], row["track_path"], display, status,
                                            legacy_table="playlists.playlist_items", legacy_row=dict(row),
                                            comment=row["comment"],
                                            comment_at=int(comment_at) * 1000 if comment_at else 0))
        result[key] = builder.section(["playlist", key], "playlist", items, name=record["name"],
                                      description=record["comment"])
    return result


def map_state(builder, state, playlists):
    selected = {row["key"]: json.loads(row["value"]) for row in rows(
        state, "SELECT key,value FROM settings WHERE key IN ('queue.state','queue.cursor','queue.snapshots')")}
    root = selected.get("queue.state")
    require(root is not None or "queue.cursor" not in selected, "cursor without a queue")
    sources = []
    if root:
        cursor = selected.get("queue.cursor", {})
        if not root["queueId"] or cursor.get("queueId") != root["queueId"]:
            cursor = root
        sources.append(("current", root, cursor, "queueId", "queueSourcePlaylistId"))
    snapshots = selected.get("queue.snapshots", {})
    require(set(snapshots) <= {"saved", "backlog", "radioBacklog", "previous"}, "unknown queue collection")
    for category, values in sorted(snapshots.items()):
        if category == "previous":
            values = [values] if values else []
        for snapshot in values:
            sources.append((category, snapshot, snapshot, "id", "sourcePlaylistId"))

    local_supplier_keys = {
        "accountDisplayExtension", "accountDisplayAccount",
        "account_display_extension", "account_display_account",
    }
    for category, queue, cursor, identity, source in sources:
        key = [category, queue[identity], queue.get("savedAt"), queue.get("name")]
        items = [builder.occurrence(["queue", key, i, local_path(track["path"])], track["path"],
                                    {"title": track["title"]} if "title" in track else {},
                                    legacy_table="state.queue",
                                    legacy_row={k: v for k, v in track.items() if k not in local_supplier_keys})
                 for i, track in enumerate(queue["tracks"])]
        index, next_index = cursor.get("index", -1), cursor.get("playNextInsertIndex", cursor.get("index", -1) + 1)
        require(-1 <= index < len(items) and 0 <= next_index <= len(items), "queue cursor outside carried order")
        playlist = int(queue.get(source, 0))
        require(not playlist or playlist in playlists, "unassigned queue source playlist")
        value = {"legacy_id": queue[identity], "category": category, "index": index,
                 "play_next_insert_index": next_index, "source_playlist": playlists.get(playlist)}
        builder.section(["queue", key], "queue", items, name=queue.get("name"),
                        extensions={"org.muzaiten.legacy-queue": value})


def map_history(builder, history):
    result = {}
    for table, time in (("listens", "listened_at"), ("play_events", "started_at")):
        source_rows = rows(history, f"SELECT * FROM {table} ORDER BY id")
        if not source_rows:
            continue
        stream = builder.add("history", table, listener=builder.listener, kind="bridge")
        for row in source_rows:
            path = row["path" if table == "listens" else "track_path"]
            source = builder.lookup(path) if path else None
            at = {"utc": row[time] * 1000, "precision": "second", "anchor": "start"}
            fields = {}
            if source:
                fields.update(recording=source["recording"], source={"file": source["file"]})
            if table == "listens":
                fields["display"] = {key: row[key] for key in ("title", "artist", "album", "duration_ms")
                                     if row[key] is not None}
            listen = builder.add("listen", [table, row["id"]], history=stream, origin=builder.origin,
                                 witness="bridge", at=at, **fields)
            residue = dict(row)
            if table == "play_events":
                previous = row["previous_track_path"]
                value = {"start": at["utc"], "rendered_ms": row["played_ms"], "end_reason": row["outcome"],
                         "user_initiated": bool(row["user_initiated"]), "source": row["source"],
                         "session": row["session_id"]}
                if row["ended_at"] is not None:
                    value["end"] = row["ended_at"] * 1000
                if previous:
                    value["previous"] = builder.subject(previous)
                builder.evidence(listen, "playback/1", value, at=at["utc"])
                # Binary SQLite floats retain their exact textual round trip.
                if residue["completion"] is not None:
                    residue["completion"] = repr(residue["completion"])
            else:
                result[row["id"]] = listen
                for operational in ("owed_lastfm", "sent_lastfm", "owed_listenbrainz", "sent_listenbrainz"):
                    del residue[operational]
            builder.evidence(listen, "org.muzaiten.native-row/1",
                             {"table": table, "rowid": row["id"], "columns": residue}, at=at["utc"])
    return result


def map_imported_history(builder, history):
    streams = {}
    summary = {"keyed_rows": 0, "unkeyed_rows": 0, "aggregate_rows": 0}

    def stream(key, kind):
        if key not in streams:
            streams[key] = builder.add("history", list(key), listener=builder.listener, kind=kind)
        return streams[key]

    def matched(path):
        return builder.paths.get(local_path(path)) if path else None

    for row in rows(history, "SELECT * FROM imported_listens ORDER BY id"):
        columns = dict(row)
        source = row["source"]
        account = columns.get("provider_account")
        coordinate = columns.get("provider_row")
        if account is not None and coordinate is not None:
            lineage = stream(("provider-import", source, account), "imported")
            key = ["provider-import", source, account, coordinate]
            witness = "provider-row"
            summary["keyed_rows"] += 1
        else:
            lineage = stream(("legacy-import", source), "bridge")
            key = ["imported_listens", row["id"]]
            witness = "bridge"
            summary["unkeyed_rows"] += 1
            for field in ("provider_account", "provider_row", "provider_evidence"):
                if columns.get(field) is None:
                    columns.pop(field, None)
        if columns.get("provider_evidence") is not None:
            columns["provider_evidence"] = {"$bytes": columns["provider_evidence"].hex()}
        utc = row["listened_at"] * 1000
        display = {name: row[name] for name in ("title", "artist", "album") if row[name] is not None}
        source_file = matched(row["matched_track_path"])
        fields = {"recording": source_file["recording"]} if source_file else {}
        listen = builder.add("listen", key, history=lineage, origin=builder.origin, witness=witness,
                             at={"utc": utc, "precision": "second", "anchor": "start"}, display=display, **fields)
        builder.evidence(listen, "org.muzaiten.native-row/1",
                         {"table": "imported_listens", "rowid": row["id"], "columns": columns}, at=utc)

    for row in rows(history, "SELECT * FROM playcount_baselines ORDER BY source, artist, title"):
        lineage = stream(("legacy-aggregate", row["source"]), "bridge")
        utc = row["synced_at"] * 1000
        value = {"source": row["source"], "artist": row["artist"], "title": row["title"],
                 "count": row["count"], "synced_at": utc}
        if row["mb_recording_id"]:
            value["recording_mbid"] = row["mb_recording_id"]
        source_file = matched(row["matched_track_path"])
        if source_file:
            value["recording"] = source_file["recording"]
        builder.evidence(lineage, "aggregate-count/1", value, at=utc)
        summary["aggregate_rows"] += 1
    return summary


def delivery_preview(library, history, listens):
    optional = library.execute("SELECT 1 FROM sqlite_schema WHERE type='table' AND name='scrobbler_session_routes'").fetchone()
    routes = {row["id"]: row["backend"] for row in rows(library, "SELECT * FROM scrobbler_session_routes")} if optional else {}
    route_modes = {"keyring": "protected-slot", "passphrase": "protected-slot",
                   "session-memory": "session-only-restart", "disconnected": "disconnected"}
    require(all(backend in route_modes for backend in routes.values()), "unknown private route")
    marked = history.execute("SELECT value FROM meta WHERE key='deliveriesMigratedFromLegacyFlags'").fetchone()
    require(not marked or marked[0] == "1", "unknown delivery migration marker")
    owed = {}
    if not marked:
        for row in rows(history, "SELECT * FROM listens ORDER BY id"):
            for destination in ("lastfm", "listenbrainz"):
                if row[f"owed_{destination}"]:
                    owed[(row["id"], destination)] = bool(row[f"sent_{destination}"])
    for row in rows(history, "SELECT * FROM listen_deliveries ORDER BY listen_id,destination_id"):
        owed[(row["listen_id"], row["destination_id"])] = bool(row["sent"])
    require(all(row in listens for row, _ in owed), "delivery refers to missing listen")
    def route_mode(destination):
        if destination in routes:
            return route_modes[routes[destination]]
        key = {"lastfm": "lastfm.sessionKey", "listenbrainz": "listenbrainz.token"}.get(
            destination, f"scrobble.destination.{destination}.token")
        present = library.execute("SELECT 1 FROM app_settings WHERE key=? AND value<>''", (key,)).fetchone()
        return "legacy-route" if present else "needs-local-credential"

    return {"route_table_present": bool(optional), "legacy_flags_migrated": bool(marked), "rows": [
        {"listen": listens[row], "target": destination, "legacy_marked_sent": sent,
         "same_installation": "legacy-marked" if sent else route_mode(destination),
         "portable": "deferred"} for (row, destination), sent in sorted(owed.items())]}


def convert(args):
    require(all(p == p.resolve() for p in (args.source, args.work, args.output)),
            "source, copy and output must use direct absolute paths")
    require(all(args.work != p and args.work not in p.parents and p not in args.work.parents
                for p in (args.source, args.output)), "source, copy and output must be distinct")
    require(args.source not in args.output.parents, "output inside source")
    private_directory(args.output.parent)
    private_directory(args.work.parent)
    require(not os.path.lexists(args.output), "output already exists")
    lineage, files = capture(args.source, args.work)
    with ExitStack() as stack:
        library, playlists, history, state = open_copies(stack, args.work)
        builder = Bundle(lineage)
        raw_observations = json.loads((args.work / "observations.json").read_text())
        ratings, candidates = map_library(builder, library, history, raw_observations,
                                           args.work / "media", args.native)
        playlist_ids = map_playlists(builder, playlists)
        map_state(builder, state, playlist_ids)
        listens = map_history(builder, history)
        imported_history = map_imported_history(builder, history)
        delivery = delivery_preview(library, history, listens)
    staged = args.work / "sealed.mlb"
    document = "".join(twin(record) + "\n" for record in builder.document()).encode()
    with staged.open("xb") as output:
        output.write(invoke(args.native, "seal", data=document))
    checked = json.loads(invoke(args.reader, "--profile", "muzaiten", staged))
    require(checked["format"] == "mlb" and not checked["diagnostics"], "bundle contains malformed claims")
    digest = sha256(staged.read_bytes()).hexdigest()
    os.link(staged, args.output)
    staged.unlink()
    return {"source": files, "ratings": ratings, "identities": builder.paths, "mbid_candidates": candidates,
            "delivery": delivery, "imported_history": imported_history,
            "digest": digest}


def restore(args):
    require(args.target == args.target.resolve(), "restore target must use a direct absolute path")
    private_directory(args.target.parent)
    require(not os.path.lexists(args.target), "restore target already exists")
    require(args.bundle.is_file() and not args.bundle.is_symlink(), "expected a bundle file")
    args.target.mkdir(mode=0o700)
    try:
        # Pin the input bytes before asking the native strict reader and
        # coordinator to admit their respective parts of the same cut.
        carrier = args.target / "specimen.mlb"
        data = args.bundle.read_bytes()
        carrier.write_bytes(data)
        result = json.loads(invoke(args.native, "restore", args.target, carrier))
        provenance = {"generation": result["generation"], "bundle_sha256": sha256(data).hexdigest(),
                      "source_generation": result["source_generation"], "core_history": "admitted",
                      "playlist_queue": "carrier-only", "annotation_context": "carrier-only",
                      "operational_routes": "deferred"}
        (args.target / "provenance.json").write_text(twin(provenance) + "\n")
    except Exception:
        shutil.rmtree(args.target)
        raise
    return provenance


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser()
    parser.add_argument("--native", type=Path, required=True)
    sub = parser.add_subparsers(dest="command", required=True)
    convert_parser = sub.add_parser("convert")
    convert_parser.add_argument("--reader", type=Path, required=True)
    for name in ("source", "work", "output"):
        convert_parser.add_argument(name, type=Path)
    restore_parser = sub.add_parser("restore")
    for name in ("bundle", "target"):
        restore_parser.add_argument(name, type=Path)
    sub.add_parser("bucket")
    args = parser.parse_args()
    commands = {"convert": convert, "restore": restore, "bucket": lambda _: qualify(**json.load(sys.stdin))}
    print(twin(commands[args.command](args)))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, sqlite3.Error) as error:
        sys.exit(str(error))
