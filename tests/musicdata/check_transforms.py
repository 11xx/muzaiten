"""Exercise the file transformations and inspect their canonical outputs offline."""

from hashlib import sha256
import json
from pathlib import Path
import stat
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

from check_reader import annotation, archive_header, digest, link, places, row
from check_structure import Fixture, header, identity


class Files:
    def __init__(self, cli, fixture, root, contract):
        self.cli = cli
        self.fixture = fixture
        self.root = root
        self.contract = contract

    def run(self, *args, code=0, rule=None):
        result = subprocess.run([self.cli, *args], capture_output=True, timeout=20)
        assert result.returncode == code, (args, result.returncode, result.stderr)
        if code:
            assert not result.stdout, ("refusal emitted stdout", args)
            if rule:
                assert result.stderr.decode().strip() == rule, (args, rule, result.stderr)
        return result

    def input(self, name, data=None):
        file = self.root / Path(name).name
        file.write_bytes(data if data is not None else self.contract.extractfile(name).read())
        return file

    def document(self, name, carrier, records):
        return self.input(name, self.fixture.document(carrier, *records))

    def inspect(self, file, *options):
        return [json.loads(line) for line in self.run("dump", file, *options).stdout.splitlines()]

    def bodies(self, records, kind):
        return [record[kind] for record in records if kind in record]

    def pinned(self, vector, carrier):
        return self.input(f"vectors/valid/{vector}/doc.{carrier}")


def twins(files):
    count = 0
    for entry in files.contract.getmembers():
        if not entry.name.startswith(("vectors/valid/", "vectors/diagnostic/",
                                      "profiles/org.muzaiten/vectors/valid/")):
            continue
        carrier = Path(entry.name).suffix
        if carrier not in (".mzt", ".mhm", ".mlb"):
            continue
        original = files.input(entry.name)
        profile = ["--profile", "muzaiten"] if entry.name.startswith("profiles/") else []
        twin = files.root / "records.jsonl"
        rebuilt = files.root / "rebuilt"
        files.run("dump", original, twin, *profile)
        files.run("build", twin, rebuilt, *profile)
        hashed = sha256(files.fixture.helper("frames", data=rebuilt.read_bytes())).hexdigest()
        manifest = entry.name.rsplit("/", 1)[0] + "/records.sha256"
        if manifest in files.contract.getnames():
            expected = files.contract.extractfile(manifest).read().decode().strip()
        else:
            original_raw = files.fixture.helper("frames", data=original.read_bytes())
            expected = sha256(original_raw).hexdigest()
        assert hashed == expected, entry.name
        assert stat.S_IMODE(rebuilt.stat().st_mode) == 0o600
        twin.unlink()
        rebuilt.unlink()
        count += 1
    assert count == 142, count
    print(f"Canonical round trips with pinned SHA-256: {count}")

    # Values that a floating point JSON parser or an opaque-tag normalizer would change.
    private = header("mzt")
    private["header"]["extensions"] = {
        "test.opaque": {"$map": [[0, -18446744073709551616], [
            "$key", {"$tag": [18446744073709551615, 18446744073709551615]}],
            [1, {"$tag": [1835300712, 17]}]]}
    }
    src = files.document("exact.mzt", "mzt", [private])
    observed = files.inspect(src)[0]["header"]["extensions"]["test.opaque"]
    assert observed == {"$map": [[0, -18446744073709551616], [1, {"$withheld": 17}],
                                  ["$key", {"$tag": [18446744073709551615, 18446744073709551615]}]]}
    for wrong in ('{"a":2,"a":3}\n', '1.5\n', '{}'):
        twin = files.input("wrong.jsonl", files.run("dump", src).stdout + wrong.encode())
        files.run("build", twin, rebuilt, code=1)
        assert not rebuilt.exists()


