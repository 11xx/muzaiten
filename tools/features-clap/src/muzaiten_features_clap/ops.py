from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import math
from pathlib import Path
from typing import Callable, Mapping, Sequence

from . import db
from .embedder import AudioDecodeError, Embedder


@dataclass(frozen=True)
class ScanResult:
    groups: int
    embedded: int
    skipped: int
    failed: int
    timings: dict[str, dict[str, float | int]]

    def as_dict(self) -> dict[str, object]:
        return {
            "groups": self.groups,
            "embedded": self.embedded,
            "skipped": self.skipped,
            "failed": self.failed,
            "timings": self.timings,
        }


def _timing_stats(values: Sequence[float], count_key: str) -> dict[str, float | int]:
    if not values:
        return {
            count_key: 0,
            "total": 0.0,
            "mean": 0.0,
            "p50": 0.0,
            "p95": 0.0,
        }
    ordered = sorted(values)
    total = sum(ordered)

    def percentile(fraction: float) -> float:
        return ordered[math.ceil(fraction * len(ordered)) - 1]

    return {
        count_key: len(ordered),
        "total": total,
        "mean": total / len(ordered),
        "p50": percentile(0.50),
        "p95": percentile(0.95),
    }


def _scan_timings(embedder: Embedder) -> dict[str, dict[str, float | int]]:
    raw = getattr(embedder, "scan_timings", {})
    if callable(raw):
        raw = raw()
    timings = raw if isinstance(raw, Mapping) else {}
    decode = timings.get("decode_ms", ())
    infer = timings.get("infer_ms", ())
    decode_values = [float(value) for value in decode] if isinstance(decode, Sequence) else []
    infer_values = [float(value) for value in infer] if isinstance(infer, Sequence) else []
    return {
        "decode_ms": _timing_stats(decode_values, "count"),
        "infer_ms": _timing_stats(infer_values, "batches"),
    }


def _split_audio_api(embedder: Embedder) -> tuple[Callable[..., object], Callable[..., object]] | None:
    decode = getattr(embedder, "decode_audio_paths", None)
    infer = getattr(embedder, "embed_audio_data", None)
    if not callable(decode) or not callable(infer):
        return None
    return decode, infer


def _decodable(
    batch: Sequence[db.Representative],
    decode: Callable[[Sequence[db.Representative]], Sequence[object]],
) -> tuple[list[db.Representative], list[object]]:
    """Decode a batch, leaving out the files that cannot be decoded.

    A failure does not say which file it belongs to, so the files of a failed
    batch are decoded one at a time.
    """
    try:
        return list(batch), list(decode(batch))
    except AudioDecodeError:
        if len(batch) == 1:
            return [], []
    kept: list[db.Representative] = []
    results: list[object] = []
    for item in batch:
        try:
            results.extend(decode([item]))
        except AudioDecodeError:
            continue
        kept.append(item)
    return kept, results


