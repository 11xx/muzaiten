#include "search/IndexCache.h"

#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/Schema.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Utf8.h"
#include "search/fold/Fold.h"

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

constexpr std::uint32_t kMagic = 0x4D5A5349; // "MZSI"
constexpr int           kZstdLevel = 3;

constexpr std::uint64_t kMaxChunkBytes = 64ull * 1024 * 1024;
constexpr std::uint32_t kMaxChunkRecords = 65536;
constexpr std::uint32_t kMaxHeaderStringBytes = 64 * 1024;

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
    explicit FdReader(int fd, std::uint64_t fileSize) noexcept
        : m_fd(fd), m_fileSize(fileSize)
    {
    }

    std::uint64_t remaining() const noexcept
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

    bool readU32(std::uint32_t &out) noexcept
    {
        unsigned char b[4]{};
        if (!readExact(b, 4)) return false;
        out = (static_cast<std::uint32_t>(b[0]) << 24)
            | (static_cast<std::uint32_t>(b[1]) << 16)
            | (static_cast<std::uint32_t>(b[2]) << 8)
            | static_cast<std::uint32_t>(b[3]);
        return true;
    }

    bool readI32(std::int32_t &out) noexcept
    {
        std::uint32_t u = 0;
        if (!readU32(u)) return false;
        out = static_cast<std::int32_t>(u);
        return true;
    }

    bool readU64(std::uint64_t &out) noexcept
    {
        unsigned char b[8]{};
        if (!readExact(b, 8)) return false;
        out = (static_cast<std::uint64_t>(b[0]) << 56)
            | (static_cast<std::uint64_t>(b[1]) << 48)
            | (static_cast<std::uint64_t>(b[2]) << 40)
            | (static_cast<std::uint64_t>(b[3]) << 32)
            | (static_cast<std::uint64_t>(b[4]) << 24)
            | (static_cast<std::uint64_t>(b[5]) << 16)
            | (static_cast<std::uint64_t>(b[6]) << 8)
            | static_cast<std::uint64_t>(b[7]);
        return true;
    }

    bool readI64(std::int64_t &out) noexcept
    {
        std::uint64_t u = 0;
        if (!readU64(u)) return false;
        out = static_cast<std::int64_t>(u);
        return true;
    }

    bool readBoundedString(std::string &out)
    {
        std::uint32_t byteLen = 0;
        if (!readU32(byteLen)) return false;
        if (byteLen == 0xFFFFFFFFu || byteLen == 0) {
            out.clear();
            return true;
        }
        if (byteLen > kMaxHeaderStringBytes || (byteLen % 2u) != 0u) {
            return false;
        }
        std::vector<unsigned char> raw(byteLen);
        if (!readExact(raw.data(), byteLen)) return false;
        const std::size_t units = byteLen / 2u;
        std::u16string wide(units, u'\0');
        for (std::size_t i = 0; i < units; ++i) {
            wide[i] = static_cast<char16_t>(
                (static_cast<unsigned int>(raw[i * 2]) << 8u)
                | static_cast<unsigned int>(raw[i * 2 + 1]));
        }
        out = muzaiten::native::utf16ToUtf8(wide);
        return true;
    }

private:
    int m_fd = -1;
    std::uint64_t m_fileSize = 0;
    std::uint64_t m_offset = 0;
    unsigned char m_buf[16384]{};
    std::size_t m_bufPos = 0;
    std::size_t m_bufLen = 0;
};

struct ZstdCCtxDeleter { void operator()(ZSTD_CCtx *ctx) const { ZSTD_freeCCtx(ctx); } };
struct ZstdDCtxDeleter { void operator()(ZSTD_DCtx *ctx) const { ZSTD_freeDCtx(ctx); } };