def check_extract(files):
    playlist = identity("playlist")
    expected_count = 0
    for name, kind in (("bundle-extract", "recording"), ("bundle-extract-sources", None),
                       ("bundle-extract-track-sources", None)):
        prefix = f"conformance/bundles/{name}"
        expected = json.load(files.contract.extractfile(f"{prefix}/scenario.json"))["expected"]
        source = files.input(f"{prefix}/input-0.mlb")
        out = files.root / "section.mzt"
        files.run("extract", source, playlist, out)
        records = files.inspect(out)
        ids = [body["id"] for row in records for wire, body in row.items()
               if wire == kind or (kind is None and wire in ("listing", "file"))]
        assert sorted(ids) == expected, (name, ids, expected)
        assert records[0]["header"]["playlist"] == playlist
        out.unlink()
        expected_count += 1

    for name in ("bundle-configuration-order", "bundle-section-order", "bundle-chain-recovery"):
        prefix = f"conformance/bundles/{name}"
        base = files.input(f"{prefix}/input-0.mlb")
        tip = files.input(f"{prefix}/input-1.mlb")
        twin = files.root / "chain.jsonl"
        rebuilt = files.root / "chain.mlb"
        files.run("dump", tip, twin, "--base", base)
        files.run("build", twin, rebuilt, "--base", base)
        assert files.fixture.helper("frames", data=tip.read_bytes()) == files.fixture.helper(
            "frames", data=rebuilt.read_bytes())
        out = files.root / "section.mzt"
        files.run("extract", rebuilt, playlist, out, "--base", base)
        records = files.inspect(out)
        if name == "bundle-section-order":
            assert records[0]["header"]["name"] == "Tip"
        if name == "bundle-configuration-order":
            assert not files.bodies(records, "ext")
        rebuilt.unlink()
        twin.unlink()
        out.unlink()
        expected_count += 1

    root = files.input("conformance/bundles/bundle-chain-recovery/input-0.mlb")
    wrong = files.input("conformance/bundles/bundle-chain-recovery/input-1.mlb")
    missing = files.root / "absent.mlb"
    for operation, trail in (("extract", [playlist, out]), ("dump", [])):
        failure = files.run(operation, missing, *trail, "--base", root, code=1)
        assert json.loads(failure.stderr) == {
            "rule": "MLB-CHAIN", "cause": "FRAME-IO",
            "recovery_point": {"generation": identity("generation"),
                               "sha256": digest(files.fixture, root.read_bytes())}}
        failure = files.run(operation, wrong, *trail, "--base", missing, code=1)
        assert json.loads(failure.stderr)["recovery_point"] is None
        failure = files.run(operation, wrong, *trail, "--base", root, "--base", missing, code=1)
        assert json.loads(failure.stderr)["recovery_point"]["generation"] == identity("generation")

    retired = files.input("conformance/bundles/bundle-retired-section/input-0.mlb")
    files.run("extract", retired, playlist, out, code=1, rule="MLB-EXTRACT")
    assert not out.exists()

    marks_prefix = "conformance/bundles/bundle-extract-marks"
    marks_expected = json.load(files.contract.extractfile(f"{marks_prefix}/scenario.json"))["expected"]
    marks_source = files.input(f"{marks_prefix}/input-0.mlb")
    files.run("extract", marks_source, playlist, out)
    marks_records = files.inspect(out)
    assert sorted(b["id"] for b in files.bodies(marks_records, "mark")) == marks_expected["marks"]
    assert sorted(b["id"] for b in files.bodies(marks_records, "annotation")) == marks_expected["annotations"]
    assert sorted(b["id"] for b in files.bodies(marks_records, "file")) == marks_expected["files"]
    out.unlink()

    compact_prefix = "conformance/bundles/bundle-retired-compaction"
    compact_root = files.input(f"{compact_prefix}/input-0.mlb")
    compact_tip = files.input(f"{compact_prefix}/input-1.mlb")
    compact_single = files.input(f"{compact_prefix}/input-2.mlb")
    files.run("extract", compact_tip, playlist, out, "--base", compact_root, code=1, rule="MLB-EXTRACT")
    assert not out.exists()
    files.run("extract", compact_single, playlist, out, code=1, rule="MLB-EXTRACT")
    assert not out.exists()
    print(f"Pinned bundle extraction and chain scenarios: {expected_count + 3}")


