"""Drive the proposed service protocol over the fixture's actual JSONL pipes."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


FIXTURE = Path(__file__).parent / "fixtures/extension_fixture.py"
CONTEXT = {"connection": "first-account", "generation": 3}


def exchange(messages, grants=("catalogue", "auth.interaction"), fault=None):
    hello = {"type": "hello", "protocol_versions": [1], "granted": list(grants)}
    wire = "".join(json.dumps({"v": 1, **msg}) + "\n" for msg in [hello, *messages])
    with tempfile.TemporaryDirectory() as temp:
        command = [sys.executable, str(FIXTURE)]
        if fault:
            command.extend(["--fault", fault])
        env = dict(os.environ, MUZAITEN_EXTENSION_DATA_DIR=temp + "/data",
                   MUZAITEN_EXTENSION_STATE_DIR=temp + "/state", PYTHONDONTWRITEBYTECODE="1")
        result = subprocess.run(command, input=wire, capture_output=True, text=True,
                                env=env, timeout=5, check=True)
    output = [json.loads(line) for line in result.stdout.splitlines()]
    if sorted(output[0]["capabilities"]) != sorted(grants):
        raise AssertionError("helper did not confirm the granted capabilities")
    return [msg for msg in output[1:] if msg["type"] != "notify"]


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


if __name__ == "__main__":
    unittest.main()
