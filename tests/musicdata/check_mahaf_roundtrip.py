"""Optional offline playlist exchange through both applications' public commands."""

import argparse
from contextlib import contextmanager
from hashlib import sha256
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
from tempfile import TemporaryDirectory
import time
import wave

from check_structure import Fixture

SPECIMEN = Path(__file__).parent / "fixtures" / "mahaf-roundtrip-v1"
PLAYLIST_ROWS = ("recording", "file", "evidence", "link", "occurrence", "former",
                 "version", "revision", "trace", "baseline", "proposal", "binding")


def run(*args, env=None, success=True, data=None):
    result = subprocess.run(args, env=env, input=data, capture_output=True, timeout=30)
    assert (result.returncode == 0) == success, (args, result)
    return result.stdout


def rows(document, kind):
    return [row[kind] for row in document if kind in row]


def read_twin(source):
    return [json.loads(line) for line in source.splitlines()]


def alias_rows(document):
    return [link for link in rows(document, "link") if link["relation"] == "same-as"]


def same_records(expected, actual, *kinds):
    for kind in kinds:
        assert rows(actual, kind) == rows(expected, kind), (kind, rows(expected, kind), rows(actual, kind))


def history_by_id(document):
    places = [place["id"] for place in rows(document, "occurrence") + rows(document, "former")]

    def place_fields(record):
        return record | {key: places[record[key]] for key in ("occurrence", "below") if key in record}

    revisions = []
    previous = []
    for revision in rows(document, "revision"):
        order = []
        for segment in revision["order"]:
            if isinstance(segment, list):
                start, length = segment
                order.extend(previous[start:start + length])
            else:
                order.append(places[segment])
        revisions.append(place_fields(revision) | {"order": order})
        previous = order
    return {
        "revision": revisions,
        "version": [row | {"observed": [places[i] for i in row["observed"]]} for row in rows(document, "version")],
        "baseline": [row | {"order": [places[i] for i in row["order"]]} for row in rows(document, "baseline")],
        "trace": sorted(map(place_fields, rows(document, "trace")), key=lambda row: row["occurrence"]),
        "proposal": [row | {"changes": list(map(place_fields, row["changes"]))}
                     for row in rows(document, "proposal")],
    }


def playlist_row_key(key):
    window, = run("xdotool", "search", "--onlyvisible", "--name", "^Muzaiten").decode().splitlines()
    run("xdotool", "windowmove", window, "0", "0", "windowsize", window, "1200", "800",
        "windowfocus", window, "key", "5")
    # The private Xvfb screen and fresh profile give the first table row a fixed position.
    run("xdotool", "sleep", "0.5", "mousemove", "--window", window, "420", "120", "click", "1",
        "key", "--delay", "100", key)


@contextmanager
def desktop(build, root, log_path):
    core = build / "tests/domain/test_domain_core_caller"
    pair = build / "tests/domain/test_domain_paired_caller"
    root.mkdir(mode=0o700)
    generation = run(core, "mint").decode().strip()
    run(pair, root, generation, "init")
    env = os.environ | {"MUZAITEN_STATE_ROOT": str(root), "MUZAITEN_STORE_GENERATION": generation,
                        "QT_QPA_PLATFORM": "xcb"}
    ctl = build / "muzaiten"

    def command(*args, success=True):
        return json.loads(run(ctl, "--json", *args, env=env, success=success))

    def held_proposal(digest):
        core_db = root / "data" / "generations" / generation / "core.sqlite"
        with sqlite3.connect(core_db.as_uri() + "?mode=ro", uri=True) as connection:
            header, = connection.execute("SELECT header FROM ops_portable_proposal WHERE digest=?",
                                         (bytes.fromhex(digest),)).fetchone()
        codec = build / "tests/musicdata/test_musicdata_codec"
        return json.loads(run(codec, "dump", data=header))

    with log_path.open("wb") as log, subprocess.Popen(
            [build / "muzaiten", "gui", "--ui", "qt"], env=env, stdout=log, stderr=log) as app:
        try:
            for _ in range(100):
                probe = subprocess.run([ctl, "--json", "status"], capture_output=True, env=env, timeout=3)
                if probe.returncode == 0:
                    break
                assert app.poll() is None, log_path.read_text()
                time.sleep(0.05)
            else:
                raise AssertionError("No selected desktop IPC")
            yield command, held_proposal
        finally:
            app.terminate()
            app.wait(timeout=15)