def bundle_dependencies(files):
    playlist, recording = identity("playlist"), identity("recording")
    first = archive_header("mlb", playlists=[playlist])
    section = {"section": {"playlist": playlist, "kind": "queue", "revision": identity("revision")}}
    source = files.document("root.mlb", "mlb", [first, row("recording"), section,
                                                *places(recording, 2, 1)])
    replacement = archive_header("mlb", 2, playlists=[playlist])
    replacement["header"]["base"] = {
        "generation": identity("generation"), "sha256": {"$bytes": digest(files.fixture, source.read_bytes())}}
    changed = {"section": {**section["section"], "revision": identity("revision", 2), "name": "replacement"}}
    unsupported = row("history", listener=identity("listener"), kind="native")
    subject = row("evidence", subject=recording, kind="interpretation/1", at=0, method="test",
                  attribution={}, value={"reader": {"name": "test", "version": "1"}, "basis": "recomputed",
                                         "inputs": [{"state": "pinned", "ref": identity("history")}],
                                         "output": None})
    replacement["header"]["inventory"].update(listeners=[identity("listener")],
                                                histories=[identity("history")])
    tip = files.document("unsupported.mlb", "mlb", [replacement, unsupported, subject, changed,
                                                      *places(recording, 4)])
    out = files.root / "replacement.mzt"
    files.run(tip, "--base", source)
    files.run("extract", tip, playlist, out, "--base", source, code=1, rule="MLB-EXTRACT")
    assert not out.exists()

    replacement["header"]["inventory"].update(listeners=[], histories=[])
    tip = files.document("replacement.mlb", "mlb", [replacement, changed, *places(recording, 4)])
    files.run("extract", tip, playlist, out, "--base", source)
    saved = files.inspect(out)
    assert saved[0]["header"]["kind"] == "queue"
    assert [body["id"] for body in files.bodies(saved, "occurrence")] == [identity("occurrence", 4)]
    out.unlink()

    replacement["header"]["base"]["sha256"] = {"$bytes": "00" * 32}
    stale = files.document("stale.mlb", "mlb", [replacement, changed, *places(recording, 4)])
    failure = files.run("extract", stale, playlist, out, "--base", source, code=1)
    assert json.loads(failure.stderr)["recovery_point"] == {
        "generation": identity("generation"), "sha256": digest(files.fixture, source.read_bytes())}
    bad = files.input("invalid-root.mlb", source.read_bytes() + b"\x00")
    failure = files.run("extract", tip, playlist, out, "--base", bad, "--base", stale, code=1)
    assert json.loads(failure.stderr)["recovery_point"] is None
    assert not out.exists()

    # Null ancestor entity fields populate from deltas without minting claims,
    # while concrete disagreements still emit claim/1 observations.
    artist = identity("artist")
    null_root_hdr = archive_header("mlb", 1, playlists=[playlist])
    null_root = files.document("null-root.mlb", "mlb", [
        null_root_hdr,
        row("artist", name="Original Artist"),
        row("recording", title=None, duration_ms=1000),
        link(1, recording, artist, "credited-to"),
        section, *places(recording, 1),
    ])
    null_delta_hdr = archive_header("mlb", 2)
    null_delta_hdr["header"]["base"] = {
        "generation": identity("generation", 1),
        "sha256": {"$bytes": digest(files.fixture, null_root.read_bytes())},
    }
    null_delta = files.document("null-delta.mlb", "mlb", [
        null_delta_hdr,
        row("artist", name=None),
        row("recording", title="Populated Title", duration_ms=2000),
    ])
    files.run("extract", null_delta, playlist, out, "--base", null_root)
    merged = files.inspect(out)
    assert files.bodies(merged, "recording") == [{"id": recording, "title": "Populated Title", "duration_ms": 1000}]
    assert files.bodies(merged, "artist") == [{"id": artist, "name": "Original Artist"}]
    claims = files.bodies(merged, "evidence")
    assert len(claims) == 1 and claims[0]["kind"] == "claim/1"
    assert claims[0]["value"] == {"member": "duration_ms", "value": 2000}
    out.unlink()

    # A later segment can add a track to a held release and name it.
    def album(*tracks):
        return row("release", title="Album", media=[{"position": 1, "tracks": [
            {"id": identity("track", number), "position": number} for number in tracks]}])

    short_root = files.document("short-album.mlb", "mlb", [
        archive_header("mlb", 1, playlists=[playlist]), album(1), row("recording"),
        section, *places(recording, 1),
    ])
    long_delta_hdr = archive_header("mlb", 2)
    long_delta_hdr["header"]["base"] = {
        "generation": identity("generation", 1),
        "sha256": {"$bytes": digest(files.fixture, short_root.read_bytes())},
    }
    long_delta = files.document("long-album.mlb", "mlb", [
        long_delta_hdr, album(1, 2), link(1, identity("track", 2), recording, "plays-recording", state="accepted")])
    files.run("extract", long_delta, playlist, out, "--base", short_root)
    merged = files.inspect(out)
    assert files.bodies(merged, "release") == [album(1, 2)["release"]]
    assert [body["from"] for body in files.bodies(merged, "link")] == [identity("track", 2)]
    claims = files.bodies(merged, "evidence")
    assert [claim["value"] for claim in claims] == [{"member": "media", "value": album(1)["release"]["media"]}]
    out.unlink()

    # Sharing MLB extraction enforces the tip's MZT disclosure policy across
    # inherited header and body records while preserving admitted history,
    # references, and occurrence order.
    def sharing_delta(name, base_file, generation_n, included):
        hdr = archive_header("mlb", generation_n)
        hdr["header"]["profile"] = "sharing"
        hdr["header"]["projection"] = {"included": included}
        hdr["header"]["coverage"] = {"current_state": "partial", "causal_history": "complete"}
        hdr["header"]["base"] = {
            "generation": identity("generation", 1),
            "sha256": {"$bytes": digest(files.fixture, base_file.read_bytes())},
        }
        return files.document(name, "mlb", [hdr])

    listener = identity("listener")
    artist2 = identity("artist", 2)
    recording2 = identity("recording", 2)
    release = identity("release")
    track = identity("track")
    listing = identity("listing")
    share_root_hdr = archive_header("mlb", 1, listeners=[listener], playlists=[playlist])
    share_root_hdr["header"]["profile"] = "sharing"
    share_root_hdr["header"]["projection"] = {"included": ["personal", "unclassified"]}
    share_root_hdr["header"]["coverage"] = {"current_state": "partial", "causal_history": "complete"}
    personal_sec = {
        "playlist": playlist, "revision": identity("revision", 2), "kind": "playlist",
        "sources": [{"locator": "s0"}], "partial": ["p0"], "losses": ["l0"],
        "base_revision": identity("revision", 9),
        "visibility": "unlisted", "collaborative": True, "voting": False, "history": "full",
        "extensions": {"test.sec": 1},
    }
    occ3 = row("occurrence", 3, recording=recording, status="resolved", display={"title": "First"},
               text="first note", fields=[["k", "v"]], source={"source": 0, "raw": "passage"},
               extensions={"test.occ": 1})
    occ1 = row("occurrence", 1, recording=recording, status="resolved", display={"title": "Second"},
               source={"source": 0, "raw": "second"})
    former2 = {"former": {"id": identity("occurrence", 2), "recording": recording2, "status": "resolved",
                          "display": {}, "text": "former note", "source": {"source": 0, "raw": "former passage"}}}
    ver_rec = row("version", observed=[0, 1, 2], sources=[0], extensions={"test.ver": 1})
    rev_open = row("revision", 1, cause="first-source-version", order=[0, 1, 2], version=0, extensions={"test.rev": 1})
    rev_remove = row("revision", 2, cause="remove", order=[[0, 2]], occurrence=2)
    traces = [
        {"trace": {"occurrence": 0, "episodes": [{"id": identity("episode", 1), "version": 0}],
                   "added_at": [{"episode": 0, "version": 0, "position": 1, "text": "2026-01-01"}],
                   "extensions": {"test.tr": 1}}},
        {"trace": {"occurrence": 1, "episodes": [{"id": identity("episode", 2), "version": 0}]}},
        {"trace": {"occurrence": 2, "episodes": [{"id": identity("episode", 3), "version": 0, "closed": 1}]}},
    ]
    base_rec = {"baseline": {"order": [0, 1, 2], "extensions": {"test.base": 1}}}
    bindings = sorted(
        [
            {"binding": {"service": "example", "account": {"$withheld": "private"},
                         "key": {"$withheld": "private"}, "baseline_revision": identity("revision", 1),
                         "extensions": {"test.b": 1}}},
            {"binding": {"service": "example", "account": {"$withheld": "private"},
                         "key": {"$withheld": "private"}, "baseline_revision": identity("revision", 2),
                         "extensions": {"test.b": 2}}},
        ],
        key=lambda rec: sha256(files.fixture.record(rec)[9:]).digest(),
    )
    pub_claim = row("evidence", 1, subject=recording, kind="claim/1", method="test", at=0,
                    attribution={"ref": identity("evidence", 2)},
                    value={"member": "title", "value": "Alt Title"})
    raw_claim = row("evidence", 2, subject=identity("occurrence", 1), kind="claim/1", method="test", at=0,
                    attribution={}, value={"member": "text", "value": "raw claim"})
    ext_ep = {"ext": {"kind": "test.episode-note/1", "about": [identity("episode", 1)], "value": 2}}
    ext_pl = {"ext": {"kind": "test.playlist-note/1", "about": [playlist, artist2], "value": 1}}
    share_shared = [
        share_root_hdr,
        row("artist", name="Artist One", extensions={"test.art": 1}),
        row("artist", 2, name="Extension-Only Artist"),
        row("release", title="Album", media=[{"position": 1, "tracks": [
            {"id": track, "position": 1, "title": "T1", "extensions": {"test.trk": 1}}]}]),
        row("recording", title="Song One", extensions={"test.rec": 1}),
        row("recording", 2, title="Former Song"),
        row("listing", service="example", key="k1", scope="public",
            quality=[{"codec": "flac", "extensions": {"test.q": 1}}]),
        pub_claim, raw_claim,
        link(1, track, recording, "plays-recording", state="accepted"),
        link(2, listing, recording, "listing-of", state="accepted"),
        link(3, recording, artist, "credited-to", state="accepted", extensions={"test.lnk": 1}),
        annotation(1, recording, listener=listener, kind="rating/1", value=80, extensions={"test.ann": 1}),
        annotation(2, recording, listener=listener, kind="test.custom/1", value="opaque"),
        ext_ep, ext_pl,
    ]
    share_root = files.document("sharing-root.mlb", "mlb", [
        *share_shared,
        {"section": personal_sec},
        occ3, occ1, former2, ver_rec, rev_open, rev_remove, *traces, base_rec, *bindings,
    ])
    files.run(share_root)

    # Full sharing root preserves unclassified and personal fields.
    files.run("extract", share_root, playlist, out)
    files.run(out)
    extracted_both = files.inspect(out)
    assert extracted_both[0]["header"]["sources"] == [{"locator": "s0"}]
    assert [b["id"] for b in files.bodies(extracted_both, "occurrence")] == [
        identity("occurrence", 3), identity("occurrence", 1)]
    assert files.bodies(extracted_both, "occurrence")[0]["source"] == {"source": 0, "raw": "passage"}
    assert files.bodies(extracted_both, "former")[0]["source"] == {"source": 0, "raw": "former passage"}
    assert files.bodies(extracted_both, "version")[0]["sources"] == [0]
    assert [a["id"] for a in files.bodies(extracted_both, "artist")] == [artist, artist2]
    assert len(files.bodies(extracted_both, "ext")) == 2
    out.unlink()

    # Narrowing tip drops unclassified while retaining admitted personal history,
    # references, and occurrence order, pruning unreachable records and marking
    # dangling optional attribution references.
    tip_personal = sharing_delta("sharing-tip-personal.mlb", share_root, 2, ["personal"])
    files.run(tip_personal, "--base", share_root)
    files.run("extract", tip_personal, playlist, out, "--base", share_root)
    files.run(out)
    extracted = files.inspect(out)
    out_hdr = extracted[0]["header"]
    assert out_hdr["profile"] == "sharing" and out_hdr["projection"] == {"included": ["personal"]}
    for field in ("sources", "partial", "losses", "base_revision", "extensions"):
        assert out_hdr[field] == {"$withheld": "unclassified"}, (field, out_hdr)
    assert out_hdr["visibility"] == "unlisted" and out_hdr["collaborative"] is True
    assert out_hdr["voting"] is False and out_hdr["history"] == "full"
    occs = files.bodies(extracted, "occurrence")
    assert [b["id"] for b in occs] == [identity("occurrence", 3), identity("occurrence", 1)]
    for field in ("text", "fields", "source", "extensions"):
        assert occs[0][field] == {"$withheld": "unclassified"}, (field, occs[0])
    assert occs[1]["source"] == {"$withheld": "unclassified"}
    formers = files.bodies(extracted, "former")
    assert len(formers) == 1 and formers[0]["id"] == identity("occurrence", 2)
    assert formers[0]["text"] == {"$withheld": "unclassified"}
    assert formers[0]["source"] == {"$withheld": "unclassified"}
    versions = files.bodies(extracted, "version")
    assert len(versions) == 1 and "sources" not in versions[0]
    assert versions[0]["extensions"] == {"$withheld": "unclassified"}
    assert len(files.bodies(extracted, "revision")) == 2
    extracted_traces = files.bodies(extracted, "trace")
    assert len(extracted_traces) == 3 and "added_at" not in extracted_traces[0]
    assert extracted_traces[0]["extensions"] == {"$withheld": "unclassified"}
    assert files.bodies(extracted, "baseline")[0]["extensions"] == {"$withheld": "unclassified"}
    extracted_bindings = files.bodies(extracted, "binding")
    assert len(extracted_bindings) == 2
    assert all(b["extensions"] == {"$withheld": "unclassified"} for b in extracted_bindings)
    assert [a["id"] for a in files.bodies(extracted, "artist")] == [artist]
    assert files.bodies(extracted, "release")[0]["media"][0]["tracks"][0]["extensions"] == {
        "$withheld": "unclassified"}
    assert files.bodies(extracted, "listing")[0]["quality"][0]["extensions"] == {"$withheld": "unclassified"}
    ev = files.bodies(extracted, "evidence")
    assert [e["id"] for e in ev] == [identity("evidence", 1)]
    assert ev[0]["attribution"]["ref"] == {"$withheld": "private"}
    assert [a["id"] for a in files.bodies(extracted, "annotation")] == [identity("annotation", 1)]
    assert files.bodies(extracted, "annotation")[0]["extensions"] == {"$withheld": "unclassified"}
    assert len(files.bodies(extracted, "link")) == 3
    assert not files.bodies(extracted, "ext")
    out.unlink()

    # Content-hash section revision recomputes over the redacted MZT body.
    content_hdr = archive_header("mlb", 1, playlists=[playlist])
    content_hdr["header"]["profile"] = "sharing"
    content_hdr["header"]["projection"] = {"included": ["personal", "unclassified"]}
    content_hdr["header"]["coverage"] = {"current_state": "partial", "causal_history": "complete"}
    content_sec = {
        "playlist": playlist, "revision": {"$bytes": "00" * 32}, "kind": "playlist",
        "sources": [{"locator": "s0"}],
    }
    content_occ = row("occurrence", 1, recording=recording, status="resolved", display={},
                      text="note", source={"source": 0, "raw": "passage"})
    content_sec["revision"] = {"$bytes": sha256(files.fixture.record(content_occ)).hexdigest()}
    sharing_digest_root = files.document("sharing-digest-root.mlb", "mlb", [
        content_hdr, row("recording"), {"section": content_sec}, content_occ,
    ])
    sharing_digest_tip = sharing_delta("sharing-digest-tip.mlb", sharing_digest_root, 2, ["personal"])
    files.run(sharing_digest_tip, "--base", sharing_digest_root)
    files.run("extract", sharing_digest_tip, playlist, out, "--base", sharing_digest_root)
    files.run(out)
    digest_out = files.inspect(out)
    assert digest_out[0]["header"]["sources"] == {"$withheld": "unclassified"}
    assert files.bodies(digest_out, "occurrence")[0]["text"] == {"$withheld": "unclassified"}
    assert files.bodies(digest_out, "occurrence")[0]["source"] == {"$withheld": "unclassified"}
    out.unlink()

    # Binding sort keys allocate their CBOR tuple payloads from the transform
    # memory budget, so large binding sets are refused before publication.
    budget_bindings = [
        {"binding": {"service": "s" * 1024 + f"{n:02d}", "key": {"$withheld": "private"}}}
        for n in range(32)
    ]
    budget_root = files.document("sharing-binding-budget.mlb", "mlb", [
        *share_shared,
        {"section": personal_sec},
        occ3, occ1, former2, ver_rec, rev_open, rev_remove, *traces, base_rec, *budget_bindings,
    ])
    files.run(budget_root)
    files.run("extract", budget_root, playlist, out, "--transform-bytes", "60000", code=3, rule="RESOURCE-REFUSED")
    assert not out.exists() and not list(files.root.glob(".mdm-stage-*"))
    budget_report = files.run("extract", budget_root, playlist, out, "--transform-bytes", "131072", "--metrics")
    files.run(out)
    budget_metrics = json.loads(budget_report.stderr.splitlines()[-1])
    assert budget_metrics["peak_retained_bytes"] > 60000, budget_metrics
    assert len(files.bodies(files.inspect(out), "binding")) == 32
    out.unlink()

    # Explicit empty version.sources contains no source index to strip and stays
    # [] when the extracted header lacks a concrete sources table.
    no_sources_sec = {k: v for k, v in personal_sec.items() if k != "sources"}
    occ3_nosrc = {"occurrence": {**occ3["occurrence"], "source": {"raw": "passage"}}}
    occ1_nosrc = {"occurrence": {**occ1["occurrence"], "source": {"raw": "second"}}}
    former2_nosrc = {"former": {**former2["former"], "source": {"raw": "former passage"}}}
    ver_empty_src = row("version", observed=[0, 1, 2], sources=[], extensions={"test.ver": 1})
    empty_sources_root = files.document("sharing-empty-version-sources.mlb", "mlb", [
        *share_shared,
        {"section": no_sources_sec},
        occ3_nosrc, occ1_nosrc, former2_nosrc, ver_empty_src, rev_open, rev_remove, *traces, base_rec, *bindings,
    ])
    files.run(empty_sources_root)
    files.run("extract", empty_sources_root, playlist, out)
    files.run(out)
    extracted_empty = files.inspect(out)
    assert "sources" not in extracted_empty[0]["header"]
    assert files.bodies(extracted_empty, "version")[0]["sources"] == []
    out.unlink()

    withheld_empty_root = files.document("sharing-withheld-empty-version-sources.mlb", "mlb", [
        *share_shared,
        {"section": personal_sec},
        occ3, occ1, former2, ver_empty_src, rev_open, rev_remove, *traces, base_rec, *bindings,
    ])
    withheld_empty_tip = sharing_delta("sharing-withheld-empty-version-sources-tip.mlb",
                                       withheld_empty_root, 2, ["personal"])
    files.run(withheld_empty_tip, "--base", withheld_empty_root)
    files.run("extract", withheld_empty_tip, playlist, out, "--base", withheld_empty_root)
    files.run(out)
    extracted_withheld_empty = files.inspect(out)
    assert extracted_withheld_empty[0]["header"]["sources"] == {"$withheld": "unclassified"}
    assert files.bodies(extracted_withheld_empty, "version")[0]["sources"] == []
    out.unlink()


