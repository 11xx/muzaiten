#include "search/IndexCache.h"

#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/Schema.h"
#include "search/fold/Fold.h"

#include <QByteArray>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QHash>
#include <QSaveFile>
#include <QTemporaryFile>

#include <zstd.h>

#include <algorithm>
#include <cstdio>
#include <limits>

namespace Search::IndexCache {

namespace {

constexpr quint32 kMagic = 0x4D5A5349; // "MZSI"
constexpr int     kZstdLevel = 3;
constexpr auto    kDataStreamVersion = QDataStream::Qt_6_0;

// Records are stored in independently compressed chunks, so neither side ever
// holds more than one chunk's payload. A chunk closes at a record count or at
// kChunkTargetBytes, whichever comes first; the reader refuses any chunk that
// claims more than kMaxChunkBytes or kMaxChunkRecords, so a corrupt or
// tampered file cannot request an absurd allocation.
constexpr quint64 kMaxChunkBytes = 64ull * 1024 * 1024;
constexpr quint32 kMaxChunkRecords = 65536;

// The header's identity strings are short (an id and a file path); a longer
// declared length can only come from a damaged or tampered file.
constexpr quint32 kMaxHeaderStringBytes = 64 * 1024;

// Reads a QString only after checking its declared byte length, so the length
// field alone cannot make the stream allocate.
bool readBoundedString(QDataStream &s, QString &out)
{
    QIODevice *device = s.device();
    const qint64 start = device->pos();
    quint32 length = 0;
    s >> length;
    if (s.status() != QDataStream::Ok) return false;
    if (length != 0xFFFFFFFFu && length > kMaxHeaderStringBytes) return false;
    if (!device->seek(start)) return false;
    s >> out;
    return s.status() == QDataStream::Ok;
}

struct ZstdCCtxDeleter { void operator()(ZSTD_CCtx *ctx) const { ZSTD_freeCCtx(ctx); } };
struct ZstdDCtxDeleter { void operator()(ZSTD_DCtx *ctx) const { ZSTD_freeDCtx(ctx); } };

bool zstdCompressInto(ZSTD_CCtx *ctx, const QByteArray &raw, QByteArray &out)
{
    const size_t bound = ZSTD_compressBound(static_cast<size_t>(raw.size()));
    if (bound == 0 || bound > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    out.resize(static_cast<int>(bound));
    const size_t written = ctx
        ? ZSTD_compressCCtx(ctx, out.data(), bound, raw.constData(), static_cast<size_t>(raw.size()), kZstdLevel)
        : ZSTD_compress(out.data(), bound, raw.constData(), static_cast<size_t>(raw.size()), kZstdLevel);
    if (ZSTD_isError(written)) {
        out.clear();
        return false;
    }
    out.resize(static_cast<int>(written));
    return true;
}

bool zstdDecompressInto(ZSTD_DCtx *ctx, const QByteArray &blob, quint64 rawSize, QByteArray &out)
{
    if (blob.isEmpty() || rawSize == 0 || rawSize > kMaxChunkBytes) {
        return false;
    }
    out.resize(static_cast<int>(rawSize));
    const size_t written = ctx
        ? ZSTD_decompressDCtx(ctx, out.data(), static_cast<size_t>(rawSize),
                              blob.constData(), static_cast<size_t>(blob.size()))
        : ZSTD_decompress(out.data(), static_cast<size_t>(rawSize),
                          blob.constData(), static_cast<size_t>(blob.size()));
    if (ZSTD_isError(written) || written != static_cast<size_t>(rawSize)) {
        out.clear();
        return false;
    }
    return true;
}

void writeSignature(QDataStream &s, const CacheSignature &sig)
{
    s << sig.formatVersion << sig.foldVersion << sig.schemaVersion
      << sig.databaseId << sig.databasePath << sig.contentRevision << sig.contentToken
      << sig.coreGeneration << sig.coreWriterOrigin << sig.coreScopeDigest << sig.catalogueRevision;
}

bool readSignature(QDataStream &s, CacheSignature &sig)
{
    s >> sig.formatVersion;
    if (sig.formatVersion != kFormatVersion) return false;
    s >> sig.foldVersion >> sig.schemaVersion;
    if (!readBoundedString(s, sig.databaseId) || !readBoundedString(s, sig.databasePath)) return false;
    s >> sig.contentRevision;
    if (!readBoundedString(s, sig.contentToken)
        || !readBoundedString(s, sig.coreGeneration) || !readBoundedString(s, sig.coreWriterOrigin)
        || !readBoundedString(s, sig.coreScopeDigest)) return false;
    s >> sig.catalogueRevision;
    return s.status() == QDataStream::Ok && sig.valid();
}

void writeRecord(QDataStream &s, const SearchRecord &r)
{
    s << r.title << r.artistName << r.albumArtistName << r.albumTitle << r.date
      << r.filename << r.path
      << r.normTitle << r.normArtist << r.normAlbumArtist << r.normAlbum
      << r.normFilename << r.normPath
      << r.durationMs << static_cast<qint32>(r.rating0To100)
      << static_cast<qint32>(r.sampleRateHz) << static_cast<qint32>(r.bitrateKbps)
      << static_cast<qint32>(r.channels) << static_cast<qint32>(r.bitDepth) << r.codec
      << static_cast<qint32>(r.trackNumber) << static_cast<qint32>(r.discNumber)
      << r.fileMtime << r.fileSize << static_cast<quint8>(r.source)
      << bool(r.localFile) << bool(r.localCatalogue);
    if (r.localFile) {
        const auto &file = *r.localFile;
        const auto &observed = file.observed;
        s << file.id << file.placementVersion << qint64(observed.signature.size)
          << qint64(observed.signature.mtimeSeconds) << qint32(observed.signature.mtimeNanoseconds.value_or(-1))
          << quint64(observed.device) << quint64(observed.inode)
          << qint64(observed.ctimeSeconds) << qint32(observed.ctimeNanoseconds);
    }
    if (r.localCatalogue) {
        const auto &c = *r.localCatalogue;
        s << c.artistKey << c.albumKey << c.albumArtists << c.release << c.slot << c.recording
          << c.canonicalRecording << c.observedRecording << c.sourceLinks << c.playLinks;
    }
}

QString readString(QDataStream &s)
{
    QString v;
    s >> v;
    return v;
}

// Retained indexes share high-repetition strings. Ephemeral readers discard
// records as they stream, so they do not need a pool of every distinct value.
SearchRecord readRecord(QDataStream &s, QHash<QString, QString> *pool)
{
    const auto intern = [pool](const QString &v) {
        if (pool == nullptr || v.isEmpty()) {
            return v;
        }
        const auto it = pool->constFind(v);
        if (it != pool->constEnd()) {
            return it.value();
        }
        pool->insert(v, v);
        return v;
    };

    SearchRecord r;
    s >> r.title;
    r.artistName = intern(readString(s));
    r.albumArtistName = intern(readString(s));
    r.albumTitle = intern(readString(s));
    r.date = intern(readString(s));
    s >> r.filename >> r.path >> r.normTitle;
    r.normArtist = intern(readString(s));
    r.normAlbumArtist = intern(readString(s));
    r.normAlbum = intern(readString(s));
    s >> r.normFilename >> r.normPath;

    qint32 rating = 0, sampleRate = 0, bitrate = 0, channels = 0, bitDepth = 0, track = 0, disc = 0;
    quint8 source = 0;
    s >> r.durationMs >> rating >> sampleRate >> bitrate >> channels >> bitDepth;
    r.codec = intern(readString(s));
    s >> track >> disc >> r.fileMtime >> r.fileSize >> source;
    r.rating0To100 = rating;
    r.sampleRateHz = sampleRate;
    r.bitrateKbps = bitrate;
    r.channels = channels;
    r.bitDepth = bitDepth;
    r.trackNumber = track;
    r.discNumber = disc;
    r.source = source == static_cast<quint8>(TrackSource::Mpd) ? TrackSource::Mpd : TrackSource::Local;
    bool localFile = false, localCatalogue = false;
    s >> localFile >> localCatalogue;
    if (localFile) {
        auto &file = r.localFile.emplace();
        qint64 size = 0, mtime = 0, ctime = 0;
        qint32 mtimeNs = 0, ctimeNs = 0;
        quint64 device = 0, inode = 0;
        s >> file.id >> file.placementVersion >> size >> mtime >> mtimeNs >> device >> inode >> ctime >> ctimeNs;
        if (file.id.isEmpty() || file.placementVersion <= 0 || size < 0 || mtimeNs < -1
            || mtimeNs >= 1000000000 || ctimeNs < 0 || ctimeNs >= 1000000000) {
            s.setStatus(QDataStream::ReadCorruptData);
        }
        file.observed = {{size, mtime, mtimeNs < 0 ? std::nullopt : std::optional<int>(mtimeNs)},
            device, inode, ctime, ctimeNs};
    }
    if (localCatalogue) {
        auto &c = r.localCatalogue.emplace();
        c.artistKey = intern(readString(s));
        c.albumKey = intern(readString(s));
        s >> c.albumArtists;
        for (QString &artist : c.albumArtists) artist = intern(artist);
        c.release = intern(readString(s));
        s >> c.slot >> c.recording >> c.canonicalRecording >> c.observedRecording >> c.sourceLinks >> c.playLinks;
        if (!r.localFile || c.artistKey.isEmpty() || c.albumKey.isEmpty())
            s.setStatus(QDataStream::ReadCorruptData);
    }
    if (source > static_cast<quint8>(TrackSource::Mpd)) s.setStatus(QDataStream::ReadCorruptData);
    return r;
}

} // namespace

QString defaultPath()
{
    return QDir(AppPaths::cacheDir()).filePath(QStringLiteral("search-index.cache"));
}

CacheSignature currentSignature(const Database &db, bool mpdOnly)
{
    auto state = db.searchContentState(mpdOnly);
    return sourceSignature(std::move(state.databaseId), std::move(state.databasePath),
                           state.revision, std::move(state.revisionToken));
}

CacheSignature sourceSignature(QString databaseId, QString databasePath, qint64 revision,
                               QString contentToken)
{
    CacheSignature sig;
    sig.formatVersion  = kFormatVersion;
    sig.foldVersion    = Fold::cacheSignature();
    sig.schemaVersion  = Schema::currentVersion;
    sig.databaseId = std::move(databaseId);
    sig.databasePath = std::move(databasePath);
    sig.contentRevision = revision;
    sig.contentToken = std::move(contentToken);
    return sig;
}

QString mismatchReason(const CacheSignature &cached, const CacheSignature &current)
{
    if (!current.valid()) return QStringLiteral("invalid-source");
    if (!cached.valid()) return QStringLiteral("invalid-cache");
    if (cached.formatVersion != current.formatVersion) return QStringLiteral("format-version");
    if (cached.foldVersion != current.foldVersion) return QStringLiteral("fold-version");
    if (cached.schemaVersion != current.schemaVersion) return QStringLiteral("schema-version");
    if (cached.databaseId != current.databaseId) return QStringLiteral("database-identity");
    if (cached.databasePath != current.databasePath) return QStringLiteral("database-path");
    if (cached.coreGeneration != current.coreGeneration || cached.coreWriterOrigin != current.coreWriterOrigin
        || cached.coreScopeDigest != current.coreScopeDigest) return QStringLiteral("core-scope");
    if (cached.catalogueRevision != current.catalogueRevision) return QStringLiteral("catalogue-revision");
    if (cached.contentRevision != current.contentRevision
        || cached.contentToken != current.contentToken) return QStringLiteral("content-revision");
    return QStringLiteral("hit");
}

static bool writeCacheFromGenerator(const QString &path, const CacheSignature &signature,
                                    quint64 recordCount,
                                    const std::function<SearchRecord(quint64)> &at,
                                    const ChunkLimits &limits,
                                    const std::function<bool()> &cancelled)
{
    if ((cancelled && cancelled()) || !signature.valid() || signature.formatVersion != kFormatVersion
        || limits.records == 0 || limits.records > kMaxChunkRecords
        || limits.maxBytes == 0 || limits.maxBytes > kMaxChunkBytes
        || limits.targetBytes > limits.maxBytes
        || static_cast<quint64>(signature.databaseId.size()) * 2 > kMaxHeaderStringBytes
        || static_cast<quint64>(signature.databasePath.size()) * 2 > kMaxHeaderStringBytes
        || static_cast<quint64>(signature.contentToken.size()) * 2 > kMaxHeaderStringBytes) {
        return false;
    }

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QDataStream s(&file);
    s.setVersion(kDataStreamVersion);
    s << kMagic;
    writeSignature(s, signature);
    s << recordCount;

    std::unique_ptr<ZSTD_CCtx, ZstdCCtxDeleter> cctx(ZSTD_createCCtx());
    QByteArray raw;
    raw.reserve(static_cast<qsizetype>(std::min<quint64>(limits.targetBytes, 8ull * 1024 * 1024)));
    QByteArray compressed;
    quint32 count = 0;
    const auto flush = [&] {
        if (cancelled && cancelled()) return false;
        if (count == 0) return true;
        if (!zstdCompressInto(cctx.get(), raw, compressed) || compressed.isEmpty()) return false;
        s << count << static_cast<quint64>(raw.size()) << static_cast<quint64>(compressed.size());
        if (s.status() != QDataStream::Ok
            || s.writeRawData(compressed.constData(), compressed.size()) != compressed.size()) {
            return false;
        }
        raw.resize(0);
        count = 0;
        return true;
    };
    QByteArray serialized;
    for (quint64 i = 0; i < recordCount; ++i) {
        if (cancelled && cancelled()) {
            file.cancelWriting();
            return false;
        }
        const SearchRecord record = at(i);
        serialized.clear();
        {
            QDataStream one(&serialized, QIODevice::WriteOnly);
            one.setVersion(kDataStreamVersion);
            writeRecord(one, record);
            if (one.status() != QDataStream::Ok) {
                file.cancelWriting();
                return false;
            }
        }
        const auto size = static_cast<quint64>(serialized.size());
        if (size > limits.maxBytes
            || (static_cast<quint64>(raw.size()) + size > limits.maxBytes && !flush())) {
            file.cancelWriting();
            return false;
        }
        raw += serialized;
        ++count;
        if ((count == limits.records || static_cast<quint64>(raw.size()) >= limits.targetBytes)
            && !flush()) {
            file.cancelWriting();
            return false;
        }
    }
    if (!flush()) {
        file.cancelWriting();
        return false;
    }
    s << quint32(0);
    if (s.status() != QDataStream::Ok) {
        file.cancelWriting();
        return false;
    }
    return file.commit();
}

static bool writeCache(const QString &path, const CacheSignature &signature,
                       const QVector<SearchRecord> &records, const ChunkLimits &limits,
                       const std::function<bool()> &cancelled)
{
    return writeCacheFromGenerator(path, signature, static_cast<quint64>(records.size()),
        [&records](quint64 i) -> SearchRecord { return records[static_cast<qsizetype>(i)]; },
        limits, cancelled);
}

bool write(const QString &path, const CacheSignature &signature,
           const QVector<SearchRecord> &records, const ChunkLimits &limits)
{
    return writeCache(path, signature, records, limits, {});
}

PreparedWrite::PreparedWrite(QString destination, QString staged)
    : m_destination(std::move(destination)), m_staged(std::move(staged))
{
}

PreparedWrite::~PreparedWrite()
{
    if (!m_staged.isEmpty()) QFile::remove(m_staged);
}

bool PreparedWrite::publish()
{
    if (m_staged.isEmpty()) return false;
    // Both paths share a directory; rename replaces the cache atomically.
    if (std::rename(QFile::encodeName(m_staged).constData(),
                    QFile::encodeName(m_destination).constData()) != 0) return false;
    m_staged.clear();
    return true;
}

std::unique_ptr<PreparedWrite> prepare(
    const QString &path, const CacheSignature &signature,
    const QVector<SearchRecord> &records, const std::function<bool()> &cancelled,
    const ChunkLimits &limits)
{
    QTemporaryFile staged(path + QStringLiteral(".XXXXXX"));
    if (!staged.open()) return {};
    const QString stagedPath = staged.fileName();
    staged.close();
    if (!writeCache(stagedPath, signature, records, limits, cancelled)
        || (cancelled && cancelled())) return {};
    auto prepared = std::unique_ptr<PreparedWrite>(new PreparedWrite(path, stagedPath));
    staged.setAutoRemove(false);
    return prepared;
}

std::unique_ptr<PreparedWrite> prepareFromGenerator(
    const QString &path, const CacheSignature &signature, quint64 recordCount,
    const std::function<SearchRecord(quint64)> &at,
    const std::function<bool()> &cancelled, const ChunkLimits &limits)
{
    QTemporaryFile staged(path + QStringLiteral(".XXXXXX"));
    if (!staged.open()) return {};
    const QString stagedPath = staged.fileName();
    staged.close();
    if (!writeCacheFromGenerator(stagedPath, signature, recordCount, at, limits, cancelled)
        || (cancelled && cancelled())) return {};
    auto prepared = std::unique_ptr<PreparedWrite>(new PreparedWrite(path, stagedPath));
    staged.setAutoRemove(false);
    return prepared;
}

namespace {

bool forEachRecordImpl(const QString &path, CacheSignature *outSignature,
                       const std::function<void(SearchRecord)> &sink,
                       const std::function<void(quint64)> &onTotal,
                       const CacheSignature *expected, ReadMode mode, const std::function<bool()> &cancelled)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QDataStream s(&file);
    s.setVersion(kDataStreamVersion);

