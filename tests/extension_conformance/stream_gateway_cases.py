"""Offline HTTP stream cases shared by extension gateway fixtures."""

from __future__ import annotations

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import threading
import time
import unittest
from urllib.request import Request, urlopen


def continuation_matches(handle: dict, status: int, headers, offset: int) -> bool:
    if handle.get("stream_mode", "sequential") != "ranged" or status != 206:
        return False
    length = handle["content_length"]
    expected = f"bytes {offset}-{length - 1}/{length}"
    if headers.get("Content-Range") != expected:
        return False
    if "etag" in handle:
        return headers.get("ETag") == handle["etag"]
    return headers.get("X-Muzaiten-Representation-Id") == handle["representation_id"]


def check_gateway(handle: dict, expected: bytes, opening: int = 8) -> list[str | None]:
    """Read an opening and, only for ranged handles, join a validated continuation."""
    mode = handle.get("stream_mode", "sequential")
    requests = []
    if mode == "ranged":
        request = Request(handle["url"], headers={"Range": f"bytes=0-{opening - 1}"})
        with urlopen(request, timeout=2) as response:
            requests.append(request.get_header("Range"))
            first = response.read()
        assert first == expected[:opening]
        request = Request(handle["url"], headers={"Range": f"bytes={opening}-"})
        with urlopen(request, timeout=2) as response:
            requests.append(request.get_header("Range"))
            assert continuation_matches(handle, response.status, response.headers, opening)
            rest = response.read()
        assert first + rest == expected
    elif mode == "sequential":
        with urlopen(handle["url"], timeout=2) as response:
            requests.append(None)
            assert response.read() == expected
    else:
        raise AssertionError("unknown stream mode")
    return requests


class GatewayFixture(BaseHTTPRequestHandler):
    payload = b"0123456789abcdefghijklmnopqrstuvwxyz"
    requests: list[str | None] = []
    hold = threading.Event()
    mode = "ranged"
    validator = '"fixture-v1"'

    def log_message(self, *_args):
        pass

    def do_GET(self):
        range_header = self.headers.get("Range")
        type(self).requests.append(range_header)
        start = 0
        end = len(self.payload) - 1
        if range_header and self.mode == "ranged":
            first, last = range_header.removeprefix("bytes=").split("-", 1)
            start = int(first)
            if last:
                end = min(end, int(last))
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {start}-{end}/{len(self.payload)}")
        else:
            self.send_response(200)
        self.send_header("Content-Length", str(end - start + 1))
        self.send_header("ETag", self.validator)
        self.end_headers()
        if self.mode == "drip":
            for byte in self.payload[start:end + 1]:
                self.wfile.write(bytes([byte]))
                self.wfile.flush()
                time.sleep(0.005)
        elif self.mode == "held":
            self.wfile.write(self.payload[:8])
            self.wfile.flush()
            self.hold.wait(2)
            self.wfile.write(self.payload[8:])
        else:
            self.wfile.write(self.payload[start:end + 1])


class StreamGatewayCases(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.server = ThreadingHTTPServer(("127.0.0.1", 0), GatewayFixture)
        cls.worker = threading.Thread(target=cls.server.serve_forever, daemon=True)
        cls.worker.start()
        cls.url = f"http://127.0.0.1:{cls.server.server_port}/stream"

    @classmethod
    def tearDownClass(cls):
        GatewayFixture.hold.set()
        cls.server.shutdown()
        cls.server.server_close()

    def setUp(self):
        GatewayFixture.requests = []
        GatewayFixture.hold.clear()
        GatewayFixture.mode = "ranged"
        GatewayFixture.validator = '"fixture-v1"'

    def test_byte_exact_join_and_validator_refusal(self):
        handle = {"url": self.url, "stream_mode": "ranged",
                  "content_length": len(GatewayFixture.payload), "etag": '"fixture-v1"'}
        self.assertEqual(check_gateway(handle, GatewayFixture.payload), ["bytes=0-7", "bytes=8-"])
        GatewayFixture.validator = '"fixture-v2"'
        with urlopen(Request(self.url, headers={"Range": "bytes=8-"}), timeout=2) as response:
            self.assertFalse(continuation_matches(handle, response.status, response.headers, 8))

    def test_sequential_never_sends_range(self):
        GatewayFixture.mode = "sequential"
        handle = {"url": self.url, "stream_mode": "sequential"}
        self.assertEqual(check_gateway(handle, GatewayFixture.payload), [None])
        self.assertEqual(GatewayFixture.requests, [None])

    def test_drip_and_held_body(self):
        GatewayFixture.mode = "drip"
        with urlopen(self.url, timeout=2) as response:
            self.assertEqual(response.read(), GatewayFixture.payload)
        GatewayFixture.mode = "held"
        with urlopen(self.url, timeout=2) as response:
            self.assertEqual(response.read(8), GatewayFixture.payload[:8])
            time.sleep(0.05)
            self.assertFalse(GatewayFixture.hold.is_set())
            GatewayFixture.hold.set()
            self.assertEqual(response.read(), GatewayFixture.payload[8:])


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--handle-json", type=Path)
    parser.add_argument("--expected-file", type=Path)
    args = parser.parse_args()
    if args.handle_json:
        if args.expected_file is None:
            parser.error("--expected-file is required with --handle-json")
        handle = json.loads(args.handle_json.read_text(encoding="utf-8"))
        check_gateway(handle, args.expected_file.read_bytes())
    else:
        unittest.main(argv=[__file__])
