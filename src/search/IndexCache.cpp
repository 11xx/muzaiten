#include "search/IndexCache.h"

#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/Schema.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "search/fold/Fold.h"

#include <QByteArray>
#include <QDataStream>
#include <QHash>
#include <QIODevice>

#include <zstd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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

std::string encodePath(const QString &path)
{
    const QByteArray utf8 = path.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

class ScopedFd final {
public:
    explicit ScopedFd(int fd = -1) noexcept : m_fd(fd) {}
    ~ScopedFd() { close(); }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;

    int get() const noexcept { return m_fd; }
    bool valid() const noexcept { return m_fd >= 0; }
    void reset(int fd = -1) noexcept
    {
        close();
        m_fd = fd;
    }
    bool close() noexcept
    {
        if (m_fd < 0) return true;
        const int rc = ::close(m_fd);
        m_fd = -1;
        return rc == 0;
    }

private:
    int m_fd = -1;
};

bool writeAll(int fd, const void *data, std::size_t size) noexcept
{
    const auto *p = static_cast<const unsigned char *>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t n = ::write(fd, p + offset, size - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

bool fsyncFd(int fd) noexcept
{
    for (;;) {
        if (::fsync(fd) == 0) return true;
        if (errno == EINTR) continue;
        return false;
    }
}

class FdReader final {
public:
    explicit FdReader(int fd, quint64 fileSize) noexcept
        : m_fd(fd), m_fileSize(fileSize)
    {
    }

    quint64 remaining() const noexcept
    {
        return m_offset <= m_fileSize ? (m_fileSize - m_offset) : 0;
    }

    bool atEnd() noexcept
    {
        if (m_bufPos < m_bufLen) return false;
        unsigned char probe = 0;
        for (;;) {
            const ssize_t n = ::read(m_fd, &probe, 1);
            if (n == 0) return true;
            if (n > 0) {
                m_buf[0] = probe;
                m_bufPos = 0;
                m_bufLen = 1;
                return false;
            }
            if (errno == EINTR) continue;
            return false;
        }
    }

    bool readExact(void *dest, std::size_t size) noexcept
    {
        auto *out = static_cast<unsigned char *>(dest);
        while (size > 0) {
            if (m_bufPos < m_bufLen) {
                const std::size_t avail = m_bufLen - m_bufPos;
                const std::size_t take = std::min(avail, size);
                std::memcpy(out, m_buf + m_bufPos, take);
                m_bufPos += take;
                out += take;
                size -= take;
                m_offset += take;
                continue;
            }
            if (size >= sizeof(m_buf)) {
                const ssize_t n = ::read(m_fd, out, size);
                if (n > 0) {
                    const auto count = static_cast<std::size_t>(n);
                    out += count;
                    size -= count;
                    m_offset += count;
                    continue;
                }
                if (n < 0 && errno == EINTR) continue;
                return false;
            }
            const ssize_t n = ::read(m_fd, m_buf, sizeof(m_buf));
            if (n > 0) {
                m_bufPos = 0;
                m_bufLen = static_cast<std::size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        return true;
    }

    bool readU32(quint32 &out) noexcept
    {
        unsigned char b[4]{};
        if (!readExact(b, 4)) return false;
        out = (static_cast<quint32>(b[0]) << 24)
            | (static_cast<quint32>(b[1]) << 16)
            | (static_cast<quint32>(b[2]) << 8)
            | static_cast<quint32>(b[3]);
        return true;
    }

    bool readI32(qint32 &out) noexcept
    {
        quint32 u = 0;
        if (!readU32(u)) return false;
        out = static_cast<qint32>(u);
        return true;
    }

    bool readU64(quint64 &out) noexcept
    {
        unsigned char b[8]{};
        if (!readExact(b, 8)) return false;
        out = (static_cast<quint64>(b[0]) << 56)
            | (static_cast<quint64>(b[1]) << 48)
            | (static_cast<quint64>(b[2]) << 40)
            | (static_cast<quint64>(b[3]) << 32)
            | (static_cast<quint64>(b[4]) << 24)
            | (static_cast<quint64>(b[5]) << 16)
            | (static_cast<quint64>(b[6]) << 8)
            | static_cast<quint64>(b[7]);
        return true;
    }

    bool readI64(qint64 &out) noexcept
    {
        quint64 u = 0;
        if (!readU64(u)) return false;
        out = static_cast<qint64>(u);
        return true;
    }

    bool readBoundedString(QString &out)
    {
        quint32 byteLen = 0;
        if (!readU32(byteLen)) return false;
        if (byteLen == 0xFFFFFFFFu) {
            out = QString();
            return true;
        }
        if (byteLen > kMaxHeaderStringBytes || (byteLen % 2u) != 0u) {
            return false;
        }
        if (byteLen == 0) {
            out = QStringLiteral("");
            return true;
        }
        std::vector<unsigned char> raw(byteLen);
        if (!readExact(raw.data(), byteLen)) return false;
        const qsizetype units = static_cast<qsizetype>(byteLen / 2u);
        out.resize(units);
        auto *dst = reinterpret_cast<char16_t *>(out.data());
        for (qsizetype i = 0; i < units; ++i) {
            dst[i] = static_cast<char16_t>(
                (static_cast<unsigned int>(raw[static_cast<std::size_t>(i * 2)]) << 8u)
                | static_cast<unsigned int>(raw[static_cast<std::size_t>(i * 2 + 1)]));
        }
        return true;
    }

private:
    int m_fd = -1;
    quint64 m_fileSize = 0;
    quint64 m_offset = 0;
    unsigned char m_buf[16384]{};
    std::size_t m_bufPos = 0;
    std::size_t m_bufLen = 0;
};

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

bool readSignature(FdReader &r, CacheSignature &sig)
{
    if (!r.readU32(sig.formatVersion) || sig.formatVersion != kFormatVersion) return false;
    if (!r.readU32(sig.foldVersion) || !r.readI32(sig.schemaVersion)) return false;
    if (!r.readBoundedString(sig.databaseId) || !r.readBoundedString(sig.databasePath)) return false;
    if (!r.readI64(sig.contentRevision)) return false;
    if (!r.readBoundedString(sig.contentToken)
        || !r.readBoundedString(sig.coreGeneration) || !r.readBoundedString(sig.coreWriterOrigin)
        || !r.readBoundedString(sig.coreScopeDigest)) return false;
    if (!r.readI64(sig.catalogueRevision)) return false;
    return sig.valid();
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

bool createUniqueSibling(const QString &destinationPath, ScopedFd &fdOut, QString &stagedPathOut)
{
    const std::string base = encodePath(destinationPath);
    if (base.empty()) return false;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const std::string candidate = base + "." + muzaiten::native::randomHex(6) + ".tmp";
        const int fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) {
            fdOut.reset(fd);
            stagedPathOut = QString::fromUtf8(candidate.data(), static_cast<qsizetype>(candidate.size()));
            return true;
        }
        if (errno != EEXIST) {
            return false;
        }
    }
    return false;
}

bool writeStagedFromGenerator(int fd, const CacheSignature &signature,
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

    {
        QByteArray header;
        QDataStream s(&header, QIODevice::WriteOnly);
        s.setVersion(kDataStreamVersion);
        s << kMagic;
        writeSignature(s, signature);
        s << recordCount;
        if (s.status() != QDataStream::Ok
            || !writeAll(fd, header.constData(), static_cast<std::size_t>(header.size()))) {
            return false;
        }
    }

    std::unique_ptr<ZSTD_CCtx, ZstdCCtxDeleter> cctx(ZSTD_createCCtx());
    QByteArray raw;
    raw.reserve(static_cast<qsizetype>(std::min<quint64>(limits.targetBytes, 8ull * 1024 * 1024)));
    QByteArray compressed;
    QByteArray chunkHeader;
    quint32 count = 0;
    const auto flush = [&] {
        if (cancelled && cancelled()) return false;
        if (count == 0) return true;
        if (!zstdCompressInto(cctx.get(), raw, compressed) || compressed.isEmpty()) return false;
        chunkHeader.clear();
        {
            QDataStream s(&chunkHeader, QIODevice::WriteOnly);
            s.setVersion(kDataStreamVersion);
            s << count << static_cast<quint64>(raw.size()) << static_cast<quint64>(compressed.size());
            if (s.status() != QDataStream::Ok) return false;
        }
        if (!writeAll(fd, chunkHeader.constData(), static_cast<std::size_t>(chunkHeader.size()))
            || !writeAll(fd, compressed.constData(), static_cast<std::size_t>(compressed.size()))) {
            return false;
        }
        raw.resize(0);
        count = 0;
        return true;
    };
    QByteArray serialized;
    for (quint64 i = 0; i < recordCount; ++i) {
        if (cancelled && cancelled()) {
            return false;
        }
        const SearchRecord record = at(i);
        serialized.clear();
        {
            QDataStream one(&serialized, QIODevice::WriteOnly);
            one.setVersion(kDataStreamVersion);
            writeRecord(one, record);
            if (one.status() != QDataStream::Ok) {
                return false;
            }
        }
        const auto size = static_cast<quint64>(serialized.size());
        if (size > limits.maxBytes
            || (static_cast<quint64>(raw.size()) + size > limits.maxBytes && !flush())) {
            return false;
        }
        raw += serialized;
        ++count;
        if ((count == limits.records || static_cast<quint64>(raw.size()) >= limits.targetBytes)
            && !flush()) {
            return false;
        }
    }
    if (!flush()) {
        return false;
    }
    {
        QByteArray trailer;
        QDataStream s(&trailer, QIODevice::WriteOnly);
        s.setVersion(kDataStreamVersion);
        s << quint32(0);
        if (s.status() != QDataStream::Ok
            || !writeAll(fd, trailer.constData(), static_cast<std::size_t>(trailer.size()))) {
            return false;
        }
    }
    return fsyncFd(fd);
}

} // namespace

QString defaultPath()
{
    const std::filesystem::path p = std::filesystem::path(encodePath(AppPaths::cacheDir())) / "search-index.cache";
    const std::string s = p.string();
    return QString::fromUtf8(s.data(), static_cast<qsizetype>(s.size()));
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

bool write(const QString &path, const CacheSignature &signature,
           const QVector<SearchRecord> &records, const ChunkLimits &limits)
{
    auto prepared = prepare(path, signature, records, {}, limits);
    return prepared && prepared->publish();
}

PreparedWrite::PreparedWrite(QString destination, QString staged)
    : m_destination(std::move(destination)), m_staged(std::move(staged))
{
}

PreparedWrite::~PreparedWrite()
{
    if (!m_staged.isEmpty()) {
        ::unlink(encodePath(m_staged).c_str());
    }
}

bool PreparedWrite::publish()
{
    if (m_staged.isEmpty()) return false;
    const std::string src = encodePath(m_staged);
    const std::string dst = encodePath(m_destination);
    // Both paths share a directory; rename replaces the cache atomically.
    if (std::rename(src.c_str(), dst.c_str()) != 0) return false;
    m_staged.clear();
    const std::filesystem::path parent = std::filesystem::path(dst).parent_path();
    if (!parent.empty()) {
        (void)muzaiten::native::fsyncDir(parent);
    }
    return true;
}

std::unique_ptr<PreparedWrite> prepare(
    const QString &path, const CacheSignature &signature,
    const QVector<SearchRecord> &records, const std::function<bool()> &cancelled,
    const ChunkLimits &limits)
{
    return prepareFromGenerator(
        path, signature, static_cast<quint64>(records.size()),
        [&records](quint64 i) -> SearchRecord { return records[static_cast<qsizetype>(i)]; },
        cancelled, limits);
}

std::unique_ptr<PreparedWrite> prepareFromGenerator(
    const QString &path, const CacheSignature &signature, quint64 recordCount,
    const std::function<SearchRecord(quint64)> &at,
    const std::function<bool()> &cancelled, const ChunkLimits &limits)
{
    ScopedFd fd;
    QString stagedPath;
    if (!createUniqueSibling(path, fd, stagedPath)) return {};
    const bool ok = writeStagedFromGenerator(fd.get(), signature, recordCount, at, limits, cancelled)
        && fd.close()
        && !(cancelled && cancelled());
    if (!ok) {
        fd.close();
        ::unlink(encodePath(stagedPath).c_str());
        return {};
    }
    return std::unique_ptr<PreparedWrite>(new PreparedWrite(path, std::move(stagedPath)));
}

namespace {

bool forEachRecordImpl(const QString &path, CacheSignature *outSignature,
                       const std::function<void(SearchRecord)> &sink,
                       const std::function<void(quint64)> &onTotal,
                       const CacheSignature *expected, ReadMode mode, const std::function<bool()> &cancelled)
{
    const std::string encoded = encodePath(path);
    ScopedFd fd(::open(encoded.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd.valid()) return false;
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;

    FdReader reader(fd.get(), static_cast<quint64>(st.st_size));
    quint32 magic = 0;
    if (!reader.readU32(magic) || magic != kMagic) return false;
    CacheSignature signature;
    const bool valid = readSignature(reader, signature);
    if (outSignature != nullptr) *outSignature = signature;
    if (!valid || (expected != nullptr && signature != *expected)) return false;

    quint64 total = 0;
    if (!reader.readU64(total)) return false;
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
        if (!reader.readU32(count)) return false;
        if (count == 0) return seen == total && reader.atEnd();
        quint64 rawSize = 0, compressedSize = 0;
        if (!reader.readU64(rawSize) || !reader.readU64(compressedSize)) return false;
        if (count > kMaxChunkRecords
            || count > total - seen || rawSize == 0 || rawSize > kMaxChunkBytes
            || compressedSize == 0 || compressedSize > ZSTD_compressBound(kMaxChunkBytes)
            || compressedSize > reader.remaining()) return false;
        compressed.resize(static_cast<qsizetype>(compressedSize));
        if (!reader.readExact(compressed.data(), static_cast<std::size_t>(compressedSize))) return false;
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
    const std::string encoded = encodePath(path);
    ScopedFd fd(::open(encoded.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd.valid()) return false;
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;
    FdReader reader(fd.get(), static_cast<quint64>(st.st_size));
    quint32 magic = 0;
    if (!reader.readU32(magic) || magic != kMagic) return false;
    CacheSignature sig;
    const bool valid = readSignature(reader, sig);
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
