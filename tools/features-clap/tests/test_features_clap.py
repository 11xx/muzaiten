from __future__ import annotations

import hashlib
import io
import json
import os
import shutil
import threading
import sqlite3
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from types import SimpleNamespace
from typing import Sequence

import pytest

from muzaiten_features_clap import cli, db
from muzaiten_features_clap.cli import main
from muzaiten_features_clap import model
from muzaiten_features_clap import install
from muzaiten_features_clap.model import (
    ARTIFACT_FORMAT_VERSION,
    AUDIO_MODEL_FILENAME,
    FEATURE_REVISION,
    MANIFEST_FILENAME,
    MODEL_NAME,
    MODEL_SHA256,
    MODEL_VERSION,
    OnnxClapEmbedder,
    TEXT_MODEL_FILENAME,
    TOKENIZER_FILENAME,
    _decode_audio_command,
    artifact_status,
    checkpoint_status,
    download_checkpoint,
    window_offsets_ms,
    file_sha256,
    inference_thread_count,
    prepare_waveform,
    probe_device,
    resolve_device,
)
from muzaiten_features_clap.ops import neighbors, query_embedding, scan, status


def test_failed_model_install_restores_previous_directory(tmp_path, monkeypatch):
    target = tmp_path / "installed"
    staging = tmp_path / "staged"
    target.mkdir()
    staging.mkdir()
    (target / "model").write_text("previous")
    (staging / "model").write_text("replacement")
    replace = install.os.replace

    def fail_publication(source, destination):
        if source == staging:
            raise OSError("publication failed")
        return replace(source, destination)

    monkeypatch.setattr(install.os, "replace", fail_publication)
    with pytest.raises(OSError, match="publication failed"):
        install.install_directory(staging, target)
    assert (target / "model").read_text() == "previous"
    assert not list(tmp_path.glob(".installed-backup-*"))


@dataclass
class FakeEmbedder:
    vectors: dict[Path, tuple[float, ...]]
    text_vectors: dict[str, tuple[float, ...]] = field(default_factory=dict)
    model: str = "fake-clap"
    version: str = "fixture"
    dimension: int = 2
    calls: list[Path] = field(default_factory=list)
    batches: list[list[Path]] = field(default_factory=list)
    duration_batches: list[list[int | None]] = field(default_factory=list)

    def embed_audio_paths(
        self,
        paths: Sequence[Path],
        durations_ms: Sequence[int | None] | None = None,
    ) -> Sequence[Sequence[float]]:
        batch = list(paths)
        self.calls.extend(batch)
        self.batches.append(batch)
        self.duration_batches.append(
            list(durations_ms) if durations_ms is not None else [None] * len(batch)
        )
        return [self.vectors[path] for path in batch]

    def embed_audio_path(self, path: Path) -> Sequence[float]:
        self.calls.append(path)
        return self.vectors[path]

    def embed_text(self, text: str) -> Sequence[float]:
        return self.text_vectors[text]


class FailingSecondBatchEmbedder(FakeEmbedder):
    def embed_audio_paths(
        self,
        paths: Sequence[Path],
        durations_ms: Sequence[int | None] | None = None,
    ) -> Sequence[Sequence[float]]:
        if self.batches:
            raise RuntimeError("fixture batch failure")
        return super().embed_audio_paths(paths, durations_ms)


class NormalizingFakeEmbedder(FakeEmbedder):
    def embed_audio_paths(
        self,
        paths: Sequence[Path],
        durations_ms: Sequence[int | None] | None = None,
    ) -> Sequence[Sequence[float]]:
        return [db.normalize_vector(vector) for vector in super().embed_audio_paths(paths, durations_ms)]


@dataclass
class SplitFakeEmbedder(FakeEmbedder):
    decode_batches: list[list[Path]] = field(default_factory=list)
    inference_batches: list[list[Path]] = field(default_factory=list)
    second_decode_started: threading.Event = field(default_factory=threading.Event)
    release_second_decode: threading.Event = field(default_factory=threading.Event)

    def decode_audio_paths(
        self,
        paths: Sequence[Path],
        durations_ms: Sequence[int | None] | None = None,
    ) -> Sequence[object]:
        batch = list(paths)
        self.decode_batches.append(batch)
        if len(self.decode_batches) == 2:
            self.second_decode_started.set()
            assert self.release_second_decode.wait(timeout=1)
        return batch

    def embed_audio_data(self, waveforms: Sequence[object]) -> Sequence[Sequence[float]]:
        batch = [Path(waveform) for waveform in waveforms]
        self.inference_batches.append(batch)
        if len(self.inference_batches) == 1:
            assert self.second_decode_started.wait(timeout=1)
            self.release_second_decode.set()
        return [self.vectors[path] for path in batch]

    @property
    def scan_timings(self) -> dict[str, list[float]]:
        return {
            "decode_ms": [10.0] * sum(len(batch) for batch in self.decode_batches),
            "infer_ms": [20.0] * len(self.inference_batches),
        }


@dataclass
class TimedFakeEmbedder(FakeEmbedder):
    @property
    def scan_timings(self) -> dict[str, list[float]]:
        return {
            "decode_ms": [10.0] * len(self.calls),
            "infer_ms": [20.0] * len(self.batches),
        }


@pytest.fixture
def features_path(tmp_path: Path) -> Path:
    path = tmp_path / "features.sqlite"
    with sqlite3.connect(path) as conn:
        conn.executescript(
            """
            CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);
            CREATE TABLE files(
                path TEXT PRIMARY KEY,
                mtime INTEGER NOT NULL,
                size INTEGER NOT NULL,
                duration_ms INTEGER,
                decode_hash TEXT,
                chromaprint_fp BLOB,
                content_group_id INTEGER,
                analyzed_at INTEGER NOT NULL,
                status TEXT NOT NULL DEFAULT 'ok'
            );
            CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT);
            CREATE TABLE features(
                content_group_id INTEGER PRIMARY KEY,
                bliss_vector BLOB NOT NULL,
                tempo_bpm REAL,
                loudness REAL,
                energy REAL,
                brightness REAL,
                extractor TEXT NOT NULL,
                version TEXT NOT NULL
            );
            """
        )
        conn.execute("INSERT INTO meta(key, value) VALUES('schema_version', '1')")
        conn.executemany(
            "INSERT INTO content_groups(id) VALUES(?)",
            [(10,), (11,), (12,), (13,)],
        )
        conn.executemany(
            "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, content_group_id, "
            "analyzed_at, status) VALUES(?, 1, 2, 3000, ?, ?, 1000, ?)",
            [
                ("/music/a-copy.flac", "hash-a", 10, "ok"),
                ("/music/a.flac", "hash-a", 10, "ok"),
                ("/music/b.flac", "hash-b", 11, "ok"),
                ("/music/c.flac", "hash-c", 12, "ok"),
                ("/music/d.flac", "hash-d", 13, "ok"),
                ("/music/broken.flac", None, None, "decode_failed"),
            ],
        )
    return path


