"""Exercise single-store survivor inspection via domain API and muzaiten CLI."""

import fcntl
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
ctl = Path(sys.argv[2]) if len(sys.argv) > 2 else None
codec = Path(sys.argv[3]) if len(sys.argv) > 3 else None

RECORDING_A = "recording_00000000000000000000000001"
RECORDING_WAL = "recording_00000000000000000000000003"
WITHHELD_LISTEN = "listen_00000000000000000000000041"
WAL_LISTEN = "listen_00000000000000000000000042"
ACTOR_ORIGIN = "origin_00000000000000000000000001"


def run(*args, status=0, contains=None, env=None, input_bytes=None):
    result = subprocess.run([str(caller), *map(str, args)], input=input_bytes, capture_output=True, timeout=60, env=env)
    assert result.returncode == status, (args, result.returncode, result.stdout, result.stderr)
    if contains:
        assert contains.encode() in result.stderr, (args, result.stderr)
    elif status == 0:
        assert not result.stderr, (args, result.stderr)
    return result.stdout.decode()


def run_json(*args, **kwargs):
    return json.loads(run(*args, **kwargs))


def run_ctl(*args, status=0, contains=None, env=None, preexec_fn=None):
    assert ctl is not None, "muzaiten binary path is required"
    result = subprocess.run(
        [str(ctl), *map(str, args)],
        capture_output=True,
        timeout=60,
        env=env,
        preexec_fn=preexec_fn,
    )
    assert result.returncode == status, (args, result.returncode, result.stdout, result.stderr)
    if contains:
        assert contains.encode() in result.stderr, (args, result.stderr)
    elif status == 0:
        assert not result.stderr, (args, result.stderr)
    return result.stdout.decode()


def run_ctl_json(*args, **kwargs):
    return json.loads(run_ctl(*args, **kwargs))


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
    tip = cut["tip"] if "tip" in cut else cut["segments"][-1]
    return [cut["installation"], cut["core_origin"], cut["history_origin"], tip["generation"], tip["sha256"]]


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


def encode_cbor_int(n: int) -> bytes:
    if n >= 0:
        if n < 24:
            return bytes([n])
        if n < 256:
            return bytes([0x18, n])
        return bytes([0x19]) + struct.pack(">H", n)
    v = -1 - n
    if v < 24:
        return bytes([0x20 | v])
    if v < 256:
        return bytes([0x38, v])
    return bytes([0x39]) + struct.pack(">H", v)


def encode_cbor_array(items: list[bytes]) -> bytes:
    n = len(items)
    if n < 24:
        prefix = bytes([0x80 | n])
    elif n < 256:
        prefix = bytes([0x98, n])
    else:
        prefix = bytes([0x99]) + struct.pack(">H", n)
    return prefix + b"".join(items)


def encode_minimal_mixed_observation(listen_ids: list[str]) -> bytes:
    entries = []
    for listen_id in listen_ids:
        listen_map = bytes([0xA1]) + encode_cbor_text("id") + encode_cbor_text(listen_id)
        entries.append(bytes([0x82]) + encode_cbor_text("listen") + encode_cbor_bytes(listen_map))
    return bytes([0xA1]) + encode_cbor_text("history") + encode_cbor_array(entries)


def read_witness_tokens(accepted_path: Path) -> list[str]:
    if not accepted_path.is_file():
        return []
    lines = accepted_path.read_text("utf-8").splitlines()
    tokens = []
    if len(lines) >= 3 and lines[2]:
        tokens.append(lines[2])
    if len(lines) >= 4:
        parts = lines[3].split()
        if len(parts) == 3 and parts[2]:
            tokens.append(parts[2])
    return tokens


