"""Exercise single-store survivor inspection against verified checkpoint cuts."""

import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import signal
import sqlite3
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

caller = Path(sys.argv[1])
RECORDING_A = "recording_00000000000000000000000001"
RECORDING_WAL = "recording_00000000000000000000000003"
WITHHELD_LISTEN = "listen_00000000000000000000000041"
WAL_LISTEN = "listen_00000000000000000000000042"
ACTOR_ORIGIN = "origin_00000000000000000000000001"


def run(*args, status=0, contains=None, env=None):
    result = subprocess.run([str(caller), *map(str, args)], capture_output=True, timeout=60, env=env)
    assert result.returncode == status, (args, result.returncode, result.stdout, result.stderr)
    if contains:
        assert contains.encode() in result.stderr, (args, result.stderr)
    elif status == 0:
        assert not result.stderr, (args, result.stderr)
    return result.stdout.decode()


def run_json(*args, **kwargs):
    return json.loads(run(*args, **kwargs))


def snapshot_tree(path: Path):
    state = {}
    for entry in sorted(path.rglob("*")):
        rel = str(entry.relative_to(path))
        st = os.lstat(entry)
        if entry.is_symlink():
            state[rel] = ("symlink", os.readlink(entry), st.st_mode & 0o777)
        elif entry.is_dir():
            state[rel] = ("dir", st.st_mode & 0o777)
        else:
            digest = hashlib.sha256(entry.read_bytes()).hexdigest()
            state[rel] = ("file", digest, st.st_size, st.st_mode & 0o777)
    return state


def lineage_args(cut):
    return [cut["installation"], cut["core_origin"], cut["history_origin"],
            cut["tip"]["generation"], cut["tip"]["sha256"]]


def gen_dir(profile: Path, generation: str) -> Path:
    return profile / "data" / "generations" / generation


def remove_peer(directory: Path, peer_stem: str):
    for suffix in ("", "-wal", "-shm", "-journal", ".accepted", ".lock"):
        candidate = directory / f"{peer_stem}.sqlite{suffix}"
        if candidate.exists() or candidate.is_symlink():
            candidate.unlink()


def chmod_readonly(directory: Path):
    for entry in directory.iterdir():
        if entry.is_file() and not entry.is_symlink():
            entry.chmod(0o400)
    directory.chmod(0o500)


def chmod_writable(directory: Path):
    if directory.exists():
        directory.chmod(0o700)
        for entry in directory.iterdir():
            if entry.is_file() and not entry.is_symlink():
                entry.chmod(0o600)


def wal_checksum_bytes(data: bytes, big_endian: bool, s0: int, s1: int):
    fmt = ">II" if big_endian else "<II"
    for offset in range(0, len(data), 8):
        x0, x1 = struct.unpack_from(fmt, data, offset)
        s0 = (s0 + x0 + s1) & 0xFFFFFFFF
        s1 = (s1 + x1 + s0) & 0xFFFFFFFF
    return s0, s1


def append_uncommitted_wal_frame(wal_path: Path):
    raw = bytearray(wal_path.read_bytes())
    magic, _fmt, page_size, _ckpt, salt1, salt2, _hc0, _hc1 = struct.unpack_from(">8I", raw, 0)
    assert magic in (0x377F0682, 0x377F0683)
    big_endian = magic == 0x377F0683
    s0, s1 = wal_checksum_bytes(bytes(raw[:24]), big_endian, 0, 0)
    frame_size = 24 + page_size
    offset = 32
    while offset + frame_size <= len(raw):
        fs1, fs2 = struct.unpack_from(">II", raw, offset + 8)
        if (fs1, fs2) != (salt1, salt2):
            break
        s0, s1 = wal_checksum_bytes(bytes(raw[offset:offset + 8]), big_endian, s0, s1)
        s0, s1 = wal_checksum_bytes(bytes(raw[offset + 24:offset + frame_size]), big_endian, s0, s1)
        offset += frame_size
    # Truncate any old-generation trailing space and append one valid non-commit frame (dbSize=0).
    del raw[offset:]
    page = bytes([0xAA]) * page_size
    header8 = struct.pack(">II", 2, 0)
    s0, s1 = wal_checksum_bytes(header8, big_endian, s0, s1)
    s0, s1 = wal_checksum_bytes(page, big_endian, s0, s1)
    raw.extend(header8)
    raw.extend(struct.pack(">IIII", salt1, salt2, s0, s1))
    raw.extend(page)
    wal_path.write_bytes(bytes(raw))


