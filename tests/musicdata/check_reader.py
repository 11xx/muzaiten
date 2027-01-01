"""Check the native reader at its file entry using offline synthetic documents."""

from collections import Counter
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory
import threading

from check_structure import Fixture, header, identity, memory_limit, stress_documents


class Native:
    def __init__(self, executable, directory):
        self.executable = executable
        self.directory = directory

    def check(self, name, data, expected, *options, diagnostics=(), limited=False):
        path = self.directory / "input"
        path.write_bytes(data)
        self.check_file(name, path, expected, *options, diagnostics=diagnostics, limited=limited)

    def check_file(self, name, path, expected, *options, diagnostics=(), limited=False):
        result = subprocess.run([self.executable, *options, path], capture_output=True, timeout=25,
                                preexec_fn=memory_limit if limited else None)
        if expected in ("mzt", "mhm", "mlb"):
            assert result.returncode == 0 and not result.stderr, (name, result)
            report = json.loads(result.stdout)
            assert report["format"] == expected, (name, report)
            if diagnostics and isinstance(diagnostics[0], str):
                assert sorted(row["rule"] for row in report["diagnostics"]) == sorted(diagnostics), (name, report)
            else:
                assert report["diagnostics"] == list(diagnostics), (name, report)
        elif isinstance(expected, dict):
            assert result.returncode == 1 and not result.stdout, (name, result)
            assert json.loads(result.stderr) == expected, (name, expected, result)
        else:
            status = {"RESOURCE-REFUSED": 3, "FRAME-IO": 2}.get(expected, 1)
            assert result.returncode == status and not result.stdout, (name, expected, result)
            actual = result.stderr.decode().strip()
            if actual.startswith("{"):
                actual = json.loads(actual)["rule"]
            rules = expected if isinstance(expected, tuple) else (expected,)
            assert actual in rules, (name, rules, actual)

    def ancestor(self, name, data):
        path = self.directory / name
        path.write_bytes(data)
        return str(path)


def corpus(native, archive):
    counts = Counter()
    # First-rule order is unspecified. These cases also violate the listed rule.
    alternatives = {
        "EVIDENCE-SHAPE--audio-other": "ID-KIND",
    }
    mismatches = []
    with tarfile.open(archive, "r:gz") as source:
        for entry in source.getmembers():
            root = entry.name.rsplit("/", 1)[0]
            name = root.rsplit("/", 1)[-1]
            suffix = Path(entry.name).suffix
            if entry.name.startswith("vectors/invalid/") and entry.name.endswith("/doc.bin"):
                rule = json.load(source.extractfile(root + "/expect.json"))["rule"]
                expected = (rule, alternatives[name]) if name in alternatives else rule
                try:
                    native.check(name, source.extractfile(entry).read(), expected)
                except AssertionError as error:
                    mismatches.append(error.args)
                counts["invalid"] += 1
            if suffix not in (".mzt", ".mhm", ".mlb") or not entry.name.endswith("/doc" + suffix):
                continue
            data = source.extractfile(entry).read()
            if entry.name.startswith("vectors/valid/"):
                group, diagnostics, profile = "valid", (), "core"
            elif entry.name.startswith("vectors/diagnostic/"):
                group, profile = "diagnostic", "core"
                diagnostics = json.load(source.extractfile(root + "/expect.json"))["rules"]
            elif entry.name.startswith("profiles/org.muzaiten/vectors/valid/"):
                group, diagnostics, profile = "profile", (), "muzaiten"
            else:
                continue
            try:
                native.check(name, data, suffix[1:], "--profile", profile, diagnostics=diagnostics)
                if profile != "core":
                    native.check(name, data, suffix[1:])
            except AssertionError as error:
                mismatches.append(error.args)
            counts[group] += 1
    assert counts == dict(valid=136, invalid=294, diagnostic=4, profile=2), counts
    for mismatch in mismatches:
        print(mismatch, file=sys.stderr)
    assert not mismatches, f"{len(mismatches)} mismatches"
    print("Native pinned file results:", dict(counts))