bool zstdCompressInto(ZSTD_CCtx *ctx, const std::vector<std::uint8_t> &raw, std::vector<std::uint8_t> &out)
{
    const size_t bound = ZSTD_compressBound(raw.size());
    if (bound == 0 || bound > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }
    out.resize(bound);
    const size_t written = ctx
        ? ZSTD_compressCCtx(ctx, out.data(), bound, raw.data(), raw.size(), kZstdLevel)
        : ZSTD_compress(out.data(), bound, raw.data(), raw.size(), kZstdLevel);
    if (ZSTD_isError(written)) {
        out.clear();
        return false;
    }
    out.resize(written);
    return true;
}

bool zstdDecompressInto(ZSTD_DCtx *ctx, const std::vector<std::uint8_t> &blob, std::uint64_t rawSize,
                        std::vector<std::uint8_t> &out)
{
    if (blob.empty() || rawSize == 0 || rawSize > kMaxChunkBytes) {
        return false;
    }
    out.resize(static_cast<std::size_t>(rawSize));
    const size_t written = ctx
        ? ZSTD_decompressDCtx(ctx, out.data(), static_cast<size_t>(rawSize), blob.data(), blob.size())
        : ZSTD_decompress(out.data(), static_cast<size_t>(rawSize), blob.data(), blob.size());
    if (ZSTD_isError(written) || written != static_cast<size_t>(rawSize)) {
        out.clear();
        return false;
    }
    return true;
}

// Preserves the v7 UTF-16BE wire encoding so existing on-disk caches stay valid.
void writeStringBe(muzaiten::native::BinaryWriter &w, std::string_view s)
{
    if (s.empty()) {
        w.writeBe32(0u);
        return;
    }
    const std::u16string wide = muzaiten::native::utf8ToUtf16Lossy(s);
    w.writeBe32(static_cast<uint32_t>(wide.size() * 2));
    for (const char16_t u : wide) {
        w.writeBe16(static_cast<uint16_t>(u));
    }
}

void writeStringListBe(muzaiten::native::BinaryWriter &w, const std::vector<std::string> &list)
{
    w.writeBe32(static_cast<uint32_t>(list.size()));
    for (const std::string &item : list) {
        writeStringBe(w, item);
    }
}

bool readStringBe(muzaiten::native::BinaryReader &r, std::string &out)
{
    uint32_t byteLen = 0;
    if (!r.readBe32(byteLen)) return false;
    if (byteLen == 0xFFFFFFFFu || byteLen == 0) {
        out.clear();
        return true;
    }
    if ((byteLen % 2u) != 0u || byteLen > r.remaining()) return false;
    std::span<const uint8_t> raw;
    if (!r.readBytes(byteLen, raw)) return false;
    const std::size_t units = byteLen / 2u;
    std::u16string wide(units, u'\0');
    for (std::size_t i = 0; i < units; ++i) {
        wide[i] = static_cast<char16_t>(muzaiten::native::readBe16(raw.data() + i * 2));
    }
    out = muzaiten::native::utf16ToUtf8(wide);
    return true;
}

bool readStringListBe(muzaiten::native::BinaryReader &r, std::vector<std::string> &out)
{
    uint32_t count = 0;
    if (!r.readBe32(count)) return false;
    if (count > r.remaining() / 4u) return false;
    out.clear();
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        std::string s;
        if (!readStringBe(r, s)) return false;
        out.push_back(std::move(s));
    }
    return true;
}

void writeSignature(muzaiten::native::BinaryWriter &w, const CacheSignature &sig)
{
    w.writeBe32(sig.formatVersion);
    w.writeBe64(sig.foldVersion);
    w.writeBe32(static_cast<uint32_t>(sig.schemaVersion));
    writeStringBe(w, sig.databaseId);
    writeStringBe(w, sig.databasePath);
    w.writeBe64(static_cast<uint64_t>(sig.contentRevision));
    writeStringBe(w, sig.contentToken);
    writeStringBe(w, sig.coreGeneration);
    writeStringBe(w, sig.coreWriterOrigin);
    writeStringBe(w, sig.coreScopeDigest);
    w.writeBe64(static_cast<uint64_t>(sig.catalogueRevision));
}

