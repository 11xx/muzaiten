"""Process-boundary probes for interrupted startup and persistent source groups."""
from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import threading
import time


def until_phase(app, env, phase, sig, settle=0):
    with subprocess.Popen([app], env=dict(env, MUZAITEN_STARTUP_TIMING="1"),
                          stderr=subprocess.PIPE, text=True) as proc:
        deadline = threading.Timer(20, proc.kill)
        deadline.start()
        try:
            phases = []
            for line in proc.stderr:
                if line.startswith("startup "):
                    _, name, _, ok = line.split()
                    phases.append(name)
                    if name == phase:
                        assert ok == "1", line
                        if settle:
                            time.sleep(settle)
                        proc.send_signal(sig)
            assert phase in phases, (phase, phases, proc.wait())
            return proc.wait(), phases
        finally:
            deadline.cancel()
            if proc.poll() is None:
                proc.kill()


def settings(state):
    with closing(sqlite3.connect(state)) as db:
        return {key: (value, updated) for key, value, updated in db.execute("SELECT * FROM settings")}


def queue(core):
    with closing(sqlite3.connect(core)) as db:
        return [db.execute(f"SELECT * FROM {table} ORDER BY 1").fetchall()
                for table in ("ops_queue_doc", "occurrence", "ops_queue_occurrence_hint")]


def ledger_rows(result_tables):
    result = {}
    for file, tables in result_tables.items():
        with closing(sqlite3.connect(file)) as db:
            for table in tables:
                result[table] = db.execute(f"SELECT * FROM {table} ORDER BY 1,2").fetchall()
    return result


def shutdown(app, env, state):
    core = state.parents[2] / "core.sqlite"
    with closing(sqlite3.connect(core)) as db:
        row, = db.execute("""SELECT public_id FROM identity JOIN occurrence ON rid=occurrence_rid
            JOIN ops_queue_doc USING(playlist_rid) WHERE role='current' AND current=1 AND place=1""").fetchone()
    saved = dict(queueIndex=1, trackPath=f"queue-occurrence:{row}", positionMs="98765", state="paused")
    outbox = state.with_name("extensions.sqlite")
    delivery = state.with_name("scrobble-delivery.sqlite")
    result_tables = {}
    pending_listen = "listen_01jkcm27p4e2as0b8h6qr5w1ya"
    outcomes = {}
    for phase in ("metadata_pump_posted", "show_done", "settings_open", "core_writer_open", "history_writer_open"):
        with closing(sqlite3.connect(state)) as db, db:
            db.execute("INSERT OR REPLACE INTO settings VALUES ('playback.state', ?, 1)",
                       (json.dumps(saved, separators=(",", ":"), sort_keys=True),))
        if phase == "show_done":
            payload = json.dumps(dict(session="interrupted", event_seq=1, kind="started")).encode()
            with closing(sqlite3.connect(outbox)) as db, db:
                db.execute("""INSERT INTO sessions(extension_id,session,event_seq,payload,ended)
                              VALUES('offline.fixture','interrupted',1,?,0)""", (payload,))
            result_tables[outbox] = ("sessions", "events", "connections", "session_listens")
            with closing(sqlite3.connect(delivery)) as db, db:
                db.execute("INSERT INTO scrobble_delivery VALUES(?,?,?,?,?,0,0)",
                           (state.parents[2].name, pending_listen, "lastfm", 1000, b'{}'))
            result_tables[delivery] = ("scrobble_delivery", "scrobble_meta")
        before, rows, ledgers = settings(state), queue(core), ledger_rows(result_tables)
        control = phase == "metadata_pump_posted"
        code, phases = until_phase(app, env, phase, signal.SIGTERM, 0.3 if control else 0)
        after = settings(state)
        changes = sorted(k for k in before.keys() | after.keys() if before.get(k) != after.get(k))
        playback = json.loads(after["playback.state"][0])
        ok = code == 0 and playback == saved
        if not control:
            changes.extend(table for table, current in ledger_rows(result_tables).items() if current != ledgers[table])
            ok &= not changes and rows == queue(core) and "queue_restored" not in phases
        outcomes[phase] = dict(ok=ok, exit=code, position=playback["positionMs"], changed=changes)
        print(phase, outcomes[phase], flush=True)
    assert all(result["ok"] for result in outcomes.values()), outcomes
    code, _ = until_phase(app, env, "metadata_pump_posted", signal.SIGTERM, 0.3)
    with closing(sqlite3.connect(outbox)) as db:
        recovered = db.execute("SELECT payload FROM sessions WHERE session='interrupted' AND ended=1").fetchone()
    with closing(sqlite3.connect(delivery)) as db:
        staged = db.execute("SELECT 1 FROM scrobble_delivery WHERE listen_id=?", (pending_listen,)).fetchone()
    outcome = dict(exit=code, outbox_recovered=bool(recovered and json.loads(recovered[0]).get("reason") == "interrupted"),
                   staged_discarded=staged is None)
    print("recovery", outcome, flush=True)
    assert code == 0 and outcome["outbox_recovered"] and outcome["staged_discarded"], outcome
    outcomes["recovery"] = outcome
    return outcomes