def encode_cbor_bytes(data: bytes) -> bytes:
    n = len(data)
    if n < 24:
        return bytes([0x40 | n]) + data
    if n < 256:
        return bytes([0x58, n]) + data
    return bytes([0x59]) + struct.pack(">H", n) + data


def encode_cbor_text(text: str) -> bytes:
    raw = text.encode("utf-8")
    n = len(raw)
    if n < 24:
        return bytes([0x60 | n]) + raw
    if n < 256:
        return bytes([0x78, n]) + raw
    return bytes([0x79]) + struct.pack(">H", n) + raw


def encode_minimal_mixed_observation(recording_id: str, listen_id: str) -> bytes:
    # Minimal canonical CBOR map carrying one pending history listen entry matching PairProtocol::decodeObservation.
    listen_map = bytes([0xA1]) + encode_cbor_text("id") + encode_cbor_text(listen_id)
    history_entry = bytes([0x82]) + encode_cbor_text("listen") + encode_cbor_bytes(listen_map)
    history_array = bytes([0x81]) + history_entry
    return bytes([0xA1]) + encode_cbor_text("history") + history_array


def test_survivor_suite(root: Path):
    ckpt_dir = root / "checkpoints"
    ckpt_dir.mkdir(mode=0o700)
    profile = root / "profile"
    gen = run("mint").strip()
    seeded = run_json("seed", profile, gen)
    cut1 = run_json("checkpoint", profile, gen, ckpt_dir, "advance")
    assert cut1["published"] and len(cut1["segments"]) == 1
    cut1_ckpt = root / "checkpoints-at-cut1"
    shutil.copytree(ckpt_dir, cut1_ckpt, symlinks=True)

    # 1. Both lone survivors at exact cut (peer removed), preserving all bytes.
    core_at_cut = root / "core-at-cut"
    shutil.copytree(profile, core_at_cut)
    core_at_cut_dir = gen_dir(core_at_cut, gen)
    remove_peer(core_at_cut_dir, "history")
    before_core = snapshot_tree(core_at_cut_dir)
    before_ckpt = snapshot_tree(ckpt_dir)
    rep = run_json("inspect", core_at_cut_dir / "core.sqlite", ckpt_dir, *lineage_args(cut1), "--expect", "core")
    assert rep["relation"] == "at_cut"
    assert rep["survivor"]["store"] == "core"
    assert rep["survivor"]["installation"] == cut1["installation"]
    assert rep["survivor"]["core_origin"] == cut1["core_origin"]
    assert rep["survivor"]["history_origin"] == cut1["history_origin"]
    assert rep["survivor"]["frontier"] == cut1["core_frontier"]
    assert rep["witness"]["status"] == "matched"
    assert not rep["splice_permitted"] and not rep["peer_file_present"] and rep["closed_working_copy_used"]
    assert rep["summary"] == {"added": 0, "disclosed": 0, "changed": 0, "removed": 0,
                              "missing_from_survivor": 0, "older_in_survivor": 0, "truncated": False}
    uncert = {u["kind"] for u in rep["uncertainties"]}
    assert "peer_store_unavailable" in uncert and "non_portable_changes_possible" in uncert
    assert snapshot_tree(core_at_cut_dir) == before_core
    assert snapshot_tree(ckpt_dir) == before_ckpt

    hist_at_cut = root / "hist-at-cut"
    shutil.copytree(profile, hist_at_cut)
    hist_at_cut_dir = gen_dir(hist_at_cut, gen)
    remove_peer(hist_at_cut_dir, "core")
    before_hist = snapshot_tree(hist_at_cut_dir)
    rep = run_json("inspect", hist_at_cut_dir / "history.sqlite", ckpt_dir, *lineage_args(cut1), "--expect", "history")
    assert rep["relation"] == "at_cut"
    assert rep["survivor"]["store"] == "history"
    assert rep["survivor"]["frontier"] == cut1["history_frontier"]
    assert rep["witness"]["status"] == "matched"
    assert not rep["splice_permitted"] and not rep["peer_file_present"]
    assert rep["summary"] == {"added": 0, "disclosed": 0, "changed": 0, "removed": 0,
                              "missing_from_survivor": 0, "older_in_survivor": 0, "truncated": False}
    assert "peer_store_unavailable" in {u["kind"] for u in rep["uncertainties"]}
    assert snapshot_tree(hist_at_cut_dir) == before_hist

    # 2. Core survivor ahead of cut with disclosures, existing-ID edits, retirement, queue cursor, trust, read-only dir.
    core_adv_profile = root / "core-adv"
    shutil.copytree(profile, core_adv_profile)
    run_json("mutate-core", core_adv_profile, gen,
             seeded["active_playlist"], seeded["active_occ_1"], seeded["retiring_playlist"])
    core_adv_dir = gen_dir(core_adv_profile, gen)
    remove_peer(core_adv_dir, "history")
    chmod_readonly(core_adv_dir)
    try:
        before_ro = snapshot_tree(core_adv_dir)
        rep = run_json("inspect", core_adv_dir / "core.sqlite", ckpt_dir, *lineage_args(cut1), "--expect", "core")
        assert rep["relation"] == "ahead_of_cut"
        assert rep["survivor"]["frontier"] > cut1["core_frontier"]
        assert not rep["splice_permitted"]
        by_key = {(c["category"], c["record_type"], c["id"]): c for c in rep["changes"]}
        assert by_key["holding", "recording", RECORDING_A]["kind"] == "disclosed"
        assert "title" in by_key["holding", "recording", RECORDING_A]["detail"]
        assert by_key["holding", "evidence", "evidence_00000000000000000000000002"]["kind"] == "added"
        assert by_key["section", "occurrence", seeded["active_occ_1"]]["kind"] == "changed"
        assert by_key["section", "section", seeded["retiring_playlist"]]["kind"] == "changed"
        assert "retired" in by_key["section", "section", seeded["retiring_playlist"]]["detail"]
        assert by_key["section", "section", seeded["current_queue"]]["kind"] == "changed"
        assert "queue-metadata" in by_key["section", "section", seeded["current_queue"]]["detail"]
        assert by_key["trust", "trust", ACTOR_ORIGIN]["kind"] == "added"
        assert rep["summary"]["missing_from_survivor"] == 0
        assert snapshot_tree(core_adv_dir) == before_ro
    finally:
        chmod_writable(core_adv_dir)

    # Also test trust revocation (removed, not missing_from_survivor!) after checkpointing the granted state.
    run_json("mutate-core", profile, gen,
             seeded["active_playlist"], seeded["active_occ_1"], seeded["retiring_playlist"])
    cut2 = run_json("checkpoint", profile, gen, ckpt_dir, "advance")
    assert cut2["published"] and len(cut2["segments"]) == 2

    # 3. Behind-cut survivor: earlier cut1-era Core & History inspected against newer cut2,
    # plus a forked lower-frontier survivor that MUST classify as divergent!
    rep_behind_core = run_json("inspect", core_at_cut_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2))
    assert rep_behind_core["relation"] == "behind_cut", rep_behind_core
    assert rep_behind_core["survivor"]["frontier"] < cut2["core_frontier"]
    assert rep_behind_core["summary"]["missing_from_survivor"] > 0
    assert rep_behind_core["summary"]["older_in_survivor"] >= 1
    assert rep_behind_core["summary"]["added"] == 0 and rep_behind_core["summary"]["disclosed"] == 0
    rep_behind_hist = run_json("inspect", hist_at_cut_dir / "history.sqlite", ckpt_dir, *lineage_args(cut2))
    assert rep_behind_hist["relation"] == "behind_cut", rep_behind_hist

    fork_profile = root / "core-fork"
    shutil.copytree(core_at_cut, fork_profile)
    # Restore peer briefly to execute a genuine Muzaiten write on the forked branch (still < cut2 frontier!).
    for f in hist_at_cut_dir.iterdir():
        if f.name.startswith("history.sqlite"):
            shutil.copy2(f, gen_dir(fork_profile, gen) / f.name)
    run_json("fork-core-only", fork_profile, gen)
    fork_dir = gen_dir(fork_profile, gen)
    remove_peer(fork_dir, "history")
    rep_fork = run_json("inspect", fork_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2))
    assert rep_fork["survivor"]["frontier"] < cut2["core_frontier"]
    assert rep_fork["relation"] == "divergent", rep_fork
    assert any(c["id"] == "recording_00000000000000000000000099" and c["kind"] == "added" for c in rep_fork["changes"])

    fork_pl_profile = root / "core-fork-playlist"
    shutil.copytree(core_at_cut, fork_pl_profile)
    for f in hist_at_cut_dir.iterdir():
        if f.name.startswith("history.sqlite"):
            shutil.copy2(f, gen_dir(fork_pl_profile, gen) / f.name)
    fork_occ = run_json("fork-playlist-only", fork_pl_profile, gen, seeded["active_playlist"])["occ_id"]
    fork_pl_dir = gen_dir(fork_pl_profile, gen)
    remove_peer(fork_pl_dir, "history")
    rep_fork_pl = run_json("inspect", fork_pl_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2))
    assert rep_fork_pl["survivor"]["frontier"] < cut2["core_frontier"]
    assert rep_fork_pl["relation"] == "divergent", rep_fork_pl
    assert any(c["record_type"] == "occurrence" and c["id"] == fork_occ and c["kind"] == "added"
               for c in rep_fork_pl["changes"]), rep_fork_pl["changes"]

    revoke_profile = root / "core-revoke"
    shutil.copytree(profile, revoke_profile)
    run_json("revoke-trust", revoke_profile, gen)
    revoked_cuts = root / "revoked-checkpoints"
    revoked_cuts.mkdir(mode=0o700)
    revoked = run_json("checkpoint", revoke_profile, gen, revoked_cuts, "advance")
    revoke_dir = gen_dir(revoke_profile, gen)
    remove_peer(revoke_dir, "history")
    rep_rev = run_json("inspect", revoke_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2))
    assert rep_rev["relation"] == "ahead_of_cut"
    assert rep_rev["summary"]["removed"] == 1 and rep_rev["summary"]["missing_from_survivor"] == 0
    assert any(c["category"] == "trust" and c["id"] == ACTOR_ORIGIN and c["kind"] == "removed"
               for c in rep_rev["changes"])

    # A later revocation makes the earlier user grant a legitimate difference.
    # Limiting returned details must preserve the earlier store's relation.
    granted = gen_dir(profile, gen) / "core.sqlite"
    for limit in (0, 32):
        r = run_json("inspect", granted, revoked_cuts, *lineage_args(revoked), "--max-changes", limit)
        assert r["relation"] == "behind_cut" and r["summary"]["added"] == 1, r

    # Closing SQLite in PERSIST mode retains an invalidated, nonempty journal.
    persist_dir = root / "clean-persistent-journal"
    shutil.copytree(core_at_cut_dir, persist_dir)
    persist_db = persist_dir / "core.sqlite"
    con = sqlite3.connect(persist_db)
    try:
        assert con.execute("PRAGMA journal_mode=PERSIST").fetchone() == ("persist",)
        con.execute("CREATE TABLE transient_probe(value)")
        con.execute("DROP TABLE transient_probe")
        con.commit()
    finally:
        con.close()
    journal = persist_dir / "core.sqlite-journal"
    assert journal.stat().st_size > 512 and journal.read_bytes()[:8] == bytes(8)
    before = snapshot_tree(persist_dir)
    clean = run_json("inspect", persist_db, cut1_ckpt, *lineage_args(cut1))
    assert clean["wal"]["journal_present"] and not clean["wal"]["hot_journal_rolled_back"], clean["wal"]
    assert snapshot_tree(persist_dir) == before

    # 4. Prefix-cut acknowledgement gate & prefix uncertainty.
    damaged_ckpt = root / "damaged-checkpoints"
    shutil.copytree(ckpt_dir, damaged_ckpt, symlinks=True)
    ns = damaged_ckpt / f"{cut2['installation']}_{cut2['core_origin']}_{cut2['history_origin']}"
    (ns / f"{cut2['tip']['generation']}.mlb").write_bytes(b"corrupted tail segment")
    run("inspect", core_adv_dir / "core.sqlite", damaged_ckpt, *lineage_args(cut1),
        status=2, contains="Acknowledge the prefix explicitly")
    rep_prefix = run_json("inspect", core_adv_dir / "core.sqlite", damaged_ckpt, *lineage_args(cut1),
                          "--accept-prefix")
    assert rep_prefix["relation"] == "ahead_of_cut"
    assert "checkpoint_prefix_selected" in {u["kind"] for u in rep_prefix["uncertainties"]}

    # 5. History survivor ahead of cut: same-ID listen disclosure, new listen, runtime event, pending delivery assoc, pair advance.
    hist_adv_profile = root / "hist-adv"
    shutil.copytree(profile, hist_adv_profile)
    hist_mut = run_json("mutate-history", hist_adv_profile, gen, seeded["ext_history"], seeded["active_occ_0"])
    hist_adv_dir = gen_dir(hist_adv_profile, gen)
    remove_peer(hist_adv_dir, "core")
    chmod_readonly(hist_adv_dir)
    try:
        before_hist_adv = snapshot_tree(hist_adv_dir)
        rep = run_json("inspect", hist_adv_dir / "history.sqlite", ckpt_dir, *lineage_args(cut2), "--expect", "history")
        assert rep["relation"] == "ahead_of_cut"
        assert rep["survivor"]["frontier"] > cut2["history_frontier"]
        assert rep["pair"]["applied"] == hist_mut["applied_seq"] > cut2["applied"]
        assert rep["in_flight"]["pending_delivery_associations"] == 1
        by_key = {(c["category"], c["record_type"], c["id"]): c for c in rep["changes"]}
        assert by_key["holding", "listen", WITHHELD_LISTEN]["kind"] == "disclosed"
        assert "occurrence" in by_key["holding", "listen", WITHHELD_LISTEN]["detail"]
        assert by_key["holding", "listen", hist_mut["new_listen"]]["kind"] == "added"
        assert by_key["runtime_event", "play-event/1", "post-cut-play-event"]["kind"] == "added"
        uncert = {u["kind"] for u in rep["uncertainties"]}
        assert {"peer_store_unavailable", "in_flight_pair_work", "pending_delivery_association"} <= uncert
        assert snapshot_tree(hist_adv_dir) == before_hist_adv
    finally:
        chmod_writable(hist_adv_dir)

    # 5b. Compacted standalone cut with retired-playlist fallback listen occurrence must NOT produce false diffs.
    standalone_ckpt = root / "standalone-checkpoints"
    standalone_ckpt.mkdir(mode=0o700)
    cut_standalone = run_json("checkpoint", profile, gen, standalone_ckpt, "advance")
    hist_standalone = root / "hist-standalone"
    shutil.copytree(profile, hist_standalone)
    hist_standalone_dir = gen_dir(hist_standalone, gen)
    remove_peer(hist_standalone_dir, "core")
    rep_std = run_json("inspect", hist_standalone_dir / "history.sqlite", standalone_ckpt, *lineage_args(cut_standalone))
    assert rep_std["relation"] == "at_cut", rep_std
    assert rep_std["changes"] == [], rep_std["changes"]

    # 6. Retained uncheckpointed WAL after writer SIGKILL (no -shm, read-only source),
    # including WAL-only same-ID disclosures, uncommitted WAL tail, lost-WAL divergence, and hot rollback journal!
    # Build a clean cut1-era paired copy so BOTH Core (Recording.title) and History (Listen.occurrence)
    # exercise pure same-ID disclosure living ONLY in the uncheckpointed WAL!
    cut1_pair = root / "cut1-pair"
    shutil.copytree(core_at_cut, cut1_pair)
    for f in hist_at_cut_dir.iterdir():
        if f.name.startswith("history.sqlite"):
            shutil.copy2(f, gen_dir(cut1_pair, gen) / f.name)

    for side, expected_added_id, expected_type, expected_disclosed_id, extra_args in (
        ("core", RECORDING_WAL, "recording", RECORDING_A, ()),
        ("history", WAL_LISTEN, "listen", WITHHELD_LISTEN, (seeded["ext_history"], seeded["active_occ_0"])),
    ):
        wal_profile = root / f"wal-{side}"
        shutil.copytree(cut1_pair, wal_profile)
        run("wal-crash-commit", wal_profile, gen, side, *extra_args, status=-signal.SIGKILL)
        wdir = gen_dir(wal_profile, gen)
        remove_peer(wdir, "history" if side == "core" else "core")
        db_file = wdir / f"{side}.sqlite"
        wal_file = wdir / f"{side}.sqlite-wal"
        shm_file = wdir / f"{side}.sqlite-shm"
        assert wal_file.is_file() and wal_file.stat().st_size > 32, f"Expected retained non-empty WAL for {side}"
        if shm_file.exists():
            shm_file.unlink()  # Force closed-copy WAL recovery without pre-existing -shm!

        # Discriminator: dropping -wal while keeping newer .accepted MUST classify as witness_ahead_of_store + divergent!
        without_wal_dir = root / f"without-wal-{side}"
        without_wal_dir.mkdir(mode=0o700)
        shutil.copy2(db_file, without_wal_dir / f"{side}.sqlite")
        shutil.copy2(wdir / f"{side}.sqlite.accepted", without_wal_dir / f"{side}.sqlite.accepted")
        rep_lost_wal = run_json("inspect", without_wal_dir / f"{side}.sqlite", cut1_ckpt, *lineage_args(cut1))
        assert rep_lost_wal["witness"]["status"] == "witness_ahead_of_store", rep_lost_wal
        assert rep_lost_wal["relation"] == "divergent", rep_lost_wal
        assert "witness_inconsistent" in {u["kind"] for u in rep_lost_wal["uncertainties"]}

        # Inspect intact read-only survivor WITH retained -wal (and NO -shm).
        chmod_readonly(wdir)
        try:
            before_wal = snapshot_tree(wdir)
            rep_wal = run_json("inspect", db_file, cut1_ckpt, *lineage_args(cut1), "--expect", side)
            assert rep_wal["relation"] == "ahead_of_cut", rep_wal
            assert rep_wal["wal"]["wal_present"] and rep_wal["wal"]["committed_wal_frames"] > 0
            assert rep_wal["wal"]["committed_wal_transactions"] >= 1
            assert not rep_wal["wal"]["shm_present"]
            by_key = {(c["record_type"], c["id"]): c for c in rep_wal["changes"]}
            assert by_key[expected_type, expected_added_id]["kind"] == "added", rep_wal["changes"]
            assert by_key[expected_type, expected_disclosed_id]["kind"] == "disclosed", rep_wal["changes"]
            assert snapshot_tree(wdir) == before_wal
            assert not shm_file.exists()  # Never created -shm in source directory!
        finally:
            chmod_writable(wdir)

        # Appending an uncommitted trailing WAL frame must be flagged as uncommitted_wal_tail while preserving bytes.
        tail_dir = root / f"wal-tail-{side}"
        shutil.copytree(wdir, tail_dir)
        append_uncommitted_wal_frame(tail_dir / f"{side}.sqlite-wal")
        before_tail = snapshot_tree(tail_dir)
        rep_tail = run_json("inspect", tail_dir / f"{side}.sqlite", cut1_ckpt, *lineage_args(cut1))
        assert rep_tail["relation"] == "ahead_of_cut"
        assert rep_tail["wal"]["uncommitted_wal_tail"] is True
        assert "uncommitted_wal_tail" in {u["kind"] for u in rep_tail["uncertainties"]}
        assert snapshot_tree(tail_dir) == before_tail

    # 6b. Hot rollback journal recovery inside closed working copy without touching original DB or -journal!
    hot_dir = root / "hot-journal-core"
    shutil.copytree(core_at_cut_dir, hot_dir)
    run("hot-journal-crash", hot_dir / "core.sqlite", status=-signal.SIGKILL)
    jfile = hot_dir / "core.sqlite-journal"
    assert jfile.is_file() and jfile.stat().st_size > 0, "Expected non-empty hot rollback journal"
    chmod_readonly(hot_dir)
    try:
        before_hot = snapshot_tree(hot_dir)
        rep_hot = run_json("inspect", hot_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1))
        assert rep_hot["relation"] == "at_cut", rep_hot
        assert rep_hot["wal"]["journal_present"] and rep_hot["wal"]["hot_journal_rolled_back"]
        assert "hot_journal_rolled_back" in {u["kind"] for u in rep_hot["uncertainties"]}
        assert snapshot_tree(hot_dir) == before_hot
    finally:
        chmod_writable(hot_dir)

    # 7. In-flight unsettled Core pair event + unacknowledged commit + unsettled rating publication.
    inflight_profile = root / "core-inflight"
    shutil.copytree(profile, inflight_profile)
    inflight_dir = gen_dir(inflight_profile, gen)
    remove_peer(inflight_dir, "history")
    pending_listen_id = "listen_00000000000000000000000099"
    con = sqlite3.connect(str(inflight_dir / "core.sqlite"))
    try:
        con.execute("PRAGMA foreign_keys=ON")
        next_seq = con.execute("SELECT COALESCE(max(seq),0)+1 FROM ops_pair_event").fetchone()[0]
        cur_frontier = con.execute("SELECT frontier FROM core_meta WHERE singleton=1").fetchone()[0]
        obs_blob = encode_minimal_mixed_observation(RECORDING_A, pending_listen_id)
        con.execute(
            "INSERT INTO ops_pair_event(seq,token,command_id,request,effect,core_frontier,core_changed,state) "
            "VALUES(?,?,?,?,?,?,0,0)",
            (next_seq, "inflight-tok-1", "inflight-cmd-1", obs_blob, b"\xa0", cur_frontier),
        )
        # Advance ops_stamp WITHOUT updating core.sqlite.accepted -> unacknowledged local commit!
        con.execute("INSERT INTO ops_stamp(token) VALUES('unacked-stamp-token')")
        # Add an unsettled rating publication manifest.
        listener_id = con.execute("SELECT listener_id FROM core_meta WHERE singleton=1").fetchone()[0]
        con.execute("INSERT INTO identity(public_id,required_kind) VALUES('edit_00000000000000000000000001','edit')")
        file_rid = con.execute("SELECT rid FROM identity WHERE public_id=?", (f"file_00000000000000000000000001",)).fetchone()[0]
        con.execute(
            "INSERT INTO ops_rating_act VALUES('edit_00000000000000000000000001',?,?,80,?,?,?,?)",
            (listener_id, RECORDING_A, gen, gen, b"basis", b"revs"),
        )
        con.execute(
            "INSERT INTO ops_rating_intent(intent,edit,file_rid,disposition,binding) VALUES(1,'edit_00000000000000000000000001',?,0,?)",
            (file_rid, b"bind"),
        )
        con.execute("INSERT INTO ops_rating_publication VALUES(1,'attempt-1',?,0)", (b"manifest",))
        con.commit()
    finally:
        con.close()
    before_inf = snapshot_tree(inflight_dir)
    rep_inf = run_json("inspect", inflight_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2))
    assert rep_inf["relation"] == "ahead_of_cut", rep_inf
    assert rep_inf["witness"]["status"] == "unacknowledged_commits", rep_inf
    assert rep_inf["pair"]["admitted"] == cut2["applied"] + 1
    assert rep_inf["pair"]["settled"] == cut2["applied"]
    assert len(rep_inf["in_flight"]["pending_pair_events"]) == 1
    ev = rep_inf["in_flight"]["pending_pair_events"][0]
    assert ev["command_id"] == "inflight-cmd-1" and ev["has_mixed_observation"]
    assert ev["pending_history_records"] == 1 and ev["pending_listen_ids"] == [pending_listen_id]
    assert rep_inf["in_flight"]["unsettled_rating_publications"] == 1
    uncert = {u["kind"] for u in rep_inf["uncertainties"]}
    assert {"in_flight_pair_work", "unacknowledged_local_commits", "unsettled_rating_publication"} <= uncert
    assert snapshot_tree(inflight_dir) == before_inf

    # 8. Conflicting lineage & never-splice with freshly restored installation.
    restored_root = root / "restored-fresh"
    restored = run_json("restore", ckpt_dir, *lineage_args(cut2), restored_root, "restore-op-1")
    restored_dir = gen_dir(restored_root, restored["installation"])
    restored_core_only = root / "restored-core-only"
    shutil.copytree(restored_root, restored_core_only)
    remove_peer(gen_dir(restored_core_only, restored["installation"]), "history")
    before_conflict = snapshot_tree(gen_dir(restored_core_only, restored["installation"]))
    rep_conflict = run_json("inspect", gen_dir(restored_core_only, restored["installation"]) / "core.sqlite",
                            ckpt_dir, *lineage_args(cut2))
    assert rep_conflict["relation"] == "conflicting_lineage"
    assert len(rep_conflict["lineage_mismatches"]) >= 3
    assert rep_conflict["changes"] == []
    assert not rep_conflict["splice_permitted"]
    assert restored_dir != gen_dir(profile, gen)
    assert snapshot_tree(gen_dir(restored_core_only, restored["installation"])) == before_conflict

    # 9. Active writer refusal BEFORE creating any working copy (Muzaiten lease cross-process,
    # Muzaiten lease same-process, AND external SQLite writer).
    scratch_check = root / "empty-scratch"
    scratch_check.mkdir(mode=0o700)
    with subprocess.Popen([str(caller), "hold-writer", str(profile), gen],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as writer:
        try:
            assert select.select([writer.stdout], [], [], 15)[0] and writer.stdout.readline() == b"ready\n"
            live_dir = gen_dir(profile, gen)
            before_live = snapshot_tree(live_dir)
            for store_file in ("core.sqlite", "history.sqlite"):
                run("inspect", live_dir / store_file, ckpt_dir, *lineage_args(cut2),
                    "--scratch", scratch_check, status=2, contains="busy: Surviving store has an active writer")
            assert list(scratch_check.iterdir()) == []  # Zero working copies created on refusal!
            assert snapshot_tree(live_dir) == before_live
        finally:
            writer.stdin.write(b"\n")
            writer.stdin.flush()
            writer.communicate(timeout=15)

    # Same-process active DomainCoordinator refusal for both Core and History.
    for side in ("core", "history"):
        res = run_json("self-writer-refusal", profile, gen, side, ckpt_dir, *lineage_args(cut2), scratch_check)
        assert res["code"] == "busy"
        assert list(scratch_check.iterdir()) == []

    # External SQLite writer without any .lock file.
    no_lock_dir = root / "no-lock-survivor"
    no_lock_dir.mkdir(mode=0o700)
    shutil.copy2(core_at_cut_dir / "core.sqlite", no_lock_dir / "core.sqlite")
    shutil.copy2(core_at_cut_dir / "core.sqlite.accepted", no_lock_dir / "core.sqlite.accepted")
    with subprocess.Popen([str(caller), "hold-sqlite-writer", str(no_lock_dir / "core.sqlite")],
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as ext_writer:
        try:
            assert select.select([ext_writer.stdout], [], [], 15)[0] and ext_writer.stdout.readline() == b"ready\n"
            run("inspect", no_lock_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
                "--scratch", scratch_check, status=2, contains="busy:")
            assert list(scratch_check.iterdir()) == []
        finally:
            ext_writer.stdin.write(b"\n")
            ext_writer.stdin.flush()
            ext_writer.communicate(timeout=15)

    # 10. Refusal paths preserve source bytes on every exit.
    before_refusal = snapshot_tree(core_at_cut_dir)
    run("inspect", core_at_cut_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
        "--expect", "history", status=2, contains="wrong_application:")
    run("inspect", core_at_cut_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
        "--cancel", status=2, contains="cancelled:")
    run("inspect", core_at_cut_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
        "--scratch-bytes", "65536", status=2, contains="resource_refused:")
    assert snapshot_tree(core_at_cut_dir) == before_refusal

    foreign = root / "foreign"
    foreign.mkdir(mode=0o700)
    foreign_db = foreign / "other.sqlite"
    c = sqlite3.connect(str(foreign_db))
    c.execute("CREATE TABLE t(x)")
    c.commit()
    c.close()
    foreign_db.chmod(0o600)
    before_foreign = snapshot_tree(foreign)
    run("inspect", foreign_db, cut1_ckpt, *lineage_args(cut1), status=2, contains="wrong_application:")
    assert snapshot_tree(foreign) == before_foreign

    sym_dir = root / "symlink-check"
    sym_dir.mkdir(mode=0o700)
    sym = sym_dir / "core.sqlite"
    sym.symlink_to(core_at_cut_dir / "core.sqlite")
    run("inspect", sym, cut1_ckpt, *lineage_args(cut1), status=2, contains="unsafe_path:")

    loose_dir = root / "loose-perms"
    loose_dir.mkdir(mode=0o700)
    loose_db = loose_dir / "core.sqlite"
    shutil.copy2(core_at_cut_dir / "core.sqlite", loose_db)
    loose_db.chmod(0o640)
    run("inspect", loose_db, cut1_ckpt, *lineage_args(cut1), status=2, contains="unsafe_path:")

    corrupt_dir = root / "corrupt-body"
    corrupt_dir.mkdir(mode=0o700)
    corrupt_db = corrupt_dir / "core.sqlite"
    raw_bytes = bytearray((core_at_cut_dir / "core.sqlite").read_bytes())
    # Corrupt B-tree interior pages past the 100-byte SQLite header while keeping header magic/app_id intact.
    for pos in range(4096, min(len(raw_bytes), 8192)):
        raw_bytes[pos] ^= 0xFF
    corrupt_db.write_bytes(bytes(raw_bytes))
    corrupt_db.chmod(0o600)
    before_corrupt = snapshot_tree(corrupt_dir)
    run("inspect", corrupt_db, cut1_ckpt, *lineage_args(cut1), status=2)
    assert snapshot_tree(corrupt_dir) == before_corrupt

    print("Verified Core and History survivor inspection, WAL/journal/witness recovery, existing-ID disclosures, in-flight ops, conflicting lineage and refusal preservation")


with TemporaryDirectory(prefix="survivor-") as tmp:
    test_survivor_suite(Path(tmp))
