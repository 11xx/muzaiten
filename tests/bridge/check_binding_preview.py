"""Read the native binding preview over the converted B0 records and compare its set decision."""

from itertools import permutations
import json
from pathlib import Path
import subprocess

from check_assertions import Caller, group, link_view, revision
from legacy_fixture import MBID, track, uri

KEY = "musicbrainz-recording:" + MBID
OTHER_KEY = "musicbrainz-recording:22345678-1234-4321-9234-123456789abc"
RULE = "org.muzaiten.recording-mbid-bucket/1"


def ident(kind, number):
    return f"{kind}_{number:026}"


def evidence(number, subject, origin, kind, value, at=0):
    return {"evidence": {"id": ident("evidence", number), "subject": subject, "kind": kind,
                         "value": value, "at": at, "origin": origin, "method": "observed", "attribution": {}}}


def file_read(number, file, recording, origin, duration, identifiers=(KEY,), tags=None, capture="taglib-property-map"):
    fields = {}
    if duration is not None:
        fields["duration_ms"] = duration
    if identifiers:
        fields["identifiers"] = sorted(identifiers)
    return evidence(number, recording, origin, "private-metadata/1", {
        "source": {"file": file}, "fields": fields,
        "extensions": {"org.muzaiten.file-tags": {"version": 1, "capture": capture, "tags": tags or {}}},
    }, at=number)


def witness(row):
    record = row["evidence"]
    return {"file": record["value"]["source"]["file"], "recording": record["subject"], "evidence": record["id"]}


def decision(number, left, right, origin, **extra):
    return revision(number, *sorted([left, right]), origin, **extra)


def batch_input(requests):
    return "".join(json.dumps(request) + "\n" for request in requests).encode()


def oracle(bridge, outcome, rows, anchors=(), approved=True):
    expected = bridge.bucket([{"id": row["evidence"]["subject"], "key": KEY,
                              "duration_ms": row["evidence"]["value"]["fields"].get("duration_ms")}
                             for row in rows], anchors, accept=approved)
    assert outcome["members"] == expected["members"], outcome
    assert sorted({tuple(d["component"]) for d in outcome["destinations"]}) == sorted(
        [tuple(d.get("members", [d["component"]])) for d in anchors if d["qualified"]]), outcome
    assert outcome["reasons"] == expected["reasons"], ("Python bucket parity", outcome, expected)
    assert sorted(sorted([first, last]) for first, _, last in outcome["additions"]) == sorted(
        sorted(edge) for edge in expected["aliases"]), (outcome, expected)


class Preview:
    def __init__(self, bridge, store):
        self.command = [bridge.native, "preview", store.root, store.generation]

    @staticmethod
    def request(copies, **options):
        return {"key": KEY, "copies": [witness(row) for row in copies], "complete": True,
                "enabled": True, "approved": True, "limit": 128, **options}

    def batch(self, requests, *, error=None):
        result = subprocess.run(self.command, input=batch_input(requests), capture_output=True, timeout=20)
        if error:
            assert result.returncode == 1 and not result.stdout and error.encode() in result.stderr, result
            return
        assert result.returncode == 0, result.stderr
        return [json.loads(line) for line in result.stdout.splitlines()]

    def __call__(self, copies, **options):
        return self.batch([self.request(copies, **options)])[0]


def duration_observation(number, recording, origin, duration, service="fixture", at=0):
    return evidence(number, recording, origin, "catalogue-metadata/1",
                    {"service": service, "item": "track", "key": MBID, "fields": {"duration_ms": duration}}, at=at)


