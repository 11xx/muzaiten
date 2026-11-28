#pragma once

// On-disk cache of the folded search index.
//
// Building the in-memory index means reading every track from the library DB
// and folding its fields (CJK romanization, sort-reading enrichment) — the
// expensive part. This cache stores the already-folded SearchRecords so a warm
// start skips both the read and the fold. The streaming TrackSearchCursor is
// the builder (and the cold-start fallback); this is the fast path the GUI and
// muzaitenctl both load.
//
// Freshness uses a trigger-maintained source revision, database identity/path,
// and format/fold/schema versions. Signature reads do not scan library rows.
// Builders read the signature and records under one SQLite read snapshot.

#include "search/SearchRecord.h"

#include <QString>
#include <QVector>
#include <QtTypes>

#include <functional>
#include <memory>

class Database;

namespace Search {

struct CacheSignature {
    quint32 formatVersion = 0;   // on-disk record layout (IndexCache::kFormatVersion)
    quint32 foldVersion = 0;     // fold pipeline and tables (Fold::cacheSignature())
    qint32  schemaVersion = 0;   // library DB schema (Schema::currentVersion)
    QString databaseId;
    QString databasePath;
    qint64 contentRevision = -1;
    QString contentToken;
    QString coreGeneration;
    QString coreWriterOrigin;
    QString coreScopeDigest;
    qint64 catalogueRevision = -1;

    bool valid() const
    {
        return !databaseId.isEmpty() && !databasePath.isEmpty() && contentRevision >= 0
            && (coreGeneration.isEmpty() ? catalogueRevision == -1 && coreWriterOrigin.isEmpty() && coreScopeDigest.isEmpty()
                                         : catalogueRevision >= 0 && !coreWriterOrigin.isEmpty() && coreScopeDigest.size() == 64);
    }

    bool operator==(const CacheSignature &other) const = default;
};

namespace IndexCache {

// Layout version of the serialized record stream; bump on any field change.
inline constexpr quint32 kFormatVersion = 7;

// Default cache file under AppPaths::cacheDir().
QString defaultPath();

// The signature describing the DB's search row set as it stands now.
CacheSignature currentSignature(const Database &db, bool mpdOnly = false);
CacheSignature sourceSignature(QString databaseId, QString databasePath, qint64 revision,
                               QString contentToken = {});
QString mismatchReason(const CacheSignature &cached, const CacheSignature &current);

// How the writer cuts records into chunks: a chunk closes at `records`
// records or `targetBytes` serialized, and never exceeds `maxBytes` (a record
// larger than that makes the cache unwritable). Tests pass small values.
struct ChunkLimits {
    quint32 records = 4096;
    quint64 targetBytes = 4ull * 1024 * 1024;
    quint64 maxBytes = 64ull * 1024 * 1024;
};

// Atomically write the folded records + signature in zstd-compressed chunks.
// Returns false on any I/O or encoding error (caller falls back to a live build).
bool write(const QString &path, const CacheSignature &signature,
           const QVector<SearchRecord> &records, const ChunkLimits &limits = {});

// A complete cache staged beside its destination. Destruction discards it;
// publish atomically replaces the destination after the caller checks freshness.
class PreparedWrite {
public:
    PreparedWrite(const PreparedWrite &) = delete;
    PreparedWrite &operator=(const PreparedWrite &) = delete;
    ~PreparedWrite();
    bool publish();

private:
    friend std::unique_ptr<PreparedWrite> prepare(
        const QString &, const CacheSignature &, const QVector<SearchRecord> &,
        const std::function<bool()> &, const ChunkLimits &);
    friend std::unique_ptr<PreparedWrite> prepareFromGenerator(
        const QString &, const CacheSignature &, quint64,
        const std::function<SearchRecord(quint64)> &,
        const std::function<bool()> &, const ChunkLimits &);
    PreparedWrite(QString destination, QString staged);
    QString m_destination;
    QString m_staged;
};

// Serialization and compression run on the calling thread. Cancellation is
// checked between records/chunks. The result can be published on another thread.
std::unique_ptr<PreparedWrite> prepare(
    const QString &path, const CacheSignature &signature,
    const QVector<SearchRecord> &records, const std::function<bool()> &cancelled = {},
    const ChunkLimits &limits = {});

// Streaming prepare that pulls one SearchRecord at a time (e.g. from a mapped
// CatalogueSnapshot) without materializing the full record vector in RAM.
std::unique_ptr<PreparedWrite> prepareFromGenerator(
    const QString &path, const CacheSignature &signature, quint64 recordCount,
    const std::function<SearchRecord(quint64)> &at,
    const std::function<bool()> &cancelled = {},
    const ChunkLimits &limits = {});

struct Loaded {
    bool ok = false;            // false if missing / unreadable / corrupt
    CacheSignature signature;   // the signature the cache was written with
    QVector<SearchRecord> records;
};

// Read only the magic and CacheSignature header without reading record chunks.
// Returns false if the file is missing, unreadable, or has an invalid header.
bool readHeaderSignature(const QString &path, CacheSignature *outSignature);

// Read the cache. ok=false if the file is absent or fails integrity checks.
// Does NOT consult the database — the caller compares loaded.signature against
// currentSignature(db) to decide freshness.
Loaded read(const QString &path, const std::function<bool()> &cancelled = {});

// Streaming read: invokes `sink` for each record as it is deserialized, so a
// consumer (e.g. the fzf picker) can start using rows immediately instead of
// waiting for the whole file. Returns false if the file is absent/corrupt
// (some records may already have been sunk on a mid-stream failure). When
// `outSignature` is non-null it receives the stored signature. `expected`, when
// provided, is checked on the same open file before any records are emitted.
// Ephemeral mode leaves repeated strings independent for consumers that discard
// each record as it arrives. Readers retaining all records use shared interning.
enum class ReadMode { Interned, Ephemeral };
bool forEachRecord(const QString &path, CacheSignature *outSignature,
                   const std::function<void(SearchRecord)> &sink,
                   const CacheSignature *expected = nullptr,
                   ReadMode mode = ReadMode::Interned, const std::function<bool()> &cancelled = {});

} // namespace IndexCache
} // namespace Search