bool readSignature(FdReader &r, CacheSignature &sig)
{
    if (!r.readU32(sig.formatVersion) || sig.formatVersion != kFormatVersion) return false;
    if (!r.readU64(sig.foldVersion) || !r.readI32(sig.schemaVersion)) return false;
    if (!r.readBoundedString(sig.databaseId) || !r.readBoundedString(sig.databasePath)) return false;
    if (!r.readI64(sig.contentRevision)) return false;
    if (!r.readBoundedString(sig.contentToken)
        || !r.readBoundedString(sig.coreGeneration) || !r.readBoundedString(sig.coreWriterOrigin)
        || !r.readBoundedString(sig.coreScopeDigest)) return false;
    if (!r.readI64(sig.catalogueRevision)) return false;
    return sig.valid();
}

void writeRecord(muzaiten::native::BinaryWriter &w, const SearchRecord &r)
{
    writeStringBe(w, r.title);
    writeStringBe(w, r.artistName);
    writeStringBe(w, r.albumArtistName);
    writeStringBe(w, r.albumTitle);
    writeStringBe(w, r.date);
    writeStringBe(w, r.filename);
    writeStringBe(w, r.path);
    writeStringBe(w, r.normTitle);
    writeStringBe(w, r.normArtist);
    writeStringBe(w, r.normAlbumArtist);
    writeStringBe(w, r.normAlbum);
    writeStringBe(w, r.normFilename);
    writeStringBe(w, r.normPath);
    writeStringBe(w, r.normGenres);
    w.writeBe64(static_cast<uint64_t>(r.durationMs));
    w.writeBe32(static_cast<uint32_t>(static_cast<std::int32_t>(r.rating0To100)));
    w.writeBe32(static_cast<uint32_t>(static_cast<std::int32_t>(r.sampleRateHz)));
    w.writeBe32(static_cast<uint32_t>(static_cast<std::int32_t>(r.bitrateKbps)));
    w.writeBe32(static_cast<uint32_t>(static_cast<std::int32_t>(r.channels)));
    w.writeBe32(static_cast<uint32_t>(static_cast<std::int32_t>(r.bitDepth)));
    writeStringBe(w, r.codec);
    w.writeBe32(static_cast<uint32_t>(static_cast<std::int32_t>(r.trackNumber)));
    w.writeBe32(static_cast<uint32_t>(static_cast<std::int32_t>(r.discNumber)));
    w.writeBe64(static_cast<uint64_t>(r.fileMtime));
    w.writeBe64(static_cast<uint64_t>(r.fileSize));
    w.writeU8(static_cast<uint8_t>(r.source));
    w.writeU8(r.localFile ? 1u : 0u);
    w.writeU8(r.localCatalogue ? 1u : 0u);
    if (r.localFile) {
        const auto &file = *r.localFile;
        const auto &observed = file.observed;
        writeStringBe(w, file.id);
        w.writeBe64(static_cast<uint64_t>(file.placementVersion));
        w.writeBe64(static_cast<uint64_t>(std::int64_t(observed.signature.size)));
        w.writeBe64(static_cast<uint64_t>(std::int64_t(observed.signature.mtimeSeconds)));
        w.writeBe32(static_cast<uint32_t>(std::int32_t(observed.signature.mtimeNanoseconds.value_or(-1))));
        w.writeBe64(static_cast<uint64_t>(observed.device));
        w.writeBe64(static_cast<uint64_t>(observed.inode));
        w.writeBe64(static_cast<uint64_t>(std::int64_t(observed.ctimeSeconds)));
        w.writeBe32(static_cast<uint32_t>(std::int32_t(observed.ctimeNanoseconds)));
    }
    if (r.localCatalogue) {
        const auto &c = *r.localCatalogue;
        writeStringBe(w, c.artistKey);
        writeStringBe(w, c.albumKey);
        writeStringListBe(w, c.albumArtists);
        writeStringBe(w, c.release);
        writeStringBe(w, c.slot);
        writeStringBe(w, c.recording);
        writeStringBe(w, c.canonicalRecording);
        writeStringBe(w, c.observedRecording);
        writeStringListBe(w, c.sourceLinks);
        writeStringListBe(w, c.playLinks);
    }
}