def matrix(bridge, preview, store, copies, authority, origin):
    file, recording = (copies[1]["evidence"]["value"]["source"]["file"], copies[1]["evidence"]["subject"])
    damaged = file_read(21, file, recording, origin, 7001)
    missing = file_read(22, file, recording, origin, None)
    store.put(damaged, missing)
    good = preview(copies)
    for proposed, reasons in ((copies, []), ([copies[0], damaged, copies[2]], ["incompatible-duration"]),
                              ([copies[0], missing, copies[2]], ["missing-duration"])):
        orders = list(permutations(proposed))
        requests = [preview.request(order[:count], complete=count == 3) for order in orders for count in (1, 2, 3)]
        results = preview.batch(requests)
        for outcome in results[::3] + results[1::3]:
            assert "incomplete-bucket" in outcome["reasons"] and not outcome["additions"] and not outcome["retractions"]
        assert results[2::3] == [results[2]] * 6, "permutation changed the whole bucket"
        assert results[2]["reasons"] == reasons, ("whole-bucket durations", results[2])
        oracle(bridge, results[2], proposed, authority)

    assert good["change_count"] == 3
    assert preview(copies, limit=3) == good
    limited = preview(copies, limit=2)
    assert limited["reasons"] == ["change-limit"] and limited["change_count"] == 3 and not limited["additions"]
    for options, reason in (({"enabled": False}, "rule-disabled"), ({"approved": False}, "no-acceptance-act")):
        refusal = preview(copies, **options)
        assert refusal["reasons"] == [reason] and not refusal["additions"] and not refusal["retractions"]
    preview.batch([preview.request(copies, cancel=True)], error="cancel")
    preview.batch([preview.request([copies[0], copies[0]])], error="Duplicate current file")

    bad = file_read(23, file, recording, origin, 3002, tags={"MUSICBRAINZ_TRACKID": ["broken"]})
    ambiguous = file_read(24, file, recording, origin, 3002, [KEY, OTHER_KEY])
    unavailable = file_read(25, file, recording, origin, 3002, capture="unavailable")
    withdrawn = file_read(26, file, recording, origin, 3002, ())
    replaced = file_read(27, file, recording, origin, 3002, [OTHER_KEY])
    store.put(bad, ambiguous, unavailable, withdrawn, replaced)
    absent_read = file_read(28, file, recording, origin, 3002)
    for row, state, reason in (
        (bad, "malformed", "malformed-key"), (ambiguous, "ambiguous", "ambiguous-key"),
        (unavailable, "unverified", "unverified-observation"), (absent_read, "unverified", "unverified-observation"),
        (withdrawn, "no-key", None), (replaced, "other-key", None),
    ):
        outcome = preview([copies[0], row, copies[2]])
        assert next(copy for copy in outcome["copies"] if copy["recording"] == recording)["state"] == state, outcome
        assert recording not in outcome["members"], ("historical MBID leaked into current membership", outcome)
        assert outcome["reasons"] == ([reason] if reason else []), outcome
    history = json.loads(store.run("view", data=(json.dumps({"view": "identifiers", "subject": recording}) + "\n").encode()))
    assert {KEY, OTHER_KEY} <= set(history["stated"]["musicbrainz-recording"]), history
    malformed = preview(copies, key="musicbrainz-recording:00000000-0000-0000-0000-000000000000")
    assert "malformed-key" in malformed["reasons"] and not malformed["additions"] and not malformed["retractions"]
    return good, damaged, withdrawn


