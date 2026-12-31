#include "projections/MappedProjection.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

namespace muzaiten::projections {
namespace {

constexpr std::uint32_t kFlagLittleEndian = 1u << 0;
constexpr std::size_t kHeaderAlignment = 64;
constexpr std::uint32_t kMaxSections = 64;
constexpr std::uint32_t kMaxStampBytes = 64 * 1024;

#pragma pack(push, 1)
struct WireHeader {
    char magic[8];
    std::uint32_t formatVersion;
    std::uint32_t flags;
    std::uint64_t totalBytes;
    std::uint64_t payloadOffset;
    std::uint64_t payloadChecksum;
    std::uint64_t headerChecksum;
    std::uint32_t stampBytes;
    std::uint32_t sectionCount;
    std::uint64_t reserved;
};

struct WireSectionEntry {
    std::uint32_t id;
    std::uint32_t alignment;
    std::uint64_t offset;
    std::uint64_t length;
};
#pragma pack(pop)

static_assert(sizeof(WireHeader) == 64);
static_assert(sizeof(WireSectionEntry) == 24);

constexpr std::uint64_t kPrime1 = 11400714785074694791ULL;
constexpr std::uint64_t kPrime2 = 14029467366897019727ULL;
constexpr std::uint64_t kPrime3 = 1609587929392839161ULL;
constexpr std::uint64_t kPrime4 = 9650029242287828579ULL;
constexpr std::uint64_t kPrime5 = 2870177450012600261ULL;

inline std::uint64_t readLe64(const std::byte *p) noexcept
{
    std::uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}

inline std::uint32_t readLe32(const std::byte *p) noexcept
{
    std::uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::big) v = std::byteswap(v);
    return v;
}

inline std::uint64_t xxhRound(std::uint64_t acc, std::uint64_t input) noexcept
{
    acc += input * kPrime2;
    acc = std::rotl(acc, 31);
    return acc * kPrime1;
}

inline std::uint64_t xxhMergeRound(std::uint64_t acc, std::uint64_t val) noexcept
{
    val = xxhRound(0, val);
    acc ^= val;
    return acc * kPrime1 + kPrime4;
}

class Xxh64Stream final {
public:
    explicit Xxh64Stream(std::uint64_t seed = 0) noexcept
        : m_seed(seed)
        , m_v1(seed + kPrime1 + kPrime2)
        , m_v2(seed + kPrime2)
        , m_v3(seed)
        , m_v4(seed - kPrime1)
    {
    }

    void update(std::span<const std::byte> data) noexcept
    {
        const std::byte *p = data.data();
        const std::byte *const end = p + data.size();
        m_totalLen += data.size();

        if (m_bufLen < 32 && data.size() < 32 - m_bufLen) {
            if (!data.empty()) {
                std::memcpy(m_buf + m_bufLen, p, data.size());
                m_bufLen += data.size();
            }
            return;
        }
        if (m_bufLen > 0) {
            const std::size_t fill = 32 - m_bufLen;
            std::memcpy(m_buf + m_bufLen, p, fill);
            m_v1 = xxhRound(m_v1, readLe64(m_buf + 0));
            m_v2 = xxhRound(m_v2, readLe64(m_buf + 8));
            m_v3 = xxhRound(m_v3, readLe64(m_buf + 16));
            m_v4 = xxhRound(m_v4, readLe64(m_buf + 24));
            p += fill;
            m_bufLen = 0;
        }
        while (p + 32 <= end) {
            m_v1 = xxhRound(m_v1, readLe64(p + 0));
            m_v2 = xxhRound(m_v2, readLe64(p + 8));
            m_v3 = xxhRound(m_v3, readLe64(p + 16));
            m_v4 = xxhRound(m_v4, readLe64(p + 24));
            p += 32;
        }
        if (p < end) {
            m_bufLen = static_cast<std::size_t>(end - p);
            std::memcpy(m_buf, p, m_bufLen);
        }
    }

