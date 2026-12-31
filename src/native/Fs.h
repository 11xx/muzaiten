#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/types.h>
#include <vector>

namespace muzaiten::native {

// Creates path and any missing parent directories.
[[nodiscard]] std::expected<void, std::string> ensureDir(
    const std::filesystem::path &path,
    mode_t mode = 0755);

// Creates path (and missing parents) and enforces mode 0700 on the leaf
// directory. Rejects symlinks and non-directories.
[[nodiscard]] std::expected<void, std::string> ensurePrivateDir(
    const std::filesystem::path &path);

// Fsyncs a directory descriptor (ignores EINVAL/EROFS for filesystems without
// directory fsync support).
[[nodiscard]] std::expected<void, std::string> fsyncDir(
    const std::filesystem::path &dirPath);

// Atomically writes bytes to path via a sibling temp file, fsync(file),
// rename(tmp, path), and fsyncDir(parent).
[[nodiscard]] std::expected<void, std::string> atomicWriteFile(
    const std::filesystem::path &path,
    std::span<const uint8_t> bytes,
    mode_t mode = 0644);

[[nodiscard]] std::expected<void, std::string> atomicWriteFile(
    const std::filesystem::path &path,
    std::string_view text,
    mode_t mode = 0644);

// Reads a file up to maxBytes. Fails if the file exceeds maxBytes or is a directory.
[[nodiscard]] std::expected<std::vector<uint8_t>, std::string> readFile(
    const std::filesystem::path &path,
    size_t maxBytes = 64 * 1024 * 1024);

[[nodiscard]] std::expected<std::string, std::string> readFileText(
    const std::filesystem::path &path,
    size_t maxBytes = 64 * 1024 * 1024);

// XDG Base Directory Specification paths. Relative XDG_* env values are ignored.
[[nodiscard]] std::filesystem::path xdgConfigHome();
[[nodiscard]] std::filesystem::path xdgDataHome();
[[nodiscard]] std::filesystem::path xdgCacheHome();
[[nodiscard]] std::filesystem::path xdgStateHome();
[[nodiscard]] std::filesystem::path xdgRuntimeDir();

// Percent-encodes a filesystem path for SQLite URI filenames (preserves
// RFC 3986 unreserved characters and '/').
[[nodiscard]] std::string percentEncodePath(std::string_view path);

// Percent-encodes a single URL query or form component (preserves RFC 3986
// unreserved characters only).
[[nodiscard]] std::string urlEncodeComponent(std::string_view value);

// Formats a local filesystem path as an RFC 8089 file:// URL matching Qt's
// QUrl::fromLocalFile(...).toEncoded().
[[nodiscard]] std::string fileUrlFromLocalPath(std::string_view nativePath);

// Strictly parses an empty-host local file:// URL into its native path.
// Rejects non-file schemes, non-empty hosts, queries, fragments, invalid
// percent escapes, raw spaces/delimiters/control bytes, and embedded NULs.
[[nodiscard]] std::optional<std::string> localPathFromFileUrl(std::string_view url);

// Wire-compatible replacement for QLockFile on Linux (O_CREAT|O_EXCL + flock +
// PID/app/hostname/machine-id/boot-id record). On the same host, an unheld lock
// whose boot ID differs or whose PID is dead, zombie, owned by another user, or
// reused by a different executable is treated as stale immediately. When
// staleLockTimeMs == 0, time-based expiry for foreign-host locks is disabled. An
// empty or incomplete record that nobody holds always expires, after 30 seconds
// unless staleLockTimeMs sets another age.
class LockFile {
public:
    explicit LockFile(std::filesystem::path path);
    ~LockFile();

    LockFile(const LockFile &) = delete;
    LockFile &operator=(const LockFile &) = delete;
    LockFile(LockFile &&other) noexcept;
    LockFile &operator=(LockFile &&other) noexcept;

    void setStaleLockTimeMs(int ms) noexcept { staleLockTimeMs_ = ms; }
    // Every LockFile owner holds flock(2) on the file until it exits. In this
    // mode that lock alone decides ownership: an unheld file belongs to nobody,
    // whatever its record says, and a held one is refused. The record stays
    // readable for owners that inspect it.
    void setKernelOwnership() noexcept { kernelOwnership_ = true; }
    [[nodiscard]] bool tryLock(std::string_view role = {});
    void unlock() noexcept;
    [[nodiscard]] bool isLocked() const noexcept { return fd_ >= 0; }

private:
    static constexpr int kUnfinishedRecordMs = 30000;

    [[nodiscard]] bool unfinishedRecordExpired(const struct stat &st) const noexcept;
    bool tryRemoveStaleLock();
    bool tryKernelLock(std::string_view role);

    std::filesystem::path path_;
    int fd_ = -1;
    dev_t dev_ = 0;
    ino_t ino_ = 0;
    int staleLockTimeMs_ = 30000;
    bool kernelOwnership_ = false;
};

// RAII temporary directory created with mode 0700 via mkdtemp(3) and
// recursively removed on destruction.
class ScopedTempDir {
public:
    ScopedTempDir() = default;
    ~ScopedTempDir();

    ScopedTempDir(const ScopedTempDir &) = delete;
    ScopedTempDir &operator=(const ScopedTempDir &) = delete;
    ScopedTempDir(ScopedTempDir &&other) noexcept;
    ScopedTempDir &operator=(ScopedTempDir &&other) noexcept;

    [[nodiscard]] static std::optional<ScopedTempDir> create(
        const std::filesystem::path &parentDir,
        std::string_view prefix);

    [[nodiscard]] const std::filesystem::path &path() const noexcept { return path_; }
    [[nodiscard]] bool isValid() const noexcept { return !path_.empty(); }

private:
    explicit ScopedTempDir(std::filesystem::path path)
        : path_(std::move(path))
    {
    }

    std::filesystem::path path_;
};

} // namespace muzaiten::native