def nested_projection(files):
    recording, artist, release = identity("recording"), identity("artist"), identity("release")
    media = [{"position": 1, "tracks": [{"id": identity("track"), "position": 1, "title": "carried",
              "credits": [{"artist": artist, "name": "credited"}],
              "extensions": {"test.note": {"$tag": [1835300712, "opaque"]}}}]}]
    claim = row("evidence", subject=release, kind="claim/1", attribution={"label": "private-source"},
                method="test", at=0, value={"member": "media", "value": media})
    public_claim = row("evidence", 2, subject=recording, kind="claim/1",
                       attribution={"label": "private-source"}, method="test", at=0,
                       value={"member": "title", "value": "kept"})
    retained = link(1, identity("track"), recording, "plays-recording", state="accepted")
    source = files.document("nested.mzt", "mzt", [header("mzt"), row("artist"),
        row("release", media=media), row("recording"), claim, public_claim, retained, *places(recording, 1)])
    out = files.root / "nested-share.mzt"
    files.run("project", source, out, "--include", "personal")
    inspected = files.inspect(out)
    results = files.bodies(inspected, "evidence")
    assert [e["id"] for e in results] == [identity("evidence", 2)], "immutable claim leaked"
    assert results[0]["attribution"]["label"] == {"$withheld": "private"}
    assert files.bodies(inspected, "release")[0]["media"][0]["tracks"][0]["extensions"] == {
        "$withheld": "unclassified"}
    out.unlink()


