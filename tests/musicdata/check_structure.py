"""Exercise the exhausting native checker with pinned and synthetic carriers."""

from collections import Counter
from hashlib import sha256
import json
from pathlib import Path
import resource
import subprocess
import sys
import tarfile


STRUCTURAL_PREFIXES = (
    "CBOR-", "COMMENT-SHAPE", "DRAFT-", "EXT-NAME", "FRAME-", "HEADER-", "KIND-NAME", "PREFERENCE-SHAPE",
    "REC-AFTER-TRAILER", "REC-KIND", "REC-NO-TRAILER", "REC-ORDER", "REC-SCHEMA",
    "TRAILER-",
)
STRUCTURAL = set("""
EVIDENCE-SHAPE EVIDENCE-SHAPE--audio-missing-other EVIDENCE-SHAPE--audio-other
EVIDENCE-SHAPE--audio-overlap_ms EVIDENCE-SHAPE--audio-score EVIDENCE-SHAPE--chromaprint-bytes
EVIDENCE-SHAPE--contributor-role EVIDENCE-SHAPE--entry-act EVIDENCE-SHAPE--entry-subject
EVIDENCE-SHAPE--entry-via EVIDENCE-SHAPE--image-digest EVIDENCE-SHAPE--legacy-pdq-key EVIDENCE-SHAPE--partial-date
EVIDENCE-SHAPE--provider-row-annotation EVIDENCE-SHAPE--replaygain-number EVIDENCE-SHAPE--subject
EXT-RECORD ID-KIND ID-KIND--base-revision ID-KIND--binding-baseline ID-KIND--bundle-cites
ID-KIND--bundle-section-base-revision ID-KIND--bundle-section-revision ID-KIND--cites
ID-KIND--contributor-artist ID-KIND--credit-artist ID-KIND--header-revision ID-KIND--history-cites
ID-KIND--history-credit-artist ID-KIND--mark-span-source ID-KIND--revision-record ID-TYPEID
ID-TYPEID--alias-endpoint MHM-HEADER MHM-HEADER--missing MHM-HEADER--unsorted MLB-HEADER
MLB-SECTION MLB-SECTION--order MLB-SECTION--retired-history PRIV-WITHHELD-PAYLOAD
PRIV-WITHHELD-REQUIRED RATING-RANGE RATING-SUBJECT
""".split())
# The field has the CDDL's id spelling but an ineligible recording prefix.
OTHER_RULE = {"EVIDENCE-SHAPE--audio-other": "ID-KIND"}

ALPHABET = "0123456789abcdefghjkmnpqrstvwxyz"


def identity(prefix, index=1):
    digits = "".join(ALPHABET[(index >> shift) & 31] for shift in range(125, -1, -5))
    return f"{prefix}_{digits}"


def header(carrier):
    body = dict(format=carrier, version=1, draft=6, profile="private")
    if carrier == "mzt":
        body.update(kind="playlist", playlist=identity("playlist"), revision=identity("revision"))
    else:
        scope = dict(listeners=[], histories=[])
        body.update(generation=identity("generation"), inventory=scope.copy(),
                    coverage=dict(current_state="complete", causal_history="complete"))
        if carrier == "mhm":
            body.update(selection=scope)
        else:
            body["inventory"].update(playlists=[], collections=[])
    return {"header": body}


def memory_limit():
    cap = 96 * 1024 * 1024
    resource.setrlimit(resource.RLIMIT_AS, (cap, cap))