    std::uint64_t digest() const noexcept
    {
        std::uint64_t h = 0;
        if (m_totalLen >= 32) {
            h = std::rotl(m_v1, 1) + std::rotl(m_v2, 7) + std::rotl(m_v3, 12) + std::rotl(m_v4, 18);
            h = xxhMergeRound(h, m_v1);
            h = xxhMergeRound(h, m_v2);
            h = xxhMergeRound(h, m_v3);
            h = xxhMergeRound(h, m_v4);
        } else {
            h = m_seed + kPrime5;
        }
        h += m_totalLen;

        const std::byte *p = m_buf;
        const std::byte *const end = m_buf + m_bufLen;
        while (p + 8 <= end) {
            std::uint64_t k1 = xxhRound(0, readLe64(p));
            h ^= k1;
            h = std::rotl(h, 27) * kPrime1 + kPrime4;
            p += 8;
        }
        if (p + 4 <= end) {
            h ^= static_cast<std::uint64_t>(readLe32(p)) * kPrime1;
            h = std::rotl(h, 23) * kPrime2 + kPrime3;
            p += 4;
        }
        while (p < end) {
            h ^= static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(*p)) * kPrime5;
            h = std::rotl(h, 11) * kPrime1;
            ++p;
        }
        h ^= h >> 33;
        h *= kPrime2;
        h ^= h >> 29;
        h *= kPrime3;
        h ^= h >> 32;
        return h;
    }

private:
    std::uint64_t m_seed = 0;
    std::uint64_t m_v1 = 0;
    std::uint64_t m_v2 = 0;
    std::uint64_t m_v3 = 0;
    std::uint64_t m_v4 = 0;
    std::uint64_t m_totalLen = 0;
    std::byte m_buf[32]{};
    std::size_t m_bufLen = 0;
};

constexpr std::uint64_t alignUp(std::uint64_t value, std::uint64_t alignment) noexcept
{
    if (alignment <= 1) return value;
    const std::uint64_t rem = value % alignment;
    return rem == 0 ? value : value + (alignment - rem);
}

constexpr bool isPowerOfTwo(std::uint32_t value) noexcept
{
    return value != 0 && (value & (value - 1)) == 0;
}

