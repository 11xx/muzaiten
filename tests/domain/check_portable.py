"""Exercise portable admission and publication using the selected product stores."""

from hashlib import sha1
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tarfile
import time
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "musicdata"))
from check_reader import annotation, archive_header, link, places, row
from check_structure import Fixture, header, identity

ctl, desktop, pair, core, native, codec, contract = map(Path, sys.argv[1:8])
fixture = Fixture(codec)
origin, listener, history, playlist = (identity(kind) for kind in ("origin", "listener", "history", "playlist"))
recording, peer = (identity("recording", i) for i in (1, 2))
term = "musicbrainz-recording:7e848978-ddb3-43f9-914a-a45359b0a56d"


def run(*args, env=None, code=0, data=None):
    result = subprocess.run(args, input=data, capture_output=True, timeout=40, env=env)
    assert result.returncode == code, (args, result)
    return result.stdout


def document(path, carrier, *records):
    path.write_bytes(fixture.document(carrier, *records))
    return path


def raw_records(path):
    twin = run(native, "dump", path, "--profile", "muzaiten")
    return [json.loads(line) for line in twin.splitlines()]


def verify(path):
    run(native, path)
    if (reference := os.getenv("MZT_REFERENCE_READER")):
        report = json.loads(run(reference, "check", path))
        assert report["counts"]["header"] == 1


def selected(root):
    root.mkdir(mode=0o700)
    generation = run(core, "mint").decode().strip()
    run(pair, root, generation, "init")
    return generation, os.environ | {"MUZAITEN_STATE_ROOT": str(root), "MUZAITEN_STORE_GENERATION": generation}


def command(env, *args, code=0):
    return json.loads(run(ctl, "--json", *args, env=env, code=code))


def check_snapshot(root, generation, checked_recording, checked_listen, held):
    expected = f"held {held} {held}\n".encode()
    assert expected in run(pair, root, generation, "read", checked_recording, checked_listen)


def verify_spool_scope(root, env):
    key = sha1(str(root / "state").encode()).hexdigest()[:8]
    address = str(Path(os.environ["XDG_RUNTIME_DIR"]) / f"muzaiten-{key}.sock")
    def request(connection, verb, args):
        message = json.dumps({"command": verb, "args": args}).encode() + b"\n"
        assert len(message) < 256
        connection.sendall(message)
        with connection.makefile("rb") as reply:
            return json.loads(reply.readline())

    args = {"store_generation": env["MUZAITEN_STORE_GENERATION"]}
    with socket.socket(socket.AF_UNIX) as uploader, socket.socket(socket.AF_UNIX) as stranger:
        uploader.settimeout(3)
        stranger.settimeout(3)
        uploader.connect(address)
        stranger.connect(address)
        wrong_generation = request(stranger, "portable-prepare",
                                   {"store_generation": "another-generation", "ancestors": 0})
        assert wrong_generation["code"] == "wrong-owner"
        offer = request(uploader, "portable-prepare", args | {"ancestors": 0})
        assert offer["ok"]
        assert request(stranger, "portable-import", args | {"operation": offer["operation"]})["code"] == "wrong-owner"
    spool = Path(offer["stage"])
    for _ in range(100):
        if not spool.exists():
            break
        time.sleep(0.01)
    assert not spool.exists()


def live_fixture(root, env, file, first, last, playlist_id, directory):
    with (directory / "desktop.log").open("wb") as log, subprocess.Popen([desktop], env=env, stdout=log, stderr=log) as app:
        try:
            for _ in range(100):
                probe = subprocess.run([ctl, "--json", "status"], capture_output=True, env=env, timeout=3)
                if probe.returncode == 0:
                    break
                assert app.poll() is None
                time.sleep(0.05)
            else:
                raise AssertionError("Desktop IPC did not become ready")
            verify_spool_scope(root, env)
            result = command(env, "import", file)
            assert result["playlists"] == 1 and not result["replayed"], result
            assert not list((root / "state" / "portable-transfers").glob("portable-transfer-*"))
            output = directory / "live-export.mzt"
            command(env, "export", "playlist", playlist_id, output)
            verify(output)
            rows = [body["occurrence"] for body in raw_records(output) if "occurrence" in body]
            assert rows[0]["id"] == first and rows[-1]["id"] == last, (rows[:1], rows[-1:])
        finally:
            app.terminate()
            app.wait(timeout=15)
    output = directory / "reopened-export.mzt"
    command(env, "export", "playlist", playlist_id, output)
    rows = [body["occurrence"] for body in raw_records(output) if "occurrence" in body]
    assert rows[0]["id"] == first and rows[-1]["id"] == last