class Fixture:
    def __init__(self, executable):
        self.executable = executable

    def run(self, *args, data, limited=False):
        return subprocess.run(
            [self.executable, *args], input=data, capture_output=True, timeout=30,
            preexec_fn=memory_limit if limited else None,
        )

    def helper(self, *args, data):
        result = self.run(*args, data=data)
        assert result.returncode == 0, (args, result.stderr)
        return result.stdout

    def record(self, twin):
        return self.helper("build", data=(json.dumps(twin, ensure_ascii=False) + "\n").encode())

    def pack(self, carrier, raw):
        return self.helper("pack", carrier, data=raw)

    def structure(self, name, data, expected, profile="core", decoded="-", retained=None, limited=False):
        args = ["structure", profile, str(decoded)]
        if retained is not None:
            args.append(str(retained))
        result = self.run(*args, data=data, limited=limited)
        if expected in ("mzt", "mhm", "mlb"):
            want = (0, expected.encode() + b"\n", b"")
        else:
            want = (1, b"", expected.encode() + b"\n")
        assert (result.returncode, result.stdout, result.stderr) == want, (
            name, expected, result.returncode, result.stdout, result.stderr
        )

    def seal(self, raw, counts, digest=None):
        checksum = sha256(raw).hexdigest() if digest is None else digest
        return raw + self.record({"trailer": {"counts": counts, "sha256": {"$bytes": checksum}}})

    def document(self, carrier, *records):
        counts = Counter(next(iter(record)) for record in records)
        raw = b"".join(self.record(record) for record in records)
        return self.pack(carrier, self.seal(raw, counts))


def corpus(fixture, archive, legacy):
    with tarfile.open(archive, "r:gz") as source:
        files = {member.name: source.extractfile(member).read()
                 for member in source.getmembers() if member.isfile()}
    accepted = Counter()
    rejected = Counter()
    residue = Counter()
    raw_hashes = 0
    for name, data in files.items():
        path, _, ext = name.rpartition(".")
        if ext in {"mzt", "mhm", "mlb"} and path.endswith("/doc"):
            if name.startswith(("vectors/valid/", "vectors/diagnostic/")):
                group = name.split("/")[1]
                # The strict reader traverses these same records in the core profile.
                fixture.structure(name, data, ext, "muzaiten")
                accepted[group, ext] += 1
            raw_hash = files.get(path.removesuffix("doc") + "records.sha256")
            if raw_hash is not None:
                assert sha256(fixture.helper("frames", data=data)).hexdigest().encode() == raw_hash.strip(), name
                raw_hashes += 1
        if name.startswith("vectors/invalid/") and name.endswith("/doc.bin"):
            case = name.split("/")[2]
            rule = json.loads(files[name.removesuffix("doc.bin") + "expect.json"])["rule"]
            if case in STRUCTURAL or case.startswith(STRUCTURAL_PREFIXES):
                fixture.structure(case, data, OTHER_RULE.get(case, rule))
                rejected[rule] += 1
            else:
                # The later reader also owns some semantic rules with structural-looking names.
                carrier = data[4:7].decode()
                fixture.structure(case, data, carrier)
                residue[rule] += 1
        if name.startswith("migration/draft3/") and ext == "mzt":
            fixture.structure(name, data, "DRAFT-MISMATCH")
            rejected["archived draft 3 MZT"] += 1
        if name.startswith("migration/draft4/") and ext in {"mzt", "mhm", "mlb"}:
            fixture.structure(name, data, "DRAFT-MISMATCH")
            rejected[f"archived draft 4 {ext.upper()}"] += 1
        if name.startswith("migration/draft5/") and ext in {"mzt", "mhm", "mlb"}:
            fixture.structure(name, data, "DRAFT-MISMATCH")
            rejected[f"archived draft 5 {ext.upper()}"] += 1
    for path in sorted(legacy.glob("valid/*/doc.*")):
        if path.suffix in {".mzt", ".mhm", ".mlb"}:
            fixture.structure(path.name, path.read_bytes(), "DRAFT-MISMATCH")
            rejected[f"primitive pin {path.suffix}"] += 1
    print("Application-profile structural accepts:", sorted(accepted.items()))
    print(f"Whole-sequence digests including the trailer: {raw_hashes}")
    print(f"Structural refusals ({sum(rejected.values())}):", sorted(rejected.items()))
    print(f"Semantic residue ({sum(residue.values())}):", sorted(residue.items()))


