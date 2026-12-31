"""Exercise explicit cutover through the native CLI and selected runtime."""

from contextlib import closing, contextmanager
import fcntl
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import check_prepare as prep


class LegacyCutover(unittest.TestCase):
    setUp = prep.PrepareLegacy.setUp
    run_cli = prep.PrepareLegacy.run_cli
    digest = prep.PrepareLegacy.digest

    def originals(self):
        return {path: state for path, state in prep.fingerprint(self.root).items()
                if path.startswith("data/media/") or path.split("/")[-1].split(".sqlite")[0]
                in ("library", "playlists", "history", "state") and "/generations/" not in path}

    def prepare(self, operation, media=None):
        self.operation = operation
        self.media = media
        extra = ("--media-root", media) if media else ()
        self.source_digest = self.digest()
        self.receipt = json.loads(self.run_cli(*self.command, "prepare", self.workspace, operation,
                                              self.source_digest, *extra).stdout)
        return self.receipt

    def cutover(self, verb, expected=0, digest=None):
        arguments = [*self.command, verb, self.workspace, self.operation, self.source_digest,
                     digest or self.receipt["preparation_digest"], "--prior", "legacy"]
        if self.media:
            arguments += ["--media-root", self.media]
        return json.loads(self.run_cli(*arguments, expected=expected).stdout)

    def selected(self, generation="selected"):
        return dict(self.env, MUZAITEN_STORE_GENERATION=generation)

    def pair_ids(self, data):
        generation = self.receipt["generation"]
        folder = Path(data) / "generations" / generation
        def read(path):
            return closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True))
        with read(folder / "core.sqlite") as core, read(folder / "history.sqlite") as history:
            return (core.execute("SELECT public_id FROM identity JOIN occurrence ON rid=occurrence_rid "
                                 "WHERE current=1 ORDER BY public_id").fetchall(),
                    history.execute("SELECT public_id FROM history_listen ORDER BY public_id").fetchall())

    def test_selection_roundtrip(self):
        before = self.originals()
        receipt = self.prepare("cutover")
        self.assertTrue(receipt["reviewable"])
        generation = receipt["generation"]
        prepared_data = Path(receipt["output"]) / "data"
        ids = self.pair_ids(prepared_data)
        self.assertEqual(tuple(map(len, ids)), (9, 2))
        pointer = self.data / "generations/selected.cbor"
        self.assertFalse(pointer.exists())
        self.assertIn("reviewed digest", self.cutover("confirm", 2, digest="0" * 64)["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(self.cutover("confirm")["selected"], generation)
        self.assertEqual(self.pair_ids(self.data), ids)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        default = {key: value for key, value in self.env.items() if key != "MUZAITEN_STORE_GENERATION"}
        self.assertEqual(json.loads(self.run_cli(*self.command, "inspect", env=default).stdout)["source_digest"],
                         self.source_digest)

        self.run_cli(prep.CTL, "--json", "genre-alias", "set", "after", "adoption", env=self.selected())
        self.assertTrue(self.cutover("confirm")["replayed"])
        self.assertEqual(self.cutover("rollback")["selected"], "legacy")
        self.assertFalse(pointer.exists())
        self.assertTrue(self.cutover("rollback")["replayed"])
        self.assertTrue(self.cutover("confirm")["replayed"])
        self.assertFalse(pointer.exists())
        kept = json.loads(self.run_cli(prep.CTL, "--json", "genre-alias", "list",
                                       env=self.selected(generation)).stdout)
        self.assertEqual(kept, [{"alias": "after", "canonical": "adoption"}])
        self.assertEqual(self.cutover("resume")["selected"], generation)
        self.assertTrue(self.cutover("resume")["replayed"])
        self.assertEqual(self.pair_ids(self.data), ids)
        self.assertEqual(self.originals(), before)

    def test_changed_source_preparation_and_writer_refuse(self):
        receipt = self.prepare("changed")
        root = Path(receipt["output"])
        env = dict(self.selected(receipt["generation"]), MUZAITEN_STATE_ROOT=str(root))
        self.run_cli(prep.CTL, "genre-alias", "set", "changed", "metadata", env=env)
        error = self.cutover("confirm", 2)["issues"][0]["error"]
        self.assertIn("changed after review", error)
        self.assertFalse((self.data / "generations/selected.cbor").exists())

        borrowed = self.prepare("borrowed")
        entry = Path(borrowed["output"]) / "data/generations" / borrowed["generation"] / "unrelated"
        entry.write_bytes(b"borrowed")
        self.assertIn("borrowed entry", self.cutover("confirm", 2)["issues"][0]["error"])
        self.assertEqual(entry.read_bytes(), b"borrowed")

        self.prepare("source")
        with prep.connect(self.library) as db, db:
            db.execute("UPDATE tracks SET title='Edited after review' WHERE id=1")
        self.assertIn("cut changed", self.cutover("confirm", 2)["issues"][0]["error"])
        self.prepare("busy")
        hold = """import sqlite3,sys
db=sqlite3.connect(sys.argv[1])
db.execute("BEGIN IMMEDIATE")
print("owned",flush=True)
sys.stdin.read()
"""
        with subprocess.Popen([sys.executable, "-c", hold, self.history], stdin=subprocess.PIPE,
                              stdout=subprocess.PIPE, text=True) as owner:
            try:
                self.assertEqual(owner.stdout.readline(), "owned\n")
                self.assertIn("active SQLite connection", self.cutover("confirm", 2)["issues"][0]["error"])
            finally:
                owner.communicate(timeout=8)
        self.assertFalse((self.data / "generations/selected.cbor").exists())

    def test_playlist_match_evidence_replay(self):
        kind = "org.muzaiten.legacy-playlist-match/1"
        candidates = ["/private/z.flac", "file:/private/a.flac", "/private/z.flac"]
        with prep.connect(self.data / "playlists.sqlite") as db, db:
            db.execute("UPDATE playlist_items SET status='multi',track_path=NULL,source_text=?,query=?,"
                       "candidates=?,external_id=? WHERE id=12",
                       ("original source", "original query", json.dumps(candidates), "original external"))
            db.execute("UPDATE playlist_items SET status='pending',track_path=NULL,source_text=? WHERE id=13",
                       ("pending source",))
            db.execute("UPDATE playlist_items SET status='matched',track_path=? WHERE id=14",
                       (prep.legacy_fixture.track(2),))

        receipt = self.prepare("playlist-match-evidence")
        self.cutover("confirm")
        folder = self.data / "generations" / receipt["generation"]
        core = folder / "core.sqlite"
        selector = folder.parent / "selected.cbor"
        before = selector.read_bytes(), self.originals()
        lineage = self.workspace / ".legacy-lineage.sqlite"
        with prep.connect(lineage) as db:
            ids = dict(db.execute("SELECT coordinate,id FROM assigned WHERE kind='occurrence'"))

        def evidence():
            with prep.connect(core) as db:
                return {subject: (key, origin, body) for subject, key, origin, body in db.execute("""SELECT
                    item.public_id, holding.public_id, origin.public_id, record.body FROM evidence
                    JOIN record USING(rid) JOIN identity holding USING(rid)
                    JOIN identity item ON item.rid=subject_rid JOIN identity origin ON origin.rid=origin_rid
                    WHERE evidence.kind=?""", (kind,))}

        def text(value):
            raw = value.encode()
            self.assertLess(len(raw), 24)
            return bytes([0x60 + len(raw)]) + raw

        def occurrences():
            with prep.connect(core) as db:
                return db.execute("SELECT * FROM occurrence ORDER BY occurrence_rid").fetchall()

        expected = evidence()
        self.assertEqual(set(expected), {ids[f"playlist-item:{row}"] for row in range(11, 15)})
        _, origin, multi = expected[ids["playlist-item:12"]]
        self.assertEqual(origin, receipt["source_origin"])
        for key, value in (("class", "private"), ("source_text", "original source"),
                           ("query", "original query"), ("external_id", "original external")):
            self.assertIn(text(key) + text(value), multi)
        self.assertIn(text("candidates") + b"\x83" + b"".join(map(text, candidates)), multi)
        for key in ("added_at", "modified_at"):
            self.assertIn(text(key) + b"\x1a" + prep.legacy_fixture.TIME.to_bytes(4, "big"), multi)
        pending = expected[ids["playlist-item:13"]][2]
        self.assertIn(text("candidates") + b"\x80", pending)
        self.assertIn(text("source_text") + text("pending source"), pending)

        # Model an adopted generation from a writer that omitted match evidence.
        # The current occurrence bodies may contain newer edits or tombstones.
        with prep.connect(core) as db, db:
            held = db.execute("SELECT rid FROM evidence WHERE kind=?", (kind,)).fetchall()
            db.execute("DELETE FROM evidence WHERE kind=?", (kind,))
            db.executemany("DELETE FROM record WHERE rid=?", held)
            db.executemany("DELETE FROM identity WHERE rid=?", held)
            db.execute("UPDATE occurrence SET current=0,place=NULL WHERE occurrence_rid="
                       "(SELECT rid FROM identity WHERE public_id=?)", (ids["playlist-item:13"],))
            db.execute("UPDATE occurrence SET place=2 WHERE occurrence_rid=(SELECT rid FROM identity WHERE public_id=?)",
                       (ids["playlist-item:14"],))
            def chosen(item):
                return db.execute("""SELECT r.public_id,f.public_id,r.rid,f.rid,o.body FROM occurrence o
                    JOIN identity i ON i.rid=o.occurrence_rid JOIN identity r ON r.rid=o.recording_rid
                    JOIN identity f ON f.rid=o.bound_to_rid WHERE i.public_id=?""", (item,)).fetchone()
            old_recording, old_file, _, _, body = chosen(ids["playlist-item:11"])
            recording, file, recording_rid, file_rid, _ = chosen(ids["playlist-item:14"])
            self.assertNotEqual((old_recording, old_file), (recording, file))
            self.assertIn(text("Item 0"), body)
            body = body.replace(text("Item 0"), text("Edited"))
            body = body.replace(old_recording.encode(), recording.encode()).replace(old_file.encode(), file.encode())
            db.execute("UPDATE occurrence SET body=?,recording_rid=?,bound_to_rid=? WHERE occurrence_rid="
                       "(SELECT rid FROM identity WHERE public_id=?)",
                       (body, recording_rid, file_rid, ids["playlist-item:11"]))
        current = occurrences()

        # A registry coordinate for another row of the same playlist cannot attach evidence.
        a, b = ids["playlist-item:12"], ids["playlist-item:13"]
        def assign(db, coordinate, identity):
            db.execute("UPDATE assigned SET id=? WHERE kind='occurrence' AND coordinate=?", (identity, coordinate))
        with prep.connect(lineage) as db, db:
            assign(db, "playlist-item:12", "unused")
            assign(db, "playlist-item:13", a)
            assign(db, "playlist-item:12", b)
        self.assertIn("does not match", self.cutover("recover-matches", 2)["issues"][0]["error"])
        self.assertEqual(evidence(), {})
        self.assertEqual(occurrences(), current)
        with prep.connect(lineage) as db, db:
            assign(db, "playlist-item:12", "unused")
            assign(db, "playlist-item:13", b)
            assign(db, "playlist-item:12", a)

        witnesses = {path: path.read_bytes() for path in folder.glob("*.sqlite.accepted")}
        self.assertEqual(len(witnesses), 2)
        reply = self.cutover("recover-matches")
        self.assertTrue(reply["replayed"])
        self.assertEqual(reply["playlist_match_evidence_added"], len(expected))
        self.assertEqual(evidence(), expected)
        self.assertEqual(occurrences(), current)

        # Retry after Core's transaction reached disk but the witnesses did not.
        for path, saved in witnesses.items():
            path.write_bytes(saved)
        self.assertEqual(self.cutover("recover-matches")["playlist_match_evidence_added"], 0)
        self.assertEqual(evidence(), expected)
        self.assertEqual(occurrences(), current)
        self.assertEqual((selector.read_bytes(), self.originals()), before)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    def test_existing_selector_is_preserved(self):
        with LegacyCutover().fixture() as earlier:
            old = earlier.prepare("earlier")
            earlier.cutover("confirm")
            self.assertTrue(self.prepare("before-pointer")["reviewable"])
            previous = self.data / "generations"
            previous.mkdir(mode=0o700)
            selected = earlier.data / "generations"
            shutil.copytree(selected / old["generation"], previous / old["generation"])
            shutil.copy2(selected / "selected.cbor", previous)
            before = prep.fingerprint(previous)
            self.assertIn("current selector", self.cutover("confirm", 2)["issues"][0]["error"])
            report = self.prepare("new")
            self.assertEqual(report["prior_selector"], old["generation"])
            self.assertFalse(report["reviewable"])
            self.assertIn("prior selection", self.cutover("confirm", 2)["issues"][0]["error"])
            self.assertEqual(prep.fingerprint(previous), before)

    def test_historical_catalogue_and_private_facts(self):
        media = self.data / "media"
        one, two = media / "01.flac", media / "02.mp3"
        bad = media / "03.opus"
        placeholder = media / "04.wav"
        with prep.connect(self.library) as lib, lib:
            for n, path, release in ((1, one, "00000000-0000-4000-8000-000000000011"),
                    (2, two, "00000000-0000-4000-8000-000000000012"), (3, bad, None), (4, placeholder, None)):
                lib.execute("UPDATE tracks SET path=?,parent_dir=?,album_artist_name='Same Name',album_title='Same Title',"
                            "musicbrainz_release_id=?,metadata_scanned=?,missing=?,scan_error=? WHERE id=?",
                            (str(path), str(media), release, int(n != 4), int(n == 4), "read error" if n == 3 else None, n))
            lib.executemany("INSERT INTO track_genres VALUES(?,?,?)",
                            [(1, "Bridge Genre", "bridge genre"), (2, "Bridge Genre", "bridge genre"),
                             (3, "Failed Genre", "failed genre"), (4, "Placeholder Genre", "placeholder genre")])
            lib.execute("INSERT INTO user_album_ratings VALUES('Same Name','Same Title',74,'2024-01-02 03:04:05')")
        with prep.connect(self.history) as history, history:
            history.execute("""INSERT INTO playcount_baselines(source,artist,title,mb_recording_id,
                matched_track_path,count,synced_at) VALUES('lastfm','Same Name','Song',
                '00000000-0000-4000-8000-000000000001',?,17,1700000000)""", (str(one),))
        before = self.originals()
        digest = self.prepare("catalogue")
        self.assertEqual(digest["preview"]["retained_unresolved"], {"album_ratings": 1, "playcount_baselines": 1})
        self.assertEqual(digest["reopened_history"]["listens"], 2)
        self.cutover("confirm")
        history_path = self.data / "generations" / digest["generation"] / "history.sqlite"
        with prep.connect(history_path) as history:
            self.assertEqual(history.execute("""SELECT count(*) FROM history_evidence e
                JOIN history_lineage l ON l.rid=e.subject_rid
                WHERE e.kind='aggregate-count/1'""").fetchone(), (1,))
        facts = json.loads(self.run_cli(prep.CTL, "--json", "legacy-bridge", "facts", env=self.selected()).stdout)
        values = {fact["kind"]: fact["value"] for fact in facts["facts"]}
        self.assertEqual(values["org.muzaiten.legacy-album-rating/1"]["rating"], 74)
        self.assertEqual(values["org.muzaiten.legacy-playcount-baseline/1"]["count"], 17)
        self.assertEqual(values["org.muzaiten.legacy-playcount-baseline/1"]["matched_path"], str(one))
        self.assertEqual({row["stated_release"] for row in facts["edition_candidates"] if row["stated_release"]},
                         {"00000000-0000-4000-8000-000000000011", "00000000-0000-4000-8000-000000000012"})
        report = self.run_cli(prep.CTL, "--json", "genre-report", env=self.selected()).stdout
        self.assertIn("bridge genre", report)
        self.assertNotIn("failed genre", report)
        self.assertNotIn("placeholder genre", report)
        self.run_cli(prep.APP, "--startup-probe", env=self.selected())
        runtime = self.data / "generations" / digest["generation"] / "bridge-runtime"
        self.assertFalse((self.root / "config/muzaiten.conf").exists())
        self.assertTrue((runtime / "config/muzaiten.conf").is_file())
        with prep.connect(runtime / "state/scrobble-delivery.sqlite") as delivery:
            self.assertEqual(delivery.execute("SELECT count(*) FROM scrobble_delivery WHERE generation_id=?",
                                               (digest["generation"],)).fetchone(), (0,))
        self.assertEqual(self.originals(), before)

        folder = self.root.parent / "checkpoint"
        folder.mkdir(mode=0o700)
        checkpoint = json.loads(self.run_cli(prep.CTL, "checkpoint", "advance", folder,
                                             env=self.selected()).stdout)
        tip = checkpoint["segments"][-1]
        lineage = [checkpoint[key] for key in ("installation", "core_origin", "history_origin")]
        pointer = self.data / "generations/selected.cbor"
        reviewed = pointer.read_bytes()
        refused = self.run_cli(prep.CTL, "checkpoint", "activate", folder, *lineage, tip["generation"],
                               tip["sha256"], self.root, digest["generation"], "foreign-selector", "--own-library",
                               expected=1, env=self.selected())
        self.assertIn("managed by legacy-bridge", refused.stderr)
        self.assertEqual(pointer.read_bytes(), reviewed)
        recovered = self.root.parent / "recovered"
        self.run_cli(prep.CTL, "checkpoint", "restore", folder, *lineage, tip["generation"],
                     tip["sha256"], recovered, "recovery", "--own-library", env=self.selected())
        restored_env = dict(self.selected(), MUZAITEN_STATE_ROOT=str(recovered))
        restored = json.loads(self.run_cli(prep.CTL, "--json", "legacy-bridge", "facts",
                                          env=restored_env).stdout)
        self.assertEqual(restored, facts)

        with LegacyCutover().fixture() as foreign:
            other = foreign.prepare("foreign")
            env = dict(foreign.selected(other["generation"]), MUZAITEN_STATE_ROOT=other["output"])
            archive = folder / "_".join(lineage) / f'{tip["generation"]}.mlb'
            self.run_cli(prep.CTL, "--json", "import", archive, env=env)
            report = json.loads(self.run_cli(prep.CTL, "--json", "legacy-bridge", "facts", env=env).stdout)
            self.assertEqual(report["facts"], [])

    def test_private_facts_page_past_one_hundred(self):
        with prep.connect(self.library) as lib, lib:
            lib.executemany("INSERT INTO user_album_ratings VALUES(?,?,?,'2024-01-02 03:04:05')",
                            [("Invented Artist", f"Invented Album {n}", 1 + n % 100) for n in range(150)])
        self.prepare("paged-facts")
        self.cutover("confirm")
        albums, sizes, after = set(), [], []
        while len(sizes) < 4:
            page = json.loads(self.run_cli(prep.CTL, "--json", "legacy-bridge", "facts", *after,
                                           env=self.selected()).stdout)
            sizes.append(len(page["facts"]))
            albums.update(fact["value"]["album"] for fact in page["facts"])
            if not page["next"]:
                break
            after = [page["next"]]
        self.assertEqual(sizes, [100, 50])
        self.assertEqual(albums, {f"Invented Album {n}" for n in range(150)})

    def test_reviewed_checkpoint_successor(self):
        adopted = self.prepare("successor")["generation"]
        self.cutover("confirm")
        self.run_cli(prep.CTL, "genre-alias", "set", "before", "checkpoint", env=self.selected())
        folder = self.root.parent / "recovery"
        folder.mkdir(mode=0o700)
        checkpoint = json.loads(self.run_cli(prep.CTL, "checkpoint", "advance", folder,
                                             env=self.selected()).stdout)
        tip = checkpoint["segments"][-1]
        point = [folder, *(checkpoint[key] for key in ("installation", "core_origin", "history_origin")),
                 tip["generation"], tip["sha256"], self.root]
        preview = json.loads(self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected()).stdout)
        self.assertEqual(preview["legacy_adoption"], adopted)
        self.assertEqual(preview["prior_generation"], adopted)
        command = [prep.CTL, "checkpoint", "activate", *point, adopted, "restored", "--own-library"]
        self.assertIn("managed by legacy-bridge", self.run_cli(*command, expected=1, env=self.selected()).stderr)
        command += ["--bridge-successor", adopted]
        reply = json.loads(self.run_cli(*command, env=self.selected()).stdout)
        successor = reply["installed"]["installation"]
        self.assertNotEqual(adopted, successor)
        self.assertTrue(json.loads(self.run_cli(*command, env=self.selected()).stdout)["replayed"])
        self.run_cli(prep.CTL, "genre-alias", "set", "after", "restoring", env=self.selected())
        aliases = lambda generation: json.loads(self.run_cli(prep.CTL, "--json", "genre-alias", "list",
                                                              env=self.selected(generation)).stdout)
        self.assertEqual(aliases(adopted), [{"alias": "before", "canonical": "checkpoint"}])
        self.assertEqual({row["alias"] for row in aliases("selected")}, {"before", "after"})
        pointer = self.data / "generations/selected.cbor"
        selection = pointer.read_bytes()
        for verb in ("confirm", "rollback", "resume"):
            self.assertIn("differs", self.cutover(verb, 2)["issues"][0]["error"])
            self.assertEqual(pointer.read_bytes(), selection)
        command[command.index("restored")] = "stale-successor"
        self.assertIn("stale", self.run_cli(*command, expected=1, env=self.selected()).stderr)
        self.assertEqual(pointer.read_bytes(), selection)

        def encode_cbor_text(value):
            raw = value.encode("utf-8")
            if len(raw) < 24:
                return bytes([0x60 + len(raw)]) + raw
            if len(raw) < 256:
                return bytes([0x78, len(raw)]) + raw
            return bytes([0x79]) + len(raw).to_bytes(2, "big") + raw

        def encode_selected_cbor(generation_id, operation, prior_generation=None):
            entries = [
                (encode_cbor_text("version"), b"\x01"),
                (encode_cbor_text("generation"), encode_cbor_text(generation_id)),
                (encode_cbor_text("operation"), encode_cbor_text(operation)),
            ]
            if prior_generation is not None:
                entries.append((encode_cbor_text("prior_generation"), encode_cbor_text(prior_generation)))
            entries.sort(key=lambda item: item[0])
            return bytes([0xa0 + len(entries)]) + b"".join(k + v for k, v in entries)

        self.assertEqual(encode_selected_cbor(successor, "restored", adopted), selection)
        replay_command = [prep.CTL, "checkpoint", "activate", *point, adopted, "restored",
                          "--own-library", "--bridge-successor", adopted]
        unset_env = {key: value for key, value in self.env.items() if key != "MUZAITEN_STORE_GENERATION"}
        selectors = (
            ("unset", unset_env),
            ("legacy", self.selected("legacy")),
            ("selected", self.selected("selected")),
            ("successor", self.selected(successor)),
            ("anchor", self.selected(adopted)),
        )
        with LegacyCutover().fixture() as unrelated:
            other_gen = unrelated.prepare("unrelated-prior")["generation"]

        # Tampering selected.cbor's operation or prior_generation (including self-predecessor)
        # must refuse storage checks, native writes, and activation replay while preserving selected.cbor.
        for label, bad_pointer in (
            ("mismatched_operation", encode_selected_cbor(successor, "other-operation", adopted)),
            ("self_predecessor", encode_selected_cbor(successor, "restored", successor)),
            ("mismatched_predecessor", encode_selected_cbor(successor, "restored", other_gen)),
            ("missing_predecessor", encode_selected_cbor(successor, "restored")),
        ):
            with self.subTest(tampered_successor_pointer=label):
                pointer.write_bytes(bad_pointer)
                pointer.chmod(0o600)
                for sel_label, env in selectors:
                    with self.subTest(selector=sel_label):
                        self.run_cli(prep.APP, "--check-storage", env=env, expected=2)
                        self.run_cli(prep.CTL, "genre-alias", "set", "blocked", f"{label}-{sel_label}",
                                     env=env, expected=1)
                self.run_cli(*replay_command, expected=1, env=self.selected())
                self.assertEqual(pointer.read_bytes(), bad_pointer)

        # Restoring the genuine pointer restores storage checks and activation replay.
        pointer.write_bytes(selection)
        pointer.chmod(0o600)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.assertTrue(json.loads(self.run_cli(*replay_command, env=self.selected()).stdout)["replayed"])

        # Corrupting or removing the successor's activation-receipt.cbor must also refuse access.
        act_receipt = self.data / "generations" / successor / "activation-receipt.cbor"
        valid_act_receipt = act_receipt.read_bytes()
        try:
            act_receipt.write_bytes(b"corrupt-receipt")
            act_receipt.chmod(0o600)
            for sel_label, env in selectors:
                with self.subTest(corrupt_activation_receipt=sel_label):
                    self.run_cli(prep.APP, "--check-storage", env=env, expected=2)
                    self.run_cli(prep.CTL, "genre-alias", "set", "blocked", f"receipt-{sel_label}",
                                 env=env, expected=1)
            self.run_cli(*replay_command, expected=1, env=self.selected())
            self.assertEqual(act_receipt.read_bytes(), b"corrupt-receipt")
        finally:
            act_receipt.write_bytes(valid_act_receipt)
            act_receipt.chmod(0o600)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.assertEqual({row["alias"] for row in aliases("selected")}, {"before", "after"})

        # Substituting prior_operation on a legacy successor (single-step or multi-step) must
        # refuse storage checks, selected writes, preview, exact replay, and reuse of the adoption
        # operation while preserving staged files.
        def replace_cbor_text_field(raw, key, old, new):
            target = encode_cbor_text(key) + encode_cbor_text(old)
            self.assertEqual(raw.count(target), 1)
            return raw.replace(target, encode_cbor_text(key) + encode_cbor_text(new))

        def decode_cbor(raw, offset=0):
            head = raw[offset]
            major = head >> 5
            info = head & 0x1F
            offset += 1
            if info < 24:
                arg = info
            elif info == 24:
                arg = raw[offset]
                offset += 1
            elif info == 25:
                arg = int.from_bytes(raw[offset:offset + 2], "big")
                offset += 2
            elif info == 26:
                arg = int.from_bytes(raw[offset:offset + 4], "big")
                offset += 4
            elif info == 27:
                arg = int.from_bytes(raw[offset:offset + 8], "big")
                offset += 8
            else:
                raise ValueError(f"Unsupported CBOR info {info}")
            if major == 0:
                return arg, offset
            if major == 2:
                return raw[offset:offset + arg], offset + arg
            if major == 3:
                return raw[offset:offset + arg].decode("utf-8"), offset + arg
            if major == 4:
                items = []
                for _ in range(arg):
                    item, offset = decode_cbor(raw, offset)
                    items.append(item)
                return items, offset
            if major == 5:
                mapping = {}
                for _ in range(arg):
                    k, offset = decode_cbor(raw, offset)
                    v, offset = decode_cbor(raw, offset)
                    mapping[k] = v
                return mapping, offset
            if major == 7:
                if info == 20:
                    return False, offset
                if info == 21:
                    return True, offset
                if info == 22:
                    return None, offset
            raise ValueError(f"Unsupported CBOR major {major}/{info}")

        def encode_cbor_head(major, value):
            prefix = major << 5
            if value < 24:
                return bytes([prefix | value])
            if value < 256:
                return bytes([prefix | 24, value])
            if value < 65536:
                return bytes([prefix | 25]) + value.to_bytes(2, "big")
            if value < (1 << 32):
                return bytes([prefix | 26]) + value.to_bytes(4, "big")
            return bytes([prefix | 27]) + value.to_bytes(8, "big")

        def encode_cbor_value(value):
            if isinstance(value, bool):
                return b"\xf5" if value else b"\xf4"
            if value is None:
                return b"\xf6"
            if isinstance(value, int):
                return encode_cbor_head(0, value)
            if isinstance(value, (bytes, bytearray)):
                return encode_cbor_head(2, len(value)) + bytes(value)
            if isinstance(value, str):
                raw = value.encode("utf-8")
                return encode_cbor_head(3, len(raw)) + raw
            if isinstance(value, list):
                return encode_cbor_head(4, len(value)) + b"".join(encode_cbor_value(i) for i in value)
            if isinstance(value, dict):
                entries = [(encode_cbor_value(k), encode_cbor_value(v)) for k, v in value.items()]
                entries.sort(key=lambda item: item[0])
                return encode_cbor_head(5, len(entries)) + b"".join(k + v for k, v in entries)
            raise TypeError(type(value))

        # Reusing the legacy adoption operation ("successor") on the valid successor must refuse.
        reuse_adopt_cmd = [prep.CTL, "checkpoint", "activate", *point, successor, "successor",
                           "--own-library", "--bridge-successor", adopted]
        self.run_cli(*reuse_adopt_cmd, expected=1, env=self.selected())

        # Substituting prior_operation from "successor" to "other-op" must refuse all selectors,
        # preview, exact replay, adoption-op reuse, and fresh activation while preserving .selected.cbor.tmp.
        stage_tmp = self.data / "generations/.selected.cbor.tmp"
        stage_tmp.write_bytes(selection)
        stage_tmp.chmod(0o600)
        tampered_prior_op = replace_cbor_text_field(valid_act_receipt, "prior_operation", "successor", "other-op")
        try:
            act_receipt.write_bytes(tampered_prior_op)
            act_receipt.chmod(0o600)
            for sel_label, env in selectors:
                with self.subTest(tampered_prior_op=sel_label):
                    self.run_cli(prep.APP, "--check-storage", env=env, expected=2)
                    self.run_cli(prep.CTL, "genre-alias", "set", "blocked", f"prior-op-{sel_label}",
                                 env=env, expected=1)
            self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected(), expected=1)
            self.run_cli(*replay_command, expected=1, env=self.selected())
            self.run_cli(*reuse_adopt_cmd, expected=1, env=self.selected())
            self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor, "fresh-blocked",
                         "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
            self.assertEqual(act_receipt.read_bytes(), tampered_prior_op)
            self.assertTrue(stage_tmp.is_file())
        finally:
            act_receipt.write_bytes(valid_act_receipt)
            act_receipt.chmod(0o600)

        # Genuine version-1 legacy successor receipt (without prior_operation) stays readable,
        # writable, replayable, and still refuses reusing the adoption operation.
        parsed_v2, parsed_end = decode_cbor(valid_act_receipt)
        self.assertEqual(parsed_end, len(valid_act_receipt))
        self.assertEqual(parsed_v2["version"], 2)
        self.assertEqual(parsed_v2["prior_operation"], "successor")
        v1_legacy_map = {k: v for k, v in parsed_v2.items() if k != "prior_operation"}
        v1_legacy_map["version"] = 1
        try:
            act_receipt.write_bytes(encode_cbor_value(v1_legacy_map))
            act_receipt.chmod(0o600)
            self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
            self.assertTrue(json.loads(self.run_cli(*replay_command, env=self.selected()).stdout)["replayed"])
            self.run_cli(*reuse_adopt_cmd, expected=1, env=self.selected())
        finally:
            act_receipt.write_bytes(valid_act_receipt)
            act_receipt.chmod(0o600)

        # Non-canonical source installation or recovery-point generation in a legacy successor's
        # activation-receipt.cbor must refuse storage checks, writes, matching replay, and chaining.
        src_l_inst, src_l_core, src_l_hist = parsed_v2["source"]
        for bad_label, bad_map, bad_point in (
            ("legacy-bad-gen", dict(parsed_v2, generation="invalid"),
             [point[0], src_l_inst, src_l_core, src_l_hist, "invalid", point[5], point[6]]),
            ("legacy-bad-source-inst", dict(parsed_v2, source=["invalid", src_l_core, src_l_hist]),
             [point[0], "invalid", src_l_core, src_l_hist, point[4], point[5], point[6]]),
        ):
            try:
                act_receipt.write_bytes(encode_cbor_value(bad_map))
                act_receipt.chmod(0o600)
                self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
                self.run_cli(prep.CTL, "genre-alias", "set", "blocked", bad_label,
                             env=self.selected(), expected=1)
                self.run_cli(prep.CTL, "checkpoint", "activate", *bad_point, adopted, "restored",
                             "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
                self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor, f"chain-{bad_label}",
                             "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
            finally:
                act_receipt.write_bytes(valid_act_receipt)
                act_receipt.chmod(0o600)

        # Chain a second legacy successor (adopted -> successor -> successor2) and verify tampering
        # prior_operation on EITHER hop refuses storage checks, writes, preview, replay, and op reuse.
        second_cmd = [prep.CTL, "checkpoint", "activate", *point, successor, "restored-second",
                      "--own-library", "--bridge-successor", adopted]
        second_reply = json.loads(self.run_cli(*second_cmd, env=self.selected()).stdout)
        successor2 = second_reply["installed"]["installation"]
        self.assertNotIn(successor2, (adopted, successor))
        self.assertFalse(stage_tmp.exists())
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor2, "successor",
                     "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
        self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor2, "restored",
                     "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())

        act_receipt2 = self.data / "generations" / successor2 / "activation-receipt.cbor"
        valid_act_receipt2 = act_receipt2.read_bytes()
        for hop_label, target_path, orig_bytes, bad_bytes in (
            ("hop1-root-op", act_receipt, valid_act_receipt, tampered_prior_op),
            ("hop2-mid-op", act_receipt2, valid_act_receipt2,
             replace_cbor_text_field(valid_act_receipt2, "prior_operation", "restored", "other-mid")),
        ):
            try:
                target_path.write_bytes(bad_bytes)
                target_path.chmod(0o600)
                with self.subTest(multi_hop_tamper=hop_label):
                    self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
                    self.run_cli(prep.CTL, "genre-alias", "set", "blocked", f"multi-{hop_label}",
                                 env=self.selected(), expected=1)
                    self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected(), expected=1)
                    self.run_cli(*second_cmd, expected=1, env=self.selected())
                    self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor2, "successor",
                                 "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
            finally:
                target_path.write_bytes(orig_bytes)
                target_path.chmod(0o600)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.assertTrue(json.loads(self.run_cli(*second_cmd, env=self.selected()).stdout)["replayed"])

        def make_uuidv7_typeid(prefix, seq):
            alphabet = "0123456789abcdefghjkmnpqrstvwxyz"
            raw = bytearray(16)
            raw[0:6] = (1_700_000_000_000 + seq).to_bytes(6, "big")
            raw[6] = 0x70 | ((seq >> 8) & 0x0F)
            raw[7] = seq & 0xFF
            raw[8] = 0x80 | ((seq >> 16) & 0x3F)
            raw[9:16] = seq.to_bytes(7, "big")
            pending = 0
            bits = 2
            chars = []
            for byte in raw:
                pending = (pending << 8) | byte
                bits += 8
                while bits >= 5:
                    bits -= 5
                    chars.append(alphabet[(pending >> bits) & 31])
            return f"{prefix}_{''.join(chars)}"

        # Modifying installed[1] in a legacy v2 activation-receipt.cbor (on either the selected
        # head or an existing ancestor) must refuse storage checks, selected writes, preview,
        # exact replay, and fresh successor activation without switching selected.cbor.
        parsed_s2, _ = decode_cbor(valid_act_receipt2)
        foreign_origin = make_uuidv7_typeid("origin", 9101)
        for label, target_path, orig_bytes, parsed_map, new_origin in (
            ("head-eq-source", act_receipt2, valid_act_receipt2, parsed_s2, parsed_s2["source"][1]),
            ("head-foreign", act_receipt2, valid_act_receipt2, parsed_s2, foreign_origin),
            ("ancestor-foreign", act_receipt, valid_act_receipt, parsed_v2, foreign_origin),
        ):
            mutated = dict(parsed_map, installed=[parsed_map["installed"][0], new_origin, parsed_map["installed"][2]])
            saved_sel = pointer.read_bytes()
            try:
                target_path.write_bytes(encode_cbor_value(mutated))
                target_path.chmod(0o600)
                with self.subTest(legacy_installed_origin=label):
                    self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
                    self.run_cli(prep.CTL, "genre-alias", "set", "blocked", f"origin-{label}",
                                 env=self.selected(), expected=1)
                    self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected(), expected=1)
                    self.run_cli(*second_cmd, expected=1, env=self.selected())
                    self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor2, f"fresh-{label}",
                                 "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
                    self.assertEqual(pointer.read_bytes(), saved_sel)
            finally:
                target_path.write_bytes(orig_bytes)
                target_path.chmod(0o600)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.assertTrue(json.loads(self.run_cli(*second_cmd, env=self.selected()).stdout)["replayed"])

        # An incomplete ancestor store pair or an invalid ancestor store path (group-writable
        # core.sqlite) must NOT suppress ancestor identity verification on legacy successor chains.
        s1_dir = self.data / "generations" / successor
        s1_core = s1_dir / "core.sqlite"
        s1_history = s1_dir / "history.sqlite"
        s1_core_orig_mode = s1_core.stat().st_mode & 0o777
        tampered_s1_receipt = encode_cbor_value(
            dict(parsed_v2, installed=[parsed_v2["installed"][0], foreign_origin, parsed_v2["installed"][2]]))
        aside_s1_history = self.root.parent / "s1-history-aside.sqlite"
        aside_s1_core = self.root.parent / "s1-core-aside.sqlite"

        for receipt_label, receipt_bytes in (("contradictory", tampered_s1_receipt), ("valid", valid_act_receipt)):
            try:
                act_receipt.write_bytes(receipt_bytes)
                act_receipt.chmod(0o600)
                saved_sel = pointer.read_bytes()

                for missing_label, src_db, aside_db in (
                    ("missing-history", s1_history, aside_s1_history),
                    ("missing-core", s1_core, aside_s1_core),
                ):
                    src_db.rename(aside_db)
                    try:
                        with self.subTest(legacy_ancestor_partial=(receipt_label, missing_label)):
                            self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
                            self.run_cli(prep.CTL, "genre-alias", "set", "blocked",
                                         f"partial-{receipt_label}-{missing_label}", env=self.selected(), expected=1)
                            self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected(), expected=1)
                            self.run_cli(*second_cmd, expected=1, env=self.selected())
                            self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor2,
                                         f"fresh-partial-{receipt_label}-{missing_label}",
                                         "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
                            self.assertEqual(pointer.read_bytes(), saved_sel)
                    finally:
                        aside_db.rename(src_db)

                s1_core.chmod(0o660)
                try:
                    with self.subTest(legacy_ancestor_gw=receipt_label):
                        self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
                        self.run_cli(prep.CTL, "genre-alias", "set", "blocked", f"gw-{receipt_label}",
                                     env=self.selected(), expected=1)
                        self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected(), expected=1)
                        self.run_cli(*second_cmd, expected=1, env=self.selected())
                        self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor2,
                                     f"fresh-gw-{receipt_label}",
                                     "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
                        self.assertEqual(pointer.read_bytes(), saved_sel)
                finally:
                    s1_core.chmod(s1_core_orig_mode)
            finally:
                act_receipt.write_bytes(valid_act_receipt)
                act_receipt.chmod(0o600)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.assertTrue(json.loads(self.run_cli(*second_cmd, env=self.selected()).stdout)["replayed"])

        # Surviving accepted-write witnesses or other store sidecars on a legacy successor ancestor
        # must NOT allow treating the ancestor as receipt-only.
        self.assertTrue((s1_dir / "core.sqlite.accepted").is_file())
        s1_aside_dir = self.root.parent / "s1-store-aside"
        s1_aside_dir.mkdir(mode=0o700)
        moved_s1_files = []
        for entry in sorted(s1_dir.iterdir()):
            if entry.name in ("activation-receipt.cbor", ".legacy-successor.json"):
                continue
            dest = s1_aside_dir / entry.name
            entry.rename(dest)
            moved_s1_files.append((entry.name, dest))
        try:
            self.assertEqual(sorted(p.name for p in s1_dir.iterdir()),
                             [".legacy-successor.json", "activation-receipt.cbor"])
            # Positive control: a genuinely receipt-only legacy ancestor passes storage checks.
            self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

            for receipt_label, receipt_bytes in (("contradictory", tampered_s1_receipt), ("valid", valid_act_receipt)):
                act_receipt.write_bytes(receipt_bytes)
                act_receipt.chmod(0o600)
                saved_sel = pointer.read_bytes()
                sidecars = (
                    ("core-accepted", "core.sqlite.accepted", (s1_aside_dir / "core.sqlite.accepted").read_bytes()),
                    ("history-accepted", "history.sqlite.accepted",
                     b"origin_01m00000000000000000000001\n1\ntoken\n"),
                    ("core-accepted-stage", "core.sqlite.accepted.stage", b"staged-witness\n"),
                    ("core-master-journal", "core.sqlite-mj123456", b"master-journal"),
                )
                for sc_label, sc_name, sc_bytes in sidecars:
                    sc_path = s1_dir / sc_name
                    sc_path.write_bytes(sc_bytes)
                    sc_path.chmod(0o600)
                    try:
                        with self.subTest(legacy_ancestor_sidecar=(receipt_label, sc_label)):
                            self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
                            self.run_cli(prep.CTL, "genre-alias", "set", "blocked",
                                         f"sc-{receipt_label}-{sc_label}", env=self.selected(), expected=1)
                            self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected(), expected=1)
                            self.run_cli(*second_cmd, expected=1, env=self.selected())
                            self.run_cli(prep.CTL, "checkpoint", "activate", *point, successor2,
                                         f"fresh-sc-{receipt_label}-{sc_label}",
                                         "--own-library", "--bridge-successor", adopted, expected=1, env=self.selected())
                            self.assertEqual(pointer.read_bytes(), saved_sel)
                    finally:
                        sc_path.unlink()
        finally:
            for name, aside in moved_s1_files:
                aside.rename(s1_dir / name)
            act_receipt.write_bytes(valid_act_receipt)
            act_receipt.chmod(0o600)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.assertTrue(json.loads(self.run_cli(*second_cmd, env=self.selected()).stdout)["replayed"])

    def test_unexpected_anchor_activation_receipt_refuses_resume_and_confirm(self):
        receipt = self.prepare("anchor-receipt")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)
        self.assertEqual(self.cutover("rollback")["selected"], "legacy")

        generations = self.data / "generations"
        pointer = generations / "selected.cbor"
        rollback_file = generations / ".legacy-rollback.cbor"
        anchor_receipt = generations / generation / "activation-receipt.cbor"
        valid_rollback = rollback_file.read_bytes()

        # Placing an unexpected activation-receipt.cbor in the rolled-back anchor must make
        # resume and confirm refuse while preserving .legacy-rollback.cbor untouched.
        anchor_receipt.write_bytes(b"unexpected-receipt")
        anchor_receipt.chmod(0o600)
        resume_refusal = self.cutover("resume", 2)
        self.assertIn("unexpected activation receipt", resume_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        confirm_refusal = self.cutover("confirm", 2)
        self.assertIn("unexpected activation receipt", confirm_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.run_cli(prep.APP, "--check-storage", env=self.selected(generation), expected=2)

        # Removing the unexpected receipt restores resume and startup checks.
        anchor_receipt.unlink()
        self.assertEqual(self.cutover("resume")["selected"], generation)
        self.assertTrue(pointer.is_file())
        self.assertFalse(rollback_file.exists())
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

        # While the anchor is active, an unexpected activation-receipt.cbor must also cause
        # confirm replay and resume replay to refuse instead of reporting replayed=true.
        active_pointer = pointer.read_bytes()
        anchor_receipt.write_bytes(b"unexpected-active-receipt")
        anchor_receipt.chmod(0o600)
        self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
        active_confirm_refusal = self.cutover("confirm", 2)
        self.assertIn("unexpected activation receipt", active_confirm_refusal["issues"][0]["error"])
        active_resume_refusal = self.cutover("resume", 2)
        self.assertIn("unexpected activation receipt", active_resume_refusal["issues"][0]["error"])
        self.assertEqual(pointer.read_bytes(), active_pointer)

        anchor_receipt.unlink()
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.assertTrue(self.cutover("confirm")["replayed"])

    def test_legacy_successor_depth_limit_matches_reader(self):
        adopted = self.prepare("depth-adopt")["generation"]
        self.cutover("confirm")
        folder = self.root.parent / "depth-recovery"
        folder.mkdir(mode=0o700)
        checkpoint = json.loads(self.run_cli(prep.CTL, "checkpoint", "advance", folder,
                                             env=self.selected()).stdout)
        tip = checkpoint["segments"][-1]
        point = [folder, *(checkpoint[key] for key in ("installation", "core_origin", "history_origin")),
                 tip["generation"], tip["sha256"], self.root]
        first_reply = json.loads(self.run_cli(
            prep.CTL, "checkpoint", "activate", *point, adopted, "depth-1023",
            "--own-library", "--bridge-successor", adopted, env=self.selected()).stdout)
        g1023 = first_reply["installed"]["installation"]

        def decode_cbor(raw, offset=0):
            head = raw[offset]
            major = head >> 5
            info = head & 0x1F
            offset += 1
            if info < 24:
                arg = info
            elif info == 24:
                arg = raw[offset]
                offset += 1
            elif info == 25:
                arg = int.from_bytes(raw[offset:offset + 2], "big")
                offset += 2
            elif info == 26:
                arg = int.from_bytes(raw[offset:offset + 4], "big")
                offset += 4
            elif info == 27:
                arg = int.from_bytes(raw[offset:offset + 8], "big")
                offset += 8
            else:
                raise ValueError(f"Unsupported CBOR info {info}")
            if major == 0:
                return arg, offset
            if major == 2:
                return raw[offset:offset + arg], offset + arg
            if major == 3:
                return raw[offset:offset + arg].decode("utf-8"), offset + arg
            if major == 4:
                items = []
                for _ in range(arg):
                    item, offset = decode_cbor(raw, offset)
                    items.append(item)
                return items, offset
            if major == 5:
                mapping = {}
                for _ in range(arg):
                    k, offset = decode_cbor(raw, offset)
                    v, offset = decode_cbor(raw, offset)
                    mapping[k] = v
                return mapping, offset
            if major == 7:
                if info == 20:
                    return False, offset
                if info == 21:
                    return True, offset
                if info == 22:
                    return None, offset
            raise ValueError(f"Unsupported CBOR major {major}/{info}")

        def encode_cbor_head(major, value):
            prefix = major << 5
            if value < 24:
                return bytes([prefix | value])
            if value < 256:
                return bytes([prefix | 24, value])
            if value < 65536:
                return bytes([prefix | 25]) + value.to_bytes(2, "big")
            if value < (1 << 32):
                return bytes([prefix | 26]) + value.to_bytes(4, "big")
            return bytes([prefix | 27]) + value.to_bytes(8, "big")

        def encode_cbor_value(value):
            if isinstance(value, bool):
                return b"\xf5" if value else b"\xf4"
            if value is None:
                return b"\xf6"
            if isinstance(value, int):
                return encode_cbor_head(0, value)
            if isinstance(value, (bytes, bytearray)):
                return encode_cbor_head(2, len(value)) + bytes(value)
            if isinstance(value, str):
                raw = value.encode("utf-8")
                return encode_cbor_head(3, len(raw)) + raw
            if isinstance(value, list):
                return encode_cbor_head(4, len(value)) + b"".join(encode_cbor_value(i) for i in value)
            if isinstance(value, dict):
                entries = [(encode_cbor_value(k), encode_cbor_value(v)) for k, v in value.items()]
                entries.sort(key=lambda item: item[0])
                return encode_cbor_head(5, len(entries)) + b"".join(k + v for k, v in entries)
            raise TypeError(type(value))

        def make_uuidv7_typeid(prefix, seq):
            alphabet = "0123456789abcdefghjkmnpqrstvwxyz"
            raw = bytearray(16)
            raw[0:6] = (1_700_000_000_000 + seq).to_bytes(6, "big")
            raw[6] = 0x70 | ((seq >> 8) & 0x0F)
            raw[7] = seq & 0xFF
            raw[8] = 0x80 | ((seq >> 16) & 0x3F)
            raw[9:16] = seq.to_bytes(7, "big")
            pending = 0
            bits = 2
            chars = []
            for byte in raw:
                pending = (pending << 8) | byte
                bits += 8
                while bits >= 5:
                    bits -= 5
                    chars.append(alphabet[(pending >> bits) & 31])
            return f"{prefix}_{''.join(chars)}"

        generations = self.data / "generations"
        tip_receipt_path = generations / g1023 / "activation-receipt.cbor"
        template, _ = decode_cbor(tip_receipt_path.read_bytes())
        prev_gen = adopted
        prev_op = "depth-adopt"
        for hop in range(1, 1023):
            hop_gen = make_uuidv7_typeid("localgen", 40000 + hop)
            hop_op = f"depth-{hop}"
            hop_dir = generations / hop_gen
            hop_dir.mkdir(mode=0o700)
            hop_stat = os.lstat(hop_dir)
            hop_succ = hop_dir / ".legacy-successor.json"
            hop_succ.write_text(json.dumps({
                "schema": "muzaiten-legacy-successor/1",
                "anchor": adopted,
                "home": str(self.root),
                "generation": hop_gen,
                "generation_identity": f"{hop_stat.st_dev}:{hop_stat.st_ino}",
            }, separators=(",", ":")))
            hop_succ.chmod(0o600)
            hop_map = dict(
                template,
                operation=hop_op,
                prior_generation=prev_gen,
                prior_operation=prev_op,
                installed=[
                    hop_gen,
                    make_uuidv7_typeid("origin", 50000 + hop * 2),
                    make_uuidv7_typeid("origin", 50000 + hop * 2 + 1),
                ],
            )
            hop_receipt = hop_dir / "activation-receipt.cbor"
            hop_receipt.write_bytes(encode_cbor_value(hop_map))
            hop_receipt.chmod(0o600)
            prev_gen = hop_gen
            prev_op = hop_op

        tip_receipt_path.write_bytes(encode_cbor_value(
            dict(template, prior_generation=prev_gen, prior_operation=prev_op)))
        tip_receipt_path.chmod(0o600)
        pointer = generations / "selected.cbor"
        pointer.write_bytes(encode_cbor_value({
            "version": 1,
            "generation": g1023,
            "operation": "depth-1023",
            "prior_generation": prev_gen,
        }))
        pointer.chmod(0o600)

        # Depth 1023 passes --check-storage and preview; publishing hop 1024 succeeds and stays readable.
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        preview_1023 = json.loads(self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected()).stdout)
        self.assertEqual(preview_1023["prior_generation"], g1023)
        cmd_1024 = [prep.CTL, "checkpoint", "activate", *point, g1023, "depth-1024",
                    "--own-library", "--bridge-successor", adopted]
        reply_1024 = json.loads(self.run_cli(*cmd_1024, env=self.selected()).stdout)
        g1024 = reply_1024["installed"]["installation"]
        self.assertFalse(reply_1024["replayed"])
        self.assertNotEqual(g1024, g1023)
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        self.run_cli(prep.CTL, "genre-alias", "set", "legacy-depth-1024", "canonical-1024", env=self.selected())
        self.assertTrue(json.loads(self.run_cli(*cmd_1024, env=self.selected()).stdout)["replayed"])

        # Attempting hop 1025 is refused by both preview and activate before switching selected.cbor.
        pointer_1024 = pointer.read_bytes()
        prev_1025 = self.run_cli(prep.CTL, "checkpoint", "preview", *point, env=self.selected(), expected=3)
        self.assertIn("maximum depth", prev_1025.stderr)
        act_1025 = self.run_cli(prep.CTL, "checkpoint", "activate", *point, g1024, "depth-1025",
                                "--own-library", "--bridge-successor", adopted, env=self.selected(), expected=3)
        self.assertIn("maximum depth", act_1025.stderr)
        self.assertEqual(pointer.read_bytes(), pointer_1024)
        self.assertFalse((generations / ".muzaiten-restore.owner").exists())
        self.assertFalse((generations / ".selected.cbor.tmp").exists())
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    @contextmanager
    def fixture(self):
        self.setUp()
        try:
            yield self
        finally:
            self.doCleanups()

    def test_media_observation_stales_confirmation(self):
        media = self.data / "media"
        path = media / "actual.flac"
        prep.rated_flac(path, 85)
        stat = path.stat()
        with prep.connect(self.library) as lib, lib:
            lib.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
            lib.execute("UPDATE tracks SET path=?,file_size=?,file_mtime=?,codec='flac' WHERE id=7",
                        (str(path), stat.st_size, int(stat.st_mtime)))
        self.prepare("media", media)
        path.chmod(0o600)
        prep.rated_flac(path, 86)
        os.utime(path, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        self.assertIn("media file changed", self.cutover("confirm", 2)["issues"][0]["error"])

    def test_interrupted_adoption_recovery_and_selector_refusal(self):
        receipt = self.prepare("interrupted")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)

        # Model an interrupted confirm after .legacy-adoption.json, generation move,
        # and bridge-runtime creation, before .legacy-playback.sqlite and selected.cbor.
        pointer = self.data / "generations/selected.cbor"
        pointer.unlink()
        state = self.data / "generations" / generation / "bridge-runtime/state"
        witness = state / ".legacy-playback.sqlite"
        witness.unlink()
        for name in (".legacy-playback.sqlite.stage", ".legacy-playback.sqlite.stage-journal"):
            leftover = state / name
            leftover.write_bytes(b"interrupted-stage")
            leftover.chmod(0o600)

        cut = self.workspace / "legacy-bridge/cut"
        cut.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
        cut.mkdir(mode=0o700)
        cut_info = cut.stat()
        marker = cut / f".muzaiten-legacy-cut-v1-{cut_info.st_dev}-{cut_info.st_ino}"
        marker.write_bytes(b"")
        marker.chmod(0o600)
        for name in ("playback.Ab12Cd", "playback.Ab12Cd-journal"):
            old_stage = cut / name
            old_stage.write_bytes(b"interrupted-cut-stage")
            old_stage.chmod(0o600)

        before_originals = self.originals()
        before_pair = prep.fingerprint(self.data / "generations" / generation)

        unset_env = {key: value for key, value in self.env.items() if key != "MUZAITEN_STORE_GENERATION"}
        selectors = (
            ("unset", unset_env),
            ("selected", self.selected("selected")),
            ("explicit", self.selected(generation)),
            ("legacy", self.selected("legacy")),
        )
        for label, env in selectors:
            with self.subTest(selector=label):
                app_refusal = self.run_cli(prep.APP, "--check-storage", env=env, expected=2)
                self.assertIn("interrupted legacy adoption", app_refusal.stderr + app_refusal.stdout)
                ctl_refusal = self.run_cli(prep.CTL, "genre-alias", "set", "blocked", label, env=env, expected=1)
                self.assertIn("interrupted legacy adoption", ctl_refusal.stderr + ctl_refusal.stdout)
        facts_refusal = self.run_cli(prep.CTL, "--json", "legacy-bridge", "facts",
                                     env=self.selected(generation), expected=2)
        self.assertIn("interrupted legacy adoption", facts_refusal.stderr + facts_refusal.stdout)
        self.assertEqual(self.originals(), before_originals)
        self.assertEqual(prep.fingerprint(self.data / "generations" / generation), before_pair)

        recovered = self.cutover("confirm")
        self.assertEqual(recovered["selected"], generation)
        self.assertFalse(recovered["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertTrue(witness.is_file())
        self.assertEqual(witness.stat().st_mode & 0o777, 0o600)
        self.assertFalse(list(state.glob(".legacy-playback.sqlite.stage*")))
        self.assertFalse(cut.exists())
        with prep.connect(witness) as db:
            self.assertEqual(db.execute("PRAGMA application_id").fetchone(), (1297763408,))
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    def test_existing_witness_validation_and_directory_sync_retry(self):
        receipt = self.prepare("witness-validation")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)

        pointer = self.data / "generations/selected.cbor"
        state = self.data / "generations" / generation / "bridge-runtime/state"
        witness = state / ".legacy-playback.sqlite"
        valid_bytes = witness.read_bytes()

        # Interrupt selection so confirm re-enters retainPlaybackWitnesses with
        # an existing .legacy-playback.sqlite file on disk.
        pointer.unlink()

        witness.chmod(0o644)
        refused_mode = self.cutover("confirm", 2)
        self.assertIn("private", refused_mode["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(witness.stat().st_mode & 0o777, 0o644)
        self.assertEqual(witness.read_bytes(), valid_bytes)

        witness.write_bytes(b"")
        witness.chmod(0o600)
        refused_empty = self.cutover("confirm", 2)
        self.assertIn("Invalid playback witness database", refused_empty["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(witness.read_bytes(), b"")

        witness.unlink()
        with closing(sqlite3.connect(witness)) as db, db:
            db.execute("PRAGMA application_id = 1297763408")
            db.execute("CREATE TABLE unrelated(value INTEGER)")
        witness.chmod(0o600)
        wrong_schema_bytes = witness.read_bytes()
        refused_schema = self.cutover("confirm", 2)
        self.assertIn("Invalid playback witness database", refused_schema["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(witness.read_bytes(), wrong_schema_bytes)

        witness.write_bytes(b"not-a-sqlite-database")
        witness.chmod(0o600)
        refused_corrupt = self.cutover("confirm", 2)
        self.assertFalse(pointer.exists())
        self.assertEqual(witness.read_bytes(), b"not-a-sqlite-database")
        self.assertTrue(refused_corrupt["issues"][0]["error"])

        # A reviewed_witness or witness table without PRIMARY KEY(file, recording)
        # cannot satisfy ON CONFLICT(file, recording) upserts and must be refused.
        for label, ddl in (
            ("reviewed_without_pk",
             "CREATE TABLE reviewed_witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
             "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
             "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
             "reviewed_at INTEGER NOT NULL,review_digest TEXT NOT NULL)"),
            ("reviewed_swapped_columns",
             "CREATE TABLE reviewed_witness(recording TEXT NOT NULL,file TEXT NOT NULL,path TEXT NOT NULL,"
             "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
             "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
             "reviewed_at INTEGER NOT NULL,review_digest TEXT NOT NULL,PRIMARY KEY(file,recording)) WITHOUT ROWID"),
            ("witness_without_pk",
             "CREATE TABLE witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
             "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
             "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL)"),
            ("witness_collate_rtrim",
             "CREATE TABLE witness(file TEXT NOT NULL COLLATE RTRIM,recording TEXT NOT NULL,path TEXT NOT NULL,"
             "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
             "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
             "PRIMARY KEY(file COLLATE BINARY,recording COLLATE BINARY)) WITHOUT ROWID"),
            ("reviewed_collate_rtrim",
             "CREATE TABLE reviewed_witness(file TEXT NOT NULL COLLATE RTRIM,recording TEXT NOT NULL,path TEXT NOT NULL,"
             "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
             "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
             "reviewed_at INTEGER NOT NULL,review_digest TEXT NOT NULL,"
             "PRIMARY KEY(file COLLATE BINARY,recording COLLATE BINARY)) WITHOUT ROWID"),
            ("witness_rowid_variant",
             "CREATE TABLE witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
             "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
             "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
             "PRIMARY KEY(file,recording))"),
            ("reviewed_rowid_variant",
             "CREATE TABLE reviewed_witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
             "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
             "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
             "reviewed_at INTEGER NOT NULL,review_digest TEXT NOT NULL,PRIMARY KEY(file,recording))"),
        ):
            with self.subTest(witness_schema=label):
                witness.unlink()
                with closing(sqlite3.connect(witness)) as db, db:
                    db.execute("PRAGMA application_id = 1297763408")
                    db.execute(ddl)
                    self.assertEqual(db.execute("PRAGMA quick_check").fetchone(), ("ok",))
                witness.chmod(0o600)
                bad_bytes = witness.read_bytes()
                refused_pk = self.cutover("confirm", 2)
                self.assertIn("Invalid playback witness database", refused_pk["issues"][0]["error"])
                self.assertFalse(pointer.exists())
                self.assertEqual(witness.read_bytes(), bad_bytes)

        # Positive control: a reviewed_witness table matching the writer schema passes confirm.
        witness.unlink()
        with closing(sqlite3.connect(witness)) as db, db:
            db.execute("PRAGMA application_id = 1297763408")
            db.execute(
                "CREATE TABLE reviewed_witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
                "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
                "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
                "reviewed_at INTEGER NOT NULL,review_digest TEXT NOT NULL,PRIMARY KEY(file,recording)) WITHOUT ROWID"
            )
        witness.chmod(0o600)
        reviewed_only_bytes = witness.read_bytes()
        accepted_reviewed = self.cutover("confirm")
        self.assertEqual(accepted_reviewed["selected"], generation)
        self.assertFalse(accepted_reviewed["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertEqual(witness.read_bytes(), reviewed_only_bytes)

        pointer.unlink()
        witness.unlink()
        recovered = self.cutover("confirm")
        self.assertEqual(recovered["selected"], generation)
        self.assertFalse(recovered["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertTrue(witness.is_file())
        self.assertEqual(witness.stat().st_mode & 0o777, 0o600)

        if shutil.which("strace"):
            args = [*self.command, "confirm", self.workspace, self.operation, self.source_digest,
                    self.receipt["preparation_digest"], "--prior", "legacy"]
            baseline_trace = self.root.parent / "witness-repair-fsync.trace"
            witness.unlink()
            baseline = self.run_cli("strace", "-f", "-qq", "-yy", "-P", state, "-e", "trace=fsync",
                                    "-o", baseline_trace, *args)
            self.assertTrue(json.loads(baseline.stdout)["replayed"])
            self.assertTrue(witness.is_file())
            dir_fsyncs = [line for line in baseline_trace.read_text().splitlines()
                          if f"<{state}>" in line and "fsync(" in line]
            self.assertGreaterEqual(len(dir_fsyncs), 1, dir_fsyncs)

            # Inject EIO on the post-rename directory sync after rename publishes
            # .legacy-playback.sqlite on an already-selected adoption.
            witness.unlink()
            eio_trace = self.root.parent / "witness-post-rename-eio.trace"
            failed = self.run_cli("strace", "-f", "-qq", "-yy", "-P", state, "-e", "trace=fsync",
                                  "-e", f"inject=fsync:error=EIO:when={len(dir_fsyncs)}",
                                  "-o", eio_trace, *args, expected=2)
            self.assertIn("Cannot sync legacy playback witnesses", json.loads(failed.stdout)["issues"][0]["error"])
            self.assertTrue(witness.is_file())

            # While bridge-runtime/state sync still fails, retrying confirm with
            # the valid witness already on disk must fail rather than report durability.
            retry_eio_trace = self.root.parent / "witness-retry-eio.trace"
            retry_failed = self.run_cli("strace", "-f", "-qq", "-yy", "-P", state, "-e", "trace=fsync",
                                        "-e", "inject=fsync:error=EIO", "-o", retry_eio_trace, *args, expected=2)
            self.assertIn("Cannot sync legacy playback witnesses", json.loads(retry_failed.stdout)["issues"][0]["error"])

            # Once directory sync succeeds, confirm replay succeeds and syncs state.
            retry_ok_trace = self.root.parent / "witness-retry-ok.trace"
            replayed = self.run_cli("strace", "-f", "-qq", "-yy", "-P", state, "-e", "trace=fsync",
                                    "-o", retry_ok_trace, *args)
            self.assertTrue(json.loads(replayed.stdout)["replayed"])
            retry_fsyncs = [line for line in retry_ok_trace.read_text().splitlines()
                            if f"<{state}>" in line and "fsync(" in line and "= 0" in line]
            self.assertGreaterEqual(len(retry_fsyncs), 1, retry_ok_trace.read_text())

    def test_selector_directory_sync_retry_on_confirm_rollback_and_resume(self):
        if not shutil.which("strace"):
            self.skipTest("strace is required for directory fsync fault injection")

        receipt = self.prepare("selector-fsync")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)

        generations = self.data / "generations"
        pointer = generations / "selected.cbor"
        rollback_file = generations / ".legacy-rollback.cbor"

        def cutover_args(verb):
            return [*self.command, verb, self.workspace, self.operation, self.source_digest,
                    self.receipt["preparation_digest"], "--prior", "legacy"]

        def successful_dir_fsyncs(trace_path):
            return [line for line in trace_path.read_text().splitlines()
                    if f"<{generations}>" in line and "fsync(" in line and "= 0" in line]

        # Measure generations directory fsyncs during interrupted confirm publication.
        pointer.unlink()
        confirm_base = self.root.parent / "selector-confirm-base.trace"
        self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                     "-o", confirm_base, *cutover_args("confirm"))
        confirm_sync_count = len(successful_dir_fsyncs(confirm_base))
        self.assertGreaterEqual(confirm_sync_count, 1, confirm_base.read_text())

        # Fail the post-publication generations directory fsync on interrupted confirm.
        pointer.unlink()
        confirm_eio = self.root.parent / "selector-confirm-eio.trace"
        failed_confirm = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                      "-e", f"inject=fsync:error=EIO:when={confirm_sync_count}",
                                      "-o", confirm_eio, *cutover_args("confirm"), expected=2)
        self.assertIn("Cannot sync", json.loads(failed_confirm.stdout)["issues"][0]["error"])
        self.assertTrue(pointer.is_file())

        # Retrying confirm while generations directory fsync still fails must refuse.
        confirm_retry_eio = self.root.parent / "selector-confirm-retry-eio.trace"
        retry_failed_confirm = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                            "-e", "inject=fsync:error=EIO",
                                            "-o", confirm_retry_eio, *cutover_args("confirm"), expected=2)
        self.assertIn("Cannot sync", json.loads(retry_failed_confirm.stdout)["issues"][0]["error"])

        # Once generations directory fsync succeeds, confirm replay succeeds and syncs it.
        confirm_retry_ok = self.root.parent / "selector-confirm-retry-ok.trace"
        replayed_confirm = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                        "-o", confirm_retry_ok, *cutover_args("confirm"))
        self.assertTrue(json.loads(replayed_confirm.stdout)["replayed"])
        self.assertGreaterEqual(len(successful_dir_fsyncs(confirm_retry_ok)), 1, confirm_retry_ok.read_text())

        # Fail generations directory fsync right after rollback renames selected.cbor.
        rollback_eio = self.root.parent / "selector-rollback-eio.trace"
        failed_rollback = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                       "-e", "inject=fsync:error=EIO:when=1",
                                       "-o", rollback_eio, *cutover_args("rollback"), expected=2)
        self.assertIn("Cannot sync", json.loads(failed_rollback.stdout)["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertTrue(rollback_file.is_file())

        # Retrying rollback while generations directory fsync still fails must refuse.
        rollback_retry_eio = self.root.parent / "selector-rollback-retry-eio.trace"
        retry_failed_rollback = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                             "-e", "inject=fsync:error=EIO",
                                             "-o", rollback_retry_eio, *cutover_args("rollback"), expected=2)
        self.assertIn("Cannot sync", json.loads(retry_failed_rollback.stdout)["issues"][0]["error"])

        # Once generations directory fsync succeeds, rollback replay succeeds and syncs it.
        rollback_retry_ok = self.root.parent / "selector-rollback-retry-ok.trace"
        replayed_rollback = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                         "-o", rollback_retry_ok, *cutover_args("rollback"))
        rollback_body = json.loads(replayed_rollback.stdout)
        self.assertTrue(rollback_body["replayed"])
        self.assertEqual(rollback_body["selected"], "legacy")
        self.assertGreaterEqual(len(successful_dir_fsyncs(rollback_retry_ok)), 1, rollback_retry_ok.read_text())

        # Fail generations directory fsync right after resume renames .legacy-rollback.cbor.
        resume_eio = self.root.parent / "selector-resume-eio.trace"
        failed_resume = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                     "-e", "inject=fsync:error=EIO:when=1",
                                     "-o", resume_eio, *cutover_args("resume"), expected=2)
        self.assertIn("Cannot sync", json.loads(failed_resume.stdout)["issues"][0]["error"])
        self.assertTrue(pointer.is_file())
        self.assertFalse(rollback_file.exists())

        # Retrying resume while generations directory fsync still fails must refuse.
        resume_retry_eio = self.root.parent / "selector-resume-retry-eio.trace"
        retry_failed_resume = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                           "-e", "inject=fsync:error=EIO",
                                           "-o", resume_retry_eio, *cutover_args("resume"), expected=2)
        self.assertIn("Cannot sync", json.loads(retry_failed_resume.stdout)["issues"][0]["error"])

        # Once generations directory fsync succeeds, resume replay succeeds and syncs it.
        resume_retry_ok = self.root.parent / "selector-resume-retry-ok.trace"
        replayed_resume = self.run_cli("strace", "-f", "-qq", "-yy", "-P", generations, "-e", "trace=fsync",
                                       "-o", resume_retry_ok, *cutover_args("resume"))
        resume_body = json.loads(replayed_resume.stdout)
        self.assertTrue(resume_body["replayed"])
        self.assertEqual(resume_body["selected"], generation)
        self.assertGreaterEqual(len(successful_dir_fsyncs(resume_retry_ok)), 1, resume_retry_ok.read_text())

    def test_malformed_rollback_and_selector_refuse_both_libraries(self):
        receipt = self.prepare("rollback-validation")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)

        generations = self.data / "generations"
        pointer = generations / "selected.cbor"
        rollback_file = generations / ".legacy-rollback.cbor"
        valid_selected = pointer.read_bytes()

        with LegacyCutover().fixture() as foreign:
            foreign.prepare("foreign-op")
            foreign.cutover("confirm")
            foreign_cbor = (foreign.data / "generations/selected.cbor").read_bytes()

        self.assertEqual(self.cutover("rollback")["selected"], "legacy")
        self.assertFalse(pointer.exists())
        self.assertTrue(rollback_file.is_file())
        valid_rollback = rollback_file.read_bytes()
        self.assertEqual(valid_rollback, valid_selected)

        unset_env = {key: value for key, value in self.env.items() if key != "MUZAITEN_STORE_GENERATION"}
        selectors = (
            ("unset", unset_env),
            ("legacy", self.selected("legacy")),
            ("selected", self.selected("selected")),
            ("explicit", self.selected(generation)),
        )

        # Positive control: a genuinely published rollback receipt allows both legacy
        # and explicit generation checks.
        for label, env in (("unset", unset_env), ("legacy", self.selected("legacy")),
                           ("explicit", self.selected(generation))):
            with self.subTest(positive_rollback=label):
                self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=env).stdout)["ok"])

        def assert_all_selectors_refused(path_to_preserve, expected_bytes):
            for label, env in selectors:
                with self.subTest(refused_selector=label):
                    self.run_cli(prep.APP, "--check-storage", env=env, expected=2)
                    self.run_cli(prep.CTL, "genre-alias", "set", "blocked", label, env=env, expected=1)
            self.assertEqual(path_to_preserve.read_bytes(), expected_bytes)

        # Malformed or foreign rollback receipts must refuse both libraries and stay untouched.
        for label, bad_bytes in (("zero_byte", b""), ("garbage", b"rollback-marker"), ("foreign_cbor", foreign_cbor)):
            with self.subTest(bad_rollback=label):
                rollback_file.write_bytes(bad_bytes)
                rollback_file.chmod(0o600)
                self.cutover("resume", 2)
                assert_all_selectors_refused(rollback_file, bad_bytes)
        rollback_file.unlink()

        # Malformed or foreign selected.cbor must also refuse both libraries and stay untouched.
        for label, bad_bytes in (("zero_byte", b""), ("garbage", b"corrupt-selector"), ("foreign_cbor", foreign_cbor)):
            with self.subTest(bad_selected=label):
                pointer.write_bytes(bad_bytes)
                pointer.chmod(0o600)
                assert_all_selectors_refused(pointer, bad_bytes)

        # Simultaneous valid selected.cbor and .legacy-rollback.cbor must also refuse both libraries.
        pointer.write_bytes(valid_selected)
        pointer.chmod(0o600)
        rollback_file.write_bytes(valid_rollback)
        rollback_file.chmod(0o600)
        assert_all_selectors_refused(rollback_file, valid_rollback)
        self.assertEqual(pointer.read_bytes(), valid_selected)

        # Restoring only the genuinely published rollback receipt restores normal access.
        pointer.unlink()
        for label, env in (("unset", unset_env), ("legacy", self.selected("legacy")),
                           ("explicit", self.selected(generation))):
            with self.subTest(restored_rollback=label):
                self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=env).stdout)["ok"])

        # Tampering input.source_identity in .legacy-adoption.json on an isolated profile must
        # refuse resume, storage checks, and native writes across all selectors while preserving files.
        adoption_file = generations / ".legacy-adoption.json"
        valid_adoption = adoption_file.read_bytes()
        parsed_adoption = json.loads(valid_adoption)
        original_source = parsed_adoption["input"]["source_identity"]
        parsed_adoption["input"]["source_identity"] = ("1" if original_source.startswith("0") else "0") * 64
        tampered_adoption = json.dumps(parsed_adoption, separators=(",", ":")).encode("utf-8")

        adoption_file.write_bytes(tampered_adoption)
        adoption_file.chmod(0o600)
        self.cutover("resume", 2)
        assert_all_selectors_refused(adoption_file, tampered_adoption)
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)

        # Also verify tampered source_identity refuses when selected.cbor is active.
        adoption_file.write_bytes(valid_adoption)
        adoption_file.chmod(0o600)
        self.assertEqual(self.cutover("resume")["selected"], generation)
        active_pointer = pointer.read_bytes()
        adoption_file.write_bytes(tampered_adoption)
        adoption_file.chmod(0o600)
        assert_all_selectors_refused(adoption_file, tampered_adoption)
        self.assertEqual(pointer.read_bytes(), active_pointer)

        # Restoring the genuine adoption receipt restores normal access.
        adoption_file.write_bytes(valid_adoption)
        adoption_file.chmod(0o600)
        for label, env in (("unset", unset_env), ("legacy", self.selected("legacy")),
                           ("selected", self.selected("selected")), ("explicit", self.selected(generation))):
            with self.subTest(restored_source_identity=label):
                self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=env).stdout)["ok"])

    def test_resume_validates_playback_witness_before_selection_and_replay(self):
        receipt = self.prepare("resume-witness")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)
        self.assertEqual(self.cutover("rollback")["selected"], "legacy")

        generations = self.data / "generations"
        pointer = generations / "selected.cbor"
        rollback_file = generations / ".legacy-rollback.cbor"
        witness = generations / generation / "bridge-runtime/state/.legacy-playback.sqlite"
        valid_rollback = rollback_file.read_bytes()
        valid_witness = witness.read_bytes()
        self.assertFalse(pointer.exists())
        self.assertEqual(witness.stat().st_mode & 0o777, 0o600)

        # Making .legacy-playback.sqlite non-private (0o644) must refuse rolled-back resume
        # while preserving both .legacy-rollback.cbor and .legacy-playback.sqlite untouched.
        witness.chmod(0o644)
        refused_resume = self.cutover("resume", 2)
        self.assertIn("Playback witness database must be private", refused_resume["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(witness.stat().st_mode & 0o777, 0o644)
        self.assertEqual(witness.read_bytes(), valid_witness)

        # A corrupt playback witness must also refuse rolled-back resume cleanly.
        witness.write_bytes(b"corrupt-playback-witness")
        witness.chmod(0o600)
        refused_corrupt = self.cutover("resume", 2)
        self.assertTrue(refused_corrupt["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(witness.read_bytes(), b"corrupt-playback-witness")

        # Restoring a valid 0o600 playback witness allows resume to publish selected.cbor.
        witness.write_bytes(valid_witness)
        witness.chmod(0o600)
        resumed = self.cutover("resume")
        self.assertEqual(resumed["selected"], generation)
        self.assertFalse(resumed["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertFalse(rollback_file.exists())
        active_pointer = pointer.read_bytes()

        # While the adoption is active, making .legacy-playback.sqlite 0o644 must refuse
        # BOTH active resume replay and active confirm replay without altering state.
        witness.chmod(0o644)
        active_resume_refusal = self.cutover("resume", 2)
        self.assertIn("Playback witness database must be private", active_resume_refusal["issues"][0]["error"])
        active_confirm_refusal = self.cutover("confirm", 2)
        self.assertIn("Playback witness database must be private", active_confirm_refusal["issues"][0]["error"])
        self.assertEqual(pointer.read_bytes(), active_pointer)
        self.assertEqual(witness.stat().st_mode & 0o777, 0o644)
        self.assertEqual(witness.read_bytes(), valid_witness)

        # Restoring 0o600 restores clean active resume replay, active confirm replay, and storage checks.
        witness.chmod(0o600)
        self.assertTrue(self.cutover("resume")["replayed"])
        self.assertTrue(self.cutover("confirm")["replayed"])
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    def test_resume_and_confirm_validate_bridge_runtime_profile(self):
        receipt = self.prepare("runtime-profile")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)
        self.assertEqual(self.cutover("rollback")["selected"], "legacy")

        generations = self.data / "generations"
        pointer = generations / "selected.cbor"
        rollback_file = generations / ".legacy-rollback.cbor"
        runtime = generations / generation / "bridge-runtime"
        cache_dir = runtime / "cache"
        config_file = runtime / "config/muzaiten.conf"
        witness = runtime / "state/.legacy-playback.sqlite"
        valid_rollback = rollback_file.read_bytes()
        valid_witness = witness.read_bytes()
        saved_cache = self.root.parent / "saved-bridge-cache"
        outside_dir = self.root.parent / "outside-bridge-dir"
        outside_dir.mkdir(mode=0o700)
        outside_conf = outside_dir / "muzaiten.conf"
        outside_conf.write_text("[general]\n", encoding="utf-8")

        # Replacing bridge-runtime/cache with a regular file must refuse rolled-back resume
        # while keeping .legacy-rollback.cbor and .legacy-playback.sqlite untouched.
        cache_dir.rename(saved_cache)
        try:
            cache_dir.write_bytes(b"not-a-directory")
            refused_file = self.cutover("resume", 2)
            self.assertIn("not a directory", refused_file["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertEqual(rollback_file.read_bytes(), valid_rollback)
            self.assertEqual(witness.read_bytes(), valid_witness)
            self.assertEqual(cache_dir.read_bytes(), b"not-a-directory")

            # Escaping symlink for bridge-runtime/cache must also refuse rolled-back resume.
            cache_dir.unlink()
            cache_dir.symlink_to(outside_dir, target_is_directory=True)
            refused_escape = self.cutover("resume", 2)
            self.assertIn("escapes", refused_escape["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertEqual(rollback_file.read_bytes(), valid_rollback)
            self.assertEqual(witness.read_bytes(), valid_witness)

            # Internal alias symlink for bridge-runtime/cache must also refuse rolled-back resume.
            cache_dir.unlink()
            cache_dir.symlink_to(runtime / "data", target_is_directory=True)
            refused_alias = self.cutover("resume", 2)
            self.assertIn("aliased directory", refused_alias["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertEqual(rollback_file.read_bytes(), valid_rollback)
            self.assertEqual(witness.read_bytes(), valid_witness)
            cache_dir.unlink()
        finally:
            if not cache_dir.exists() and not cache_dir.is_symlink():
                saved_cache.rename(cache_dir)

        # Escaping symlink inside bridge-runtime/config must refuse rolled-back resume.
        config_file.symlink_to(outside_conf)
        try:
            refused_conf = self.cutover("resume", 2)
            self.assertIn("escapes", refused_conf["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertEqual(rollback_file.read_bytes(), valid_rollback)
            self.assertEqual(witness.read_bytes(), valid_witness)
        finally:
            config_file.unlink()

        # Restoring valid bridge-runtime directories lets resume publish selected.cbor cleanly.
        resumed = self.cutover("resume")
        self.assertEqual(resumed["selected"], generation)
        self.assertFalse(resumed["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertFalse(rollback_file.exists())
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])
        active_pointer = pointer.read_bytes()

        # While active, replacing bridge-runtime/cache with a regular file must refuse
        # active resume replay, active confirm replay, and storage checks without modifying state.
        cache_dir.rename(saved_cache)
        try:
            cache_dir.write_bytes(b"not-a-directory")
            active_resume = self.cutover("resume", 2)
            self.assertIn("not a directory", active_resume["issues"][0]["error"])
            active_confirm = self.cutover("confirm", 2)
            self.assertIn("not a directory", active_confirm["issues"][0]["error"])
            self.run_cli(prep.APP, "--check-storage", env=self.selected(), expected=2)
            self.assertEqual(pointer.read_bytes(), active_pointer)
            self.assertEqual(witness.read_bytes(), valid_witness)

            # Interrupted confirm retry must also refuse when bridge-runtime/cache is not a directory.
            pointer.unlink()
            interrupted_confirm = self.cutover("confirm", 2)
            self.assertIn("not a directory", interrupted_confirm["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertEqual(witness.read_bytes(), valid_witness)
            cache_dir.unlink()
        finally:
            if not cache_dir.exists() and not cache_dir.is_symlink():
                saved_cache.rename(cache_dir)

        # Restoring bridge-runtime/cache restores interrupted confirm recovery, replays, and storage checks.
        recovered = self.cutover("confirm")
        self.assertEqual(recovered["selected"], generation)
        self.assertFalse(recovered["replayed"])
        self.assertTrue(self.cutover("resume")["replayed"])
        self.assertTrue(self.cutover("confirm")["replayed"])
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    def test_resume_and_confirm_validate_delivery_ledger(self):
        receipt = self.prepare("delivery-ledger")
        generation = receipt["generation"]
        confirmed = self.cutover("confirm")
        self.assertEqual(confirmed["selected"], generation)
        self.assertEqual(confirmed["delivery"], "local-ledger")
        self.assertEqual(self.cutover("rollback")["selected"], "legacy")

        generations = self.data / "generations"
        pointer = generations / "selected.cbor"
        rollback_file = generations / ".legacy-rollback.cbor"
        state = generations / generation / "bridge-runtime/state"
        witness = state / ".legacy-playback.sqlite"
        ledger = state / "scrobble-delivery.sqlite"
        aside_ledger = self.root.parent / "saved-delivery-ledger.sqlite"
        self.assertTrue(ledger.is_file())
        self.assertEqual(ledger.stat().st_mode & 0o777, 0o600)
        valid_rollback = rollback_file.read_bytes()
        valid_witness = witness.read_bytes()
        valid_ledger = ledger.read_bytes()
        with prep.connect(ledger) as db:
            (orig_source,) = db.execute(
                "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key='source'"
            ).fetchone()
        foreign_source = ("1" if orig_source.startswith("0") else "0") * 64

        def write_tampered_ledger(source_value):
            ledger.write_bytes(valid_ledger)
            ledger.chmod(0o600)
            with closing(sqlite3.connect(ledger)) as db, db:
                if source_value is None:
                    db.execute(
                        "DELETE FROM scrobble_meta WHERE generation_id='legacy-installation' AND key='source'"
                    )
                else:
                    db.execute(
                        "UPDATE scrobble_meta SET value=? WHERE generation_id='legacy-installation' AND key='source'",
                        (source_value,),
                    )
            ledger.chmod(0o600)
            return ledger.read_bytes()

        # 1. Moving scrobble-delivery.sqlite aside must refuse rolled-back resume without
        # consuming .legacy-rollback.cbor, publishing selected.cbor, or recreating the ledger.
        ledger.rename(aside_ledger)
        try:
            missing_refusal = self.cutover("resume", 2)
            self.assertIn("delivery ledger is missing", missing_refusal["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertFalse(ledger.exists())
            self.assertEqual(rollback_file.read_bytes(), valid_rollback)
            self.assertEqual(witness.read_bytes(), valid_witness)
        finally:
            if not ledger.exists() and aside_ledger.exists():
                aside_ledger.rename(ledger)

        # 2. Replacing scrobble_meta source with a foreign identity must refuse rolled-back
        # resume cleanly without mutating the ledger, sidecars, rollback receipt, or witness.
        foreign_bytes = write_tampered_ledger(foreign_source)
        foreign_refusal = self.cutover("resume", 2)
        self.assertIn("does not own this delivery ledger", foreign_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(witness.read_bytes(), valid_witness)
        self.assertEqual(ledger.read_bytes(), foreign_bytes)
        self.assertFalse((state / "scrobble-delivery.sqlite-wal").exists())
        self.assertFalse((state / "scrobble-delivery.sqlite-shm").exists())

        # 3. An uncheckpointed WAL carrying a foreign source while the main file keeps the
        # original source must also refuse rolled-back resume without touching bridge-runtime/state.
        ledger.write_bytes(valid_ledger)
        ledger.chmod(0o600)
        self.run_cli(sys.executable, "-c", """
import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("PRAGMA journal_mode=WAL")
db.execute("PRAGMA wal_autocheckpoint=0")
db.execute("UPDATE scrobble_meta SET value=? WHERE generation_id='legacy-installation' AND key='source'", (sys.argv[2],))
db.commit()
os._exit(0)
""", ledger, foreign_source)
        wal_path = state / "scrobble-delivery.sqlite-wal"
        shm_path = state / "scrobble-delivery.sqlite-shm"
        self.assertTrue(wal_path.is_file() and wal_path.stat().st_size > 0)
        wal_bytes_before = wal_path.read_bytes()
        wal_refusal = self.cutover("resume", 2)
        self.assertIn("does not own this delivery ledger", wal_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(witness.read_bytes(), valid_witness)
        self.assertEqual(wal_path.read_bytes(), wal_bytes_before)
        for companion in (wal_path, shm_path):
            if companion.exists():
                companion.unlink()

        # 4. Missing source metadata and non-private permissions must also refuse rolled-back resume.
        no_source_bytes = write_tampered_ledger(None)
        no_source_refusal = self.cutover("resume", 2)
        self.assertIn("no verified legacy source", no_source_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(ledger.read_bytes(), no_source_bytes)

        ledger.write_bytes(valid_ledger)
        ledger.chmod(0o644)
        mode_refusal = self.cutover("resume", 2)
        self.assertIn("permissions are not private", mode_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(ledger.stat().st_mode & 0o777, 0o644)

        # 4b. Mode 0400 (read-only) and mode 0700 on a DELETE-mode ledger, non-0600 sidecar
        # modes, and a read-only (0500) bridge-runtime/state directory must refuse rolled-back
        # resume cleanly before publishing selected.cbor.
        ledger.write_bytes(valid_ledger)
        ledger.chmod(0o600)
        with closing(sqlite3.connect(ledger)) as db:
            db.execute("PRAGMA journal_mode=DELETE").fetchall()
        delete_mode_ledger = ledger.read_bytes()
        for bad_mode in (0o400, 0o700):
            ledger.chmod(bad_mode)
            try:
                ro_refusal = self.cutover("resume", 2)
                self.assertIn("0600", ro_refusal["issues"][0]["error"])
                self.assertFalse(pointer.exists())
                self.assertEqual(rollback_file.read_bytes(), valid_rollback)
                self.assertEqual(ledger.stat().st_mode & 0o777, bad_mode)
            finally:
                ledger.chmod(0o600)

        for sidecar_name in ("scrobble-delivery.sqlite-wal", "scrobble-delivery.sqlite-shm",
                             "scrobble-delivery.sqlite-journal"):
            sidecar = state / sidecar_name
            sidecar.write_bytes(b"")
            sidecar.chmod(0o400)
            try:
                sc_refusal = self.cutover("resume", 2)
                self.assertIn("0600", sc_refusal["issues"][0]["error"])
                self.assertFalse(pointer.exists())
                self.assertEqual(rollback_file.read_bytes(), valid_rollback)
            finally:
                sidecar.unlink()

        state.chmod(0o500)
        try:
            dir_refusal = self.cutover("resume", 2)
            self.assertIn("0700", dir_refusal["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        finally:
            state.chmod(0o700)

        # 4c. Replacing scrobble_delivery with a VIEW and dropping scrobble_pending (or
        # dropping scrobble_pending alone) must refuse rolled-back resume cleanly so desktop
        # startup never fails with "views may not be indexed".
        ledger.write_bytes(delete_mode_ledger)
        ledger.chmod(0o600)
        with closing(sqlite3.connect(ledger)) as db, db:
            db.execute("DROP INDEX scrobble_pending")
        no_index_bytes = ledger.read_bytes()
        no_index_refusal = self.cutover("resume", 2)
        self.assertIn("schema is invalid", no_index_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(ledger.read_bytes(), no_index_bytes)

        with closing(sqlite3.connect(ledger)) as db, db:
            db.execute("DROP TABLE scrobble_delivery")
            db.execute(
                "CREATE VIEW scrobble_delivery AS "
                "SELECT '' AS generation_id, '' AS listen_id, '' AS destination_id, "
                "0 AS listened_at, X'' AS track, 0 AS ready, 0 AS sent WHERE 0"
            )
        view_bytes = ledger.read_bytes()
        view_refusal = self.cutover("resume", 2)
        self.assertIn("schema is invalid", view_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(ledger.read_bytes(), view_bytes)

        # 5. Restoring the genuine 0600 delivery ledger allows resume to publish selected.cbor.
        ledger.write_bytes(valid_ledger)
        ledger.chmod(0o600)
        resumed = self.cutover("resume")
        self.assertEqual(resumed["selected"], generation)
        self.assertFalse(resumed["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertFalse(rollback_file.exists())
        active_pointer = pointer.read_bytes()

        # 6. While active, missing, foreign-source, read-only (0400), or view-replaced
        # delivery ledgers must refuse BOTH active confirm replay and active resume replay
        # without mutating selection or creating files.
        ledger.rename(aside_ledger)
        try:
            self.assertIn("delivery ledger is missing", self.cutover("confirm", 2)["issues"][0]["error"])
            self.assertIn("delivery ledger is missing", self.cutover("resume", 2)["issues"][0]["error"])
            self.assertFalse(ledger.exists())
            self.assertEqual(pointer.read_bytes(), active_pointer)
            self.assertEqual(witness.read_bytes(), valid_witness)
        finally:
            if not ledger.exists() and aside_ledger.exists():
                aside_ledger.rename(ledger)

        ledger.write_bytes(delete_mode_ledger)
        ledger.chmod(0o400)
        try:
            self.assertIn("0600", self.cutover("confirm", 2)["issues"][0]["error"])
            self.assertIn("0600", self.cutover("resume", 2)["issues"][0]["error"])
            self.assertEqual(pointer.read_bytes(), active_pointer)
        finally:
            ledger.chmod(0o600)

        ledger.write_bytes(view_bytes)
        ledger.chmod(0o600)
        self.assertIn("schema is invalid", self.cutover("confirm", 2)["issues"][0]["error"])
        self.assertIn("schema is invalid", self.cutover("resume", 2)["issues"][0]["error"])
        self.assertEqual(pointer.read_bytes(), active_pointer)
        self.assertEqual(ledger.read_bytes(), view_bytes)

        foreign_active_bytes = write_tampered_ledger(foreign_source)
        self.assertIn("does not own this delivery ledger", self.cutover("confirm", 2)["issues"][0]["error"])
        self.assertIn("does not own this delivery ledger", self.cutover("resume", 2)["issues"][0]["error"])
        self.assertEqual(pointer.read_bytes(), active_pointer)
        self.assertEqual(witness.read_bytes(), valid_witness)
        self.assertEqual(ledger.read_bytes(), foreign_active_bytes)

        # 7. Interrupted confirm must refuse a foreign-source delivery ledger without overwriting it,
        # while still recreating and seeding a genuinely missing ledger before publishing selected.cbor.
        pointer.unlink()
        interrupted_foreign = self.cutover("confirm", 2)
        self.assertIn("does not own this delivery ledger", interrupted_foreign["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(ledger.read_bytes(), foreign_active_bytes)

        ledger.unlink()
        reseeded = self.cutover("confirm")
        self.assertEqual(reseeded["selected"], generation)
        self.assertFalse(reseeded["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertTrue(ledger.is_file())
        self.assertEqual(ledger.stat().st_mode & 0o777, 0o600)
        with prep.connect(ledger) as db:
            self.assertEqual(
                db.execute("SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key='source'").fetchone(),
                (orig_source,),
            )
        self.assertTrue(self.cutover("confirm")["replayed"])
        self.assertTrue(self.cutover("resume")["replayed"])
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    def test_delivery_ledger_partial_schema_defaults_and_lock(self):
        receipt = self.prepare("delivery-hardening")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)

        generations = self.data / "generations"
        pointer = generations / "selected.cbor"
        rollback_file = generations / ".legacy-rollback.cbor"
        state = generations / generation / "bridge-runtime/state"
        witness = state / ".legacy-playback.sqlite"
        ledger = state / "scrobble-delivery.sqlite"
        lock_file = state / ".legacy-delivery.lock"
        valid_witness = witness.read_bytes()
        valid_ledger = ledger.read_bytes()
        with prep.connect(ledger) as db:
            (orig_source,) = db.execute(
                "SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key='source'"
            ).fetchone()

        def write_sql_ledger(statements):
            for suffix in ("", "-wal", "-shm", "-journal"):
                path = state / f"scrobble-delivery.sqlite{suffix}"
                if path.exists():
                    path.unlink()
            with closing(sqlite3.connect(ledger)) as db, db:
                db.execute("PRAGMA journal_mode=DELETE")
                for stmt in statements:
                    db.execute(stmt)
            ledger.chmod(0o600)
            return ledger.read_bytes()

        delivery_ddl = (
            "CREATE TABLE scrobble_delivery("
            "generation_id TEXT NOT NULL, listen_id TEXT NOT NULL, destination_id TEXT NOT NULL, "
            "listened_at INTEGER NOT NULL, track BLOB NOT NULL, "
            "ready INTEGER NOT NULL CHECK(ready IN(0,1)), sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1)), "
            "PRIMARY KEY(generation_id,listen_id,destination_id)) WITHOUT ROWID"
        )
        pending_ddl = (
            "CREATE INDEX scrobble_pending "
            "ON scrobble_delivery(generation_id,destination_id,ready,sent,listened_at,listen_id)"
        )
        meta_ddl = (
            "CREATE TABLE scrobble_meta("
            "generation_id TEXT NOT NULL, key TEXT NOT NULL, value TEXT NOT NULL, "
            "PRIMARY KEY(generation_id,key)) WITHOUT ROWID"
        )

        # 1. Genuine empty partial DDL prefixes (scrobble_delivery alone, and
        # scrobble_delivery + scrobble_pending without scrobble_meta) recover cleanly
        # on ordinary interrupted initial confirm, while non-empty partial prefixes
        # and partial prefixes under rolled-back resume or active replay are refused.
        for label, stmts in (
            ("table-only", (delivery_ddl,)),
            ("table-and-index", (delivery_ddl, pending_ddl)),
        ):
            with self.subTest(partial_prefix=label):
                pointer.unlink()
                write_sql_ledger(stmts)
                recovered = self.cutover("confirm")
                self.assertEqual(recovered["selected"], generation)
                self.assertFalse(recovered["replayed"])
                self.assertTrue(pointer.is_file())
                with prep.connect(ledger) as db:
                    objects = set(db.execute(
                        "SELECT type, name FROM sqlite_master WHERE name IN "
                        "('scrobble_delivery','scrobble_pending','scrobble_meta')"
                    ).fetchall())
                    self.assertEqual(objects, {
                        ("table", "scrobble_delivery"),
                        ("index", "scrobble_pending"),
                        ("table", "scrobble_meta"),
                    })
                    self.assertEqual(
                        db.execute("SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key='source'").fetchone(),
                        (orig_source,),
                    )
                self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

        # A partial DDL prefix carrying a row in scrobble_delivery while scrobble_meta is absent
        # must be refused on interrupted confirm without publishing selected.cbor.
        pointer.unlink()
        non_empty_partial = write_sql_ledger((
            delivery_ddl,
            pending_ddl,
            "INSERT INTO scrobble_delivery VALUES('legacy-installation','legacy:1','lastfm',1,X'7b7d',1,0)",
        ))
        non_empty_refusal = self.cutover("confirm", 2)
        self.assertIn("schema is invalid", non_empty_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(ledger.read_bytes(), non_empty_partial)

        # 1b. A full delivery ledger schema with no verified scrobble_meta source row MUST be
        # refused on initial confirm when scrobble_delivery or scrobble_meta has any rows (or
        # when the source row value is empty), while a completely empty full-schema ledger still
        # recovers cleanly on initial confirm.
        for label, stmts in (
            ("populated-delivery-no-source", (
                delivery_ddl,
                pending_ddl,
                meta_ddl,
                "INSERT INTO scrobble_delivery VALUES('legacy-installation','legacy:7','lastfm',1,X'7b7d',1,1)",
                "INSERT INTO scrobble_delivery VALUES('legacy-installation','legacy:999','lastfm',2,X'7b7d',1,0)",
            )),
            ("populated-meta-no-source", (
                delivery_ddl,
                pending_ddl,
                meta_ddl,
                "INSERT INTO scrobble_meta VALUES('legacy-installation','listen/listen_00000000000000000000000001','legacy:7')",
            )),
            ("empty-source-value", (
                delivery_ddl,
                pending_ddl,
                meta_ddl,
                "INSERT INTO scrobble_meta VALUES('legacy-installation','source','')",
            )),
        ):
            with self.subTest(unowned_full_schema=label):
                unowned_bytes = write_sql_ledger(stmts)
                refusal = self.cutover("confirm", 2)
                self.assertIn("no verified legacy source", refusal["issues"][0]["error"])
                self.assertFalse(pointer.exists())
                self.assertEqual(ledger.read_bytes(), unowned_bytes)

        # Positive control: completely empty full schema (0 rows in both tables) recovers on initial confirm.
        write_sql_ledger((delivery_ddl, pending_ddl, meta_ddl))
        empty_full_recovered = self.cutover("confirm")
        self.assertEqual(empty_full_recovered["selected"], generation)
        self.assertFalse(empty_full_recovered["replayed"])
        self.assertTrue(pointer.is_file())
        with prep.connect(ledger) as db:
            self.assertEqual(
                db.execute("SELECT value FROM scrobble_meta WHERE generation_id='legacy-installation' AND key='source'").fetchone(),
                (orig_source,),
            )

        # Recover cleanly so we can roll back and test resume / active replay invariants.
        pointer.unlink()
        ledger.write_bytes(valid_ledger)
        ledger.chmod(0o600)
        self.assertEqual(self.cutover("confirm")["selected"], generation)
        self.assertEqual(self.cutover("rollback")["selected"], "legacy")
        valid_rollback = rollback_file.read_bytes()

        # Partial prefix without scrobble_meta MUST be refused by rolled-back resume.
        partial_for_resume = write_sql_ledger((delivery_ddl, pending_ddl))
        partial_resume_refusal = self.cutover("resume", 2)
        self.assertIn("schema is invalid", partial_resume_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(rollback_file.read_bytes(), valid_rollback)
        self.assertEqual(ledger.read_bytes(), partial_for_resume)

        # 2. Altering scrobble_delivery.sent from DEFAULT 0 to DEFAULT 1, omitting DEFAULT 0,
        # or narrowing CHECK(sent IN(0,1)) to CHECK(sent=0) or CHECK(ready IN(0,1)) to CHECK(ready=1)
        # must refuse rolled-back resume and active replays cleanly without publishing or mutating files.
        for default_label, col_from, col_to in (
            ("default-1", "sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1))", "sent INTEGER NOT NULL DEFAULT 1 CHECK(sent IN(0,1))"),
            ("no-default", "sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1))", "sent INTEGER NOT NULL CHECK(sent IN(0,1))"),
            ("check-sent-eq-0", "sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1))", "sent INTEGER NOT NULL DEFAULT 0 CHECK(sent=0)"),
            ("check-ready-eq-1", "ready INTEGER NOT NULL CHECK(ready IN(0,1))", "ready INTEGER NOT NULL CHECK(ready=1)"),
        ):
            bad_default_ddl = delivery_ddl.replace(col_from, col_to)
            bad_default_bytes = write_sql_ledger((
                bad_default_ddl,
                pending_ddl,
                meta_ddl,
                f"INSERT INTO scrobble_meta VALUES('legacy-installation','source','{orig_source}')",
                "INSERT INTO scrobble_delivery VALUES('legacy-installation','legacy:7','lastfm',1,X'7b7d',1,0)",
            ))
            with self.subTest(bad_sent_constraint_resume=default_label):
                refusal = self.cutover("resume", 2)
                self.assertIn("schema is invalid", refusal["issues"][0]["error"])
                self.assertFalse(pointer.exists())
                self.assertEqual(rollback_file.read_bytes(), valid_rollback)
                self.assertEqual(witness.read_bytes(), valid_witness)
                self.assertEqual(ledger.read_bytes(), bad_default_bytes)

        # 3. A held .legacy-delivery.lock in bridge-runtime/state must refuse rolled-back
        # resume BEFORE publishing selected.cbor, preserving the lock, rollback, and witness.
        # The kernel's lock on the file decides, even while its record is still empty.
        ledger.write_bytes(valid_ledger)
        ledger.chmod(0o600)
        lock_file.write_bytes(b"")
        lock_file.chmod(0o600)
        owner = lock_file.open("rb")
        fcntl.flock(owner, fcntl.LOCK_EX)
        try:
            lock_refusal = self.cutover("resume", 2)
            self.assertIn("Another runtime owns", lock_refusal["issues"][0]["error"])
            self.assertFalse(pointer.exists())
            self.assertTrue(lock_file.is_file())
            self.assertEqual(lock_file.read_bytes(), b"")
            self.assertEqual(rollback_file.read_bytes(), valid_rollback)
            self.assertEqual(witness.read_bytes(), valid_witness)
        finally:
            owner.close()

        # An unheld lock file belongs to a dead owner. Resume succeeds and leaves none behind.
        resumed = self.cutover("resume")
        self.assertEqual(resumed["selected"], generation)
        self.assertFalse(resumed["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertFalse(rollback_file.exists())
        self.assertFalse(lock_file.exists())
        active_pointer = pointer.read_bytes()

        # While active, DEFAULT 1, CHECK(sent=0), and a held .legacy-delivery.lock must
        # refuse active confirm replay and active resume replay without mutating selection or files.
        for active_label, sent_col in (
            ("default-1", "sent INTEGER NOT NULL DEFAULT 1 CHECK(sent IN(0,1))"),
            ("check-sent-eq-0", "sent INTEGER NOT NULL DEFAULT 0 CHECK(sent=0)"),
        ):
            bad_active_ddl = delivery_ddl.replace(
                "sent INTEGER NOT NULL DEFAULT 0 CHECK(sent IN(0,1))",
                sent_col,
            )
            bad_active_bytes = write_sql_ledger((
                bad_active_ddl,
                pending_ddl,
                meta_ddl,
                f"INSERT INTO scrobble_meta VALUES('legacy-installation','source','{orig_source}')",
                "INSERT INTO scrobble_delivery VALUES('legacy-installation','legacy:7','lastfm',1,X'7b7d',1,0)",
            ))
            with self.subTest(bad_active_replay=active_label):
                self.assertIn("schema is invalid", self.cutover("confirm", 2)["issues"][0]["error"])
                self.assertIn("schema is invalid", self.cutover("resume", 2)["issues"][0]["error"])
                self.assertEqual(pointer.read_bytes(), active_pointer)
                self.assertEqual(ledger.read_bytes(), bad_active_bytes)

        ledger.write_bytes(valid_ledger)
        ledger.chmod(0o600)
        lock_file.write_bytes(b"")
        lock_file.chmod(0o600)
        owner = lock_file.open("rb")
        fcntl.flock(owner, fcntl.LOCK_EX)
        try:
            self.assertIn("Another runtime owns", self.cutover("confirm", 2)["issues"][0]["error"])
            self.assertIn("Another runtime owns", self.cutover("resume", 2)["issues"][0]["error"])
            self.assertTrue(lock_file.is_file())
            self.assertEqual(lock_file.read_bytes(), b"")
            self.assertEqual(pointer.read_bytes(), active_pointer)
            self.assertEqual(witness.read_bytes(), valid_witness)
        finally:
            owner.close()

        self.assertTrue(self.cutover("confirm")["replayed"])
        self.assertTrue(self.cutover("resume")["replayed"])
        self.assertFalse(lock_file.exists())
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    def test_playback_witness_stage_preflight_preserves_files_on_refusal(self):
        receipt = self.prepare("witness-stage-preflight")
        generation = receipt["generation"]
        self.assertEqual(self.cutover("confirm")["selected"], generation)

        pointer = self.data / "generations/selected.cbor"
        state = self.data / "generations" / generation / "bridge-runtime/state"
        witness = state / ".legacy-playback.sqlite"
        pointer.unlink()
        witness.unlink()

        stage_main = state / ".legacy-playback.sqlite.stage"
        stage_journal = state / ".legacy-playback.sqlite.stage-journal"
        stage_wal = state / ".legacy-playback.sqlite.stage-wal"
        stage_shm = state / ".legacy-playback.sqlite.stage-shm"

        # Exact repro: mode-0400 .stage alongside mode-0644 .stage-journal must refuse
        # WITHOUT deleting either file.
        stage_main.write_bytes(b"keep-readonly-stage")
        stage_main.chmod(0o400)
        stage_journal.write_bytes(b"keep-group-readable-journal")
        stage_journal.chmod(0o644)
        refusal = self.cutover("confirm", 2)
        self.assertIn("0600", refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertFalse(witness.exists())
        self.assertEqual(stage_main.read_bytes(), b"keep-readonly-stage")
        self.assertEqual(stage_main.stat().st_mode & 0o777, 0o400)
        self.assertEqual(stage_journal.read_bytes(), b"keep-group-readable-journal")
        self.assertEqual(stage_journal.stat().st_mode & 0o777, 0o644)

        # Valid 0600 .stage alongside any non-0600 companion (-journal, -wal, -shm) must
        # refuse before unlinking .stage or any companion.
        stage_main.chmod(0o600)
        for companion, bad_mode in (
            (stage_journal, 0o644),
            (stage_wal, 0o700),
            (stage_shm, 0o400),
        ):
            for other in (stage_journal, stage_wal, stage_shm):
                if other.exists():
                    other.unlink()
            companion.write_bytes(b"keep-companion")
            companion.chmod(bad_mode)
            with self.subTest(companion=companion.name, mode=oct(bad_mode)):
                comp_refusal = self.cutover("confirm", 2)
                self.assertIn("0600", comp_refusal["issues"][0]["error"])
                self.assertFalse(pointer.exists())
                self.assertEqual(stage_main.read_bytes(), b"keep-readonly-stage")
                self.assertEqual(companion.read_bytes(), b"keep-companion")
                self.assertEqual(companion.stat().st_mode & 0o777, bad_mode)

        # Mode-0400 .stage alone must also refuse and preserve .stage.
        for other in (stage_journal, stage_wal, stage_shm):
            if other.exists():
                other.unlink()
        stage_main.chmod(0o400)
        solo_refusal = self.cutover("confirm", 2)
        self.assertIn("0600", solo_refusal["issues"][0]["error"])
        self.assertFalse(pointer.exists())
        self.assertEqual(stage_main.read_bytes(), b"keep-readonly-stage")
        self.assertEqual(stage_main.stat().st_mode & 0o777, 0o400)

        # Positive control: strict 0600 stage + companions recover cleanly and publish witness.
        stage_main.chmod(0o600)
        stage_journal.write_bytes(b"clean-journal")
        stage_journal.chmod(0o600)
        stage_wal.write_bytes(b"clean-wal")
        stage_wal.chmod(0o600)
        stage_shm.write_bytes(b"clean-shm")
        stage_shm.chmod(0o600)
        recovered = self.cutover("confirm")
        self.assertEqual(recovered["selected"], generation)
        self.assertFalse(recovered["replayed"])
        self.assertTrue(pointer.is_file())
        self.assertTrue(witness.is_file())
        self.assertEqual(witness.stat().st_mode & 0o777, 0o600)
        self.assertFalse(list(state.glob(".legacy-playback.sqlite.stage*")))
        self.assertTrue(json.loads(self.run_cli(prep.APP, "--check-storage", env=self.selected()).stdout)["ok"])

    def test_occurrence_extensions_privacy_projection(self):
        with prep.connect(self.data / "playlists.sqlite") as db, db:
            db.execute("UPDATE playlist_items SET comment=?,query=?,source_text=?,external_id=? WHERE id=11",
                       ("Personal adopted item note", "adopted private query", "adopted raw source", "ext-id-11"))
            db.execute("UPDATE playlist_items SET status='multi',track_path=NULL,candidates=?,query=? WHERE id=12",
                       (json.dumps(["/synthetic-media/cand-a.flac"]), "multi private query"))
        receipt = self.prepare("privacy-projection")
        self.cutover("confirm")
        folder = self.data / "generations" / receipt["generation"]
        core = folder / "core.sqlite"
        with prep.connect(core) as db:
            playlist_id = db.execute(
                "SELECT i.public_id FROM playlist p JOIN identity i ON i.rid=p.playlist_rid WHERE p.kind='playlist'"
            ).fetchone()[0]
            occ_bodies = [row[0] for row in db.execute("SELECT body FROM occurrence")]
            for raw in occ_bodies:
                for forbidden in (b"/synthetic-media/", b"Personal adopted item note",
                                  b"adopted private query", b"cand-a.flac"):
                    self.assertNotIn(forbidden, raw)
            comment_rows = db.execute("""SELECT a.state, r.body FROM annotation_key k
                JOIN annotation_head h ON h.k=k.k JOIN annotation a ON a.rid=h.rid
                JOIN record r ON r.rid=a.rid WHERE k.kind='comment/1'""").fetchall()
            self.assertEqual(len(comment_rows), 1)
            self.assertEqual(comment_rows[0][0], "set")
            self.assertIn(b"Personal adopted item note", comment_rows[0][1])

        # Export private MZT and project under unclassified-only and personal+unclassified.
        priv_mzt = self.workspace / "adopted-private.mzt"
        self.run_cli(prep.CTL, "--json", "export", "playlist", playlist_id, priv_mzt, env=self.selected())
        native = Path(prep.CTL).with_name("mdm-conform")
        if not native.exists():
            native = Path(prep.CTL).parent / "musicdata" / "mdm-conform"
        for label, flags, expect_comment in (
            ("unclassified", ("--include", "unclassified"), False),
            ("personal-unclassified", ("--include", "personal", "--include", "unclassified"), True),
        ):
            shared_mzt = self.workspace / f"adopted-shared-{label}.mzt"
            self.run_cli(prep.CTL, "--json", "export", "playlist", playlist_id, shared_mzt,
                         "--sharing", *flags, env=self.selected())
            self.run_cli(native, shared_mzt)
            dumped = [json.loads(line) for line in self.run_cli(
                native, "dump", shared_mzt, "--profile", "muzaiten").stdout.splitlines()]
            text_dump = json.dumps(dumped)
            for forbidden in ("/synthetic-media/", "adopted private query", "multi private query",
                              "adopted raw source", "cand-a.flac", "ext-id-11"):
                self.assertNotIn(forbidden, text_dump, (label, forbidden))
            for rec in dumped:
                if "occurrence" in rec:
                    legacy_ext = rec["occurrence"].get("extensions", {}).get("org.muzaiten.legacy-source.v1", {})
                    self.assertNotIn("path", legacy_ext)
                    self.assertNotIn("comment", legacy_ext)
            if expect_comment:
                comments = [r["annotation"] for r in dumped if "annotation" in r and r["annotation"]["kind"] == "comment/1"]
                self.assertEqual(len(comments), 1)
                self.assertEqual(comments[0]["value"], "Personal adopted item note")
            else:
                self.assertNotIn("Personal adopted item note", text_dump)

            # Downstream projection of the private MZT must agree identically.
            downstream = self.workspace / f"adopted-downstream-{label}.mzt"
            self.run_cli(native, "project", priv_mzt, downstream, *flags)
            self.run_cli(native, downstream)
            down_dump = self.run_cli(native, "dump", downstream, "--profile", "muzaiten").stdout
            for forbidden in ("/synthetic-media/", "adopted private query", "multi private query",
                              "adopted raw source", "cand-a.flac", "ext-id-11"):
                self.assertNotIn(forbidden, down_dump, (label, forbidden))
            if expect_comment:
                self.assertIn("Personal adopted item note", down_dump)
            else:
                self.assertNotIn("Personal adopted item note", down_dump)


if __name__ == "__main__":
    unittest.main()
