#include "app/RecoveryFolder.h"
#include "core/ScanReadWitness.h"

#include "app/StorePathChecks.h"
#include "runtime/JsonQt.h"
#include "core/SdBusLoopDriver.h"
#include "domain/CoreStore.h"
#include "fs/FilePublish.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Log.h"

#include <algorithm>
#include <array>
#include <cerrno>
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

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;
namespace fs = std::filesystem;

namespace {

constexpr qint64 quietMs = 2000;
constexpr qint64 startupDelayMs = 15000;
constexpr qint64 maximumDelayMs = 60000;
constexpr qint64 retryDelayMs = 30000;

bool isTransientResourceRefusal(const CoreError &error)
{
    if (error.code != CoreErrorCode::ResourceRefused) return false;
    return error.detail.find("WAL growth") != std::string::npos
        || error.detail.find("time limit") != std::string::npos;
}

QString pathOf(const Json &choice) { return jsonqt::qstr(choice, "folder"); }

bool sameCut(const PairedCut &a, const PairedCut &b)
{
    return a.complete() && b.complete() && a.coreFrontier == b.coreFrontier
        && a.historyFrontier == b.historyFrontier && a.applied == b.applied;
}

QString nativeName(const fs::path &path) { return QString::fromStdString(path.string()); }

bool isValidNonNullUuid36(const QString &value)
{
    if (value.size() != 36) return false;
    bool nonZero = false;
    for (qsizetype i = 0; i < 36; ++i) {
        const char16_t c = value.at(i).unicode();
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != u'-') return false;
        } else {
            const bool hex = (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F');
            if (!hex) return false;
            if (c != u'0') nonZero = true;
        }
    }
    return nonZero;
}

bool isReadOnlyMount(const fs::path &folder)
{
    struct statvfs vfs{};
    return ::statvfs(folder.c_str(), &vfs) == 0 && (vfs.f_flag & ST_RDONLY) != 0;
}

bool pathIsDir(const QString &p)
{
    if (p.isEmpty()) return false;
    std::error_code ec;
    return fs::is_directory(fs::path(p.toStdString()), ec);
}

QString parentDirPath(const QString &p)
{
    std::error_code ec;
    fs::path abs = fs::absolute(fs::path(p.toStdString()), ec).lexically_normal();
    std::string out = abs.parent_path().string();
    if (out.empty()) out = "/";
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return QString::fromStdString(out);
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
    const std::string nameStd = name.toStdString();
    struct stat info {};
    if (::lstat(folder.c_str(), &info) != 0)
        throw StorePaths::Refusal(nameStd, u"The recovery directory at %1 is unavailable. "
            "Reconnect its volume or choose another location."_s.arg(name).toStdString());
    if (S_ISLNK(info.st_mode) || !folder.is_absolute() || StorePaths::resolvedPath(nameStd) != folder)
        throw StorePaths::Refusal(nameStd, u"The recovery directory path %1 uses a symbolic link. "
            "Choose another location."_s.arg(name).toStdString());
    if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077))
        throw StorePaths::Refusal(nameStd, u"%1 must be a private directory owned by you. "
            "Check its type, ownership and permissions or choose another location."_s.arg(name).toStdString());
    if (writable && (::access(folder.c_str(), W_OK | X_OK) != 0 || isReadOnlyMount(folder)))
        throw StorePaths::Refusal(nameStd, u"The recovery directory at %1 is read-only. "
            "Check its permissions or choose a writable location."_s.arg(name).toStdString());
    return {info.st_dev, info.st_ino};
}

std::optional<struct stat> recoveryMarkerFile(const fs::path &path)
{
    try {
        return StorePaths::privateFile(path);
    } catch (const StorePaths::Refusal &) {
        const auto name = nativeName(path);
        throw StorePaths::Refusal(name.toStdString(), u"Cannot safely read the recovery identity file at %1. "
            "Check its type, ownership and permissions or choose another location."_s.arg(name).toStdString());
    }
}

QString folderMarker(const fs::path &folder, bool create)
{
    const auto path = folder / ".muzaiten-recovery-folder";
    const auto name = nativeName(path);
    const std::string nameStd = name.toStdString();
    auto info = recoveryMarkerFile(path);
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
            const auto identity = QString::fromLatin1(bytes->data(), static_cast<qsizetype>(bytes->size()));
            if (isValidNonNullUuid36(identity)) return identity;
        }
    }
    throw StorePaths::Refusal(nameStd, u"The recovery directory identity is missing or invalid at %1. "
        "Reconnect the original volume or choose another location."_s.arg(name).toStdString());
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
        {"sha256", QByteArray(reinterpret_cast<const char *>(tip.digest.data()), tip.digest.size()).toHex().toStdString()},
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
        && jsonqt::qstr(point, "core") == QString::number(cut.coreFrontier)
        && jsonqt::qstr(point, "history") == QString::number(cut.historyFrontier)
        && jsonqt::qstr(point, "pair") == QString::number(cut.applied);
}

void drainMountTable(int fd)
{
    char buffer[4096];
    if (::lseek(fd, 0, SEEK_SET) >= 0)
        while (::read(fd, buffer, sizeof buffer) > 0) {}
}

constexpr qint64 kMaxUiConfigFileBytes = 1024 * 1024;
constexpr std::size_t kMaxUiConfigFiles = 128;
constexpr qint64 kMaxUiConfigManifestBytes = 256 * 1024;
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
    QString rel;
    QByteArray bytes;
    QString sha256;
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

bool failUiConfig(QString *error, const QString &message)
{
    if (error) *error = message;
    return false;
}

bool hasUnsafeRawPath(const QString &path)
{
    if (path.isEmpty() || path.contains(QChar(u'\\')) || path.contains(QChar(u'\0'))) return true;
    const auto parts = path.split(QChar(u'/'));
    for (const auto &part : parts) {
        if (part == u".."_s || part == u"."_s) return true;
    }
    return false;
}

QString stripTrailingSlashes(QString path)
{
    while (path.size() > 1 && path.endsWith(QChar(u'/'))) path.chop(1);
    return path;
}

bool isSafeLeafName(const QString &name)
{
    if (name.isEmpty() || name.size() > 255 || name == u"."_s || name == u".."_s || name.startsWith(QChar(u'.')))
        return false;
    for (const QChar ch : name) {
        const char16_t code = ch.unicode();
        if (ch == QChar(u'/') || ch == QChar(u'\\') || code < char16_t{0x20} || code == char16_t{0x7f}) return false;
    }
    return true;
}

bool isAllowedUiConfigRelPath(const QString &rel)
{
    if (rel.isEmpty() || rel.startsWith(QChar(u'/')) || rel.endsWith(QChar(u'/')) || rel.contains(QChar(u'\\'))
        || rel.contains(QChar(u'\0')))
        return false;
    if (rel == u"config/muzaiten.conf"_s || rel == u"state/umber/workspace.state"_s) return true;
    const auto parts = rel.split(QChar(u'/'));
    if (parts.size() != 3 || parts.at(0) != u"config"_s) return false;
    const QString &dirName = parts.at(1);
    const QString &fileName = parts.at(2);
    if (!isSafeLeafName(fileName)) return false;
    if (dirName == u"layouts"_s)
        return fileName.endsWith(u".layout"_s) || fileName.endsWith(u".json"_s);
    if (dirName == u"skins"_s)
        return fileName.endsWith(u".skin"_s);
    return false;
}