def test_scan_upgrades_schema_and_skips_existing_embeddings(features_path: Path) -> None:
    fake = FakeEmbedder(
        {
            Path("/music/a-copy.flac"): (3.0, 0.0),
            Path("/music/b.flac"): (0.0, 4.0),
            Path("/music/c.flac"): (1.0, 1.0),
            Path("/music/d.flac"): (-2.0, 0.0),
        },
    )

    first = scan(features_path, fake, limit=3, batch_size=2)
    assert first.as_dict() == {
        "groups": 3,
        "embedded": 3,
        "skipped": 0,
        "failed": 0,
        "timings": {
            "decode_ms": {
                "count": 0,
                "total": 0.0,
                "mean": 0.0,
                "p50": 0.0,
                "p95": 0.0,
            },
            "infer_ms": {
                "batches": 0,
                "total": 0.0,
                "mean": 0.0,
                "p50": 0.0,
                "p95": 0.0,
            },
        },
    }
    assert fake.calls == [
        Path("/music/a-copy.flac"),
        Path("/music/b.flac"),
        Path("/music/c.flac"),
    ]
    assert fake.batches == [
        [Path("/music/a-copy.flac"), Path("/music/b.flac")],
        [Path("/music/c.flac")],
    ]
    assert fake.duration_batches == [[3000, 3000], [3000]]

    with db.connect(features_path) as conn:
        assert db.read_schema_version(conn) == 5
        rows = conn.execute(
            "SELECT content_group_id, generation_id, dim, vector FROM embeddings "
            "ORDER BY content_group_id",
        ).fetchall()
        assert [int(row["content_group_id"]) for row in rows] == [10, 11, 12]
        assert len({int(row["generation_id"]) for row in rows}) == 1
        assert {int(row["dim"]) for row in rows} == {2}
        assert db.unpack_vector(rows[0]["vector"], 2) == pytest.approx((1.0, 0.0))
        assert db.unpack_vector(rows[1]["vector"], 2) == pytest.approx((0.0, 1.0))

    second = scan(features_path, fake, limit=3, batch_size=2)
    assert second.as_dict()["groups"] == 3
    assert second.as_dict()["embedded"] == 0
    assert second.as_dict()["skipped"] == 3
    assert fake.calls == [
        Path("/music/a-copy.flac"),
        Path("/music/b.flac"),
        Path("/music/c.flac"),
    ]


def test_scan_reports_optional_embedder_timings(features_path: Path) -> None:
    fake = TimedFakeEmbedder(
        {
            Path("/music/a-copy.flac"): (3.0, 0.0),
            Path("/music/b.flac"): (0.0, 4.0),
            Path("/music/c.flac"): (1.0, 1.0),
        },
    )

    result = scan(features_path, fake, limit=3, batch_size=2).as_dict()

    assert result["timings"] == {
        "decode_ms": {
            "count": 3,
            "total": 30.0,
            "mean": 10.0,
            "p50": 10.0,
            "p95": 10.0,
        },
        "infer_ms": {
            "batches": 2,
            "total": 40.0,
            "mean": 20.0,
            "p50": 20.0,
            "p95": 20.0,
        },
    }


def test_scan_rejects_non_positive_batch_size(features_path: Path) -> None:
    fake = FakeEmbedder({})

    with pytest.raises(ValueError, match="batch size must be at least 1"):
        scan(features_path, fake, batch_size=0)


@pytest.mark.parametrize(
    ("analyzed_device", "live_device", "reused"),
    [
        (55, 55, True),
        (55, 77, True),
        (os.makedev(8, 1), os.makedev(8, 1), True),
        (os.makedev(8, 1), os.makedev(8, 17), False),
        (55, os.makedev(8, 1), False),
    ],
)
def test_scan_reuses_embeddings_when_an_anonymous_device_is_renumbered(
    features_path: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    analyzed_device: int,
    live_device: int,
    reused: bool,
) -> None:
    song = tmp_path / "song.wav"
    song.write_bytes(b"fixture")
    info = song.lstat()
    device = analyzed_device

    class Observed:
        def __getattr__(self, name: str) -> object:
            return device if name == "st_dev" else getattr(info, name)

    monkeypatch.setattr(Path, "lstat", lambda _self: Observed())
    mtime = divmod(info.st_mtime_ns, 1_000_000_000)
    ctime = divmod(info.st_ctime_ns, 1_000_000_000)
    version = ":".join(map(str, (info.st_size, *mtime, analyzed_device, info.st_ino, *ctime)))
    with sqlite3.connect(features_path) as conn:
        conn.executescript(
            "CREATE TABLE analysis_file_sources(path TEXT PRIMARY KEY, file_version TEXT NOT NULL,"
            " content_key TEXT, scalar_version TEXT); DELETE FROM files;"
        )
        conn.execute(
            "INSERT INTO files(path, mtime, size, content_group_id, analyzed_at) VALUES(?, 1, 2, 10, 1)",
            (str(song),),
        )
        conn.execute(
            "INSERT INTO analysis_file_sources VALUES(?, ?, NULL, NULL)", (str(song), version)
        )
    fake = FakeEmbedder({song: (1.0, 0.0)})
    assert scan(features_path, fake).embedded == 1

    device = live_device
    assert scan(features_path, fake).embedded == (0 if reused else 1)
    with db.connect(features_path) as conn:
        recorded = conn.execute("SELECT COUNT(*) FROM analysis_embedding_sources").fetchone()[0]
    assert recorded == int(reused)


def test_scan_commits_each_completed_batch(features_path: Path) -> None:
    fake = FailingSecondBatchEmbedder(
        {
            Path("/music/a-copy.flac"): (1.0, 0.0),
            Path("/music/b.flac"): (0.0, 1.0),
            Path("/music/c.flac"): (1.0, 1.0),
            Path("/music/d.flac"): (-1.0, 0.0),
        }
    )

    with pytest.raises(RuntimeError, match="fixture batch failure"):
        scan(features_path, fake, batch_size=2)

    with db.connect(features_path) as conn:
        group_ids = conn.execute(
            "SELECT content_group_id FROM embeddings ORDER BY content_group_id"
        ).fetchall()
    assert [int(row["content_group_id"]) for row in group_ids] == [10, 11]


def _write_tone(path: Path, frequency: int) -> None:
    subprocess.run(
        ["ffmpeg", "-loglevel", "error", "-f", "lavfi", "-i", f"sine={frequency}:d=1", str(path)],
        check=True,
    )


@dataclass
class DecodingEmbedder:
    """Decodes real files and returns a fixed vector for each one."""

    split: bool
    model: str = "fake-clap"
    version: str = "fixture"
    dimension: int = 2

    def embed_audio_paths(self, paths, durations_ms=None):
        decoded = [model.decode_audio_ffmpeg(path) for path in paths]
        return [(1.0, 0.0) for _ in decoded]

    def __getattr__(self, name: str):
        if name == "decode_audio_paths" and self.split:
            return lambda paths, durations: [model.decode_audio_ffmpeg(path) for path in paths]
        if name == "embed_audio_data" and self.split:
            return lambda waveforms: [(1.0, 0.0) for _ in waveforms]
        raise AttributeError(name)


@pytest.mark.parametrize("split", [False, True])
@pytest.mark.parametrize("batch_size", [1, 8])
def test_scan_continues_past_songs_that_cannot_be_decoded(
    features_path: Path, tmp_path: Path, split: bool, batch_size: int
) -> None:
    songs = [tmp_path / name for name in ("a-gone.wav", "b.wav", "c-damaged.wav", "d.wav")]
    _write_tone(songs[1], 300)
    songs[2].write_bytes(b"not audio")
    _write_tone(songs[3], 400)
    with sqlite3.connect(features_path) as conn:
        conn.execute("DELETE FROM files")
        conn.executemany(
            "INSERT INTO files(path, mtime, size, content_group_id, analyzed_at) VALUES(?, 1, 2, ?, 1)",
            [(str(path), group) for group, path in zip((10, 11, 12, 13), songs, strict=True)],
        )
    progress: list[tuple[int, int]] = []

    result = scan(
        features_path,
        DecodingEmbedder(split),
        batch_size=batch_size,
        progress=lambda completed, total: progress.append((completed, total)),
    )

    assert (result.groups, result.embedded, result.skipped, result.failed) == (4, 2, 0, 2)
    assert progress[-1] == (4, 4)
    with db.connect(features_path) as conn:
        rows = conn.execute("SELECT content_group_id FROM embeddings ORDER BY 1").fetchall()
        assert [row[0] for row in rows] == [11, 13]


