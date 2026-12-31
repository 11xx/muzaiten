#!/usr/bin/env python3
"""Try other layouts of a Core library file and print the size of each.

    core-size-trial.py train CORE_SQLITE DICTIONARY   train the packing dictionary on half of the records
    core-size-trial.py sizes CORE_SQLITE DICTIONARY   apply each layout to a copy and print its size

It works on a copy and leaves the library alone. Needs Python 3.14 for
compression.zstd, and room for two copies in the temporary directory.
"""
from compression import zstd
from pathlib import Path
import random
import shutil
import sqlite3
import sys
import tempfile
import time

LETTERS = "0123456789abcdefghjkmnpqrstvwxyz"
OPTIONS = {zstd.CompressionParameter.checksum_flag: 0, zstd.CompressionParameter.compression_level: 3}


def train(source, target):
    db = sqlite3.connect(f"file:{source}?mode=ro", uri=True)
    pick = random.Random(3)

    def bodies(sql, count):
        found = [bytes(row[0]) for row in db.execute(sql) if row[0]]
        pick.shuffle(found)
        return found[:count]
    samples = (bodies("SELECT body FROM record WHERE rid%2=0", 24000)
               + bodies("SELECT assignments FROM ops_file_capture WHERE file_rid%2=0", 1500)
               + bodies("SELECT subject_evidence FROM ops_file_capture WHERE file_rid%2=0", 1500)
               + bodies("SELECT body FROM ops_source_group", 2500))
    pick.shuffle(samples)
    Path(target).write_bytes(zstd.train_dict(samples, 16 * 1024).dict_content)


def short_id(text):
    """A text id as its kind and 16 bytes."""
    kind, _, digits = text.rpartition("_")
    if any(digit not in LETTERS for digit in digits):
        return text
    value = 0
    for digit in digits:
        value = value * 32 + LETTERS.index(digit)
    return kind[:1].encode() + (value & (1 << 128) - 1).to_bytes(16, "big")


RECORDS = ["UPDATE record SET body=pack(body)"]
CAPTURES = ["UPDATE ops_file_capture SET assignments=pack(assignments),subject_evidence=pack(subject_evidence)"]
GROUPS = ["UPDATE ops_source_group SET body=pack(body)", "UPDATE ops_pair_event SET effect=pack(effect)"]
MATCHING = [
    "CREATE TABLE work(id INTEGER PRIMARY KEY,scope INT,subject TEXT,pending INT,reason TEXT)",
    "INSERT INTO work SELECT row_number() OVER (),scope='file',subject,pending,nullif(reason,'pending') FROM ops_binding_work",
    "CREATE UNIQUE INDEX work_subject ON work(subject,scope)",
    "CREATE INDEX work_pending ON work(scope,pending,subject) WHERE pending IN (1,2)",
    "CREATE TABLE tag(file INT,work INT,evidence INT,PRIMARY KEY(work,file)) WITHOUT ROWID",
    """INSERT OR IGNORE INTO tag SELECT t.file_rid,w.id,i.rid FROM ops_binding_tag_value t
       JOIN work w ON w.subject=t.claim AND w.scope=1 JOIN identity i ON i.public_id=t.evidence""",
    "CREATE INDEX tag_file ON tag(file)", "DROP TABLE ops_binding_tag_value", "DROP TABLE ops_binding_work"]
IDS = ["CREATE TABLE short(rid INTEGER PRIMARY KEY,id BLOB)",
       "INSERT INTO short SELECT rid,short_id(public_id) FROM identity ORDER BY rid",
       "CREATE UNIQUE INDEX short_id_index ON short(id)", "DROP TABLE identity"]
LAYOUTS = {
    "rewritten without gaps": [],
    "records packed": RECORDS,
    "records and captures packed": RECORDS + CAPTURES,
    "those, source groups and undo steps packed": RECORDS + CAPTURES + GROUPS,
    "matching tables by number": MATCHING,
    "ids as 17 bytes": IDS,
    "everything above": RECORDS + CAPTURES + GROUPS + MATCHING + IDS,
}


def sizes(source, dictionary):
    words = zstd.ZstdDict(Path(dictionary).read_bytes())

    def pack(body):
        if body is None or len(body) < 48:
            return body
        packed = b"\x01" + zstd.compress(body, options=OPTIONS, zstd_dict=words)[4:]
        return packed if len(packed) < len(body) else body
    with tempfile.TemporaryDirectory() as folder:
        copy, trial = Path(folder) / "copy", Path(folder) / "trial"
        with sqlite3.connect(f"file:{source}?mode=ro", uri=True) as db, sqlite3.connect(copy) as target:
            db.backup(target)
        target.close()
        whole = copy.stat().st_size
        print(f"{whole / 1e6:8.1f} MB  as it is")
        for name, statements in LAYOUTS.items():
            shutil.copy(copy, trial)
            db = sqlite3.connect(trial)
            db.create_function("pack", 1, pack)
            db.create_function("short_id", 1, short_id)
            db.execute("PRAGMA synchronous=OFF")
            for trigger, in db.execute("SELECT name FROM sqlite_master WHERE type='trigger'").fetchall():
                db.execute(f"DROP TRIGGER {trigger}")
            begin = time.monotonic()
            for statement in statements:
                db.execute(statement)
            db.commit()
            changed = time.monotonic()
            db.execute("VACUUM")
            db.close()
            size = trial.stat().st_size
            print(f"{size / 1e6:8.1f} MB  {name}, {100 - 100 * size / whole:.0f}% less, "
                  f"change {changed - begin:.1f} s, rewrite {time.monotonic() - changed:.1f} s", flush=True)


if len(sys.argv) != 4 or sys.argv[1] not in ("train", "sizes"):
    sys.exit(__doc__)
{"train": train, "sizes": sizes}[sys.argv[1]](*sys.argv[2:])
