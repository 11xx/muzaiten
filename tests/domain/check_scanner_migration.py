"""Upgrade a genuine witnessed schema-9 pair with a stale source projection."""

from contextlib import closing
from pathlib import Path
import os
import re
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory


def current_core_schema_version():
    header = Path(__file__).resolve().parents[2] / "src/domain/CoreSchema.h"
    constants = {}
    for line in header.read_text().splitlines():
        match = re.match(r"\s*inline\s+constexpr\s+int\s+(\w+)\s*=\s*(\w+)\s*;", line)
        if not match:
            continue
        name, value = match.groups()
        try:
            constants[name] = int(value, 0)
        except ValueError:
            constants[name] = constants[value]
    return constants["schemaVersion"]


def core_state(file, version, root):
    with closing(sqlite3.connect(file.as_uri() + "?mode=ro", uri=True)) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (version,)
        assert not db.execute("PRAGMA foreign_key_check").fetchall()
        root_id, succeeded = db.execute(
            "SELECT root,succeeded FROM ops_file_root JOIN ops_file_scan_result USING(root) WHERE absolute_path=?",
            (root,),
        ).fetchone()
        assert succeeded == 0
        if version == 9:
            locator = (root + "/a.flac").encode()
            # Schema 9 stores [locator, true], even after definitive root loss.
            address = bytes([0x82, 0x78, len(locator)]) + locator + bytes([0xF5])
            assert db.execute("SELECT count(*) FROM ops_source_group WHERE instr(body,?)>0", (address,)).fetchone() == (1,)
        else:
            failed = db.execute("SELECT root FROM ops_file_scan_result WHERE succeeded=0 ORDER BY root").fetchall()
            assert (root_id,) in failed
            assert db.execute("SELECT root FROM ops_file_root_unavailable ORDER BY root").fetchall() == failed
            assert db.execute("SELECT count(*) FROM ops_file_slot_assertion").fetchone() == (0,)

        preserved = (
            "core_meta", "identity", "principal_trust", "record", "link", "link_head", "ops_command",
            "ops_file_root", "ops_file_placement", "ops_file_scan_result", "ops_file_capture", "ops_file_failure",
        )
        db.text_factory = bytes
        return {table: sorted(db.execute(f'SELECT * FROM "{table}"'), key=repr) for table in preserved}


def check(caller, fixture, profile):
    with tarfile.open(fixture, "r:gz") as archived:
        generation = archived.extractfile("generation.txt").read().decode().strip()
        root = archived.extractfile("root.txt").read().decode().strip()
        stores = profile / "data" / "generations" / generation
        stores.mkdir(parents=True, mode=0o700)
        for name in ("core.sqlite", "history.sqlite", "core.sqlite.accepted", "history.sqlite.accepted"):
            target = stores / name
            target.write_bytes(archived.extractfile(name).read())
            target.chmod(0o600)

    core = stores / "core.sqlite"
    original = core_state(core, 9, root)
    original_bytes = core.read_bytes()
    witnesses = [file.read_bytes() for file in sorted(stores.glob("*.accepted"))]
    refused = subprocess.run(
        [caller, "--migrate", str(profile), generation],
        env=os.environ | {"MZT_TEST_DENY_SOURCE_COMMIT": "1"},
        capture_output=True, text=True, timeout=30,
    )
    assert refused.returncode == 1 and "not authorized" in refused.stderr, refused
    assert core_state(core, 9, root) == original and core.read_bytes() == original_bytes
    assert [file.read_bytes() for file in sorted(stores.glob("*.accepted"))] == witnesses
    target_version = current_core_schema_version()
    for phase in ("upgrade", "reopen"):
        completed = subprocess.run(
            [caller, "--scanner-migration", str(profile), generation, root, phase],
            capture_output=True, text=True, timeout=30,
        )
        assert completed.returncode == 0, (phase, completed.stdout, completed.stderr)
        assert core_state(core, target_version, root) == original
        assert [file.read_bytes() for file in sorted(stores.glob("*.accepted"))] == witnesses
    print("Full schema-9 scanner snapshot, stale eligibility and legacy slot support verified")


with TemporaryDirectory(prefix="mzt-scanner-migration-") as scratch:
    check(sys.argv[1], Path(__file__).with_name("fixtures") / "scanner-v9.tar.gz", Path(scratch))