def row(record, index=1, **fields):
    return {record: dict(id=identity(record, index), **fields)}


def places(recording, *indexes):
    return [row("occurrence", index, recording=recording, status="resolved", display={})
            for index in indexes]


def link(index, source, target, relation, **more):
    body = dict(origin=identity("origin"), at=0, supersedes=[], state="candidate",
                relation=relation, to=target, **{"from": source})
    body.update(more)
    return row("link", index, **body)


def annotation(index, subject, **more):
    body = dict(origin=identity("origin"), at=0, supersedes=[], state="set",
                listener=identity("listener"), subject=subject, kind="rating/1", value=50)
    body.update(more)
    return row("annotation", index, **body)


def archive_header(carrier, number=1, **inventory):
    result = header(carrier)
    body = result["header"]
    body["generation"] = identity("generation", number)
    body["inventory"].update(inventory)
    if carrier == "mhm":
        body["selection"].update(inventory)
    return result


def digest(fixture, data):
    records = fixture.helper("frames", data=data)
    # A generated trailer has one final sha256 byte string.
    return records[-32:].hex()


def witnesses(native, fixture, selected=None):
    count = 0

    def check(name, carrier, records, result=None, *options, **kwargs):
        nonlocal count
        if selected is None or selected == name:
            data = fixture.document(carrier, *records)
            native.check(name, data, result or carrier, *options, **kwargs)
            count += 1

    mzt = header("mzt")
    mhm = header("mhm")
    mlb = header("mlb")
    section = {"section": {key: mzt["header"][key] for key in ("playlist", "revision", "kind")}}
    playlist = identity("playlist")
    recording, other = identity("recording"), identity("recording", 2)
    listener, history = identity("listener"), identity("history")
    rec = row("recording")
    one, two = places(recording, 1, 2)
    duplicate = [mzt, rec, one, two]
    opaque = {"ext": dict(kind="example.payload/1", about=[playlist], value={"$tag": [1835300712, 17]})}

    for carrier, empty in (("mzt", mzt), ("mhm", mhm), ("mlb", mlb)):
        check(f"empty-{carrier}", carrier, [empty])
    check("repeated-occurrences", "mzt", duplicate)
    check("repeated-occurrences-reordered", "mzt", [mzt, rec, two, one])
    check("duplicate-occurrence-id", "mzt", [mzt, rec, one, one], "ID-DUP")
    # A saved order is indexed over occurrences, so deduplicating by recording breaks its newest order.
    saved_header = {"header": {**mzt["header"], "history": "orders"}}
    snapshot = row("revision", cause="snapshot", order=[0, 1])
    check("repeated-occurrence-history", "mzt", [saved_header, rec, one, two, snapshot])
    check("collapsed-occurrence-order", "mzt", [saved_header, rec, one, snapshot], "HIST-SEGMENTS")
    check("missing-binding-target", "mzt", [mzt, rec, {"occurrence": {
        **one["occurrence"], "bound_to": identity("listing")}}], "ID-REF-UNRESOLVED")
    check("unreachable-recording", "mzt", [mzt, rec, row("recording", 2), one], "CLOSURE-UNREACHABLE")
    check("disconnected-bundle-holdings", "mlb", [mlb, rec, row("recording", 2)])
    check("external-alias-left", "mzt", [mzt, row("recording", 2),
          link(1, recording, other, "same-as"), *places(other, 1)])
    check("external-alias-right", "mzt", [mzt, rec, link(1, recording, other, "same-as"), one])
    check("external-both-alias-bundle", "mlb", [mlb, link(1, recording, other, "same-as")])
    check("opaque-relation-to", "mzt", [mzt, rec, link(1, recording, "not a reference", "example.custom"), one])
    key = "isrc:gb-aaa-12-34567"
    check("retain-malformed-candidate-key", "mzt", [mzt, rec, link(1, recording, key, "identified-by"), one])
    check("reject-accepted-malformed-key", "mzt", [mzt, rec, link(1, recording, key, "identified-by",
          state="accepted"), one], "IDENTIFIER-PROFILE")
    check("ambiguous-standard-keys", "mzt", [mzt, rec, row("recording", 2),
          link(1, recording, "isrc:GBAAA1234567", "identified-by", state="accepted"),
          link(2, other, "isrc:GBAAA1234567", "identified-by", state="accepted"), *places(recording, 1),
          *places(other, 2)])
    check("out-of-range-rating", "mzt", [mzt, rec, annotation(1, recording, value=101), one], "RATING-RANGE")
    check("bad-direct-optional-marker", "mzt", [mzt, rec,
          annotation(1, recording, kind="example.unknown/1", value={"$withheld": 17}), one],
          "PRIV-WITHHELD-PAYLOAD")
    check("opaque-child-marker", "mzt", [mzt, rec,
          annotation(1, recording, kind="example.unknown/1", value=[{"$tag": [1835300712, 17]}]), one])
    check("opaque-ext-marker", "mzt", [mzt, opaque])
    check("precondition-match", "mzt", [{"header": {
        **mzt["header"], "base_revision": identity("revision")}}], None,
        "--current-revision", identity("revision"))
    check("precondition-stale", "mzt", [{"header": {
        **mzt["header"], "base_revision": identity("revision")}}], "PRECONDITION-STALE",
        "--current-revision", identity("revision", 2))
    check("precondition-marker", "mzt", [{"header": {
        **mzt["header"], "base_revision": {"$withheld": "personal"}}}], None,
        "--current-revision", identity("revision", 2))

    cross = identity("annotation", 2)
    one_id = identity("annotation")
    edit = identity("edit")
    cases = [
        annotation(1, recording, edit=edit, supersedes=[cross, cross]),
        annotation(2, recording, edit=edit, listener=identity("listener", 2), value=51),
    ]
    check("cross-key-multiplicity-and-edit", "mzt", [mzt, rec, *cases, one], diagnostics=[
        dict(rule="CLAIM-CROSS-KEY", id=one_id, parent=cross),
        dict(rule="CLAIM-CROSS-KEY", id=one_id, parent=cross),
        dict(rule="CLAIM-EDIT-INCOHERENT", id=one_id, parent=edit),
        dict(rule="CLAIM-EDIT-INCOHERENT", id=cross, parent=edit),
    ])
    check("same-key-cycle-distinct-edges", "mzt", [mzt, rec,
          annotation(1, recording, supersedes=[cross, cross]),
          annotation(2, recording, supersedes=[one_id]), one], diagnostics=[
              dict(rule="CLAIM-CYCLE", id=one_id, parent=cross),
              dict(rule="CLAIM-CYCLE", id=cross, parent=one_id)])
    check("coherent-edit-refinement", "mzt", [mzt, rec, annotation(1, recording, edit=edit),
          annotation(2, recording, edit=edit, listener=identity("listener", 2), value={"$withheld": "personal"}), one])

    def share(base, *classes):
        return {"header": {**base["header"], "profile": "sharing", "projection": {"included": classes}}}

    native_rating = row("evidence", subject=recording, kind="org.muzaiten.tag-rating/1",
                        value={"rating": 3, "source": "tag"}, attribution={}, method="tag", at=0,
                        **{"class": "personal"})
    check("personal-extension-needs-core-admission", "mzt", [share(mzt, "personal"), rec, native_rating, one],
          "PRIV-SHARING-UNDECLARED", "--profile", "muzaiten")
    check("personal-extension-dual-admission", "mzt",
          [share(mzt, "personal", "unclassified"), rec, native_rating, one], None, "--profile", "muzaiten")
    check("core-opaque-without-declaration", "mzt", [share(mzt, "unclassified"), rec,
          {"evidence": {k: v for k, v in native_rating["evidence"].items() if k != "class"}}, one])
    check("profile-requires-declaration", "mzt", [mzt, rec,
          {"evidence": {k: v for k, v in native_rating["evidence"].items() if k != "class"}}, one],
          "PROFILE-CLASS", "--profile", "muzaiten")
    check("profile-kind-in-wrong-record", "mzt", [mzt, rec,
          annotation(1, recording, kind="org.muzaiten.tag-rating/1", **{"class": "personal"}), one],
          "PROFILE-SHAPE", "--profile", "muzaiten")
    check("private-attribution-scope-requires-private-evidence", "mzt", [mzt, rec, {"evidence": {
          **native_rating["evidence"], "attribution": {"scope": "private"}}}, one], "PRIV-ATTRIBUTION-KEY")
    artwork = row("artwork")
    art_link = link(1, recording, identity("artwork"), "depicted-by")
    file_rec = row("file", locator="file:///synthetic/cover.jpg")
    conn_rec = row("connection", service="example.service")
    priv_img_val = {"source": {"sidecar": {"locator": "cover.jpg"}}, "sha256": {"$bytes": "ab" * 32}}
    cat_img_val = {"service": "example.service", "key": "cover-1", "sha256": {"$bytes": "ab" * 32}}
    cat_meta_val = {"service": "example.service", "key": "meta-1", "fields": {"title": "Example"}}
    check("private-image-file-attribution-ref", "mzt", [mzt, rec, file_rec, artwork,
          row("evidence", subject=identity("artwork"), kind="private-image/1", value=priv_img_val,
              attribution={"ref": identity("file")}, method="scan", at=0), art_link, one])
    check("private-image-connection-attribution-ref", "mzt", [mzt, rec, conn_rec, artwork,
          row("evidence", subject=identity("artwork"), kind="private-image/1", value=priv_img_val,
              attribution={"ref": identity("connection")}, method="scan", at=0), art_link, one])
    check("private-image-bad-typeid-attribution-ref", "mzt", [mzt, rec, artwork,
          row("evidence", subject=identity("artwork"), kind="private-image/1", value=priv_img_val,
              attribution={"ref": "not-a-typeid"}, method="scan", at=0), art_link, one], "ID-TYPEID")
    check("catalogue-image-non-listing-attribution-ref", "mzt", [mzt, rec, file_rec, artwork,
          row("evidence", subject=identity("artwork"), kind="catalogue-image/1", value=cat_img_val,
              attribution={"ref": identity("file")}, method="scan", at=0), art_link, one], "ID-KIND")
    check("catalogue-metadata-non-listing-attribution-ref", "mzt", [mzt, rec, file_rec,
          row("evidence", subject=recording, kind="catalogue-metadata/1", value=cat_meta_val,
              attribution={"ref": identity("file")}, method="scan", at=0), one], "ID-KIND")
    check("no-private-declaration-with-marker", "mzt", [share(mzt, "personal", "unclassified"),
          rec, annotation(1, recording, kind="example.unknown/1", value={"$withheld": "private"},
                          **{"class": "private"}), one], "PRIV-SHARING-PRIVATE-MEMBER")
    check("opaque-marker-does-not-hide-ext", "mzt", [share(mzt), opaque], "PRIV-SHARING-UNDECLARED")
    check("share-marked-private-member", "mzt", [share(mzt), rec, {"occurrence": {
          **one["occurrence"], "bound_to": {"$withheld": "private"}}}])

    selected_history = archive_header("mhm", listeners=[listener], histories=[history])
    hist = row("history", listener=listener, kind="native")
    heard = row("listen", history=history, origin=identity("origin"), recording=recording,
                witness="manual", at={"precision": "second", "utc": -1000, "anchor": "unknown"},
                occurrence=identity("occurrence"))
    check("mhm-external-occurrence", "mhm", [selected_history, rec, hist, heard])
    playback = row("evidence", subject=identity("listen"), kind="playback/1", at=0, method="read",
                   value={"previous": identity("listen", 2)}, attribution={})
    check("mhm-typed-playback-reference", "mhm", [selected_history, rec, hist, heard, playback], "MHM-CLOSURE")
    def with_previous(target):
        return {"evidence": {**playback["evidence"], "value": {"previous": target}}}

    check("mhm-playback-carried-recording", "mhm",
          [selected_history, rec, hist, heard, with_previous(recording)])
    check("mhm-playback-missing-recording", "mhm",
          [selected_history, rec, hist, heard, with_previous(other)], "MHM-CLOSURE")
    check("mlb-internal-occurrence", "mlb",
          [archive_header("mlb", listeners=[listener], histories=[history]), rec, hist, heard], "MLB-CLOSURE")
    cited = row("evidence", subject=identity("listen", 2), kind="example.unknown/1",
                at=0, method="read", value="opaque", attribution={})
    support = row("listen", 2, **{k: v for k, v in heard["listen"].items() if k not in ("id", "occurrence", "recording")})
    history2 = identity("history", 2)
    support["listen"]["history"] = history2
    scope = archive_header("mhm", listeners=[listener], histories=[history, history2])
    scope["header"]["selection"]["histories"] = [history]
    hist2 = row("history", 2, listener=listener, kind="native")
    cause = annotation(1, recording, cites=[identity("evidence")])
    check("mhm-cited-listen-is-support", "mhm", [scope, rec, hist, hist2, heard, support, cited, cause])
    support_sibling = row("listen", 3, **{k: v for k, v in support["listen"].items() if k != "id"})
    check("mhm-support-does-not-expand-history", "mhm",
          [scope, rec, hist, hist2, heard, support, support_sibling, cited, cause], "MHM-TIERS")
    ext_id = identity("ext")
    no_about = {"ext": dict(kind="example.config/1", id=ext_id, value=None)}
    holder = archive_header("mhm", listeners=[listener])
    check("mhm-subjectless-even-when-cited-as-support", "mhm", [
        holder, annotation(1, ext_id, kind="example.unknown/1"), no_about], "EXT-SUBJECTLESS")

    bundle_section = archive_header("mlb", playlists=[playlist])
    check("bundle-section-closure", "mlb", [bundle_section, rec, section, one])
    check("bundle-section-missing-context", "mlb", [bundle_section, section, one], "MLB-CLOSURE")
    check("bundle-configuration", "mlb", [mlb, no_about])
    check("bundle-configuration-duplicates", "mlb", [mlb, no_about, {"ext": {
        **no_about["ext"], "id": identity("ext", 2)}}], "MLB-CONFIG")

    if selected is None or selected.startswith("chain-"):
        def segment(number, parent, data, **inventory):
            obj = archive_header("mlb", number, **inventory)
            obj["header"]["base"] = dict(generation=identity("generation", parent),
                                         sha256={"$bytes": digest(fixture, data)})
            return obj

        def chain_check(name, records, result, *parents, options=(), **kwargs):
            check(name, "mlb", records, result, *[part for path in parents for part in ("--base", path)],
                  *options, **kwargs)

        root_data = fixture.document("mlb", mlb, rec)
        root = native.ancestor("root", root_data)
        delta = segment(2, 1, root_data, playlists=[playlist])
        chain_check("chain-resolved-ancestor-reference", [delta, section, one], "mlb", root)
        check("chain-cumulative-decoded-budget", "mlb", [delta, section, one], "RESOURCE-REFUSED",
              "--base", root, "--budget-bytes", str(len(fixture.helper("frames", data=root_data))))
        chain_check("chain-mandatory-base", [delta, section, one], "MLB-CHAIN")
        point = dict(generation=identity("generation"), sha256=digest(fixture, root_data))
        missing = str(native.directory / "missing.mlb")
        broken = dict(rule="MLB-CHAIN", cause="FRAME-IO", recovery_point=point)
        chain_check("chain-missing-intermediate", [delta, section, one], broken, root, missing)
        chain_check("chain-missing-root", [delta, section, one], {**broken, "recovery_point": None}, missing)
        if selected in (None, "chain-missing-tip"):
            native.check_file("chain-missing-tip", missing, broken, "--base", root)
            count += 1
        damaged = native.ancestor("damaged.mlb", root_data[:-1])
        chain_check("chain-first-failure-before-gap", [delta, section, one], dict(
            rule="MLB-CHAIN", cause="FRAME-TRUNCATED", recovery_point=None), damaged, missing)
        if selected in (None, "chain-standalone-missing-input"):
            native.check_file("chain-standalone-missing-input", missing, "FRAME-IO")
            count += 1
        mismatch = dict(rule="MLB-CHAIN", cause="MLB-CHAIN", recovery_point=point)
        stale = {"header": {**delta["header"], "base": {
            **delta["header"]["base"], "sha256": {"$bytes": "12" * 32}}}}
        chain_check("chain-stale-digest", [stale, section, one], mismatch, root)
        chain_check("chain-generation-reuse", [{"header": {
            **delta["header"], "generation": identity("generation")}}, section, one], mismatch, root)
        chain_check("chain-profile-change", [{"header": {**delta["header"], "profile": "sharing",
            "coverage": {"current_state": "partial", "causal_history": "complete"},
            "projection": {"included": ["personal"]}}}, section, one], mismatch, root)
        broken = native.ancestor("broken", root_data[:-1])
        chain_check("chain-truncated-root", [delta, section, one],
                    dict(rule="MLB-CHAIN", cause="FRAME-TRUNCATED", recovery_point=None), broken)
        delta_data = fixture.document("mlb", delta, section, one)
        mid = native.ancestor("mid", delta_data)
        tip = segment(3, 2, delta_data)
        chain_check("chain-three-segments", [tip], "mlb", root, mid)
        chain_check("chain-skipped-segment", [tip], mismatch, root)
        chain_check("chain-reversed", [tip], dict(rule="MLB-CHAIN", cause="MLB-CHAIN", recovery_point=None),
                    mid, root)

        marked = annotation(1, recording, value={"$withheld": "personal"})
        root_header = archive_header("mlb", listeners=[listener])
        refined_data = fixture.document("mlb", root_header, rec, marked)
        refined_root = native.ancestor("marked", refined_data)
        next_header = segment(2, 1, refined_data, listeners=[listener])
        chain_check("chain-disclosure-refinement", [next_header, annotation(1, recording)], "mlb", refined_root)
        full_data = fixture.document("mlb", root_header, rec, annotation(1, recording))
        full_root = native.ancestor("full", full_data)
        next_header = segment(2, 1, full_data, listeners=[listener])
        chain_check("chain-immutable-conflict", [next_header, annotation(1, recording, value=51)], "MLB-CHAIN",
                    full_root)
        # The tip cannot be read the first time that it is opened. The same conflict
        # is still found when it is read the second time.
        if selected in (None, "chain-conflict-after-failed-read"):
            tip_data = fixture.document("mlb", next_header, annotation(1, recording, value=51))
            pipe = native.directory / "tip-pipe"
            os.mkfifo(pipe)
            readable = native.directory / "tip-readable"
            readable.write_bytes(tip_data)

            def feed():
                # Opening waits for the first reader, which then waits for the data.
                # By then the name leads to the readable file.
                with open(pipe, "wb", buffering=0) as end:
                    os.replace(readable, pipe)
                    end.write(b"unreadable" * 8)

            writer = threading.Thread(target=feed, daemon=True)
            writer.start()
            native.check_file("chain-conflict-after-failed-read", pipe, "MLB-CHAIN", "--base", full_root)
            writer.join(5)
            assert not writer.is_alive()
            count += 1
        # The fields of a record are kept only when a later document repeats it, so a
        # small tip needs little more memory than its root alone.
        many = [annotation(number, recording) for number in range(1, 401)]
        wide_header = archive_header("mlb", listeners=[listener])
        wide_data = fixture.document("mlb", wide_header, rec, *many)
        wide_root = native.ancestor("wide", wide_data)
        wide_tip = segment(2, 1, wide_data, listeners=[listener])
        chain_check("chain-retains-repeated-records", [wide_tip, many[-1]], "mlb", wide_root,
                    options=("--retained-bytes", str(400 * 700)))
        chain_check("chain-complete-causal-from-base", [next_header, annotation(2, recording,
            supersedes=[identity("annotation")])], "mlb", full_root)
        chain_check("chain-causal-false-completeness", [next_header, annotation(2, recording,
            supersedes=[identity("annotation", 3)])], dict(rule="MLB-CHAIN", cause="MLB-CAUSAL-COMPLETE",
            recovery_point=dict(generation=identity("generation"), sha256=digest(fixture, full_data))), full_root)

        partial = archive_header("mlb", listeners=[listener])
        partial["header"]["coverage"]["causal_history"] = "partial"
        pending = fixture.document("mlb", partial, rec, annotation(1, recording, supersedes=[cross]))
        pending_root = native.ancestor("partial", pending)
        later = segment(2, 1, pending)
        impersonating = {"ext": dict(kind="example.actual-extension/1", id=cross, value=None)}
        chain_check("chain-late-causal-kind", [later, impersonating], dict(rule="MLB-CHAIN", cause="ID-KIND",
            recovery_point=dict(generation=identity("generation"), sha256=digest(fixture, pending))), pending_root)

        full_section = {"section": {**section["section"], "history": "full"}}
        ordered_section = {"section": {**section["section"], "history": "orders"}}
        version = row("version", observed=[0, 1])
        opening = row("revision", cause="first-source-version", order=[0, 1], version=0)
        traces = [{"trace": dict(occurrence=place, episodes=[dict(id=identity("episode", place + 1), version=0)])}
                  for place in (0, 1)]
        prior_data = fixture.document("mlb", bundle_section, rec, full_section, one, two,
                                      version, opening, *traces, {"baseline": {"order": [0, 1]}})
        prior = native.ancestor("prior", prior_data)
        next_order = segment(2, 1, prior_data, playlists=[playlist])
        chain_check("chain-equivalent-opening-causes",
                    [next_order, ordered_section, one, two, snapshot], "mlb", prior)
        chain_check("chain-conflicting-resolved-history", [next_order, ordered_section, two, one, snapshot],
                    dict(rule="MLB-CHAIN", cause="HISTORY-IDENTITY", recovery_point=dict(
                        generation=identity("generation"), sha256=digest(fixture, prior_data))), prior)

        l2 = identity("listener", 2)
        a1, a2, a3, a4 = (identity("annotation", n) for n in (1, 2, 3, 4))
        e1 = identity("edit")
        diag_root_header = archive_header("mlb", listeners=[listener, l2])
        diag_root_data = fixture.document("mlb", diag_root_header, rec,
            annotation(1, recording, edit=e1, supersedes=[a2]),
            annotation(2, recording, edit=e1, listener=l2, value=51),
            annotation(3, recording, supersedes=[a4]),
            annotation(4, recording, supersedes=[a3]))
        diag_root = native.ancestor("diag-root", diag_root_data)
        diag_tip_header = segment(2, 1, diag_root_data)
        chain_check("chain-ancestor-diagnostics", [diag_tip_header], "mlb", diag_root, diagnostics=[
            dict(rule="CLAIM-CROSS-KEY", id=a1, parent=a2),
            dict(rule="CLAIM-CYCLE", id=a3, parent=a4),
            dict(rule="CLAIM-CYCLE", id=a4, parent=a3),
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a1, parent=e1),
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a2, parent=e1),
        ])
        dedup_tip_header = segment(2, 1, diag_root_data, listeners=[listener])
        chain_check("chain-dedup-cross-key", [dedup_tip_header,
            annotation(1, recording, edit=e1, supersedes=[a2])], "mlb", diag_root, diagnostics=[
            dict(rule="CLAIM-CROSS-KEY", id=a1, parent=a2),
            dict(rule="CLAIM-CYCLE", id=a3, parent=a4),
            dict(rule="CLAIM-CYCLE", id=a4, parent=a3),
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a1, parent=e1),
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a2, parent=e1),
        ])

        cross_root_header = archive_header("mlb", listeners=[listener])
        cross_root_header["header"]["coverage"]["causal_history"] = "partial"
        cross_root_data = fixture.document("mlb", cross_root_header, rec,
            annotation(1, recording, edit=e1, supersedes=[a2], value=50))
        cross_root = native.ancestor("cross-root", cross_root_data)
        cross_tip_header = segment(2, 1, cross_root_data, listeners=[l2])
        chain_check("chain-cross-segment-cross-key-and-edit", [cross_tip_header,
            annotation(2, recording, edit=e1, listener=l2, value=51)], "mlb", cross_root, diagnostics=[
            dict(rule="CLAIM-CROSS-KEY", id=a1, parent=a2),
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a1, parent=e1),
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a2, parent=e1),
        ])
        cycle_tip_header = segment(2, 1, cross_root_data, listeners=[listener])
        chain_check("chain-cross-segment-cycle", [cycle_tip_header,
            annotation(2, recording, supersedes=[a1], value=50)], "mlb", cross_root, diagnostics=[
            dict(rule="CLAIM-CYCLE", id=a1, parent=a2),
            dict(rule="CLAIM-CYCLE", id=a2, parent=a1),
        ])

        ref_root_header = archive_header("mlb", listeners=[listener, l2])
        ref_root_data = fixture.document("mlb", ref_root_header, rec,
            annotation(1, recording, edit=e1, value={"$withheld": "personal"}),
            annotation(2, recording, edit=e1, listener=l2, value=51))
        ref_root = native.ancestor("ref-root", ref_root_data)
        ref_tip_header = segment(2, 1, ref_root_data, listeners=[listener])
        chain_check("chain-edit-refinement-coherent", [ref_tip_header,
            annotation(1, recording, edit=e1, value=51)], "mlb", ref_root, diagnostics=[])
        chain_check("chain-edit-refinement-incoherent", [ref_tip_header,
            annotation(1, recording, edit=e1, value=50)], "mlb", ref_root, diagnostics=[
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a1, parent=e1),
            dict(rule="CLAIM-EDIT-INCOHERENT", id=a2, parent=e1),
        ])

    assert count > 0, selected
    print(f"{count} generated reader witnesses")