bool readRecord(muzaiten::native::BinaryReader &s, SearchRecord &r)
{
    auto readI32 = [&](std::int32_t &dst) {
        uint32_t u = 0;
        if (!s.readBe32(u)) return false;
        dst = static_cast<std::int32_t>(u);
        return true;
    };
    auto readI64 = [&](std::int64_t &dst) {
        uint64_t u = 0;
        if (!s.readBe64(u)) return false;
        dst = static_cast<std::int64_t>(u);
        return true;
    };

    r = SearchRecord{};
    if (!readStringBe(s, r.title)
        || !readStringBe(s, r.artistName)
        || !readStringBe(s, r.albumArtistName)
        || !readStringBe(s, r.albumTitle)
        || !readStringBe(s, r.date)
        || !readStringBe(s, r.filename)
        || !readStringBe(s, r.path)
        || !readStringBe(s, r.normTitle)
        || !readStringBe(s, r.normArtist)
        || !readStringBe(s, r.normAlbumArtist)
        || !readStringBe(s, r.normAlbum)
        || !readStringBe(s, r.normFilename)
        || !readStringBe(s, r.normPath)
        || !readStringBe(s, r.normGenres)) {
        return false;
    }

    std::int32_t rating = 0, sampleRate = 0, bitrate = 0, channels = 0, bitDepth = 0, track = 0, disc = 0;
    uint8_t source = 0;
    if (!readI64(r.durationMs)
        || !readI32(rating) || !readI32(sampleRate) || !readI32(bitrate)
        || !readI32(channels) || !readI32(bitDepth)
        || !readStringBe(s, r.codec)
        || !readI32(track) || !readI32(disc)
        || !readI64(r.fileMtime) || !readI64(r.fileSize)
        || !s.readU8(source)) {
        return false;
    }
    r.rating0To100 = rating;
    r.sampleRateHz = sampleRate;
    r.bitrateKbps = bitrate;
    r.channels = channels;
    r.bitDepth = bitDepth;
    r.trackNumber = track;
    r.discNumber = disc;
    r.source = source == static_cast<std::uint8_t>(TrackSource::Mpd) ? TrackSource::Mpd : TrackSource::Local;
    uint8_t localFile = 0, localCatalogue = 0;
    if (!s.readU8(localFile) || !s.readU8(localCatalogue)) return false;
    if (localFile != 0) {
        auto &file = r.localFile.emplace();
        std::int64_t size = 0, mtime = 0, ctime = 0;
        std::int32_t mtimeNs = 0, ctimeNs = 0;
        uint64_t device = 0, inode = 0;
        if (!readStringBe(s, file.id)
            || !readI64(file.placementVersion)
            || !readI64(size) || !readI64(mtime) || !readI32(mtimeNs)
            || !s.readBe64(device) || !s.readBe64(inode)
            || !readI64(ctime) || !readI32(ctimeNs)) {
            return false;
        }
        if (file.id.empty() || file.placementVersion <= 0 || size < 0 || mtimeNs < -1
            || mtimeNs >= 1000000000 || ctimeNs < 0 || ctimeNs >= 1000000000) {
            return false;
        }
        file.observed = {{size, mtime, mtimeNs < 0 ? std::nullopt : std::optional<int>(mtimeNs)},
            device, inode, ctime, ctimeNs};
    }
    if (localCatalogue != 0) {
        auto &c = r.localCatalogue.emplace();
        if (!readStringBe(s, c.artistKey)
            || !readStringBe(s, c.albumKey)
            || !readStringListBe(s, c.albumArtists)
            || !readStringBe(s, c.release)
            || !readStringBe(s, c.slot)
            || !readStringBe(s, c.recording)
            || !readStringBe(s, c.canonicalRecording)
            || !readStringBe(s, c.observedRecording)
            || !readStringListBe(s, c.sourceLinks)
            || !readStringListBe(s, c.playLinks)) {
            return false;
        }
        if (!r.localFile || c.artistKey.empty() || c.albumKey.empty()) {
            return false;
        }
    }
    if (source > static_cast<std::uint8_t>(TrackSource::Mpd)) return false;
    return s.ok();
}

