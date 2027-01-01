#include "app/RecoveryFolder.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include "core/ScanReadWitness.h"
#include "core/Version.h"

#include "app/StorePathChecks.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "core/SdBusLoopDriver.h"
#include "domain/CoreStore.h"
#include "fs/FilePublish.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Log.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <ctime>
#include <sstream>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

using namespace muzaiten::domain;
using muzaiten::native::Json;
namespace nj = muzaiten::native;
namespace fs = std::filesystem;

namespace {

// A copy reads the whole library, however small the change is. Copies that take
// longer than quickCopyMs are followed by a pause in proportion, so that they
// stay a small part of the running time.
constexpr std::int64_t quickCopyMs = 1000;
constexpr std::int64_t pausePerCopyMs = 50;
constexpr std::int64_t maximumPauseMs = 1800000;

constexpr std::int64_t quietMs = 2000;
constexpr std::int64_t startupDelayMs = 15000;
constexpr std::int64_t maximumDelayMs = 60000;
constexpr std::int64_t retryDelayMs = 30000;
// A folder that did not answer can answer again without any event.
constexpr std::int64_t recheckDelayMs = 300000;
// The file with the saved choice. It has to stay readable at every start.
constexpr std::size_t choiceBytes = 65536;

// Each attempt can read the whole library, so attempts that keep failing get
// rarer. The last delay repeats. A failure that does not pass by itself starts
// at a later step.
constexpr std::int64_t minuteMs = 60000, hourMs = 60 * minuteMs, dayMs = 24 * hourMs;
constexpr std::array<std::int64_t, 6> backoffMs{minuteMs, 5 * minuteMs, 30 * minuteMs, 2 * hourMs, 6 * hourMs, dayMs};
constexpr std::size_t lastingFailureStep = 4;
// The listener learns about temporary failures from this attempt on.
constexpr int recurringFailures = 3;
constexpr std::int64_t warningIntervalMs = 7 * dayMs;
// A point whose files look unchanged is still read again after this time, which
// finds damage that leaves no trace in the file system.
constexpr std::int64_t savedPointMs = 7 * dayMs;

std::int64_t wallMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string dayText(std::int64_t ms)
{
    const auto seconds = static_cast<std::time_t>(ms / 1000);
    std::tm local{};
    if (!::localtime_r(&seconds, &local)) return {};
    static constexpr std::array months{"January", "February", "March", "April", "May", "June", "July", "August",
        "September", "October", "November", "December"};
    return std::format("{} {} {}", local.tm_mday, months.at(static_cast<std::size_t>(local.tm_mon)), local.tm_year + 1900);
}

// The words for the listener. The log has the technical detail.
std::string plainReason(CoreErrorCode code, const std::string &detail)
{
    switch (code) {
    case CoreErrorCode::Storage:
        return "The recovery folder or the cache folder cannot be read or written.";
    case CoreErrorCode::ResourceRefused:
        return "There is not enough disk space or memory for the copy.";
    case CoreErrorCode::RecoveryRequired:
        if (detail == checkpointDiverged || detail == checkpointBehind)
            return "The library was set back to an earlier state, so it does not continue the last copy. Choose another folder for new copies.";
        return "A file of the last copy is damaged, missing or changed.";
    case CoreErrorCode::UnsafePath:
        return detail;
    default:
        return "The copy cannot hold a part of this library.";
    }
}

std::string witnessText(const ScanReadWitness &version)
{
    const auto &signature = version.signature;
    return std::format("{} {} {} {} {} {} {}", signature.size, signature.mtimeSeconds, signature.mtimeNanoseconds.value_or(-1),
        version.device, version.inode, version.ctimeSeconds, version.ctimeNanoseconds);
}

std::optional<ScanReadWitness> witnessFrom(const std::string &text)
{
    std::istringstream input(text);
    ScanReadWitness version{};
    auto &signature = version.signature;
    int nanoseconds = 0;
    if (!(input >> signature.size >> signature.mtimeSeconds >> nanoseconds
        >> version.device >> version.inode >> version.ctimeSeconds >> version.ctimeNanoseconds))
        return {};
    if (nanoseconds >= 0) signature.mtimeNanoseconds = nanoseconds;
    return version;
}

// A full disk, a drive that stops answering and a busy store can all recover
// without a new choice from the listener. A full disk and an exceeded limit
// both arrive as ResourceRefused.
bool isTemporaryFailure(const CoreError &error)
{
    return error.code == CoreErrorCode::Storage || error.code == CoreErrorCode::ResourceRefused;
}

std::string pathOf(const Json &choice) { return nj::getString(choice, "folder"); }

bool sameCut(const PairedCut &a, const PairedCut &b)
{
    return a.complete() && b.complete() && a.coreFrontier == b.coreFrontier
        && a.historyFrontier == b.historyFrontier && a.applied == b.applied;
}

std::string nativeName(const fs::path &path) { return path.string(); }

bool isValidNonNullUuid36(const std::string &value)
{
    if (value.size() != 36) return false;
    bool nonZero = false;
    for (std::size_t i = 0; i < 36; ++i) {
        const unsigned char c = static_cast<unsigned char>(value.at(i));
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else {
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            if (!hex) return false;
            if (c != '0') nonZero = true;
        }
    }
    return nonZero;
}

bool isReadOnlyMount(const fs::path &folder)
{
    struct statvfs vfs{};
    return ::statvfs(folder.c_str(), &vfs) == 0 && (vfs.f_flag & ST_RDONLY) != 0;
}

bool pathIsDir(const std::string &p)
{
    if (p.empty()) return false;
    std::error_code ec;
    return fs::is_directory(fs::path(p), ec);
}

std::string parentDirPath(const std::string &p)
{
    std::error_code ec;
    fs::path abs = fs::absolute(fs::path(p), ec).lexically_normal();
    std::string out = abs.parent_path().string();
    if (out.empty()) out = "/";
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

bool overlapsProfile(const fs::path &folder, const AppPaths::Profile &profile)
{
    for (const auto &path : {profile.root, profile.data, profile.state, profile.cache, profile.config}) {
        if (path.empty()) continue;
        const auto storage = StorePaths::resolvedPath(path);
        if (StorePaths::within(folder, storage) || StorePaths::within(storage, folder)) return true;
    }
    return false;
}

CheckpointDirectoryIdentity directoryIdentity(const fs::path &folder, bool writable)
{
    const auto name = nativeName(folder);
    const std::string nameStd = name;
    struct stat info {};
    if (::lstat(folder.c_str(), &info) != 0)
        throw StorePaths::Refusal(nameStd, std::format("The recovery directory at {} is unavailable. Reconnect its volume or choose another location.", name));
    if (S_ISLNK(info.st_mode) || !folder.is_absolute() || StorePaths::resolvedPath(nameStd) != folder)
        throw StorePaths::Refusal(nameStd, std::format("The recovery directory path {} uses a symbolic link. Choose another location.", name));
    if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
        throw StorePaths::Refusal(nameStd, std::format("{} must be a private directory owned by you. Check its type, ownership and permissions or choose another location.", name));
    if (writable && (::access(folder.c_str(), W_OK | X_OK) != 0 || isReadOnlyMount(folder)))
        throw StorePaths::Refusal(nameStd, std::format("The recovery directory at {} is read-only. Check its permissions or choose a writable location.", name));
    return {info.st_dev, info.st_ino};
}

std::optional<struct stat> recoveryMarkerFile(const fs::path &path)
{
    try {
        return StorePaths::privateFile(path);
    } catch (const StorePaths::Refusal &) {
        const auto name = nativeName(path);
        throw StorePaths::Refusal(name, std::format("Cannot safely read the recovery identity file at {}. Check its type, ownership and permissions or choose another location.", name));
    }
}

constexpr auto kArchiveName = "Muzaiten Recovery";
constexpr auto kMarkerName = ".muzaiten-recovery-folder";

std::string folderMarker(const fs::path &folder, bool create)
{
    const auto path = folder / kMarkerName;
    const auto name = nativeName(path);
    const std::string nameStd = name;
    auto info = recoveryMarkerFile(path);
    if (info && create && info->st_size == 0) {
        // Its creation was interrupted before it named the folder.
        if (::unlink(path.c_str()) != 0)
            throw StorePaths::Refusal(nameStd, "Cannot record the recovery directory identity.");
        info.reset();
    }
    if (!info && create) {
        const std::string identity = muzaiten::native::randomUuidV4();
        const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            const bool saved = ::write(fd, identity.data(), identity.size()) == static_cast<ssize_t>(identity.size())
                && ::fsync(fd) == 0;
            ::close(fd);
            if (!saved) {
                ::unlink(path.c_str());
                throw StorePaths::Refusal(nameStd, "Cannot record the recovery directory identity.");
            }
            const int parent = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            const bool synced = parent >= 0 && ::fsync(parent) == 0;
            if (parent >= 0) ::close(parent);
            if (!synced)
                throw StorePaths::Refusal(nameStd, "Cannot sync the recovery directory identity.");
        } else if (errno != EEXIST) {
            throw StorePaths::Refusal(nameStd, "Cannot record the recovery directory identity.");
        }
        info = recoveryMarkerFile(path);
    }
    if (info && info->st_size == 36) {
        if (const auto bytes = muzaiten::native::readFileText(path, 37)) {
            if (isValidNonNullUuid36(*bytes)) return *bytes;
        }
    }
    throw StorePaths::Refusal(nameStd, std::format("The recovery directory identity is missing or invalid at {}. Reconnect the original volume or choose another location.", name));
}

bool outsideAppStorage(const fs::path &path, const AppPaths::Profile &profile)
{
    return !overlapsProfile(path, profile) && !overlapsProfile(path, AppPaths::ordinaryProfile())
        && !overlapsProfile(path, AppPaths::xdgProfile());
}

Json pointStatus(const CheckpointManifest &manifest)
{
    const auto &tip = manifest.segments.back();
    return Json{
        {"generation", tip.generation},
        {"sha256", muzaiten::native::toHex(std::span<const std::uint8_t>(tip.digest.data(), tip.digest.size()))},
        {"completed", std::to_string(manifest.completedAtMs)},
        {"core", std::to_string(manifest.cut.coreFrontier)},
        {"history", std::to_string(manifest.cut.historyFrontier)},
        {"pair", std::to_string(manifest.cut.applied)},
        {"segments", static_cast<int>(manifest.segments.size())},
    };
}

bool meetsCut(const Json &point, const PairedCut &cut)
{
    return point.is_object() && !point.empty() && cut.complete()
        && nj::getString(point, "core") == std::to_string(cut.coreFrontier)
        && nj::getString(point, "history") == std::to_string(cut.historyFrontier)
        && nj::getString(point, "pair") == std::to_string(cut.applied);
}

void drainMountTable(int fd)
{
    char buffer[4096];
    if (::lseek(fd, 0, SEEK_SET) >= 0)
        while (::read(fd, buffer, sizeof buffer) > 0) {}
}

constexpr std::int64_t kMaxUiConfigFileBytes = 1024 * 1024;
constexpr std::size_t kMaxUiConfigFiles = 128;
constexpr std::int64_t kMaxUiConfigManifestBytes = 256 * 1024;
constexpr int kMaxUiConfigTreeDepth = 4;
constexpr auto kUiConfigDirName = "ui-config";
constexpr auto kUiConfigManifestName = "manifest.json";
constexpr auto kUiConfigSchema = "muzaiten-ui-config-snapshot/1";

class ScopedFd final {
public:
    explicit ScopedFd(int fd = -1) noexcept : m_fd(fd) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    ScopedFd(ScopedFd &&other) noexcept : m_fd(other.m_fd) { other.m_fd = -1; }
    ScopedFd &operator=(ScopedFd &&other) noexcept
    {
        if (this != &other) {
            reset();
            m_fd = other.m_fd;
            other.m_fd = -1;
        }
        return *this;
    }

