"""Drive the proposed service protocol over the fixture's actual JSONL pipes."""

import json
import hashlib
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest
from contextlib import closing


FIXTURE = Path(__file__).parent / "fixtures/extension_fixture.py"
CONTEXT = {"connection": "first-account", "generation": 3}


def exchange(messages, grants=("catalogue", "auth.interaction"), fault=None):
    with tempfile.TemporaryDirectory() as temp:
        return exchange_at(temp, messages, grants, fault)


def exchange_at(temp, messages, grants, fault=None, include_notifications=False):
    hello = {"type": "hello", "protocol_versions": [1], "granted": list(grants)}
    wire = "".join(json.dumps({"v": 1, **msg}) + "\n" for msg in [hello, *messages])
    command = [sys.executable, str(FIXTURE)]
    if fault:
        command.extend(["--fault", fault])
    env = dict(os.environ, MUZAITEN_EXTENSION_DATA_DIR=temp + "/data",
               MUZAITEN_EXTENSION_STATE_DIR=temp + "/state", MUZAITEN_EXTENSION_CACHE_DIR=temp + "/cache",
               PYTHONDONTWRITEBYTECODE="1")
    result = subprocess.run(command, input=wire, capture_output=True, text=True,
                            env=env, timeout=5, check=True)
    output = [json.loads(line) for line in result.stdout.splitlines()]
    if sorted(output[0]["capabilities"]) != sorted(grants):
        raise AssertionError("helper did not confirm the granted capabilities")
    return [msg for msg in output[1:] if include_notifications or msg["type"] != "notify"]


def request(number, method, **params):
    return {"type": "request", "id": number, "method": method,
            "deadline_ms": 2000, "params": {**CONTEXT, **params}}