def episode_dependencies(files):
    source_name = "vectors/valid/bundle-section-histories/doc.mlb.jsonl"
    rows = [json.loads(line) for line in files.contract.extractfile(source_name)]
    notes = [{"ext": {"kind": "test.episode-note/1", "about": [identity("episode", n)],
                      "value": {"$tag": [60000, n]}}} for n in (1, 2)]
    source = files.document("episodes.mlb", "mlb", [*rows[:2], *notes, *rows[2:-1]])
    out = files.root / "episode-section.mzt"
    files.run("extract", source, identity("playlist"), out)
    extracted = files.inspect(out)
    assert extracted[0]["header"]["history"] == "full"
    assert len(files.bodies(extracted, "trace")) == 1
    assert files.bodies(extracted, "ext") == [notes[0]["ext"]], "selected episode note disappeared"
    out.unlink()


def generic_recording(files):
    recording, previous = identity("recording"), identity("recording", 2)
    history, listener = identity("history"), identity("listener")
    listen = row("listen", history=history, origin=identity("origin"), recording=recording,
                 at={"utc": 0, "precision": "millisecond", "anchor": "start"}, witness="native-player")

    def playback(target):
        return row("evidence", subject=identity("listen"), kind="playback/1",
                   value={"previous": target}, attribution={}, method="native", at=0)

    mhm = archive_header("mhm", histories=[history], listeners=[listener])
    records = [mhm, row("recording"), row("recording", 2),
               row("history", listener=listener, kind="native"), listen, playback(previous)]
    source = files.document("generic.mhm", "mhm", records)
    out = files.root / "shared.mhm"
    files.run("project", source, out, "--include", "personal")
    output = files.inspect(out)
    assert [body["id"] for body in files.bodies(output, "recording")] == [recording, previous]
    assert files.bodies(output, "evidence")[0]["value"]["previous"] == previous
    out.unlink()
    mhm["header"]["coverage"]["causal_history"] = "partial"
    causal = link(1, recording, "musicbrainz-recording:00000000-0000-0000-0000-000000000001",
                  "identified-by", supersedes=[identity("link", 2)])
    source = files.document("partial.mhm", "mhm", [*records, causal])
    files.run("project", source, out, "--include", "personal")
    assert files.inspect(out)[0]["header"]["coverage"]["causal_history"] == "partial"
    out.unlink()
    # MHM may carry a typed previous in a prefix without an MHM record form.
    records.pop(2)
    external = identity("playlist")
    records[-1] = playback(external)
    files.run("project", files.document("external.mhm", "mhm", records), out, "--include", "personal")
    assert files.bodies(files.inspect(out), "evidence")[0]["value"]["previous"] == external
    out.unlink()
    # A concrete selected recording remains the original foreign ID.
    derived = link(1, recording, previous, "same-as", state="accepted",
                   sensitivity="private-derived", private_derived=recording)
    records.append(derived)
    source = files.document("derived.mhm", "mhm", records)
    files.run("project", source, out, "--include", "personal", code=1, rule="PRIV-SHARING-PRIVATE-DERIVED")
    assert not out.exists()