def test_survivor_suite(root: Path):
    ckpt_dir = root / "checkpoints"
    ckpt_dir.mkdir(mode=0o700)
    cli_cache_dir = root / "cli-cache"
    cli_cache_dir.mkdir(mode=0o700)

    def no_profile_env():
        return {
            **os.environ,
            "MUZAITEN_STATE_ROOT": str(root / "absent-profile"),
            "MUZAITEN_STORE_GENERATION": "unavailable",
            "XDG_CACHE_HOME": str(cli_cache_dir),
        }

    def selected_env(prof: Path, generation: str):
        return {
            **os.environ,
            "MUZAITEN_STATE_ROOT": str(prof),
            "MUZAITEN_STORE_GENERATION": generation,
            "XDG_CACHE_HOME": str(cli_cache_dir),
        }

    profile = root / "profile"
    gen = run("mint").strip()
    seeded = run_json("seed", profile, gen)
    cut1 = run_json("checkpoint", profile, gen, ckpt_dir, "advance")
    assert cut1["published"] and len(cut1["segments"]) == 1
    cut1_ckpt = root / "checkpoints-at-cut1"
    shutil.copytree(ckpt_dir, cut1_ckpt, symlinks=True)

    # 1. Both lone survivors at exact cut (peer removed), preserving all bytes,
    # verified through both the domain caller AND the real muzaiten CLI with NO active profile!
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
    assert rep["cut"]["kind"] == "current"
    assert rep["witness"]["status"] == "matched"
    assert "acknowledged_token" not in rep["witness"]
    assert "token" not in rep["witness"].get("peer_pin", {})
    assert not rep["splice_permitted"] and not rep["peer_file_present"] and rep["closed_working_copy_used"]
    assert rep["summary"] == {"added": 0, "disclosed": 0, "changed": 0, "removed": 0,
                              "missing_from_survivor": 0, "older_in_survivor": 0,
                              "truncated": False, "max_reported_changes": 4096}
    uncert = {u["kind"] for u in rep["uncertainties"]}
    assert "peer_store_unavailable" in uncert and "non_portable_changes_possible" in uncert
    assert snapshot_tree(core_at_cut_dir) == before_core
    assert snapshot_tree(ckpt_dir) == before_ckpt

    hist_at_cut = root / "hist-at-cut"
    shutil.copytree(profile, hist_at_cut)
    hist_at_cut_dir = gen_dir(hist_at_cut, gen)
    remove_peer(hist_at_cut_dir, "core")
    before_hist = snapshot_tree(hist_at_cut_dir)
    rep_h = run_json("inspect", hist_at_cut_dir / "history.sqlite", ckpt_dir, *lineage_args(cut1), "--expect", "history")
    assert rep_h["relation"] == "at_cut"
    assert rep_h["survivor"]["store"] == "history"
    assert rep_h["survivor"]["frontier"] == cut1["history_frontier"]
    assert rep_h["witness"]["status"] == "matched"
    assert not rep_h["splice_permitted"] and not rep_h["peer_file_present"]
    assert rep_h["summary"] == {"added": 0, "disclosed": 0, "changed": 0, "removed": 0,
                                "missing_from_survivor": 0, "older_in_survivor": 0,
                                "truncated": False, "max_reported_changes": 4096}
    assert "peer_store_unavailable" in {u["kind"] for u in rep_h["uncertainties"]}
    assert snapshot_tree(hist_at_cut_dir) == before_hist

    if ctl is not None:
        # Exercise real muzaiten checkpoint survivor for BOTH Core-only and History-only
        # with NO active profile, verifying disk-backed default scratch creation/cleanup,
        # shared JSON output equivalence, and absence of private witness tokens.
        help_out = subprocess.run([str(ctl), "--help"], capture_output=True, text=True, timeout=30)
        assert "checkpoint survivor" in help_out.stderr

        cli_core_raw = run_ctl(
            "checkpoint", "survivor", ckpt_dir, *lineage_args(cut1),
            core_at_cut_dir / "core.sqlite", "--expect", "core",
            env=no_profile_env(),
        )
        cli_core = json.loads(cli_core_raw)
        assert cli_core == rep, (cli_core, rep)
        for token in read_witness_tokens(core_at_cut_dir / "core.sqlite.accepted"):
            assert token not in cli_core_raw, "Private acknowledgement token leaked into CLI output"
        assert snapshot_tree(core_at_cut_dir) == before_core
        assert not (root / "absent-profile").exists()
        # Default scratch resolved under XDG_CACHE_HOME/muzaiten-survivor-scratch and cleaned its workdir.
        default_scratch = cli_cache_dir / "muzaiten-survivor-scratch"
        assert default_scratch.is_dir() and list(default_scratch.iterdir()) == []

        cli_hist_raw = run_ctl(
            "--json", "checkpoint", "survivor", ckpt_dir, *lineage_args(cut1),
            hist_at_cut_dir / "history.sqlite", "--expect", "history",
            env=no_profile_env(),
        )
        cli_hist = json.loads(cli_hist_raw)
        assert cli_hist == rep_h, (cli_hist, rep_h)
        for token in read_witness_tokens(hist_at_cut_dir / "history.sqlite.accepted"):
            assert token not in cli_hist_raw, "Private acknowledgement token leaked into History CLI output"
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
        assert int(rep["survivor"]["frontier"]) > int(cut1["core_frontier"])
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
    assert int(rep_behind_core["survivor"]["frontier"]) < int(cut2["core_frontier"])
    assert rep_behind_core["summary"]["missing_from_survivor"] > 0
    assert rep_behind_core["summary"]["older_in_survivor"] >= 1
    assert rep_behind_core["summary"]["added"] == 0 and rep_behind_core["summary"]["disclosed"] == 0
    rep_behind_hist = run_json("inspect", hist_at_cut_dir / "history.sqlite", ckpt_dir, *lineage_args(cut2))
    assert rep_behind_hist["relation"] == "behind_cut", rep_behind_hist

    fork_profile = root / "core-fork"
    shutil.copytree(core_at_cut, fork_profile)
    for f in hist_at_cut_dir.iterdir():
        if f.name.startswith("history.sqlite"):
            shutil.copy2(f, gen_dir(fork_profile, gen) / f.name)
    run_json("fork-core-only", fork_profile, gen)
    fork_dir = gen_dir(fork_profile, gen)
    remove_peer(fork_dir, "history")
    rep_fork = run_json("inspect", fork_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2))
    assert int(rep_fork["survivor"]["frontier"]) < int(cut2["core_frontier"])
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
    assert int(rep_fork_pl["survivor"]["frontier"]) < int(cut2["core_frontier"])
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
        assert r["summary"]["max_reported_changes"] == limit
        assert r["summary"]["truncated"] == (limit == 0)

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

    # 3b. Protected genre settings (org.muzaiten.recovery-genre-settings/1 vs ops_genre_settings):
    # real CLI edits, same-key reassignment, removal, explicit empty clear vs absent,
    # earlier schema < 20, behind-cut before clear/reassignment, equal-frontier divergence,
    # forked lower-frontier genre edit vs absent cut, and inert ordinary foreign import!
    if ctl is not None:
        genre_prof = root / "genre-profile"
        shutil.copytree(profile, genre_prof)
        genre_ckpts = root / "genre-checkpoints"
        genre_ckpts.mkdir(mode=0o700)
        g_env = selected_env(genre_prof, gen)

        # Cut G0: no genre settings row yet (absent).
        g_cut0 = run_ctl_json("checkpoint", "advance", genre_ckpts, env=g_env)
        g0_core_dir = root / "genre-g0-core"
        shutil.copytree(gen_dir(genre_prof, gen), g0_core_dir)
        remove_peer(g0_core_dir, "history")

        # Real CLI edits: add aliases & ignored genres.
        run_ctl_json("--json", "genre-alias", "set", " Électro  Pop ", " Synth  Pop ", env=g_env)
        run_ctl_json("--json", "genre-alias", "set", "Bossa", "Bossa Nova", env=g_env)
        run_ctl_json("--json", "radio-genre", "ignore", "Électro Pop", env=g_env)
        run_ctl_json("--json", "radio-genre", "ignore", "Noise", env=g_env)

        # Inspect edited survivor against G0 (absent in cut) via muzaiten checkpoint survivor!
        g1_surv_dir = root / "genre-g1-core"
        shutil.copytree(gen_dir(genre_prof, gen), g1_surv_dir)
        remove_peer(g1_surv_dir, "history")
        before_g1 = snapshot_tree(g1_surv_dir)
        rep_g1_vs_g0 = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut0),
            g1_surv_dir / "core.sqlite", "--expect", "core", env=no_profile_env(),
        )
        assert rep_g1_vs_g0["relation"] == "ahead_of_cut", rep_g1_vs_g0
        g_changes = {(c["category"], c["record_type"], c["id"]): c for c in rep_g1_vs_g0["changes"]}
        assert g_changes["genre_setting", "genre-alias", "électro pop"]["kind"] == "added"
        assert g_changes["genre_setting", "genre-alias", "électro pop"]["detail"] == "-> synth pop"
        assert g_changes["genre_setting", "genre-alias", "bossa"]["kind"] == "added"
        assert g_changes["genre_setting", "ignored-radio-genre", "synth pop"]["kind"] == "added"
        assert g_changes["genre_setting", "ignored-radio-genre", "noise"]["kind"] == "added"
        assert snapshot_tree(g1_surv_dir) == before_g1

        # Cut G1: checkpoint with aliases & ignored genres -> equal survivor is at_cut.
        g_cut1 = run_ctl_json("checkpoint", "advance", genre_ckpts, env=g_env)
        assert g_cut1["published"]
        rep_g1_eq = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut1),
            g1_surv_dir / "core.sqlite", "--expect", "core", env=no_profile_env(),
        )
        assert rep_g1_eq["relation"] == "at_cut" and rep_g1_eq["changes"] == [], rep_g1_eq

        # Same-key reassignment (électro pop: synth pop -> electronic) + removal of bossa + unignore noise!
        run_ctl_json("--json", "genre-alias", "set", "Électro Pop", "Electronic", env=g_env)
        run_ctl_json("--json", "genre-alias", "remove", "Bossa", env=g_env)
        run_ctl_json("--json", "radio-genre", "unignore", "Noise", env=g_env)

        g2_surv_dir = root / "genre-g2-core"
        shutil.copytree(gen_dir(genre_prof, gen), g2_surv_dir)
        remove_peer(g2_surv_dir, "history")
        rep_g2_vs_g1 = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut1),
            g2_surv_dir / "core.sqlite", "--expect", "core", env=no_profile_env(),
        )
        assert rep_g2_vs_g1["relation"] == "ahead_of_cut", rep_g2_vs_g1
        assert rep_g2_vs_g1["summary"]["missing_from_survivor"] == 0
        g2_map = {(c["category"], c["record_type"], c["id"]): c for c in rep_g2_vs_g1["changes"]}
        assert g2_map["genre_setting", "genre-alias", "électro pop"]["kind"] == "changed"
        assert g2_map["genre_setting", "genre-alias", "électro pop"]["detail"] == "synth pop -> electronic"
        assert g2_map["genre_setting", "genre-alias", "bossa"]["kind"] == "removed"
        assert g2_map["genre_setting", "ignored-radio-genre", "noise"]["kind"] == "removed"

        # Cut G2: earlier G1 survivor (before reassignment & removal) vs G2 MUST be behind_cut even at --max-changes 0!
        g_cut2 = run_ctl_json("checkpoint", "advance", genre_ckpts, env=g_env)
        for cap in (0, 32):
            rep_g1_behind = run_ctl_json(
                "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut2),
                g1_surv_dir / "core.sqlite", "--max-changes", str(cap), env=no_profile_env(),
            )
            assert rep_g1_behind["relation"] == "behind_cut", (cap, rep_g1_behind)
            assert rep_g1_behind["summary"]["changed"] == 1 and rep_g1_behind["summary"]["added"] == 2

        # Explicit clear: remove remaining alias & unignore remaining genre -> ops_genre_settings row is explicit empty!
        run_ctl_json("--json", "genre-alias", "remove", "Électro Pop", env=g_env)
        run_ctl_json("--json", "radio-genre", "unignore", "Synth Pop", env=g_env)
        g_cleared_dir = root / "genre-cleared-core"
        shutil.copytree(gen_dir(genre_prof, gen), g_cleared_dir)
        remove_peer(g_cleared_dir, "history")

        # Cleared survivor vs earlier cut G0 (absent) -> ahead_of_cut with explicit empty genre settings diff!
        rep_cleared_vs_g0 = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut0),
            g_cleared_dir / "core.sqlite", "--accept-prefix", env=no_profile_env(),
        )
        assert rep_cleared_vs_g0["relation"] == "ahead_of_cut", rep_cleared_vs_g0
        assert any(
            c["category"] == "genre_setting" and c["record_type"] == "genre-settings" and c["kind"] == "changed"
            for c in rep_cleared_vs_g0["changes"]
        ), rep_cleared_vs_g0["changes"]

        # Cut G3 (explicit empty):
        g_cut3 = run_ctl_json("checkpoint", "advance", genre_ckpts, env=g_env)
        # 1) Earlier absent G0 survivor vs G3 (explicit empty) -> behind_cut!
        rep_g0_vs_g3 = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut3),
            g0_core_dir / "core.sqlite", env=no_profile_env(),
        )
        assert rep_g0_vs_g3["relation"] == "behind_cut", rep_g0_vs_g3
        assert rep_g0_vs_g3["summary"]["older_in_survivor"] == 1
        # 2) Earlier populated G1 survivor vs G3 (explicit empty) -> behind_cut even at --max-changes 0!
        rep_g1_vs_g3 = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut3),
            g1_surv_dir / "core.sqlite", "--max-changes", "0", env=no_profile_env(),
        )
        assert rep_g1_vs_g3["relation"] == "behind_cut" and rep_g1_vs_g3["summary"]["added"] == 4, rep_g1_vs_g3
        # 3) Cleared survivor at G3 -> at_cut!
        rep_g3_eq = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut3),
            g_cleared_dir / "core.sqlite", env=no_profile_env(),
        )
        assert rep_g3_eq["relation"] == "at_cut" and rep_g3_eq["changes"] == [], rep_g3_eq
        # 4) Tamper ops_genre_settings at equal frontier (delete row at G3 frontier) -> divergent!
        g3_dropped_dir = root / "genre-g3-dropped"
        shutil.copytree(g_cleared_dir, g3_dropped_dir)
        con = sqlite3.connect(g3_dropped_dir / "core.sqlite")
        try:
            con.execute("DELETE FROM ops_genre_settings")
            con.commit()
        finally:
            con.close()
        rep_g3_dropped = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut3),
            g3_dropped_dir / "core.sqlite", env=no_profile_env(),
        )
        assert rep_g3_dropped["relation"] == "divergent", rep_g3_dropped

        # 5) Forked lower-frontier survivor that edited genre settings vs cut2 (which NEVER had ops_genre_settings) -> divergent!
        fork_genre_prof = root / "core-fork-genre"
        shutil.copytree(core_at_cut, fork_genre_prof)
        for f in hist_at_cut_dir.iterdir():
            if f.name.startswith("history.sqlite"):
                shutil.copy2(f, gen_dir(fork_genre_prof, gen) / f.name)
        run_ctl_json("--json", "genre-alias", "set", "Forked Genre", "Electronic", env=selected_env(fork_genre_prof, gen))
        fork_genre_dir = gen_dir(fork_genre_prof, gen)
        remove_peer(fork_genre_dir, "history")
        rep_fork_genre = run_ctl_json(
            "checkpoint", "survivor", ckpt_dir, *lineage_args(cut2),
            fork_genre_dir / "core.sqlite", env=no_profile_env(),
        )
        assert int(rep_fork_genre["survivor"]["frontier"]) < int(cut2["core_frontier"])
        assert rep_fork_genre["relation"] == "divergent", rep_fork_genre

        # 6) Earlier Core schema (schema 19, predating ops_genre_settings and ops_queue_occurrence_hint): accepted cleanly!
        schema19_dir = root / "core-schema19"
        shutil.copytree(g0_core_dir, schema19_dir)
        con = sqlite3.connect(schema19_dir / "core.sqlite")
        try:
            con.execute("DROP TABLE IF EXISTS ops_retired_listing_owner")
            for index in ("ops_track_owner_release", "occurrence_recording", "occurrence_bound",
                          "ops_rating_act_recording",
                          "ops_binding_restore_target", "ops_binding_restore_recording"):
                con.execute(f"DROP INDEX IF EXISTS {index}")
            con.execute("DROP TABLE IF EXISTS ops_observation_identity_conversion")
            con.execute("DROP TABLE IF EXISTS ops_observation_identity_v29_retired")
            con.execute("DROP TABLE IF EXISTS ops_local_credit_artist")
            con.execute("DROP TABLE IF EXISTS ops_observation_identity_v29")
            con.execute("DROP TABLE IF EXISTS ops_observation_identity")
            con.execute(
                "CREATE TABLE ops_observation_identity(\n"
                "        extension TEXT NOT NULL COLLATE BINARY,\n"
                "        account TEXT NOT NULL COLLATE BINARY,\n"
                "        service TEXT NOT NULL COLLATE BINARY,\n"
                "        item TEXT NOT NULL COLLATE BINARY,\n"
                "        opaque_key TEXT NOT NULL COLLATE BINARY,\n"
                "        subject_kind INTEGER NOT NULL,\n"
                "        record_kind TEXT NOT NULL COLLATE BINARY,\n"
                "        public_id TEXT NOT NULL COLLATE BINARY UNIQUE REFERENCES identity(public_id),\n"
                "        PRIMARY KEY(extension,account,service,item,opaque_key,subject_kind,record_kind)\n"
                "    ) WITHOUT ROWID"
            )
            for trig in ("ops_file_summary_pending_capture_ins", "ops_file_summary_pending_capture_upd",
                         "ops_file_summary_pending_capture_del", "ops_file_summary_pending_summary_ins",
                         "ops_file_summary_pending_summary_upd", "ops_file_summary_pending_summary_del"):
                con.execute(f"DROP TRIGGER IF EXISTS {trig}")
            con.execute("DROP TABLE IF EXISTS ops_artwork_index")
            con.execute("DROP TABLE IF EXISTS ops_file_summary_pending")
            con.execute("DROP TABLE IF EXISTS ops_file_summary")
            con.execute("DROP TABLE IF EXISTS ops_chromaprint_band")
            con.execute("DROP TABLE IF EXISTS ops_chromaprint_index")
            con.execute("DROP TABLE IF EXISTS ops_adhoc_content")
            con.execute("DROP TABLE IF EXISTS ops_binding_audio_proof")
            con.execute("DROP TABLE IF EXISTS ops_binding_content_match_policy")
            con.execute("DROP TABLE IF EXISTS ops_binding_content_work")
            con.execute("DROP TABLE IF EXISTS ops_adhoc_file")
            con.execute("DROP TABLE IF EXISTS ops_file_locator")
            con.execute("DROP INDEX IF EXISTS ops_pair_event_state")
            con.execute("DROP TABLE ops_genre_settings")
            con.execute("DROP TABLE ops_queue_occurrence_hint")
            con.execute("PRAGMA user_version = 19")
            con.commit()
        finally:
            con.close()
        rep_s19_eq = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut0),
            schema19_dir / "core.sqlite", "--accept-prefix", env=no_profile_env(),
        )
        assert rep_s19_eq["relation"] == "at_cut" and rep_s19_eq["survivor"]["schema_version"] == 19, rep_s19_eq
        rep_s19_behind = run_ctl_json(
            "checkpoint", "survivor", genre_ckpts, *lineage_args(g_cut1),
            schema19_dir / "core.sqlite", "--accept-prefix", env=no_profile_env(),
        )
        assert rep_s19_behind["relation"] == "behind_cut" and rep_s19_behind["survivor"]["schema_version"] == 19
        assert rep_s19_behind["summary"]["missing_from_survivor"] == 4, rep_s19_behind

        # 7) Ordinary imported foreign org.muzaiten.recovery-genre-settings/1 stays inert,
        # while opaque foreign portable extension passages are preserved and surfaced!
        recip_prof = root / "recipient-profile"
        recip_gen = run("mint").strip()
        run_json("init", recip_prof, recip_gen)
        r_env = selected_env(recip_prof, recip_gen)
        recip_ckpts = root / "recipient-checkpoints"
        recip_ckpts.mkdir(mode=0o700)
        recip_cut0 = run_ctl_json("checkpoint", "advance", recip_ckpts, env=r_env)

        # Admit an opaque foreign extension on genre_prof and advance genre_ckpts,
        # then import that delta chain (carrying both org.muzaiten.recovery-genre-settings/1
        # and org.example.opaque-passage/1) into recipient via ordinary muzaiten import!
        run_json("admit-opaque-ext", genre_prof, gen)
        g_cut4 = run_ctl_json("checkpoint", "advance", genre_ckpts, env=g_env)
        g4_ns = genre_ckpts / f"{g_cut4['installation']}_{g_cut4['core_origin']}_{g_cut4['history_origin']}"
        g4_paths = [g4_ns / f"{seg['generation']}.mlb" for seg in g_cut4["segments"]]
        base_args = [arg for p in g4_paths[:-1] for arg in ("--base", str(p))]
        imp = run_ctl_json("--json", "import", str(g4_paths[-1]), *base_args, env=r_env)
        assert imp["ok"] is True
        # Foreign recovery-genre-settings/1 stayed inert: recipient still has NO aliases/ignored genres.
        assert run_ctl_json("--json", "genre-alias", "list", env=r_env) == []
        assert run_ctl_json("--json", "radio-genre", "list", env=r_env) == []

        recip_surv_dir = root / "recipient-surv-core"
        shutil.copytree(gen_dir(recip_prof, recip_gen), recip_surv_dir)
        remove_peer(recip_surv_dir, "history")
        # Before checkpointing recipient, survivor vs recip_cut0 MUST show opaque portable_passage added
        # and ZERO genre_setting changes (imported foreign recovery-genre-settings/1 stayed inert)!
        rep_recip_ahead = run_ctl_json(
            "checkpoint", "survivor", recip_ckpts, *lineage_args(recip_cut0),
            recip_surv_dir / "core.sqlite", env=no_profile_env(),
        )
        assert rep_recip_ahead["relation"] == "ahead_of_cut", rep_recip_ahead
        assert any(c["category"] == "portable_passage" and c["kind"] == "added"
                   for c in rep_recip_ahead["changes"]), rep_recip_ahead["changes"]
        assert not any(c["category"] == "genre_setting" for c in rep_recip_ahead["changes"]), rep_recip_ahead["changes"]

        # Set recipient's own genre alias, checkpoint, and verify at_cut with zero spurious diffs.
        run_ctl_json("--json", "genre-alias", "set", "Électro Pop", "Recipient Target", env=r_env)
        recip_cut1 = run_ctl_json("checkpoint", "advance", recip_ckpts, env=r_env)
        recip_surv_dir2 = root / "recipient-surv-core-2"
        shutil.copytree(gen_dir(recip_prof, recip_gen), recip_surv_dir2)
        remove_peer(recip_surv_dir2, "history")
        rep_recip = run_ctl_json(
            "checkpoint", "survivor", recip_ckpts, *lineage_args(recip_cut1),
            recip_surv_dir2 / "core.sqlite", env=no_profile_env(),
        )
        assert rep_recip["relation"] == "at_cut" and rep_recip["changes"] == [], rep_recip
        aliases = run_ctl_json("--json", "genre-alias", "list", env=r_env)
        assert aliases == [{"alias": "électro pop", "canonical": "recipient target"}], aliases

    # 4. Prefix-cut acknowledgement gate & prefix uncertainty (domain caller + real CLI!).
    damaged_ckpt = root / "damaged-checkpoints"
    shutil.copytree(ckpt_dir, damaged_ckpt, symlinks=True)
    ns = damaged_ckpt / f"{cut2['installation']}_{cut2['core_origin']}_{cut2['history_origin']}"
    (ns / f"{cut2['tip']['generation']}.mlb").write_bytes(b"corrupted tail segment")
    run("inspect", core_adv_dir / "core.sqlite", damaged_ckpt, *lineage_args(cut1),
        status=2, contains="Acknowledge the prefix explicitly")
    rep_prefix = run_json("inspect", core_adv_dir / "core.sqlite", damaged_ckpt, *lineage_args(cut1),
                          "--accept-prefix")
    assert rep_prefix["relation"] == "ahead_of_cut"
    assert rep_prefix["cut"]["kind"] in ("retained", "prefix") and len(rep_prefix["cut"]["unrecovered_suffix"]) == 1
    assert "checkpoint_prefix_selected" in {u["kind"] for u in rep_prefix["uncertainties"]}
    if ctl is not None:
        run_ctl("checkpoint", "survivor", damaged_ckpt, *lineage_args(cut1),
                core_adv_dir / "core.sqlite", status=1, contains="Acknowledge the prefix explicitly",
                env=no_profile_env())
        cli_prefix = run_ctl_json("checkpoint", "survivor", damaged_ckpt, *lineage_args(cut1),
                                  core_adv_dir / "core.sqlite", "--accept-prefix", env=no_profile_env())
        assert cli_prefix == rep_prefix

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
        assert int(rep["survivor"]["frontier"]) > int(cut2["history_frontier"])
        assert rep["pair"]["applied"] == hist_mut["applied_seq"] > int(cut2["pair_frontier"])
        assert rep["in_flight"]["pending_delivery_associations"] == 1
        by_key = {(c["category"], c["record_type"], c["id"]): c for c in rep["changes"]}
        assert by_key["holding", "listen", WITHHELD_LISTEN]["kind"] == "disclosed"
        assert "occurrence" in by_key["holding", "listen", WITHHELD_LISTEN]["detail"]
        assert by_key["holding", "listen", hist_mut["new_listen"]]["kind"] == "added"
        assert by_key["runtime_event", "play-event/1", "post-cut-play-event"]["kind"] == "added"
        uncert = {u["kind"] for u in rep["uncertainties"]}
        assert {"peer_store_unavailable", "in_flight_pair_work", "pending_delivery_association"} <= uncert
        if ctl is not None:
            cli_hist_adv = run_ctl_json(
                "checkpoint", "survivor", ckpt_dir, *lineage_args(cut2),
                hist_adv_dir / "history.sqlite", "--expect", "history", env=no_profile_env(),
            )
            assert cli_hist_adv == rep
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

    # Earlier History schema 8 (with history_count_subject and history_recovery_occurrence) is accepted cleanly.
    hist_v8_dir = root / "hist-schema8"
    shutil.copytree(hist_standalone_dir, hist_v8_dir)
    con = sqlite3.connect(hist_v8_dir / "history.sqlite")
    try:
        con.execute("DROP TABLE history_count_edit_origin")
        con.execute("CREATE INDEX history_count_subject ON history_assertion_key(kind,second,third,first)")
        con.execute("PRAGMA user_version = 8")
        con.commit()
    finally:
        con.close()
    rep_v8 = run_json("inspect", hist_v8_dir / "history.sqlite", standalone_ckpt, *lineage_args(cut_standalone))
    assert rep_v8["relation"] == "at_cut" and rep_v8["survivor"]["schema_version"] == 8 and rep_v8["changes"] == [], rep_v8

    # 5c. History v8 -> v9 migration queuing dirty listens reports counts_dirty=true
    # before paired refresh (both via cut.dirty=1 and via non-empty history_count_dirty
    # when cut.dirty=0), and returns to counts_dirty=false after paired refresh.
    mig_prof = root / "hist-v9-mig-profile"
    mig_gen = run("mint").strip()
    run_json("seed-v8-edited-excluded", mig_prof, mig_gen)
    mig_ckpt = root / "hist-v9-mig-ckpt"
    mig_ckpt.mkdir(mode=0o700)
    mig_cut = run_json("checkpoint", mig_prof, mig_gen, mig_ckpt, "advance")
    con = sqlite3.connect(gen_dir(mig_prof, mig_gen) / "history.sqlite")
    try:
        con.execute("DROP TABLE history_count_edit_origin")
        con.execute("CREATE INDEX history_count_subject ON history_assertion_key(kind,second,third,first)")
        con.execute("PRAGMA user_version = 8")
        con.commit()
        con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    finally:
        con.close()
    run_json("open-history-writer", mig_prof, mig_gen)

    mig_dirty_dir = root / "hist-v9-mig-dirty"
    shutil.copytree(gen_dir(mig_prof, mig_gen), mig_dirty_dir)
    remove_peer(mig_dirty_dir, "core")
    con = sqlite3.connect(mig_dirty_dir / "history.sqlite")
    try:
        assert con.execute("PRAGMA user_version").fetchone() == (9,)
        assert con.execute("SELECT dirty FROM history_count_cut WHERE singleton=1").fetchone() == (1,)
        assert con.execute("SELECT count(*) FROM history_count_dirty").fetchone()[0] > 0
    finally:
        con.close()
    rep_mig_dirty = run_json("inspect", mig_dirty_dir / "history.sqlite", mig_ckpt, *lineage_args(mig_cut))
    assert rep_mig_dirty["survivor"]["schema_version"] == 9, rep_mig_dirty
    assert rep_mig_dirty["pair"]["counts_dirty"] is True, rep_mig_dirty
    assert "derived_counts_not_current" in {u["kind"] for u in rep_mig_dirty["uncertainties"]}, rep_mig_dirty
    if ctl is not None:
        cli_mig_dirty = run_ctl_json(
            "checkpoint", "survivor", mig_ckpt, *lineage_args(mig_cut),
            mig_dirty_dir / "history.sqlite", env=no_profile_env(),
        )
        assert cli_mig_dirty == rep_mig_dirty

    # Targeted dirty queue with history_count_cut.dirty=0 must still report counts_dirty=true.
    mig_queue_dir = root / "hist-v9-mig-queue-only"
    shutil.copytree(mig_dirty_dir, mig_queue_dir)
    con = sqlite3.connect(mig_queue_dir / "history.sqlite")
    try:
        con.execute("UPDATE history_count_cut SET dirty = 0 WHERE singleton = 1")
        con.commit()
        con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    finally:
        con.close()
    rep_mig_queue = run_json("inspect", mig_queue_dir / "history.sqlite", mig_ckpt, *lineage_args(mig_cut))
    assert rep_mig_queue["pair"]["counts_dirty"] is True, rep_mig_queue
    assert "derived_counts_not_current" in {u["kind"] for u in rep_mig_queue["uncertainties"]}, rep_mig_queue

    # Paired reopen refreshes counts and clears both dirty markers.
    run_json("refresh-pair", mig_prof, mig_gen)
    mig_clean_dir = root / "hist-v9-mig-clean"
    shutil.copytree(gen_dir(mig_prof, mig_gen), mig_clean_dir)
    remove_peer(mig_clean_dir, "core")
    rep_mig_clean = run_json("inspect", mig_clean_dir / "history.sqlite", mig_ckpt, *lineage_args(mig_cut))
    assert rep_mig_clean["pair"]["counts_dirty"] is False, rep_mig_clean
    assert "derived_counts_not_current" not in {u["kind"] for u in rep_mig_clean["uncertainties"]}, rep_mig_clean
    if ctl is not None:
        cli_mig_clean = run_ctl_json(
            "checkpoint", "survivor", mig_ckpt, *lineage_args(mig_cut),
            mig_clean_dir / "history.sqlite", env=no_profile_env(),
        )
        assert cli_mig_clean == rep_mig_clean

    # 6. Retained uncheckpointed WAL after writer SIGKILL (no -shm, read-only source),
    # including WAL-only same-ID disclosures, uncommitted WAL tail, lost-WAL divergence, and hot rollback journal!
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
            shm_file.unlink()

        without_wal_dir = root / f"without-wal-{side}"
        without_wal_dir.mkdir(mode=0o700)
        shutil.copy2(db_file, without_wal_dir / f"{side}.sqlite")
        shutil.copy2(wdir / f"{side}.sqlite.accepted", without_wal_dir / f"{side}.sqlite.accepted")
        rep_lost_wal = run_json("inspect", without_wal_dir / f"{side}.sqlite", cut1_ckpt, *lineage_args(cut1))
        assert rep_lost_wal["witness"]["status"] == "witness_ahead_of_store", rep_lost_wal
        assert rep_lost_wal["relation"] == "divergent", rep_lost_wal
        assert "witness_inconsistent" in {u["kind"] for u in rep_lost_wal["uncertainties"]}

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
            assert not shm_file.exists()
        finally:
            chmod_writable(wdir)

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

    # 7. Bounded in-flight unsettled Core pair events + privacy (no tokens/commands) + mid-scan cancellation + rating pub.
    inflight_profile = root / "core-inflight"
    shutil.copytree(profile, inflight_profile)
    inflight_dir = gen_dir(inflight_profile, gen)
    remove_peer(inflight_dir, "history")
    pending_listens = [f"listen_0000000000000000000000009{i}" for i in range(4)]
    secret_cmd_marker = "SECRET-RAW-COMMAND-IDENTIFIER-999"
    con = sqlite3.connect(str(inflight_dir / "core.sqlite"))
    try:
        con.execute("PRAGMA foreign_keys=ON")
        base_seq = con.execute("SELECT COALESCE(max(seq),0) FROM ops_pair_event").fetchone()[0]
        cur_frontier = con.execute("SELECT frontier FROM core_meta WHERE singleton=1").fetchone()[0]
        obs_blob = encode_minimal_mixed_observation(pending_listens)
        for i in range(1, 6):
            row_obs = obs_blob if i == 1 else encode_minimal_mixed_observation([pending_listens[0]])
            con.execute(
                "INSERT INTO ops_pair_event(seq,token,command_id,request,effect,core_frontier,core_changed,state) "
                "VALUES(?,?,?,?,?,?,0,0)",
                (base_seq + i, f"inflight-tok-{i}", f"{secret_cmd_marker}-{i}",
                 row_obs, b"\xa0", cur_frontier),
            )
        con.execute("INSERT INTO ops_stamp(token) VALUES('unacked-stamp-token-secret')")
        listener_id = con.execute("SELECT listener_id FROM core_meta WHERE singleton=1").fetchone()[0]
        con.execute("INSERT INTO identity(public_id,required_kind) VALUES('edit_00000000000000000000000001','edit')")
        file_rid = con.execute("SELECT rid FROM identity WHERE public_id=?", ("file_00000000000000000000000001",)).fetchone()[0]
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
    rep_inf = run_json(
        "inspect", inflight_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2),
        "--max-pending", "2", "--max-pending-listens", "2",
    )
    assert rep_inf["relation"] == "ahead_of_cut", rep_inf
    assert rep_inf["witness"]["status"] == "unacknowledged_commits", rep_inf
    assert rep_inf["pair"]["admitted"] == int(cut2["pair_frontier"]) + 5
    assert rep_inf["pair"]["settled"] == int(cut2["pair_frontier"])
    inf = rep_inf["in_flight"]
    assert inf["pending_pair_event_count"] == 5 and inf["pending_pair_events_truncated"] is True
    assert inf["max_pending_pair_events"] == 2 and inf["max_pending_listens_per_event"] == 2
    assert len(inf["pending_pair_events"]) == 2
    ev = inf["pending_pair_events"][0]
    assert "command_id" not in ev and ev["has_mixed_observation"]
    assert ev["pending_history_records"] == 4 and ev["pending_listen_count"] == 4
    assert ev["pending_listen_ids_truncated"] is True and ev["pending_listen_ids"] == pending_listens[:2]
    assert inf["unsettled_rating_publications"] == 1
    uncert = {u["kind"]: u["detail"] for u in rep_inf["uncertainties"]}
    assert {"in_flight_pair_work", "unacknowledged_local_commits", "unsettled_rating_publication"} <= set(uncert)
    assert "5 unsettled" in uncert["in_flight_pair_work"]

    # Even with --max-pending 0, exact count, uncertainty, and ahead_of_cut relation MUST be preserved,
    # and private tokens / raw command IDs MUST NOT appear anywhere in CLI output!
    if ctl is not None:
        cli_zero_raw = run_ctl(
            "checkpoint", "survivor", ckpt_dir, *lineage_args(cut2),
            inflight_dir / "core.sqlite", "--max-pending", "0", "--max-changes", "0",
            env=no_profile_env(),
        )
        assert secret_cmd_marker not in cli_zero_raw, "Raw command ID leaked into CLI output"
        assert "unacked-stamp-token-secret" not in cli_zero_raw, "Stamp token leaked into CLI output"
        for token in read_witness_tokens(inflight_dir / "core.sqlite.accepted"):
            assert token not in cli_zero_raw, "Witness token leaked into CLI output"
        cli_zero = json.loads(cli_zero_raw)
        assert cli_zero["relation"] == "ahead_of_cut", cli_zero
        assert cli_zero["in_flight"]["pending_pair_event_count"] == 5
        assert cli_zero["in_flight"]["pending_pair_events_truncated"] is True
        assert cli_zero["in_flight"]["pending_pair_events"] == []
        assert any(u["kind"] == "in_flight_pair_work" and "5 unsettled" in u["detail"]
                   for u in cli_zero["uncertainties"])
    assert snapshot_tree(inflight_dir) == before_inf

    # Mid-scan cancellation check (cancel callback triggers inside scan after initial checks).
    run("inspect", inflight_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2),
        "--cancel-after", "3", status=2, contains="cancelled:")

    # 7b. Malformed pending mixed-observation payloads must produce Divergent
    # regardless of --max-pending (caps 0, 1, and 2), keep divergence examples
    # bounded when many pending rows are malformed, and respect cancellation at cap 0.
    for case_name, rows_spec in (
        ("malformed-first", [(b"\xff\xfe\xfd", True), (encode_minimal_mixed_observation([pending_listens[0]]), False)]),
        ("malformed-second", [(encode_minimal_mixed_observation([pending_listens[0]]), False), (b"\xff\xfe\xfd", True)]),
    ):
        bad_pending_prof = root / f"core-bad-pending-{case_name}"
        shutil.copytree(profile, bad_pending_prof)
        bad_pending_dir = gen_dir(bad_pending_prof, gen)
        remove_peer(bad_pending_dir, "history")
        con = sqlite3.connect(str(bad_pending_dir / "core.sqlite"))
        try:
            con.execute("PRAGMA foreign_keys=ON")
            base_seq = con.execute("SELECT COALESCE(max(seq),0) FROM ops_pair_event").fetchone()[0]
            cur_frontier = con.execute("SELECT frontier FROM core_meta WHERE singleton=1").fetchone()[0]
            bad_seq = None
            for idx, (payload, is_bad) in enumerate(rows_spec, start=1):
                seq = base_seq + idx
                if is_bad:
                    bad_seq = seq
                con.execute(
                    "INSERT INTO ops_pair_event(seq,token,command_id,request,effect,core_frontier,core_changed,state) "
                    "VALUES(?,?,?,?,?,?,0,0)",
                    (seq, f"bad-pending-tok-{idx}", f"bad-pending-cmd-{idx}", payload, b"\xa0", cur_frontier),
                )
            con.commit()
        finally:
            con.close()
        assert bad_seq is not None
        expected_reason = f"Pending Core pair event {bad_seq} carries a malformed mixed-observation payload"
        before_bad_pending = snapshot_tree(bad_pending_dir)
        for cap in (0, 1, 2):
            rep_bad = run_json(
                "inspect", bad_pending_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2),
                "--max-pending", str(cap),
            )
            assert rep_bad["relation"] == "divergent", (case_name, cap, rep_bad)
            assert expected_reason in rep_bad["divergence_reasons"], (case_name, cap, rep_bad["divergence_reasons"])
            assert rep_bad["in_flight"]["pending_pair_event_count"] == 2
            assert len(rep_bad["in_flight"]["pending_pair_events"]) == cap
            assert rep_bad["in_flight"]["pending_pair_events_truncated"] is (cap < 2)
            if ctl is not None and cap in (0, 1):
                cli_bad = run_ctl_json(
                    "checkpoint", "survivor", ckpt_dir, *lineage_args(cut2),
                    bad_pending_dir / "core.sqlite", "--max-pending", str(cap),
                    env=no_profile_env(),
                )
                assert cli_bad == rep_bad, (case_name, cap, cli_bad, rep_bad)
        run("inspect", bad_pending_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2),
            "--max-pending", "0", "--cancel-after", "3", status=2, contains="cancelled:")
        assert snapshot_tree(bad_pending_dir) == before_bad_pending

    many_bad_prof = root / "core-many-bad-pending"
    shutil.copytree(profile, many_bad_prof)
    many_bad_dir = gen_dir(many_bad_prof, gen)
    remove_peer(many_bad_dir, "history")
    con = sqlite3.connect(str(many_bad_dir / "core.sqlite"))
    try:
        con.execute("PRAGMA foreign_keys=ON")
        base_seq = con.execute("SELECT COALESCE(max(seq),0) FROM ops_pair_event").fetchone()[0]
        cur_frontier = con.execute("SELECT frontier FROM core_meta WHERE singleton=1").fetchone()[0]
        for idx in range(1, 13):
            con.execute(
                "INSERT INTO ops_pair_event(seq,token,command_id,request,effect,core_frontier,core_changed,state) "
                "VALUES(?,?,?,?,?,?,0,0)",
                (base_seq + idx, f"many-bad-tok-{idx}", f"many-bad-cmd-{idx}", b"\xff\xfe\xfd", b"\xa0", cur_frontier),
            )
        con.commit()
    finally:
        con.close()
    for cap in (0, 1):
        rep_many = run_json(
            "inspect", many_bad_dir / "core.sqlite", ckpt_dir, *lineage_args(cut2),
            "--max-pending", str(cap),
        )
        assert rep_many["relation"] == "divergent", (cap, rep_many)
        malformed_reasons = [r for r in rep_many["divergence_reasons"] if "malformed mixed-observation" in r]
        assert len(malformed_reasons) == 9, (cap, malformed_reasons)
        assert any("Additional 4 pending Core pair event(s)" in r for r in malformed_reasons), malformed_reasons
        assert rep_many["in_flight"]["pending_pair_event_count"] == 12
        assert len(rep_many["in_flight"]["pending_pair_events"]) == cap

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
    # Muzaiten lease same-process, external SQLite writer, AND same-process raw SQLite lock preservation!).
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
                if ctl is not None:
                    run_ctl("checkpoint", "survivor", ckpt_dir, *lineage_args(cut2),
                            live_dir / store_file, "--scratch", scratch_check,
                            status=4, contains="active writer", env=no_profile_env())
            assert list(scratch_check.iterdir()) == []
            assert snapshot_tree(live_dir) == before_live
        finally:
            writer.stdin.write(b"\n")
            writer.stdin.flush()
            writer.communicate(timeout=15)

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
            if ctl is not None:
                run_ctl("checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                        no_lock_dir / "core.sqlite", "--scratch", scratch_check,
                        status=4, env=no_profile_env())
            assert list(scratch_check.iterdir()) == []
        finally:
            ext_writer.stdin.write(b"\n")
            ext_writer.stdin.flush()
            ext_writer.communicate(timeout=15)

    # Same-process raw SQLite writer & reader without .lock:
    # 1) Raw writer in caller's own process is refused with Busy AND retains its POSIX lock!
    # 2) Raw rollback-mode reader in caller's own process succeeds AND retains its POSIX SHARED lock!
    rb_lock_dir = root / "rollback-lock-check"
    rb_lock_dir.mkdir(mode=0o700)
    shutil.copy2(core_at_cut_dir / "core.sqlite", rb_lock_dir / "core.sqlite")
    shutil.copy2(core_at_cut_dir / "core.sqlite.accepted", rb_lock_dir / "core.sqlite.accepted")
    con = sqlite3.connect(rb_lock_dir / "core.sqlite")
    try:
        assert con.execute("PRAGMA journal_mode=DELETE").fetchone() == ("delete",)
    finally:
        con.close()
    for mode, expected_line, probe_sql in (
        ("writer", b"busy_locked\n", "BEGIN IMMEDIATE"),
        ("reader", b"ok_locked\n", "BEGIN EXCLUSIVE"),
    ):
        with subprocess.Popen(
            [str(caller), "self-raw-sqlite-lock", mode, str(rb_lock_dir / "core.sqlite"),
             str(cut1_ckpt), *lineage_args(cut1), str(scratch_check)],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        ) as holder:
            try:
                ready = select.select([holder.stdout], [], [], 15)[0]
                line = holder.stdout.readline() if ready else b""
                assert line == expected_line, (mode, line, holder.stderr.read())
                assert list(scratch_check.iterdir()) == []
                # Confirm the caller process's POSIX lock on core.sqlite is STILL intact!
                probe = sqlite3.connect(rb_lock_dir / "core.sqlite", timeout=0.05)
                try:
                    locked = False
                    try:
                        probe.execute(probe_sql)
                    except sqlite3.OperationalError as err:
                        locked = "locked" in str(err).lower()
                    assert locked, f"Same-process raw SQLite {mode} POSIX lock was dropped by inspectSurvivor!"
                finally:
                    probe.close()
            finally:
                try:
                    holder.stdin.write(b"\n")
                    holder.stdin.flush()
                except BrokenPipeError:
                    pass
                holder.communicate(timeout=15)

    # 9b. Explicit --lease pointing at the standard <store>.lock sidecar must
    # deduplicate by opened device/inode so a closed store succeeds while a
    # genuinely held sidecar still refuses with Busy and symlinks stay unsafe.
    sidecar_dir = root / "sidecar-lease-check"
    sidecar_dir.mkdir(mode=0o700)
    shutil.copy2(core_at_cut_dir / "core.sqlite", sidecar_dir / "core.sqlite")
    shutil.copy2(core_at_cut_dir / "core.sqlite.accepted", sidecar_dir / "core.sqlite.accepted")
    sidecar_lock = sidecar_dir / "core.sqlite.lock"
    sidecar_lock.write_bytes(b"")
    sidecar_lock.chmod(0o600)
    before_sidecar = snapshot_tree(sidecar_dir)

    for lease_arg in (str(sidecar_lock), str(sidecar_dir) + "/./core.sqlite.lock"):
        rep_sidecar = run_json(
            "inspect", sidecar_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
            "--expect", "core", "--lease", lease_arg, "--scratch", scratch_check,
        )
        assert rep_sidecar["relation"] == "at_cut" and rep_sidecar["changes"] == [], rep_sidecar
        if ctl is not None:
            cli_sidecar = run_ctl_json(
                "checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                sidecar_dir / "core.sqlite", "--expect", "core", "--lease", lease_arg,
                "--scratch", scratch_check, env=no_profile_env(),
            )
            assert cli_sidecar == rep_sidecar
    assert list(scratch_check.iterdir()) == []
    assert snapshot_tree(sidecar_dir) == before_sidecar

    with open(sidecar_lock, "rb") as held_sidecar:
        fcntl.flock(held_sidecar.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        try:
            for extra in (("--lease", str(sidecar_lock)), ()):
                run("inspect", sidecar_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
                    *extra, "--scratch", scratch_check, status=2, contains="busy:")
                if ctl is not None:
                    run_ctl("checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                            sidecar_dir / "core.sqlite", *extra, "--scratch", scratch_check,
                            status=4, contains="active writer", env=no_profile_env())
            assert list(scratch_check.iterdir()) == []
        finally:
            fcntl.flock(held_sidecar.fileno(), fcntl.LOCK_UN)

    sym_lease = sidecar_dir / "alias.lock"
    sym_lease.symlink_to(sidecar_lock)
    run("inspect", sidecar_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
        "--lease", sym_lease, status=2, contains="unsafe_path:")
    sym_lease.unlink()
    assert snapshot_tree(sidecar_dir) == before_sidecar

    # 10. Refusal paths, CLI exit codes (1, 3, 4, 130), and source preservation on every exit.
    before_refusal = snapshot_tree(core_at_cut_dir)
    run("inspect", core_at_cut_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
        "--expect", "history", status=2, contains="wrong_application:")
    run("inspect", core_at_cut_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
        "--cancel", status=2, contains="cancelled:")
    run("inspect", core_at_cut_dir / "core.sqlite", cut1_ckpt, *lineage_args(cut1),
        "--scratch-bytes", "65536", status=2, contains="resource_refused:")
    if ctl is not None:
        # Exit 1: wrong --expect store, bad digest, unknown option.
        run_ctl("checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                core_at_cut_dir / "core.sqlite", "--expect", "history",
                status=1, env=no_profile_env())
        bad_lineage = [*lineage_args(cut1)[:-1], "0" * 63]
        run_ctl("checkpoint", "survivor", cut1_ckpt, *bad_lineage,
                core_at_cut_dir / "core.sqlite", status=1, contains="64 lowercase hexadecimal",
                env=no_profile_env())
        run_ctl("checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                core_at_cut_dir / "core.sqlite", "--unknown-flag",
                status=1, contains="Invalid checkpoint survivor option", env=no_profile_env())
        # Exit 3: RESOURCE-REFUSED when exceeding explicit output cap.
        run_ctl("checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                core_at_cut_dir / "core.sqlite", "--max-changes", "65537",
                status=3, contains="RESOURCE-REFUSED", env=no_profile_env())
        run_ctl("checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                core_at_cut_dir / "core.sqlite", "--max-pending", "4097",
                status=3, contains="RESOURCE-REFUSED", env=no_profile_env())
        # Exit 130: real SIGINT delivered when CLI installs and unblocks signal cancellation.
        def queue_sigint():
            signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGINT})
            os.kill(os.getpid(), signal.SIGINT)
        run_ctl("checkpoint", "survivor", cut1_ckpt, *lineage_args(cut1),
                core_at_cut_dir / "core.sqlite", "--scratch", scratch_check,
                status=130, contains="cancelled", env=no_profile_env(), preexec_fn=queue_sigint)
        assert list(scratch_check.iterdir()) == []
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
    for pos in range(4096, min(len(raw_bytes), 8192)):
        raw_bytes[pos] ^= 0xFF
    corrupt_db.write_bytes(bytes(raw_bytes))
    corrupt_db.chmod(0o600)
    before_corrupt = snapshot_tree(corrupt_dir)
    run("inspect", corrupt_db, cut1_ckpt, *lineage_args(cut1), status=2)
    assert snapshot_tree(corrupt_dir) == before_corrupt

    # 11. Survivor inspection checks active private formers, protected historical
    # section contexts, incomplete archive manifests, and private-former extension
    # projection parity against fresh cuts.
    if ctl is not None and codec is not None:
        def make_id(prefix: str, n: int) -> str:
            return f"{prefix}_{n:026d}"

        s_playlist = make_id("playlist", 701)
        s_occ_12 = make_id("occurrence", 12)
        s_occ_11 = make_id("occurrence", 11)
        s_occ_77 = make_id("occurrence", 77)
        s_ver_30 = make_id("version", 30)
        s_ver_31 = make_id("version", 31)
        s_rev_30 = make_id("revision", 30)
        s_rev_31 = make_id("revision", 31)
        s_rev_77 = make_id("revision", 77)
        s_ep_1 = make_id("episode", 1)
        s_ep_2 = make_id("episode", 2)
        s_prop_30 = make_id("proposal", 30)
        s_ext_occ = make_id("ext", 31)
        s_src_a = {"locator": "https://example.invalid/source-a"}
        s_rec = {"recording": {"id": RECORDING_A, "title": "Survivor Track"}}

        s_full_sec = {
            "kind": "playlist",
            "playlist": s_playlist,
            "revision": s_rev_31,
            "name": "Survivor playlist",
            "history": "full",
            "sources": [s_src_a],
        }
        s_thin_sec = {k: v for k, v in s_full_sec.items() if k != "history"}
        s_full_rows = [
            {"occurrence": {"id": s_occ_12, "recording": RECORDING_A, "status": "resolved",
                            "display": {"title": "Track 12"}, "source": {"source": 0, "row": "r-1"}}},
            {"former": {"id": s_occ_11, "recording": RECORDING_A, "status": "resolved",
                        "display": {"title": "Track 11"}, "source": {"source": 0, "row": "r-2"}}},
            {"version": {"id": s_ver_30, "sources": [0], "observed": [0, 1]}},
            {"version": {"id": s_ver_31, "sources": [0], "after_revision": 0, "observed": [0]}},
            {"revision": {"id": s_rev_30, "cause": "first-source-version", "order": [0, 1], "version": 0}},
            {"revision": {"id": s_rev_31, "cause": "remove", "order": [[0, 1]], "occurrence": 1}},
            {"trace": {"occurrence": 0, "episodes": [{"id": s_ep_1, "version": 0}]}},
            {"trace": {"occurrence": 1, "episodes": [{"id": s_ep_2, "version": 0, "closed": 1}]}},
            {"baseline": {"order": [0, 1]}},
            {"proposal": {"id": s_prop_30, "version": 1, "base": 0,
                          "changes": [{"kind": "absence", "occurrence": 1}]}},
        ]
        s_occ77_row = {"occurrence": {"id": s_occ_77, "recording": RECORDING_A, "status": "resolved",
                                      "display": {"title": "Track 77"}, "source": {"source": 0, "row": "r-77"}}}

        def write_mlb(tag: str, num: int, section: dict, contents=(), parents=(), shared=()):
            path = root / f"{tag}.mlb"
            gen_id = make_id("generation", num)
            head = {
                "format": "mlb",
                "version": 1,
                "draft": 6,
                "profile": "private",
                "generation": gen_id,
                "origin": ACTOR_ORIGIN,
                "created_at": num * 100,
                "coverage": {"current_state": "complete", "causal_history": "partial"},
                "inventory": {"listeners": [], "histories": [], "playlists": [s_playlist], "collections": []},
            }
            if parents:
                head["base"] = {"generation": parents[-1][2], "sha256": {"$bytes": parents[-1][1]}}
            rows = [{"header": head}, *shared, {"section": section}, *contents]
            raw = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rows).encode()
            digest = run("encode-mlb", path, input_bytes=raw).strip()
            return path, digest, gen_id

        def imp_mlb(env, *chain):
            base_args = [arg for p, _, _ in chain[:-1] for arg in ("--base", str(p))]
            return run_ctl_json("--json", "import", str(chain[-1][0]), *base_args, env=env)

        # 11a. Missing listen-referenced active private former reports divergent.
        pf_prof = root / "surv-private-former"
        pf_gen = run("mint").strip()
        run_json("init", pf_prof, pf_gen)
        pf_env = selected_env(pf_prof, pf_gen)
        pf_a = write_mlb("pf-a", 710, s_thin_sec, [s_full_rows[0]], shared=[s_rec])
        pf_b = write_mlb("pf-b", 711, dict(s_thin_sec, revision=s_rev_77, base_revision=s_rev_31),
                         [s_occ77_row], parents=[pf_a])
        assert imp_mlb(pf_env, pf_a)["playlists"] == 1
        run_json("listen-occ", pf_prof, pf_gen, s_occ_12)
        assert imp_mlb(pf_env, pf_a, pf_b)["playlists"] == 1
        pf_ckpt = root / "surv-pf-ckpt"
        pf_ckpt.mkdir(mode=0o700)
        pf_cut = run_json("checkpoint", pf_prof, pf_gen, pf_ckpt, "advance")

        pf_exact = root / "surv-pf-exact"
        shutil.copytree(gen_dir(pf_prof, pf_gen), pf_exact)
        remove_peer(pf_exact, "history")
        rep_pf_exact = run_json("inspect", pf_exact / "core.sqlite", pf_ckpt, *lineage_args(pf_cut))
        assert rep_pf_exact["relation"] == "at_cut" and rep_pf_exact["changes"] == [], rep_pf_exact

        pf_missing = root / "surv-pf-missing"
        shutil.copytree(pf_exact, pf_missing)
        con = sqlite3.connect(pf_missing / "core.sqlite")
        try:
            with con:
                con.execute("DELETE FROM occurrence WHERE occurrence_rid=(SELECT rid FROM identity WHERE public_id=?)",
                            (s_occ_12,))
            con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        finally:
            con.close()
        rep_pf_missing = run_json("inspect", pf_missing / "core.sqlite", pf_ckpt, *lineage_args(pf_cut))
        assert rep_pf_missing["relation"] == "divergent", rep_pf_missing
        assert rep_pf_missing["summary"]["missing_from_survivor"] >= 1, rep_pf_missing["summary"]
        assert any(c["category"] == "section" and c["kind"] == "missing_from_survivor"
                   and c["record_type"] == "occurrence" and c["id"] == s_occ_12
                   for c in rep_pf_missing["changes"]), rep_pf_missing["changes"]

        # 11b. Loss of an extension's only historical context reports divergent.
        hs_ext = {"ext": {"kind": "org.example.surv-prop/1", "class": "personal",
                          "about": [s_prop_30], "value": "prop-note"}}
        hs_prof = root / "surv-hist-ctx"
        hs_gen = run("mint").strip()
        run_json("init", hs_prof, hs_gen)
        hs_env = selected_env(hs_prof, hs_gen)
        hs_a = write_mlb("hs-a", 720, s_full_sec, s_full_rows, shared=[s_rec, hs_ext])
        hs_b = write_mlb("hs-b", 721, dict(s_thin_sec, revision=s_rev_77, base_revision=s_rev_31),
                         [s_occ77_row], parents=[hs_a])
        assert imp_mlb(hs_env, hs_a)["playlists"] == 1
        assert imp_mlb(hs_env, hs_a, hs_b)["playlists"] == 1
        hs_ckpt = root / "surv-hs-ckpt"
        hs_ckpt.mkdir(mode=0o700)
        hs_cut = run_json("checkpoint", hs_prof, hs_gen, hs_ckpt, "advance")

        hs_exact = root / "surv-hs-exact"
        shutil.copytree(gen_dir(hs_prof, hs_gen), hs_exact)
        remove_peer(hs_exact, "history")
        rep_hs_exact = run_json("inspect", hs_exact / "core.sqlite", hs_ckpt, *lineage_args(hs_cut))
        assert rep_hs_exact["relation"] == "at_cut" and rep_hs_exact["changes"] == [], rep_hs_exact

        hs_lost = root / "surv-hs-lost"
        shutil.copytree(hs_exact, hs_lost)
        con = sqlite3.connect(hs_lost / "core.sqlite")
        try:
            with con:
                con.execute("DELETE FROM ops_portable_inert WHERE lower(hex(digest))=?", (hs_a[1],))
            con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        finally:
            con.close()
        rep_hs_lost = run_json("inspect", hs_lost / "core.sqlite", hs_ckpt, *lineage_args(hs_cut))
        assert rep_hs_lost["relation"] == "divergent", rep_hs_lost
        assert rep_hs_lost["summary"]["missing_from_survivor"] >= 1, rep_hs_lost["summary"]
        assert any(c["record_type"] == "historical-section" and c["kind"] == "missing_from_survivor"
                   and c["id"].startswith(hs_a[1] + "#")
                   for c in rep_hs_lost["changes"]), rep_hs_lost["changes"]

        # 11c. Incomplete section archive manifest (count 1 -> 2) is refused with
        # recovery_required before reporting any relation.
        im_prof = root / "surv-incomplete-manifest"
        im_gen = run("mint").strip()
        run_json("init", im_prof, im_gen)
        im_env = selected_env(im_prof, im_gen)
        im_a = write_mlb("im-a", 730, s_thin_sec, [s_full_rows[0]], shared=[s_rec])
        im_ret = write_mlb("im-ret", 731, {
            "kind": "playlist", "playlist": s_playlist, "revision": s_rev_31,
            "base_revision": s_rev_31, "retired": True, "name": "Retired",
        }, parents=[im_a])
        assert imp_mlb(im_env, im_a, im_ret)["playlists"] == 1
        im_ckpt = root / "surv-im-ckpt"
        im_ckpt.mkdir(mode=0o700)
        im_cut = run_json("checkpoint", im_prof, im_gen, im_ckpt, "advance")
        im_ns = im_ckpt / f"{im_cut['installation']}_{im_cut['core_origin']}_{im_cut['history_origin']}"
        im_seg = im_ns / f"{im_cut['tip']['generation']}.mlb"
        im_dumped = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(im_seg), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        im_rewritten = []
        bumped = False
        for row in im_dumped:
            if "trailer" in row:
                continue
            if "ext" in row and row["ext"]["kind"] == "org.muzaiten.recovery-section-archive/1":
                assert row["ext"]["value"]["count"] == 1, row
                row["ext"]["value"]["count"] = 2
                bumped = True
            im_rewritten.append(row)
        assert bumped
        im_raw = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in im_rewritten).encode()
        im_new_sha = run("encode-mlb", im_seg, input_bytes=im_raw).strip()
        im_old_sha = im_cut["tip"]["sha256"]
        im_manifest = im_ns / "current.cbor"
        im_manifest.write_bytes(im_manifest.read_bytes().replace(bytes.fromhex(im_old_sha), bytes.fromhex(im_new_sha)))
        im_cut["tip"]["sha256"] = im_new_sha
        im_cut["segments"][-1]["sha256"] = im_new_sha

        im_surv = root / "surv-im-core"
        shutil.copytree(gen_dir(im_prof, im_gen), im_surv)
        remove_peer(im_surv, "history")
        run("inspect", im_surv / "core.sqlite", im_ckpt, *lineage_args(im_cut),
            status=2, contains="recovery_required:")
        run_ctl("checkpoint", "survivor", im_ckpt, *lineage_args(im_cut),
                im_surv / "core.sqlite", status=1, contains="incomplete", env=no_profile_env())

        # 11d. Unchanged Core with a portable extension targeting a retained
        # private former reports at_cut with zero spurious extension holdings.
        pe_exts = sorted(
            [
                {"ext": {"id": s_ext_occ, "kind": "org.example.lin-occ/1", "class": "personal",
                         "about": [s_occ_12], "value": "occ-note"}},
                {"ext": {"kind": "org.example.lin-ext/1", "class": "personal",
                         "about": [s_ext_occ], "value": "ext-note"}},
                {"ext": {"kind": "org.example.lin-former/1", "class": "personal",
                         "about": [s_occ_11], "value": "former-note"}},
                {"ext": {"kind": "org.example.lin-ep/1", "class": "personal",
                         "about": [s_ep_1], "value": "ep-note"}},
                {"ext": {"kind": "org.example.lin-prop/1", "class": "personal",
                         "about": [s_prop_30], "value": "prop-note"}},
                {"ext": {"kind": "org.example.lin-rev/1", "class": "personal",
                         "about": [s_rev_30], "value": "rev-note"}},
                {"ext": {"kind": "org.example.lin-ver/1", "class": "personal",
                         "about": [s_ver_30], "value": "ver-note"}},
            ],
            key=lambda row: row["ext"]["kind"],
        )
        pe_prof = root / "surv-private-former-ext"
        pe_gen = run("mint").strip()
        run_json("init", pe_prof, pe_gen)
        pe_env = selected_env(pe_prof, pe_gen)
        pe_a = write_mlb("pe-a", 740, s_full_sec, s_full_rows, shared=[s_rec, *pe_exts])
        pe_b = write_mlb("pe-b", 741, dict(s_thin_sec, revision=s_rev_77, base_revision=s_rev_31),
                         [s_full_rows[0]], parents=[pe_a])
        assert imp_mlb(pe_env, pe_a)["playlists"] == 1
        assert imp_mlb(pe_env, pe_a, pe_b)["playlists"] == 1
        pe_ckpt = root / "surv-pe-ckpt"
        pe_ckpt.mkdir(mode=0o700)
        pe_cut = run_json("checkpoint", pe_prof, pe_gen, pe_ckpt, "advance")
        pe_surv = root / "surv-pe-core"
        shutil.copytree(gen_dir(pe_prof, pe_gen), pe_surv)
        remove_peer(pe_surv, "history")
        rep_pe = run_json("inspect", pe_surv / "core.sqlite", pe_ckpt, *lineage_args(pe_cut))
        assert rep_pe["relation"] == "at_cut" and rep_pe["changes"] == [], rep_pe
        cli_pe = run_ctl_json("checkpoint", "survivor", pe_ckpt, *lineage_args(pe_cut),
                              pe_surv / "core.sqlite", env=no_profile_env())
        assert cli_pe == rep_pe

        # 11e. Survivor inspection refuses a correctly hashed retired archive
        # with a hole in its current occurrence positions (0 -> 4) before
        # reporting any relation, even when a synthetic Core has the same hole.
        hole_prof = root / "surv-hole-archive"
        hole_gen = run("mint").strip()
        run_json("init", hole_prof, hole_gen)
        hole_env = selected_env(hole_prof, hole_gen)
        hole_a = write_mlb("hole-a", 750, s_thin_sec, [s_full_rows[0]], shared=[s_rec])
        hole_ret = write_mlb("hole-ret", 751, {
            "kind": "playlist", "playlist": s_playlist, "revision": s_rev_31,
            "base_revision": s_rev_31, "retired": True, "name": "Retired",
        }, parents=[hole_a])
        assert imp_mlb(hole_env, hole_a, hole_ret)["playlists"] == 1
        hole_ckpt = root / "surv-hole-ckpt"
        hole_ckpt.mkdir(mode=0o700)
        hole_cut = run_json("checkpoint", hole_prof, hole_gen, hole_ckpt, "advance")
        hole_ns = hole_ckpt / f"{hole_cut['installation']}_{hole_cut['core_origin']}_{hole_cut['history_origin']}"
        hole_seg = hole_ns / f"{hole_cut['tip']['generation']}.mlb"
        hole_dumped = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(hole_seg), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        hole_occ_bytes = None
        for row in hole_dumped:
            if "ext" in row and row["ext"]["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                val = row["ext"]["value"]
                assert val["record"] == "occurrence" and val["sequence"] == 0, val
                hole_occ_bytes = bytes.fromhex(val["body"]["$bytes"])
        assert hole_occ_bytes is not None
        hole_entry_cbor = encode_cbor_array([
            encode_cbor_text("occurrence"),
            encode_cbor_int(4),
            encode_cbor_bytes(hole_occ_bytes),
        ])
        hole_new_snap = hashlib.sha256(
            b"org.muzaiten.recovery-section-archive/1" + hole_entry_cbor
        ).hexdigest()
        hole_rewritten = []
        for row in hole_dumped:
            if "trailer" in row:
                continue
            if "ext" in row and row["ext"]["kind"] == "org.muzaiten.recovery-section-archive/1":
                row["ext"]["value"]["snapshot"] = hole_new_snap
            elif "ext" in row and row["ext"]["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                row["ext"]["value"]["sequence"] = 4
                row["ext"]["value"]["snapshot"] = hole_new_snap
            hole_rewritten.append(row)
        hole_raw = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in hole_rewritten).encode()
        hole_new_sha = run("encode-mlb", hole_seg, input_bytes=hole_raw).strip()
        hole_old_sha = hole_cut["tip"]["sha256"]
        hole_manifest = hole_ns / "current.cbor"
        hole_manifest.write_bytes(hole_manifest.read_bytes().replace(
            bytes.fromhex(hole_old_sha), bytes.fromhex(hole_new_sha)))
        hole_cut["tip"]["sha256"] = hole_new_sha
        hole_cut["segments"][-1]["sha256"] = hole_new_sha

        hole_surv_orig = root / "surv-hole-orig"
        shutil.copytree(gen_dir(hole_prof, hole_gen), hole_surv_orig)
        remove_peer(hole_surv_orig, "history")
        run("inspect", hole_surv_orig / "core.sqlite", hole_ckpt, *lineage_args(hole_cut),
            status=2, contains="Non-contiguous playlist occurrence positions")
        run_ctl("checkpoint", "survivor", hole_ckpt, *lineage_args(hole_cut),
                hole_surv_orig / "core.sqlite", status=1, contains="Non-contiguous", env=no_profile_env())

        hole_surv_same = root / "surv-hole-same"
        shutil.copytree(hole_surv_orig, hole_surv_same)
        con = sqlite3.connect(hole_surv_same / "core.sqlite")
        try:
            with con:
                con.execute("UPDATE occurrence SET place=4 WHERE current=1")
            con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        finally:
            con.close()
        run("inspect", hole_surv_same / "core.sqlite", hole_ckpt, *lineage_args(hole_cut),
            status=2, contains="Non-contiguous playlist occurrence positions")

        # 11f. Pre-manifest legacy chain retiring a playlist with current 12 and
        # then reactivating it with only current 77 reports at_cut at both cuts.
        leg_prof = root / "surv-legacy-reactivate"
        leg_gen = run("mint").strip()
        run_json("init", leg_prof, leg_gen)
        leg_env = selected_env(leg_prof, leg_gen)
        leg_a = write_mlb("leg-a", 760, s_thin_sec, [s_full_rows[0]], shared=[s_rec])
        leg_ret = write_mlb("leg-ret", 761, {
            "kind": "playlist", "playlist": s_playlist, "revision": s_rev_31,
            "base_revision": s_rev_31, "retired": True, "name": "Retired",
        }, parents=[leg_a])
        leg_react = write_mlb("leg-react", 762, dict(s_thin_sec, revision=s_rev_77, base_revision=s_rev_31),
                              [s_occ77_row], parents=[leg_a, leg_ret])
        assert imp_mlb(leg_env, leg_a, leg_ret)["playlists"] == 1
        leg_ckpt = root / "surv-leg-ckpt"
        leg_ckpt.mkdir(mode=0o700)
        leg_cut1 = run_json("checkpoint", leg_prof, leg_gen, leg_ckpt, "advance")
        leg_core1 = root / "surv-leg-core1"
        shutil.copytree(gen_dir(leg_prof, leg_gen), leg_core1)
        remove_peer(leg_core1, "history")

        assert imp_mlb(leg_env, leg_a, leg_ret, leg_react)["playlists"] == 1
        leg_cut2 = run_json("checkpoint", leg_prof, leg_gen, leg_ckpt, "advance")
        leg_core2 = root / "surv-leg-core2"
        shutil.copytree(gen_dir(leg_prof, leg_gen), leg_core2)
        remove_peer(leg_core2, "history")

        leg_ns = leg_ckpt / f"{leg_cut2['installation']}_{leg_cut2['core_origin']}_{leg_cut2['history_origin']}"
        seg1_path = leg_ns / f"{leg_cut2['segments'][0]['generation']}.mlb"
        seg2_path = leg_ns / f"{leg_cut2['segments'][1]['generation']}.mlb"
        seg1_rows = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(seg1_path), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        seg2_rows = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(seg2_path), "--base", str(seg1_path), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]

        def strip_legacy_rows(rows):
            out = []
            for row in rows:
                if "trailer" in row:
                    continue
                if "ext" in row:
                    ext = row["ext"]
                    if ext["kind"] == "org.muzaiten.recovery-section-archive/1":
                        continue
                    if ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                        ext = json.loads(json.dumps(ext))
                        ext["value"].pop("snapshot", None)
                        row = {"ext": ext}
                out.append(row)
            return out

        seg1_stripped = strip_legacy_rows(seg1_rows)
        seg1_new_sha = run("encode-mlb", seg1_path, input_bytes="".join(
            json.dumps(r, separators=(",", ":")) + "\n" for r in seg1_stripped).encode()).strip()
        seg2_stripped = strip_legacy_rows(seg2_rows)
        seg2_stripped[0]["header"]["base"]["sha256"] = {"$bytes": seg1_new_sha}
        seg2_new_sha = run("encode-mlb", seg2_path, input_bytes="".join(
            json.dumps(r, separators=(",", ":")) + "\n" for r in seg2_stripped).encode()).strip()
        leg_manifest = leg_ns / "current.cbor"
        raw_leg_manifest = leg_manifest.read_bytes()
        raw_leg_manifest = raw_leg_manifest.replace(
            bytes.fromhex(leg_cut2["segments"][0]["sha256"]), bytes.fromhex(seg1_new_sha))
        raw_leg_manifest = raw_leg_manifest.replace(
            bytes.fromhex(leg_cut2["segments"][1]["sha256"]), bytes.fromhex(seg2_new_sha))
        leg_manifest.write_bytes(raw_leg_manifest)
        leg_cut1["tip"]["sha256"] = seg1_new_sha
        leg_cut1["segments"][0]["sha256"] = seg1_new_sha
        leg_cut2["segments"][0]["sha256"] = seg1_new_sha
        leg_cut2["segments"][1]["sha256"] = seg2_new_sha
        leg_cut2["tip"]["sha256"] = seg2_new_sha

        rep_leg1 = run_json("inspect", leg_core1 / "core.sqlite", leg_ckpt, *lineage_args(leg_cut1), "--accept-prefix")
        assert rep_leg1["relation"] == "at_cut" and rep_leg1["changes"] == [], rep_leg1
        rep_leg2 = run_json("inspect", leg_core2 / "core.sqlite", leg_ckpt, *lineage_args(leg_cut2))
        assert rep_leg2["relation"] == "at_cut" and rep_leg2["changes"] == [], rep_leg2
        leg_restored_root = root / "surv-leg-restored"
        leg_restored = run_json("restore", leg_ckpt, *lineage_args(leg_cut2), leg_restored_root, "restore-leg-1")
        with sqlite3.connect(gen_dir(leg_restored_root, leg_restored["installation"]) / "core.sqlite") as rdb:
            rows_occ = rdb.execute(
                "SELECT i.public_id, o.current, o.place FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid"
            ).fetchall()
            assert rows_occ == [(s_occ_77, 1, 0)], rows_occ

        # 11g. Retiring an unrelated playlist after a fresh cut does not make
        # pre-cut portable extensions already protected as passages appear newly added.
        s_playlist_2 = make_id("playlist", 702)
        s_rev_81 = make_id("revision", 81)
        s_occ_81 = make_id("occurrence", 81)
        s_other_sec = {
            "kind": "playlist",
            "playlist": s_playlist_2,
            "revision": s_rev_81,
            "name": "Unrelated playlist",
            "sources": [s_src_a],
        }
        s_other_occ = {"occurrence": {"id": s_occ_81, "recording": RECORDING_A, "status": "resolved",
                                      "display": {"title": "Other 81"}, "source": {"source": 0, "row": "r-81"}}}

        def write_mlb_for(tag: str, num: int, pl_id: str, section: dict, contents=(), parents=(), shared=()):
            path = root / f"{tag}.mlb"
            gen_id = make_id("generation", num)
            head = {
                "format": "mlb",
                "version": 1,
                "draft": 6,
                "profile": "private",
                "generation": gen_id,
                "origin": ACTOR_ORIGIN,
                "created_at": num * 100,
                "coverage": {"current_state": "complete", "causal_history": "partial"},
                "inventory": {"listeners": [], "histories": [], "playlists": [pl_id], "collections": []},
            }
            if parents:
                head["base"] = {"generation": parents[-1][2], "sha256": {"$bytes": parents[-1][1]}}
            rows = [{"header": head}, *shared, {"section": section}, *contents]
            raw = "".join(json.dumps(r, separators=(",", ":")) + "\n" for r in rows).encode()
            digest = run("encode-mlb", path, input_bytes=raw).strip()
            return path, digest, gen_id

        ue_prof = root / "surv-unrelated-edit"
        ue_gen = run("mint").strip()
        run_json("init", ue_prof, ue_gen)
        ue_env = selected_env(ue_prof, ue_gen)
        ue_other_a = write_mlb_for("ue-other-a", 770, s_playlist_2, s_other_sec, [s_other_occ], shared=[s_rec])
        ue_other_ret = write_mlb_for("ue-other-ret", 771, s_playlist_2, {
            "kind": "playlist", "playlist": s_playlist_2, "revision": s_rev_81,
            "base_revision": s_rev_81, "retired": True, "name": "Unrelated retired",
        }, parents=[ue_other_a])
        assert imp_mlb(ue_env, pe_a)["playlists"] == 1
        assert imp_mlb(ue_env, pe_a, pe_b)["playlists"] == 1
        assert imp_mlb(ue_env, ue_other_a)["playlists"] == 1
        ue_ckpt = root / "surv-ue-ckpt"
        ue_ckpt.mkdir(mode=0o700)
        ue_cut = run_json("checkpoint", ue_prof, ue_gen, ue_ckpt, "advance")

        ue_at_cut = root / "surv-ue-at-cut"
        shutil.copytree(gen_dir(ue_prof, ue_gen), ue_at_cut)
        remove_peer(ue_at_cut, "history")
        rep_ue_cut = run_json("inspect", ue_at_cut / "core.sqlite", ue_ckpt, *lineage_args(ue_cut))
        assert rep_ue_cut["relation"] == "at_cut" and rep_ue_cut["changes"] == [], rep_ue_cut

        assert imp_mlb(ue_env, ue_other_a, ue_other_ret)["playlists"] == 1
        ue_after = root / "surv-ue-after"
        shutil.copytree(gen_dir(ue_prof, ue_gen), ue_after)
        remove_peer(ue_after, "history")
        rep_ue_after = run_json("inspect", ue_after / "core.sqlite", ue_ckpt, *lineage_args(ue_cut))
        assert rep_ue_after["relation"] == "ahead_of_cut", rep_ue_after
        assert any(c["category"] == "section" and c["id"] == s_playlist_2 for c in rep_ue_after["changes"]), rep_ue_after["changes"]
        ext_changes = [c for c in rep_ue_after["changes"] if c["category"] == "holding" and c["record_type"] == "ext"]
        assert ext_changes == [], ext_changes

        # 11h. Promoting a listened legacy private former into a standard former
        # in a subsequent full-history section reports at_cut with zero changes
        # across both cuts of a pre-manifest legacy chain.
        s_src_b = {"locator": "https://example.invalid/source-b"}
        s_rev_09 = make_id("revision", 9)
        s_rev_10 = make_id("revision", 10)
        s_occ_11_cur_b = {"occurrence": {"id": s_occ_11, "recording": RECORDING_A, "status": "resolved",
                                         "display": {"title": "Track 11"}, "source": {"source": 0, "row": "r-2"}}}
        lp_prof = root / "surv-legacy-promote"
        lp_gen = run("mint").strip()
        run_json("init", lp_prof, lp_gen)
        lp_env = selected_env(lp_prof, lp_gen)
        lp_a = write_mlb("lp-a", 780, dict(s_thin_sec, revision=s_rev_09, sources=[s_src_b]),
                         [s_occ_11_cur_b], shared=[s_rec])
        lp_b = write_mlb("lp-b", 781, dict(s_thin_sec, revision=s_rev_10, base_revision=s_rev_09, sources=[s_src_a]),
                         [s_full_rows[0]], parents=[lp_a])
        lp_c = write_mlb("lp-c", 782, dict(s_full_sec, base_revision=s_rev_10),
                         s_full_rows, parents=[lp_a, lp_b])
        assert imp_mlb(lp_env, lp_a)["playlists"] == 1
        run_json("listen-occ", lp_prof, lp_gen, s_occ_11)
        assert imp_mlb(lp_env, lp_a, lp_b)["playlists"] == 1
        lp_ckpt = root / "surv-lp-ckpt"
        lp_ckpt.mkdir(mode=0o700)
        lp_cut1 = run_json("checkpoint", lp_prof, lp_gen, lp_ckpt, "advance")
        lp_core1 = root / "surv-lp-core1"
        shutil.copytree(gen_dir(lp_prof, lp_gen), lp_core1)
        remove_peer(lp_core1, "history")

        assert imp_mlb(lp_env, lp_a, lp_b, lp_c)["playlists"] == 1
        lp_cut2 = run_json("checkpoint", lp_prof, lp_gen, lp_ckpt, "advance")
        lp_core2 = root / "surv-lp-core2"
        shutil.copytree(gen_dir(lp_prof, lp_gen), lp_core2)
        remove_peer(lp_core2, "history")

        lp_ns = lp_ckpt / f"{lp_cut2['installation']}_{lp_cut2['core_origin']}_{lp_cut2['history_origin']}"
        lp_seg1_path = lp_ns / f"{lp_cut2['segments'][0]['generation']}.mlb"
        lp_seg2_path = lp_ns / f"{lp_cut2['segments'][1]['generation']}.mlb"
        lp_seg1_rows = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(lp_seg1_path), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        lp_seg2_rows = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(lp_seg2_path), "--base", str(lp_seg1_path), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        lp_seg1_stripped = strip_legacy_rows(lp_seg1_rows)
        lp_seg1_sha = run("encode-mlb", lp_seg1_path, input_bytes="".join(
            json.dumps(r, separators=(",", ":")) + "\n" for r in lp_seg1_stripped).encode()).strip()
        lp_seg2_stripped = strip_legacy_rows(lp_seg2_rows)
        lp_seg2_stripped[0]["header"]["base"]["sha256"] = {"$bytes": lp_seg1_sha}
        lp_seg2_sha = run("encode-mlb", lp_seg2_path, input_bytes="".join(
            json.dumps(r, separators=(",", ":")) + "\n" for r in lp_seg2_stripped).encode()).strip()
        lp_manifest = lp_ns / "current.cbor"
        lp_raw_manifest = lp_manifest.read_bytes()
        lp_raw_manifest = lp_raw_manifest.replace(
            bytes.fromhex(lp_cut2["segments"][0]["sha256"]), bytes.fromhex(lp_seg1_sha))
        lp_raw_manifest = lp_raw_manifest.replace(
            bytes.fromhex(lp_cut2["segments"][1]["sha256"]), bytes.fromhex(lp_seg2_sha))
        lp_manifest.write_bytes(lp_raw_manifest)
        lp_cut1["tip"]["sha256"] = lp_seg1_sha
        lp_cut1["segments"][0]["sha256"] = lp_seg1_sha
        lp_cut2["segments"][0]["sha256"] = lp_seg1_sha
        lp_cut2["segments"][1]["sha256"] = lp_seg2_sha
        lp_cut2["tip"]["sha256"] = lp_seg2_sha

        rep_lp1 = run_json("inspect", lp_core1 / "core.sqlite", lp_ckpt, *lineage_args(lp_cut1), "--accept-prefix")
        assert rep_lp1["relation"] == "at_cut" and rep_lp1["changes"] == [], rep_lp1
        rep_lp2 = run_json("inspect", lp_core2 / "core.sqlite", lp_ckpt, *lineage_args(lp_cut2))
        assert rep_lp2["relation"] == "at_cut" and rep_lp2["changes"] == [], rep_lp2
        cli_lp2 = run_ctl_json("checkpoint", "survivor", lp_ckpt, *lineage_args(lp_cut2),
                               lp_core2 / "core.sqlite", env=no_profile_env())
        assert cli_lp2 == rep_lp2

        # 11i. Removing all eleven historical envelopes defining a proposal
        # passage's sole target is refused with recovery_required against both
        # an intact Core and a broken Core lacking the same historical context.
        mp_ckpt = root / "surv-mp-ckpt"
        shutil.copytree(hs_ckpt, mp_ckpt, symlinks=True)
        mp_cut = json.loads(json.dumps(hs_cut))
        mp_ns = mp_ckpt / f"{mp_cut['installation']}_{mp_cut['core_origin']}_{mp_cut['history_origin']}"
        mp_seg = mp_ns / f"{mp_cut['tip']['generation']}.mlb"
        mp_dumped = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(mp_seg), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        mp_stripped = []
        mp_removed = 0
        for row in mp_dumped:
            if "trailer" in row:
                continue
            if "ext" in row and row["ext"]["kind"] == "org.muzaiten.recovery-historical-section/1":
                mp_removed += 1
                continue
            mp_stripped.append(row)
        assert mp_removed == 11, mp_removed
        mp_new_sha = run("encode-mlb", mp_seg, input_bytes="".join(
            json.dumps(r, separators=(",", ":")) + "\n" for r in mp_stripped).encode()).strip()
        mp_old_sha = mp_cut["tip"]["sha256"]
        mp_manifest = mp_ns / "current.cbor"
        mp_manifest.write_bytes(mp_manifest.read_bytes().replace(
            bytes.fromhex(mp_old_sha), bytes.fromhex(mp_new_sha)))
        mp_cut["tip"]["sha256"] = mp_new_sha
        mp_cut["segments"][-1]["sha256"] = mp_new_sha

        for label, core_copy in (("intact", hs_exact), ("broken", hs_lost)):
            run("inspect", core_copy / "core.sqlite", mp_ckpt, *lineage_args(mp_cut),
                status=2, contains="recovery_required:")
            run_ctl("checkpoint", "survivor", mp_ckpt, *lineage_args(mp_cut),
                    core_copy / "core.sqlite", status=1, contains="absent from the checkpoint",
                    env=no_profile_env())

        # 11j. A two-segment legacy chain with one current occurrence (12), two
        # former occurrences (11 and 13), and nine controls followed by a
        # rowless legacy retirement preserves every former and inspects at_cut.
        s_occ_13 = make_id("occurrence", 13)
        s_rev_32 = make_id("revision", 32)
        s_ep_3 = make_id("episode", 3)
        mf_sec = dict(s_full_sec, revision=s_rev_32)
        mf_rows = [
            {"occurrence": {"id": s_occ_12, "recording": RECORDING_A, "status": "resolved",
                            "display": {"title": "Track 12"}, "source": {"source": 0, "row": "r-12"}}},
            {"former": {"id": s_occ_11, "recording": RECORDING_A, "status": "resolved",
                        "display": {"title": "Track 11"}, "source": {"source": 0, "row": "r-11"}}},
            {"former": {"id": s_occ_13, "recording": RECORDING_A, "status": "resolved",
                        "display": {"title": "Track 13"}, "source": {"source": 0, "row": "r-13"}}},
            {"version": {"id": s_ver_30, "sources": [0], "observed": [0, 1, 2]}},
            {"version": {"id": s_ver_31, "sources": [0], "after_revision": 1, "observed": [0]}},
            {"revision": {"id": s_rev_30, "cause": "first-source-version", "order": [0, 1, 2], "version": 0}},
            {"revision": {"id": s_rev_31, "cause": "remove", "order": [[0, 1], [2, 1]], "occurrence": 1}},
            {"revision": {"id": s_rev_32, "cause": "remove", "order": [[0, 1]], "occurrence": 2}},
            {"trace": {"occurrence": 0, "episodes": [{"id": s_ep_1, "version": 0}]}},
            {"trace": {"occurrence": 1, "episodes": [{"id": s_ep_2, "version": 0, "closed": 1}]}},
            {"trace": {"occurrence": 2, "episodes": [{"id": s_ep_3, "version": 0, "closed": 2}]}},
            {"baseline": {"order": [0, 1, 2]}},
        ]
        mf_prof = root / "surv-legacy-two-formers"
        mf_gen = run("mint").strip()
        run_json("init", mf_prof, mf_gen)
        mf_env = selected_env(mf_prof, mf_gen)
        mf_a = write_mlb("mf-a", 790, mf_sec, mf_rows, shared=[s_rec])
        mf_ret = write_mlb("mf-ret", 791, {
            "kind": "playlist", "playlist": s_playlist, "revision": s_rev_32,
            "base_revision": s_rev_32, "retired": True, "name": "Retired",
        }, parents=[mf_a])
        assert imp_mlb(mf_env, mf_a)["playlists"] == 1
        mf_ckpt = root / "surv-mf-ckpt"
        mf_ckpt.mkdir(mode=0o700)
        assert run_json("checkpoint", mf_prof, mf_gen, mf_ckpt, "advance")["published"]
        assert imp_mlb(mf_env, mf_a, mf_ret)["playlists"] == 1
        mf_cut2 = run_json("checkpoint", mf_prof, mf_gen, mf_ckpt, "advance")
        assert len(mf_cut2["segments"]) == 2
        mf_ns = mf_ckpt / f"{mf_cut2['installation']}_{mf_cut2['core_origin']}_{mf_cut2['history_origin']}"
        mf_seg1 = mf_ns / f"{mf_cut2['segments'][0]['generation']}.mlb"
        mf_seg2 = mf_ns / f"{mf_cut2['segments'][1]['generation']}.mlb"
        mf_seg2_rows = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(mf_seg2), "--base", str(mf_seg1), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        mf_rowless = [
            row for row in mf_seg2_rows
            if "trailer" not in row
            and not (
                "ext" in row
                and row["ext"]["kind"] in (
                    "org.muzaiten.recovery-section-archive/1",
                    "org.muzaiten.recovery-retired-section-row/1",
                )
            )
        ]
        mf_seg2_sha = run("encode-mlb", mf_seg2, input_bytes="".join(
            json.dumps(r, separators=(",", ":")) + "\n" for r in mf_rowless).encode()).strip()
        mf_manifest = mf_ns / "current.cbor"
        mf_manifest.write_bytes(mf_manifest.read_bytes().replace(
            bytes.fromhex(mf_cut2["segments"][1]["sha256"]), bytes.fromhex(mf_seg2_sha)))
        mf_cut2["segments"][1]["sha256"] = mf_seg2_sha
        mf_cut2["tip"]["sha256"] = mf_seg2_sha

        mf_core = root / "surv-mf-core"
        shutil.copytree(gen_dir(mf_prof, mf_gen), mf_core)
        remove_peer(mf_core, "history")
        rep_mf = run_json("inspect", mf_core / "core.sqlite", mf_ckpt, *lineage_args(mf_cut2))
        assert rep_mf["relation"] == "at_cut" and rep_mf["changes"] == [], rep_mf
        cli_mf = run_ctl_json("checkpoint", "survivor", mf_ckpt, *lineage_args(mf_cut2),
                              mf_core / "core.sqlite", env=no_profile_env())
        assert cli_mf == rep_mf
        mf_restored = root / "surv-mf-restored"
        mf_res = run_json("restore", mf_ckpt, *lineage_args(mf_cut2), mf_restored, "restore-mf-1")
        with sqlite3.connect(gen_dir(mf_restored, mf_res["installation"]) / "core.sqlite") as mdb:
            occ_rows = mdb.execute(
                "SELECT i.public_id, o.current, o.place FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid "
                "ORDER BY o.current DESC, o.place, i.public_id"
            ).fetchall()
            hist_count = mdb.execute("SELECT count(*) FROM playlist_history").fetchone()[0]
            assert occ_rows == [(s_occ_12, 1, 0), (s_occ_11, 0, None), (s_occ_13, 0, None)], occ_rows
            assert hist_count == 9, hist_count

        # 11k. Lone History survivor inspection validates cut integrity just as
        # strictly as lone Core and refuses a cut missing a required passage target.
        hs_hist_only = root / "surv-hs-hist-only"
        shutil.copytree(gen_dir(hs_prof, hs_gen), hs_hist_only)
        remove_peer(hs_hist_only, "core")
        rep_hs_hist = run_json("inspect", hs_hist_only / "history.sqlite", hs_ckpt, *lineage_args(hs_cut))
        assert rep_hs_hist["relation"] == "at_cut" and rep_hs_hist["changes"] == [], rep_hs_hist
        cli_hs_hist = run_ctl_json("checkpoint", "survivor", hs_ckpt, *lineage_args(hs_cut),
                                   hs_hist_only / "history.sqlite", env=no_profile_env())
        assert cli_hs_hist == rep_hs_hist

        run("inspect", hs_hist_only / "history.sqlite", mp_ckpt, *lineage_args(mp_cut),
            status=2, contains="recovery_required:")
        run_ctl("checkpoint", "survivor", mp_ckpt, *lineage_args(mp_cut),
                hs_hist_only / "history.sqlite", status=1, contains="absent from the checkpoint",
                env=no_profile_env())

        # 11l. A two-segment cut whose first segment holds the full-history
        # section defining a referenced proposal and whose second segment
        # supersedes it without explicit historical envelopes inspects at_cut
        # for both lone Core and lone History and restores the proposal twice.
        a7_prof = root / "surv-ancestor-passage"
        a7_gen = run("mint").strip()
        run_json("init", a7_prof, a7_gen)
        a7_env = selected_env(a7_prof, a7_gen)
        assert imp_mlb(a7_env, hs_a)["playlists"] == 1
        a7_ckpt = root / "surv-a7-ckpt"
        a7_ckpt.mkdir(mode=0o700)
        a7_cut1 = run_json("checkpoint", a7_prof, a7_gen, a7_ckpt, "advance")
        assert a7_cut1["published"] and len(a7_cut1["segments"]) == 1

        assert imp_mlb(a7_env, hs_a, hs_b)["playlists"] == 1
        con = sqlite3.connect(gen_dir(a7_prof, a7_gen) / "core.sqlite")
        try:
            with con:
                con.execute("DELETE FROM ops_portable_inert WHERE lower(hex(digest))=?", (hs_a[1],))
            con.execute("PRAGMA wal_checkpoint(TRUNCATE)")
        finally:
            con.close()
        a7_cut2 = run_json("checkpoint", a7_prof, a7_gen, a7_ckpt, "advance")
        assert a7_cut2["published"] and len(a7_cut2["segments"]) == 2
        a7_ns = a7_ckpt / f"{a7_cut2['installation']}_{a7_cut2['core_origin']}_{a7_cut2['history_origin']}"
        a7_seg1 = a7_ns / f"{a7_cut2['segments'][0]['generation']}.mlb"
        a7_seg2 = a7_ns / f"{a7_cut2['segments'][1]['generation']}.mlb"
        a7_seg2_rows = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(a7_seg2), "--base", str(a7_seg1), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        assert not any(
            row.get("ext", {}).get("kind") == "org.muzaiten.recovery-historical-section/1"
            for row in a7_seg2_rows
        ), a7_seg2_rows

        a7_core = root / "surv-a7-core"
        shutil.copytree(gen_dir(a7_prof, a7_gen), a7_core)
        remove_peer(a7_core, "history")
        rep_a7_core = run_json("inspect", a7_core / "core.sqlite", a7_ckpt, *lineage_args(a7_cut2))
        assert rep_a7_core["relation"] == "at_cut" and rep_a7_core["changes"] == [], rep_a7_core
        cli_a7_core = run_ctl_json("checkpoint", "survivor", a7_ckpt, *lineage_args(a7_cut2),
                                   a7_core / "core.sqlite", env=no_profile_env())
        assert cli_a7_core == rep_a7_core

        a7_hist = root / "surv-a7-hist"
        shutil.copytree(gen_dir(a7_prof, a7_gen), a7_hist)
        remove_peer(a7_hist, "core")
        rep_a7_hist = run_json("inspect", a7_hist / "history.sqlite", a7_ckpt, *lineage_args(a7_cut2))
        assert rep_a7_hist["relation"] == "at_cut" and rep_a7_hist["changes"] == [], rep_a7_hist
        cli_a7_hist = run_ctl_json("checkpoint", "survivor", a7_ckpt, *lineage_args(a7_cut2),
                                   a7_hist / "history.sqlite", env=no_profile_env())
        assert cli_a7_hist == rep_a7_hist

        a7_r1 = root / "surv-a7-r1"
        a7_res1 = run_json("restore", a7_ckpt, *lineage_args(a7_cut2), a7_r1, "restore-a7-1")
        a7_rebackup = root / "surv-a7-rebackup"
        a7_rebackup.mkdir(mode=0o700)
        a7_recut = run_json("checkpoint", a7_r1, a7_res1["installation"], a7_rebackup, "advance")
        a7_r2 = root / "surv-a7-r2"
        a7_res2 = run_json("restore", a7_rebackup, *lineage_args(a7_recut), a7_r2, "restore-a7-2")
        for tag, rdir, rgen in (("r1", a7_r1, a7_res1["installation"]), ("r2", a7_r2, a7_res2["installation"])):
            with sqlite3.connect(gen_dir(rdir, rgen) / "core.sqlite") as adb:
                prop_rows = adb.execute(
                    "SELECT body FROM ops_portable_inert WHERE kind='proposal'"
                ).fetchall()
                assert any(s_prop_30.encode() in b for (b,) in prop_rows), (tag, prop_rows)

        # 11m. Removing only former occurrence 11 from the retirement tip of a
        # two-segment pre-manifest chain (keeping current occurrence 12 and all
        # eight controls) reconstructs the partial archive from the active
        # ancestor so unchanged lone Core and lone History inspect at_cut with
        # zero changes and own restore recovers every occurrence and control.
        pr_prof = root / "surv-partial-legacy-ret"
        pr_gen = run("mint").strip()
        run_json("init", pr_prof, pr_gen)
        pr_env = selected_env(pr_prof, pr_gen)
        pr_a = write_mlb("pr-a", 795, s_full_sec, s_full_rows, shared=[s_rec])
        pr_ret = write_mlb("pr-ret", 796, {
            "kind": "playlist", "playlist": s_playlist, "revision": s_rev_31,
            "base_revision": s_rev_31, "retired": True, "name": "Retired",
        }, parents=[pr_a])
        assert imp_mlb(pr_env, pr_a)["playlists"] == 1
        pr_ckpt = root / "surv-pr-ckpt"
        pr_ckpt.mkdir(mode=0o700)
        assert run_json("checkpoint", pr_prof, pr_gen, pr_ckpt, "advance")["published"]
        assert imp_mlb(pr_env, pr_a, pr_ret)["playlists"] == 1
        pr_cut2 = run_json("checkpoint", pr_prof, pr_gen, pr_ckpt, "advance")
        assert len(pr_cut2["segments"]) == 2
        pr_ns = pr_ckpt / f"{pr_cut2['installation']}_{pr_cut2['core_origin']}_{pr_cut2['history_origin']}"
        pr_seg1 = pr_ns / f"{pr_cut2['segments'][0]['generation']}.mlb"
        pr_seg2 = pr_ns / f"{pr_cut2['segments'][1]['generation']}.mlb"
        pr_seg2_rows = [json.loads(line) for line in subprocess.run(
            [str(codec), "dump", str(pr_seg2), "--base", str(pr_seg1), "--profile", "muzaiten"],
            capture_output=True, text=True, check=True, timeout=60,
        ).stdout.splitlines()]
        pr_partial = []
        pr_dropped_former = 0
        for row in pr_seg2_rows:
            if "trailer" in row:
                continue
            ext = row.get("ext")
            if ext and ext["kind"] == "org.muzaiten.recovery-section-archive/1":
                continue
            if ext and ext["kind"] == "org.muzaiten.recovery-retired-section-row/1":
                if ext["value"].get("record") == "former":
                    pr_dropped_former += 1
                    continue
                row = json.loads(json.dumps(row))
                row["ext"]["value"].pop("snapshot", None)
            pr_partial.append(row)
        assert pr_dropped_former == 1, pr_dropped_former
        pr_seg2_sha = run("encode-mlb", pr_seg2, input_bytes="".join(
            json.dumps(r, separators=(",", ":")) + "\n" for r in pr_partial).encode()).strip()
        pr_manifest = pr_ns / "current.cbor"
        pr_manifest.write_bytes(pr_manifest.read_bytes().replace(
            bytes.fromhex(pr_cut2["segments"][1]["sha256"]), bytes.fromhex(pr_seg2_sha)))
        pr_cut2["segments"][1]["sha256"] = pr_seg2_sha
        pr_cut2["tip"]["sha256"] = pr_seg2_sha

        pr_core = root / "surv-pr-core"
        shutil.copytree(gen_dir(pr_prof, pr_gen), pr_core)
        remove_peer(pr_core, "history")
        rep_pr = run_json("inspect", pr_core / "core.sqlite", pr_ckpt, *lineage_args(pr_cut2))
        assert rep_pr["relation"] == "at_cut" and rep_pr["changes"] == [], rep_pr
        cli_pr = run_ctl_json("checkpoint", "survivor", pr_ckpt, *lineage_args(pr_cut2),
                              pr_core / "core.sqlite", env=no_profile_env())
        assert cli_pr == rep_pr

        pr_hist = root / "surv-pr-hist"
        shutil.copytree(gen_dir(pr_prof, pr_gen), pr_hist)
        remove_peer(pr_hist, "core")
        rep_pr_hist = run_json("inspect", pr_hist / "history.sqlite", pr_ckpt, *lineage_args(pr_cut2))
        assert rep_pr_hist["relation"] == "at_cut" and rep_pr_hist["changes"] == [], rep_pr_hist

        pr_restored = root / "surv-pr-restored"
        pr_res = run_json("restore", pr_ckpt, *lineage_args(pr_cut2), pr_restored, "restore-pr-1")
        with sqlite3.connect(gen_dir(pr_restored, pr_res["installation"]) / "core.sqlite") as pdb:
            occ_rows = pdb.execute(
                "SELECT i.public_id, o.current, o.place FROM occurrence o JOIN identity i ON i.rid=o.occurrence_rid "
                "ORDER BY o.current DESC, o.place, i.public_id"
            ).fetchall()
            hist_count = pdb.execute("SELECT count(*) FROM playlist_history").fetchone()[0]
            assert occ_rows == [(s_occ_12, 1, 0), (s_occ_11, 0, None)], occ_rows
            assert hist_count == 8, hist_count

    print("Verified Core and History survivor inspection, CLI route, genre settings, bounded pending work, lock preservation, WAL/journal/witness recovery and refusal preservation")


with TemporaryDirectory(prefix="survivor-") as tmp:
    test_survivor_suite(Path(tmp))
