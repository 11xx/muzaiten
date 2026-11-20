"""Read joined native assertions through fresh CLI processes."""

from itertools import permutations
import json
from pathlib import Path
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

from check_adapter import digest, put_document, run
from check_reader import annotation, archive_header, row
from check_structure import Fixture, identity

LISTENER = identity("listener")
ORIGIN = identity("origin")
FOREIGN = identity("origin", 2)
RECORDING = identity("recording")


def annotation_id(index):
    return identity("annotation", index)


class Store:
    def __init__(self, cli, fixture, directory):
        self.cli = cli
        self.fixture = fixture
        self.directory = directory
        self.state = directory / "state"
        self.database = self.state / "music-data.sqlite3"
        directory.mkdir()
        run(cli, "init", self.state)

    def fixture_file(self, generation, *rows, partial=False):
        head = archive_header("mhm", generation, listeners=[LISTENER])
        if partial:
            head["header"]["coverage"]["causal_history"] = "partial"
        path = put_document(self.fixture, self.directory, f"input-{generation}", "mhm", head, *rows)
        run(self.cli, path)
        return path

    def absorb(self, path):
        run(self.cli, "import", self.state, path)

    def view(self, name, **fields):
        return json.loads(self.request(json.dumps(dict(view=name, **fields))))

    def request(self, body, *, code=0, rule=None):
        path = self.directory / "request.json"
        path.write_text(body)
        return run(self.cli, "view", self.state, path, code=code, rule=rule)


def causality(cli, fixture, root):
    """Only internal cycle edges are void. Trust never retires through an untrusted writer."""
    store = Store(cli, fixture, root)
    parent = store.fixture_file(1, row("recording"), annotation(1, RECORDING, at=9), partial=True)
    left = store.fixture_file(2, row("recording"),
                             annotation(2, RECORDING, at=5, supersedes=[annotation_id(1), annotation_id(3)]),
                             partial=True)
    right = store.fixture_file(3, row("recording"),
                              annotation(3, RECORDING, at=7, origin=FOREIGN, supersedes=[annotation_id(2)]),
                              annotation(4, RECORDING, at=1, supersedes=[annotation_id(3)]), partial=True)
    query = dict(record="annotation", key=[LISTENER, RECORDING, "rating/1"])
    store.absorb(left)
    assert store.view("heads", **query) == {"heads": [annotation_id(2)]}
    store.absorb(parent)
    assert store.view("heads", **query) == {"heads": [annotation_id(2)]}
    expected = {"diagnostics": [
        dict(rule="CLAIM-CYCLE", id=annotation_id(2), parent=annotation_id(3)),
        dict(rule="CLAIM-CYCLE", id=annotation_id(3), parent=annotation_id(2)),
    ]}
    for i, order in enumerate(permutations((parent, left, right))):
        received = Store(cli, fixture, root / f"order-{i}")
        for path in order:
            received.absorb(path)
        original = digest(received.database)
        assert received.view("diagnostics") == expected
        assert received.view("heads", **query) == {"heads": [annotation_id(2), annotation_id(4)]}
        assert received.view("heads", trust={"origins": [FOREIGN]}, **query) == {"heads": [annotation_id(3)]}
        assert received.view("heads", trust={"origins": []}, **query) == {"heads": []}
        assert digest(received.database) == original


