#!/usr/bin/env python3
"""Synthetic offline Muzaiten protocol-v1 fixture for playlists.write and radio capabilities."""

import argparse
import json
import sys


def emit(msg: dict) -> None:
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()


class PlaylistsRadioFixture:
    def __init__(self, ext_id: str, version: str):
        self.ext_id = ext_id
        self.version = version
        self.granted = set()
        self.playlists = {
            "pl-1": {
                "title": "Synthetic Favorites",
                "editable": True,
                "revision": "rev-1",
                "items": [
                    {"item": "vid-a", "occurrence_key": "set-1", "title": "Track A", "artist": "Artist 1", "duration_ms": 180000},
                    {"item": "vid-b", "occurrence_key": "set-2", "title": "Track B", "artist": "Artist 2", "duration_ms": 200000},
                    {"item": "vid-a", "occurrence_key": "set-3", "title": "Track A", "artist": "Artist 1", "duration_ms": 180000},
                ],
            }
        }
        self.rev_counter = 1
        self.occ_counter = 3
        self.feedback = {}
        self.radio_sessions = {}

    def reply_ok(self, req_id: int, result: dict) -> None:
        emit({"type": "reply", "id": req_id, "result": result})

    def reply_err(self, req_id: int, code: str, message: str = "") -> None:
        err = {"code": code}
        if message:
            err["message"] = message
        emit({"type": "reply", "id": req_id, "error": err})

    def handle_request(self, msg: dict) -> None:
        req_id = msg["id"]
        method = msg.get("method", "")
        params = msg.get("params") or {}

        if method == "playlists.list":
            rows = [
                {
                    "id": pid,
                    "title": pl["title"],
                    "item_count": len(pl["items"]),
                    "editable": pl["editable"],
                    "revision": pl["revision"],
                }
                for pid, pl in self.playlists.items()
            ]
            self.reply_ok(req_id, {"playlists": rows, "next": None})
            return

        if method == "playlists.read":
            pid = params.get("playlist_id", "")
            pl = self.playlists.get(pid)
            if not pl:
                self.reply_err(req_id, "playlist_not_found", "Playlist not found")
                return
            self.reply_ok(req_id, {
                "playlist_id": pid,
                "title": pl["title"],
                "revision": pl["revision"],
                "editable": pl["editable"],
                "items": pl["items"],
                "next": None,
            })
            return

        if method == "playlists.apply_diff":
            ops = params.get("ops") or []
            pid = params.get("playlist_id", "")
            expected_rev = params.get("expected_revision", "")
            if ops and ops[0].get("op") == "create":
                new_pid = f"pl-{len(self.playlists) + 1}"
                self.rev_counter += 1
                items = []
                for raw_item in ops[0].get("items") or []:
                    self.occ_counter += 1
                    items.append({
                        "item": raw_item,
                        "occurrence_key": f"set-{self.occ_counter}",
                        "title": f"Track {raw_item}",
                        "artist": "Artist",
                        "duration_ms": 180000,
                    })
                rev = f"rev-{self.rev_counter}"
                self.playlists[new_pid] = {
                    "title": ops[0].get("title", "Untitled"),
                    "editable": True,
                    "revision": rev,
                    "items": items,
                }
                self.reply_ok(req_id, {
                    "playlist_id": new_pid,
                    "revision": rev,
                    "occurrence_keys": [{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items],
                })
                return

            pl = self.playlists.get(pid)
            if not pl:
                self.reply_err(req_id, "playlist_not_found", "Playlist not found")
                return
            if expected_rev and expected_rev != pl["revision"]:
                self.reply_err(req_id, "revision_conflict", "Remote playlist revision diverged")
                return

            items = list(pl["items"])
            for op in ops:
                kind = op.get("op")
                if kind == "rename":
                    pl["title"] = op.get("title", pl["title"])
                elif kind == "add":
                    self.occ_counter += 1
                    item_id = op["item"]
                    items.append({
                        "item": item_id,
                        "occurrence_key": f"set-{self.occ_counter}",
                        "title": f"Track {item_id}",
                        "artist": "Artist",
                        "duration_ms": 180000,
                    })
                elif kind == "remove":
                    occ = op.get("occurrence_key", "")
                    items = [it for it in items if it["occurrence_key"] != occ]
                elif kind == "move_before":
                    occ = op.get("occurrence_key", "")
                    before = op.get("before_occurrence_key", "")
                    moving = [it for it in items if it["occurrence_key"] == occ]
                    rest = [it for it in items if it["occurrence_key"] != occ]
                    if moving:
                        if not before:
                            rest.extend(moving)
                        else:
                            idx = next((i for i, it in enumerate(rest) if it["occurrence_key"] == before), len(rest))
                            rest[idx:idx] = moving
                        items = rest

            self.rev_counter += 1
            pl["items"] = items
            pl["revision"] = f"rev-{self.rev_counter}"
            self.reply_ok(req_id, {
                "playlist_id": pid,
                "revision": pl["revision"],
                "occurrence_keys": [{"item": it["item"], "occurrence_key": it["occurrence_key"]} for it in items],
            })
            return

        if method == "track.feedback":
            item = params.get("item", "")
            fb = params.get("feedback", "")
            self.feedback[item] = fb
            self.reply_ok(req_id, {"item": item, "feedback": fb})
            return

        if method == "radio.start":
            seed = params.get("seed") or {}
            kind = seed.get("kind", "item")
            chip = params.get("chip", "all")
            session_id = f"radio-{len(self.radio_sessions) + 1}"
            seed_label = seed.get("id") if kind != "track" else (seed.get("track") or {}).get("title", "Track")
            self.radio_sessions[session_id] = {"seed": seed_label, "chip": chip}
            self.reply_ok(req_id, {
                "session_id": session_id,
                "title": f"Radio: {seed_label}",
                "tracks": [
                    {"item": "rad-1", "title": "Seed Hit 1", "artist": "Artist A", "duration_ms": 210000},
                    {"item": "rad-2", "title": "Seed Hit 2", "artist": "Artist B", "duration_ms": 195000},
                ],
                "chips": [
                    {"id": "all", "label": "All", "active": chip == "all"},
                    {"id": "familiar", "label": "Familiar", "active": chip == "familiar"},
                    {"id": "discover", "label": "Discover", "active": chip == "discover"},
                ],
                "next_cursor": "cursor-2",
            })
            return

        if method == "radio.next":
            sid = params.get("session_id", "")
            if sid not in self.radio_sessions:
                self.reply_err(req_id, "unknown_session", "Unknown radio session")
                return
            self.reply_ok(req_id, {
                "session_id": sid,
                "tracks": [
                    {"item": "rad-3", "title": "Continuation 3", "artist": "Artist C", "duration_ms": 220000},
                ],
                "next_cursor": None,
            })
            return

        if method == "radio.tune":
            sid = params.get("session_id", "")
            chip = params.get("chip", "all")
            if sid not in self.radio_sessions:
                self.reply_err(req_id, "unknown_session", "Unknown radio session")
                return
            self.radio_sessions[sid]["chip"] = chip
            self.reply_ok(req_id, {
                "session_id": sid,
                "title": f"Radio ({chip})",
                "tracks": [
                    {"item": f"tuned-{chip}-1", "title": f"Tuned {chip} 1", "artist": "Artist D", "duration_ms": 180000},
                ],
                "chips": [
                    {"id": "all", "label": "All", "active": chip == "all"},
                    {"id": "familiar", "label": "Familiar", "active": chip == "familiar"},
                    {"id": "discover", "label": "Discover", "active": chip == "discover"},
                ],
                "next_cursor": f"cursor-{chip}-2",
            })
            return

        self.reply_err(req_id, "unavailable", f"Unsupported method: {method}")

    def run(self) -> int:
        for raw in sys.stdin:
            line = raw.strip()
            if not line:
                continue
            msg = json.loads(line)
            mtype = msg.get("type")
            if mtype == "hello":
                granted = msg.get("granted") or []
                self.granted = set(granted)
                emit({
                    "type": "hello",
                    "protocol_version": 1,
                    "extension": {"id": self.ext_id, "version": self.version},
                    "capabilities": granted,
                })
                emit({"type": "notify", "name": "status", "data": {"state": "ready"}})
            elif mtype == "request":
                self.handle_request(msg)
        return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--id", required=True)
    parser.add_argument("--version", default="1.0")
    args = parser.parse_args()
    return PlaylistsRadioFixture(args.id, args.version).run()


if __name__ == "__main__":
    raise SystemExit(main())