def test_scan_still_stops_when_ffmpeg_is_missing(
    features_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("PATH", "")
    with pytest.raises(RuntimeError, match="ffmpeg is required"):
        scan(features_path, DecodingEmbedder(split=True))


def test_split_api_lookahead_matches_sequential_vectors_and_resume(
    features_path: Path,
    tmp_path: Path,
) -> None:
    baseline_path = tmp_path / "baseline.sqlite"
    baseline_path.write_bytes(features_path.read_bytes())
    vectors = {
        Path("/music/a-copy.flac"): (3.0, 4.0),
        Path("/music/b.flac"): (5.0, 12.0),
        Path("/music/c.flac"): (8.0, 15.0),
        Path("/music/d.flac"): (-7.0, 24.0),
    }
    sequential = NormalizingFakeEmbedder(vectors)
    split = SplitFakeEmbedder(vectors)

    scan(baseline_path, sequential, batch_size=2)
    result = scan(features_path, split, batch_size=2)

    assert split.decode_batches == split.inference_batches == [
        [Path("/music/a-copy.flac"), Path("/music/b.flac")],
        [Path("/music/c.flac"), Path("/music/d.flac")],
    ]
    assert result.as_dict()["timings"] == {
        "decode_ms": {"count": 4, "total": 40.0, "mean": 10.0, "p50": 10.0, "p95": 10.0},
        "infer_ms": {"batches": 2, "total": 40.0, "mean": 20.0, "p50": 20.0, "p95": 20.0},
    }
    with db.connect(baseline_path) as baseline, db.connect(features_path) as lookahead:
        baseline_rows = baseline.execute(
            "SELECT content_group_id, vector FROM embeddings ORDER BY content_group_id"
        ).fetchall()
        lookahead_rows = lookahead.execute(
            "SELECT content_group_id, vector FROM embeddings ORDER BY content_group_id"
        ).fetchall()
    assert [(row["content_group_id"], row["vector"]) for row in lookahead_rows] == [
        (row["content_group_id"], row["vector"]) for row in baseline_rows
    ]

    resumed = scan(features_path, split, batch_size=2)
    assert resumed.embedded == 0
    assert resumed.skipped == 4


def test_representative_groups_are_ordered_by_path(features_path: Path) -> None:
    with db.connect(features_path) as conn:
        conn.execute("INSERT INTO content_groups(id) VALUES(20)")
        conn.execute(
            "INSERT INTO files(path, mtime, size, duration_ms, decode_hash, content_group_id, "
            "analyzed_at, status) VALUES('/music/0.flac', 1, 2, 3000, 'hash-0', 20, 1000, 'ok')"
        )
        representatives = db.representative_groups(conn, limit=2)

    assert [(item.content_group_id, item.path) for item in representatives] == [
        (20, Path("/music/0.flac")),
        (10, Path("/music/a-copy.flac")),
    ]


def test_generation_change_activates_partial_new_corpus_and_hides_old_neighbors(
    features_path: Path,
) -> None:
    fake = FakeEmbedder(
        {
            Path("/music/a-copy.flac"): (1.0, 0.0),
            Path("/music/b.flac"): (0.0, 1.0),
            Path("/music/c.flac"): (1.0, 1.0),
            Path("/music/d.flac"): (-1.0, 0.0),
        }
    )
    scan(features_path, fake, checkpoint_sha256="sha-a", feature_revision="revision-a")
    neighbors(features_path, fake.model, fake.version, top_k=1)
    scan(
        features_path,
        fake,
        limit=1,
        checkpoint_sha256="sha-b",
        feature_revision="revision-b",
    )

    with db.connect(features_path) as conn:
        active = conn.execute(
            "SELECT id, checkpoint_sha256, feature_revision FROM semantic_generations "
            "WHERE active <> 0"
        ).fetchone()
        assert active is not None
        assert active["checkpoint_sha256"] == "sha-b"
        assert active["feature_revision"] == "revision-b"
        assert db._count(  # noqa: SLF001 - schema contract assertion
            conn, "SELECT COUNT(*) FROM embeddings WHERE generation_id = ?", (active["id"],)
        ) == 1
        assert db._count(  # noqa: SLF001 - schema contract assertion
            conn, "SELECT COUNT(*) FROM track_neighbors WHERE generation_id = ?", (active["id"],)
        ) == 0


@pytest.mark.parametrize("schema_version", [3, 4])
def test_current_indexer_schemas_are_accepted_without_downgrade(
    tmp_path: Path,
    schema_version: int,
) -> None:
    path = tmp_path / "features.sqlite"
    with sqlite3.connect(path) as conn:
        conn.executescript(
            """
            CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);
            CREATE TABLE files(
                path TEXT PRIMARY KEY,
                mtime INTEGER NOT NULL,
                size INTEGER NOT NULL,
                duration_ms INTEGER,
                decode_hash TEXT,
                chromaprint_fp BLOB,
                content_group_id INTEGER,
                analyzed_at INTEGER NOT NULL,
                status TEXT NOT NULL DEFAULT 'ok'
            );
            CREATE TABLE content_groups(id INTEGER PRIMARY KEY AUTOINCREMENT);
            CREATE TABLE features(
                content_group_id INTEGER PRIMARY KEY,
                tempo_bpm REAL,
                loudness_lufs REAL,
                loudness_std_db REAL,
                spectral_centroid_mean_hz REAL,
                spectral_centroid_std_hz REAL,
                spectral_flatness_mean REAL,
                zero_crossing_rate REAL,
                onset_rate_hz REAL,
                energy REAL,
                extractor TEXT NOT NULL,
                version TEXT NOT NULL
            );
            """
        )
        if schema_version == 4:
            conn.execute(
                "CREATE TABLE file_features("
                "path TEXT PRIMARY KEY, extractor TEXT NOT NULL, version TEXT NOT NULL)"
            )
        conn.execute(
            "INSERT INTO meta(key, value) VALUES('schema_version', ?)",
            (str(schema_version),),
        )

    with db.connect(path) as conn:
        db.ensure_schema(conn)
        assert db.read_schema_version(conn) == 5
        assert conn.execute("SELECT name FROM sqlite_master WHERE name = 'embeddings'").fetchone() is not None
        assert conn.execute("SELECT name FROM sqlite_master WHERE name = 'track_neighbors'").fetchone() is not None


def test_neighbors_are_ranked_by_cosine_then_group_id(features_path: Path) -> None:
    fake = FakeEmbedder(
        {
            Path("/music/a-copy.flac"): (1.0, 0.0),
            Path("/music/b.flac"): (0.0, 1.0),
            Path("/music/c.flac"): (1.0, 1.0),
            Path("/music/d.flac"): (-1.0, 0.0),
        },
    )
    scan(features_path, fake)

    count = neighbors(features_path, fake.model, fake.version, top_k=2)

    assert count == 8
    with db.connect(features_path) as conn:
        rows = conn.execute(
            "SELECT content_group_id, neighbor_group_id, rank, cosine "
            "FROM track_neighbors ORDER BY content_group_id, rank",
        ).fetchall()
    actual = [
        (
            int(row["content_group_id"]),
            int(row["neighbor_group_id"]),
            int(row["rank"]),
            float(row["cosine"]),
        )
        for row in rows
    ]
    expected = [
        (10, 12, 1, 2**-0.5),
        (10, 11, 2, 0.0),
        (11, 12, 1, 2**-0.5),
        (11, 10, 2, 0.0),
        (12, 10, 1, 2**-0.5),
        (12, 11, 2, 2**-0.5),
        (13, 11, 1, 0.0),
        (13, 12, 2, -(2**-0.5)),
    ]
    assert [row[:3] for row in actual] == [row[:3] for row in expected]
    assert [row[3] for row in actual] == pytest.approx([row[3] for row in expected])


def test_status_reports_coverage_before_and_after_scan(features_path: Path) -> None:
    before = status(features_path, "fake-clap", "fixture")
    assert before.as_dict() == {
        "schema_version": 1,
        "groups": 4,
        "embeddings": 0,
        "model_embeddings": 0,
        "neighbor_rows": 0,
        "active_generation_id": None,
    }

    fake = FakeEmbedder(
        {
            Path("/music/a-copy.flac"): (1.0, 0.0),
            Path("/music/b.flac"): (0.0, 1.0),
            Path("/music/c.flac"): (1.0, 1.0),
            Path("/music/d.flac"): (-1.0, 0.0),
        },
    )
    scan(features_path, fake, limit=2)
    neighbors(features_path, fake.model, fake.version, top_k=1)

    after = status(features_path, fake.model, fake.version)
    assert after.as_dict() == {
        "schema_version": 5,
        "groups": 4,
        "embeddings": 2,
        "model_embeddings": 2,
        "neighbor_rows": 2,
        "active_generation_id": 1,
    }


def test_query_embedding_normalizes_fake_text_vector() -> None:
    fake = FakeEmbedder({}, text_vectors={"piano": (3.0, 4.0)})

    assert query_embedding("piano", fake) == pytest.approx((0.6, 0.8))


def test_audio_decode_is_bounded_to_a_stable_ten_second_window() -> None:
    long_path = Path("/music/long.flac")
    offsets = window_offsets_ms(long_path, 240_000)
    repeated = window_offsets_ms(long_path, 240_000)

    assert offsets == repeated
    assert len(offsets) == 3
    span = 230_000
    for index, offset in enumerate(offsets):
        assert offset is not None
        assert span * index // 3 <= offset <= span * (index + 1) // 3

    assert window_offsets_ms(Path("/music/short.flac"), 3_000) == [None]
    assert window_offsets_ms(Path("/music/unknown.flac"), None) == [None]

    long_command = _decode_audio_command(long_path, offsets[2])
    short_command = _decode_audio_command(Path("/music/short.flac"), None)
    offset = float(long_command[long_command.index("-ss") + 1])
    assert 0.0 <= offset <= 230.0
    assert "-ss" not in short_command
    assert long_command[long_command.index("-t") + 1] == "10"
    assert short_command[short_command.index("-t") + 1] == "10"


def test_waveform_preprocessing_matches_quantize_repeatpad_and_trim() -> None:
    import numpy as np

    raw = np.array([0.5, -0.5, 1.2, -1.2, 0.25, -0.25, 0.0], dtype=np.float32)
    expected_cycle = (np.clip(raw, -1.0, 1.0) * 32767.0).astype(np.int16)
    expected_cycle = (expected_cycle / 32767.0).astype(np.float32)

    padded = prepare_waveform(raw)
    assert padded.shape == (480_000,)
    assert padded.dtype == np.float32
    assert padded[: len(raw)] == pytest.approx(expected_cycle)
    assert padded[-3:] == pytest.approx((0.0, 0.0, 0.0))

    exact = prepare_waveform(np.linspace(-1.0, 1.0, 480_000, dtype=np.float32))
    longer = prepare_waveform(np.concatenate((exact, np.ones(17, dtype=np.float32))))
    assert longer == pytest.approx(exact)


def _write_artifact_fixture(path: Path) -> dict[str, object]:
    files = {
        AUDIO_MODEL_FILENAME: b"audio graph",
        TEXT_MODEL_FILENAME: b"text graph",
        TOKENIZER_FILENAME: b"tokenizer",
    }
    for filename, payload in files.items():
        (path / filename).write_bytes(payload)
    manifest = {
        "format_version": ARTIFACT_FORMAT_VERSION,
        "model": MODEL_NAME,
        "checkpoint": MODEL_VERSION,
        "checkpoint_sha256": MODEL_SHA256,
        "provider_version": "fixture",
        "feature_revision": FEATURE_REVISION,
        "vector_dimension": 512,
        "artifacts": {
            filename: {"sha256": file_sha256(path / filename), "bytes": len(payload)}
            for filename, payload in files.items()
        },
    }
    (path / MANIFEST_FILENAME).write_text(json.dumps(manifest), encoding="utf-8")
    return manifest


def test_artifact_manifest_verifies_identity_and_hashes(tmp_path: Path) -> None:
    manifest = _write_artifact_fixture(tmp_path)

    current = artifact_status(path=tmp_path)
    assert current.present is True
    assert current.valid is True
    assert current.manifest == manifest

    (tmp_path / AUDIO_MODEL_FILENAME).write_bytes(b"corrupt")
    assert artifact_status(path=tmp_path, verify=False).valid is True
    assert artifact_status(path=tmp_path).valid is False


def test_interactive_operations_never_hash_artifacts(
    features_path: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    from muzaiten_features_clap import protocol as protocol_module

    _write_artifact_fixture(tmp_path)
    monkeypatch.setattr(model, "artifact_dir", lambda: tmp_path)
    monkeypatch.setitem(sys.modules, "onnxruntime", _fake_onnxruntime(cuda_available=False))

    def refuse_hashing(path: Path) -> str:
        raise AssertionError(f"interactive operation hashed artifact bytes: {path}")

    monkeypatch.setattr(model, "file_sha256", refuse_hashing)
    fake = FakeEmbedder({}, text_vectors={"piano": (1.0, 0.0)})

    status_request = protocol_module.Request("s1", "status", {})
    status_payload = protocol_module.run_request(status_request, lambda _e: None, lambda: False)
    assert status_payload["model"]["present"] is True
    assert status_payload["model"]["valid"] is True

    query_request = protocol_module.Request("q1", "query", {"text": "piano"})
    result = protocol_module.run_request(
        query_request,
        lambda _e: None,
        lambda: False,
        embedder_factory=lambda **_kwargs: fake,
    )
    assert result["dim"] == 2


def test_protocol_scan_passes_decode_workers_to_embedder(
    features_path: Path,
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    from muzaiten_features_clap import protocol as protocol_module

    monkeypatch.setattr(
        protocol_module,
        "artifact_status",
        lambda *, verify=True, required=("audio",): SimpleNamespace(
            present=True, valid=True, path=tmp_path, components=("audio", "text")),
    )
    monkeypatch.setattr(protocol_module, "resolve_device", lambda _choice: "cpu")
    received: dict[str, object] = {}
    fake = FakeEmbedder({Path("/music/a-copy.flac"): (1.0, 0.0)})

    def factory(**kwargs: object) -> FakeEmbedder:
        received.update(kwargs)
        return fake

    result = protocol_module.run_request(
        protocol_module.Request(
            "scan-workers",
            "scan",
            {"features": str(features_path), "limit": 1, "decode_workers": 2},
        ),
        lambda _event: None,
        lambda: False,
        embedder_factory=factory,
    )

    assert received["decode_workers"] == 2
    assert result["embedded"] == 1


def test_protocol_status_does_not_load_real_model(
    features_path: Path,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(
        sys,
        "stdin",
        io.StringIO(
            json.dumps(
                {
                    "protocol_version": 1,
                    "request_id": "status-1",
                    "operation": "status",
                    "parameters": {"features": str(features_path)},
                }
            )
        ),
    )
    exit_code = main()

    assert exit_code == 0
    out = capsys.readouterr().out
    payload = json.loads(out)["result"]
    assert payload["store"]["schema_version"] == 1
    assert payload["store"]["groups"] == 4
    assert payload["store"]["embeddings"] == 0
    assert payload["store"]["neighbor_rows"] == 0
    assert payload["model"]["name"] == "laion-clap-music-audioset"
    assert payload["feature_revision"] == "clap-htsat-base-audio-window-v2"


def test_protocol_routes_incidental_stdout_away_from_jsonl(
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def noisy_request(request: object, emit: object, canceled: object) -> dict[str, bool]:
        del request, canceled
        print("third-party checkpoint diagnostic")
        emit(  # type: ignore[operator]
            {
                "protocol_version": 1,
                "request_id": "noisy-1",
                "event": "progress",
                "phase": "semantic-embeddings",
                "completed": 0,
                "total": 0,
            }
        )
        return {"ready": True}

    monkeypatch.setattr(cli, "run_request", noisy_request)
    monkeypatch.setattr(
        sys,
        "stdin",
        io.StringIO(
            json.dumps(
                {
                    "protocol_version": 1,
                    "request_id": "noisy-1",
                    "operation": "capabilities",
                }
            )
        ),
    )

    assert main() == 0
    captured = capsys.readouterr()
    events = [json.loads(line) for line in captured.out.splitlines()]
    assert [item["event"] for item in events] == ["progress", "result"]
    assert events[-1]["result"] == {"ready": True}
    assert "third-party checkpoint diagnostic" in captured.err


@pytest.mark.parametrize(
    ("error", "expected_code"),
    [
        (FileNotFoundError("converted CLAP model is missing"), "model_missing"),
        (ModuleNotFoundError("conversion dependency is missing"), "component_missing"),
    ],
)
def test_protocol_preserves_missing_model_and_component_error_codes(
    error: Exception,
    expected_code: str,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def failing_request(*_args: object, **_kwargs: object) -> dict[str, object]:
        raise error

    monkeypatch.setattr(cli, "run_request", failing_request)
    monkeypatch.setattr(
        sys,
        "stdin",
        io.StringIO(
            json.dumps(
                {
                    "protocol_version": 1,
                    "request_id": "missing-1",
                    "operation": "status",
                }
            )
        ),
    )

    assert main() == 3
    payload = json.loads(capsys.readouterr().out)
    assert payload["code"] == expected_code


def test_provider_finishes_interrupted_known_v4_migration(tmp_path: Path) -> None:
    path = tmp_path / "interrupted.sqlite"
    with sqlite3.connect(path) as conn:
        conn.executescript(
            """
            CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT);
            INSERT INTO meta VALUES('schema_version', '4');
            CREATE TABLE semantic_generations(
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                capability TEXT NOT NULL,
                model TEXT NOT NULL,
                checkpoint_sha256 TEXT NOT NULL,
                feature_revision TEXT NOT NULL,
                vector_dim INTEGER NOT NULL,
                provider_path TEXT,
                provider_version TEXT,
                created_at INTEGER NOT NULL,
                completed_at INTEGER,
                active INTEGER NOT NULL DEFAULT 0,
                UNIQUE(capability, model, checkpoint_sha256, feature_revision, vector_dim)
            );
            INSERT INTO semantic_generations VALUES(
                1, 'clap', 'laion-clap-music-audioset',
                'fae3e9c087f2909c28a09dc31c8dfcdacbc42ba44c70e972b58c1bd1caf6dedd',
                'clap-htsat-base-audio-window-v1', 512,
                'legacy-v4-migration', NULL, 1, 1, 1
            );
            CREATE TABLE embeddings_v4(
                content_group_id INTEGER PRIMARY KEY,
                model TEXT NOT NULL, version TEXT NOT NULL,
                dim INTEGER NOT NULL, vector BLOB NOT NULL
            );
            INSERT INTO embeddings_v4 VALUES(
                10, 'laion-clap-music-audioset',
                'music_audioset_epoch_15_esc_90.14.pt', 512, x'00000000'
            );
            CREATE TABLE track_neighbors_v4(
                content_group_id INTEGER NOT NULL,
                neighbor_group_id INTEGER NOT NULL,
                rank INTEGER NOT NULL, cosine REAL NOT NULL,
                PRIMARY KEY(content_group_id, rank)
            );
            INSERT INTO track_neighbors_v4 VALUES(10, 11, 1, 0.5);
            CREATE TABLE embeddings(
                content_group_id INTEGER NOT NULL,
                generation_id INTEGER NOT NULL,
                dim INTEGER NOT NULL, vector BLOB NOT NULL,
                PRIMARY KEY(content_group_id, generation_id)
            );
            INSERT INTO embeddings VALUES(10, 1, 512, x'00000000');
            CREATE TABLE track_neighbors(
                content_group_id INTEGER NOT NULL,
                neighbor_group_id INTEGER NOT NULL,
                rank INTEGER NOT NULL, cosine REAL NOT NULL,
                generation_id INTEGER NOT NULL,
                algorithm_revision TEXT NOT NULL,
                top_k INTEGER NOT NULL,
                PRIMARY KEY(content_group_id, generation_id, rank)
            );
            INSERT INTO track_neighbors VALUES(10, 11, 1, 0.5, 1, 'cosine-blockwise-v1', 1);
            """
        )

    with db.connect(path) as conn:
        db.ensure_schema(conn)
        tables = {
            str(row[0])
            for row in conn.execute("SELECT name FROM sqlite_master WHERE type = 'table'")
        }
        assert "embeddings_v4" not in tables
        assert "track_neighbors_v4" not in tables
        assert conn.execute("SELECT COUNT(*) FROM embeddings").fetchone()[0] == 1
        assert conn.execute("SELECT COUNT(*) FROM track_neighbors").fetchone()[0] == 1
        assert conn.execute("SELECT COUNT(*) FROM semantic_generations").fetchone()[0] == 1
        assert db.read_schema_version(conn) == 5


def _fake_onnxruntime(cuda_available: bool) -> SimpleNamespace:
    providers = ["CUDAExecutionProvider", "CPUExecutionProvider"] if cuda_available else [
        "CPUExecutionProvider"
    ]
    return SimpleNamespace(get_available_providers=lambda: providers)


def test_resolve_device_auto_prefers_cuda(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setitem(sys.modules, "onnxruntime", _fake_onnxruntime(cuda_available=True))

    assert resolve_device("auto") == "cuda"


def test_resolve_device_auto_falls_back_to_cpu(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setitem(sys.modules, "onnxruntime", _fake_onnxruntime(cuda_available=False))

    assert resolve_device("auto") == "cpu"


def test_resolve_device_explicit_cuda_errors_instead_of_silent_fallback(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setitem(sys.modules, "onnxruntime", _fake_onnxruntime(cuda_available=False))

    with pytest.raises(RuntimeError, match="no CUDA execution provider"):
        resolve_device("cuda")


def test_resolve_device_explicit_cpu_ignores_cuda(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setitem(sys.modules, "onnxruntime", _fake_onnxruntime(cuda_available=True))

    assert resolve_device("cpu") == "cpu"


def test_inference_threads_are_capped_and_can_be_overridden(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.delenv("MUZAITEN_CLAP_THREADS", raising=False)
    monkeypatch.setattr(model.os, "sched_getaffinity", lambda _pid: set(range(16)))
    assert inference_thread_count() == 8

    monkeypatch.setenv("MUZAITEN_CLAP_THREADS", "3")
    assert inference_thread_count() == 3
    monkeypatch.setenv("MUZAITEN_CLAP_THREADS", "0")
    with pytest.raises(RuntimeError, match="positive integer"):
        inference_thread_count()


def test_probe_device_is_none_without_onnxruntime(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setitem(sys.modules, "onnxruntime", None)

    assert probe_device() is None


@pytest.mark.parametrize(
    "parameters,message",
    [
        ({"features": "x.sqlite", "device": 7}, "device must be a string"),
        ({"features": "x.sqlite", "batch_size": 0}, "batch_size must be a positive integer"),
        ({"features": "x.sqlite", "decode_workers": 0}, "decode_workers must be a positive integer"),
    ],
)
def test_protocol_rejects_invalid_scan_parameters(
    parameters: dict[str, object],
    message: str,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(
        sys,
        "stdin",
        io.StringIO(
            json.dumps(
                {
                    "protocol_version": 1,
                    "request_id": "invalid-scan",
                    "operation": "scan",
                    "parameters": parameters,
                }
            )
        ),
    )
    exit_code = main()

    assert exit_code == 2
    payload = json.loads(capsys.readouterr().out)
    assert message in payload["message"]


class FakeDownloadResponse:
    def __init__(self, payload: bytes) -> None:
        self.payload = payload
        self.offset = 0
        self.headers = {"Content-Length": str(len(payload))}

    def __enter__(self) -> FakeDownloadResponse:
        return self

    def __exit__(self, *_args: object) -> None:
        return None

    def read(self, size: int = -1) -> bytes:
        if size < 0:
            size = len(self.payload) - self.offset
        chunk = self.payload[self.offset : self.offset + size]
        self.offset += len(chunk)
        return chunk


def test_model_download_reports_bytes_verifies_and_installs_atomically(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    payload = b"fixture checkpoint bytes"
    monkeypatch.setattr(model, "model_cache_dir", lambda: tmp_path)
    monkeypatch.setattr(model, "MODEL_SHA256", hashlib.sha256(payload).hexdigest())
    progress: list[tuple[int, int | None]] = []

    result = download_checkpoint(
        progress=lambda completed, total: progress.append((completed, total)),
        opener=lambda *_args, **_kwargs: FakeDownloadResponse(payload),
    )

    assert result.downloaded is True
    assert result.path.read_bytes() == payload
    assert progress == [(0, len(payload)), (len(payload), len(payload))]
    assert not [path for path in tmp_path.iterdir() if path != result.path]


def test_model_download_checksum_failure_keeps_existing_state_clean(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(model, "model_cache_dir", lambda: tmp_path)
    monkeypatch.setattr(model, "MODEL_SHA256", "0" * 64)

    with pytest.raises(RuntimeError, match="SHA-256"):
        download_checkpoint(opener=lambda *_args, **_kwargs: FakeDownloadResponse(b"bad"))

    assert list(tmp_path.iterdir()) == []
    assert checkpoint_status().present is False


def test_model_download_cancellation_removes_temporary_file(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setattr(model, "model_cache_dir", lambda: tmp_path)

    with pytest.raises(InterruptedError, match="canceled"):
        download_checkpoint(
            canceled=lambda: True,
            opener=lambda *_args, **_kwargs: FakeDownloadResponse(b"unused"),
        )

    assert list(tmp_path.iterdir()) == []


def test_missing_ffmpeg_names_the_real_dependency(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    def raise_missing(*_args: object, **_kwargs: object):
        raise FileNotFoundError(2, "No such file or directory", "ffmpeg")

    monkeypatch.setattr(model.subprocess, "run", raise_missing)
    with pytest.raises(RuntimeError, match="ffmpeg is required"):
        model.decode_audio_ffmpeg(tmp_path / "song.flac")


def test_protocol_model_download_converts_with_its_own_progress_clock(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    from muzaiten_features_clap import convert as convert_module
    from muzaiten_features_clap import protocol as protocol_module

    monkeypatch.setattr(model, "artifact_dir", lambda: tmp_path / "no-artifacts")
    monkeypatch.setattr(protocol_module, "MODEL_ARTIFACTS_URL", None)
    clock = iter([100.0, 250.0, 251.0])
    monkeypatch.setattr(protocol_module.time, "monotonic", lambda: next(clock))
    monkeypatch.setattr(
        protocol_module,
        "download_checkpoint",
        lambda progress=None, canceled=None: model.ModelDownload(
            tmp_path / "checkpoint.pt", downloaded=False
        ),
    )

    def fake_convert(checkpoint: Path, *, output=None, progress=None, canceled=None):
        assert progress is not None
        progress(1, 5)
        return convert_module.ConversionResult(tmp_path / "clap-onnx-v1", converted=True)

    monkeypatch.setattr(convert_module, "convert_checkpoint", fake_convert)
    events: list[dict[str, object]] = []
    request = protocol_module.Request("r1", "model-download", {})

    result = protocol_module.run_request(request, events.append, lambda: False)

    convert_events = [event for event in events if event.get("phase") == "model-convert"]
    assert convert_events, "conversion must report model-convert progress"
    # One conversion step over one second on the fake clock: the rate must be
    # computed from the conversion's own start, not the download's.
    assert convert_events[0]["rate"] == pytest.approx(1.0)
    assert result["converted"] is True
    assert result["artifacts_path"] == str(tmp_path / "clap-onnx-v1")


def _hosted_bundle(tmp_path: Path) -> tuple[dict[str, bytes], dict[str, object]]:
    source = tmp_path / "bundle-source"
    source.mkdir()
    manifest = _write_artifact_fixture(source)
    payloads = {
        name: (source / name).read_bytes()
        for name in (AUDIO_MODEL_FILENAME, TEXT_MODEL_FILENAME, TOKENIZER_FILENAME)
    }
    payloads[MANIFEST_FILENAME] = json.dumps(manifest).encode()
    return payloads, manifest


def _bundle_opener(payloads: dict[str, bytes], calls: list[str]):
    def opener(url: str, timeout: float | None = None):
        filename = url.rsplit("/", 1)[-1]
        calls.append(filename)
        return FakeDownloadResponse(payloads[filename])

    return opener


def test_download_artifacts_installs_verified_hosted_bundle(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    cache = tmp_path / "cache"
    monkeypatch.setattr(model, "model_cache_dir", lambda: cache)
    payloads, _manifest = _hosted_bundle(tmp_path)
    calls: list[str] = []
    progress: list[tuple[int, int | None]] = []

    result = model.download_artifacts(
        "https://example.invalid/bundle/",
        progress=lambda completed, total: progress.append((completed, total)),
        opener=_bundle_opener(payloads, calls),
    )

    assert result.downloaded is True
    assert result.path == cache / model.ARTIFACT_DIRNAME
    assert artifact_status().valid is True
    total = sum(
        len(payloads[name])
        for name in (AUDIO_MODEL_FILENAME, TEXT_MODEL_FILENAME, TOKENIZER_FILENAME)
    )
    assert progress[0] == (0, total)
    assert progress[-1] == (total, total)
    assert calls[0] == MANIFEST_FILENAME
    # A second run short-circuits on the installed bundle without fetching.
    calls.clear()
    again = model.download_artifacts(
        "https://example.invalid/bundle/", opener=_bundle_opener(payloads, calls)
    )
    assert again.downloaded is False
    assert calls == []


def test_download_removes_what_a_killed_download_left_behind(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    cache = tmp_path / "cache"
    monkeypatch.setattr(model, "model_cache_dir", lambda: cache)
    payloads, _manifest = _hosted_bundle(tmp_path)
    script = (
        "import os, sys, pathlib\n"
        "from muzaiten_features_clap import model\n"
        "model.model_cache_dir = lambda: pathlib.Path(sys.argv[1])\n"
        "source = pathlib.Path(sys.argv[2])\n"
        "def opener(url, timeout):\n"
        "    name = url.rsplit('/', 1)[-1]\n"
        "    return (source / name).open('rb')\n"
        "def progress(completed, total):\n"
        "    if completed:\n"
        "        if sys.argv[3] == 'die':\n"
        "            os.kill(os.getpid(), 9)\n"
        "        print('ready', flush=True)\n"
        "        sys.stdin.read()\n"
        "model.download_artifacts('https://example.invalid', progress=progress, opener=opener)\n"
    )
    source = tmp_path / "source"
    source.mkdir()
    for name, payload in payloads.items():
        (source / name).write_bytes(payload)

    def start(mode: str) -> subprocess.Popen[str]:
        return subprocess.Popen(
            [sys.executable, "-c", script, str(cache), str(source), mode],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            text=True,
        )

    killed = start("die")
    killed.communicate()
    leftovers = [path for path in cache.iterdir() if path.name.startswith(".")]
    assert len(leftovers) == 1
    # A directory with a similar name belongs to somebody else.
    kept = tmp_path / "kept"
    backup = cache / f".{model.ARTIFACT_DIRNAME}-download-backup"
    backup.mkdir()
    model.download_artifacts("https://example.invalid", opener=_bundle_opener(payloads, []))
    assert backup.is_dir()
    backup.rename(kept)
    assert [path.name for path in cache.iterdir()] == [model.ARTIFACT_DIRNAME]
    shutil.rmtree(cache / model.ARTIFACT_DIRNAME)

    running = start("wait")
    assert running.stdout is not None
    assert running.stdout.readline() == "ready\n"
    active = [path for path in cache.iterdir() if path.name.startswith(".")]
    assert len(active) == 1
    assert active != leftovers

    # A download in another process keeps its own directory.
    model.download_artifacts("https://example.invalid", opener=_bundle_opener(payloads, []))
    assert [path for path in cache.iterdir() if path.name.startswith(".")] == active
    running.communicate("")
    assert running.returncode == 0
    assert [path.name for path in cache.iterdir()] == [model.ARTIFACT_DIRNAME]
    assert artifact_status().valid is True


def test_download_artifacts_audio_only_then_upgrade_to_full(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    cache = tmp_path / "cache"
    monkeypatch.setattr(model, "model_cache_dir", lambda: cache)
    payloads, _manifest = _hosted_bundle(tmp_path)

    calls: list[str] = []
    result = model.download_artifacts(
        "https://example.invalid/bundle",
        opener=_bundle_opener(payloads, calls),
        components=("audio",),
    )
    assert result.downloaded is True
    assert TEXT_MODEL_FILENAME not in calls
    audio_only = artifact_status(required=("audio",))
    assert audio_only.valid is True
    assert audio_only.components == ("audio",)
    assert artifact_status().valid is False  # full still missing text

    # Upgrading reuses the installed audio graph instead of re-downloading.
    upgrade_calls: list[str] = []
    upgraded = model.download_artifacts(
        "https://example.invalid/bundle",
        opener=_bundle_opener(payloads, upgrade_calls),
        components=("audio", "text"),
    )
    assert upgraded.downloaded is True
    assert AUDIO_MODEL_FILENAME not in upgrade_calls
    assert TEXT_MODEL_FILENAME in upgrade_calls
    full = artifact_status()
    assert full.valid is True
    assert set(full.components) == {"audio", "text"}

    with pytest.raises(RuntimeError, match="audio component"):
        model.download_artifacts(
            "https://example.invalid/bundle",
            opener=_bundle_opener(payloads, []),
            components=("text",),
        )


def test_protocol_query_names_missing_text_component(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    from muzaiten_features_clap import protocol as protocol_module

    cache = tmp_path / "cache"
    monkeypatch.setattr(model, "model_cache_dir", lambda: cache)
    payloads, _manifest = _hosted_bundle(tmp_path)
    model.download_artifacts(
        "https://example.invalid/bundle",
        opener=_bundle_opener(payloads, []),
        components=("audio",),
    )

    with pytest.raises(FileNotFoundError, match="text model component"):
        protocol_module.run_request(
            protocol_module.Request("q1", "query", {"text": "warm piano"}),
            lambda _e: None,
            lambda: False,
            embedder_factory=lambda **_kwargs: pytest.fail("query must not build an embedder"),
        )


def test_embed_audio_data_mean_pools_window_groups() -> None:
    import numpy as np

    class PoolingProbe:
        _np = np

        def __init__(self) -> None:
            self.batches: list[int] = []
            self._infer_timings_ms: list[float] = []

        def _get_audio_session(self):
            probe = self

            class Session:
                def run(self, _outputs, feeds):
                    batch = feeds["waveform"]
                    probe.batches.append(batch.shape[0])
                    # Distinct unit rows per window: index k -> e_k basis.
                    rows = np.zeros((batch.shape[0], 4), dtype=np.float32)
                    for index in range(batch.shape[0]):
                        rows[index, index % 4] = 1.0
                    return [rows]

            return Session()

    wave = np.zeros(480_000, dtype=np.float32)
    wave[0] = 0.5
    pooled = OnnxClapEmbedder.embed_audio_data(
        PoolingProbe(), [(wave, wave, wave), wave]
    )

    assert len(pooled) == 2
    # First item pooled over windows 0,1,2 -> mean of e0,e1,e2.
    assert pooled[0] == pytest.approx((1 / 3, 1 / 3, 1 / 3, 0.0))
    # Second item is a bare waveform: passes through as one row (e3).
    assert pooled[1] == pytest.approx((0.0, 0.0, 0.0, 1.0))


def test_decode_paths_group_windows_per_track(monkeypatch: pytest.MonkeyPatch) -> None:
    import numpy as np

    decoded: list[tuple[Path, int | None, int | None]] = []

    def fake_decode(path: Path, duration_ms: int | None = None, offset_ms: int | None = None):
        decoded.append((path, duration_ms, offset_ms))
        return np.full((1, 8), offset_ms or 0, dtype=np.float32)

    monkeypatch.setattr(model, "decode_audio_ffmpeg", fake_decode)

    class DecodeProbe:
        decode_workers = 2
        _decode_timings_ms: list[float] = []
        _decode_audio_window = OnnxClapEmbedder._decode_audio_window

    long_track = Path("/music/long.flac")
    short_track = Path("/music/short.flac")
    grouped = OnnxClapEmbedder.decode_audio_paths(
        DecodeProbe(), [long_track, short_track], [240_000, 3_000]
    )

    assert len(grouped) == 2
    assert len(grouped[0]) == 3  # three windows for the long track
    assert len(grouped[1]) == 1  # short track collapses to one read
    # The workers start in any order. The results keep the order of the windows.
    offsets = window_offsets_ms(long_track, 240_000)
    assert sorted(spec[2] for spec in decoded if spec[0] == long_track) == sorted(offsets)
    assert [int(window[0]) for window in grouped[0]] == offsets
    assert [spec[2] for spec in decoded if spec[0] == short_track] == [None]


def test_download_artifacts_rejects_tampered_bytes_and_wrong_identity(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    cache = tmp_path / "cache"
    monkeypatch.setattr(model, "model_cache_dir", lambda: cache)
    payloads, manifest = _hosted_bundle(tmp_path)

    tampered = dict(payloads)
    tampered[AUDIO_MODEL_FILENAME] = b"tampered graph"
    with pytest.raises(RuntimeError, match="SHA-256"):
        model.download_artifacts(
            "https://example.invalid/bundle", opener=_bundle_opener(tampered, [])
        )
    assert artifact_status().present is False
    assert list(cache.iterdir()) == []

    foreign = dict(manifest)
    foreign["checkpoint_sha256"] = "0" * 64
    payloads[MANIFEST_FILENAME] = json.dumps(foreign).encode()
    calls: list[str] = []
    with pytest.raises(RuntimeError, match="checkpoint_sha256"):
        model.download_artifacts(
            "https://example.invalid/bundle", opener=_bundle_opener(payloads, calls)
        )
    # Identity is rejected before any artifact bytes are fetched.
    assert calls == [MANIFEST_FILENAME]

    # A manifest exported under another windowing revision stays installable:
    # the revision names provider preprocessing, not the graph bytes.
    other_revision = dict(manifest)
    other_revision["feature_revision"] = "some-other-revision"
    assert model.validate_manifest_identity(other_revision)
    stripped = dict(manifest)
    stripped["feature_revision"] = ""
    with pytest.raises(RuntimeError, match="feature_revision"):
        model.validate_manifest_identity(stripped)


def test_protocol_model_download_prefers_hosted_bundle(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    from muzaiten_features_clap import protocol as protocol_module

    monkeypatch.setattr(model, "artifact_dir", lambda: tmp_path / "no-artifacts")
    monkeypatch.setattr(protocol_module, "MODEL_ARTIFACTS_URL", "https://example.invalid/b")
    monkeypatch.setattr(
        protocol_module,
        "download_checkpoint",
        lambda **_kwargs: pytest.fail("hosted bundle must not download the checkpoint"),
    )
    installed = tmp_path / "installed"
    monkeypatch.setattr(
        protocol_module,
        "download_artifacts",
        lambda url, progress=None, canceled=None, components=("audio", "text"):
            model.ArtifactDownload(installed, downloaded=True),
    )

    request = protocol_module.Request("d1", "model-download", {})
    result = protocol_module.run_request(request, lambda _e: None, lambda: False)

    assert result["downloaded"] is True
    assert result["converted"] is False
    assert result["artifacts_path"] == str(installed)


def test_protocol_model_download_short_circuits_on_valid_artifacts(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    from muzaiten_features_clap import protocol as protocol_module

    _write_artifact_fixture(tmp_path)
    monkeypatch.setattr(model, "artifact_dir", lambda: tmp_path)
    monkeypatch.setattr(
        protocol_module,
        "download_checkpoint",
        lambda **_kwargs: pytest.fail("valid artifacts must not trigger a download"),
    )

    request = protocol_module.Request("d2", "model-download", {})
    result = protocol_module.run_request(request, lambda _e: None, lambda: False)

    assert result["downloaded"] is False
    assert result["converted"] is False
    assert result["artifacts_path"] == str(tmp_path)


def test_protocol_status_reports_device_probe(
    features_path: Path,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    monkeypatch.setitem(sys.modules, "onnxruntime", _fake_onnxruntime(cuda_available=True))

    monkeypatch.setattr(
        sys,
        "stdin",
        io.StringIO(
            json.dumps(
                {
                    "protocol_version": 1,
                    "request_id": "status-device",
                    "operation": "status",
                }
            )
        ),
    )
    exit_code = main()

    assert exit_code == 0
    payload = json.loads(capsys.readouterr().out)["result"]
    assert payload["device"] == "cuda"


def _naive_neighbor_reference(
    group_ids: list[int],
    vectors: list[tuple[float, ...]],
    top_k: int,
) -> list[tuple[int, int, int]]:
    import numpy as np

    matrix = np.array(vectors, dtype=np.float32)
    similarities = matrix @ matrix.T
    expected: list[tuple[int, int, int]] = []
    for source_index, source_id in enumerate(group_ids):
        ranked = [
            (neighbor_index, float(similarities[source_index, neighbor_index]))
            for neighbor_index in range(len(group_ids))
            if neighbor_index != source_index
        ]
        ranked.sort(key=lambda item: (-item[1], group_ids[item[0]]))
        for rank, (neighbor_index, _cosine) in enumerate(ranked[:top_k], start=1):
            expected.append((source_id, group_ids[neighbor_index], rank))
    return expected


def test_blockwise_neighbors_match_naive_reference(tmp_path: Path) -> None:
    import random

    rng = random.Random(20260710)
    dim = 8
    count = 137
    group_ids = sorted(rng.sample(range(1, 10_000), count))
    vectors: list[tuple[float, ...]] = []
    for index in range(count):
        if index % 7 == 3:
            # Duplicate an earlier vector so cosine ties exercise the
            # ascending-group-id tie-break at the top-k boundary.
            vectors.append(vectors[index - 1])
            continue
        raw = [rng.uniform(-1.0, 1.0) for _ in range(dim)]
        vectors.append(db.normalize_vector(raw))

    path = tmp_path / "features.sqlite"
    with sqlite3.connect(path) as conn:
        conn.execute("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)")
        conn.execute("INSERT INTO meta(key, value) VALUES('schema_version', '2')")
    with db.connect(path) as conn:
        db.ensure_schema(conn)
        generation_id = db.ensure_generation(
            conn, "clap", "fake-clap", "fixture-sha", "fixture-revision", dim
        )
        for group_id, vector in zip(group_ids, vectors):
            db.upsert_embedding(conn, group_id, generation_id, vector)
        conn.commit()

        stored = [
            db.unpack_vector(row["vector"], dim)
            for row in conn.execute(
                "SELECT vector FROM embeddings ORDER BY content_group_id"
            ).fetchall()
        ]
        expected = _naive_neighbor_reference(group_ids, stored, top_k=10)

        inserted = db.rebuild_neighbors(conn, generation_id, top_k=10, block_size=17)

        actual = [
            (int(row["content_group_id"]), int(row["neighbor_group_id"]), int(row["rank"]))
            for row in conn.execute(
                "SELECT content_group_id, neighbor_group_id, rank FROM track_neighbors "
                "ORDER BY content_group_id, rank",
            ).fetchall()
        ]

    assert inserted == count * 10
    assert actual == expected
