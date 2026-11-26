"""Exercise the native codec against the bounded, pinned fixture set."""

from hashlib import sha256
from pathlib import Path
import json
import re
import subprocess
import sys


def compact(value):
    return json.dumps(value, ensure_ascii=False, separators=(",", ":")).encode() + b"\n"


def typeid_field(fixture, key):
    # The upstream fixtures use JSON-compatible double-quoted YAML scalars.
    return [json.loads(value) for value in re.findall(rf'^  {key}: (".*")$', fixture, re.M)]


def check(executable, root):
    def run(command, data):
        return subprocess.run([executable, command], input=data, capture_output=True, timeout=10)

    def accept(command, data, case):
        result = run(command, data)
        if result.returncode != 0:
            raise AssertionError(f"{case}: {command} failed: {result.stderr.decode()}")
        return result.stdout

    entries = (root / "SHA256SUMS").read_text().splitlines()
    manifest = {path: digest for digest, path in (entry.split("  ", 1) for entry in entries)}
    # The roundtrip specimen lives in its own subdirectory with an independent SHA256SUMS.
    actual = {
        rel.as_posix(): sha256(path.read_bytes()).hexdigest()
        for path in root.rglob("*")
        if path.is_file() and path.name != "SHA256SUMS"
        and (rel := path.relative_to(root)).parts[0] != "mahaf-roundtrip-v1"
    }
    assert len(entries) == len(manifest) and manifest == actual, "pinned fixture manifest differs"

    typeid = root / "third_party/typeid"
    valid = (typeid / "valid.yml").read_text(encoding="utf-8")
    invalid = (typeid / "invalid.yml").read_text(encoding="utf-8")
    fields = [typeid_field(valid, key) for key in ("typeid", "prefix", "uuid")]
    for text, prefix, uuid in zip(*fields, strict=True):
        expected = f"{text}\n{prefix}\n{uuid.replace('-', '')}\n".encode()
        assert accept("typeid", text.encode(), text) == expected, text
    for text in typeid_field(invalid, "typeid"):
        result = run("typeid", text.encode())
        assert result.returncode == 1 and result.stderr.startswith(b"TYPEID-"), text

    vectors = root / "vectors"
    for case in json.loads((vectors / "cbor/rfc8949.json").read_bytes()):
        record = bytes.fromhex(case["hex"])
        twin = compact(case["value"])
        assert accept("dump", record, case["hex"]) == twin, case
        assert accept("build", twin, case["hex"]) == record, case

    for directory in sorted((vectors / "invalid").iterdir()):
        rule = json.loads((directory / "expect.json").read_bytes())["rule"]
        result = run("frames", (directory / "doc.bin").read_bytes())
        assert result.returncode == 1 and result.stderr.decode().strip() == rule, (
            directory.name, rule, result.returncode, result.stderr
        )
        assert not result.stdout, directory.name

    carriers = {"opaque-tag-preservation": "mzt", "history-minimal": "mhm", "bundle-empty": "mlb"}
    for name, extension in carriers.items():
        directory = vectors / "valid" / name
        document = (directory / f"doc.{extension}").read_bytes()
        stream = accept("frames", document, name)
        assert sha256(stream).hexdigest() == (directory / "records.sha256").read_text().strip(), name
        rebuilt = bytearray()
        for twin in (directory / f"doc.{extension}.jsonl").read_bytes().splitlines(keepends=True):
            raw = accept("build", twin, name)
            assert accept("dump", raw, name) == twin, (name, twin)
            rebuilt.extend(raw)
        assert stream == rebuilt, name


if __name__ == "__main__":
    check(sys.argv[1], Path(sys.argv[2]))