bool isValidSha256Hex(const QString &hex)
{
    if (hex.size() != 64) return false;
    for (const QChar ch : hex) {
        const char16_t code = ch.unicode();
        const bool ok = (code >= u'0' && code <= u'9') || (code >= u'a' && code <= u'f');
        if (!ok) return false;
    }
    return true;
}

QString sha256Hex(const QByteArray &bytes)
{
    return QString::fromStdString(muzaiten::native::sha256Hex(
        std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(bytes.constData()), static_cast<size_t>(bytes.size()))));
}

RelParts splitValidatedRel(const QString &rel)
{
    const auto parts = rel.split(QChar(u'/'));
    RelParts result;
    for (qsizetype i = 0; i + 1 < parts.size(); ++i)
        result.subdirs.push_back(parts.at(i).toStdString());
    result.leafName = parts.constLast().toStdString();
    return result;
}

bool validateRecoveryRoot(const QString &recoveryFolder, bool writable, fs::path &outFolder, QString *error)
{
    if (hasUnsafeRawPath(recoveryFolder))
        return failUiConfig(error, u"The recovery directory path contains unsafe traversal components."_s);
    const QString trimmed = stripTrailingSlashes(recoveryFolder);
    const fs::path folder = StorePaths::absolute(trimmed.toStdString());
    try {
        (void)directoryIdentity(folder, writable);
    } catch (const StorePaths::Refusal &failure) {
        return failUiConfig(error, QString::fromUtf8(failure.what()));
    }
    outFolder = folder;
    return true;
}

bool validateProfileCategoryDir(const QString &rawPath, const char *label, fs::path &outPath, bool &exists,
                                QString *error)
{
    exists = false;
    const QString labelText = QString::fromLatin1(label);
    if (rawPath.isEmpty())
        return failUiConfig(error, u"The %1 directory path is empty."_s.arg(labelText));
    if (hasUnsafeRawPath(rawPath))
        return failUiConfig(error, u"The %1 directory path contains unsafe traversal components."_s.arg(labelText));
    const QString trimmed = stripTrailingSlashes(rawPath);
    const fs::path absPath = StorePaths::absolute(trimmed.toStdString());
    if (!absPath.is_absolute())
        return failUiConfig(error, u"The %1 directory path must be absolute."_s.arg(labelText));
    try {
        if (StorePaths::resolvedPath(trimmed.toStdString()) != absPath)
            return failUiConfig(error, u"The %1 directory path uses a symbolic link or alias."_s.arg(labelText));
    } catch (const StorePaths::Refusal &failure) {
        return failUiConfig(error, QString::fromUtf8(failure.what()));
    }
    struct stat info {};
    if (::lstat(absPath.c_str(), &info) != 0) {
        if (errno == ENOENT) {
            outPath = absPath;
            return true;
        }
        return failUiConfig(error, u"Cannot inspect the %1 directory at %2."_s.arg(labelText, trimmed));
    }
    if (S_ISLNK(info.st_mode))
        return failUiConfig(error, u"Refusing symbolic link for the %1 directory at %2."_s.arg(labelText, trimmed));
    if (!S_ISDIR(info.st_mode) || info.st_uid != ::geteuid())
        return failUiConfig(error, u"The %1 directory at %2 must be a directory owned by you."_s
            .arg(labelText, trimmed));
    outPath = absPath;
    exists = true;
    return true;
}