def independent(bridge, preview, store, copies, good, damaged, withdrawn, local, imported, target):
    rival = ident("recording", 50)
    member = copies[1]["evidence"]["subject"]
    owned = [decision(201 + i, left, right, local, rule=RULE)
             for i, (left, _, right) in enumerate(good["additions"])]
    ids = [act["link"]["id"] for act in owned]
    overlap = decision(220, member, target, local)
    store.put(*owned, overlap)
    exact_key = (overlap["link"]["from"], overlap["link"]["to"])
    [shared] = [row["link"]["id"] for row in owned if
                (row["link"]["from"], row["link"]["to"]) == exact_key]
    unshared = set(ids) - {shared}
    deferred = {"key": [exact_key[0], "same-as", exact_key[1]],
                "owned": [shared], "other_acceptances": [overlap["link"]["id"]]}
    for row in copies:
        assert group(store, row["evidence"]["subject"])["canonical"] == target
    # The caller may classify a separate human act even when both support the exact key.
    human = [{"revision": overlap["link"]["id"], "destination": target}]
    result = preview(copies, owned=ids, human=human)
    assert result["reasons"] == [] and not result["additions"] and not result["retractions"]
    assert [act["revision"] for act in result["destinations"][0]["human"]] == [overlap["link"]["id"]]
    assert len(result["owned"]) == 3
    drift = preview([copies[0], damaged, copies[2]], owned=ids, human=human)
    assert drift["reasons"] == ["incompatible-duration"] and {d["revision"] for d in drift["retractions"]} == unshared
    assert drift["deferred_withdrawals"] == [deferred]
    assert overlap["link"]["id"] not in {d["revision"] for d in drift["retractions"]}
    assert preview([copies[0], damaged], owned=ids, human=human, complete=False)["retractions"] == []
    blocked = preview(copies, owned=[overlap["link"]["id"]], human=human)
    assert blocked["reasons"] == ["unverified-decision"] and blocked["retractions"] == []
    forged = preview(copies, owned=ids, human=[{"revision": ids[0], "destination": target}])
    assert forged["reasons"] == ["unverified-decision"] and not forged["additions"] and not forged["retractions"]
    store.run("trust-user", "revoke", imported)
    chosen = preview(copies, owned=ids, human=human)
    assert chosen["reasons"] == ["incompatible-duration"], chosen
    assert [d["recording"] for d in chosen["destinations"]] == [target]
    assert chosen["destinations"][0]["authority"] == [] and chosen["destinations"][0]["human"]
    store.run("trust-user", "grant", imported)

    rival_human = decision(221, copies[0]["evidence"]["subject"], rival, local)
    rival_selection = [{"revision": rival_human["link"]["id"], "destination": rival}]
    rival_record = {"recording": {"id": rival, "title": "Independent synthetic recording", "duration_ms": 3001}}
    store.put(rival_record, rival_human)
    assert group(store, rival)["canonical"] == target
    before = (store.file.read_bytes(), store.run("meta"), group(store, rival))
    conflict = preview(copies, owned=ids[::-1], human=rival_selection)
    assert conflict["reasons"] == ["competing-destinations"], ("rule history collapsed independent destinations", conflict)
    assert {d["recording"] for d in conflict["destinations"]} == {rival, target}
    assert {d["revision"] for d in conflict["retractions"]} == unshared
    assert conflict["deferred_withdrawals"] == [deferred]
    qualified = [{"component": d["recording"], "members": d["component"], "qualified": True,
                  "duration_ms": 3001} for d in conflict["destinations"]]
    oracle(bridge, conflict, copies, qualified)
    assert before == (store.file.read_bytes(), store.run("meta"), group(store, rival))
    limited = preview(copies, owned=ids, human=rival_selection, limit=1)
    assert limited["reasons"] == ["competing-destinations", "change-limit"]
    assert limited["change_count"] == 2 and not limited["retractions"]

    # Rejected exact alias to the authority blocks the whole eligible bucket.
    negative = decision(222, copies[2]["evidence"]["subject"], target, local, state="rejected")
    store.put(negative)
    result = preview(copies, owned=ids)
    assert result["reasons"] == ["standing-negative"] and result["objections"], result
    assert negative["link"]["id"] in {d["revision"] for d in result["objections"]}
    reaffirmed = decision(223, copies[2]["evidence"]["subject"], target, local, supersedes=[negative["link"]["id"]])
    store.put(reaffirmed)
    result = preview([copies[0], withdrawn, copies[2]], owned=ids)
    assert not result["retractions"] and result["deferred_withdrawals"] == [deferred], result

    store.run("trust-user", "revoke", imported)
    unqualified = preview(copies, owned=ids)
    assert unqualified["reasons"] == ["no-qualified-destination"] and not unqualified["destinations"]
    assert len(unqualified["retractions"]) == 1
    assert {item["other_acceptances"][0] for item in unqualified["deferred_withdrawals"]} == {
        overlap["link"]["id"], reaffirmed["link"]["id"]}
    assert not preview(copies, owned=ids, approved=False)["retractions"]

    # Apply every proposed withdrawal to the reopened store. The independent
    # acceptance must remain effective, not merely present in the head list.
    for i, act in enumerate(unqualified["retractions"]):
        left, _, right = act["key"]
        store.put(decision(901+i, left, right, local, state="retracted", rule=RULE, supersedes=[act["revision"]]))
    assert link_view(store, *exact_key)["state"] == "accepted"
    assert target in group(store, member)["members"], "rule withdrawal disconnected the human match"

    # A separate acceptance can even carry the same rule name without
    # belonging to this invocation. Its portable revision is independent.
    other = decision(910, *exact_key, local, rule=RULE)
    manual_withdrawal = decision(911, *exact_key, local, state="retracted", supersedes=[overlap["link"]["id"]])
    store.put(other, manual_withdrawal)
    still_shared = preview(copies, owned=ids)
    assert {item["other_acceptances"][0] for item in still_shared["deferred_withdrawals"]} == {
        other["link"]["id"], reaffirmed["link"]["id"]}
    store.put(decision(912, *exact_key, local, state="retracted", rule=RULE, supersedes=[other["link"]["id"]]))
    cleared = preview(copies, owned=ids)
    assert [act["revision"] for act in cleared["retractions"]] == [shared]
    store.put(decision(913, *exact_key, local, state="retracted", rule=RULE, supersedes=[shared]))
    remaining = link_view(store, *exact_key)
    assert remaining["state"] == "inactive" and manual_withdrawal["link"]["id"] in remaining["heads"]
    assert not preview(copies, owned=ids)["retractions"]
    store.run("trust-user", "grant", imported)