def test_selected(directory):
    root = directory / "selected"
    generation, env = selected(root)
    pair_path = root, generation
    artistless = row("recording", 1)
    original = header("mzt")
    original["header"]["name"] = "Imported order"
    note = {"ext": {"kind": "example.observation/1", "class": "personal",
                    "about": [recording], "value": {"authorization": []}}}
    first = document(directory / "small.mzt", "mzt", original, artistless, *places(recording, 2, 1), note)
    run(native, first)
    result = command(env, "import", first)
    assert result["playlists"] == 1 and result["proposals"] == 0 and not result["replayed"], result
    retry = command(env, "import", first)
    assert retry == result | {"replayed": True}, retry
    assert command(env | {"MUZAITEN_STORE_GENERATION": "legacy"}, "import", first, code=1)["code"] == "unavailable"

    stale_header = header("mzt")
    stale_header["header"].update(revision=identity("revision", 2), base_revision=identity("revision", 99))
    stale = document(directory / "stale.mzt", "mzt", stale_header, artistless, *places(recording, 1, 2))
    assert command(env, "import", stale)["proposals"] == 1
    proposal, = command(env, "proposals", playlist)["orders"]
    retained = command(env, "proposals", playlist, proposal["digest"])["occurrences"]
    assert [place["occurrence"] for place in retained] == [identity("occurrence", n) for n in (1, 2)]
    export = directory / "selected.mzt"
    command(env, "export", "playlist", playlist, export)
    private = raw_records(export)
    assert note in private
    current = [record["occurrence"]["id"] for record in private if "occurrence" in record]
    assert current == [identity("occurrence", n) for n in (2, 1)], current
    verify(export)
    data = export.read_bytes()
    assert command(env, "export", "playlist", playlist, export, code=1)["error"] == "OUTPUT-EXISTS"
    assert export.read_bytes() == data
    bad = directory / "late.mzt"
    bad.write_bytes(stale.read_bytes() + b"\0")
    assert command(env, "import", bad, code=1)["code"] == "document"
    huge = directory / "sparse.mzt"
    with huge.open("wb") as handle:
        handle.write(first.read_bytes()[:12])
        handle.truncate((1 << 30) + 1)
    assert command(env, "import", huge, code=1)["code"] == "resource-limit"
    assert command(env, "proposals", playlist)["orders"] == [proposal]
    race_header = header("mzt")
    race_header["header"]["revision"] = identity("revision", 7)
    race = document(directory / "race.mzt", "mzt", race_header, artistless, *places(recording, 1, 2))
    assert run(pair, *pair_path, "portable-edit-race", race, playlist).startswith(b"retained local edit")

    # Hold a second recording and repeat listens outside the playlist's closure.
    root_header = archive_header("mlb", listeners=[listener], histories=[history], playlists=[playlist])
    plays = [row("listen", i, history=history, origin=origin, recording=peer, witness="manual",
                 at={"precision": "second", "utc": 1000, "anchor": "unknown"}) for i in (1, 2)]
    section = {"section": {k: original["header"][k] for k in ("playlist", "revision", "kind", "name")}}
    bundle = document(directory / "root.mlb", "mlb", root_header, artistless, row("recording", 2),
                      row("history", listener=listener, kind="native"), *plays, section, *places(recording, 2, 1))
    base = {"generation": root_header["header"]["generation"], "sha256": raw_records(bundle)[-1]["trailer"]["sha256"]}
    tip_header = archive_header("mlb", number=2, listeners=[listener])
    tip_header["header"]["base"] = base
    tip = document(directory / "tip.mlb", "mlb", tip_header, annotation(1, peer, value=85),
                   annotation(2, peer, kind="preference/1", value="like"))
    assert command(env, "import", tip, code=1)["code"] == "invalid-ancestry"
    listen = identity("listen")
    check_snapshot(*pair_path, peer, listen, 0)
    fault_args = [pair, *pair_path, "portable-import", tip, bundle]
    assert run(*fault_args, env=env | {"MZT_PAIR_FAULT": "portable-before"}, code=-signal.SIGKILL) == b"transaction-boundary\n"
    check_snapshot(*pair_path, peer, listen, 0)
    assert run(*fault_args, env=env | {"MZT_PAIR_FAULT": "portable-after"}, code=-signal.SIGKILL) == b"transaction-boundary\n"
    check_snapshot(*pair_path, peer, listen, 1)
    receipt = command(env, "import", tip, "--base", bundle)
    assert receipt["replayed"] and receipt["listens"] == 2

    exported_history = directory / "history.mhm"
    command(env, "export", "history", listener, exported_history)
    verify(exported_history)
    rows = raw_records(exported_history)
    assert [item["listen"] for item in rows if "listen" in item] == [item["listen"] for item in plays]
    assert [item["annotation"] for item in rows if "annotation" in item] == [
        annotation(1, peer, value=85)["annotation"], annotation(2, peer, kind="preference/1", value="like")["annotation"]]
    whole = directory / "library.mlb"
    command(env, "export", "library", whole)
    verify(whole)
    public_bundle = directory / "sharing.mlb"
    command(env, "export", "library", public_bundle, "--sharing")
    verify(public_bundle)
    shared = directory / "sharing.mzt"
    command(env, "export", "playlist", playlist, shared, "--sharing")
    verify(shared)
    assert note not in raw_records(shared)

    match_header = header("mzt")
    match_header["header"]["playlist"] = identity("playlist", 2)
    proofs = [row("evidence", i, kind="authority-resolution/1", subject=subject, origin=origin, at=0,
                  method="observed", attribution={}, value={"requested": term, "resolved": term, "outcome": "same"})
              for i, subject in enumerate((recording, peer), 1)]
    links = [link(i, subject, term, "identified-by", state="accepted", cites=[identity("evidence", i)])
             for i, subject in enumerate((recording, peer), 1)]
    match_input = document(directory / "match.mzt", "mzt", match_header, artistless, row("recording", 2),
                           *proofs, *links, *places(recording, 3), *places(peer, 4))
    run(native, match_input)
    assert command(env, "matches", recording)["matches"] == []
    command(env, "import", match_input)
    offered, = command(env, "matches", recording)["matches"]
    assert offered["other"] == peer and offered["basis"] == term and not offered["withdraw"]
    heads = (core, *pair_path, "heads-link", recording, "same-as", "entity", peer)
    assert run(*heads).startswith(b"inactive ")
    accepted = command(env, "match", "accept", recording, peer, term)
    assert run(*heads).startswith(b"accepted ")
    withdrawn, = command(env, "matches", recording)["matches"]
    assert withdrawn["withdraw"] and withdrawn["basis"] == accepted["revision"]
    command(env, "match", "withdraw", recording, peer, accepted["revision"])
    assert not run(*heads).startswith(b"accepted ")
    assert run(core, *pair_path, "trust", origin) == b"none\n"
    after_match = directory / "history-after-match.mhm"
    command(env, "export", "history", listener, after_match)
    assert [r for r in raw_records(after_match) if "listen" in r or "annotation" in r] == [
        r for r in rows if "listen" in r or "annotation" in r]
    check_snapshot(*pair_path, peer, listen, 1)
    print("offline selection, refusal, atomic rollback, lost reply, exports, evidence match and withdrawal")


