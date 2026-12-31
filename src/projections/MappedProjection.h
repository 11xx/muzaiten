#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace muzaiten::projections {

// Fast deterministic 64-bit XXH64 checksum used for projection headers,
// payloads, and string-index hashes.
std::uint64_t xxh64(std::span<const std::byte> data, std::uint64_t seed = 0) noexcept;
std::uint64_t xxh64(std::string_view text, std::uint64_t seed = 0) noexcept;

enum class OpenFailure {
    None,
    DisabledByEnv,
    NotFound,
    NotRegularFile,
    NonLocalFilesystem,
    TooSmall,
    SizeMismatch,
    BadMagic,
    BadVersion,
    BadEndianness,
    CorruptHeader,
    CorruptSectionTable,
    StampMismatch,
    MapFailed,
};

struct OpenOptions {
    std::string_view expectedStamp;
    bool verifyPayloadChecksum = false;
    bool forceRejectFilesystem = false;
    bool ignoreEnvDisable = false;
};

struct SectionSpec {
    std::uint32_t id = 0;
    std::uint32_t alignment = 8;
    std::span<const std::byte> data;
    // Written directly after data, as one section.
    std::span<const std::byte> more = {};
};

// Immutable, read-only MAP_SHARED snapshot of a packed projection file.
// Holds no open file descriptor after mapping; the kernel pins the inode
// until the last shared_ptr releases the VMA, making atomic rename swaps
// SIGBUS-free for concurrent readers.
class MappedSnapshot final {
public:
    MappedSnapshot(const MappedSnapshot &) = delete;
    MappedSnapshot &operator=(const MappedSnapshot &) = delete;
    ~MappedSnapshot();

    std::array<char, 8> magic() const noexcept { return m_magic; }
    std::uint32_t formatVersion() const noexcept { return m_formatVersion; }
    std::string_view stamp() const noexcept { return m_stamp; }
    std::size_t totalBytes() const noexcept { return m_size; }
    std::uint64_t payloadChecksum() const noexcept { return m_payloadChecksum; }
    std::span<const std::byte> bytes() const noexcept;

    // Verifies the full payload XXH64 checksum against the header.
    bool verifyPayloadChecksum() const noexcept;

    std::optional<std::span<const std::byte>> section(std::uint32_t id) const noexcept;

    template <typename T>
    std::optional<std::span<const T>> sectionAs(std::uint32_t id) const noexcept
    {
        static_assert(std::is_trivially_copyable_v<T>, "Mapped section elements must be trivially copyable");
        const auto raw = section(id);
        if (!raw) return std::nullopt;
        if (raw->size() % sizeof(T) != 0) return std::nullopt;
        if (raw->empty()) return std::span<const T>{};
        const auto addr = reinterpret_cast<std::uintptr_t>(raw->data());
        if (addr % alignof(T) != 0) return std::nullopt;
        return std::span<const T>(reinterpret_cast<const T *>(raw->data()), raw->size() / sizeof(T));
    }

    void adviseSequential() const noexcept;
    void adviseRandom() const noexcept;
    void adviseDontNeed() const noexcept;

private:
    struct SectionEntry {
        std::uint32_t id = 0;
        std::uint64_t offset = 0;
        std::uint64_t length = 0;
    };

    friend struct OpenResult openMappedProjection(std::string_view path,
                                                  const std::array<char, 8> &expectedMagic,
                                                  std::uint32_t expectedVersion,
                                                  const OpenOptions &options);

    MappedSnapshot() = default;

    void *m_base = nullptr;
    std::size_t m_size = 0;
    std::array<char, 8> m_magic{};
    std::uint32_t m_formatVersion = 0;
    std::uint64_t m_payloadOffset = 0;
    std::uint64_t m_payloadChecksum = 0;
    std::string m_stamp;
    std::unique_ptr<SectionEntry[]> m_sections;
    std::size_t m_sectionCount = 0;
};

struct OpenResult {
    std::shared_ptr<const MappedSnapshot> snapshot;
    OpenFailure failure = OpenFailure::None;
    std::string error;

    explicit operator bool() const noexcept { return snapshot != nullptr; }
};

// Returns false for network/FUSE filesystems (NFS, CIFS/SMB, 9p, FUSE, Ceph,
// Lustre, AFS, etc.) where MAP_SHARED projections risk SIGBUS or stale coherence.
bool isLocalMmapFilesystem(int fd) noexcept;
bool isPathMmapSafe(std::string_view path);

OpenResult openMappedProjection(std::string_view path,
                                const std::array<char, 8> &expectedMagic,
                                std::uint32_t expectedVersion,
                                const OpenOptions &options = {});

// Atomically publishes a packed projection file via temp file (0600) ->
// fdatasync -> rename -> parent directory fsync. Never mutates an existing
// target inode in place.
bool writeMappedProjection(std::string_view path,
                           const std::array<char, 8> &magic,
                           std::uint32_t formatVersion,
                           std::string_view stamp,
                           std::span<const SectionSpec> sections,
                           std::string *errorOut = nullptr);

// Computes a fast (<20 us) freshness stamp for a SQLite database and its
// optional -wal sidecar without opening SQLite: combines inode, file size,
// SQLite header change counter / page count / schema cookie, and WAL size +
// head/tail fingerprint.
std::string sqliteFileStamp(std::string_view dbPath);

// Resolves <cacheDir>/projections/<prefix>-<16hex(canonicalSourcePath)>.idx.
std::string projectionCachePath(std::string_view cacheDir, std::string_view prefix, std::string_view sourcePath);

} // namespace muzaiten::projections