def resources(preview, store, local, derived, imported, copies):
    extra = []
    for i in range(129):
        recording, file = ident("recording", 7000 + i), ident("file", 7000 + i)
        read = file_read(7000 + i, file, recording, local, 3001)
        extra.append(read)
    store.put(*[{"recording": {"id": row["evidence"]["subject"]}} for row in extra],
              *[{"file": {"id": witness(row)["file"], "locator": "/synthetic/" + witness(row)["file"]}} for row in extra],
              *extra)
    wide = preview(extra[:128], measure=True)
    assert wide["change_count"] == 128 and wide["reasons"] == [] and len(wide["additions"]) == 128
    preview.batch([preview.request(extra)], error="input limit")
    preview.batch([preview.request(copies, owned=[ident("link", 8000)] * 129)], error="input limit")
    preview.batch([preview.request(copies, human=[{"revision": ident("link", 8000), "destination": derived}] * 129)],
                  error="input limit")

    baseline = preview(copies, measure=True)["measurement"]
    for i in range(3):
        store.put(*[{"recording": {"id": ident("recording", n)}} for n in range(10000 + 1000*i, 11000 + 1000*i)])
    with_noise = preview(copies, measure=True)["measurement"]
    print("Recording binding SQLite and resource measurements", json.dumps({
        "3 copies": baseline, "3 copies with 3000 unrelated": with_noise, "128 copies": wide["measurement"]}), flush=True)
    assert with_noise["reads"] == baseline["reads"]
    assert with_noise["steps"] <= baseline["steps"] + 32
    assert wide["measurement"]["reads"] < 30 * 128 and wide["measurement"]["steps"] < 700 * 128
    assert baseline["full_scan_steps"] == with_noise["full_scan_steps"] == wide["measurement"]["full_scan_steps"] == 0

    # Reopen at a pinned read cut, commit from a separate native writer, then
    # distinguish the held older preview from a fresh open at the new frontier.
    with subprocess.Popen(preview.command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as reader:
        reader.stdin.write(b"pin\n")
        reader.stdin.flush()
        pinned = json.loads(reader.stdout.readline())["frontier"]
        store.put(duration_observation(9900, derived, imported, 9500, at=900))
        reader.stdin.write(batch_input([preview.request(copies)]))
        reader.stdin.flush()
        old = json.loads(reader.stdout.readline())
        assert old["frontier"] == pinned and old["reasons"] == [] and len(old["additions"]) == 3, old
        reader.stdin.close()
        assert reader.wait(timeout=5) == 0, reader.stderr.read()
    fresh = preview(copies)
    assert fresh["frontier"] > pinned and fresh["reasons"] == ["incompatible-duration"], fresh


def check(bridge, caller, records, ids, header, source_records, corrected, media, snapshot):
    store = Caller(caller, bridge.root / "native-binding")
    _, _, local, _ = store.run("init").split()
    subjects = [ids[uri(n)] for n in (1, 2, 3)]
    recordings = {row["recording"]["id"]: row for row in records if "recording" in row}
    files = {row["file"]["id"]: row for row in records if "file" in row}
    stated = [row for row in records if "link" in row and row["link"]["to"] == KEY]
    unchanged = snapshot(media)
    copies = []
    for n, subject in enumerate(subjects, 1):
        audio = subprocess.check_output([bridge.native, "tags", media / Path(track(n)).name], timeout=5)
        assert json.loads(audio)["MUSICBRAINZ_TRACKID"] == MBID
        copies.append(file_read(n, subject["file"], subject["recording"], local,
                                recordings[subject["recording"]]["recording"]["duration_ms"]))
    store.put(*[recordings[row["recording"]] for row in subjects], *[files[row["file"]] for row in subjects], *stated, *copies)
    preview = Preview(bridge, store)
    baseline = preview(copies)
    oracle(bridge, baseline, copies)
    assert baseline["reasons"] == ["no-qualified-destination"]

    sourced, imported_witness, b0_claim = source_records
    target = sourced["recording"]["id"]
    imported = b0_claim["link"]["origin"]
    certified = evidence(101, target, imported, "authority-resolution/1",
                         {"requested": KEY, "resolved": KEY, "outcome": "same"})
    ordinary_claim = revision(101, target, KEY, imported, relation="identified-by",
                              cites=sorted([imported_witness["evidence"]["id"], certified["evidence"]["id"]]))
    private = revision(102, target, KEY, imported, relation="identified-by",
                       sensitivity="private-derived", private_derived=target, cites=[certified["evidence"]["id"]])
    b0_claim["link"]["id"] = ident("link", 103)
    # An accepted key with a mere stored citation or private-derived head can
    # coexist with a real authority-shaped ID and still lack authority proof.
    store.put(sourced, imported_witness, b0_claim, certified)
    store.run("trust-user", "grant", imported)
    assert preview(copies)["reasons"] == ["no-qualified-destination"], "bare accepted key became an authority"
    store.put(private)
    assert preview(copies)["reasons"] == ["no-qualified-destination"], "private-derived key became an authority"
    withdrawn_claims = revision(104, target, KEY, imported, relation="identified-by", state="retracted",
                                supersedes=sorted([b0_claim["link"]["id"], private["link"]["id"]]))
    store.put(withdrawn_claims)
    ordinary_claim["link"]["supersedes"] = [withdrawn_claims["link"]["id"]]
    bundle = bridge.root / "native-authority.mlb"
    portable_header = {**header, "coverage": {**header["coverage"], "causal_history": "partial"}}
    payload = [{"header": portable_header}, sourced, imported_witness, certified, ordinary_claim]
    bundle.write_bytes(subprocess.check_output([bridge.native, "seal"], input=batch_input(payload), timeout=5))
    imported_rows = bridge.dump(bundle)[1:-1]
    assert imported_rows == payload[1:]
    store.run("trust-user", "revoke", imported)
    store.put(*imported_rows)
    repeat_cut = store.run("meta")
    store.put(*imported_rows)
    assert repeat_cut == store.run("meta")
    assert preview(copies)["reasons"] == ["no-qualified-destination"]
    store.run("trust-user", "grant", imported)

    incompatible = preview(copies)
    assert incompatible["reasons"] == ["incompatible-duration"], ("stored authority duration ignored", incompatible)
    assert incompatible["destinations"][0]["duration"] == {"ms": "120001", "basis": target, "conflicts": []}
    assert incompatible["destinations"][0]["authority_evidence"] == [certified["evidence"]["id"]]
    oracle(bridge, incompatible, copies, [{"component": target, "qualified": True, "duration_ms": 120001}])
    store.put(duration_observation(109, target, imported, None))
    unknown = preview(copies)
    assert unknown["reasons"] == ["missing-duration"] and not unknown["additions"]
    store.put(corrected)
    accepted = preview(copies)
    assert accepted["destinations"][0]["duration"]["basis"] == corrected["evidence"]["id"]
    authority = [{"component": target, "qualified": True, "duration_ms": 3001}]
    oracle(bridge, accepted, copies, authority)
    oracle(bridge, preview(copies, approved=False), copies, authority, approved=False)

    competing_duration = duration_observation(110, target, imported, 3002, service="another-fixture", at=1)
    store.put(competing_duration)
    contested = preview(copies)
    assert contested["reasons"] == ["contradicted-duration"] and not contested["additions"]
    assert len(contested["destinations"][0]["duration"]["conflicts"]) == 2
    store.put(duration_observation(111, target, imported, 3001, service="another-fixture", at=2))

    other_origin = ident("origin", 91)
    second_receipt = evidence(112, target, other_origin, "authority-resolution/1",
                              {"requested": KEY, "resolved": KEY, "outcome": "same"})
    second_claim = revision(112, target, KEY, imported, relation="identified-by",
                            cites=[second_receipt["evidence"]["id"]], supersedes=[ordinary_claim["link"]["id"]])
    store.put(second_receipt, second_claim)
    assert preview(copies)["reasons"] == ["no-qualified-destination"], "trusted link laundered untrusted evidence"
    store.run("trust-user", "grant", other_origin)
    oracle(bridge, preview(copies), copies, authority)
    store.run("trust-user", "revoke", other_origin)
    assert preview(copies)["reasons"] == ["no-qualified-destination"]
    not_found = evidence(114, target, imported, "authority-resolution/1",
                         {"requested": KEY, "outcome": "not-found"})
    contrary = revision(114, target, KEY, imported, relation="identified-by",
                        cites=sorted([certified["evidence"]["id"], not_found["evidence"]["id"]]),
                        supersedes=[second_claim["link"]["id"]])
    store.put(not_found, contrary)
    contradicted = preview(copies)
    assert contradicted["reasons"] == ["no-qualified-destination", "standing-negative"]
    assert contradicted["objection_evidence"] == [not_found["evidence"]["id"]]
    store.put(revision(115, target, KEY, imported, relation="identified-by",
                       cites=[certified["evidence"]["id"]], supersedes=[contrary["link"]["id"]]))

    good, damaged, withdrawn = matrix(bridge, preview, store, copies, authority, local)
    # Use fresh recorded durations, with both percentage and absolute edges.
    thresholds = [(3001, 3000), (3001, 3001), (149999, 3000), (150050, 3001),
                  (150050, 3002), (200000, 4000), (200000, 4001), (2**64 - 4001, 4000)]
    for index, (short, gap) in enumerate(thresholds):
        first = 2000 + 10 * index
        target_fact = duration_observation(first, target, imported, short, at=first)
        other_fact = duration_observation(first + 1, target, imported, short, service="another-fixture", at=first)
        synthetic = [file_read(first + i + 2, row["file"], row["recording"], local, value)
                     for i, (row, value) in enumerate(zip(map(witness, copies), [short, short + gap, short + 1]))]
        store.put(target_fact, other_fact, *synthetic)
        oracle(bridge, preview(synthetic), synthetic, [{"component": target, "qualified": True, "duration_ms": short}])
    # Each copy matches the authority duration in isolation. The extremes do
    # not match each other, so the bucket still cannot bind.
    pairwise = [file_read(9000 + i, row["file"], row["recording"], local, value)
                for i, (row, value) in enumerate(zip(map(witness, copies), [3001, 6001, 9001]))]
    store.put(duration_observation(9100, target, imported, 6001, at=9100),
              duration_observation(9101, target, imported, 6001, service="another-fixture", at=9100), *pairwise)
    oracle(bridge, preview(pairwise), pairwise, [{"component": target, "qualified": True, "duration_ms": 6001}])
    store.put(duration_observation(9800, target, imported, 3001, at=10000),
              duration_observation(9801, target, imported, 3001, service="another-fixture", at=10000))
    independent(bridge, preview, store, copies, good, damaged, withdrawn, local, imported, target)
    # Use a clean second cut for read-cost and held-snapshot qualification.
    measurement_store = Caller(caller, bridge.root / "binding-measure")
    _, _, measure_origin, _ = measurement_store.run("init").split()
    measure_copies = [file_read(i + 10, row["file"], row["recording"], measure_origin,
                                original["evidence"]["value"]["fields"]["duration_ms"])
                      for i, (row, original) in enumerate(zip(map(witness, copies), copies))]
    measurement_store.put(*[recordings[row["recording"]] for row in subjects], *[files[row["file"]] for row in subjects],
                          *measure_copies, sourced, certified, revision(105, target, KEY, imported,
                          relation="identified-by", cites=[certified["evidence"]["id"]]), corrected)
    measurement_store.run("trust-user", "grant", imported)
    resources(Preview(bridge, measurement_store), measurement_store, measure_origin, target, imported, measure_copies)
    assert snapshot(media) == unchanged, "native recording binding preview changed generated media"