bool writeAll(int fd, const void *data, std::size_t size) noexcept
{
    const auto *bytes = static_cast<const std::byte *>(data);
    std::size_t written = 0;
    while (written < size) {
        const ssize_t n = ::write(fd, bytes + written, size - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        written += static_cast<std::size_t>(n);
    }
    return true;
}

bool writeZeros(int fd, std::size_t count) noexcept
{
    static constexpr std::byte kZeros[256]{};
    while (count > 0) {
        const std::size_t chunk = std::min(count, sizeof(kZeros));
        if (!writeAll(fd, kZeros, chunk)) return false;
        count -= chunk;
    }
    return true;
}

// Removes what a killed process left of earlier writes to `path`. A write takes
// seconds, so an hour without a change means that nobody is behind the file.
void removeAbandonedWrites(const std::filesystem::path &path) noexcept
{
    constexpr std::time_t kAbandonedAfterSeconds = 60 * 60;
    const std::string name = path.filename().string();
    std::error_code ec;
    for (std::filesystem::directory_iterator it(path.parent_path(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string candidate = it->path().filename().string();
        if (!candidate.starts_with(name)) continue;
        const std::string_view suffix = std::string_view(candidate).substr(name.size());
        if (!suffix.starts_with(".tmp.") && !suffix.starts_with(".ratings-staged-")) continue;
        struct stat info{};
        if (::lstat(it->path().c_str(), &info) != 0 || !S_ISREG(info.st_mode)) continue;
        if (std::time(nullptr) - info.st_mtim.tv_sec < kAbandonedAfterSeconds) continue;
        ::unlink(it->path().c_str());
    }
}

bool fsyncDirectory(const std::string &dirPath) noexcept
{
    const int dirFd = ::open(dirPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirFd < 0) return false;
    int rc = 0;
    do {
        rc = ::fsync(dirFd);
    } while (rc < 0 && errno == EINTR);
    ::close(dirFd);
    return rc == 0;
}

std::string encodePath(std::string_view path)
{
    return std::string(path);
}

bool mkpathOwnerOnly(const std::filesystem::path &dir)
{
    if (dir.empty()) return false;
    std::filesystem::path current;
    for (const auto &part : dir) {
        current /= part;
        if (current.empty() || current == "/") continue;
        if (::mkdir(current.c_str(), 0700) == 0) continue;
        if (errno == EEXIST) {
            struct stat st{};
            if (::stat(current.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
            continue;
        }
        return false;
    }
    return true;
}

std::uint64_t computeHeaderChecksum(const WireHeader &header,
                                    std::string_view stamp,
                                    std::span<const WireSectionEntry> sections) noexcept
{
    WireHeader copy = header;
    copy.headerChecksum = 0;
    Xxh64Stream h;
    h.update(std::as_bytes(std::span(&copy, 1)));
    h.update(std::span(reinterpret_cast<const std::byte *>(stamp.data()), stamp.size()));
    h.update(std::as_bytes(sections));
    return h.digest();
}

bool envMmapDisabled() noexcept
{
    const char *env = std::getenv("MZT_DISABLE_MMAP_PROJECTIONS");
    return env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0;
}

std::uint32_t readBe32(const unsigned char *p) noexcept
{
    return (static_cast<std::uint32_t>(p[0]) << 24)
         | (static_cast<std::uint32_t>(p[1]) << 16)
         | (static_cast<std::uint32_t>(p[2]) << 8)
         | static_cast<std::uint32_t>(p[3]);
}

bool preadExact(int fd, void *buf, std::size_t count, off_t offset) noexcept
{
    auto *p = static_cast<std::byte *>(buf);
    std::size_t done = 0;
    while (done < count) {
        const ssize_t n = ::pread(fd, p + done, count - done, offset + static_cast<off_t>(done));
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
}

enum class LockedRead { Unavailable, Short, Complete };

// Reads the first bytes of a file that SQLite may hold locks on. Closing any
// descriptor of a file drops every POSIX lock this process has on it, and with
// them the protection of open SQLite connections. The descriptor therefore
// stays open until the file has been deleted, which SQLite only does to a
// sidecar once its last connection is gone. Past the limit no other file is
// read, and its cache is compiled again instead.
LockedRead readLockedFile(const std::string &path, void *out, std::size_t size, struct stat *infoOut = nullptr)
{
    struct Held {
        dev_t device;
        ino_t inode;
        int fd;
    };
    constexpr std::size_t maxHeld = 64;
    static std::mutex mutex;
    static auto &held = *new std::vector<Held>; // outlives threads that stamp during exit

    std::scoped_lock lock(mutex);
    struct stat named{};
    if (::stat(path.c_str(), &named) != 0 || !S_ISREG(named.st_mode)) return LockedRead::Unavailable;

    auto it = std::ranges::find_if(held, [&](const Held &h) {
        return h.device == named.st_dev && h.inode == named.st_ino;
    });
    if (it == held.end()) {
        std::erase_if(held, [](const Held &h) {
            struct stat info{};
            if (::fstat(h.fd, &info) != 0 || info.st_nlink > 0) return false;
            ::close(h.fd);
            return true;
        });
        if (held.size() >= maxHeld) return LockedRead::Unavailable;
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return LockedRead::Unavailable;
        // The path can name another file by now. The descriptor is kept as what it opened.
        struct stat opened{};
        const bool known = ::fstat(fd, &opened) == 0;
        it = held.insert(held.end(), {opened.st_dev, opened.st_ino, fd});
        if (!known || opened.st_dev != named.st_dev || opened.st_ino != named.st_ino) return LockedRead::Unavailable;
    }

    struct stat info{};
    if (::fstat(it->fd, &info) != 0 || !S_ISREG(info.st_mode)) return LockedRead::Unavailable;
    if (infoOut) *infoOut = info;
    if (info.st_size < static_cast<off_t>(size) || !preadExact(it->fd, out, size, 0)) return LockedRead::Short;
    return LockedRead::Complete;
}

std::atomic<std::uint64_t> g_tempCounter{0};

} // namespace

std::uint64_t xxh64(std::span<const std::byte> data, std::uint64_t seed) noexcept
{
    Xxh64Stream stream(seed);
    stream.update(data);
    return stream.digest();
}

std::uint64_t xxh64(std::string_view text, std::uint64_t seed) noexcept
{
    return xxh64(std::span(reinterpret_cast<const std::byte *>(text.data()), text.size()), seed);
}

MappedSnapshot::~MappedSnapshot()
{
    if (m_base != nullptr && m_base != MAP_FAILED && m_size > 0) {
        ::munmap(m_base, m_size);
    }
}

std::span<const std::byte> MappedSnapshot::bytes() const noexcept
{
    if (m_base == nullptr || m_size == 0) return {};
    return {static_cast<const std::byte *>(m_base), m_size};
}

bool MappedSnapshot::verifyPayloadChecksum() const noexcept
{
    if (m_base == nullptr || m_payloadOffset > m_size) return false;
    const auto all = bytes();
    const auto payload = all.subspan(static_cast<std::size_t>(m_payloadOffset));
    return xxh64(payload) == m_payloadChecksum;
}

std::optional<std::span<const std::byte>> MappedSnapshot::section(std::uint32_t id) const noexcept
{
    if (m_base == nullptr) return std::nullopt;
    for (std::size_t i = 0; i < m_sectionCount; ++i) {
        const SectionEntry &entry = m_sections[i];
        if (entry.id == id) {
            return std::span<const std::byte>(
                static_cast<const std::byte *>(m_base) + entry.offset,
                static_cast<std::size_t>(entry.length));
        }
    }
    return std::nullopt;
}

void MappedSnapshot::adviseSequential() const noexcept
{
    if (m_base != nullptr && m_size > 0) {
        (void)::madvise(m_base, m_size, MADV_SEQUENTIAL);
    }
}

void MappedSnapshot::adviseRandom() const noexcept
{
    if (m_base != nullptr && m_size > 0) {
        (void)::madvise(m_base, m_size, MADV_RANDOM);
    }
}

void MappedSnapshot::adviseDontNeed() const noexcept
{
    if (m_base != nullptr && m_size > 0) {
        (void)::madvise(m_base, m_size, MADV_DONTNEED);
    }
}

bool isLocalMmapFilesystem(int fd) noexcept
{
    struct statfs fs{};
    if (::fstatfs(fd, &fs) != 0) return false;
    const auto magic = static_cast<std::uint64_t>(fs.f_type);
    switch (magic) {
    case 0x6969ULL:       // NFS_SUPER_MAGIC
    case 0x517BULL:       // SMB_SUPER_MAGIC
    case 0xFE534D42ULL:   // SMB2_SUPER_MAGIC
    case 0xFF534D42ULL:   // CIFS_SUPER_MAGIC
    case 0x65735546ULL:   // FUSE_SUPER_MAGIC (sshfs, rclone, etc.)
    case 0x65735543ULL:   // FUSECTL_SUPER_MAGIC
    case 0x01021997ULL:   // V9FS_MAGIC (9p)
    case 0x5346414FULL:   // AFS_SUPER_MAGIC
    case 0x73757245ULL:   // CODA_SUPER_MAGIC
    case 0x564CULL:       // NCP_SUPER_MAGIC
    case 0x00C36400ULL:   // CEPH_SUPER_MAGIC
    case 0x0BD00BD0ULL:   // LUSTRE_SUPER_MAGIC
    case 0x7461636FULL:   // OCFS2_SUPER_MAGIC
    case 0x01161970ULL:   // GFS2_MAGIC
    case 0x19830326ULL:   // FHGFS / BeeGFS
    case 0x5A3C69F0ULL:   // GPFS
        return false;
    default:
        return true;
    }
}

bool isPathMmapSafe(std::string_view path)
{
    if (path.empty()) return false;
    std::error_code ec;
    std::filesystem::path probe = std::filesystem::absolute(std::filesystem::path(encodePath(path)), ec);
    if (ec || probe.empty()) probe = std::filesystem::path(encodePath(path));
    int fd = -1;
    for (int depth = 0; depth < 32; ++depth) {
        const std::string encoded = probe.string();
        if (encoded.empty()) return false;
        fd = ::open(encoded.c_str(), (depth == 0 ? O_RDONLY : (O_RDONLY | O_DIRECTORY)) | O_CLOEXEC);
        if (fd >= 0) break;
        if (errno != ENOENT) return false;
        const std::filesystem::path parent = probe.parent_path();
        if (parent.empty() || parent == probe) return false;
        probe = parent;
    }
    if (fd < 0) return false;
    const bool safe = isLocalMmapFilesystem(fd);
    ::close(fd);
    return safe;
}

OpenResult openMappedProjection(std::string_view path,
                                const std::array<char, 8> &expectedMagic,
                                std::uint32_t expectedVersion,
                                const OpenOptions &options)
{
    OpenResult out;
    if (!options.ignoreEnvDisable && envMmapDisabled()) {
        out.failure = OpenFailure::DisabledByEnv;
        out.error = "Mapped projections disabled via MZT_DISABLE_MMAP_PROJECTIONS";
        return out;
    }
    const std::string encoded = encodePath(path);
    if (encoded.empty()) {
        out.failure = OpenFailure::NotFound;
        out.error = "Empty projection path";
        return out;
    }
    const int fd = ::open(encoded.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        out.failure = OpenFailure::NotFound;
        out.error = std::strerror(errno);
        return out;
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        ::close(fd);
        out.failure = OpenFailure::NotRegularFile;
        out.error = "Projection path is not a regular file";
        return out;
    }
    if (options.forceRejectFilesystem || !isLocalMmapFilesystem(fd)) {
        ::close(fd);
        out.failure = OpenFailure::NonLocalFilesystem;
        out.error = "Projection resides on a non-local filesystem";
        return out;
    }
    if (st.st_size < static_cast<off_t>(sizeof(WireHeader))) {
        ::close(fd);
        out.failure = OpenFailure::TooSmall;
        out.error = "Projection file smaller than header";
        return out;
    }
    const std::size_t fileSize = static_cast<std::size_t>(st.st_size);
    void *mapped = ::mmap(nullptr, fileSize, PROT_READ, MAP_SHARED, fd, 0);
    const int mapErr = errno;
    ::close(fd);
    if (mapped == MAP_FAILED) {
        out.failure = OpenFailure::MapFailed;
        out.error = std::strerror(mapErr);
        return out;
    }

    auto snap = std::shared_ptr<MappedSnapshot>(new MappedSnapshot());
    snap->m_base = mapped;
    snap->m_size = fileSize;

    WireHeader header{};
    std::memcpy(&header, mapped, sizeof(WireHeader));
    if (std::memcmp(header.magic, expectedMagic.data(), expectedMagic.size()) != 0) {
        out.failure = OpenFailure::BadMagic;
        out.error = "Projection magic mismatch";
        return out;
    }
    if constexpr (std::endian::native == std::endian::little) {
        if ((header.flags & kFlagLittleEndian) == 0) {
            out.failure = OpenFailure::BadEndianness;
            out.error = "Projection endianness mismatch";
            return out;
        }
    } else {
        if ((header.flags & kFlagLittleEndian) != 0) {
            out.failure = OpenFailure::BadEndianness;
            out.error = "Projection endianness mismatch";
            return out;
        }
    }
    if (header.formatVersion != expectedVersion) {
        out.failure = OpenFailure::BadVersion;
        out.error = "Projection format version mismatch";
        return out;
    }
    if (header.totalBytes != fileSize) {
        out.failure = OpenFailure::SizeMismatch;
        out.error = "Projection size mismatch";
        return out;
    }
    if (header.stampBytes > kMaxStampBytes || header.sectionCount > kMaxSections) {
        out.failure = OpenFailure::CorruptHeader;
        out.error = "Projection header bounds exceeded";
        return out;
    }
    const std::uint64_t stampOffset = sizeof(WireHeader);
    const std::uint64_t tableOffset = stampOffset + header.stampBytes;
    const std::uint64_t tableBytes = static_cast<std::uint64_t>(header.sectionCount) * sizeof(WireSectionEntry);
    const std::uint64_t minPayloadOffset = alignUp(tableOffset + tableBytes, kHeaderAlignment);
    if (tableOffset + tableBytes > fileSize || header.payloadOffset < minPayloadOffset || header.payloadOffset > fileSize) {
        out.failure = OpenFailure::CorruptHeader;
        out.error = "Projection header offsets out of range";
        return out;
    }

    const auto *rawBytes = static_cast<const std::byte *>(mapped);
    const std::string_view stampView(reinterpret_cast<const char *>(rawBytes + stampOffset), header.stampBytes);
    std::vector<WireSectionEntry> wireSections(header.sectionCount);
    if (header.sectionCount > 0) {
        std::memcpy(wireSections.data(), rawBytes + tableOffset, static_cast<std::size_t>(tableBytes));
    }
    if (computeHeaderChecksum(header, stampView, wireSections) != header.headerChecksum) {
        out.failure = OpenFailure::CorruptHeader;
        out.error = "Projection header checksum mismatch";
        return out;
    }
    if (!options.expectedStamp.empty() && stampView != options.expectedStamp) {
        out.failure = OpenFailure::StampMismatch;
        out.error = "Projection upstream stamp mismatch";
        return out;
    }

    auto entries = std::make_unique<MappedSnapshot::SectionEntry[]>(header.sectionCount);
    for (std::uint32_t i = 0; i < header.sectionCount; ++i) {
        const WireSectionEntry &ws = wireSections[i];
        if (!isPowerOfTwo(ws.alignment) || ws.alignment > 4096) {
            out.failure = OpenFailure::CorruptSectionTable;
            out.error = "Invalid section alignment";
            return out;
        }
        if (ws.offset < header.payloadOffset || ws.offset > fileSize || ws.length > fileSize - ws.offset) {
            out.failure = OpenFailure::CorruptSectionTable;
            out.error = "Section range out of bounds";
            return out;
        }
        if (ws.length > 0 && (ws.offset % ws.alignment) != 0) {
            out.failure = OpenFailure::CorruptSectionTable;
            out.error = "Section offset misaligned";
            return out;
        }
        for (std::uint32_t prev = 0; prev < i; ++prev) {
            if (entries[prev].id == ws.id) {
                out.failure = OpenFailure::CorruptSectionTable;
                out.error = "Duplicate section id";
                return out;
            }
        }
        entries[i] = {ws.id, ws.offset, ws.length};
    }

    std::memcpy(snap->m_magic.data(), header.magic, 8);
    snap->m_formatVersion = header.formatVersion;
    snap->m_payloadOffset = header.payloadOffset;
    snap->m_payloadChecksum = header.payloadChecksum;
    snap->m_stamp.assign(stampView.data(), stampView.size());
    snap->m_sections = std::move(entries);
    snap->m_sectionCount = header.sectionCount;

    if (options.verifyPayloadChecksum && !snap->verifyPayloadChecksum()) {
        out.failure = OpenFailure::CorruptHeader;
        out.error = "Projection payload checksum mismatch";
        return out;
    }

    out.snapshot = std::move(snap);
    out.failure = OpenFailure::None;
    return out;
}

bool writeMappedProjection(std::string_view path,
                           const std::array<char, 8> &magic,
                           std::uint32_t formatVersion,
                           std::string_view stamp,
                           std::span<const SectionSpec> sections,
                           std::string *errorOut)
{
    const auto fail = [errorOut](std::string msg) {
        if (errorOut) *errorOut = std::move(msg);
        return false;
    };
    if (path.empty()) return fail("Empty target path");
    if (stamp.size() > kMaxStampBytes) return fail("Stamp exceeds maximum size");
    if (sections.size() > kMaxSections) return fail("Too many sections");

    std::error_code ec;
    const std::filesystem::path targetFsPath = std::filesystem::absolute(std::filesystem::path(encodePath(path)), ec);
    const std::filesystem::path parentFsPath = (ec || targetFsPath.empty())
        ? std::filesystem::path(encodePath(path)).parent_path()
        : targetFsPath.parent_path();
    const std::string parentStr = parentFsPath.empty() ? std::string(".") : parentFsPath.string();
    // Projections hold library-derived data; their directory is as private as the profile.
    if (!mkpathOwnerOnly(std::filesystem::path(parentStr))) {
        return fail("Failed to create directory " + parentStr);
    }

    const std::uint64_t tableOffset = sizeof(WireHeader) + stamp.size();
    const std::uint64_t tableBytes = static_cast<std::uint64_t>(sections.size()) * sizeof(WireSectionEntry);
    const std::uint64_t payloadOffset = alignUp(tableOffset + tableBytes, kHeaderAlignment);

    std::vector<WireSectionEntry> wireSections;
    wireSections.reserve(sections.size());
    std::uint64_t cursor = payloadOffset;
    for (std::size_t i = 0; i < sections.size(); ++i) {
        const SectionSpec &spec = sections[i];
        const std::uint32_t align = spec.alignment == 0 ? 1u : spec.alignment;
        if (!isPowerOfTwo(align) || align > 4096) {
            return fail("Invalid section alignment");
        }
        for (std::size_t prev = 0; prev < i; ++prev) {
            if (sections[prev].id == spec.id) {
                return fail("Duplicate section id");
            }
        }
        cursor = alignUp(cursor, align);
        wireSections.push_back(WireSectionEntry{
            spec.id,
            align,
            cursor,
            static_cast<std::uint64_t>(spec.data.size() + spec.more.size()),
        });
        cursor += static_cast<std::uint64_t>(spec.data.size() + spec.more.size());
    }
    const std::uint64_t totalBytes = alignUp(cursor, 8);

    // Compute payload checksum over [payloadOffset, totalBytes) including alignment padding zeros.
    Xxh64Stream payloadHash;
    std::uint64_t hashPos = payloadOffset;
    static constexpr std::byte kZeros[64]{};
    for (std::size_t i = 0; i < sections.size(); ++i) {
        const std::uint64_t pad = wireSections[i].offset - hashPos;
        if (pad > 0) {
            std::uint64_t rem = pad;
            while (rem > 0) {
                const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(rem, sizeof(kZeros)));
                payloadHash.update(std::span(kZeros, n));
                rem -= n;
            }
            hashPos += pad;
        }
        for (const auto part : {sections[i].data, sections[i].more}) {
            if (part.empty()) continue;
            payloadHash.update(part);
            hashPos += part.size();
        }
    }
    if (totalBytes > hashPos) {
        const std::size_t tailPad = static_cast<std::size_t>(totalBytes - hashPos);
        payloadHash.update(std::span(kZeros, tailPad));
    }

    WireHeader header{};
    std::memcpy(header.magic, magic.data(), 8);
    header.formatVersion = formatVersion;
    header.flags = (std::endian::native == std::endian::little) ? kFlagLittleEndian : 0u;
    header.totalBytes = totalBytes;
    header.payloadOffset = payloadOffset;
    header.payloadChecksum = payloadHash.digest();
    header.stampBytes = static_cast<std::uint32_t>(stamp.size());
    header.sectionCount = static_cast<std::uint32_t>(sections.size());
    header.reserved = 0;
    header.headerChecksum = computeHeaderChecksum(header, stamp, wireSections);

    const std::uint64_t seq = g_tempCounter.fetch_add(1, std::memory_order_relaxed);
    const std::string finalEncoded = encodePath(path);
    const std::string tmpEncoded = finalEncoded + ".tmp." + std::to_string(static_cast<unsigned long long>(::getpid()))
        + "." + std::to_string(static_cast<unsigned long long>(seq));

    const int fd = ::open(tmpEncoded.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) {
        return fail("Failed to create temp projection " + tmpEncoded + ": " + std::strerror(errno));
    }

    bool ok = true;
    ok = ok && writeAll(fd, &header, sizeof(header));
    if (ok && !stamp.empty()) ok = writeAll(fd, stamp.data(), stamp.size());
    if (ok && !wireSections.empty()) {
        ok = writeAll(fd, wireSections.data(), wireSections.size() * sizeof(WireSectionEntry));
    }
    std::uint64_t filePos = tableOffset + tableBytes;
    if (ok && payloadOffset > filePos) {
        ok = writeZeros(fd, static_cast<std::size_t>(payloadOffset - filePos));
        filePos = payloadOffset;
    }
    for (std::size_t i = 0; ok && i < sections.size(); ++i) {
        if (wireSections[i].offset > filePos) {
            ok = writeZeros(fd, static_cast<std::size_t>(wireSections[i].offset - filePos));
            filePos = wireSections[i].offset;
        }
        for (const auto part : {sections[i].data, sections[i].more}) {
            if (!ok || part.empty()) continue;
            ok = writeAll(fd, part.data(), part.size());
            filePos += part.size();
        }
    }
    if (ok && totalBytes > filePos) {
        ok = writeZeros(fd, static_cast<std::size_t>(totalBytes - filePos));
    }
    if (ok) {
        int rc = 0;
        do {
            rc = ::fdatasync(fd);
        } while (rc < 0 && errno == EINTR);
        ok = (rc == 0);
    }
    const int writeErr = errno;
    if (::close(fd) != 0 && ok) {
        ok = false;
    }
    if (!ok) {
        ::unlink(tmpEncoded.c_str());
        return fail("Failed writing projection " + finalEncoded + ": " + std::strerror(writeErr));
    }
    if (::rename(tmpEncoded.c_str(), finalEncoded.c_str()) != 0) {
        const int renErr = errno;
        ::unlink(tmpEncoded.c_str());
        return fail("Failed publishing projection " + finalEncoded + ": " + std::strerror(renErr));
    }
    (void)fsyncDirectory(parentStr);
    removeAbandonedWrites(finalEncoded);
    return true;
}

std::string sqliteFileStamp(std::string_view dbPath)
{
    const std::string encoded = encodePath(dbPath);
    if (encoded.empty()) return {};
    struct stat st{};
    unsigned char hdr[100]{};
    const auto main = readLockedFile(encoded, hdr, sizeof(hdr), &st);
    if (main == LockedRead::Unavailable) return {};
    const bool hdrOk = main == LockedRead::Complete;

    std::uint32_t changeCounter = 0;
    std::uint32_t pageCount = 0;
    std::uint32_t schemaCookie = 0;
    if (hdrOk) {
        changeCounter = readBe32(hdr + 24);
        pageCount = readBe32(hdr + 28);
        schemaCookie = readBe32(hdr + 40);
    }

    std::uint64_t walSize = 0;
    std::int64_t walMtimeSec = 0;
    std::int64_t walMtimeNsec = 0;
    std::uint64_t walFingerprint = 0;
    const std::string walEncoded = encoded + "-wal";
    const int walFd = ::open(walEncoded.c_str(), O_RDONLY | O_CLOEXEC);
    if (walFd >= 0) {
        struct stat wst{};
        if (::fstat(walFd, &wst) == 0 && S_ISREG(wst.st_mode) && wst.st_size > 0) {
            walSize = static_cast<std::uint64_t>(wst.st_size);
            walMtimeSec = wst.st_mtim.tv_sec;
            walMtimeNsec = wst.st_mtim.tv_nsec;
            Xxh64Stream wh;
            std::byte head[64]{};
            const std::size_t headLen = static_cast<std::size_t>(std::min<off_t>(wst.st_size, 64));
            if (preadExact(walFd, head, headLen, 0)) {
                wh.update(std::span(head, headLen));
            }
            if (wst.st_size > 64) {
                std::byte tail[64]{};
                const std::size_t tailLen = static_cast<std::size_t>(std::min<off_t>(wst.st_size - 64, 64));
                if (preadExact(walFd, tail, tailLen, wst.st_size - static_cast<off_t>(tailLen))) {
                    wh.update(std::span(tail, tailLen));
                }
            }
            // Mix only the two 48-byte WalIndexHdr copies in SQLite's -shm
            // header (mxFrame, iChange, checksums) so in-place commits reusing
            // an untruncated WAL within one mtime tick produce a distinct
            // stamp while concurrent readers updating WalCkptInfo read-mark
            // slots at offset >= 96 do not invalidate the stamp.
            const std::string shmEncoded = encoded + "-shm";
            std::byte shmHdr[96]{};
            if (readLockedFile(shmEncoded, shmHdr, sizeof(shmHdr)) == LockedRead::Complete) {
                wh.update(std::span(shmHdr, sizeof(shmHdr)));
            }
            walFingerprint = wh.digest();
        }
        ::close(walFd);
    }

    char buf[256];
    const int n = std::snprintf(
        buf, sizeof(buf),
        "v1:%llu:%llu:%lld.%09lld:%u:%u:%u:w%llu:%lld.%09lld:%016llx",
        static_cast<unsigned long long>(st.st_ino),
        static_cast<unsigned long long>(st.st_size),
        static_cast<long long>(st.st_mtim.tv_sec),
        static_cast<long long>(st.st_mtim.tv_nsec),
        changeCounter,
        pageCount,
        schemaCookie,
        static_cast<unsigned long long>(walSize),
        static_cast<long long>(walMtimeSec),
        static_cast<long long>(walMtimeNsec),
        static_cast<unsigned long long>(walFingerprint));
    if (n <= 0) return {};
    return std::string(buf, static_cast<std::size_t>(std::min<int>(n, static_cast<int>(sizeof(buf) - 1))));
}

std::string projectionCachePath(std::string_view cacheDir, std::string_view prefix, std::string_view sourcePath)
{
    if (cacheDir.empty() || sourcePath.empty()) return {};
    const std::filesystem::path srcFs(encodePath(sourcePath));
    std::error_code ec;
    std::filesystem::path canonFs = std::filesystem::canonical(srcFs, ec);
    if (ec || canonFs.empty()) {
        ec.clear();
        canonFs = std::filesystem::absolute(srcFs, ec);
        if (ec || canonFs.empty()) canonFs = srcFs;
    }
    const std::string canonical = canonFs.string();
    const std::uint64_t hash = xxh64(std::span(reinterpret_cast<const std::byte *>(canonical.data()),
                                               canonical.size()));
    char hexBuf[17]{};
    std::snprintf(hexBuf, sizeof(hexBuf), "%016llx", static_cast<unsigned long long>(hash));
    const std::filesystem::path outPath = std::filesystem::path(encodePath(cacheDir))
        / "projections"
        / (encodePath(prefix) + "-" + std::string(hexBuf) + ".idx");
    return outPath.string();
}

} // namespace muzaiten::projections