def check_sharing(files):
    private_dir = files.root
    out = private_dir / "projected"
    playlist = identity("playlist")
    recording = identity("recording")
    private = header("mzt")
    private["header"]["sources"] = [{"locator": "source"}]
    sample = places(recording, 3, 1)
    sample[0]["occurrence"].update(bound_to=identity("file"), source={"source": 0, "raw": "original"},
                                    text="opaque note")
    sample += [row("occurrence", 2, recording=None, status="unresolved", display={"title": "unresolved"},
                   text={"$withheld": "personal"})]
    private_evidence = row("evidence", subject=recording, kind="provider-row/1", method="synthetic",
                           attribution={"label": "protected attribution"}, at=0,
                           value={"$json": {"raw": "protected evidence"}})
    ext = {"ext": {"kind": "test.opaque/1", "about": [playlist], "value": {"$withheld": {"opaque": 19}}}}
    file = row("file", locator="file:///synthetic-private/music")
    src = files.document("projection.mzt", "mzt", [private, row("recording"), file, private_evidence, *sample, ext])
    report = files.run("project", src, out, "--include", "unclassified", "--metrics")
    records = files.inspect(out)
    assert not files.bodies(records, "file") and not files.bodies(records, "evidence"), "private evidence leaked"
    saved = files.bodies(records, "occurrence")
    assert [body["id"] for body in saved] == [identity("occurrence", n) for n in (3, 1, 2)]
    assert saved[0]["bound_to"] == {"$withheld": "private"}
    assert saved[0]["source"] == {"source": 0, "raw": "original"}
    assert saved[2]["recording"] is None and saved[2]["text"] == {"$withheld": "personal"}
    assert files.bodies(records, "ext") == [ext["ext"]]
    metrics = json.loads(report.stderr.splitlines()[-1])
    assert metrics["serialized_bytes"] == src.stat().st_size
    assert metrics["staged_bytes"] == metrics["emitted_bytes"] == out.stat().st_size
    assert metrics["peak_retained_bytes"] > 0 and metrics["playlist_fields_withheld"]
    print("Synthetic playlist share metrics", metrics)
    out.unlink()

    for vector in ("history-full", "history-control-comment", "content-hash", "unresolved-missing"):
        src = files.pinned(vector, "mzt")
        original = files.inspect(src)
        result = files.run("project", src, out, "--include", "unclassified")
        output = files.inspect(out)
        if isinstance(original[0]["header"].get("history"), str):
            assert b"history-omitted\n" in result.stderr
            assert "history-omitted" in output[0]["header"]["losses"]
        assert [b["id"] for b in files.bodies(output, "occurrence")] == [
            b["id"] for b in files.bodies(original, "occurrence")]
        assert not any(kind in rec for rec in output for kind in ("trace", "revision", "former", "version"))
        out.unlink()

    for suffix in ("default-empty", "personal"):
        prefix = f"conformance/scenarios/project-history-{suffix}"
        src = files.input(f"{prefix}/input-0.mhm")
        before = files.inspect(src)
        included = ["--include", "personal"] if suffix == "personal" else []
        files.run("project", src, out, *included)
        output = files.inspect(out)
        scenario = json.load(files.contract.extractfile(f"{prefix}/scenario.json"))
        bodies = {body["id"]: body for rec in output for body in rec.values() if "id" in body}
        for check in scenario["assertions"]:
            kind = check["kind"]
            if kind == "header_equals":
                assert output[0]["header"][check["member"]] == check["value"]
            elif kind == "present_id":
                assert check["id"] in bodies
            elif kind == "absent_id":
                assert check["id"] not in bodies
            elif kind == "member_equals":
                assert bodies[check["id"]][check["member"]] == check["value"]
        assert output[0]["header"]["generation"] == before[0]["header"]["generation"]
        assert output[0]["header"]["profile"] == "sharing"
        out.unlink()

    native = files.input("profiles/org.muzaiten/vectors/valid/history-native-muzaiten/doc.mhm")
    personal = ["--profile", "muzaiten", "--include", "personal"]
    files.run("project", native, out, *personal)
    assert not any(b["kind"].startswith("org.muzaiten.") for b in files.bodies(files.inspect(out), "evidence"))
    out.unlink()
    files.run("project", native, out, *personal, "--include", "unclassified")
    evidence = files.bodies(files.inspect(out), "evidence")       # core-only recipient
    assert any(b["kind"] == "org.muzaiten.radio-pick/1" for b in evidence)
    assert not any(b["kind"] == "org.muzaiten.native-row/1" for b in evidence)
    out.unlink()
    alias_input = files.input("conformance/scenarios/sharing-private-derived/input-0.mzt")
    files.run("project", alias_input, out)
    assert files.inspect(out)[0]["header"]["projection"] == {"included": []}
    assert [r["id"] for r in files.bodies(files.inspect(out), "recording")] == [recording]
    out.unlink()
    files.run("project", alias_input, out, "--include", "public")
    assert files.inspect(out)[0]["header"]["projection"] == {"included": ["public"]}
    out.unlink()
    files.run("project", alias_input, out, "--include", "public", "--include", "personal")
    assert files.inspect(out)[0]["header"]["projection"] == {"included": ["personal", "public"]}
    out.unlink()
    selected = files.inspect(alias_input)[:-1]
    files.bodies(selected, "occurrence")[0]["recording"] = identity("recording", 2)
    source = files.document("selected-private-alias.mzt", "mzt", selected)
    files.run("project", source, out, code=1, rule="PRIV-SHARING-PRIVATE-DERIVED")
    files.run("project", alias_input, out, "--include", "private", code=2)
    assert not out.exists()
    generic_recording(files)


