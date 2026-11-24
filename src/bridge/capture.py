"""Capture a closed set of synthetic legacy stores without opening source SQLite."""

from contextlib import ExitStack, closing
import errno
import fcntl
from hashlib import sha256
import json
import os
import sqlite3
import stat

STORES = {
    "library.sqlite": (19, "SELECT max(version) FROM schema_migrations"),
    "playlists.sqlite": (5, "SELECT max(version) FROM schema_migrations"),
    "history.sqlite": (8, "SELECT value FROM meta WHERE key='schemaVersion'"),
    "state.sqlite": (1, "SELECT value FROM meta WHERE key='schemaVersion'"),
}
MARKER = ".synthetic-legacy-bridge"
PENDING_BYTE = 0x40000000
SHM_LOCK_OFFSET = 120


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def private_directory(path):
    info = path.lstat()
    require(stat.S_ISDIR(info.st_mode) and info.st_uid == os.getuid()
            and info.st_mode & 0o077 == 0, f"unsafe private directory: {path.name}")


def open_file(stack, path, *, writable=False):
    try:
        fd = os.open(path, (os.O_RDWR if writable else os.O_RDONLY) | os.O_NOFOLLOW | os.O_NONBLOCK)
    except PermissionError as error:
        raise ValueError(f"unreadable input: {path.name}") from error
    stream = stack.enter_context(os.fdopen(fd, "rb"))
    info = os.fstat(fd)
    require(stat.S_ISREG(info.st_mode) and info.st_nlink == 1 and info.st_uid == os.getuid()
            and info.st_mode & 0o444, f"unsafe or unreadable input: {path.name}")
    return stream


def lock(stream, start, length, mode=fcntl.LOCK_EX):
    try:
        fcntl.lockf(stream, mode | fcntl.LOCK_NB, length, start)
    except OSError as error:
        if error.errno in (errno.EAGAIN, errno.EACCES):
            raise ValueError("active SQLite writer or checkpoint") from error
        raise


def signature(stream, path):
    info = os.fstat(stream.fileno())
    live = path.lstat()
    require((info.st_dev, info.st_ino) == (live.st_dev, live.st_ino), "source file replaced")
    stream.seek(0)
    return {"sha256": sha256(stream.read()).hexdigest(),
            "bytes": info.st_size, "mtime_ns": info.st_mtime_ns}


def capture(source, copy):
    private_directory(source)
    with ExitStack() as stack:
        marker = open_file(stack, source / MARKER)
        try:
            fcntl.flock(marker, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise ValueError("active synthetic profile owner") from error
        lineage = json.load(marker)["lineage"]
        require(not (source / "muzaiten.lock").exists(), "application instance lock is present")

        # SQLite's unix VFS uses separate locks for rollback and WAL writers.
        # Keep every lock until the last source byte has been checked.
        streams = {}
        for name in STORES:
            main = open_file(stack, source / name, writable=True)
            streams[name] = main
            lock(main, PENDING_BYTE, 2)
            require(main.read(16) == b"SQLite format 3\0", f"invalid SQLite header: {name}")
            main.seek(18)
            wal_mode = main.read(2) == b"\x02\x02"
            shm = source / (name + "-shm")
            wal = source / (name + "-wal")
            require(not os.path.lexists(source / (name + "-journal")), f"rollback journal present: {name}")
            if os.path.lexists(shm):
                require(wal_mode and os.path.lexists(wal), f"inconsistent WAL companions: {name}")
                index = open_file(stack, shm, writable=True)
                lock(index, SHM_LOCK_OFFSET, 3)
                streams[shm.name] = index
                streams[wal.name] = open_file(stack, wal)
            else:
                require(not os.path.lexists(wal), f"WAL without its index: {name}")
                lock(main, PENDING_BYTE + 2, 510)
        streams["observations.json"] = open_file(stack, source / "observations.json")
        directories = [source / "media"]
        while directories:
            directory = directories.pop()
            private_directory(directory)
            for path in sorted(directory.iterdir()):
                if stat.S_ISDIR(path.lstat().st_mode):
                    directories.append(path)
                else:
                    streams[path.relative_to(source).as_posix()] = open_file(stack, path)
        before = {name: signature(stream, source / name) for name, stream in streams.items()}
        require(len({(os.fstat(s.fileno()).st_dev, os.fstat(s.fileno()).st_ino)
                     for s in streams.values()}) == len(streams), "source files overlap")
        copy.mkdir(mode=0o700)
        (copy / "media").mkdir(mode=0o700)
        for name, stream in streams.items():
            if name.endswith("-shm") and "/" not in name:
                continue
            stream.seek(0)
            data = stream.read()
            require(sha256(data).hexdigest() == before[name]["sha256"], "source changed while copying")
            destination = copy / name
            destination.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            destination.write_bytes(data)
        after = {name: signature(stream, source / name) for name, stream in streams.items()}
        require(before == after, "source changed during capture")
    return lineage, before


def open_copies(stack, copy):
    stores = {}
    for name, (expected, query) in STORES.items():
        # Recovery is allowed only on the copies. Fail before any owner could
        # create a missing store or migrate an unsupported store in place.
        db = stack.enter_context(closing(sqlite3.connect((copy / name).as_uri() + "?mode=rw", uri=True)))
        require(db.execute("PRAGMA integrity_check").fetchall() == [("ok",)], f"integrity check failed: {name}")
        require(not db.execute("PRAGMA foreign_key_check").fetchall(), f"invalid foreign keys: {name}")
        row = db.execute(query).fetchone()
        actual = str(row[0]) if row else None
        if name == "library.sqlite" and actual == "18":
            raise ValueError("library schema 18 requires a preparatory release on a separately verified copy")
        playlist_v4 = name == "playlists.sqlite" and actual == "4"
        history_v9 = name == "history.sqlite" and actual == "9"
        require(actual == str(expected) or playlist_v4 or history_v9, f"unsupported schema: {name} {actual}")
        if name == "history.sqlite":
            columns = [row[1] for row in db.execute("PRAGMA table_info(imported_listens)")]
            expected_columns = ["id", "source", "listened_at", "title", "artist", "album",
                                "mb_recording_id", "matched_track_path"]
            if history_v9:
                expected_columns += ["provider_account", "provider_row", "provider_evidence"]
            require(columns == expected_columns, f"unsupported history import layout: {actual}")
        db.row_factory = sqlite3.Row
        stores[name] = db
    return tuple(stores.values())