    quint32 magic = 0;
    s >> magic;
    if (magic != kMagic) return false;
    CacheSignature signature;
    const bool valid = readSignature(s, signature);
    if (outSignature != nullptr) *outSignature = signature;
    if (!valid || (expected != nullptr && signature != *expected)) return false;

    quint64 total = 0;
    s >> total;
    if (s.status() != QDataStream::Ok) return false;
    if (onTotal) onTotal(total);
    quint64 seen = 0;
    QHash<QString, QString> pool;
    QHash<QString, QString> *internPool = mode == ReadMode::Interned ? &pool : nullptr;
    std::unique_ptr<ZSTD_DCtx, ZstdDCtxDeleter> dctx(ZSTD_createDCtx());
    QByteArray compressed;
    QByteArray raw;
    while (true) {
        if (cancelled && cancelled()) return false;
        quint32 count = 0;
        s >> count;
        if (s.status() != QDataStream::Ok) return false;
        if (count == 0) return seen == total && s.atEnd();
        quint64 rawSize = 0, compressedSize = 0;
        s >> rawSize >> compressedSize;
        if (s.status() != QDataStream::Ok || count > kMaxChunkRecords
            || count > total - seen || rawSize == 0 || rawSize > kMaxChunkBytes
            || compressedSize == 0 || compressedSize > ZSTD_compressBound(kMaxChunkBytes)
            || compressedSize > static_cast<quint64>(file.bytesAvailable())) return false;
        compressed.resize(static_cast<qsizetype>(compressedSize));
        if (s.readRawData(compressed.data(), compressed.size()) != compressed.size()) return false;
        if (!zstdDecompressInto(dctx.get(), compressed, rawSize, raw) || raw.isEmpty()) return false;
        QDataStream chunk(raw);
        chunk.setVersion(kDataStreamVersion);
        for (quint32 i = 0; i < count; ++i) {
            if (cancelled && cancelled()) return false;
            SearchRecord rec = readRecord(chunk, internPool);
            const bool coreLocal = !signature.coreGeneration.isEmpty() && rec.source == TrackSource::Local;
            if (chunk.status() != QDataStream::Ok || coreLocal != rec.localFile.has_value()) return false;
            sink(std::move(rec));
        }
        if (!chunk.atEnd()) return false;
        seen += count;
    }
}

} // namespace

bool readHeaderSignature(const QString &path, CacheSignature *outSignature)
{
    if (outSignature) *outSignature = {};
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return false;
    QDataStream s(&file);
    s.setVersion(kDataStreamVersion);
    quint32 magic = 0;
    s >> magic;
    if (s.status() != QDataStream::Ok || magic != kMagic) return false;
    CacheSignature sig;
    const bool valid = readSignature(s, sig);
    if (outSignature) *outSignature = sig;
    return valid && sig.valid();
}

bool forEachRecord(const QString &path, CacheSignature *outSignature,
                   const std::function<void(SearchRecord)> &sink,
                   const CacheSignature *expected, ReadMode mode, const std::function<bool()> &cancelled)
{
    return forEachRecordImpl(path, outSignature, sink, {}, expected, mode, cancelled);
}

Loaded read(const QString &path, const std::function<bool()> &cancelled)
{
    Loaded result;
    QVector<SearchRecord> records;
    CacheSignature signature;
    const bool ok = forEachRecordImpl(
        path, &signature,
        [&records](SearchRecord rec) { records.push_back(std::move(rec)); },
        [&records](quint64 total) {
            records.reserve(static_cast<qsizetype>(std::min<quint64>(total, 500000)));
        },
        nullptr, ReadMode::Interned, cancelled);
    if (!ok) {
        return result;
    }
    result.ok = true;
    result.signature = signature;
    result.records = std::move(records);
    return result;
}

} // namespace Search::IndexCache