    int get() const noexcept { return m_fd; }
    explicit operator bool() const noexcept { return m_fd >= 0; }
    void reset(int fd = -1) noexcept
    {
        if (m_fd >= 0) ::close(m_fd);
        m_fd = fd;
    }

private:
    int m_fd = -1;
};

class ScopedDir final {
public:
    explicit ScopedDir(DIR *dir = nullptr) noexcept : m_dir(dir) {}
    ~ScopedDir()
    {
        if (m_dir) ::closedir(m_dir);
    }
    ScopedDir(const ScopedDir &) = delete;
    ScopedDir &operator=(const ScopedDir &) = delete;

    DIR *get() const noexcept { return m_dir; }
    explicit operator bool() const noexcept { return m_dir != nullptr; }

private:
    DIR *m_dir = nullptr;
};

struct UiConfigEntry {
    std::string rel;
    std::string bytes;
    std::string sha256;
};

struct RelParts {
    std::vector<std::string> subdirs;
    std::string leafName;
};

enum class ReadPresence {
    Missing,
    Present,
    Failed,
};

enum class DirOpenPresence {
    Missing,
    Present,
    Failed,
};

bool failUiConfig(std::string *error, const std::string &message)
{
    if (error) *error = message;
    return false;
}

bool hasUnsafeRawPath(const std::string &path)
{
    if (path.empty() || path.contains('\\') || path.contains('\0')) return true;
    const auto parts = muzaiten::native::split(path, '/');
    for (const auto &part : parts) {
        if (part == ".." || part == ".") return true;
    }
    return false;
}

std::string stripTrailingSlashes(std::string path)
{
    while (path.size() > 1 && path.ends_with('/')) path.pop_back();
    return path;
}

bool isSafeLeafName(const std::string &name)
{
    if (name.empty() || name.size() > 255 || name == "." || name == ".." || name.starts_with('.'))
        return false;
    for (const unsigned char code : name) {
        if (code == '/' || code == '\\' || code < 0x20 || code == 0x7f) return false;
    }
    return true;
}

bool isAllowedUiConfigRelPath(const std::string &rel)
{
    if (rel.empty() || rel.starts_with('/') || rel.ends_with('/') || rel.contains('\\')
        || rel.contains('\0'))
        return false;
    if (rel == "config/muzaiten.conf" || rel == "state/umber/workspace.state") return true;
    const auto parts = muzaiten::native::split(rel, '/');
    if (parts.size() != 3 || parts.at(0) != "config") return false;
    const std::string_view dirName = parts.at(1);
    const std::string_view fileName = parts.at(2);
    if (!isSafeLeafName(std::string(fileName))) return false;
    if (dirName == "layouts")
        return fileName.ends_with(".layout") || fileName.ends_with(".json");
    if (dirName == "skins")
        return fileName.ends_with(".skin");
    return false;
}

bool isValidSha256Hex(const std::string &hex)
{
    if (hex.size() != 64) return false;
    for (const unsigned char code : hex) {
        const bool ok = (code >= '0' && code <= '9') || (code >= 'a' && code <= 'f');
        if (!ok) return false;
    }
    return true;
}

std::string sha256Hex(const std::string &bytes)
{
    return muzaiten::native::sha256Hex(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(bytes.data()), static_cast<size_t>(bytes.size())));
}

RelParts splitValidatedRel(const std::string &rel)
{
    const auto parts = muzaiten::native::split(rel, '/');
    RelParts result;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i)
        result.subdirs.emplace_back(parts.at(i));
    result.leafName = std::string(parts.back());
    return result;
}

bool validateRecoveryRoot(const std::string &recoveryFolder, bool writable, fs::path &outFolder, std::string *error)
{
    if (hasUnsafeRawPath(recoveryFolder))
        return failUiConfig(error, "The recovery directory path contains unsafe traversal components.");
    const std::string trimmed = stripTrailingSlashes(recoveryFolder);
    const fs::path folder = StorePaths::absolute(trimmed);
    try {
        (void)directoryIdentity(folder, writable);
    } catch (const StorePaths::Refusal &failure) {
        return failUiConfig(error, failure.what());
    }
    outFolder = folder;
    return true;
}

bool validateProfileCategoryDir(const std::string &rawPath, const char *label, fs::path &outPath, bool &exists,
                                std::string *error)
{
    exists = false;
    const std::string labelText(label);
    if (rawPath.empty())
        return failUiConfig(error, std::format("The {} directory path is empty.", labelText));
    if (hasUnsafeRawPath(rawPath))
        return failUiConfig(error, std::format("The {} directory path contains unsafe traversal components.", labelText));
    const std::string trimmed = stripTrailingSlashes(rawPath);
    const fs::path absPath = StorePaths::absolute(trimmed);
    if (!absPath.is_absolute())
        return failUiConfig(error, std::format("The {} directory path must be absolute.", labelText));
    try {
        if (StorePaths::resolvedPath(trimmed) != absPath)
            return failUiConfig(error, std::format("The {} directory path uses a symbolic link or alias.", labelText));
    } catch (const StorePaths::Refusal &failure) {
        return failUiConfig(error, failure.what());
    }
    struct stat info {};
    if (::lstat(absPath.c_str(), &info) != 0) {
        if (errno == ENOENT) {
            outPath = absPath;
            return true;
        }
        return failUiConfig(error, std::format("Cannot inspect the {} directory at {}.", labelText, trimmed));
    }
    if (S_ISLNK(info.st_mode))
        return failUiConfig(error, std::format("Refusing symbolic link for the {} directory at {}.", labelText, trimmed));
    if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid())
        return failUiConfig(error, std::format("The {} directory at {} must be a directory owned by you.", labelText, trimmed));
    outPath = absPath;
    exists = true;
    return true;
}