def values(cli, fixture, root):
    """Preserve exact twin values and distinguish a familiar-looking extension ID."""
    store = Store(cli, fixture, root)
    strong = dict(state="set", value=0, revision=annotation_id(2), decided_by="origin-preference")
    opaque = {"$map": [[18446744073709551615, None],
                       [-18446744073709551616, {"$tag": [900, {"$bytes": "fafe"}]}]]}
    extension = {"ext": {"id": annotation_id(9), "kind": "test.opaque/1", "about": [RECORDING],
                         "value": {"value": 100, "origin": ORIGIN}}}
    source = store.fixture_file(1, row("recording"), annotation(1, RECORDING, value=99, origin=FOREIGN, at=20),
                                annotation(2, RECORDING, value=0, at=10),
                                annotation(3, RECORDING, kind="test.value/1", value=opaque),
                                annotation(4, RECORDING, kind="preference/1", value="dislike"), extension)
    store.absorb(source)
    scope = dict(listener=LISTENER, subject=RECORDING)
    result = store.view("annotation", kind="rating/1", selection={"policy": "rating-active/1",
                                                                   "origins": [ORIGIN]}, **scope)
    assert result == dict(heads=[annotation_id(2), annotation_id(1)], logical=[[annotation_id(2)], [annotation_id(1)]],
                          current=99, conflict=True, foreign=[], active=strong)
    assert store.view("annotation", kind="test.value/1", **scope)["current"] == opaque
    preference = store.view("preference", **scope)
    assert (preference["state"], preference["current"]) == ("set", "dislike")
    assert store.view("citation", revision=annotation_id(9)) == dict(state="no-declared-basis", missing=[], ineffective=[])
    assert store.view("annotation", kind="rating/1", trust={"origins": []}, **scope)["heads"] == []
    selection = dict(view="annotation", kind="rating/1", **scope)
    for invalid in (None, [], {}, {"all": False}, {"all": "true"}, {"all": True, "origins": []},
                    {"origins": [RECORDING]}, {"origins": [ORIGIN, ORIGIN]}, {"origin": [ORIGIN]}):
        store.request(json.dumps(selection | {"trust": invalid}), code=1, rule="VIEW-TRUST")
    for invalid in (None, [], {}, {"policy": "rating-active/1", "tolerance_ms": -1},
                    {"policy": "rating-active/1", "min_at": 10, "max_at": 9}):
        store.request(json.dumps(selection | {"selection": invalid}), code=1, rule="VIEW-SELECTION")
    store.request(json.dumps(dict(view="citation", revision=annotation_id(99))), code=1, rule="VIEW-UNHELD")
    store.request('{"view":"not-a-view"}', code=1, rule="VIEW-UNKNOWN")
    result = subprocess.run([cli, "view", store.state, "-"], input=b'{"view":"diagnostics"}',
                            capture_output=True, timeout=25)
    assert (result.returncode, result.stdout, result.stderr) == (0, b'{"diagnostics":[]}\n', b"")
    store.request(" " * (1 << 20) + '{"view":"diagnostics"}', code=3, rule="RESOURCE-REFUSED")


def artwork(cli, fixture, archive, root):
    """A two-edge artwork chain returns only direct accepted neighbours."""
    store = Store(cli, fixture, root)
    source = root / "artwork"
    vector = "vectors/valid/artwork-pairwise-triple/doc.mzt"
    with tarfile.open(archive, "r:gz") as contract:
        source.write_bytes(contract.extractfile(vector).read())
    store.absorb(source)
    records = [json.loads(line) for line in run(cli, "dump", source).splitlines()]
    keys = [r["link"] for r in records if "link" in r and r["link"]["relation"] == "similar-cover"]
    assert len(keys) == 2 and all(key["state"] == "accepted" for key in keys)
    a, b = keys
    common = ({a["from"], a["to"]} & {b["from"], b["to"]}).pop()
    first = ({a["from"], a["to"]} - {common}).pop()
    assert store.view("similar-covers", subject=first) == {"artworks": [common]}
    assert store.view("similar-covers", subject=first, trust={"origins": []}) == {"artworks": []}


if __name__ == "__main__":
    cli, codec, archive = sys.argv[1:]
    fixture = Fixture(codec)
    with TemporaryDirectory(prefix="mdm-adapter-views-") as path:
        root = Path(path)
        causality(cli, fixture, root / "causality")
        values(cli, fixture, root / "values")
        artwork(cli, fixture, archive, root / "artwork")