def witnesses(fixture, selected=None):
    def check(name, data, expected, **options):
        if selected is None or name == selected:
            fixture.structure(name, data, expected, **options)
            return 1
        return 0

    count = 0
    h = header("mzt")
    start = fixture.record(h)
    header_counts = {"header": 1}
    sealed = fixture.seal(start, header_counts)
    sealed_doc = fixture.pack("mzt", sealed)
    count += check("empty-mzt", sealed_doc, "mzt")
    count += check("wrong-count", fixture.pack("mzt", fixture.seal(start, {"header": 2})), "TRAILER-COUNT")
    count += check("zero-count", fixture.pack("mzt", fixture.seal(start, {"header": 0})), "TRAILER-COUNT")
    count += check("bool-count", fixture.pack("mzt", fixture.seal(start, {"header": True})), "TRAILER-COUNT")
    count += check("zero-extra-count", fixture.pack("mzt", fixture.seal(start, {"header": 1, "artist": 0})),
                   "TRAILER-COUNT")
    count += check("short-digest", fixture.pack("mzt", fixture.seal(start, header_counts, "11")), "TRAILER-DIGEST")
    count += check("missing-trailer", fixture.pack("mzt", start), "REC-NO-TRAILER")
    count += check("second-header", fixture.document("mzt", h, h), "REC-ORDER")
    extra = {"ext": {"kind": "example.test/1", "value": None}}
    extra_raw = fixture.record(extra)
    count += check("record-after-trailer", fixture.pack("mzt", sealed + extra_raw), "REC-AFTER-TRAILER")
    extra_frame = fixture.pack("mzt", start + extra_raw)[len(fixture.pack("mzt", start)):]
    count += check("frame-after-trailer", sealed_doc + extra_frame, "REC-AFTER-TRAILER")
    count += check("raw-after-trailer", sealed_doc + b"junk", "FRAME-NOT-ZSTD")
    count += check("short-tail-after-trailer", sealed_doc + b"x", "FRAME-TRUNCATED")
    count += check("decoded-budget", sealed_doc, "RESOURCE-REFUSED", decoded=len(sealed) - 1)
    count += check("exact-decoded-budget", sealed_doc, "mzt", decoded=len(sealed))

    # A normalizing reconstruction changes both opaque tag type and Unicode spelling.
    opaque = {"ext": {"kind": "example.test/1", "about": [identity("playlist")],
                      "value": {"extensions": {"unqualified": {"$tag": [1835300712, 17]}},
                                "text": "e\u0301", "number": {"$tag": [2, {"$bytes": "0001"}]}}}}
    lossy = {"ext": {**opaque["ext"], "value": {**opaque["ext"]["value"], "text": "é", "number": 1}}}
    original = start + fixture.record(opaque)
    reconstructed = start + fixture.record(lossy)
    assert original != reconstructed
    totals = {"header": 1, "ext": 1}
    original_doc = fixture.pack("mzt", fixture.seal(original, totals))
    count += check("opaque-and-raw-digest", original_doc, "mzt")
    count += check("lossy-digest", fixture.pack("mzt", fixture.seal(original, totals, sha256(reconstructed).hexdigest())),
                   "TRAILER-DIGEST")
    namespaced = {"ext": {**extra["ext"], "extensions": {"not_dotted": None}}}
    count += check("declared-extension-key", fixture.document("mzt", h, namespaced), "EXT-NAME")

    annotation = {"id": identity("annotation"), "origin": identity("origin"), "at": 0,
                  "supersedes": [], "listener": identity("listener"), "subject": identity("recording"),
                  "kind": "example.note/1", "state": "set"}
    marker = {"$withheld": 17}
    for label, value, expected in (
        ("unknown-annotation-withholding-class", marker, "PRIV-WITHHELD-PAYLOAD"),
        ("unknown-annotation-valid-withholding", {"$withheld": "private"}, "mzt"),
        ("unknown-annotation-opaque-child", [marker], "mzt"),
    ):
        count += check(label, fixture.document("mzt", h, {"annotation": {**annotation, "value": value}}), expected)

    # All three are closed map failures after valid framing, counts and digest.
    bad_record = {"occurrence": {"id": identity("occurrence"), "recording": None,
                                 "status": "missing", "display": {"duration_ms": True}}}
    bad_history = {"history": {"id": identity("history"), "listener": identity("listener"),
                               "kind": "native", "leftover": False}}
    bad_section = {"section": {"playlist": identity("playlist"), "revision": identity("revision"),
                               "kind": "playlist", "retired": 1}}
    for carrier, record in (("mzt", bad_record), ("mhm", bad_history), ("mlb", bad_section)):
        data = fixture.document(carrier, header(carrier), record)
        if selected in (None, f"{carrier}-primitive-only"):
            assert fixture.helper("frames", data=data), carrier
        count += check(f"{carrier}-primitive-only", data, "REC-SCHEMA")

    mhm = header("mhm")
    profile = {"evidence": {"id": identity("evidence"), "subject": identity("recording"),
                            "attribution": {}, "kind": "org.muzaiten.tag-rating/1", "class": "personal",
                            "at": 0, "method": "read", "value": {"rating": True, "source": "tag"}}}
    data = fixture.document("mhm", mhm, profile)
    count += check("profile-opaque-core", data, "mhm")
    count += check("profile-typed-opt-in", data, "PROFILE-SHAPE", profile="muzaiten")

    mlb = header("mlb")
    section = {"section": {**bad_section["section"], "retired": False}}
    next_section = {"section": {**section["section"], "playlist": identity("playlist", 2)}}
    occurrence = {"occurrence": {**bad_record["occurrence"], "display": {}}}
    next_occurrence = {"occurrence": {**occurrence["occurrence"], "id": identity("occurrence", 2)}}
    binding = {"binding": {"service": "example.test", "key": None}}
    count += check("section-order-reset",
                   fixture.document("mlb", mlb, section, occurrence, binding, next_section, next_occurrence), "mlb")
    count += check("section-local-order",
                   fixture.document("mlb", mlb, section, binding, occurrence), "REC-ORDER")
    count += check("section-required", fixture.document("mlb", mlb, occurrence), "MLB-SECTION")
    retired = {"section": {**section["section"], "retired": True}}
    count += check("retired-section-body", fixture.document("mlb", mlb, retired, occurrence), "MLB-SECTION")

    array_size = 200_000
    raw_array = extra_raw[:-1] + b"\x9a" + array_size.to_bytes(4, "big") + b"\xf6" * array_size
    array_doc = fixture.pack("mzt", fixture.seal(start + raw_array, totals))
    count += check("retained-budget", array_doc, "RESOURCE-REFUSED", retained=4 * 1024 * 1024)
    count += check("higher-retained-budget", array_doc, "mzt", retained=16 * 1024 * 1024)
    if selected is not None:
        assert count == 1, selected
    print(f"{count} structural witnesses")