def capacity(native, fixture):
    data = stress_documents(fixture, 100_000)
    native.check("compact-many-records", data["many"], "mzt", limited=True)
    native.check("malformed-tail-no-success", data["late-truncated"], "FRAME-TRUNCATED", limited=True)
    native.check("per-value-refusal", data["shallow"], "RESOURCE-REFUSED",
                 "--value-bytes", str(4 * 1024 * 1024), limited=True)
    native.check("decoded-work-refusal", data["many"], "RESOURCE-REFUSED", "--budget-bytes", "1024", limited=True)
    native.check("retained-graph-refusal", data["many"], "RESOURCE-REFUSED", "--retained-bytes", "1024", limited=True)
    start = fixture.record(header("mzt"))
    extra = fixture.record({"ext": dict(kind="example.payload/1", about=[identity("playlist")], value=None)})
    payload_size = 3_500_000
    raw = start + extra[:-1] + b"\x5a" + payload_size.to_bytes(4, "big") + b"9" * payload_size
    large = fixture.pack("mzt", fixture.seal(raw, {"header": 1, "ext": 1}))
    native.check("large-opaque-payload", large, "mzt", limited=True)
    template = fixture.record({"ext": dict(kind="example.test/1", about=[identity("playlist")], value=None)})[:-1]
    records = b"".join(template + b"\x1a" + i.to_bytes(4, "big") for i in range(65536, 165536))
    last = fixture.record({"ext": dict(kind="example.test/1", about=[identity("recording")], value=None)})
    late = fixture.pack("mzt", fixture.seal(start + records + last, {"header": 1, "ext": 100001}))
    native.check("semantic-failure-after-large-prefix", late, "ID-REF-UNRESOLVED", limited=True)
    print("7 capacity witnesses under a 96 MiB process address-space limit")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="mrc.") as directory:
        native = Native(sys.argv[1], Path(directory))
        fixture = Fixture(sys.argv[2])
        if len(sys.argv) == 5:
            witnesses(native, fixture, sys.argv[4])
        else:
            corpus(native, Path(sys.argv[3]))
            witnesses(native, fixture)
            capacity(native, fixture)