def test_pinned(directory):
    with tarfile.open(contract, "r:gz") as corpus:
        def extract(name, target):
            target.write_bytes(corpus.extractfile(name).read())
            return target

        for case in ("stale-base", "historyless-revision-proposal", "alias-continuity", "export-alias-either-endpoint"):
            folder = directory / case
            folder.mkdir()
            root = folder / "profile"
            generation, env = selected(root)
            extension = "mhm" if case == "export-alias-either-endpoint" else "mzt"
            here = f"conformance/scenarios/{case}"
            first = extract(f"{here}/input-0.{extension}", folder / f"base.{extension}")
            command(env, "import", first)
            if case in ("stale-base", "historyless-revision-proposal"):
                changed = extract(f"{here}/input-1.mzt", folder / "incoming.mzt")
                assert command(env, "import", changed)["proposals"] == 1
            if case == "alias-continuity":
                subjects = (recording.encode(), peer.encode())
                admitted = run(core, root, generation, "canonical", "same-as", peer, "all")
                assert all(b"member " + subject in admitted for subject in subjects)
                separate = run(core, root, generation, "canonical", "same-as", peer)
                assert b"member " + subjects[0] not in separate
                bad = extract("vectors/invalid/SAMEAS-KIND/doc.bin", folder / "wrong-kind.mzt")
                assert command(env, "import", bad, code=1)["error"] == "SAMEAS-KIND"
            output = folder / f"out.{extension}"
            if extension == "mhm":
                command(env, "export", "history", identity("listener", 2), output)
                assert raw_records(output)[1:-1] == raw_records(first)[1:-1]
            else:
                command(env, "export", "playlist", playlist, output)
                assert [r for r in raw_records(output) if "occurrence" in r] == [
                    r for r in raw_records(first) if "occurrence" in r]
            verify(output)
    print("pinned stale-base, historyless proposals, alias continuity, either-endpoint export and wrong-kind refusal")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="mzt-portable-") as scratch:
        directory = Path(scratch)
        test_selected(directory)
        test_pinned(directory)
        live_root = directory / "live"
        _, live_env = selected(live_root)
        if len(sys.argv) == 9:
            large = Path(sys.argv[8])
            assert large.stat().st_size == 121824
            records = raw_records(large)
            places_in = [r["occurrence"]["id"] for r in records if "occurrence" in r]
            playlist_id = records[0]["header"]["playlist"]
            assert len(places_in) == 8193
            live_fixture(live_root, live_env, large, places_in[0], places_in[-1], playlist_id, directory)
        else:
            live_fixture(live_root, live_env, directory / "small.mzt",
                         identity("occurrence", 2), identity("occurrence"), playlist, directory)
        print("live desktop IPC staged reference and selected playlist export")