def middle_wal(app, env, state, root):
    core = state.parents[2] / "core.sqlite"
    wal = Path(str(core) + "-wal")
    with closing(sqlite3.connect(core)) as db:
        db.execute("PRAGMA wal_autocheckpoint=0")
        version, = db.execute("PRAGMA user_version").fetchone()
        for _ in range(40):
            db.execute(f"PRAGMA user_version={version}")
        assert db.execute("PRAGMA wal_checkpoint(RESTART)").fetchone()[0] == 0
        db.execute(f"PRAGMA user_version={version}")
        code, _ = until_phase(app, env, "source_index_ready", signal.SIGKILL)
        assert code == -signal.SIGKILL
        index, = root.glob("cache/projections/source-index-*.idx")
        group, = db.execute("SELECT canonical FROM ops_source_group LIMIT 1").fetchone()
        assert group.encode() in index.read_bytes()
        # Queue churn leaves the persisted groups identical. Retain the
        # checksummed mapping even when the catalogue revision also advances.
        original = index.stat()
        with db:
            updated = db.execute("UPDATE ops_queue_doc SET saved_at=saved_at+1 WHERE role='current' AND retired=0")
            assert updated.rowcount == 1
            db.execute("UPDATE ops_catalogue_revision SET revision=revision+1 WHERE singleton=1")
        code, phases = until_phase(app, env, "source_index_ready", signal.SIGKILL)
        assert code == -signal.SIGKILL and "source_index_cache_hit" in phases, phases
        assert os.path.samestat(original, index.stat())
        stat = wal.stat()
        before = wal.read_bytes()
        main = core.stat(), hashlib.sha256(core.read_bytes()).digest()
        meta = db.execute("SELECT * FROM core_meta").fetchone()
        count, = db.execute("SELECT count(*) FROM ops_source_group").fetchone()
        with db:
            db.execute("DELETE FROM ops_source_group WHERE canonical=?", (group,))
            db.execute("UPDATE ops_catalogue_revision SET revision=revision+1 WHERE singleton=1")
        os.utime(wal, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        after = wal.read_bytes()
        assert core.stat().st_mtime_ns == main[0].st_mtime_ns and hashlib.sha256(core.read_bytes()).digest() == main[1]
        assert wal.stat().st_mtime_ns == stat.st_mtime_ns and db.execute("SELECT * FROM core_meta").fetchone() == meta
        assert len(before) == len(after) and before[:64] == after[:64] and before[-64:] == after[-64:]
        first_frame_end = 32 + 24 + db.execute("PRAGMA page_size").fetchone()[0]
        assert before[:first_frame_end] == after[:first_frame_end]
        assert before != after and db.execute("SELECT count(*) FROM ops_source_group").fetchone() == (count - 1,)
        code, phases = until_phase(app, env, "source_index_ready", signal.SIGKILL)
        result = dict(exit=code, rows=count - 1, wal_bytes=len(after), cache_hit="source_index_cache_hit" in phases,
                      removed_group_absent=group.encode() not in index.read_bytes())
        print(result, flush=True)
        assert code == -signal.SIGKILL and not result["cache_hit"] and result["removed_group_absent"], result
        # A same-length, same-revision edit can hide in the middle of a reused WAL.
        recording, body = db.execute("""SELECT canonical,body FROM ops_source_group
            WHERE instr(body,cast('/synthetic-media/' AS BLOB))>0 LIMIT 1""").fetchone()
        replacement = body.replace(b"/synthetic-media/", b"/alternate-media/")
        assert len(replacement) == len(body) and body in index.read_bytes()
        unchanged = db.execute("SELECT * FROM ops_catalogue_revision").fetchone()
        with db:
            db.execute("UPDATE ops_source_group SET body=? WHERE canonical=?", (replacement, recording))
        os.utime(wal, ns=(stat.st_atime_ns, stat.st_mtime_ns))
        edited = wal.read_bytes()
        assert len(edited) == len(after) and edited[:64] == after[:64] and edited[-64:] == after[-64:]
        assert db.execute("SELECT * FROM ops_catalogue_revision").fetchone() == unchanged
        code, phases = until_phase(app, env, "source_index_ready", signal.SIGKILL)
        assert code == -signal.SIGKILL and "source_index_cache_miss" in phases, phases
        assert replacement in index.read_bytes()
        return result
