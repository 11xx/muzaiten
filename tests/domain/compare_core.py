"""Compare the same accepted catalogue facts across Core and draft-4 absorbers."""

import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_core import Caller, decoded, evidence, ext, ident, record, recording
from check_adapter import mzt, occurrence
from check_structure import Fixture


def execute(command, *args, refused=False):
    result = subprocess.run([*command, *args], capture_output=True, timeout=25)
    assert (result.returncode != 0) == refused, (args, result.stdout, result.stderr)
    return result.stdout


def compare(caller_binary, codec, native, upstream=None):
    with TemporaryDirectory(prefix="mzt-core-parity-") as location:
        root = Path(location)
        fixture = Fixture(codec)
        item = ident("recording")
        foreign_origin = ident("origin", 7)
        edition = record("release", id=ident("release"),
                         media=[{"position": 1, "tracks": [{"id": ident("track"), "position": 1}]}])
        from_wire = {"raw": {"$tag": [2000, {"$bytes": "00fe"}]}, "wide": (1 << 64) - 1}
        first_evidence = evidence(1, item, attribution={"label": {"$withheld": "private"}}, value=from_wire)
        full_evidence = evidence(1, item, attribution={"label": "Synthetic description"}, value=from_wire)
        common = ext(item, from_wire)
        common["ext"]["about"].append(ident("track"))
        other = ext(item, {"other": from_wire})
        first = {"release": [edition], "recording": [recording(title="First")], "evidence": [first_evidence],
                 "ext": [common]}
        later = {"release": [edition], "recording": [recording(title="Disagreement", duration_ms=1250)], "evidence": [full_evidence],
                 "ext": [common, other]}
        conflict = {"recording": [recording(title="Another")],
                    "evidence": [evidence(1, item, attribution={"label": "Synthetic description"}, value=0)]}

        header = mzt(origin=foreign_origin)
        def passage(rows):
            return [entry for kind in ("release", "recording", "evidence", "ext") for entry in rows.get(kind, [])]

        def write_document(name, rows):
            document = root / (name + ".mzt")
            body = passage(rows)
            ext_records = sorted(rows.get("ext", []), key=fixture.record)
            document.write_bytes(fixture.document("mzt", header,
                *[entry for entry in body if "ext" not in entry], occurrence(1), *ext_records))
            return document

        documents = [write_document(name, rows) for name, rows in (
            ("first", first), ("later", later), ("refused", conflict))]
        caller = Caller(caller_binary, root / "production")
        caller.run("init")
        source = {"I47_MZT": "1", "I47_ORIGIN": foreign_origin, "I47_PLAYLIST": ident("playlist")}
        caller.put(*passage(first), expected=(1, True), env=source)
        caller.put(*passage(later), expected=(2, True), env=source)
        caller.put(*passage(later), expected=(2, False), env=source)
        caller.put(*passage(conflict), error="rejected ADAPTER-IMMUTABLE", env=source)

        expected_recording = recording(title="First", duration_ms=1250)["recording"]
        expected_claim = {"member": "title", "value": "Disagreement"}
        expected_extensions = [common["ext"], other["ext"]]
        caller.get(item, ("recording", "-", expected_recording))
        caller.get(ident("release"), ("release", "-", edition["release"]))
        caller.get(ident("track"), ("track", ident("release"), edition["release"]["media"][0]["tracks"][0]))
        assert [row[2] for row in decoded(caller.run("evidence", item, "example.observation/1"))] == [full_evidence["evidence"]]
        [claim] = decoded(caller.run("evidence", item, "claim/1"))
        assert claim[2]["value"] == expected_claim and claim[2]["attribution"] == {"label": foreign_origin}
        assert sorted((row[2] for row in decoded(caller.run("ext", item))), key=lambda value: json.dumps(value, sort_keys=True)) == sorted(expected_extensions, key=lambda value: json.dumps(value, sort_keys=True))

        for label, command in (("native", [native]), ("reference", [upstream, "refimpl"])):
            if label == "reference" and upstream is None:
                continue
            state = root / label
            execute(command, "init", state)
            execute(command, "import", state, documents[0])
            execute(command, "import", state, documents[1])
            execute(command, "import", state, documents[1])
            execute(command, "import", state, documents[2], refused=True)
            exported = root / f"{label}.mzt"
            execute(command, "export", state, ident("playlist"), "private", exported)
            rows = [json.loads(line) for line in execute([native], "dump", exported).splitlines()]
            assert [r["recording"] for r in rows if "recording" in r] == [expected_recording], label
            states = [r["evidence"] for r in rows if "evidence" in r]
            assert [state for state in states if state["kind"] == "example.observation/1"] == [full_evidence["evidence"]], label
            [claim] = [state for state in states if state["kind"] == "claim/1"]
            assert claim["value"] == expected_claim, label
            if label == "native":
                assert claim["attribution"] == {"label": foreign_origin}
            assert sorted((r["ext"] for r in rows if "ext" in r), key=lambda value: json.dumps(value, sort_keys=True)) == sorted(expected_extensions, key=lambda value: json.dumps(value, sort_keys=True)), label
            print(label, "payloads, replay and rollback agree")


if __name__ == "__main__":
    compare(*(Path(arg).resolve() for arg in sys.argv[1:]))