bool createUniqueSibling(const std::string &destinationPath, ScopedFd &fdOut, std::string &stagedPathOut)
{
    if (destinationPath.empty()) return false;
    for (int attempt = 0; attempt < 32; ++attempt) {
        const std::string candidate = destinationPath + "." + muzaiten::native::randomHex(6) + ".tmp";
        const int fd = ::open(candidate.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd >= 0) {
            fdOut.reset(fd);
            stagedPathOut = candidate;
            return true;
        }
        if (errno != EEXIST) {
            return false;
        }
    }
    return false;
}

bool writeStagedFromGenerator(int fd, const CacheSignature &signature,
                              std::uint64_t recordCount,
                              const std::function<SearchRecord(std::uint64_t)> &at,
                              const ChunkLimits &limits,
                              const std::function<bool()> &cancelled)
{
    const auto utf16ByteLen = [](std::string_view s) {
        return static_cast<std::uint64_t>(muzaiten::native::utf8ToUtf16Lossy(s).size()) * 2;
    };
    if ((cancelled && cancelled()) || !signature.valid() || signature.formatVersion != kFormatVersion
        || limits.records == 0 || limits.records > kMaxChunkRecords
        || limits.maxBytes == 0 || limits.maxBytes > kMaxChunkBytes
        || limits.targetBytes > limits.maxBytes
        || utf16ByteLen(signature.databaseId) > kMaxHeaderStringBytes
        || utf16ByteLen(signature.databasePath) > kMaxHeaderStringBytes
        || utf16ByteLen(signature.contentToken) > kMaxHeaderStringBytes) {
        return false;
    }

    {
        muzaiten::native::BinaryWriter header;
        header.writeBe32(kMagic);
        writeSignature(header, signature);
        header.writeBe64(recordCount);
        if (!writeAll(fd, header.bytes().data(), header.bytes().size())) {
            return false;
        }
    }

    std::unique_ptr<ZSTD_CCtx, ZstdCCtxDeleter> cctx(ZSTD_createCCtx());
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(limits.targetBytes, 8ull * 1024 * 1024)));
    std::vector<std::uint8_t> compressed;
    muzaiten::native::BinaryWriter chunkHeader(20);
    std::uint32_t count = 0;
    const auto flush = [&] {
        if (cancelled && cancelled()) return false;
        if (count == 0) return true;
        if (!zstdCompressInto(cctx.get(), raw, compressed) || compressed.empty()) return false;
        chunkHeader.clear();
        chunkHeader.writeBe32(count);
        chunkHeader.writeBe64(static_cast<uint64_t>(raw.size()));
        chunkHeader.writeBe64(static_cast<uint64_t>(compressed.size()));
        if (!writeAll(fd, chunkHeader.bytes().data(), chunkHeader.bytes().size())
            || !writeAll(fd, compressed.data(), compressed.size())) {
            return false;
        }
        raw.clear();
        count = 0;
        return true;
    };
    muzaiten::native::BinaryWriter serialized(512);
    for (std::uint64_t i = 0; i < recordCount; ++i) {
        if (cancelled && cancelled()) {
            return false;
        }
        const SearchRecord record = at(i);
        serialized.clear();
        writeRecord(serialized, record);
        const auto size = static_cast<std::uint64_t>(serialized.size());
        if (size > limits.maxBytes
            || (static_cast<std::uint64_t>(raw.size()) + size > limits.maxBytes && !flush())) {
            return false;
        }
        raw.insert(raw.end(), serialized.bytes().begin(), serialized.bytes().end());
        ++count;
        if ((count == limits.records || static_cast<std::uint64_t>(raw.size()) >= limits.targetBytes)
            && !flush()) {
            return false;
        }
    }
    if (!flush()) {
        return false;
    }
    {
        muzaiten::native::BinaryWriter trailer(4);
        trailer.writeBe32(0u);
        if (!writeAll(fd, trailer.bytes().data(), trailer.bytes().size())) {
            return false;
        }
    }
    return fsyncFd(fd);
}

} // namespace