def stress_documents(fixture, number):
    start = fixture.record(header("mzt"))
    # Near the frame ceiling with one-byte elements. The writer never constructs their tree.
    record = fixture.record({"ext": {"kind": "example.test/1", "value": None}})
    array_size = 3_900_000
    large = record[:-1] + b"\x9a" + array_size.to_bytes(4, "big") + b"\xf6" * array_size
    shallow = fixture.pack("mzt", fixture.seal(start + large, {"header": 1, "ext": 1}))
    template = fixture.record({"ext": {"kind": "example.test/1", "about": [identity("playlist")],
                                      "value": None}})
    prefix = template[:-1]
    # Start above 65535 so the argument always has the same canonical width.
    compact = b"".join(prefix + b"\x1a" + i.to_bytes(4, "big") for i in range(65536, 65536 + number))
    many = fixture.pack("mzt", fixture.seal(start + compact, {"header": 1, "ext": number}))
    return {"shallow": shallow, "many": many, "late-truncated": many[:-1]}


def capacity(fixture, out=None):
    documents = stress_documents(fixture, 100_000)
    if out:
        for name, data in documents.items():
            (out / f"{name}.mzt").write_bytes(data)
    fixture.structure("shallow retention", documents["shallow"], "RESOURCE-REFUSED",
                      retained=4 * 1024 * 1024, limited=True)
    fixture.structure("many compact records", documents["many"], "mzt", limited=True)
    fixture.structure("late truncation", documents["late-truncated"], "FRAME-TRUNCATED", limited=True)


if __name__ == "__main__":
    fixture = Fixture(sys.argv[1])
    if sys.argv[2] == "--witness":
        witnesses(fixture, sys.argv[3])
    elif sys.argv[2] == "--capacity":
        capacity(fixture, Path(sys.argv[3]) if len(sys.argv) > 3 else None)
    else:
        corpus(fixture, Path(sys.argv[2]), Path(sys.argv[3]))
        witnesses(fixture)
        capacity(fixture)