class MahafStore:
    def __init__(self, executable, scratch, name):
        self.executable = executable
        self.state = scratch / name / "state"
        self.library = scratch / name / "library"
        self.state.parent.mkdir()

    def command(self, *args):
        return run(self.executable, "--state-root", self.state, *args)

    def import_playlist(self, path):
        self.command("import", self.library, path)
        playlist, = json.loads(self.command("playlists", self.library))["playlists"]
        return playlist["id"], playlist["entry_count"]

    def entries(self, playlist):
        return json.loads(self.command("show", self.library, playlist))["entries"]

    def export(self, playlist, path, profile="private"):
        history = "full" if profile == "private" else "none"
        self.command("export", "--to", "mzt", "--profile", profile, "--history", history,
                     self.library, playlist, path)
        return path


def exchange(args, scratch):
    build = args.build
    output = args.output
    output.mkdir(mode=0o700)
    fixture = Fixture(build / "tests/musicdata/test_musicdata_codec")
    native = build / "mdm-conform"
    sender = MahafStore(args.mahaf, scratch, "sender")

    def check(path):
        run(args.reference, "check", path)
        run(native, path)
        product = read_twin(run(native, "dump", path))
        assert product == read_twin(run(args.reference, "dump", path)), path
        if path.suffix == ".mzt":
            sender.command("mzt", "check", path)
            assert product == read_twin(sender.command("mzt", "dump", path)), path
        return product

    def seed(carrier, basename):
        records = read_twin((SPECIMEN / f"{basename}.ndjson").read_bytes())
        path = output / f"{basename}-seed.{carrier}"
        path.write_bytes(fixture.document(carrier, *records))
        return path, records

    def receive(name, path, expected, profile="private"):
        receiver = MahafStore(args.mahaf, scratch, f"receiver-{name}")
        local, count = receiver.import_playlist(path)
        assert count == 4
        portable, = rows(expected, "header")
        assert local != portable["playlist"]
        view = receiver.entries(local)
        assert {item["occurrence"] for item in view}.isdisjoint(
            place["id"] for place in rows(expected, "occurrence"))
        received = check(receiver.export(local, output / f"received-{name}.mzt", profile))
        same_records(expected, received, "header", *PLAYLIST_ROWS)
        print(f"Mahaf receiver {name}: local handles translated, portable records preserved")

    policy = scratch / "public.json"
    policy.write_text('{"included":[]}')

    def projected(private, shared):
        want = scratch / ("oracle-" + shared.name)
        run(args.reference, "project", private, want, "--policy", policy)
        expected = check(want)
        actual = check(shared)
        if shared.suffix == ".mhm":
            # Each publication mints a generation. The oracle projects the input's generation.
            have, = rows(actual, "header")
            want, = rows(expected, "header")
            assert have["generation"] != want["generation"]
            assert have == want | {"generation": have["generation"]}
            assert actual[1:-1] == expected[1:-1]
        else:
            assert actual == expected, (shared, actual, expected)
        return actual

    print(sender.command("--version").decode().strip())
    print(run(build / "muzaiten", "--version").decode().strip())
    print(run(args.reference, "--version").decode().strip())
    path, seed_rows = seed("mzt", "playlist")
    check(path)
    local, count = sender.import_playlist(path)
    assert count == 4
    outbound = sender.export(local, output / "outbound.mzt")
    original = check(outbound)
    same_records(seed_rows, original, "header", *PLAYLIST_ROWS)
    header, = rows(original, "header")
    playlist = header["playlist"]
    places = rows(original, "occurrence")
    repeated, repeated_again, peer_place, distractor_place = places
    first = repeated["recording"]
    peer = peer_place["recording"]
    distractor = distractor_place["recording"]
    assert first == repeated_again["recording"]
    assert len({first, peer, distractor}) == 3
    assert len({place["id"] for place in places}) == len(places)
    assert {place["source"]["source"] for place in (repeated, repeated_again)} == {0, 1}

    media_path = Path("/tmp/x1b-source.wav")
    with media_path.open("xb") as stream, wave.open(stream, "wb") as audio:
        audio.setparams((1, 2, 8000, 0, "NONE", "not compressed"))
        audio.writeframes(b"\0\0" * 8000)
    media_hash = sha256(media_path.read_bytes()).digest()
    media_mtime = media_path.stat().st_mtime_ns
    foreign_file, = rows(original, "file")
    assert foreign_file["locator"] == media_path.as_uri()
    sender_shared = sender.export(local, output / "outbound-sharing.mzt", "sharing")
    public = projected(outbound, sender_shared)
    assert not rows(public, "file")
    assert not any(row["kind"] == "provider-row/1" for row in rows(public, "evidence"))
    assert "private-playlist" not in json.dumps(public) and "private-account" not in json.dumps(public)
    assert all(place.get("bound_to") != foreign_file["id"] for place in rows(public, "occurrence"))

    source_view = sender.entries(local)
    sender.command("move", sender.library, local, source_view[-1]["occurrence"], "--top")
    stale = sender.export(local, output / "sender-other-order.mzt")
    competing = check(stale)
    competing_header, = rows(competing, "header")
    assert any(loss.startswith("history omitted:") for loss in competing_header["losses"])
    same_records([{"occurrence": p} for p in places[-1:] + places[:-1]], competing, "occurrence")

    history, history_seed = seed("mhm", "history")
    check(history)
    listener, = rows(history_seed, "history")
    listens = rows(history_seed, "listen")
    assert len({listen["id"] for listen in listens}) == 3

    with desktop(build, scratch / "profile", output / "desktop.log") as (command, held_proposal):
        receipt = command("import", outbound)
        assert receipt["playlists"] == 1 and receipt["proposals"] == 0 and not receipt["replayed"]
        assert command("import", outbound) == receipt | {"replayed": True}
        assert command("import", history)["listens"] == 3

        offered, = command("matches", first)["matches"]
        assert offered["other"] == peer and not offered["withdraw"]
        assert command("matches", distractor)["matches"] == []
        accepted_id = command("match", "accept", first, peer, offered["basis"])["revision"]
        withdraw, = command("matches", first)["matches"]
        assert withdraw["withdraw"] and withdraw["basis"] == accepted_id
        accepted = output / "accepted.mzt"
        command("export", "playlist", playlist, accepted)
        accepted_rows = check(accepted)
        accepted_link, = alias_rows(accepted_rows)
        assert accepted_link["id"] == accepted_id and accepted_link["state"] == "accepted"
        assert {accepted_link["from"], accepted_link["to"]} == {first, peer}
        same_records(original, accepted_rows, "header", *(kind for kind in PLAYLIST_ROWS if kind != "link"))
        assert [link for link in rows(accepted_rows, "link") if link != accepted_link] == rows(original, "link")
        receive("accepted", accepted, accepted_rows)
        accepted_history = output / "history-accepted.mhm"
        command("export", "history", listener["listener"], accepted_history)
        same_records(history_seed, check(accepted_history), "history", "listen")

        withdrawn_id = command("match", "withdraw", first, peer, accepted_id)["revision"]
        offered_again, = command("matches", first)["matches"]
        assert not offered_again["withdraw"]
        withdrawn = output / "withdrawn.mzt"
        command("export", "playlist", playlist, withdrawn)
        withdrawn_rows = check(withdrawn)
        by_id = {link["id"]: link for link in alias_rows(withdrawn_rows)}
        assert by_id[accepted_id] == accepted_link and by_id[withdrawn_id]["supersedes"] == [accepted_id]
        assert by_id[withdrawn_id]["state"] == "retracted"
        same_records(original, withdrawn_rows, "header", *(kind for kind in PLAYLIST_ROWS if kind != "link"))
        assert [link for link in rows(withdrawn_rows, "link") if link["id"] not in by_id] == rows(original, "link")
        receive("withdrawn", withdrawn, withdrawn_rows)

        private = output / "history-private.mhm"
        command("export", "history", listener["listener"], private)
        same_records(history_seed, check(private), "history", "listen")
        assert command("import", history)["replayed"]
        shared_history = output / "history-sharing.mhm"
        command("export", "history", listener["listener"], shared_history, "--sharing")
        assert not rows(projected(private, shared_history), "listen")
        sharing = output / "withdrawn-sharing.mzt"
        command("export", "playlist", playlist, sharing, "--sharing")
        shared = projected(withdrawn, sharing)
        receive("sharing", sharing, shared, "sharing")

        playlist_row_key("shift+n")
        reordered = output / "locally-reordered.mzt"
        local_order = [places[1], places[0], *places[2:]]

        def export_order(path, expected):
            for attempt in range(20):
                command("export", "playlist", playlist, path)
                if rows(read_twin(run(native, "dump", path)), "occurrence") == expected:
                    return
                assert attempt < 19, "Desktop did not commit the requested occurrence order"
                path.unlink()
                time.sleep(0.05)

        export_order(reordered, local_order)
        after_reorder = check(reordered)
        preserved = history_by_id(withdrawn_rows)
        history_after = history_by_id(after_reorder)
        local_revision = history_after["revision"].pop()
        assert history_after == preserved
        assert local_revision["cause"] == "reorder"
        assert local_revision["id"] == rows(after_reorder, "header")[0]["revision"]
        assert local_revision["order"] == [place["id"] for place in local_order]
        same_records(withdrawn_rows, after_reorder, "former", "binding", "recording", "evidence", "link", "file")
        receive("locally-reordered", reordered, after_reorder)
        assert command("import", outbound)["replayed"]
        stale_receipt = command("import", stale)
        assert stale_receipt["proposals"] == 1 and not stale_receipt["replayed"], stale_receipt
        assert command("import", stale) == stale_receipt | {"replayed": True}
        proposal, = command("proposals", playlist)["orders"]
        assert proposal["revision"] == competing_header["revision"]
        assert held_proposal(proposal["digest"]) == competing_header
        proposed = command("proposals", playlist, proposal["digest"])["occurrences"]
        assert [place["occurrence"] for place in proposed] == [place["id"] for place in rows(competing, "occurrence")]
        final = output / "after-stale.mzt"
        command("export", "playlist", playlist, final)
        assert check(final) == check(reordered)

        playlist_row_key("u")
        undone = output / "undone.mzt"
        export_order(undone, rows(withdrawn_rows, "occurrence"))
        undo_rows = check(undone)
        undone_history = history_by_id(undo_rows)
        inverse = undone_history["revision"].pop()
        assert undone_history == history_by_id(after_reorder)
        assert inverse["cause"] == "undo" and inverse["order"] == preserved["revision"][-1]["order"]
        assert inverse["restored"] == len(preserved["revision"]) - 1
        receive("undone", undone, undo_rows)

    reopened = output / "reopened.mzt"
    command("export", "playlist", playlist, reopened)
    assert check(reopened) == undo_rows

    with desktop(build, scratch / "shared-profile", output / "shared-desktop.log") as (command, _):
        assert command("import", sender_shared)["playlists"] == 1
        refusal = command("play-file", "--file", foreign_file["id"], success=False)
        assert "unavailable" in refusal["error"], refusal
        refusal = command("rate", "raw", "75", "--file", foreign_file["id"], success=False)
        assert "error" in refusal
        assert sha256(media_path.read_bytes()).digest() == media_hash
        assert media_path.stat().st_mtime_ns == media_mtime
    print("Selected IPC: alias and stale order revisions, distinct listens, sharing and media unchanged")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument("mahaf", type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument("reference", type=lambda path: Path(path).resolve(strict=True))
    parser.add_argument("output", type=lambda path: Path(path).resolve())
    args = parser.parse_args()
    assert os.environ.get("HOME") == "/tmp/home" and os.environ.get("DBUS_SESSION_BUS_ADDRESS")
    assert {name for _, name in socket.if_nameindex()} == {"lo"}, "Use the private tools/test-session wrapper"
    with TemporaryDirectory(prefix="mzt-peer-") as directory:
        exchange(args, Path(directory))


if __name__ == "__main__":
    main()