std::string defaultPath()
{
    return (std::filesystem::path(AppPaths::cacheDir()) / "search-index.cache").string();
}

CacheSignature currentSignature(const Database &db, bool mpdOnly)
{
    auto state = db.searchContentState(mpdOnly);
    return sourceSignature(std::move(state.databaseId), std::move(state.databasePath),
                           state.revision, std::move(state.revisionToken));
}

CacheSignature sourceSignature(std::string databaseId, std::string databasePath, std::int64_t revision,
                               std::string contentToken)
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

std::string mismatchReason(const CacheSignature &cached, const CacheSignature &current)
{
    if (!current.valid()) return "invalid-source";
    if (!cached.valid()) return "invalid-cache";
    if (cached.formatVersion != current.formatVersion) return "format-version";
    if (cached.foldVersion != current.foldVersion) return "fold-version";
    if (cached.schemaVersion != current.schemaVersion) return "schema-version";
    if (cached.databaseId != current.databaseId) return "database-identity";
    if (cached.databasePath != current.databasePath) return "database-path";
    if (cached.coreGeneration != current.coreGeneration || cached.coreWriterOrigin != current.coreWriterOrigin
        || cached.coreScopeDigest != current.coreScopeDigest) return "core-scope";
    if (cached.catalogueRevision != current.catalogueRevision) return "catalogue-revision";
    if (cached.contentRevision != current.contentRevision
        || cached.contentToken != current.contentToken) return "content-revision";
    return "hit";
}

bool write(const std::string &path, const CacheSignature &signature,
           const std::vector<SearchRecord> &records, const ChunkLimits &limits)
{
    auto prepared = prepare(path, signature, records, {}, limits);
    return prepared && prepared->publish();
}

PreparedWrite::PreparedWrite(std::string destination, std::string staged)
    : m_destination(std::move(destination)), m_staged(std::move(staged))
{
}

PreparedWrite::~PreparedWrite()
{
    if (!m_staged.empty()) {
        ::unlink(m_staged.c_str());
    }
}

bool PreparedWrite::publish()
{
    if (m_staged.empty()) return false;
    if (std::rename(m_staged.c_str(), m_destination.c_str()) != 0) return false;
    m_staged.clear();
    const std::filesystem::path parent = std::filesystem::path(m_destination).parent_path();
    if (!parent.empty()) {
        (void)muzaiten::native::fsyncDir(parent);
    }
    return true;
}

std::unique_ptr<PreparedWrite> prepare(
    const std::string &path, const CacheSignature &signature,
    const std::vector<SearchRecord> &records, const std::function<bool()> &cancelled,
    const ChunkLimits &limits)
{
    return prepareFromGenerator(
        path, signature, static_cast<std::uint64_t>(records.size()),
        [&records](std::uint64_t i) -> SearchRecord { return records[static_cast<std::size_t>(i)]; },
        cancelled, limits);
}

std::unique_ptr<PreparedWrite> prepareFromGenerator(
    const std::string &path, const CacheSignature &signature, std::uint64_t recordCount,
    const std::function<SearchRecord(std::uint64_t)> &at,
    const std::function<bool()> &cancelled, const ChunkLimits &limits)
{
    ScopedFd fd;
    std::string stagedPath;
    if (!createUniqueSibling(path, fd, stagedPath)) return {};
    const bool ok = writeStagedFromGenerator(fd.get(), signature, recordCount, at, limits, cancelled)
        && fd.close()
        && !(cancelled && cancelled());
    if (!ok) {
        fd.close();
        ::unlink(stagedPath.c_str());
        return {};
    }
    return std::unique_ptr<PreparedWrite>(new PreparedWrite(path, std::move(stagedPath)));
}