def scan(
    features_path: Path,
    embedder: Embedder,
    limit: int | None = None,
    batch_size: int = 8,
    progress: Callable[[int, int], None] | None = None,
    canceled: Callable[[], bool] | None = None,
    capability: str = "clap",
    checkpoint_sha256: str = "unknown",
    feature_revision: str = "unknown",
    vector_dim: int | None = None,
    provider_path: str | None = None,
    provider_version: str | None = None,
) -> ScanResult:
    if batch_size < 1:
        raise ValueError("batch size must be at least 1")
    reset_timings = getattr(embedder, "reset_scan_timings", None)
    if callable(reset_timings):
        reset_timings()
    with db.connect(features_path) as conn:
        db.ensure_schema(conn)
        dimension = vector_dim if vector_dim is not None else int(getattr(embedder, "dimension", 512))
        generation_id = db.ensure_generation(
            conn,
            capability,
            embedder.model,
            checkpoint_sha256,
            feature_revision,
            dimension,
            provider_path,
            provider_version,
        )
        representatives = db.representative_groups(conn, limit=limit)
        existing = db.existing_embedding_groups(conn, generation_id)
        recorded = db.embedding_sources(conn, generation_id)
        embedded = 0
        failed = 0

        def reusable(source: db.Representative) -> bool:
            if source.content_group_id not in existing:
                return False
            proof = recorded.get(source.content_group_id)
            if source.source_version is None:
                return proof is None
            if proof is None or not source.source_is_current():
                return False
            path, version, key = proof
            return (
                path == str(source.path) and db.same_file_version(version, source.source_version)
            ) or bool(key and key == source.source_key)

        pending = [representative for representative in representatives if not reusable(representative)]
        if progress is not None:
            progress(0, len(pending))
        split_api = _split_audio_api(embedder)
        batches = [pending[start : start + batch_size] for start in range(0, len(pending), batch_size)]

        def current_sources(batch: Sequence[db.Representative]) -> set[int]:
            return {item.content_group_id for item in batch if item.source_is_current()}

        def write_batch(
            batch: Sequence[db.Representative],
            vectors: Sequence[Sequence[float]],
            sources: set[int],
            unreadable: int,
        ) -> None:
            nonlocal embedded, failed
            if len(vectors) != len(batch):
                raise RuntimeError(
                    f"embedder returned {len(vectors)} vectors for {len(batch)} audio paths"
                )
            for representative, vector in zip(batch, vectors, strict=True):
                db.upsert_embedding(
                    conn,
                    representative.content_group_id,
                    generation_id,
                    vector,
                )
                if representative.content_group_id in sources and representative.source_is_current():
                    db.record_embedding_source(conn, generation_id, representative)
                embedded += 1
            # Each batch is a durable resume point: a later decode/model failure
            # leaves completed work available for the next scan to skip.
            conn.commit()
            # A file that cannot be decoded keeps whatever embedding its group
            # already has, and the next scan tries it again.
            failed += unreadable
            if progress is not None:
                progress(embedded + failed, len(pending))

        if split_api is None:
            for batch in batches:
                if canceled is not None and canceled():
                    raise InterruptedError("semantic scan canceled")
                sources = current_sources(batch)
                kept, vectors = _decodable(
                    batch,
                    lambda items: embedder.embed_audio_paths(
                        [item.path for item in items],
                        [item.duration_ms for item in items],
                    ),
                )
                write_batch(kept, vectors, sources, len(batch) - len(kept))  # type: ignore[arg-type]
        elif batches:
            decode, infer = split_api
            if canceled is not None and canceled():
                raise InterruptedError("semantic scan canceled")
            def decode_batch(batch: Sequence[db.Representative]):
                sources = current_sources(batch)
                kept, audio = _decodable(
                    batch,
                    lambda items: decode(  # type: ignore[arg-type,return-value]
                        [item.path for item in items], [item.duration_ms for item in items]
                    ),
                )
                return kept, audio, sources

            with ThreadPoolExecutor(max_workers=1) as lookahead:
                decoded = lookahead.submit(decode_batch, batches[0])
                for index, batch in enumerate(batches):
                    if canceled is not None and canceled():
                        raise InterruptedError("semantic scan canceled")
                    kept, waveforms, sources = decoded.result()
                    if index + 1 < len(batches):
                        decoded = lookahead.submit(decode_batch, batches[index + 1])
                    vectors = (
                        [db.normalize_vector(vector) for vector in infer(waveforms)] if kept else []
                    )
                    write_batch(kept, vectors, sources, len(batch) - len(kept))
        skipped = len(representatives) - len(pending)
        if limit is None and embedded + skipped == len(representatives):
            db.complete_generation(conn, generation_id)
        return ScanResult(len(representatives), embedded, skipped, failed, _scan_timings(embedder))


def neighbors(
    features_path: Path,
    model: str,
    version: str,
    top_k: int = 100,
    progress: Callable[[int, int], None] | None = None,
    canceled: Callable[[], bool] | None = None,
) -> int:
    with db.connect(features_path) as conn:
        db.ensure_schema(conn)
        row = conn.execute(
            "SELECT id FROM semantic_generations WHERE active <> 0 ORDER BY id DESC LIMIT 1"
        ).fetchone()
        if row is None:
            raise ValueError("features.sqlite has no active semantic generation")
        return db.rebuild_neighbors(
            conn,
            int(row["id"]),
            top_k=top_k,
            progress=progress,
            canceled=canceled,
        )


def status(features_path: Path, model: str, version: str) -> db.Status:
    with db.connect(features_path) as conn:
        return db.status(conn, model, version)


def query_embedding(text: str, embedder: Embedder) -> tuple[float, ...]:
    return db.normalize_vector(embedder.embed_text(text))