ReadPresence readRegularFileAt(int parentFd, const char *name, const std::string &displayPath,
                               std::int64_t maxBytes, bool requirePrivate, std::string &outBytes, std::string *error)
{
    outBytes.clear();
    struct stat linfo {};
    if (::fstatat(parentFd, name, &linfo, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return ReadPresence::Missing;
        failUiConfig(error, std::format("Cannot inspect {}.", displayPath));
        return ReadPresence::Failed;
    }
    if (S_ISLNK(linfo.st_mode)) {
        failUiConfig(error, std::format("Refusing symbolic link at {}.", displayPath));
        return ReadPresence::Failed;
    }
    if (!S_ISREG(linfo.st_mode)) {
        failUiConfig(error, std::format("Refusing non-regular file at {}.", displayPath));
        return ReadPresence::Failed;
    }

    const ScopedFd fd(::openat(parentFd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (!fd) {
        if (errno == ELOOP) {
            failUiConfig(error, std::format("Refusing symbolic link at {}.", displayPath));
        } else {
            failUiConfig(error, std::format("Cannot open {} for reading.", displayPath));
        }
        return ReadPresence::Failed;
    }

    struct stat st {};
    if (::fstat(fd.get(), &st) != 0) {
        failUiConfig(error, std::format("Cannot inspect open file {}.", displayPath));
        return ReadPresence::Failed;
    }
    if (!S_ISREG(st.st_mode)) {
        failUiConfig(error, std::format("Refusing non-regular file at {}.", displayPath));
        return ReadPresence::Failed;
    }
    if (st.st_uid != ::geteuid()) {
        failUiConfig(error, std::format("Refusing file not owned by you at {}.", displayPath));
        return ReadPresence::Failed;
    }
    if (requirePrivate && (st.st_nlink != 1 || (st.st_mode & 077U) != 0U)) {
        failUiConfig(error, std::format("Refusing unsafe file permissions or link count at {}.", displayPath));
        return ReadPresence::Failed;
    }
    if (st.st_size < 0 || static_cast<std::int64_t>(st.st_size) > maxBytes) {
        failUiConfig(error, std::format("File {} exceeds the maximum UI configuration snapshot size.", displayPath));
        return ReadPresence::Failed;
    }

    std::string buffer;
    buffer.reserve(static_cast<std::ptrdiff_t>(st.st_size));
    std::array<char, 16384> chunk {};
    for (;;) {
        const ssize_t got = ::read(fd.get(), chunk.data(), chunk.size());
        if (got < 0) {
            if (errno == EINTR) continue;
            failUiConfig(error, std::format("Failed reading {}.", displayPath));
            return ReadPresence::Failed;
        }
        if (got == 0) break;
        if (static_cast<std::int64_t>(buffer.size()) + static_cast<std::int64_t>(got) > maxBytes) {
            failUiConfig(error, std::format("File {} exceeds the maximum UI configuration snapshot size.", displayPath));
            return ReadPresence::Failed;
        }
        buffer.append(chunk.data(), static_cast<std::ptrdiff_t>(got));
    }
    outBytes = std::move(buffer);
    return ReadPresence::Present;
}

DirOpenPresence openSubdirNoFollow(int parentFd, const char *name, const std::string &displayPath,
                                   bool requirePrivate, ScopedFd &outFd, std::string *error)
{
    outFd.reset();
    struct stat linfo {};
    if (::fstatat(parentFd, name, &linfo, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return DirOpenPresence::Missing;
        failUiConfig(error, std::format("Cannot inspect directory {}.", displayPath));
        return DirOpenPresence::Failed;
    }
    if (S_ISLNK(linfo.st_mode)) {
        failUiConfig(error, std::format("Refusing symbolic link directory at {}.", displayPath));
        return DirOpenPresence::Failed;
    }
    if (!S_ISDIR(linfo.st_mode)) {
        failUiConfig(error, std::format("Expected a directory at {}.", displayPath));
        return DirOpenPresence::Failed;
    }

    ScopedFd fd(::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) {
        if (errno == ELOOP) {
            failUiConfig(error, std::format("Refusing symbolic link directory at {}.", displayPath));
        } else {
            failUiConfig(error, std::format("Cannot open directory {}.", displayPath));
        }
        return DirOpenPresence::Failed;
    }
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0) {
        failUiConfig(error, std::format("Cannot inspect open directory {}.", displayPath));
        return DirOpenPresence::Failed;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        failUiConfig(error, std::format("Directory {} must be owned by you.", displayPath));
        return DirOpenPresence::Failed;
    }
    if (requirePrivate && (st.st_mode & 077U) != 0U) {
        failUiConfig(error, std::format("Directory {} must have private 0700 permissions.", displayPath));
        return DirOpenPresence::Failed;
    }
    outFd = std::move(fd);
    return DirOpenPresence::Present;
}

bool ensureSubdirNoFollow(int parentFd, const char *name, const std::string &displayPath,
                          bool requirePrivate, ScopedFd &outFd, std::string *error)
{
    bool created = false;
    if (::mkdirat(parentFd, name, 0700U) == 0) {
        created = true;
    } else if (errno != EEXIST) {
        return failUiConfig(error, std::format("Cannot create directory {}.", displayPath));
    }
    const auto presence = openSubdirNoFollow(parentFd, name, displayPath, requirePrivate, outFd, error);
    if (presence != DirOpenPresence::Present) {
        if (presence == DirOpenPresence::Missing)
            return failUiConfig(error, std::format("Directory {} disappeared during creation.", displayPath));
        return false;
    }
    if (created && ::fsync(parentFd) != 0)
        return failUiConfig(error, std::format("Cannot sync parent directory for {}.", displayPath));
    return true;
}

bool listDirectoryNames(int dirFd, const std::string &displayPath, std::vector<std::string> &outNames, std::string *error)
{
    outNames.clear();
    const int dupFd = ::fcntl(dirFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0)
        return failUiConfig(error, std::format("Cannot inspect directory {}.", displayPath));
    ScopedDir dir(::fdopendir(dupFd));
    if (!dir) {
        ::close(dupFd);
        return failUiConfig(error, std::format("Cannot read directory {}.", displayPath));
    }
    ::rewinddir(dir.get());
    for (;;) {
        errno = 0;
        const dirent *item = ::readdir(dir.get());
        if (!item) {
            if (errno != 0)
                return failUiConfig(error, std::format("Failed reading directory {}.", displayPath));
            break;
        }
        const std::string_view name(item->d_name);
        if (name == "." || name == "..") continue;
        outNames.emplace_back(name);
    }
    std::ranges::sort(outNames);
    return true;
}

bool collectFilteredDir(int parentFd, const char *subdirName, const fs::path &parentPath, const std::string &relDir,
                        bool allowJson, std::vector<UiConfigEntry> &entries, std::string *error)
{
    const fs::path dirPath = parentPath / subdirName;
    ScopedFd subFd;
    const auto opened = openSubdirNoFollow(parentFd, subdirName, nativeName(dirPath), false, subFd, error);
    if (opened == DirOpenPresence::Missing) return true;
    if (opened == DirOpenPresence::Failed) return false;

    std::vector<std::string> names;
    if (!listDirectoryNames(subFd.get(), nativeName(dirPath), names, error)) return false;

    for (const auto &rawName : names) {
        const std::string name = rawName;
        const bool match = allowJson
            ? (name.ends_with(".layout") || name.ends_with(".json"))
            : name.ends_with(".skin");
        if (!match) continue;
        if (!isSafeLeafName(name))
            return failUiConfig(error, std::format("Refusing unsafe UI configuration filename {}.", nativeName(dirPath / rawName)));
        if (entries.size() >= kMaxUiConfigFiles)
            return failUiConfig(error, std::format("UI configuration snapshot exceeds the limit of {} files.", static_cast<unsigned long long>(kMaxUiConfigFiles)));
        std::string bytes;
        const auto presence = readRegularFileAt(subFd.get(), rawName.c_str(), nativeName(dirPath / rawName),
                                                kMaxUiConfigFileBytes, false, bytes, error);
        if (presence == ReadPresence::Failed) return false;
        if (presence == ReadPresence::Missing) continue;
        const std::string rel = relDir + "/" + name;
        if (!isAllowedUiConfigRelPath(rel))
            return failUiConfig(error, std::format("Refusing unexpected UI configuration relative path {}.", rel));
        const std::string digest = sha256Hex(bytes);
        entries.push_back({rel, std::move(bytes), digest});
    }
    return true;
}

bool rejectUnsafeUiConfigTree(int dirFd, const fs::path &dirPath, int depth, bool repairModes, std::string *error)
{
    if (depth > kMaxUiConfigTreeDepth)
        return failUiConfig(error, std::format("UI configuration snapshot directory depth limit exceeded at {}.", nativeName(dirPath)));
    std::vector<std::string> names;
    if (!listDirectoryNames(dirFd, nativeName(dirPath), names, error)) return false;

    for (const auto &rawName : names) {
        const fs::path childPath = dirPath / rawName;
        struct stat st {};
        if (::fstatat(dirFd, rawName.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0)
            return failUiConfig(error, std::format("Cannot inspect snapshot entry {}.", nativeName(childPath)));
        if (S_ISLNK(st.st_mode))
            return failUiConfig(error, std::format("Refusing symbolic link inside UI configuration snapshot at {}.", nativeName(childPath)));
        if (st.st_uid != ::geteuid())
            return failUiConfig(error, std::format("Refusing snapshot entry not owned by you at {}.", nativeName(childPath)));
        if (S_ISDIR(st.st_mode)) {
            if ((st.st_mode & 077U) != 0U)
                return failUiConfig(error, std::format("Snapshot directory {} must have private 0700 permissions.", nativeName(childPath)));
            ScopedFd subFd;
            const auto opened = openSubdirNoFollow(dirFd, rawName.c_str(), nativeName(childPath), true, subFd, error);
            if (opened != DirOpenPresence::Present) return false;
            if (!rejectUnsafeUiConfigTree(subFd.get(), childPath, depth + 1, repairModes, error)) return false;
        } else if (S_ISREG(st.st_mode)) {
            // A snapshot that was interrupted between the publication of a file
            // and its permissions leaves the default mode behind.
            if (repairModes && st.st_nlink == 1 && (st.st_mode & 077U) != 0U
                && ::fchmodat(dirFd, rawName.c_str(), 0600U, 0) == 0)
                continue;
            if (st.st_nlink != 1 || (st.st_mode & 077U) != 0U)
                return failUiConfig(error, std::format("Snapshot file {} must have private 0600 permissions.", nativeName(childPath)));
        } else {
            return failUiConfig(error, std::format("Refusing non-regular file inside UI configuration snapshot at {}.", nativeName(childPath)));
        }
    }
    return true;
}

bool publishPrivateFile(int parentFd, const char *leafName, const fs::path &fullPath,
                        const std::string &bytes, std::string *error)
{
    struct stat existing {};
    if (::fstatat(parentFd, leafName, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(existing.st_mode))
            return failUiConfig(error, std::format("Refusing to overwrite symbolic link at {}.", nativeName(fullPath)));
        if (!S_ISREG(existing.st_mode))
            return failUiConfig(error, std::format("Refusing to overwrite non-regular file at {}.", nativeName(fullPath)));
        if (existing.st_uid != ::geteuid() || existing.st_nlink != 1)
            return failUiConfig(error, std::format("Refusing to overwrite unsafe file at {}.", nativeName(fullPath)));
    } else if (errno != ENOENT) {
        return failUiConfig(error, std::format("Cannot inspect destination file {}.", nativeName(fullPath)));
    }

    if (FilePublish::publish(
            fullPath.string(),
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.data()),
                                          static_cast<std::size_t>(bytes.size())),
            /*replace=*/true) != FilePublish::Outcome::Published)
        return failUiConfig(error, std::format("Cannot atomically publish {}.", nativeName(fullPath)));

    const ScopedFd written(::openat(parentFd, leafName, O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!written)
        return failUiConfig(error, std::format("Cannot verify published file {}.", nativeName(fullPath)));
    struct stat after {};
    if (::fstat(written.get(), &after) != 0 || !S_ISREG(after.st_mode) || after.st_uid != ::geteuid()
        || after.st_nlink != 1)
        return failUiConfig(error, std::format("Published file {} failed ownership or type verification.", nativeName(fullPath)));
    if (::fchmod(written.get(), 0600U) != 0)
        return failUiConfig(error, std::format("Cannot set private 0600 permissions on {}.", nativeName(fullPath)));
    if (::fsync(written.get()) != 0)
        return failUiConfig(error, std::format("Cannot sync published file {}.", nativeName(fullPath)));
    return true;
}

// Publishes the bytes only when the file does not hold them yet. A snapshot
// follows every checkpoint, and settings change far less often.
bool updatePrivateFile(int parentFd, const char *leafName, const fs::path &fullPath,
                       const std::string &bytes, std::string *error)
{
    std::string held;
    if (readRegularFileAt(parentFd, leafName, nativeName(fullPath), kMaxUiConfigFileBytes, true, held, nullptr)
            == ReadPresence::Present && held == bytes)
        return true;
    if (!publishPrivateFile(parentFd, leafName, fullPath, bytes, error)) return false;
    if (::fsync(parentFd) != 0)
        return failUiConfig(error, std::format("Cannot sync snapshot directory {}.", nativeName(fullPath.parent_path())));
    return true;
}

bool pruneStaleUiConfig(int dirFd, const fs::path &dirPath, const std::string &relPrefix,
                        const std::set<std::string> &keepRel, int depth, std::string *error)
{
    if (depth > kMaxUiConfigTreeDepth)
        return failUiConfig(error, std::format("UI configuration snapshot directory depth limit exceeded at {}.", nativeName(dirPath)));
    std::vector<std::string> names;
    if (!listDirectoryNames(dirFd, nativeName(dirPath), names, error)) return false;

    bool removed = false;
    for (const auto &rawName : names) {
        const fs::path childPath = dirPath / rawName;
        const std::string decoded = rawName;
        const std::string childRel = relPrefix.empty() ? decoded : relPrefix + "/" + decoded;
        struct stat st {};
        if (::fstatat(dirFd, rawName.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            return failUiConfig(error, std::format("Cannot inspect snapshot entry {} during cleanup.", nativeName(childPath)));
        }
        if (S_ISLNK(st.st_mode))
            return failUiConfig(error, std::format("Refusing symbolic link at {} during cleanup.", nativeName(childPath)));
        if (S_ISDIR(st.st_mode)) {
            ScopedFd subFd;
            const auto opened = openSubdirNoFollow(dirFd, rawName.c_str(), nativeName(childPath), true, subFd, error);
            if (opened == DirOpenPresence::Missing) continue;
            if (opened != DirOpenPresence::Present) return false;
            if (!pruneStaleUiConfig(subFd.get(), childPath, childRel, keepRel, depth + 1, error)) return false;
            subFd.reset();
            if (::unlinkat(dirFd, rawName.c_str(), AT_REMOVEDIR) == 0)
                removed = true;
            else if (errno != ENOTEMPTY && errno != EEXIST && errno != ENOENT)
                return failUiConfig(error, std::format("Cannot remove stale snapshot directory {}.", nativeName(childPath)));
        } else if (S_ISREG(st.st_mode)) {
            if (keepRel.contains(childRel)) continue;
            if (::unlinkat(dirFd, rawName.c_str(), 0) == 0)
                removed = true;
            else if (errno != ENOENT)
                return failUiConfig(error, std::format("Cannot remove stale snapshot file {}.", nativeName(childPath)));
        } else {
            return failUiConfig(error, std::format("Refusing non-regular file at {} during cleanup.", nativeName(childPath)));
        }
    }
    if (removed && ::fsync(dirFd) != 0)
        return failUiConfig(error, std::format("Cannot sync snapshot directory {}.", nativeName(dirPath)));
    return true;
}

bool precheckTargetFilePath(const fs::path &baseDir, const std::vector<std::string> &subdirs,
                            const std::string &leafName, std::string *error)
{
    fs::path cursor = baseDir;
    struct stat st {};
    if (::lstat(cursor.c_str(), &st) != 0) {
        if (errno == ENOENT) return true;
        return failUiConfig(error, std::format("Cannot inspect target directory {}.", nativeName(cursor)));
    }
    if (S_ISLNK(st.st_mode))
        return failUiConfig(error, std::format("Refusing symbolic link at {}.", nativeName(cursor)));
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
        return failUiConfig(error, std::format("Target path {} must be a directory owned by you.", nativeName(cursor)));

    for (const auto &sub : subdirs) {
        cursor /= sub;
        if (::lstat(cursor.c_str(), &st) != 0) {
            if (errno == ENOENT) return true;
            return failUiConfig(error, std::format("Cannot inspect target directory {}.", nativeName(cursor)));
        }
        if (S_ISLNK(st.st_mode))
            return failUiConfig(error, std::format("Refusing symbolic link at {}.", nativeName(cursor)));
        if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
            return failUiConfig(error, std::format("Target path {} must be a directory owned by you.", nativeName(cursor)));
    }

    cursor /= leafName;
    if (::lstat(cursor.c_str(), &st) != 0) {
        if (errno == ENOENT) return true;
        return failUiConfig(error, std::format("Cannot inspect target file {}.", nativeName(cursor)));
    }
    if (S_ISLNK(st.st_mode))
        return failUiConfig(error, std::format("Refusing symbolic link at {}.", nativeName(cursor)));
    if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || st.st_nlink != 1)
        return failUiConfig(error, std::format("Refusing unsafe destination file at {}.", nativeName(cursor)));
    return true;
}

bool ensureTargetDirChain(const fs::path &dir, ScopedFd &outFd, std::string *error)
{
    outFd.reset();
    if (!dir.is_absolute())
        return failUiConfig(error, "Target directory path must be absolute.");

    ScopedFd cur(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!cur) return failUiConfig(error, "Cannot open root directory.");

    fs::path walked("/");
    for (const auto &part : dir.relative_path()) {
        const std::string comp = part.string();
        if (comp.empty() || comp == ".") continue;
        if (comp == "..")
            return failUiConfig(error, "Target directory path contains unsafe traversal components.");
        walked /= part;

        ScopedFd next(::openat(cur.get(), comp.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!next) {
            if (errno == ENOENT) {
                if (::mkdirat(cur.get(), comp.c_str(), 0700U) != 0 && errno != EEXIST)
                    return failUiConfig(error, std::format("Cannot create target directory {}.", nativeName(walked)));
                next.reset(::openat(cur.get(), comp.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                if (!next)
                    return failUiConfig(error, std::format("Cannot open target directory {}.", nativeName(walked)));
            } else if (errno == ELOOP || errno == ENOTDIR) {
                struct stat st {};
                if (::fstatat(cur.get(), comp.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
                    return failUiConfig(error, std::format("Refusing symbolic link at {}.", nativeName(walked)));
                return failUiConfig(error, std::format("Expected a directory at {}.", nativeName(walked)));
            } else {
                return failUiConfig(error, std::format("Cannot access target directory {}.", nativeName(walked)));
            }
        }
        cur = std::move(next);
    }

    ScopedFd rdFd(::openat(cur.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!rdFd)
        return failUiConfig(error, std::format("Cannot open target directory {}.", nativeName(dir)));
    struct stat st {};
    if (::fstat(rdFd.get(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
        return failUiConfig(error, std::format("Target directory {} must be a directory owned by you.", nativeName(dir)));
    outFd = std::move(rdFd);
    return true;
}

}

struct RecoveryFolder::SleepMonitor {
    sd_bus *bus = nullptr;
    sd_bus_slot *slot = nullptr;
    muzaiten::core::SdBusLoopDriver driver;

    ~SleepMonitor() { stop(); }

    void stop()
    {
        driver.detach();
        slot = sd_bus_slot_unref(slot);
        if (bus) {
            bus = sd_bus_flush_close_unref(bus);
        }
    }

    static int onPrepareForSleep(sd_bus_message *m, void *userdata, sd_bus_error *)
    {
        int sleeping = 0;
        if (sd_bus_message_read(m, "b", &sleeping) < 0) {
            return 0;
        }
        auto *folder = static_cast<RecoveryFolder *>(userdata);
        folder->prepareForSleep(sleeping != 0);
        return 0;
    }
};

RecoveryFolder::RecoveryFolder(DomainCoordinator &owner, AppPaths::Profile profile)
    : m_owner(owner), m_profile(std::move(profile)),
      m_choiceFile(nativeName(fs::path(m_profile.state) / ("recovery-" + owner.identity()->installation + ".json"))),
      m_live(owner.currentCut()),
      m_loop(&muzaiten::native::EventLoop::requireCurrent()),
      m_timer(*m_loop)
{
    m_clock.start();
    m_timer.setSingleShot(true);
    m_timer.onTimeout([this] { start(); });
    {
        auto monitor = std::make_unique<SleepMonitor>();
        if (sd_bus_open_system(&monitor->bus) >= 0 && monitor->bus) {
            const int matched = sd_bus_match_signal_async(
                monitor->bus, &monitor->slot,
                "org.freedesktop.login1",
                "/org/freedesktop/login1",
                "org.freedesktop.login1.Manager",
                "PrepareForSleep",
                &SleepMonitor::onPrepareForSleep,
                nullptr,
                this);
            if (matched >= 0 && monitor->driver.attach(*m_loop, monitor->bus)) {
                m_sleepMonitor = std::move(monitor);
                m_sleepMonitor->driver.process();
            }
        }
    }
    try {
        if (StorePaths::privateFile(StorePaths::absolute(m_choiceFile))) {
            const auto content = muzaiten::native::readFile(fs::path(m_choiceFile), choiceBytes);
            if (!content)
                throw StorePaths::Refusal(m_choiceFile, "Cannot read the saved recovery choice.");
            m_choice = nj::parseJsonObject(std::string(reinterpret_cast<const char *>(content->data()),
                static_cast<std::ptrdiff_t>(content->size()))).value_or(Json::object());
            const std::string decision = nj::getString(m_choice, "decision");
            if (decision != "declined"
                && (decision != "enabled" || pathOf(m_choice).empty()))
                throw StorePaths::Refusal(m_choiceFile, "The saved recovery choice is invalid.");
            if (decision == "enabled"
                && nj::getString(m_choice, "stateDirectory") != nativeName(StorePaths::resolvedPath(m_profile.state)))
                m_choice = Json::object();
            m_lastPoint = nj::getObjectOrEmpty(m_choice, "last");
        }
    } catch (const StorePaths::Refusal &failure) {
        m_choice = Json{{"decision", "invalid"}};
        m_error = failure.what();
    }
    watchDestination();
    if (!pathOf(m_choice).empty()) {
        m_owner.observeDurableFrontiers(m_alive.token(), [this](const Cut &cut) { observe(cut); });
        // Defer the initial launch check so startup UI and store initialization
        // do not immediately compete with a background checkpoint rollover.
        const auto now = m_clock.elapsedMs();
        m_firstDirty = now;
        m_latestDirty = now;
        restoreFailures(startupDelayMs);
        schedule();
    }
}

RecoveryFolder::~RecoveryFolder() { stop(); }

Json RecoveryFolder::status() const
{
    Json out{
        {"available", true},
        {"newer", m_live && !meetsCut(m_lastPoint, *m_live)},
        {"folder", pathOf(m_choice)},
        {"busy", m_job.has_value()},
        {"current", current()},
        {"unavailable", m_unavailable},
        {"cancelled", m_cancelled},
        {"error", m_error},
        {"failures", m_consecutiveFailures},
        {"last", m_lastPoint},
        {"exporting", m_exporting},
        {"exportMessage", m_exportMessage},
    };
    if (const Json *dec = nj::findField(m_choice, "decision")) {
        out["decision"] = *dec;
    }
    return out;
}

bool RecoveryFolder::save(const Json &choice)
{
    try {
        (void)StorePaths::privateFile(StorePaths::absolute(m_choiceFile));
    } catch (const StorePaths::Refusal &) {
        return false;
    }
    auto bytes = muzaiten::native::dumpJsonSafe(choice);
    if (bytes.size() > choiceBytes) {
        // Without the list the next start reads the files of the last copy again.
        auto small = choice;
        small.erase("files");
        bytes = muzaiten::native::dumpJsonSafe(small);
        if (bytes.size() > choiceBytes) return false;
    }
    return muzaiten::native::atomicWriteFile(
        fs::path(m_choiceFile),
        bytes,
        0600).has_value();
}

fs::path RecoveryFolder::archiveAt(const fs::path &directory)
{
    std::error_code error;
    if (directory.filename() == kArchiveName || fs::exists(fs::symlink_status(directory / kMarkerName, error)))
        return directory;
    return directory / kArchiveName;
}

std::string RecoveryFolder::choose(const std::string &directory)
{
    if (m_stopped || m_job) return "Wait for the current recovery operation to finish.";
    if (directory.empty()) return "Choose an existing directory for Muzaiten Recovery.";
    std::error_code error;
    const auto location = fs::canonical(StorePaths::absolute(directory), error);
    if (error || !fs::is_directory(location, error))
        return std::format("Cannot open {} as a directory. Reconnect its volume or choose another existing directory.", directory);
    try {
        const auto folder = archiveAt(location);
        if (nativeName(folder) == pathOf(m_choice)) {
            if (const auto selected = destination()) {
                // The same archive goes on, with what is known about its last copy.
                retry();
                return {};
            } else if (folder == location) {
                // Another directory lies where the archive was. Its path alone does not choose it.
                destinationChanged();
                return selected.error().detail + " To use the directory that is there now, enter the directory around it.";
            }
        }
        if (!outsideAppStorage(folder, m_profile))
            return "Choose a location outside application data, cache, state and configuration.";
        if (::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST)
            return std::format("Cannot create the recovery directory at {}. Check permissions and free space or choose another location.", nativeName(folder));
        (void)directoryIdentity(folder, true);
        const auto identity = folderMarker(folder, true);
        const Json choice{
            {"decision", "enabled"},
            {"folder", nativeName(folder)},
            {"identity", identity},
            {"stateDirectory", nativeName(StorePaths::resolvedPath(m_profile.state))},
        };
        if (!save(choice)) return "Cannot save the recovery directory choice.";
        m_choice = choice;
        m_fileVersions.clear();
        m_owner.observeDurableFrontiers(m_alive.token(), [this](const Cut &cut) { observe(cut); });
        m_live = m_owner.currentCut();
        m_lastPoint = Json::object();
        m_verified.reset();
        m_error.clear();
        m_cancelled = m_unavailable = false;
        resetFailureBackoff();
        watchDestination();
        markDirty(true);
        changed();
        return {};
    } catch (const StorePaths::Refusal &failure) {
        return failure.what();
    }
}

std::string RecoveryFolder::decline()
{
    if (m_stopped || m_job) return "Wait for the current recovery operation to finish.";
    const Json choice{{"decision", "declined"}};
    if (!save(choice)) return "Cannot save the recovery directory choice.";
    m_choice = choice;
    m_fileVersions.clear();
    m_owner.observeDurableFrontiers({}, {});
    m_lastPoint = Json::object();
    m_verified.reset();
    m_firstDirty.reset();
    m_error.clear();
    m_cancelled = m_unavailable = false;
    resetFailureBackoff();
    m_timer.stop();
    watchDestination();
    changed();
    return {};
}

void RecoveryFolder::ensureInotify()
{
    if (m_inotifyFd >= 0) return;
    m_inotifyFd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (m_inotifyFd < 0) return;
    if (m_loop != nullptr && m_loop->addFd(m_inotifyFd, EPOLLIN, [this, alive = m_alive.token()](uint32_t) {
            if (alive) handleInotifyReadable();
        })) {
        m_inotifyWatched = true;
    }
}

void RecoveryFolder::closeInotify()
{
    if (m_inotifyWatched && m_loop != nullptr && m_inotifyFd >= 0) {
        m_loop->removeFd(m_inotifyFd);
    }
    m_inotifyWatched = false;
    if (m_inotifyFd >= 0) {
        ::close(m_inotifyFd);
        m_inotifyFd = -1;
    }
    m_watchedFiles.clear();
    m_watchedDirs.clear();
}

void RecoveryFolder::setMountWatchEnabled(bool enabled)
{
    if (m_mounts < 0 || m_loop == nullptr) return;
    if (enabled && !m_mountWatched) {
        if (m_loop->addFd(m_mounts, EPOLLPRI | EPOLLERR, [this, alive = m_alive.token()](uint32_t) {
                if (!alive || m_mounts < 0) return;
                drainMountTable(m_mounts);
                destinationChanged();
            })) {
            m_mountWatched = true;
        }
    } else if (!enabled && m_mountWatched) {
        m_loop->removeFd(m_mounts);
        m_mountWatched = false;
    }
}

void RecoveryFolder::handleInotifyReadable()
{
    if (m_inotifyFd < 0) return;
    bool triggered = false;
    alignas(struct inotify_event) char buffer[4096];
    for (;;) {
        const ssize_t n = ::read(m_inotifyFd, buffer, sizeof(buffer));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            break;
        }
        std::size_t offset = 0;
        while (offset + sizeof(struct inotify_event) <= static_cast<std::size_t>(n)) {
            struct inotify_event ev{};
            std::memcpy(&ev, buffer + offset, sizeof(ev));
            if (ev.mask & IN_IGNORED) {
                std::erase_if(m_watchedFiles, [&](const auto &item) { return item.second == ev.wd; });
                std::erase_if(m_watchedDirs, [&](const auto &item) { return item.second == ev.wd; });
            } else if (ev.mask != 0) {
                triggered = true;
            }
            offset += sizeof(struct inotify_event) + ev.len;
        }
    }
    if (triggered) destinationChanged();
}

void RecoveryFolder::watchDestination()
{
    constexpr uint32_t kFileMask = IN_MODIFY | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF | IN_CLOSE_WRITE;
    constexpr uint32_t kDirMask = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;

    std::set<std::string> wantedFiles;
    for (const auto &[file, version] : m_fileVersions)
        if (version) wantedFiles.insert(file.string());

    const auto path = pathOf(m_choice);
    std::set<std::string> wantedDirs;
    if (path.empty()) {
        setMountWatchEnabled(false);
    } else {
        if (m_mounts < 0) {
            m_mounts = ::open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
            if (m_mounts >= 0) {
                drainMountTable(m_mounts);
            }
        }
        setMountWatchEnabled(true);
        auto directory = parentDirPath(path);
        while (!pathIsDir(directory) && directory != "/")
            directory = parentDirPath(directory);
        wantedDirs.insert(directory);
        if (pathIsDir(path)) wantedDirs.insert(path);
        if (!m_fileVersions.empty()) {
            const auto lineage = nativeName(m_fileVersions.begin()->first.parent_path());
            if (pathIsDir(lineage)) wantedDirs.insert(lineage);
        }
    }

    if (wantedFiles.empty() && wantedDirs.empty()) {
        closeInotify();
        return;
    }
    ensureInotify();
    if (m_inotifyFd < 0) return;

    const auto syncMap = [this](std::map<std::string, int> &watched, const std::set<std::string> &wanted, uint32_t mask) {
        for (auto it = watched.begin(); it != watched.end();) {
            if (!wanted.contains(it->first)) {
                (void)::inotify_rm_watch(m_inotifyFd, it->second);
                it = watched.erase(it);
            } else {
                ++it;
            }
        }
        for (const auto &entry : wanted) {
            if (!watched.contains(entry)) {
                const int wd = ::inotify_add_watch(m_inotifyFd, entry.c_str(), mask);
                if (wd >= 0) watched.emplace(entry, wd);
            }
        }
    };
    syncMap(m_watchedFiles, wantedFiles, kFileMask);
    syncMap(m_watchedDirs, wantedDirs, kDirMask);
}

CoreResult<CheckpointDirectoryIdentity> RecoveryFolder::destination() const
{
    const auto folder = StorePaths::absolute(pathOf(m_choice));
    try {
        const auto identity = directoryIdentity(folder, true);
        if (!outsideAppStorage(folder, m_profile))
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath,
                "The recovery directory overlaps application storage. Choose another location."});
        if (folderMarker(folder, false) == nj::getString(m_choice, "identity")) return identity;
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath,
            "The selected recovery directory was replaced. Reconnect its volume or choose another location."});
    } catch (const StorePaths::Refusal &failure) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, failure.what()});
    }
}

bool RecoveryFolder::refreshFileVersions()
{
    bool anyChanged = false;
    for (auto &[file, version] : m_fileVersions) {
        const auto observed = scanPathWitness(file.native());
        if (observed != version) {
            version = observed;
            anyChanged = true;
        }
    }
    return anyChanged;
}

void RecoveryFolder::destinationChanged(bool recheck)
{
    if (m_stopped || pathOf(m_choice).empty()) return;
    m_recheckAt.reset();
    const auto selected = destination();
    if (selected) {
        const bool changedFiles = refreshFileVersions();
        // A rename can retire a file watch after the directory event has
        // already reported its replacement.
        watchDestination();
        if (!changedFiles && !m_unavailable) return;
        m_unavailable = false;
        if (recheck && !changedFiles) {
            // Only the folder did not answer. The timetable of the copies stays.
            m_error = m_consecutiveFailures > 0 ? failureText() : std::string();
            markDirty();
            changed();
            return;
        }
        m_verified.reset();
        m_readFilesAgain = true;
        m_error.clear();
        resetFailureBackoff();
        markDirty(true);
        changed();
    } else {
        const auto error = selected.error().detail;
        const bool changedStatus = !m_unavailable || m_error != error;
        m_unavailable = true;
        m_error = error;
        watchDestination();
        if (m_job && !m_exporting) m_job->cancel();
        if (changedStatus) changed();
        schedule();
    }
}

void RecoveryFolder::prepareForSleep(bool sleeping)
{
    if (sleeping || m_stopped || pathOf(m_choice).empty()) return;
    destinationChanged();
    if (m_unavailable || current() || m_cancelled) return;
    // The clock of the timer can stand still during the sleep.
    if (m_consecutiveFailures > 0) restoreFailures(0);
    markDirty(m_consecutiveFailures == 0);
}

bool RecoveryFolder::current() const
{
    return !m_unavailable && m_verified && m_live && sameCut(*m_verified, *m_live);
}

void RecoveryFolder::observe(const Cut &cut)
{
    const auto wasCurrent = current();
    const auto hadNewer = m_live && !meetsCut(m_lastPoint, *m_live);
    m_live = cut;
    if (pathOf(m_choice).empty() || m_stopped) return;
    if (!current()) markDirty();
    if (wasCurrent != current() || hadNewer != !meetsCut(m_lastPoint, cut)) changed();
}

void RecoveryFolder::resetFailureBackoff()
{
    m_consecutiveFailures = 0;
    m_retryAfter = 0;
}

std::optional<CheckpointKnown> RecoveryFolder::knownPoint() const
{
    const auto source = nj::getObjectOrEmpty(m_choice, "source");
    CheckpointKnown known{{nj::getString(source, "point"), nj::getString(source, "core"), nj::getString(source, "history")}, {}};
    if (known.source.point.empty()) return {};
    const auto age = wallMs() - nj::getInt64(m_choice, "verified", 0);
    if (m_readFilesAgain || age < 0 || age > savedPointMs) return known;
    for (const auto &[path, text] : nj::getObjectOrEmpty(m_choice, "files").items()) {
        const auto version = witnessFrom(nj::getStringOr(text));
        if (!version) {
            known.files.clear();
            break;
        }
        known.files.emplace(path, *version);
    }
    return known;
}

void RecoveryFolder::restoreFailures(std::int64_t minimumWaitMs)
{
    m_retryAfter = m_clock.elapsedMs() + minimumWaitMs;
    const auto failures = nj::getObjectOrEmpty(m_choice, "failures");
    // Another version can be able to copy what this one could not.
    if (!failures.empty() && nj::getString(failures, "version") != muzaiten::buildVersion) {
        m_consecutiveFailures = 0;
        return;
    }
    m_consecutiveFailures = static_cast<int>(std::clamp<std::int64_t>(nj::getInt64(failures, "count", 0), 0, 1000000));
    if (m_consecutiveFailures > 0) m_error = failureText();
    // No wait is longer than the step that was planned. A clock that was set
    // back gets a new end for the wait, once, so that further starts do not
    // begin it again.
    const auto planned = std::clamp<std::int64_t>(nj::getInt64(m_choice, "wait", 0), 0, dayMs);
    auto wait = std::max<std::int64_t>(0, nj::getInt64(m_choice, "nextCopy", 0) - wallMs());
    if (wait > planned) {
        wait = planned;
        m_choice["nextCopy"] = wallMs() + wait;
        (void)save(m_choice);
    }
    m_retryAfter = m_clock.elapsedMs() + std::max(wait, minimumWaitMs);
}

std::string RecoveryFolder::failureText() const
{
    const auto failures = nj::getObjectOrEmpty(m_choice, "failures");
    auto text = nj::getString(failures, "reason");
    if (const auto since = dayText(nj::getInt64(failures, "since", 0)); m_consecutiveFailures == 1)
        text += std::format(" 1 attempt has failed, on {}.", since);
    else
        text += std::format(" {} attempts have failed since {}.", m_consecutiveFailures, since);
    std::int64_t completed = 0;
    const auto last = nj::getString(m_lastPoint, "completed");
    (void)std::from_chars(last.data(), last.data() + last.size(), completed);
    return text + (completed > 0 ? std::format(" The last good copy is from {}.", dayText(completed))
                                 : std::string(" No copy has been finished yet."));
}

void RecoveryFolder::recordFailure(const CoreError &error, bool temporary)
{
    const auto now = wallMs();
    auto failures = nj::getObjectOrEmpty(m_choice, "failures");
    if (m_consecutiveFailures == 0) failures = Json::object();
    ++m_consecutiveFailures;
    const auto step = std::min(static_cast<std::size_t>(m_consecutiveFailures) - 1 + (temporary ? 0 : lastingFailureStep),
        backoffMs.size() - 1);
    m_retryAfter = m_clock.elapsedMs() + backoffMs[step];
    if (!failures.contains("since")) failures["since"] = now;
    failures["count"] = m_consecutiveFailures;
    failures["version"] = std::string(muzaiten::buildVersion);
    failures["reason"] = plainReason(error.code, error.detail);
    failures["lasting"] = !temporary;
    m_choice["failures"] = std::move(failures);
    m_choice["nextCopy"] = now + backoffMs[step];
    m_choice["wait"] = backoffMs[step];
    // A full disk can refuse this file too. The attempts of this run still get rarer.
    (void)save(m_choice);
    m_error = failureText();
    muzaiten::native::logWarnf("RecoveryFolder: copy failed (attempt %d): %s", m_consecutiveFailures, error.detail.c_str());
}

std::string RecoveryFolder::pendingWarning() const
{
    const auto failures = nj::getObjectOrEmpty(m_choice, "failures");
    if (m_consecutiveFailures == 0 || (!nj::getBool(failures, "lasting") && m_consecutiveFailures < recurringFailures))
        return {};
    // A clock that was set back must not silence the warning.
    const auto since = wallMs() - nj::getInt64(failures, "told", 0);
    if (since >= 0 && since < warningIntervalMs) return {};
    return "The automatic copy of your library failed. " + failureText() + " See Settings > Recovery & checkpoints...";
}

void RecoveryFolder::warningGiven()
{
    auto failures = nj::getObjectOrEmpty(m_choice, "failures");
    failures["told"] = wallMs();
    m_choice["failures"] = std::move(failures);
    (void)save(m_choice);
}

void RecoveryFolder::markDirty(bool immediate)
{
    const auto now = m_clock.elapsedMs();
    if (!m_firstDirty || immediate) m_firstDirty = now;
    m_latestDirty = now;
    if (immediate) {
        m_latestDirty -= quietMs;
        m_retryAfter = 0;
    }
    schedule();
}

void RecoveryFolder::schedule()
{
    if (m_stopped || m_job || m_bulkActive) return;
    if (m_unavailable) {
        // Changes of the library do not move the check.
        const auto now = m_clock.elapsedMs();
        if (!m_recheckAt) m_recheckAt = now + recheckDelayMs;
        m_timer.start(static_cast<int>(std::max<std::int64_t>(0, *m_recheckAt - now)));
        return;
    }
    if (!m_firstDirty) return;
    const auto deadline = std::max(m_retryAfter, std::min(m_latestDirty + quietMs, *m_firstDirty + maximumDelayMs));
    m_timer.start(static_cast<int>(std::max<std::int64_t>(0, deadline - m_clock.elapsedMs())));
}

void RecoveryFolder::start()
{
    if (m_stopped || m_job || m_bulkActive || pathOf(m_choice).empty()) return;
    if (m_unavailable) {
        destinationChanged(true);
        return;
    }
    if (!m_firstDirty) return;
    m_firstDirty.reset();
    if (current()) return;
    const auto selected = destination();
    if (!selected) {
        m_unavailable = true;
        m_error = selected.error().detail;
        changed();
        schedule();
        return;
    }
    m_cancelled = false;
    m_cancelRequested = false;
    m_error.clear();
    m_startedAt = m_clock.elapsedMs();
    const auto folder = StorePaths::absolute(pathOf(m_choice));
    auto sent = checkpoint(m_owner, m_alive.token(), folder, CheckpointMode::Rollover,
        [this](auto result) { finish(std::move(result)); }, {}, {}, *selected, knownPoint());
    if (sent) m_job = std::move(*sent);
    else {
        finish(std::unexpected(std::move(sent.error())));
        return;
    }
    changed();
}

void RecoveryFolder::finish(CoreResult<CheckpointOutcome> result)
{
    m_job.reset();
    if (m_stopped) return;
    bool modifiedAfterVerify = false;
    if (result) {
        m_fileVersions.clear();
        for (const auto &[file, version] : result->verifiedFiles) m_fileVersions.emplace(file, version);
        watchDestination();
        if (refreshFileVersions()) {
            modifiedAfterVerify = true;
            result = std::unexpected(CoreError{CoreErrorCode::RecoveryRequired, "Checkpoint files changed after verification"});
            m_verified.reset();
            watchDestination();
        }
    }
    if (result) {
        resetFailureBackoff();
        const auto now = m_clock.elapsedMs();
        const auto slow = std::max<std::int64_t>(0, now - m_startedAt - quickCopyMs);
        const auto pause = std::min(slow * pausePerCopyMs, maximumPauseMs);
        m_retryAfter = now + pause;
        m_choice.erase("failures");
        m_choice["nextCopy"] = wallMs() + pause;
        m_choice["wait"] = pause;
        if (result->filesRead || result->compared) m_choice["verified"] = wallMs();
        m_readFilesAgain = false;
        m_choice["source"] = Json{{"point", result->source.point}, {"core", result->source.coreStamp},
            {"history", result->source.historyStamp}};
        auto files = Json::object();
        for (const auto &[file, version] : m_fileVersions)
            if (version) files[file.string()] = witnessText(*version);
        m_choice["files"] = std::move(files);
        m_verified = result->manifest.cut;
        m_lastPoint = pointStatus(result->manifest);
        m_choice["last"] = m_lastPoint;
        if (!save(m_choice)) m_error = "The checkpoint was verified, but its status could not be saved.";
        std::string uiConfigError;
        if (!snapshotUiConfig(m_profile, pathOf(m_choice), &uiConfigError)) {
            muzaiten::native::logWarnf("RecoveryFolder: companion UI configuration snapshot skipped: %s",
                (uiConfigError).c_str());
        }
        if (current()) m_firstDirty.reset();
        else if (!m_firstDirty) markDirty();
    } else {
        const auto code = result.error().code;
        if (code == CoreErrorCode::RecoveryRequired) m_verified.reset();
        m_cancelled = code == CoreErrorCode::Cancelled && m_cancelRequested;
        if (m_cancelled) {
            m_firstDirty.reset();
        } else if (code == CoreErrorCode::Cancelled) {
            // The destination went away while the job ran. A destination that
            // is back has already asked for the next one.
        } else if (code == CoreErrorCode::Busy) {
            // Another reader or another writer of this folder is at work. The
            // attempt ended before it read the library.
            m_retryAfter = m_clock.elapsedMs() + retryDelayMs;
            if (!m_firstDirty) markDirty();
        } else if (!m_unavailable) {
            recordFailure(result.error(), modifiedAfterVerify || isTemporaryFailure(result.error()));
            if (!m_firstDirty) markDirty();
        }
    }
    changed();
    schedule();
}

void RecoveryFolder::retry()
{
    if (m_stopped || m_job || pathOf(m_choice).empty()) return;
    m_cancelled = false;
    resetFailureBackoff();
    m_verified.reset();
    m_readFilesAgain = true;
    destinationChanged();
    if (!m_unavailable) markDirty(true);
    changed();
}

void RecoveryFolder::searched(const std::string &folder, const Json &last, const CoreResult<CheckpointRecoveryScan> &found)
{
    if (m_stopped || folder != pathOf(m_choice)) return;
    if (!found) {
        // A limit or another writer says nothing about the copies.
        if (found.error().code != CoreErrorCode::UnsafePath && found.error().code != CoreErrorCode::Storage) return;
        destinationChanged(true);
    }
    // Without a claim there is nothing to end, and the next attempt has its time.
    if (m_unavailable || !m_verified || last != m_lastPoint) return;
    auto reason = found ? plainReason(CoreErrorCode::RecoveryRequired, {}) : found.error().detail;
    if (found) {
        const auto identity = m_owner.identity();
        const CheckpointLineage own{identity->installation, identity->coreOrigin, identity->historyOrigin};
        const auto copies = std::ranges::find(found->lineages, own, &CheckpointRecoveryLineage::lineage);
        if (copies != found->lineages.end() && copies->current == CheckpointRecoveryLineage::Current::Verified) {
            // Later copies can have joined the last point, but it has to be among them.
            if (std::ranges::any_of(copies->points.front().manifest.segments, [&](const auto &part) {
                    return part.generation == nj::getString(m_lastPoint, "generation")
                        && muzaiten::native::toHex(std::span<const std::uint8_t>(part.digest.data(), part.digest.size()))
                            == nj::getString(m_lastPoint, "sha256");
                }))
                return;
            reason = "The recovery folder no longer holds the last copy.";
        }
    }
    m_verified.reset();
    m_readFilesAgain = true;
    m_error = std::move(reason);
    markDirty(true);
    changed();
}

std::string RecoveryFolder::exportFile(const std::string &path)
{
    if (m_stopped || m_job) return "Wait for the current recovery operation to finish.";
    const auto file = StorePaths::absolute(path);
    try {
        const auto canonical = StorePaths::resolvedPath(path);
        if (!outsideAppStorage(canonical, m_profile))
            return "Choose an export location outside application data, cache, state and configuration.";
        const auto folder = pathOf(m_choice);
        if (!folder.empty() && StorePaths::within(canonical, StorePaths::absolute(folder)))
            return "Choose an export location outside the automatic recovery directory.";
    } catch (const StorePaths::Refusal &failure) {
        return failure.what();
    }
    auto sent = exportCheckpointFile(m_owner, m_alive.token(), file, [this](CoreResult<CheckpointFileExportOutcome> result) {
        m_job.reset();
        m_exporting = false;
        if (m_stopped) return;
        if (result) m_exportMessage = std::format("Verified recovery file saved at {}.", nativeName(result->file));
        else if (result.error().code == CoreErrorCode::Cancelled) m_exportMessage = "Export cancelled.";
        else m_exportMessage = result.error().detail;
        changed();
        schedule();
    });
    if (!sent) return sent.error().detail;
    m_timer.stop();
    m_job = std::move(*sent);
    m_exporting = true;
    m_exportMessage.clear();
    changed();
    return {};
}

void RecoveryFolder::cancel()
{
    if (!m_job) return;
    m_cancelRequested = true;
    m_job->cancel();
}

void RecoveryFolder::setBulkActivity(bool active)
{
    if (m_bulkActive == active) return;
    m_bulkActive = active;
    if (m_bulkActive) {
        m_timer.stop();
    } else {
        schedule();
    }
}

void RecoveryFolder::stop()
{
    if (m_stopped) return;
    m_stopped = true;
    m_alive.invalidate();
    m_timer.stop();
    cancel();
    closeInotify();
    setMountWatchEnabled(false);
    if (m_mounts >= 0) ::close(m_mounts);
    m_mounts = -1;
    m_sleepMonitor.reset();
}

bool RecoveryFolder::snapshotUiConfig(const AppPaths::Profile &sourceProfile, const std::string &recoveryFolder,
                                      std::string *error)
{
    if (error) error->clear();

    fs::path folder;
    if (!validateRecoveryRoot(recoveryFolder, /*writable=*/true, folder, error)) return false;

    fs::path configPath;
    bool configExists = false;
    if (!validateProfileCategoryDir(sourceProfile.config, "configuration", configPath, configExists, error))
        return false;

    fs::path statePath;
    bool stateExists = false;
    if (!validateProfileCategoryDir(sourceProfile.state, "state", statePath, stateExists, error))
        return false;

    if (StorePaths::within(folder, configPath) || StorePaths::within(configPath, folder)
        || StorePaths::within(folder, statePath) || StorePaths::within(statePath, folder)) {
        return failUiConfig(error, "The recovery directory overlaps the source profile directories.");
    }

    std::vector<UiConfigEntry> entries;
    if (configExists) {
        const ScopedFd configFd(::open(configPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!configFd)
            return failUiConfig(error, std::format("Cannot open configuration directory {}.", nativeName(configPath)));
        struct stat configStat {};
        if (::fstat(configFd.get(), &configStat) != 0 || !S_ISDIR(configStat.st_mode)
            || configStat.st_uid != ::geteuid())
            return failUiConfig(error, std::format("Configuration directory {} must be owned by you.", nativeName(configPath)));

        std::string confBytes;
        const auto confPresence = readRegularFileAt(configFd.get(), "muzaiten.conf",
            nativeName(configPath / "muzaiten.conf"), kMaxUiConfigFileBytes, false, confBytes, error);
        if (confPresence == ReadPresence::Failed) return false;
        if (confPresence == ReadPresence::Present) {
            const std::string digest = sha256Hex(confBytes);
            entries.push_back({"config/muzaiten.conf", std::move(confBytes), digest});
        }

        if (!collectFilteredDir(configFd.get(), "layouts", configPath, "config/layouts", true, entries, error))
            return false;
        if (!collectFilteredDir(configFd.get(), "skins", configPath, "config/skins", false, entries, error))
            return false;
    }

    if (stateExists) {
        const ScopedFd stateFd(::open(statePath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!stateFd)
            return failUiConfig(error, std::format("Cannot open state directory {}.", nativeName(statePath)));
        struct stat stateStat {};
        if (::fstat(stateFd.get(), &stateStat) != 0 || !S_ISDIR(stateStat.st_mode)
            || stateStat.st_uid != ::geteuid())
            return failUiConfig(error, std::format("State directory {} must be owned by you.", nativeName(statePath)));

        ScopedFd umberFd;
        const auto umberPresence = openSubdirNoFollow(stateFd.get(), "umber", nativeName(statePath / "umber"),
                                                      false, umberFd, error);
        if (umberPresence == DirOpenPresence::Failed) return false;
        if (umberPresence == DirOpenPresence::Present) {
            std::string stateBytes;
            const auto wsPresence = readRegularFileAt(umberFd.get(), "workspace.state",
                nativeName(statePath / "umber" / "workspace.state"), kMaxUiConfigFileBytes, false, stateBytes, error);
            if (wsPresence == ReadPresence::Failed) return false;
            if (wsPresence == ReadPresence::Present) {
                if (entries.size() >= kMaxUiConfigFiles)
                    return failUiConfig(error, std::format("UI configuration snapshot exceeds the limit of {} files.", static_cast<unsigned long long>(kMaxUiConfigFiles)));
                const std::string digest = sha256Hex(stateBytes);
                entries.push_back({"state/umber/workspace.state", std::move(stateBytes), digest});
            }
        }
    }

    std::ranges::sort(entries, [](const UiConfigEntry &a, const UiConfigEntry &b) {
        return a.rel < b.rel;
    });

    Json filesArray = Json::array();
    for (const auto &entry : entries) {
        filesArray.push_back(Json{
            {"rel", entry.rel},
            {"size", static_cast<int64_t>(entry.bytes.size())},
            {"sha256", entry.sha256},
        });
    }
    const Json manifest{
        {"schema", std::string(kUiConfigSchema)},
        {"files", std::move(filesArray)},
    };
    const std::string manifestBytes = nj::dumpJson(manifest, 4);

    const ScopedFd folderFd(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!folderFd)
        return failUiConfig(error, std::format("Cannot open recovery directory {}.", nativeName(folder)));
    struct stat folderStat {};
    if (::fstat(folderFd.get(), &folderStat) != 0 || !S_ISDIR(folderStat.st_mode)
        || folderStat.st_uid != ::geteuid() || (folderStat.st_mode & 077U) != 0U)
        return failUiConfig(error, std::format("Recovery directory {} must have private 0700 permissions.", nativeName(folder)));

    const fs::path uiConfigPath = folder / kUiConfigDirName;
    ScopedFd uiConfigFd;
    if (!ensureSubdirNoFollow(folderFd.get(), kUiConfigDirName, nativeName(uiConfigPath), true, uiConfigFd, error))
        return false;
    if (!rejectUnsafeUiConfigTree(uiConfigFd.get(), uiConfigPath, 0, true, error)) return false;

    std::set<std::string> keepRel{std::string(kUiConfigManifestName)};
    for (const auto &entry : entries) {
        const RelParts parts = splitValidatedRel(entry.rel);
        ScopedFd stepFd;
        int parentFd = uiConfigFd.get();
        fs::path currentPath = uiConfigPath;
        for (const auto &sub : parts.subdirs) {
            currentPath /= sub;
            ScopedFd nextFd;
            if (!ensureSubdirNoFollow(parentFd, sub.c_str(), nativeName(currentPath), true, nextFd, error))
                return false;
            stepFd = std::move(nextFd);
            parentFd = stepFd.get();
        }
        const fs::path destPath = currentPath / parts.leafName;
        if (!updatePrivateFile(parentFd, parts.leafName.c_str(), destPath, entry.bytes, error))
            return false;
        keepRel.insert(entry.rel);
    }

    const fs::path manifestPath = uiConfigPath / kUiConfigManifestName;
    if (!updatePrivateFile(uiConfigFd.get(), kUiConfigManifestName, manifestPath, manifestBytes, error))
        return false;

    return pruneStaleUiConfig(uiConfigFd.get(), uiConfigPath, {}, keepRel, 0, error);
}

bool RecoveryFolder::restoreUiConfigSnapshot(const std::string &recoveryFolder, const AppPaths::Profile &targetProfile,
                                             std::string *error)
{
    if (error) error->clear();

    fs::path folder;
    if (!validateRecoveryRoot(recoveryFolder, /*writable=*/false, folder, error)) return false;

    fs::path targetConfig;
    bool targetConfigExists = false;
    if (!validateProfileCategoryDir(targetProfile.config, "target configuration", targetConfig, targetConfigExists,
                                    error))
        return false;

    fs::path targetState;
    bool targetStateExists = false;
    if (!validateProfileCategoryDir(targetProfile.state, "target state", targetState, targetStateExists, error))
        return false;
    (void)(targetConfigExists);
    (void)(targetStateExists);

    if (StorePaths::within(folder, targetConfig) || StorePaths::within(targetConfig, folder)
        || StorePaths::within(folder, targetState) || StorePaths::within(targetState, folder)) {
        return failUiConfig(error, "The recovery directory overlaps the target profile directories.");
    }

    const ScopedFd folderFd(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!folderFd)
        return failUiConfig(error, std::format("Cannot open recovery directory {}.", nativeName(folder)));
    struct stat folderStat {};
    if (::fstat(folderFd.get(), &folderStat) != 0 || !S_ISDIR(folderStat.st_mode)
        || folderStat.st_uid != ::geteuid() || (folderStat.st_mode & 077U) != 0U)
        return failUiConfig(error, std::format("Recovery directory {} must have private 0700 permissions.", nativeName(folder)));

    const fs::path uiConfigPath = folder / kUiConfigDirName;
    ScopedFd uiConfigFd;
    const auto uiDirPresence = openSubdirNoFollow(folderFd.get(), kUiConfigDirName, nativeName(uiConfigPath),
                                                  true, uiConfigFd, error);
    if (uiDirPresence == DirOpenPresence::Missing)
        return failUiConfig(error, std::format("UI configuration snapshot directory is missing at {}.", nativeName(uiConfigPath)));
    if (uiDirPresence != DirOpenPresence::Present) return false;
    if (!rejectUnsafeUiConfigTree(uiConfigFd.get(), uiConfigPath, 0, false, error)) return false;

    const fs::path manifestPath = uiConfigPath / kUiConfigManifestName;
    std::string manifestBytes;
    const auto manifestPresence = readRegularFileAt(uiConfigFd.get(), kUiConfigManifestName, nativeName(manifestPath),
                                                    kMaxUiConfigManifestBytes, true, manifestBytes, error);
    if (manifestPresence == ReadPresence::Missing)
        return failUiConfig(error, std::format("UI configuration snapshot manifest is missing at {}.", nativeName(manifestPath)));
    if (manifestPresence != ReadPresence::Present) return false;

    const auto parsedManifest = nj::parseJsonObject(manifestBytes);
    if (!parsedManifest)
        return failUiConfig(error, "UI configuration snapshot manifest is not valid JSON.");
    const Json &manifest = *parsedManifest;
    if (nj::getString(manifest, "schema") != kUiConfigSchema)
        return failUiConfig(error, "Unsupported UI configuration snapshot manifest schema.");
    const Json *filesField = nj::findField(manifest, "files");
    if (!filesField || !filesField->is_array())
        return failUiConfig(error, "UI configuration snapshot manifest is missing its files list.");
    const Json &filesArray = *filesField;
    if (filesArray.size() > kMaxUiConfigFiles)
        return failUiConfig(error, std::format("UI configuration snapshot manifest exceeds the limit of {} files.", static_cast<unsigned long long>(kMaxUiConfigFiles)));

    struct VerifiedRestoreItem {
        fs::path targetBase;
        std::vector<std::string> targetSubdirs;
        std::string leafName;
        std::string bytes;
    };
    std::vector<VerifiedRestoreItem> verified;
    verified.reserve(filesArray.size());
    std::set<std::string> seenRel;

    for (const auto &item : filesArray) {
        if (!item.is_object())
            return failUiConfig(error, "Invalid entry in UI configuration snapshot manifest.");
        const Json *relValue = nj::findField(item, "rel");
        const Json *sizeValue = nj::findField(item, "size");
        const Json *shaValue = nj::findField(item, "sha256");
        if (!relValue || !relValue->is_string() || !sizeValue || !sizeValue->is_number() || !shaValue || !shaValue->is_string())
            return failUiConfig(error, "Malformed entry in UI configuration snapshot manifest.");

        const std::string rel = nj::getStringOr(*relValue);
        if (!isAllowedUiConfigRelPath(rel))
            return failUiConfig(error, std::format("Refusing disallowed path {} in UI configuration snapshot manifest.", rel));
        if (!seenRel.insert(rel).second)
            return failUiConfig(error, std::format("Duplicate entry {} in UI configuration snapshot manifest.", rel));

        const std::int64_t declaredSize = nj::getInt64Or(*sizeValue, -1);
        if (declaredSize < 0 || declaredSize > kMaxUiConfigFileBytes
            || (sizeValue->is_number_float() && static_cast<double>(declaredSize) != sizeValue->get<double>()))
            return failUiConfig(error, std::format("Invalid file size for {} in UI configuration snapshot manifest.", rel));

        const std::string expectedSha = nj::getStringOr(*shaValue);
        if (!isValidSha256Hex(expectedSha))
            return failUiConfig(error, std::format("Invalid SHA-256 digest for {} in UI configuration snapshot manifest.", rel));

        const RelParts parts = splitValidatedRel(rel);
        ScopedFd stepFd;
        int parentFd = uiConfigFd.get();
        fs::path currentPath = uiConfigPath;
        for (const auto &sub : parts.subdirs) {
            currentPath /= sub;
            ScopedFd nextFd;
            const auto opened = openSubdirNoFollow(parentFd, sub.c_str(), nativeName(currentPath), true, nextFd, error);
            if (opened == DirOpenPresence::Missing)
                return failUiConfig(error, std::format("UI configuration snapshot entry is missing at {}.", nativeName(currentPath)));
            if (opened != DirOpenPresence::Present) return false;
            stepFd = std::move(nextFd);
            parentFd = stepFd.get();
        }
        const fs::path filePath = currentPath / parts.leafName;
        std::string bytes;
        const auto readState = readRegularFileAt(parentFd, parts.leafName.c_str(), nativeName(filePath),
                                                 kMaxUiConfigFileBytes, true, bytes, error);
        if (readState == ReadPresence::Missing)
            return failUiConfig(error, std::format("UI configuration snapshot file is missing at {}.", nativeName(filePath)));
        if (readState != ReadPresence::Present) return false;
        if (static_cast<std::int64_t>(bytes.size()) != declaredSize)
            return failUiConfig(error, std::format("UI configuration snapshot size mismatch for {}.", rel));
        if (sha256Hex(bytes) != expectedSha)
            return failUiConfig(error, std::format("UI configuration snapshot checksum mismatch for {}.", rel));

        const fs::path targetBase = parts.subdirs.front() == "config" ? targetConfig : targetState;
        std::vector<std::string> targetSubdirs(parts.subdirs.begin() + 1, parts.subdirs.end());
        verified.push_back({targetBase, std::move(targetSubdirs), parts.leafName, std::move(bytes)});
    }

    // Validate every destination path before publishing any file so a refusal on
    // a later entry cannot leave partial writes behind.
    for (const auto &item : verified) {
        if (!precheckTargetFilePath(item.targetBase, item.targetSubdirs, item.leafName, error))
            return false;
    }

    for (const auto &item : verified) {
        ScopedFd baseFd;
        if (!ensureTargetDirChain(item.targetBase, baseFd, error)) return false;

        ScopedFd stepFd;
        int parentFd = baseFd.get();
        fs::path currentPath = item.targetBase;
        for (const auto &sub : item.targetSubdirs) {
            currentPath /= sub;
            ScopedFd nextFd;
            if (!ensureSubdirNoFollow(parentFd, sub.c_str(), nativeName(currentPath), false, nextFd, error))
                return false;
            stepFd = std::move(nextFd);
            parentFd = stepFd.get();
        }
        const fs::path destPath = currentPath / item.leafName;
        if (!publishPrivateFile(parentFd, item.leafName.c_str(), destPath, item.bytes, error))
            return false;
        if (::fsync(parentFd) != 0)
            return failUiConfig(error, std::format("Cannot sync target directory {}.", nativeName(currentPath)));
    }

    return true;
}