namespace {

bool forEachRecordImpl(const std::string &path, CacheSignature *outSignature,
                       const std::function<void(SearchRecord)> &sink,
                       const std::function<void(std::uint64_t)> &onTotal,
                       const CacheSignature *expected, ReadMode mode, const std::function<bool()> &cancelled)
{
    (void)mode;
    ScopedFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd.valid()) return false;
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;

    FdReader reader(fd.get(), static_cast<std::uint64_t>(st.st_size));
    std::uint32_t magic = 0;
    if (!reader.readU32(magic) || magic != kMagic) return false;
    CacheSignature signature;
    const bool valid = readSignature(reader, signature);
    if (outSignature != nullptr) *outSignature = signature;
    if (!valid || (expected != nullptr && signature != *expected)) return false;

    std::uint64_t total = 0;
    if (!reader.readU64(total)) return false;
    if (onTotal) onTotal(total);
    std::uint64_t seen = 0;
    std::unique_ptr<ZSTD_DCtx, ZstdDCtxDeleter> dctx(ZSTD_createDCtx());
    std::vector<std::uint8_t> compressed;
    std::vector<std::uint8_t> raw;
    while (true) {
        if (cancelled && cancelled()) return false;
        std::uint32_t count = 0;
        if (!reader.readU32(count)) return false;
        if (count == 0) return seen == total && reader.atEnd();
        std::uint64_t rawSize = 0, compressedSize = 0;
        if (!reader.readU64(rawSize) || !reader.readU64(compressedSize)) return false;
        if (count > kMaxChunkRecords
            || count > total - seen || rawSize == 0 || rawSize > kMaxChunkBytes
            || compressedSize == 0 || compressedSize > ZSTD_compressBound(kMaxChunkBytes)
            || compressedSize > reader.remaining()) return false;
        compressed.resize(static_cast<std::size_t>(compressedSize));
        if (!reader.readExact(compressed.data(), static_cast<std::size_t>(compressedSize))) return false;
        if (!zstdDecompressInto(dctx.get(), compressed, rawSize, raw) || raw.empty()) return false;
        muzaiten::native::BinaryReader chunk(raw.data(), raw.size());
        for (std::uint32_t i = 0; i < count; ++i) {
            if (cancelled && cancelled()) return false;
            SearchRecord rec;
            if (!readRecord(chunk, rec)) return false;
            const bool coreLocal = !signature.coreGeneration.empty() && rec.source == TrackSource::Local;
            if (coreLocal != rec.localFile.has_value()) return false;
            sink(std::move(rec));
        }
        if (!chunk.atEnd()) return false;
        seen += count;
    }
}

} // namespace

bool readHeaderSignature(const std::string &path, CacheSignature *outSignature)
{
    if (outSignature) *outSignature = {};
    ScopedFd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!fd.valid()) return false;
    struct stat st{};
    if (::fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) return false;
    FdReader reader(fd.get(), static_cast<std::uint64_t>(st.st_size));
    std::uint32_t magic = 0;
    if (!reader.readU32(magic) || magic != kMagic) return false;
    CacheSignature sig;
    const bool valid = readSignature(reader, sig);
    if (outSignature) *outSignature = sig;
    return valid && sig.valid();
}

bool forEachRecord(const std::string &path, CacheSignature *outSignature,
                   const std::function<void(SearchRecord)> &sink,
                   const CacheSignature *expected, ReadMode mode, const std::function<bool()> &cancelled)
{
    return forEachRecordImpl(path, outSignature, sink, {}, expected, mode, cancelled);
}

Loaded read(const std::string &path, const std::function<bool()> &cancelled)
{
    Loaded result;
    std::vector<SearchRecord> records;
    CacheSignature signature;
    const bool ok = forEachRecordImpl(
        path, &signature,
        [&records](SearchRecord rec) { records.push_back(std::move(rec)); },
        [&records](std::uint64_t total) {
            records.reserve(static_cast<std::size_t>(std::min<std::uint64_t>(total, 500000)));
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