class ServiceExchange(unittest.TestCase):
    def test_prompt_ticket_releases_the_request_and_refuses_stale_answers(self):
        # Host starts auth as request 1. The helper's first outgoing request is also 1.
        output = exchange([
            request(1, "auth.begin"),
            {"type": "reply", "id": 1, "result": {"ticket": "T", "expires_in_ms": 60000}},
            request(2, "auth.answer", ticket="T", generation=4, outcome="confirmed"),
            request(3, "auth.answer", ticket="T", outcome="cancelled"),
            request(4, "auth.answer", ticket="T", outcome="confirmed"),
        ])
        self.assertEqual([m["type"] for m in output], ["request", "reply", "reply", "reply", "reply"])
        prompt, begin, stale, cancel, replay = output
        self.assertEqual((prompt["id"], prompt["method"], prompt["params"]),
                         (1, "auth.interaction", {**CONTEXT, "kind": "confirm"}))
        self.assertEqual((begin["id"], begin["result"]), (1, {"ticket": "T"}))
        self.assertEqual((stale["id"], stale["error"]["code"]), (2, "stale_interaction"))
        self.assertEqual((cancel["id"], cancel["result"]), (3, {"accepted": True}))
        self.assertEqual((replay["id"], replay["error"]["code"]), (4, "stale_interaction"))

    def test_two_pages_keep_display_credit_order_and_scoped_artist_keys(self):
        first, second, wrong_account = exchange([
            request(1, "catalogue.page", destination="library"),
            request(2, "catalogue.page", destination="library", cursor="after-first"),
            request(3, "catalogue.page", destination="library", cursor="after-first",
                    connection="replacement-account"),
        ], grants=["catalogue"])
        a, b = first["result"], second["result"]
        self.assertEqual(a["next"], "after-first")
        self.assertIsNone(b["next"])
        self.assertEqual((a["connection"], b["generation"]), ("first-account", 3))
        one = a["items"][0]["fields"]["credits"]
        two = b["items"][0]["fields"]["credits"]
        self.assertEqual([x["name"] for x in one], ["North", "North"])
        self.assertEqual(one[0]["join"], " & ")
        self.assertEqual([x["artist"] for x in one],
                         [{"service": "example", "item": "artist", "key": k} for k in ("a", "b")])
        self.assertEqual(two[0]["artist"], one[1]["artist"])
        self.assertEqual(wrong_account["error"]["code"], "stale_cursor")

    def test_search_and_detail_identify_the_edition_and_keep_its_renditions(self):
        search, detail, missing = exchange([
            request(1, "catalogue.search", query="Track 2"),
            request(2, "catalogue.detail", ref={"service": "example", "item": "track", "key": "2"}),
            request(3, "catalogue.detail", ref={"service": "example", "item": "album", "key": "2"}),
        ], grants=["catalogue"])
        item, = search["result"]["items"]
        self.assertEqual(item, detail["result"]["item"])
        self.assertEqual(item["subject_kind"], "track")
        self.assertEqual(item["fields"]["identifiers"], ["example/track:2"])
        self.assertEqual(item["listing"]["quality"], [{"codec": "pcm", "bit_depth": 16,
                                                      "sample_rate_hz": 48000, "channels": 2}])
        self.assertEqual(missing["error"]["code"], "unknown_item")

    def test_cancel_while_host_allocates_a_ticket_drops_the_late_answer(self):
        output = exchange([
            request(7, "auth.begin"),
            {"type": "cancel", "id": 7},
            {"type": "reply", "id": 1, "result": {"ticket": "late", "expires_in_ms": 60000}},
            request(8, "auth.answer", ticket="late", outcome="confirmed"),
        ])
        self.assertEqual([(m["type"], m["id"]) for m in output],
                         [("request", 1), ("cancel", 1), ("reply", 7), ("reply", 8)])
        self.assertEqual([m["error"]["code"] for m in output[2:]], ["canceled", "stale_interaction"])

    def test_cancel_retires_only_the_delayed_page(self):
        cancelled, ready = exchange([
            request(1, "catalogue.page", destination="library"),
            {"type": "cancel", "id": 1},
            request(2, "catalogue.page", destination="library"),
        ], fault="hold-first-page")
        self.assertEqual((cancelled["id"], cancelled["error"]["code"]), (1, "canceled"))
        self.assertEqual(ready["id"], 2)
        self.assertTrue(ready["result"]["items"])

    def test_omitted_optional_grant_sends_no_prompt(self):
        refused, = exchange([request(1, "auth.begin")], grants=["catalogue"])
        self.assertEqual(refused["error"]["code"], "capability_denied")

    def test_artwork_ticket_identifies_the_bytes_delivered_on_a_cold_cache(self):
        with tempfile.TemporaryDirectory() as temp:
            result, = exchange_at(temp, [request(1, "resource.fetch", ref="cover", ticket="r1")],
                                  ["resource.fetch"])
            descriptor = result["result"]
            cache = (Path(temp) / "cache").resolve()
            handle = (cache / descriptor["path"]).resolve()
            self.assertTrue(handle.is_relative_to(cache))
            payload = handle.read_bytes()
            self.assertEqual((descriptor["ticket"], descriptor["mime"]), ("r1", "image/png"))
            self.assertEqual((descriptor["size"], descriptor["sha256"]),
                             (len(payload), hashlib.sha256(payload).hexdigest()))
            self.assertTrue(payload.startswith(b"\x89PNG\r\n\x1a\n"))

    def test_artwork_consumption_unlinks_only_the_scoped_ticket_once(self):
        with tempfile.TemporaryDirectory() as temp:
            result, wrong, consumed, duplicate = exchange_at(temp, [
                request(1, "resource.fetch", ref="cover", ticket="r1"),
                request(2, "resource.consumed", ticket="r1", generation=4),
                request(3, "resource.consumed", ticket="r1"),
                request(4, "resource.consumed", ticket="r1"),
            ], ["resource.fetch"])
            self.assertEqual({k: result["result"][k] for k in CONTEXT}, CONTEXT)
            self.assertEqual(wrong["error"]["code"], "stale_ticket")
            self.assertEqual(consumed["result"], {**CONTEXT, "ticket": "r1", "released": True})
            self.assertEqual(duplicate["error"]["code"], "stale_ticket")
            self.assertFalse((Path(temp) / "cache" / result["result"]["path"]).exists())

    def test_prepared_lease_belongs_to_one_occurrence_and_expires_at_handoff(self):
        grants = ["media.resolve", "lease"]
        resolve = request(1, "media.resolve", item="1", purpose="prepare-next", occurrence="occ-a",
                          policy={"mode": "best"})
        def check(n, occurrence):
            return request(n, "lease.check", lease="lease-1", occurrence=occurrence)
        opened, wrong, valid, released, gone = exchange([
            resolve, check(2, "occ-b"), check(3, "occ-a"),
            request(4, "lease.release", occurrence="occ-a", lease="lease-1"), check(5, "occ-a")
        ], grants)
        self.assertEqual(opened["result"]["lease"], "lease-1")
        self.assertEqual(opened["result"]["handle"]["format"]["sample_rate_hz"], 48000)
        self.assertEqual(wrong["error"]["code"], "lease_unavailable")
        self.assertEqual(valid["result"]["expires_at_ms"], opened["result"]["handle"]["expires_at_ms"])
        self.assertTrue(released["result"]["released"])
        self.assertEqual(gone["error"]["code"], "lease_unavailable")
        _, expired = exchange([resolve, check(2, "occ-a")], grants, fault="expire-before-handoff")
        self.assertEqual(expired["error"]["code"], "lease_unavailable")

    def test_storage_refusal_withholds_ack_and_restart_accepts_identical_redelivery(self):
        event = {"type": "event", "seq": 9, "name": "playback.session",
                 "data": {**CONTEXT, "session": "s", "event_seq": 1, "occurrence": "occ-b",
                          "kind": "started", "item": "1", "rendition": {"codec": "pcm"}}}
        with tempfile.TemporaryDirectory() as temp:
            grants = ["playback.report"]
            first = exchange_at(temp, [event], grants, fault="inbox-read-only", include_notifications=True)
            self.assertFalse(any(m["type"] == "ack" for m in first))
            self.assertTrue(any(m.get("data", {}).get("reason") == "storage_unavailable" for m in first))
            for _ in range(2):
                ack, = exchange_at(temp, [event], grants)
                self.assertEqual((ack["type"], ack["seq"]), ("ack", 9))
            with closing(sqlite3.connect(Path(temp) / "state/accepted.sqlite")) as db:
                rows = db.execute("SELECT payload FROM accepted").fetchall()
                self.assertEqual([json.loads(row[0]) for row in rows], [event["data"]])

    def test_strict_policy_refuses_a_rendition_the_track_cannot_deliver(self):
        refused, = exchange([request(1, "media.resolve", item="1", purpose="play", occurrence="occ-a",
                                     policy={"mode": "strict", "rendition": {"bit_depth": 24}})],
                            ["media.resolve", "lease"])
        self.assertEqual(refused["error"]["code"], "rendition_unavailable")

    def test_account_replacement_cannot_reuse_the_first_accounts_pages(self):
        first = {"type": "reply", "id": 1, "result": CONTEXT}
        replacement = {"connection": "second-account", "generation": 1}
        second = {"type": "reply", "id": 2, "result": replacement}
        output = exchange([first, request(1, "catalogue.page", destination="library"),
                           {"type": "notify", "name": "connection.retired", "data": CONTEXT},
                           second, request(2, "catalogue.page", destination="library"),
                           request(3, "catalogue.page", destination="library", cursor="after-first", **replacement),
                           request(4, "catalogue.page", destination="library", **replacement)],
                          ["connections", "catalogue"])
        opened, before, reopened, obsolete, cursor, after = output
        self.assertEqual([(m["method"], m["id"]) for m in (opened, reopened)],
                         [("connections.open", 1), ("connections.open", 2)])
        self.assertNotEqual(opened["params"]["account"], reopened["params"]["account"])
        self.assertEqual(before["result"]["connection"], CONTEXT["connection"])
        self.assertEqual(obsolete["error"]["code"], "stale_connection")
        self.assertEqual(cursor["error"]["code"], "stale_cursor")
        self.assertEqual(after["result"]["connection"], replacement["connection"])

    def test_acknowledged_event_can_still_have_an_unknown_upstream_outcome(self):
        event = {"type": "event", "seq": 11, "name": "playback.session",
                 "data": {**CONTEXT, "session": "s", "event_seq": 2, "occurrence": "occ-a",
                          "kind": "ended", "item": "2", "rendition": {"codec": "pcm"}}}
        grants = ["playback.report", "work.status"]
        with tempfile.TemporaryDirectory() as temp:
            first = exchange_at(temp, [event], grants, fault="unknown-upstream", include_notifications=True)
            self.assertIn({"v": 1, "type": "ack", "seq": 11}, first)
            second = exchange_at(temp, [], grants, include_notifications=True)
            state, = [m["data"] for m in second if m.get("name") == "work.status"]
            self.assertEqual((state["connection"], state["generation"]), ("first-account", 3))
            self.assertEqual((state["active"], state["pending"], state["unknown"]), (0, 1, 1))

    def test_prospective_gapless_start_and_replaced_settlement_are_accepted_verbatim(self):
        started = {"type": "event", "seq": 12, "name": "playback.session",
                   "data": {**CONTEXT, "session": "s-next", "event_seq": 1, "occurrence": "occ-b",
                            "kind": "started", "item": "2", "gapless_from": "s-prev",
                            "prospective": True, "audible_ms": 0, "position_ms": 0,
                            "at_ms": 2000000175000}}
        cancelled = {"type": "event", "seq": 13, "name": "playback.session",
                     "data": {**CONTEXT, "session": "s-next", "event_seq": 2, "occurrence": "occ-b",
                              "kind": "ended", "item": "2", "reason": "replaced",
                              "audible_ms": 0, "position_ms": 0, "at_ms": 2000000176000}}
        with tempfile.TemporaryDirectory() as temp:
            acks = exchange_at(temp, [started, cancelled], ["playback.report"])
            self.assertEqual([(m["type"], m["seq"]) for m in acks], [("ack", 12), ("ack", 13)])
            with closing(sqlite3.connect(Path(temp) / "state/accepted.sqlite")) as db:
                rows = db.execute("SELECT payload FROM accepted ORDER BY event_seq").fetchall()
                self.assertEqual([json.loads(row[0]) for row in rows], [started["data"], cancelled["data"]])


if __name__ == "__main__":
    unittest.main()