def resources(files, controls):
    source = files.pinned("minimal", "mzt")
    size = source.stat().st_size
    files.run("mzt-route", source, "--serialized-bytes", str(size))
    files.run("mzt-route", source, "--serialized-bytes", str(size - 1), code=3, rule="RESOURCE-REFUSED")
    files.run(source)  # Strict reading has an independent serialized admission boundary.
    same_name = files.input("dump", source.read_bytes())
    legacy = subprocess.run([files.cli, same_name.name, "--profile", "core"], cwd=files.root,
                            capture_output=True, timeout=20)
    assert legacy.returncode == 0 and json.loads(legacy.stdout)["format"] == "mzt", legacy.stderr
    source_h = files.pinned("history-minimal", "mhm")
    files.run("mzt-route", source_h, code=1, rule="MZT-ROUTE-CARRIER")

    target = files.root / "destination"
    good = files.run("dump", source).stdout
    invalid = files.input("late-invalid.mzt", source.read_bytes() + b"\x00")
    files.run("dump", invalid, code=1)
    files.run("dump", invalid, target, code=1)
    assert not target.exists()
    broken_trailer = json.loads(good.splitlines()[-1])
    broken_trailer["trailer"]["sha256"]["$bytes"] = "00" * 32
    invalid_twin = files.input("late-invalid.jsonl", b"\n".join(good.splitlines()[:-1]) +
                               b"\n" + json.dumps(broken_trailer).encode() + b"\n")
    files.run("build", invalid_twin, target, code=1, rule="TRAILER-DIGEST")
    assert not target.exists()
    for arg in ("--staging-bytes", "--output-bytes", "--twin-line-bytes", "--transform-bytes"):
        files.run("dump", source, arg, "0", code=3, rule="RESOURCE-REFUSED")
    files.run("project", source, target, "--output-bytes", "1", code=3, rule="RESOURCE-REFUSED")
    assert not target.exists()
    private = header("mzt")
    private["header"]["extensions"] = {"test.compressible": "x" * 300_000}
    compressed = files.document("compressed.mzt", "mzt", [private])
    assert compressed.stat().st_size < 1024
    files.run("project", compressed, target, "--serialized-bytes", "1024",
              "--transform-bytes", "65536", code=3, rule="RESOURCE-REFUSED")
    assert not target.exists()

    target.write_bytes(b"existing")
    files.run("dump", source, target, code=2, rule="OUTPUT-EXISTS")
    files.run("project", invalid, target, code=1)
    assert target.read_bytes() == b"existing"
    target.unlink()
    commands = [subprocess.Popen([files.cli, "dump", source, target], stdout=subprocess.PIPE,
                                 stderr=subprocess.PIPE) for _ in range(5)]
    results = [(process.communicate(timeout=20), process.returncode) for process in commands]
    assert sorted(code for _, code in results) == [0, 2, 2, 2, 2], results
    assert target.read_bytes() == good
    target.unlink()
    cancelled = files.root / "cancel"
    cancelled.mkdir()
    alias_vector = files.input(
        "alias-external-endpoint.mzt",
        files.contract.extractfile("vectors/valid/alias-external-endpoint/doc.mzt").read(),
    )
    subprocess.run([controls, source, cancelled, alias_vector], check=True, timeout=20)
    assert not list(files.root.glob(".mdm-stage-*"))
    print("Route boundary, late corruption, cancellation, budget and publication controls passed")


def main():
    cli, codec, contract, controls = sys.argv[1:5]
    cases = sys.argv[5:] or ["twins", "extract", "share", "resources"]
    if unknown := set(cases) - {"twins", "extract", "share", "resources"}:
        sys.exit(f"Unknown transform case: {sorted(unknown)}")
    with TemporaryDirectory() as directory, tarfile.open(contract, "r:gz") as archive:
        files = Files(Path(cli).resolve(), Fixture(Path(codec).resolve()), Path(directory), archive)
        if "twins" in cases:
            twins(files)
        if "extract" in cases:
            check_extract(files)
            bundle_dependencies(files)
            episode_dependencies(files)
        if "share" in cases:
            check_sharing(files)
            nested_projection(files)
        if "resources" in cases:
            resources(files, Path(controls).resolve())


if __name__ == "__main__":
    main()
