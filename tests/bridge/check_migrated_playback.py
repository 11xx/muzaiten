"""Adopt a native queue and verify dispatch against an independently scanned file."""

from datetime import datetime, timezone
import json
import os
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_cutover import LegacyCutover, prep


def use_real_media(case):
    media = case.data / "media"
    path = media / "02.mp3"
    stamp = path.stat()
    while int(time.time()) <= int(stamp.st_ctime):
        time.sleep(0.025)
    scanned_at = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%S")
    original = prep.legacy_fixture.track(2)
    with prep.connect(case.library) as db, db:
        # The native scan reads actual metadata. The cut retains a successful legacy row
        # with an independently recorded timestamp and the pre-existing clear revision.
        db.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
        db.execute("UPDATE tracks SET path=?,parent_dir=?,file_size=?,file_mtime=?,scanned_at=?,"
                   "metadata_scanned=1,duration_ms=NULL WHERE path=?",
                   (str(path), str(media), stamp.st_size, int(stamp.st_mtime), scanned_at, original))
        db.execute("UPDATE user_track_flags SET track_path=? WHERE track_path=?", (str(path), original))
    with prep.connect(case.history) as db, db:
        db.execute("UPDATE rating_events SET track_path=? WHERE track_path=?",
                   (path.as_uri(), prep.legacy_fixture.uri(2)))
        db.execute("UPDATE listens SET path=? WHERE id=7", (str(path),))
    with prep.connect(case.data / "playlists.sqlite") as db, db:
        db.execute("UPDATE playlist_items SET track_path=? WHERE track_path=?", (str(path), original))
    with prep.connect(case.state / "state.sqlite") as db, db:
        for key in ("queue.state", "queue.snapshots"):
            (value,) = db.execute("SELECT value FROM settings WHERE key=?", (key,)).fetchone()
            changed = value.replace(original, str(path))
            json.loads(changed)
            db.execute("UPDATE settings SET value=? WHERE key=?", (changed, key))
    return path, stamp


def run_case():
    caller = Path(sys.argv[1]).resolve()

    def exercise(case, phase):
        env = dict(case.selected(), MUZAITEN_BRIDGE_PLAYBACK_FIXTURE=str(case.root),
                   MUZAITEN_BRIDGE_PLAYBACK_PHASE=phase)
        case.run_cli(caller, env=env)

    with LegacyCutover().fixture() as case:
        path, stamp = use_real_media(case)
        prepared = case.prepare("migrated-playback")
        selected = case.cutover("confirm")
        assert selected["selected"] == prepared["generation"], selected

        exercise(case, "scan")
        exercise(case, "play")

        # Model an already adopted store created before playback witnesses were retained.
        generation = case.data / "generations" / prepared["generation"]
        witness = generation / "bridge-runtime/state/.legacy-playback.sqlite"
        witness.rename(case.workspace / "initial-playback-proof.sqlite")
        exercise(case, "blocked")
        assert case.cutover("confirm")["replayed"]
        exercise(case, "play")

        # Keep the original pathname, byte length, and exact mtime. The fresh scan must
        # finish, but the substituted inode must remain unavailable to the old occurrence.
        replacement = path.with_name("replacement.mp3")
        changed = bytearray(path.read_bytes())
        changed[len(changed) // 2] ^= 1
        replacement.write_bytes(changed)
        os.utime(replacement, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        replacement.replace(path)
        assert path.stat().st_ino != stamp.st_ino
        exercise(case, "scan")
        exercise(case, "blocked")
        witness.rename(case.workspace / "replayed-playback-proof.sqlite")
        assert case.cutover("confirm")["replayed"]
        exercise(case, "blocked")

    with LegacyCutover().fixture() as case:
        use_real_media(case)
        case.prepare("saved-migrated-playback")
        case.cutover("confirm")
        exercise(case, "scan")
        exercise(case, "saved")


if __name__ == "__main__":
    run_case()