ReadPresence readRegularFileAt(int parentFd, const char *name, const QString &displayPath,
                               qint64 maxBytes, bool requirePrivate, QByteArray &outBytes, QString *error)
{
    outBytes.clear();
    struct stat linfo {};
    if (::fstatat(parentFd, name, &linfo, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return ReadPresence::Missing;
        failUiConfig(error, u"Cannot inspect %1."_s.arg(displayPath));
        return ReadPresence::Failed;
    }
    if (S_ISLNK(linfo.st_mode)) {
        failUiConfig(error, u"Refusing symbolic link at %1."_s.arg(displayPath));
        return ReadPresence::Failed;
    }
    if (!S_ISREG(linfo.st_mode)) {
        failUiConfig(error, u"Refusing non-regular file at %1."_s.arg(displayPath));
        return ReadPresence::Failed;
    }

    const ScopedFd fd(::openat(parentFd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (!fd) {
        if (errno == ELOOP) {
            failUiConfig(error, u"Refusing symbolic link at %1."_s.arg(displayPath));
        } else {
            failUiConfig(error, u"Cannot open %1 for reading."_s.arg(displayPath));
        }
        return ReadPresence::Failed;
    }

    struct stat st {};
    if (::fstat(fd.get(), &st) != 0) {
        failUiConfig(error, u"Cannot inspect open file %1."_s.arg(displayPath));
        return ReadPresence::Failed;
    }
    if (!S_ISREG(st.st_mode)) {
        failUiConfig(error, u"Refusing non-regular file at %1."_s.arg(displayPath));
        return ReadPresence::Failed;
    }
    if (st.st_uid != ::geteuid()) {
        failUiConfig(error, u"Refusing file not owned by you at %1."_s.arg(displayPath));
        return ReadPresence::Failed;
    }
    if (requirePrivate && (st.st_nlink != 1 || (st.st_mode & 077U) != 0U)) {
        failUiConfig(error, u"Refusing unsafe file permissions or link count at %1."_s.arg(displayPath));
        return ReadPresence::Failed;
    }
    if (st.st_size < 0 || static_cast<qint64>(st.st_size) > maxBytes) {
        failUiConfig(error, u"File %1 exceeds the maximum UI configuration snapshot size."_s.arg(displayPath));
        return ReadPresence::Failed;
    }

    QByteArray buffer;
    buffer.reserve(static_cast<qsizetype>(st.st_size));
    std::array<char, 16384> chunk {};
    for (;;) {
        const ssize_t got = ::read(fd.get(), chunk.data(), chunk.size());
        if (got < 0) {
            if (errno == EINTR) continue;
            failUiConfig(error, u"Failed reading %1."_s.arg(displayPath));
            return ReadPresence::Failed;
        }
        if (got == 0) break;
        if (static_cast<qint64>(buffer.size()) + static_cast<qint64>(got) > maxBytes) {
            failUiConfig(error, u"File %1 exceeds the maximum UI configuration snapshot size."_s.arg(displayPath));
            return ReadPresence::Failed;
        }
        buffer.append(chunk.data(), static_cast<qsizetype>(got));
    }
    outBytes = std::move(buffer);
    return ReadPresence::Present;
}

DirOpenPresence openSubdirNoFollow(int parentFd, const char *name, const QString &displayPath,
                                   bool requirePrivate, ScopedFd &outFd, QString *error)
{
    outFd.reset();
    struct stat linfo {};
    if (::fstatat(parentFd, name, &linfo, AT_SYMLINK_NOFOLLOW) != 0) {
        if (errno == ENOENT) return DirOpenPresence::Missing;
        failUiConfig(error, u"Cannot inspect directory %1."_s.arg(displayPath));
        return DirOpenPresence::Failed;
    }
    if (S_ISLNK(linfo.st_mode)) {
        failUiConfig(error, u"Refusing symbolic link directory at %1."_s.arg(displayPath));
        return DirOpenPresence::Failed;
    }
    if (!S_ISDIR(linfo.st_mode)) {
        failUiConfig(error, u"Expected a directory at %1."_s.arg(displayPath));
        return DirOpenPresence::Failed;
    }

    ScopedFd fd(::openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!fd) {
        if (errno == ELOOP) {
            failUiConfig(error, u"Refusing symbolic link directory at %1."_s.arg(displayPath));
        } else {
            failUiConfig(error, u"Cannot open directory %1."_s.arg(displayPath));
        }
        return DirOpenPresence::Failed;
    }
    struct stat st {};
    if (::fstat(fd.get(), &st) != 0) {
        failUiConfig(error, u"Cannot inspect open directory %1."_s.arg(displayPath));
        return DirOpenPresence::Failed;
    }
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
        failUiConfig(error, u"Directory %1 must be owned by you."_s.arg(displayPath));
        return DirOpenPresence::Failed;
    }
    if (requirePrivate && (st.st_mode & 077U) != 0U) {
        failUiConfig(error, u"Directory %1 must have private 0700 permissions."_s.arg(displayPath));
        return DirOpenPresence::Failed;
    }
    outFd = std::move(fd);
    return DirOpenPresence::Present;
}

bool ensureSubdirNoFollow(int parentFd, const char *name, const QString &displayPath,
                          bool requirePrivate, ScopedFd &outFd, QString *error)
{
    bool created = false;
    if (::mkdirat(parentFd, name, 0700U) == 0) {
        created = true;
    } else if (errno != EEXIST) {
        return failUiConfig(error, u"Cannot create directory %1."_s.arg(displayPath));
    }
    const auto presence = openSubdirNoFollow(parentFd, name, displayPath, requirePrivate, outFd, error);
    if (presence != DirOpenPresence::Present) {
        if (presence == DirOpenPresence::Missing)
            return failUiConfig(error, u"Directory %1 disappeared during creation."_s.arg(displayPath));
        return false;
    }
    if (created && ::fsync(parentFd) != 0)
        return failUiConfig(error, u"Cannot sync parent directory for %1."_s.arg(displayPath));
    return true;
}

bool listDirectoryNames(int dirFd, const QString &displayPath, std::vector<std::string> &outNames, QString *error)
{
    outNames.clear();
    const int dupFd = ::fcntl(dirFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0)
        return failUiConfig(error, u"Cannot inspect directory %1."_s.arg(displayPath));
    ScopedDir dir(::fdopendir(dupFd));
    if (!dir) {
        ::close(dupFd);
        return failUiConfig(error, u"Cannot read directory %1."_s.arg(displayPath));
    }
    ::rewinddir(dir.get());
    for (;;) {
        errno = 0;
        const dirent *item = ::readdir(dir.get());
        if (!item) {
            if (errno != 0)
                return failUiConfig(error, u"Failed reading directory %1."_s.arg(displayPath));
            break;
        }
        const std::string_view name(item->d_name);
        if (name == "." || name == "..") continue;
        outNames.emplace_back(name);
    }
    std::ranges::sort(outNames);
    return true;
}

bool collectFilteredDir(int parentFd, const char *subdirName, const fs::path &parentPath, const QString &relDir,
                        bool allowJson, std::vector<UiConfigEntry> &entries, QString *error)
{
    const fs::path dirPath = parentPath / subdirName;
    ScopedFd subFd;
    const auto opened = openSubdirNoFollow(parentFd, subdirName, nativeName(dirPath), false, subFd, error);
    if (opened == DirOpenPresence::Missing) return true;
    if (opened == DirOpenPresence::Failed) return false;

    std::vector<std::string> names;
    if (!listDirectoryNames(subFd.get(), nativeName(dirPath), names, error)) return false;

    for (const auto &rawName : names) {
        const QString name = QString::fromStdString(rawName);
        const bool match = allowJson
            ? (name.endsWith(u".layout"_s) || name.endsWith(u".json"_s))
            : name.endsWith(u".skin"_s);
        if (!match) continue;
        if (!isSafeLeafName(name))
            return failUiConfig(error, u"Refusing unsafe UI configuration filename %1."_s
                .arg(nativeName(dirPath / rawName)));
        if (entries.size() >= kMaxUiConfigFiles)
            return failUiConfig(error, u"UI configuration snapshot exceeds the limit of %1 files."_s
                .arg(static_cast<qulonglong>(kMaxUiConfigFiles)));
        QByteArray bytes;
        const auto presence = readRegularFileAt(subFd.get(), rawName.c_str(), nativeName(dirPath / rawName),
                                                kMaxUiConfigFileBytes, false, bytes, error);
        if (presence == ReadPresence::Failed) return false;
        if (presence == ReadPresence::Missing) continue;
        const QString rel = relDir + u"/"_s + name;
        if (!isAllowedUiConfigRelPath(rel))
            return failUiConfig(error, u"Refusing unexpected UI configuration relative path %1."_s.arg(rel));
        const QString digest = sha256Hex(bytes);
        entries.push_back({rel, std::move(bytes), digest});
    }
    return true;
}

bool rejectUnsafeUiConfigTree(int dirFd, const fs::path &dirPath, int depth, QString *error)
{
    if (depth > kMaxUiConfigTreeDepth)
        return failUiConfig(error, u"UI configuration snapshot directory depth limit exceeded at %1."_s
            .arg(nativeName(dirPath)));
    std::vector<std::string> names;
    if (!listDirectoryNames(dirFd, nativeName(dirPath), names, error)) return false;

    for (const auto &rawName : names) {
        const fs::path childPath = dirPath / rawName;
        struct stat st {};
        if (::fstatat(dirFd, rawName.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0)
            return failUiConfig(error, u"Cannot inspect snapshot entry %1."_s.arg(nativeName(childPath)));
        if (S_ISLNK(st.st_mode))
            return failUiConfig(error, u"Refusing symbolic link inside UI configuration snapshot at %1."_s
                .arg(nativeName(childPath)));
        if (st.st_uid != ::geteuid())
            return failUiConfig(error, u"Refusing snapshot entry not owned by you at %1."_s
                .arg(nativeName(childPath)));
        if (S_ISDIR(st.st_mode)) {
            if ((st.st_mode & 077U) != 0U)
                return failUiConfig(error, u"Snapshot directory %1 must have private 0700 permissions."_s
                    .arg(nativeName(childPath)));
            ScopedFd subFd;
            const auto opened = openSubdirNoFollow(dirFd, rawName.c_str(), nativeName(childPath), true, subFd, error);
            if (opened != DirOpenPresence::Present) return false;
            if (!rejectUnsafeUiConfigTree(subFd.get(), childPath, depth + 1, error)) return false;
        } else if (S_ISREG(st.st_mode)) {
            if (st.st_nlink != 1 || (st.st_mode & 077U) != 0U)
                return failUiConfig(error, u"Snapshot file %1 must have private 0600 permissions."_s
                    .arg(nativeName(childPath)));
        } else {
            return failUiConfig(error, u"Refusing non-regular file inside UI configuration snapshot at %1."_s
                .arg(nativeName(childPath)));
        }
    }
    return true;
}

bool publishPrivateFile(int parentFd, const char *leafName, const fs::path &fullPath,
                        const QByteArray &bytes, QString *error)
{
    struct stat existing {};
    if (::fstatat(parentFd, leafName, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
        if (S_ISLNK(existing.st_mode))
            return failUiConfig(error, u"Refusing to overwrite symbolic link at %1."_s.arg(nativeName(fullPath)));
        if (!S_ISREG(existing.st_mode))
            return failUiConfig(error, u"Refusing to overwrite non-regular file at %1."_s.arg(nativeName(fullPath)));
        if (existing.st_uid != ::geteuid() || existing.st_nlink != 1)
            return failUiConfig(error, u"Refusing to overwrite unsafe file at %1."_s.arg(nativeName(fullPath)));
    } else if (errno != ENOENT) {
        return failUiConfig(error, u"Cannot inspect destination file %1."_s.arg(nativeName(fullPath)));
    }

    if (FilePublish::publish(
            fullPath.string(),
            std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t *>(bytes.constData()),
                                          static_cast<std::size_t>(bytes.size())),
            /*replace=*/true) != FilePublish::Outcome::Published)
        return failUiConfig(error, u"Cannot atomically publish %1."_s.arg(nativeName(fullPath)));

    const ScopedFd written(::openat(parentFd, leafName, O_RDONLY | O_NOFOLLOW | O_CLOEXEC));
    if (!written)
        return failUiConfig(error, u"Cannot verify published file %1."_s.arg(nativeName(fullPath)));
    struct stat after {};
    if (::fstat(written.get(), &after) != 0 || !S_ISREG(after.st_mode) || after.st_uid != ::geteuid()
        || after.st_nlink != 1)
        return failUiConfig(error, u"Published file %1 failed ownership or type verification."_s
            .arg(nativeName(fullPath)));
    if (::fchmod(written.get(), 0600U) != 0)
        return failUiConfig(error, u"Cannot set private 0600 permissions on %1."_s.arg(nativeName(fullPath)));
    if (::fsync(written.get()) != 0)
        return failUiConfig(error, u"Cannot sync published file %1."_s.arg(nativeName(fullPath)));
    return true;
}

bool pruneStaleUiConfig(int dirFd, const fs::path &dirPath, const QString &relPrefix,
                        const std::set<QString> &keepRel, int depth, QString *error)
{
    if (depth > kMaxUiConfigTreeDepth)
        return failUiConfig(error, u"UI configuration snapshot directory depth limit exceeded at %1."_s
            .arg(nativeName(dirPath)));
    std::vector<std::string> names;
    if (!listDirectoryNames(dirFd, nativeName(dirPath), names, error)) return false;

    for (const auto &rawName : names) {
        const fs::path childPath = dirPath / rawName;
        const QString decoded = QString::fromStdString(rawName);
        const QString childRel = relPrefix.isEmpty() ? decoded : relPrefix + u"/"_s + decoded;
        struct stat st {};
        if (::fstatat(dirFd, rawName.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) {
            if (errno == ENOENT) continue;
            return failUiConfig(error, u"Cannot inspect snapshot entry %1 during cleanup."_s
                .arg(nativeName(childPath)));
        }
        if (S_ISLNK(st.st_mode))
            return failUiConfig(error, u"Refusing symbolic link at %1 during cleanup."_s.arg(nativeName(childPath)));
        if (S_ISDIR(st.st_mode)) {
            ScopedFd subFd;
            const auto opened = openSubdirNoFollow(dirFd, rawName.c_str(), nativeName(childPath), true, subFd, error);
            if (opened == DirOpenPresence::Missing) continue;
            if (opened != DirOpenPresence::Present) return false;
            if (!pruneStaleUiConfig(subFd.get(), childPath, childRel, keepRel, depth + 1, error)) return false;
            subFd.reset();
            if (::unlinkat(dirFd, rawName.c_str(), AT_REMOVEDIR) != 0 && errno != ENOTEMPTY && errno != EEXIST
                && errno != ENOENT)
                return failUiConfig(error, u"Cannot remove stale snapshot directory %1."_s
                    .arg(nativeName(childPath)));
        } else if (S_ISREG(st.st_mode)) {
            if (!keepRel.contains(childRel) && ::unlinkat(dirFd, rawName.c_str(), 0) != 0 && errno != ENOENT)
                return failUiConfig(error, u"Cannot remove stale snapshot file %1."_s.arg(nativeName(childPath)));
        } else {
            return failUiConfig(error, u"Refusing non-regular file at %1 during cleanup."_s
                .arg(nativeName(childPath)));
        }
    }
    if (::fsync(dirFd) != 0)
        return failUiConfig(error, u"Cannot sync snapshot directory %1."_s.arg(nativeName(dirPath)));
    return true;
}

bool precheckTargetFilePath(const fs::path &baseDir, const std::vector<std::string> &subdirs,
                            const std::string &leafName, QString *error)
{
    fs::path cursor = baseDir;
    struct stat st {};
    if (::lstat(cursor.c_str(), &st) != 0) {
        if (errno == ENOENT) return true;
        return failUiConfig(error, u"Cannot inspect target directory %1."_s.arg(nativeName(cursor)));
    }
    if (S_ISLNK(st.st_mode))
        return failUiConfig(error, u"Refusing symbolic link at %1."_s.arg(nativeName(cursor)));
    if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
        return failUiConfig(error, u"Target path %1 must be a directory owned by you."_s.arg(nativeName(cursor)));

    for (const auto &sub : subdirs) {
        cursor /= sub;
        if (::lstat(cursor.c_str(), &st) != 0) {
            if (errno == ENOENT) return true;
            return failUiConfig(error, u"Cannot inspect target directory %1."_s.arg(nativeName(cursor)));
        }
        if (S_ISLNK(st.st_mode))
            return failUiConfig(error, u"Refusing symbolic link at %1."_s.arg(nativeName(cursor)));
        if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
            return failUiConfig(error, u"Target path %1 must be a directory owned by you."_s.arg(nativeName(cursor)));
    }

    cursor /= leafName;
    if (::lstat(cursor.c_str(), &st) != 0) {
        if (errno == ENOENT) return true;
        return failUiConfig(error, u"Cannot inspect target file %1."_s.arg(nativeName(cursor)));
    }
    if (S_ISLNK(st.st_mode))
        return failUiConfig(error, u"Refusing symbolic link at %1."_s.arg(nativeName(cursor)));
    if (!S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || st.st_nlink != 1)
        return failUiConfig(error, u"Refusing unsafe destination file at %1."_s.arg(nativeName(cursor)));
    return true;
}

bool ensureTargetDirChain(const fs::path &dir, ScopedFd &outFd, QString *error)
{
    outFd.reset();
    if (!dir.is_absolute())
        return failUiConfig(error, u"Target directory path must be absolute."_s);

    ScopedFd cur(::open("/", O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (!cur) return failUiConfig(error, u"Cannot open root directory."_s);

    fs::path walked("/");
    for (const auto &part : dir.relative_path()) {
        const std::string comp = part.string();
        if (comp.empty() || comp == ".") continue;
        if (comp == "..")
            return failUiConfig(error, u"Target directory path contains unsafe traversal components."_s);
        walked /= part;

        ScopedFd next(::openat(cur.get(), comp.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!next) {
            if (errno == ENOENT) {
                if (::mkdirat(cur.get(), comp.c_str(), 0700U) != 0 && errno != EEXIST)
                    return failUiConfig(error, u"Cannot create target directory %1."_s.arg(nativeName(walked)));
                next.reset(::openat(cur.get(), comp.c_str(), O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
                if (!next)
                    return failUiConfig(error, u"Cannot open target directory %1."_s.arg(nativeName(walked)));
            } else if (errno == ELOOP || errno == ENOTDIR) {
                struct stat st {};
                if (::fstatat(cur.get(), comp.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(st.st_mode))
                    return failUiConfig(error, u"Refusing symbolic link at %1."_s.arg(nativeName(walked)));
                return failUiConfig(error, u"Expected a directory at %1."_s.arg(nativeName(walked)));
            } else {
                return failUiConfig(error, u"Cannot access target directory %1."_s.arg(nativeName(walked)));
            }
        }
        cur = std::move(next);
    }

    ScopedFd rdFd(::openat(cur.get(), ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (!rdFd)
        return failUiConfig(error, u"Cannot open target directory %1."_s.arg(nativeName(dir)));
    struct stat st {};
    if (::fstat(rdFd.get(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid())
        return failUiConfig(error, u"Target directory %1 must be a directory owned by you."_s.arg(nativeName(dir)));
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
        if (StorePaths::privateFile(StorePaths::absolute(m_choiceFile.toStdString()))) {
            const auto content = muzaiten::native::readFile(fs::path(m_choiceFile.toStdString()), 16384);
            if (!content)
                throw StorePaths::Refusal(m_choiceFile.toStdString(), "Cannot read the saved recovery choice.");
            m_choice = jsonqt::parseJsonObject(QByteArray(reinterpret_cast<const char *>(content->data()),
                static_cast<qsizetype>(content->size()))).value_or(Json::object());
            const QString decision = jsonqt::qstr(m_choice, "decision");
            if (decision != u"declined"_s
                && (decision != u"enabled"_s || pathOf(m_choice).isEmpty()))
                throw StorePaths::Refusal(m_choiceFile.toStdString(), "The saved recovery choice is invalid.");
            if (decision == u"enabled"_s
                && jsonqt::qstr(m_choice, "stateDirectory") != nativeName(StorePaths::resolvedPath(m_profile.state)))
                m_choice = Json::object();
            m_lastPoint = jsonqt::fieldObject(m_choice, "last");
        }
    } catch (const StorePaths::Refusal &failure) {
        m_choice = Json{{"decision", "invalid"}};
        m_error = QString::fromUtf8(failure.what());
    }
    watchDestination();
    if (!pathOf(m_choice).isEmpty()) {
        m_owner.observeDurableFrontiers(m_alive.token(), [this](const Cut &cut) { observe(cut); });
        // Defer the initial launch check so startup UI and store initialization
        // do not immediately compete with a background checkpoint rollover.
        const auto now = m_clock.elapsedMs();
        m_firstDirty = now;
        m_latestDirty = now;
        m_retryAfter = now + startupDelayMs;
        schedule();
    }
}

RecoveryFolder::~RecoveryFolder() { stop(); }

Json RecoveryFolder::status() const
{
    Json out{
        {"available", true},
        {"newer", m_live && !meetsCut(m_lastPoint, *m_live)},
        {"folder", jsonqt::jstr(pathOf(m_choice))},
        {"busy", m_job.has_value()},
        {"current", current()},
        {"unavailable", m_unavailable},
        {"cancelled", m_cancelled},
        {"error", jsonqt::jstr(m_error)},
        {"last", m_lastPoint},
        {"exporting", m_exporting},
        {"exportMessage", jsonqt::jstr(m_exportMessage)},
    };
    if (const Json *dec = jsonqt::findField(m_choice, "decision")) {
        out["decision"] = *dec;
    }
    return out;
}

bool RecoveryFolder::save(const Json &choice)
{
    try {
        (void)StorePaths::privateFile(StorePaths::absolute(m_choiceFile.toStdString()));
    } catch (const StorePaths::Refusal &) {
        return false;
    }
    const std::string bytes = muzaiten::native::dumpJsonSafe(choice);
    return muzaiten::native::atomicWriteFile(
        fs::path(m_choiceFile.toStdString()),
        bytes,
        0600).has_value();
}

QString RecoveryFolder::choose(const QString &parent)
{
    if (m_stopped || m_job) return u"Wait for the current recovery operation to finish."_s;
    if (parent.isEmpty()) return u"Choose an existing directory for Muzaiten Recovery."_s;
    std::error_code error;
    const auto location = fs::canonical(StorePaths::absolute(parent.toStdString()), error);
    if (error || !fs::is_directory(location, error))
        return u"Cannot open %1 as a directory. "
            "Reconnect its volume or choose another existing directory."_s.arg(parent);
    try {
        const auto folder = location / "Muzaiten Recovery";
        if (!outsideAppStorage(folder, m_profile))
            return u"Choose a location outside application data, cache, state and configuration."_s;
        if (::mkdir(folder.c_str(), 0700) != 0 && errno != EEXIST)
            return u"Cannot create the recovery directory at %1. "
                "Check permissions and free space or choose another location."_s.arg(nativeName(folder));
        (void)directoryIdentity(folder, true);
        const auto identity = folderMarker(folder, true);
        const Json choice{
            {"decision", "enabled"},
            {"folder", jsonqt::jstr(nativeName(folder))},
            {"identity", jsonqt::jstr(identity)},
            {"stateDirectory", jsonqt::jstr(nativeName(StorePaths::resolvedPath(m_profile.state)))},
        };
        if (!save(choice)) return u"Cannot save the recovery directory choice."_s;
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
        return QString::fromUtf8(failure.what());
    }
}

QString RecoveryFolder::decline()
{
    if (m_stopped || m_job) return u"Wait for the current recovery operation to finish."_s;
    const Json choice{{"decision", "declined"}};
    if (!save(choice)) return u"Cannot save the recovery directory choice."_s;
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
    if (path.isEmpty()) {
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
        while (!pathIsDir(directory) && directory != u"/"_s)
            directory = parentDirPath(directory);
        wantedDirs.insert(directory.toStdString());
        if (pathIsDir(path)) wantedDirs.insert(path.toStdString());
        if (!m_fileVersions.empty()) {
            const auto lineage = nativeName(m_fileVersions.begin()->first.parent_path());
            if (pathIsDir(lineage)) wantedDirs.insert(lineage.toStdString());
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
    const auto folder = StorePaths::absolute(pathOf(m_choice).toStdString());
    try {
        const auto identity = directoryIdentity(folder, true);
        if (!outsideAppStorage(folder, m_profile))
            return std::unexpected(CoreError{CoreErrorCode::UnsafePath,
                "The recovery directory overlaps application storage. Choose another location."});
        if (folderMarker(folder, false) == jsonqt::qstr(m_choice, "identity")) return identity;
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

void RecoveryFolder::destinationChanged()
{
    if (m_stopped || pathOf(m_choice).isEmpty()) return;
    const auto selected = destination();
    if (selected) {
        const bool changedFiles = refreshFileVersions();
        // A rename can retire a file watch after the directory event has
        // already reported its replacement.
        watchDestination();
        if (!changedFiles && !m_unavailable) return;
        m_verified.reset();
        m_unavailable = false;
        m_error.clear();
        resetFailureBackoff();
        markDirty(true);
        changed();
    } else {
        m_timer.stop();
        const auto error = QString::fromStdString(selected.error().detail);
        const bool changedStatus = !m_unavailable || m_error != error;
        m_unavailable = true;
        m_error = error;
        watchDestination();
        if (m_job && !m_exporting) m_job->cancel();
        if (changedStatus) changed();
    }
}

void RecoveryFolder::prepareForSleep(bool sleeping)
{
    if (sleeping || m_stopped || pathOf(m_choice).isEmpty()) return;
    destinationChanged();
    if (!m_unavailable && !current() && !m_cancelled && !m_pausedOnFailure) markDirty(true);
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
    if (pathOf(m_choice).isEmpty() || m_stopped) return;
    if (!current() && !m_pausedOnFailure) markDirty();
    if (wasCurrent != current() || hadNewer != !meetsCut(m_lastPoint, cut)) changed();
}

void RecoveryFolder::resetFailureBackoff()
{
    m_consecutiveFailures = 0;
    m_pausedOnFailure = false;
    m_retryAfter = 0;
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
    if (m_stopped || m_job || m_unavailable || m_pausedOnFailure || m_bulkActive || !m_firstDirty) return;
    const auto deadline = std::max(m_retryAfter, std::min(m_latestDirty + quietMs, *m_firstDirty + maximumDelayMs));
    m_timer.start(static_cast<int>(std::max<qint64>(0, deadline - m_clock.elapsedMs())));
}

void RecoveryFolder::start()
{
    if (m_stopped || m_job || m_bulkActive || pathOf(m_choice).isEmpty() || !m_firstDirty) return;
    m_firstDirty.reset();
    if (current()) return;
    const auto selected = destination();
    if (!selected) {
        m_unavailable = true;
        m_error = QString::fromStdString(selected.error().detail);
        changed();
        return;
    }
    m_cancelled = false;
    m_error.clear();
    const auto folder = StorePaths::absolute(pathOf(m_choice).toStdString());
    auto sent = checkpoint(m_owner, m_alive.token(), folder, CheckpointMode::Rollover,
        [this](auto result) { finish(std::move(result)); }, {}, {}, *selected);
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
        m_verified = result->manifest.cut;
        m_lastPoint = pointStatus(result->manifest);
        m_choice["last"] = m_lastPoint;
        if (!save(m_choice)) m_error = u"The checkpoint was verified, but its status could not be saved."_s;
        QString uiConfigError;
        if (!snapshotUiConfig(m_profile, pathOf(m_choice), &uiConfigError)) {
            muzaiten::native::logWarnf("RecoveryFolder: companion UI configuration snapshot skipped: %s",
                qPrintable(uiConfigError));
        }
        if (current()) m_firstDirty.reset();
        else if (!m_firstDirty) markDirty();
    } else {
        const auto code = result.error().code;
        if (code == CoreErrorCode::RecoveryRequired) m_verified.reset();
        m_cancelled = code == CoreErrorCode::Cancelled && !m_unavailable;
        if (!m_cancelled && !m_unavailable) m_error = QString::fromStdString(result.error().detail);
        if (m_cancelled) {
            m_firstDirty.reset();
        } else if (code == CoreErrorCode::Busy) {
            // Another paired reader can briefly occupy the only read lane.
            ++m_consecutiveFailures;
            const int shift = std::min(m_consecutiveFailures - 1, 3);
            m_retryAfter = m_clock.elapsedMs() + (retryDelayMs << shift);
            if (!m_firstDirty) markDirty();
        } else if (modifiedAfterVerify || isTransientResourceRefusal(result.error())
            || code == CoreErrorCode::Storage) {
            // Transient resource pressure or post-verification modification uses
            // bounded exponential backoff before pausing automatic retries.
            ++m_consecutiveFailures;
            static constexpr std::array<qint64, 3> backoffMs{60000, 300000, 1800000};
            if (m_consecutiveFailures <= static_cast<int>(backoffMs.size())) {
                m_retryAfter = m_clock.elapsedMs() + backoffMs[static_cast<std::size_t>(m_consecutiveFailures - 1)];
                if (modifiedAfterVerify && !m_firstDirty) markDirty();
            } else {
                m_pausedOnFailure = true;
                m_firstDirty.reset();
                m_timer.stop();
            }
        } else {
            // Deterministic structural or budget refusals repeat identically until
            // the destination changes or the user explicitly requests a retry.
            m_pausedOnFailure = true;
            m_firstDirty.reset();
            m_timer.stop();
        }
    }
    changed();
    schedule();
}

void RecoveryFolder::retry()
{
    if (m_stopped || m_job || pathOf(m_choice).isEmpty()) return;
    m_cancelled = false;
    resetFailureBackoff();
    m_verified.reset();
    destinationChanged();
    if (!m_unavailable) markDirty(true);
    changed();
}

QString RecoveryFolder::exportFile(const QString &path)
{
    if (m_stopped || m_job) return u"Wait for the current recovery operation to finish."_s;
    const auto file = StorePaths::absolute(path.toStdString());
    try {
        const auto canonical = StorePaths::resolvedPath(path.toStdString());
        if (!outsideAppStorage(canonical, m_profile))
            return u"Choose an export location outside application data, cache, state and configuration."_s;
        const auto folder = pathOf(m_choice);
        if (!folder.isEmpty() && StorePaths::within(canonical, StorePaths::absolute(folder.toStdString())))
            return u"Choose an export location outside the automatic recovery directory."_s;
    } catch (const StorePaths::Refusal &failure) {
        return QString::fromUtf8(failure.what());
    }
    auto sent = exportCheckpointFile(m_owner, m_alive.token(), file, [this](CoreResult<CheckpointFileExportOutcome> result) {
        m_job.reset();
        m_exporting = false;
        if (m_stopped) return;
        if (result) m_exportMessage = u"Verified recovery file saved at %1."_s.arg(nativeName(result->file));
        else if (result.error().code == CoreErrorCode::Cancelled) m_exportMessage = u"Export cancelled."_s;
        else m_exportMessage = QString::fromStdString(result.error().detail);
        changed();
        schedule();
    });
    if (!sent) return QString::fromStdString(sent.error().detail);
    m_timer.stop();
    m_job = std::move(*sent);
    m_exporting = true;
    m_exportMessage.clear();
    changed();
    return {};
}

void RecoveryFolder::cancel()
{
    if (m_job) m_job->cancel();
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

bool RecoveryFolder::snapshotUiConfig(const AppPaths::Profile &sourceProfile, const QString &recoveryFolder,
                                      QString *error)
{
    if (error) error->clear();

    fs::path folder;
    if (!validateRecoveryRoot(recoveryFolder, /*writable=*/true, folder, error)) return false;

    fs::path configPath;
    bool configExists = false;
    if (!validateProfileCategoryDir(QString::fromStdString(sourceProfile.config), "configuration", configPath, configExists, error))
        return false;

    fs::path statePath;
    bool stateExists = false;
    if (!validateProfileCategoryDir(QString::fromStdString(sourceProfile.state), "state", statePath, stateExists, error))
        return false;

    if (StorePaths::within(folder, configPath) || StorePaths::within(configPath, folder)
        || StorePaths::within(folder, statePath) || StorePaths::within(statePath, folder)) {
        return failUiConfig(error, u"The recovery directory overlaps the source profile directories."_s);
    }

    std::vector<UiConfigEntry> entries;
    if (configExists) {
        const ScopedFd configFd(::open(configPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!configFd)
            return failUiConfig(error, u"Cannot open configuration directory %1."_s.arg(nativeName(configPath)));
        struct stat configStat {};
        if (::fstat(configFd.get(), &configStat) != 0 || !S_ISDIR(configStat.st_mode)
            || configStat.st_uid != ::geteuid())
            return failUiConfig(error, u"Configuration directory %1 must be owned by you."_s
                .arg(nativeName(configPath)));

        QByteArray confBytes;
        const auto confPresence = readRegularFileAt(configFd.get(), "muzaiten.conf",
            nativeName(configPath / "muzaiten.conf"), kMaxUiConfigFileBytes, false, confBytes, error);
        if (confPresence == ReadPresence::Failed) return false;
        if (confPresence == ReadPresence::Present) {
            const QString digest = sha256Hex(confBytes);
            entries.push_back({u"config/muzaiten.conf"_s, std::move(confBytes), digest});
        }

        if (!collectFilteredDir(configFd.get(), "layouts", configPath, u"config/layouts"_s, true, entries, error))
            return false;
        if (!collectFilteredDir(configFd.get(), "skins", configPath, u"config/skins"_s, false, entries, error))
            return false;
    }

    if (stateExists) {
        const ScopedFd stateFd(::open(statePath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        if (!stateFd)
            return failUiConfig(error, u"Cannot open state directory %1."_s.arg(nativeName(statePath)));
        struct stat stateStat {};
        if (::fstat(stateFd.get(), &stateStat) != 0 || !S_ISDIR(stateStat.st_mode)
            || stateStat.st_uid != ::geteuid())
            return failUiConfig(error, u"State directory %1 must be owned by you."_s.arg(nativeName(statePath)));

        ScopedFd umberFd;
        const auto umberPresence = openSubdirNoFollow(stateFd.get(), "umber", nativeName(statePath / "umber"),
                                                      false, umberFd, error);
        if (umberPresence == DirOpenPresence::Failed) return false;
        if (umberPresence == DirOpenPresence::Present) {
            QByteArray stateBytes;
            const auto wsPresence = readRegularFileAt(umberFd.get(), "workspace.state",
                nativeName(statePath / "umber" / "workspace.state"), kMaxUiConfigFileBytes, false, stateBytes, error);
            if (wsPresence == ReadPresence::Failed) return false;
            if (wsPresence == ReadPresence::Present) {
                if (entries.size() >= kMaxUiConfigFiles)
                    return failUiConfig(error, u"UI configuration snapshot exceeds the limit of %1 files."_s
                        .arg(static_cast<qulonglong>(kMaxUiConfigFiles)));
                const QString digest = sha256Hex(stateBytes);
                entries.push_back({u"state/umber/workspace.state"_s, std::move(stateBytes), digest});
            }
        }
    }

    std::ranges::sort(entries, [](const UiConfigEntry &a, const UiConfigEntry &b) {
        return a.rel < b.rel;
    });

    Json filesArray = Json::array();
    for (const auto &entry : entries) {
        filesArray.push_back(Json{
            {"rel", jsonqt::jstr(entry.rel)},
            {"size", static_cast<int64_t>(entry.bytes.size())},
            {"sha256", jsonqt::jstr(entry.sha256)},
        });
    }
    const Json manifest{
        {"schema", std::string(kUiConfigSchema)},
        {"files", std::move(filesArray)},
    };
    const QByteArray manifestBytes = jsonqt::toJsonBytes(manifest, 4);

    const ScopedFd folderFd(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!folderFd)
        return failUiConfig(error, u"Cannot open recovery directory %1."_s.arg(nativeName(folder)));
    struct stat folderStat {};
    if (::fstat(folderFd.get(), &folderStat) != 0 || !S_ISDIR(folderStat.st_mode)
        || folderStat.st_uid != ::geteuid() || (folderStat.st_mode & 077U) != 0U)
        return failUiConfig(error, u"Recovery directory %1 must have private 0700 permissions."_s
            .arg(nativeName(folder)));

    const fs::path uiConfigPath = folder / kUiConfigDirName;
    ScopedFd uiConfigFd;
    if (!ensureSubdirNoFollow(folderFd.get(), kUiConfigDirName, nativeName(uiConfigPath), true, uiConfigFd, error))
        return false;
    if (!rejectUnsafeUiConfigTree(uiConfigFd.get(), uiConfigPath, 0, error)) return false;

    std::set<QString> keepRel{QString::fromLatin1(kUiConfigManifestName)};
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
        if (!publishPrivateFile(parentFd, parts.leafName.c_str(), destPath, entry.bytes, error))
            return false;
        if (::fsync(parentFd) != 0)
            return failUiConfig(error, u"Cannot sync snapshot directory %1."_s.arg(nativeName(currentPath)));
        keepRel.insert(entry.rel);
    }

    const fs::path manifestPath = uiConfigPath / kUiConfigManifestName;
    if (!publishPrivateFile(uiConfigFd.get(), kUiConfigManifestName, manifestPath, manifestBytes, error))
        return false;
    if (::fsync(uiConfigFd.get()) != 0)
        return failUiConfig(error, u"Cannot sync snapshot directory %1."_s.arg(nativeName(uiConfigPath)));

    return pruneStaleUiConfig(uiConfigFd.get(), uiConfigPath, {}, keepRel, 0, error);
}

bool RecoveryFolder::restoreUiConfigSnapshot(const QString &recoveryFolder, const AppPaths::Profile &targetProfile,
                                             QString *error)
{
    if (error) error->clear();

    fs::path folder;
    if (!validateRecoveryRoot(recoveryFolder, /*writable=*/false, folder, error)) return false;

    fs::path targetConfig;
    bool targetConfigExists = false;
    if (!validateProfileCategoryDir(QString::fromStdString(targetProfile.config), "target configuration", targetConfig, targetConfigExists,
                                    error))
        return false;

    fs::path targetState;
    bool targetStateExists = false;
    if (!validateProfileCategoryDir(QString::fromStdString(targetProfile.state), "target state", targetState, targetStateExists, error))
        return false;
    Q_UNUSED(targetConfigExists);
    Q_UNUSED(targetStateExists);

    if (StorePaths::within(folder, targetConfig) || StorePaths::within(targetConfig, folder)
        || StorePaths::within(folder, targetState) || StorePaths::within(targetState, folder)) {
        return failUiConfig(error, u"The recovery directory overlaps the target profile directories."_s);
    }

    const ScopedFd folderFd(::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!folderFd)
        return failUiConfig(error, u"Cannot open recovery directory %1."_s.arg(nativeName(folder)));
    struct stat folderStat {};
    if (::fstat(folderFd.get(), &folderStat) != 0 || !S_ISDIR(folderStat.st_mode)
        || folderStat.st_uid != ::geteuid() || (folderStat.st_mode & 077U) != 0U)
        return failUiConfig(error, u"Recovery directory %1 must have private 0700 permissions."_s
            .arg(nativeName(folder)));

    const fs::path uiConfigPath = folder / kUiConfigDirName;
    ScopedFd uiConfigFd;
    const auto uiDirPresence = openSubdirNoFollow(folderFd.get(), kUiConfigDirName, nativeName(uiConfigPath),
                                                  true, uiConfigFd, error);
    if (uiDirPresence == DirOpenPresence::Missing)
        return failUiConfig(error, u"UI configuration snapshot directory is missing at %1."_s
            .arg(nativeName(uiConfigPath)));
    if (uiDirPresence != DirOpenPresence::Present) return false;
    if (!rejectUnsafeUiConfigTree(uiConfigFd.get(), uiConfigPath, 0, error)) return false;

    const fs::path manifestPath = uiConfigPath / kUiConfigManifestName;
    QByteArray manifestBytes;
    const auto manifestPresence = readRegularFileAt(uiConfigFd.get(), kUiConfigManifestName, nativeName(manifestPath),
                                                    kMaxUiConfigManifestBytes, true, manifestBytes, error);
    if (manifestPresence == ReadPresence::Missing)
        return failUiConfig(error, u"UI configuration snapshot manifest is missing at %1."_s
            .arg(nativeName(manifestPath)));
    if (manifestPresence != ReadPresence::Present) return false;

    const auto parsedManifest = jsonqt::parseJsonObject(manifestBytes);
    if (!parsedManifest)
        return failUiConfig(error, u"UI configuration snapshot manifest is not valid JSON."_s);
    const Json &manifest = *parsedManifest;
    if (jsonqt::qstr(manifest, "schema") != QString::fromLatin1(kUiConfigSchema))
        return failUiConfig(error, u"Unsupported UI configuration snapshot manifest schema."_s);
    const Json *filesField = jsonqt::findField(manifest, "files");
    if (!filesField || !filesField->is_array())
        return failUiConfig(error, u"UI configuration snapshot manifest is missing its files list."_s);
    const Json &filesArray = *filesField;
    if (filesArray.size() > kMaxUiConfigFiles)
        return failUiConfig(error, u"UI configuration snapshot manifest exceeds the limit of %1 files."_s
            .arg(static_cast<qulonglong>(kMaxUiConfigFiles)));

    struct VerifiedRestoreItem {
        fs::path targetBase;
        std::vector<std::string> targetSubdirs;
        std::string leafName;
        QByteArray bytes;
    };
    std::vector<VerifiedRestoreItem> verified;
    verified.reserve(filesArray.size());
    std::set<QString> seenRel;

    for (const auto &item : filesArray) {
        if (!item.is_object())
            return failUiConfig(error, u"Invalid entry in UI configuration snapshot manifest."_s);
        const Json *relValue = jsonqt::findField(item, "rel");
        const Json *sizeValue = jsonqt::findField(item, "size");
        const Json *shaValue = jsonqt::findField(item, "sha256");
        if (!relValue || !relValue->is_string() || !sizeValue || !sizeValue->is_number() || !shaValue || !shaValue->is_string())
            return failUiConfig(error, u"Malformed entry in UI configuration snapshot manifest."_s);

        const QString rel = jsonqt::qstrVal(*relValue);
        if (!isAllowedUiConfigRelPath(rel))
            return failUiConfig(error, u"Refusing disallowed path %1 in UI configuration snapshot manifest."_s
                .arg(rel));
        if (!seenRel.insert(rel).second)
            return failUiConfig(error, u"Duplicate entry %1 in UI configuration snapshot manifest."_s.arg(rel));

        const qint64 declaredSize = jsonqt::int64Val(*sizeValue, -1);
        if (declaredSize < 0 || declaredSize > kMaxUiConfigFileBytes
            || (sizeValue->is_number_float() && static_cast<double>(declaredSize) != sizeValue->get<double>()))
            return failUiConfig(error, u"Invalid file size for %1 in UI configuration snapshot manifest."_s.arg(rel));

        const QString expectedSha = jsonqt::qstrVal(*shaValue);
        if (!isValidSha256Hex(expectedSha))
            return failUiConfig(error, u"Invalid SHA-256 digest for %1 in UI configuration snapshot manifest."_s
                .arg(rel));

        const RelParts parts = splitValidatedRel(rel);
        ScopedFd stepFd;
        int parentFd = uiConfigFd.get();
        fs::path currentPath = uiConfigPath;
        for (const auto &sub : parts.subdirs) {
            currentPath /= sub;
            ScopedFd nextFd;
            const auto opened = openSubdirNoFollow(parentFd, sub.c_str(), nativeName(currentPath), true, nextFd, error);
            if (opened == DirOpenPresence::Missing)
                return failUiConfig(error, u"UI configuration snapshot entry is missing at %1."_s
                    .arg(nativeName(currentPath)));
            if (opened != DirOpenPresence::Present) return false;
            stepFd = std::move(nextFd);
            parentFd = stepFd.get();
        }
        const fs::path filePath = currentPath / parts.leafName;
        QByteArray bytes;
        const auto readState = readRegularFileAt(parentFd, parts.leafName.c_str(), nativeName(filePath),
                                                 kMaxUiConfigFileBytes, true, bytes, error);
        if (readState == ReadPresence::Missing)
            return failUiConfig(error, u"UI configuration snapshot file is missing at %1."_s
                .arg(nativeName(filePath)));
        if (readState != ReadPresence::Present) return false;
        if (static_cast<qint64>(bytes.size()) != declaredSize)
            return failUiConfig(error, u"UI configuration snapshot size mismatch for %1."_s.arg(rel));
        if (sha256Hex(bytes) != expectedSha)
            return failUiConfig(error, u"UI configuration snapshot checksum mismatch for %1."_s.arg(rel));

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
            return failUiConfig(error, u"Cannot sync target directory %1."_s.arg(nativeName(currentPath)));
    }

    return true;
}
