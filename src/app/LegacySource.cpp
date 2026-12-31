#include "app/LegacySource.h"

#include "app/StoreGeneration.h"
#include "core/FileIdentity.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/Schema.h"
#include "db/SettingsStore.h"
#include "domain/CoreSql.h"
#include "domain/LegacyPreparation.h"
#include "domain/SqliteWalHeader.h"
#include "ipc/IpcSocket.h"
#include "native/BinaryStream.h"
#include "native/Crypto.h"
#include "native/EventLoop.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Log.h"
#include "native/Utf8.h"
#include "scrobble/ListenHistoryStore.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#ifdef __linux__
#include <linux/fs.h>
#endif

namespace LegacySource {
namespace {

constexpr off_t pendingByte = 0x40000000;
constexpr off_t shmLocks = 120;
constexpr std::int64_t maxCopyBytes = 16LL * 1024 * 1024 * 1024;
// A converted pair is several times larger than its source.
constexpr std::int64_t maxPairBytes = 16 * maxCopyBytes;
constexpr std::int64_t freeReserve = 64LL * 1024 * 1024;
constexpr std::ptrdiff_t chunkBytes = 256 * 1024;
constexpr auto captureScratch = "legacy-bridge";
constexpr int firstLibraryBesideState = 6;
constexpr std::array stores{Store::Library, Store::Playlists, Store::History, Store::State};

std::string replaceAll(std::string text, std::string_view from, std::string_view to)
{
    if (from.empty()) return text;
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

std::string simplifyWhitespace(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    bool inSpace = true;
    for (unsigned char ch : text) {
        if (std::isspace(ch)) {
            if (!inSpace) {
                out.push_back(' ');
                inSpace = true;
            }
        } else {
            out.push_back(static_cast<char>(ch));
            inSpace = false;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string mainName(Store store)
{
    switch (store) {
    case Store::Library: return "library.sqlite";
    case Store::Playlists: return "playlists.sqlite";
    case Store::History: return "history.sqlite";
    case Store::State: return "state.sqlite";
    }
    std::abort();
}

std::string name(Store store)
{
    std::string n = mainName(store);
    n.resize(n.size() - 7);
    return n;
}

std::string pathIn(const std::string &dir, const std::string &file)
{
    if (dir.empty()) return file;
    if (file.empty()) return dir;
    if (file.starts_with('/')) return file;
    return dir.ends_with('/') ? (dir + file) : (dir + '/' + file);
}

std::string sourcePath(const StoreGeneration &profile, Store store)
{
    switch (store) {
    case Store::Library: return profile.library(false).path();
    case Store::Playlists: return profile.playlists(false).path();
    case Store::History: return profile.history(false).path();
    case Store::State: return profile.settings(false).path();
    }
    std::abort();
}

[[noreturn]] void refuse(const std::string &store, const std::string &path, const std::string &reason)
{
    throw StartupStorage::Failure({{{store, path, reason, true}}, "legacy-source"});
}

[[noreturn]] void refuse(Store store, const std::string &path, const std::string &reason)
{
    refuse(name(store), path, reason);
}

class Fd {
public:
    explicit Fd(int fd = -1) : m_fd(fd) {}
    ~Fd() { if (m_fd >= 0) ::close(m_fd); }
    Fd(Fd &&other) noexcept : m_fd(std::exchange(other.m_fd, -1)) {}
    Fd &operator=(Fd &&other) noexcept
    {
        std::swap(m_fd, other.m_fd);
        return *this;
    }
    int get() const { return m_fd; }

private:
    int m_fd;
};

Fd exclusiveDirectoryLock(const std::string &path)
{
    const std::string encoded = path;
    Fd fd(::open(encoded.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.get() < 0 || ::flock(fd.get(), LOCK_EX | LOCK_NB) != 0)
        refuse("profile", path, "Cannot acquire the profile lease. Close Muzaiten and offline tools.");
    return fd;
}

bool exists(const std::string &path)
{
    struct stat info{};
    const std::string encoded = path;
    if (::lstat(encoded.c_str(), &info) == 0) return true;
    if (errno == ENOENT) return false;
    refuse("profile", path, "Cannot inspect the source path");
}

void checkCancel(const CaptureOptions &options)
{
    if (options.stopped && options.stopped())
        refuse("profile", {}, "Legacy source inspection cancelled");
}

class SourceFile {
public:
    SourceFile(Store store, std::string path, bool lockable)
        : m_store(store), m_path(std::move(path)),
          m_fd(::open(m_path.data(),
              (lockable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK))
    {
        if (m_fd.get() < 0 || ::fstat(m_fd.get(), &m_original) != 0 ||
            !S_ISREG(m_original.st_mode) || m_original.st_nlink != 1 || m_original.st_uid != ::geteuid())
            fail("Expected a regular, user-owned source file with a single link");
    }

    void lock(off_t first, off_t length) const
    {
        struct flock range{};
        range.l_type = F_WRLCK;
        range.l_whence = SEEK_SET;
        range.l_start = first;
        range.l_len = length;
        // Open-file-description locks conflict with SQLite's POSIX locks and
        // survive opening and closing another descriptor for the same inode.
        if (::fcntl(m_fd.get(), F_OFD_SETLK, &range) != 0)
            fail(errno == EAGAIN || errno == EACCES ? std::string(storeInUse) : "Cannot acquire the SQLite source lock");
    }

    void readAt(char *destination, std::ptrdiff_t length, std::int64_t offset) const
    {
        for (std::ptrdiff_t done = 0; done < length;) {
            const auto read = ::pread(m_fd.get(), destination + done, static_cast<size_t>(length - done), offset + done);
            if (read < 0 && errno == EINTR) continue;
            if (read <= 0) fail("Cannot read the complete source file");
            done += read;
        }
    }

    std::string header(std::ptrdiff_t length) const
    {
        std::string bytes(static_cast<std::size_t>(length), '\0');
        readAt(bytes.data(), length, 0);
        return bytes;
    }

    std::int64_t size() const { return m_original.st_size; }
    const struct stat &statInfo() const { return m_original; }
    std::uint64_t filesystemId() const { return muzaiten::fs_identity::filesystemIdForFd(m_fd.get()); }
    std::string identity() const
    {
        struct statfs sfs{};
        if (m_fd.get() >= 0 && ::fstatfs(m_fd.get(), &sfs) == 0) {
            const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[0]));
            const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[1]));
            if (const auto fsid = (hi << 32) | lo; fsid != 0) {
                return std::format("fsid:{:016x}:{}",
                    static_cast<unsigned long long>(fsid),
                    static_cast<unsigned long long>(m_original.st_ino));
            }
        }
        return std::format("{}:{}",
            static_cast<unsigned long long>(m_original.st_dev),
            static_cast<unsigned long long>(m_original.st_ino));
    }

    void checkUnchanged() const
    {
        const auto same = [this](const struct stat &info) {
            return info.st_dev == m_original.st_dev && info.st_ino == m_original.st_ino &&
                info.st_size == m_original.st_size && info.st_nlink == m_original.st_nlink &&
                info.st_mtim.tv_sec == m_original.st_mtim.tv_sec && info.st_mtim.tv_nsec == m_original.st_mtim.tv_nsec &&
                info.st_ctim.tv_sec == m_original.st_ctim.tv_sec && info.st_ctim.tv_nsec == m_original.st_ctim.tv_nsec;
        };
        struct stat current{}, entry{};
        const std::string encodedPath = m_path;
        if (::fstat(m_fd.get(), &current) != 0 || ::lstat(encodedPath.data(), &entry) != 0 ||
            !same(current) || !same(entry))
            fail("Source changed during inspection");
    }

    std::string copy(const std::string &to, const CaptureOptions &options, bool computeHash = true) const
    {
        if (!computeHash && !to.empty()) {
            const Fd dst(::open(to.data(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
            if (dst.get() < 0) fail("Cannot create the private copy");
#ifdef FICLONE
            if (::ioctl(dst.get(), FICLONE, m_fd.get()) == 0) {
                struct stat cloned{};
                if (::fstat(dst.get(), &cloned) == 0 && cloned.st_size == size()) return {};
                if (::ftruncate(dst.get(), 0) != 0) fail("Cannot reset the private copy");
            }
#endif
            std::string buffer(static_cast<std::size_t>(chunkBytes), '\0');
            for (std::int64_t offset = 0; offset < size();) {
                checkCancel(options);
                const auto count = std::min<std::int64_t>(static_cast<std::int64_t>(buffer.size()), size() - offset);
                readAt(buffer.data(), static_cast<std::ptrdiff_t>(count), offset);
                for (std::int64_t written = 0; written < count;) {
                    const auto out = ::write(dst.get(), buffer.data() + written, static_cast<size_t>(count - written));
                    if (out < 0 && errno == EINTR) continue;
                    if (out <= 0) fail(errno == ENOSPC || errno == EDQUOT ? std::string(spaceMissing) : "Cannot write the private copy");
                    written += out;
                }
                offset += count;
            }
            return {};
        }
        Fd output;
        if (!to.empty()) {
            output = Fd(::open(to.data(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
            if (output.get() < 0 || ::fchmod(output.get(), 0600) != 0)
                fail("Cannot create the private copy");
        }
        std::string buffer(static_cast<std::size_t>(chunkBytes), '\0');
        muzaiten::native::Sha256Hasher hash;
        for (std::int64_t offset = 0; offset < size();) {
            checkCancel(options);
            const auto count = std::min<std::int64_t>(static_cast<std::int64_t>(buffer.size()), size() - offset);
            readAt(buffer.data(), static_cast<std::ptrdiff_t>(count), offset);
            if (output.get() >= 0) {
                for (std::int64_t written = 0; written < count;) {
                    const auto out = ::write(output.get(), buffer.data() + written, static_cast<size_t>(count - written));
                    if (out < 0 && errno == EINTR) continue;
                    if (out <= 0) fail(errno == ENOSPC || errno == EDQUOT ? std::string(spaceMissing) : "Cannot write the private copy");
                    written += out;
                }
            }
            hash.update(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(buffer.data()), static_cast<size_t>(count)));
            offset += count;
            if (options.advanced) options.advanced(static_cast<std::uint64_t>(count));
        }
        return hash.finalizeHex();
    }

    [[noreturn]] void fail(const std::string &reason) const { refuse(m_store, m_path, reason); }

private:
    Store m_store;
    std::string m_path;
    Fd m_fd;
    struct stat m_original{};
};

void validateWal(const SourceFile &wal, const SourceFile &source, int pageSize, const CaptureOptions &options)
{
    using muzaiten::domain::detail::SqliteWalHeader;
    const std::string header = wal.header(SqliteWalHeader::size);
    const auto headerBytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(header.data()),
        static_cast<std::size_t>(header.size()));
    const auto parsed = SqliteWalHeader::parse(headerBytes);
    if (!parsed || parsed->pageSize != static_cast<std::uint32_t>(pageSize))
        source.fail("Invalid SQLite WAL header");
    auto checksum = parsed->checksum;

    // A reused WAL may retain frames from a previous salt. Within the
    // current salt, a complete frame with a bad checksum is ambiguous.
    std::string frame(static_cast<std::size_t>(24 + pageSize), '\0');
    const std::string_view salt(header.data() + 16, 8);
    const auto frameSize = static_cast<std::int64_t>(frame.size());
    for (std::int64_t offset = 32; frameSize <= wal.size() - offset; offset += frameSize) {
        checkCancel(options);
        wal.readAt(frame.data(), static_cast<std::ptrdiff_t>(frame.size()), offset);
        if (std::string_view(frame.data() + 8, 8) != salt) break;
        const auto frameBytes = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t *>(frame.data()),
            static_cast<std::size_t>(frame.size()));
        checksum.add(frameBytes.first(8));
        checksum.add(frameBytes.subspan(24));
        if (frame.size() < 24 || !muzaiten::native::readBe32(frameBytes.data()) || !checksum.matches(frame.data() + 16))
            source.fail("Invalid frame in the current SQLite WAL");
    }
}

struct LockedStore {
    LockedStore(Store kind, const std::string &source)
        : store(kind), path(source), main(kind, source, true)
    {
        main.lock(pendingByte, 512);
        main.checkUnchanged();
        if (main.size()) {
            const std::string header = main.header(100);
            if (!header.starts_with(std::string_view("SQLite format 3\0", 16)) ||
                (header[18] != 1 && header[18] != 2) || header[18] != header[19])
                main.fail("Invalid SQLite database header");
            walMode = header[18] == 2;
            pageSize = muzaiten::native::readBe16(header.data() + 16);
            if (pageSize == 1) pageSize = 65536;
            if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)))
                main.fail("Invalid SQLite page size");
        }
        walPresent = exists(path + "-wal");
        shmPresent = exists(path + "-shm");
        if ((!walMode && (walPresent || shmPresent)) || (shmPresent && !walPresent))
            main.fail("Inconsistent SQLite WAL companions");
        if (shmPresent) {
            shm.emplace(store, path + "-shm", true);
            shm->lock(shmLocks, 8);
        }
        if (walPresent) wal.emplace(store, path + "-wal", false);
        checkUnchanged();
    }

    void checkUnchanged() const
    {
        if (exists(path + "-journal"))
            main.fail("A rollback journal is present. Close SQLite cleanly before inspection.");
        if (exists(path + "-wal") != walPresent ||
            exists(path + "-shm") != shmPresent)
            main.fail("SQLite companions changed during inspection");
        main.checkUnchanged();
        if (wal) wal->checkUnchanged();
        if (shm) shm->checkUnchanged();
    }

    std::int64_t bytes(std::int64_t limit = maxCopyBytes) const
    {
        if (main.size() > limit || (wal && wal->size() > limit))
            main.fail("The source exceeds the private copy size limit");
        return main.size() + (wal ? wal->size() : 0);
    }

    muzaiten::native::Json copy(const std::string &destination, const CaptureOptions &options, bool computeHash = true) const
    {
        auto result = muzaiten::native::Json::object();
        const auto mainHash = main.copy(destination, options, computeHash);
        if (computeHash) result["main_sha256"] = mainHash;
        if (wal) {
            const auto walPath = destination + "-wal";
            const auto walHash = wal->copy(walPath, options, computeHash);
            if (computeHash) result["wal_sha256"] = walHash;
            if (wal->size()) validateWal(SourceFile(store, walPath, false), *wal, pageSize, options);
        }
        return result;
    }

    Store store;
    std::string path;
    SourceFile main;
    int pageSize = 0;
    bool walMode = false, walPresent = false, shmPresent = false;
    std::optional<SourceFile> wal, shm;
};

class Scratch {
public:
    Scratch(const std::string &parent, const std::string &purpose, std::int64_t bytes)
        : m_root(pathIn(parent, purpose)), m_path(pathIn(m_root, "cut"))
    {
        if (bytes > maxCopyBytes)
            fail("The source exceeds the private copy size limit");
        if (parent.empty() || !muzaiten::native::ensureDir(std::filesystem::path(parent)))
            fail("Cannot prepare the scratch parent directory");
        mkdirPrivate(m_root);
        m_lock = exclusiveDirectoryLock(m_root);
        removeCut();
        struct statvfs vfs{};
        const std::string rootNative = m_root;
        const bool spaceValid = ::statvfs(rootNative.c_str(), &vfs) == 0;
        const std::uint64_t availBytes = spaceValid
            ? static_cast<std::uint64_t>(vfs.f_bavail) * static_cast<std::uint64_t>(vfs.f_frsize)
            : 0;
        if (!spaceValid || availBytes < static_cast<std::uint64_t>(2 * bytes + freeReserve))
            fail(std::string(spaceMissing));
        mkdirPrivate(m_path);
        const std::string markerPath = pathIn(m_path, ownerMarker());
        const Fd marker(::open(markerPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (marker.get() < 0 || ::fchmod(marker.get(), 0600) != 0)
            fail("Cannot mark the private scratch cut as owned");
    }

    // Takes over what an earlier process left, for removal only.
    Scratch(const std::string &parent, const std::string &purpose)
        : m_root(pathIn(parent, purpose)), m_path(pathIn(m_root, "cut")), m_lock(exclusiveDirectoryLock(m_root))
    {
        removeCut();
    }

    ~Scratch()
    {
        try {
            removeCut();
        } catch (const StartupStorage::Failure &failure) {
            muzaiten::native::logWarn(failure.what());
        }
    }

    std::string path(Store store) const { return pathIn(m_path, mainName(store)); }

private:
    void mkdirPrivate(const std::string &path) const
    {
        const auto encoded = path;
        if (::mkdir(encoded.data(), 0700) != 0 && errno != EEXIST)
            fail("Cannot create private scratch space");
        struct stat info{};
        if (::lstat(encoded.data(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 077))
            fail("Scratch space must be a private directory owned by your user");
    }

    std::string ownerMarker() const
    {
        const auto encoded = m_path;
        struct stat info{};
        if (::lstat(encoded.data(), &info) != 0 ||
            !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & 077))
            fail("The scratch cut directory is unsafe");
        if (const auto fsid = muzaiten::fs_identity::filesystemIdForPath(encoded.data()); fsid != 0) {
            return std::format(".muzaiten-legacy-cut-v2-{:016x}-{}",
                static_cast<unsigned long long>(fsid),
                static_cast<unsigned long long>(info.st_ino));
        }
        return std::format(".muzaiten-legacy-cut-v1-{}-{}",
            static_cast<unsigned long long>(info.st_dev),
            static_cast<unsigned long long>(info.st_ino));
    }

    void removeCut() const
    {
        if (!exists(m_path)) return;
        const std::string encodedPath = m_path;
        const Fd cutFd(::open(encodedPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat dirInfo{};
        if (cutFd.get() < 0 || ::fstat(cutFd.get(), &dirInfo) != 0 ||
            !S_ISDIR(dirInfo.st_mode) || dirInfo.st_uid != ::geteuid() || (dirInfo.st_mode & 077))
            fail("The scratch cut directory is unsafe");
        const auto fsid = muzaiten::fs_identity::filesystemIdForFd(cutFd.get());
        const auto v2Marker = fsid != 0
            ? std::format(".muzaiten-legacy-cut-v2-{:016x}-{}",
                static_cast<unsigned long long>(fsid),
                static_cast<unsigned long long>(dirInfo.st_ino))
            : std::string();
        const auto v1Marker = std::format(".muzaiten-legacy-cut-v1-{}-{}",
            static_cast<unsigned long long>(dirInfo.st_dev),
            static_cast<unsigned long long>(dirInfo.st_ino));
        std::vector<std::string> entries;
        const int dupFd = ::fcntl(cutFd.get(), F_DUPFD_CLOEXEC, 3);
        if (dupFd < 0) fail("Cannot inspect the scratch cut directory");
        DIR *dirStream = ::fdopendir(dupFd);
        if (!dirStream) {
            ::close(dupFd);
            fail("Cannot inspect the scratch cut directory");
        }
        while (const dirent *ent = ::readdir(dirStream)) {
            const std::string_view name(ent->d_name);
            if (name == "." || name == "..") continue;
            entries.emplace_back(name);
        }
        ::closedir(dirStream);
        if (entries.empty()) return; // Process exit between mkdir and marker creation, or after final unlink.
        std::string marker;
        if (!v2Marker.empty() && (std::ranges::find(entries, v2Marker) != entries.end())) {
            marker = v2Marker;
        } else if ((std::ranges::find(entries, v1Marker) != entries.end())) {
            marker = v1Marker;
        } else if (muzaiten::fs_identity::isAnonymousDevice(static_cast<std::uint64_t>(dirInfo.st_dev))) {
            const std::string prefix = ".muzaiten-legacy-cut-v1-";
            const std::string suffix = std::format("-{}", static_cast<unsigned long long>(dirInfo.st_ino));
            std::vector<std::string> matched;
            for (const auto &entry : entries) {
                if (entry.size() <= prefix.size() + suffix.size()
                    || !entry.starts_with(prefix) || !entry.ends_with(suffix))
                    continue;
                const std::string devText = entry.substr(prefix.size(), entry.size() - prefix.size() - suffix.size());
                const auto devVal = muzaiten::fs_identity::parseDecimalU64(
                    std::string_view(devText.data(), static_cast<std::size_t>(devText.size())));
                if (devVal && muzaiten::fs_identity::isAnonymousDevice(*devVal))
                    matched.push_back(entry);
            }
            if (matched.size() == 1) marker = matched.front();
        }
        const auto markerEncoded = marker;
        struct stat info{};
        const auto removeOne = [&](const std::string &target) {
            const auto it = std::ranges::find(entries, target);
            if (it == entries.end()) return false;
            entries.erase(it);
            return true;
        };
        if (marker.empty() || !removeOne(marker)
            || ::fstatat(cutFd.get(), markerEncoded.data(), &info, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_size != 0 ||
            info.st_nlink != 1 || (info.st_mode & 07777) != 0600)
            fail("The existing scratch cut has no valid Muzaiten ownership marker");
        std::vector<std::string> known{"conversion.sqlite", "lineage.sqlite",
            "lineage.sqlite-journal", std::string(muzaiten::domain::legacySelectionStageName),
            "scrobble-delivery.sqlite", "scrobble-delivery.sqlite-wal",
            "scrobble-delivery.sqlite-shm", "scrobble-delivery.sqlite-journal"};
        for (Store store : stores) {
            for (const auto &suffix : {std::string(), std::string("-wal"), std::string("-shm"), std::string("-journal")})
                known.push_back(mainName(store) + suffix);
        }
        const auto isLegacyPlaybackStageName = [](const std::string &entry) {
            std::string_view stem(entry);
            if (stem.ends_with("-journal")) stem.remove_suffix(8);
            if (!stem.starts_with("playback.") || stem.size() != 15) return false;
            for (const char ch : stem.substr(9)) {
                const auto u = static_cast<unsigned char>(ch);
                if (!((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '-'))
                    return false;
            }
            return true;
        };
        const auto isOwnedCutFile = [&](const std::string &entry) {
            struct stat entryInfo{};
            const std::string name = entry;
            return ::fstatat(cutFd.get(), name.data(), &entryInfo, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(entryInfo.st_mode) && entryInfo.st_uid == ::geteuid() && entryInfo.st_nlink == 1 &&
                (entryInfo.st_mode & 07777) == 0600;
        };
        for (const auto &entry : entries)
            if ((!(std::ranges::find(known, entry) != known.end()) && !isLegacyPlaybackStageName(entry)) || !isOwnedCutFile(entry))
                fail("Unexpected files in the scratch cut directory");
        for (const auto &entry : entries) {
            const std::string name = entry;
            if (::unlinkat(cutFd.get(), name.data(), 0) != 0)
                fail("Cannot remove the private SQLite copy");
        }
        if (::unlinkat(cutFd.get(), markerEncoded.data(), 0) != 0 || ::rmdir(encodedPath.c_str()) != 0)
            fail("Cannot remove the scratch cut directory");
    }

    [[noreturn]] void fail(const std::string &message) const { refuse("scratch", m_root, message); }

    std::string m_root, m_path;
    Fd m_lock;
};

class ReadStore {
public:
    ReadStore(Store store, const std::string &source, const std::string &file, bool immutable,
              const CaptureOptions &options = {})
        : m_store(store), m_source(source), m_options(options)
    {
        sqlite3 *raw = nullptr;
        const std::string uri = muzaiten::native::fileUrlFromLocalPath(file) + (immutable ? "?immutable=1" : "");
        const int result = sqlite3_open_v2(uri.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, "unix");
        m_db.reset(raw);
        if (result != SQLITE_OK) fail("Cannot open SQLite for source inspection");
        sqlite3_db_config(raw, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
        sqlite3_db_config(raw, SQLITE_DBCONFIG_DQS_DML, 0, nullptr);
        if (options.stopped)
            sqlite3_progress_handler(raw, 1000, [](void *context) {
                const auto &self = *static_cast<ReadStore *>(context);
                return self.m_options.stopped() ? 1 : 0;
            }, this);
    }

    using Query = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

    Query prepare(const std::string &sql) const
    {
        sqlite3_stmt *raw = nullptr;
        const auto result = sqlite3_prepare_v3(m_db.get(), sql.data(), -1, SQLITE_PREPARE_NO_VTAB, &raw, nullptr);
        Query query(raw, sqlite3_finalize);
        if (result != SQLITE_OK) fail("Unrecognized database schema or unreadable SQLite contents");
        return query;
    }

    bool next(const Query &query) const
    {
        int result = sqlite3_step(query.get());
        if (result == SQLITE_ROW) return true;
        if (result != SQLITE_DONE) {
            checkCancel(m_options);
            fail("Cannot read the SQLite source contents");
        }
        return false;
    }

    bool object(const std::string &type, const std::string &table) const
    {
        return next(prepare("SELECT 1 FROM sqlite_master WHERE type='" + type + "' AND name='" + table + "'"));
    }

    void table(const std::string &name, const std::string &columns) const
    {
        if (!object("table", name)) fail(std::format("Unrecognized database schema. Expected table {}.", name));
        next(prepare("SELECT " + columns + " FROM main." + name + " LIMIT 0"));
    }

    void tableSchema(const std::string &name, const std::string &columns) const
    {
        if (!object("table", name)) fail(std::format("Unrecognized database schema. Expected table {}.", name));
        std::unordered_set<std::string> actual;
        const auto query = prepare("PRAGMA main.table_info(" + name + ")");
        while (next(query)) {
            const auto *column = reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 1));
            if (column != nullptr) {
                actual.insert(muzaiten::native::toLowerAscii(
                    std::string_view(column, static_cast<std::size_t>(sqlite3_column_bytes(query.get(), 1)))));
            }
        }
        for (const auto raw : muzaiten::native::split(columns, ',')) {
            const auto column = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(raw));
            if (!column.empty() && !actual.contains(column)) {
                fail("Unrecognized database schema or unreadable SQLite contents");
            }
        }
    }

    std::int64_t count(const std::string &sql) const
    {
        const auto query = prepare(sql);
        if (!next(query)) fail("Cannot count source rows");
        return sqlite3_column_int64(query.get(), 0);
    }

    void checkIntegrity() const
    {
        const auto query = prepare("PRAGMA quick_check");
        if (!next(query) || std::string_view(reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 0))) != "ok"
            || next(query))
            fail("The SQLite copy did not pass its quick integrity check");
    }

    int storedVersion(bool allowEmpty) const;
    int completeVersion() const;
    int version(bool allowEmpty, bool legacyStores = true) const;
    muzaiten::native::Json counts(int version) const;

    [[noreturn]] void fail(const std::string &reason) const { refuse(m_store, m_source, reason); }

private:
    Store m_store;
    std::string m_source;
    CaptureOptions m_options;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> m_db{nullptr, sqlite3_close_v2};
};

int ReadStore::storedVersion(bool allowEmpty) const
{
    if (allowEmpty && !next(prepare("SELECT 1 FROM sqlite_master LIMIT 1"))) return 0;
    const bool migrations = m_store == Store::Library || m_store == Store::Playlists;
    const auto versionTable = migrations ? "schema_migrations" : "meta";
    if (!object("table", versionTable)) fail("Missing schema version metadata");
    auto query = prepare(migrations ? "SELECT MAX(version) FROM schema_migrations"
                                    : "SELECT value FROM meta WHERE key='schemaVersion'");
    const bool row = next(query);
    const int type = row ? sqlite3_column_type(query.get(), 0) : SQLITE_NULL;
    const auto *text = row ? reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 0)) : nullptr;
    const std::string_view textView = (row && text != nullptr)
        ? std::string_view(text, static_cast<std::size_t>(sqlite3_column_bytes(query.get(), 0)))
        : std::string_view{};
    std::int64_t value = 0;
    bool valid = false;
    if (!textView.empty()) {
        const auto [ptr, ec] = std::from_chars(textView.data(), textView.data() + textView.size(), value);
        valid = (ec == std::errc{} && ptr == textView.data() + textView.size());
    }
    if (!valid || (type != SQLITE_TEXT && type != SQLITE_INTEGER) ||
        (migrations && type != SQLITE_INTEGER) || std::to_string(value) != textView || next(query))
        fail("Invalid schema version metadata");
    return static_cast<int>(std::clamp<std::int64_t>(value, 0, std::numeric_limits<int>::max()));
}

// The version of a store that holds every table its release created. The owner
// of an older schema creates missing tables again, empty, so a loss has to be
// seen before it opens the store.
int ReadStore::completeVersion() const
{
    if (!next(prepare("SELECT 1 FROM sqlite_master LIMIT 1"))) fail("The database is empty");
    const int stored = storedVersion(false);
    static constexpr std::tuple<Store, int, std::string_view> created[]{
        {Store::Library, 2, "tracks artists albums scan_roots user_track_ratings user_album_ratings app_settings"},
        {Store::Library, 3, "media_sources mpd_tracks"},
        {Store::Library, 5, "pending_track_rating_writes"},
        {Store::Library, 6, "track_metadata"},
        {Store::Library, 16, "track_genres user_track_flags genre_aliases radio_ignored_genres radio_weight_profiles"
                             " content_group_pins"},
        {Store::Playlists, 1, "playlists playlist_items"},
        {Store::History, 1, "listens"},
        {Store::History, 7, "play_events rating_events queue_removals radio_picks imported_listens playcount_baselines"},
        {Store::History, 8, "listen_deliveries"},
        {Store::State, 1, "settings"},
    };
    for (const auto &[store, since, tables] : created) {
        if (store != m_store || stored < since) continue;
        for (const auto name : muzaiten::native::split(tables, ' '))
            if (!object("table", std::string(name).c_str()))
                fail(std::format("The database is damaged. Its schema {} has a table {} that is missing", stored, name));
    }
    return stored;
}

int ReadStore::version(bool allowEmpty, bool legacyStores) const
{
    const int value = storedVersion(allowEmpty);
    if (allowEmpty && value == 0 && !next(prepare("SELECT 1 FROM sqlite_master LIMIT 1"))) return 0;
    if (m_store == Store::Library && value == 18)
        fail("Library schema 18 requires a preparatory release. Open a verified copy with Muzaiten 2026.10.11 and close it cleanly.");
    const bool supported = [&] {
        switch (m_store) {
        case Store::Library: return value == 19 || value == 20;
        case Store::Playlists: return value == 4 || value == 5;
        case Store::History: return value == 8 || value == 9;
        case Store::State: return value == 1;
        }
        return false;
    }();
    if (!supported) fail(std::format("Unsupported schema version {}", value));

    switch (m_store) {
    case Store::Library: {
        table("schema_migrations", "version, applied_at");
        static constexpr auto trackColumns =
            "id, path, title, artist_name, album_title, filename, duration_ms, codec, "
            "file_size, file_mtime, scanned_at, scan_error, rating_0_100, rating_source, "
            "missing, missing_since, musicbrainz_recording_id, metadata_scanned, album_id, "
            "album_artist_name, date, original_date, musicbrainz_release_id, musicbrainz_track_id, "
            "track_number, disc_number, sample_rate_hz, bitrate_kbps, channels, bit_depth";
        if (legacyStores) {
            table("tracks", trackColumns);
        } else {
            // Selected-generation preflight validates the runtime tracks table
            // using SQLite schema metadata without issuing a SELECT on tracks.
            tableSchema("tracks", trackColumns);
        }
        table("albums", "id, musicbrainz_release_group_id");
        table("track_genres", "track_id, genre, genre_folded");
        table("genre_aliases", "alias_folded, canonical_folded");
        table("radio_ignored_genres", "genre_folded");
        table("scan_roots", "id, path, name, scan_enabled, library_enabled, created_at, updated_at");
        table("track_metadata", "track_id, format, raw_size, data");
        table("user_track_ratings", "track_path, rating_0_100, updated_at");
        table("user_album_ratings", "album_artist_name, album_title, rating_0_100, updated_at");
        table("pending_track_rating_writes", "track_path, rating_0_100, status, last_error, updated_at");
        table("user_track_flags", "track_path, never_radio, no_learn, updated_at");
        table("app_settings", "key, value, updated_at");
        table("search_content_state", "singleton, database_id, revision");
        table("media_sources", "id, kind, name");
        table("mpd_tracks", "source_id, uri, title");
        if (value == 20) {
            table("mpd_import_batches", "batch");
            table("mpd_import_tracks", "batch, uri, title, payload_bytes");
            table("mpd_catalogues", "id, source, batch, music_directory, config_path");
            if (!object("view", "published_mpd_catalogue") || !object("view", "visible_mpd_tracks"))
                fail("Library schema 20 is missing its MPD publication views");
        } else if (object("table", "mpd_import_batches") || object("table", "mpd_import_tracks") ||
                   object("table", "mpd_catalogues") || object("view", "published_mpd_catalogue") ||
                   object("view", "visible_mpd_tracks")) {
            fail("Library schema 19 has schema 20 MPD objects");
        }
        break;
    }
    case Store::Playlists: {
        table("schema_migrations", "version, applied_at");
        table("playlists", "id, name, comment, created_at, updated_at");
        table("playlist_items", "id, playlist_id, ordinal, track_path, title_snapshot, artist_snapshot, album_snapshot, "
                                "duration_ms, added_at, modified_at, status, comment, query, candidates, external_id, source_text");
        bool scanMissing = false;
        const auto columns = prepare("PRAGMA main.table_xinfo(playlist_items)");
        while (next(columns)) {
            const auto *column = reinterpret_cast<const char *>(sqlite3_column_text(columns.get(), 1));
            if (std::string_view(column) == "scan_missing") scanMissing = true;
        }
        if (scanMissing != (value == 5)) fail("Playlist schema and scan-missing provenance disagree");
        break;
    }
    case Store::History: {
        table("meta", "key, value");
        table("listens", "id, listened_at, title, artist, album, path, duration_ms, track_json, "
                         "owed_lastfm, sent_lastfm, owed_listenbrainz, sent_listenbrainz");
        table("listen_deliveries", "listen_id, destination_id, sent");
        table("play_events", "id, started_at, ended_at, played_ms, duration_ms, completion, outcome, user_initiated, "
                             "source, shuffle_mode, track_path, mb_recording_id, previous_track_path, session_id, track_json");
        table("rating_events", "id, occurred_at, track_path, mb_recording_id, old_user_rating, old_effective_rating, "
                               "new_rating, source_surface, playing_track_path, playing_source, radio_active");
        table("queue_removals", "id, occurred_at, track_path, was_radio_pick, was_unheard, radio_active");
        table("radio_picks", "id, occurred_at, track_path, session_kind, exploration, weights_json, components_json, score");
        table("imported_listens", "id, source, listened_at, title, artist, album, mb_recording_id, matched_track_path");
        const auto field = [](const Query &statement, int index) {
            const auto *p = reinterpret_cast<const char *>(sqlite3_column_text(statement.get(), index));
            const int len = sqlite3_column_bytes(statement.get(), index);
            return (p != nullptr && len > 0) ? std::string(p, static_cast<std::size_t>(len)) : std::string{};
        };
        int providerColumns = 0;
        bool localId = false;
        const auto columns = prepare("PRAGMA main.table_xinfo(imported_listens)");
        while (next(columns)) {
            const auto key = field(columns, 1);
            if (key == "id") localId = muzaiten::native::toUpperAscii(field(columns, 2)) == "INTEGER" &&
                sqlite3_column_int(columns.get(), 5) == 1 && sqlite3_column_int(columns.get(), 6) == 0;
            const bool evidence = key == "provider_evidence";
            if (key != "provider_account" && key != "provider_row" && !evidence) continue;
            if (muzaiten::native::toUpperAscii(field(columns, 2)) != (evidence ? "BLOB" : "TEXT") ||
                sqlite3_column_int(columns.get(), 3) || sqlite3_column_int(columns.get(), 5) ||
                sqlite3_column_int(columns.get(), 6))
                fail("Imported History provider columns do not match the native shape");
            ++providerColumns;
        }
        const std::vector<std::string> localKey{"source", "listened_at", "artist", "title"};
        const std::vector<std::string> providerKey{"source", "provider_account", "provider_row"};
        bool hasLocalKey = false, hasProviderKey = false;
        const auto indexes = prepare("PRAGMA main.index_list(imported_listens)");
        while (next(indexes)) {
            if (!sqlite3_column_int(indexes.get(), 2)) continue;
            auto name = replaceAll(field(indexes, 1), "'", "''");
            const auto members = prepare("PRAGMA main.index_xinfo('" + name + "')");
            std::vector<std::string> key;
            while (next(members)) {
                if (!sqlite3_column_int(members.get(), 5)) continue;
                if (muzaiten::native::toUpperAscii(field(members, 4)) != "BINARY")
                    fail("Imported History has an incompatible identity collation");
                key.push_back(field(members, 2));
            }
            const bool partial = sqlite3_column_int(indexes.get(), 4) != 0;
            if (key == localKey && !hasLocalKey && partial == (value == 9)) hasLocalKey = true;
            else if (value == 9 && key == providerKey && !hasProviderKey && !partial) hasProviderKey = true;
            else
                fail("Imported History has an incompatible uniqueness constraint");
            if (partial) {
                const auto definition = prepare("SELECT sql FROM sqlite_master WHERE type='index' AND name='" + name + "'");
                if (!next(definition)) fail("Imported History is missing its provider index definition");
                auto sql = simplifyWhitespace(muzaiten::native::toLowerAscii(field(definition, 0)));
                const auto predicate = sql.find(" where ");
                if (predicate == std::string::npos) fail("Imported History is missing its provider index predicate");
                sql = replaceAll(replaceAll(replaceAll(sql.substr(predicate + 7), " ", ""), "(", ""), ")", "");
                if (sql != "provider_rowisnull")
                    fail("Imported History has an incompatible provider index predicate");
            }
        }
        if (!localId || providerColumns != (value == 9 ? 3 : 0) || !hasLocalKey || hasProviderKey != (value == 9))
            fail("Imported History does not match its schema version");
        if (value == 9) {
            const auto definition = prepare("SELECT sql FROM sqlite_master WHERE type='table' AND name='imported_listens'");
            if (!next(definition)) fail("Imported History is missing its table definition");
            const auto sql = replaceAll(simplifyWhitespace(muzaiten::native::toLowerAscii(field(definition, 0))), " ", "");
            if (!sql.contains(",check((provider_accountisnull)=(provider_rowisnull))"))
                fail("Imported History is missing paired provider nullability");
        }
        table("playcount_baselines", "source, artist, title, mb_recording_id, matched_track_path, count, synced_at");
        break;
    }
    case Store::State:
        table("meta", "key, value");
        table("settings", "key, value, updated_at");
        break;
    }
    return value;
}

muzaiten::native::Json ReadStore::counts(int version) const
{
    auto result = muzaiten::native::Json::object();
    const auto add = [&](const char *key, const char *sql) { result[key] = count(sql); };
    switch (m_store) {
    case Store::Library:
        add("local_tracks", "SELECT count(*) FROM tracks");
        add("missing_local_tracks", "SELECT count(*) FROM tracks WHERE missing=1");
        add("user_ratings", "SELECT count(*) FROM user_track_ratings");
        add("pending_rating_writes", "SELECT count(*) FROM pending_track_rating_writes");
        add("track_flags", "SELECT count(*) FROM user_track_flags");
        if (version == 20) {
            add("mpd_published_tracks", "SELECT count(*) FROM mpd_catalogues c JOIN mpd_import_tracks t ON t.batch=c.batch");
            add("mpd_unpublished_tracks", "SELECT count(*) FROM mpd_import_tracks t "
                                          "WHERE NOT EXISTS(SELECT 1 FROM mpd_catalogues c WHERE c.batch=t.batch)");
            add("mpd_legacy_fallback_tracks", "SELECT count(*) FROM mpd_tracks t WHERE NOT EXISTS("
               "SELECT 1 FROM media_sources s JOIN mpd_catalogues c ON c.source=s.name WHERE s.kind='mpd' AND s.id=t.source_id)");
        } else {
            add("mpd_legacy_fallback_tracks", "SELECT count(*) FROM mpd_tracks");
        }
        break;
    case Store::Playlists:
        add("playlists", "SELECT count(*) FROM playlists");
        add("occurrences", "SELECT count(*) FROM playlist_items");
        if (version == 5) {
            add("scan_marked_missing", "SELECT count(*) FROM playlist_items WHERE status='missing' AND scan_missing=1");
            add("missing_without_scan_mark", "SELECT count(*) FROM playlist_items WHERE status='missing' AND scan_missing=0");
        } else {
            add("missing_without_scan_mark", "SELECT count(*) FROM playlist_items WHERE status='missing'");
        }
        break;
    case Store::History:
        add("listens", "SELECT count(*) FROM listens");
        add("play_events", "SELECT count(*) FROM play_events");
        add("rating_events", "SELECT count(*) FROM rating_events");
        add("imported_listens", "SELECT count(*) FROM imported_listens");
        add("pending_deliveries", "SELECT count(*) FROM listen_deliveries WHERE sent=0");
        break;
    case Store::State:
        add("settings", "SELECT count(*) FROM settings");
        add("queue_settings", "SELECT count(*) FROM settings WHERE key IN ('queue.state','queue.cursor','queue.snapshots')");
        break;
    }
    return result;
}

// Opens the file with the class that owns its schema, which creates an empty
// store or migrates an older one, and closes it again.
void openWithOwner(Store store, const std::string &file, const std::string &source)
{
    // The library's settings mirror binds to the calling thread's event loop.
    muzaiten::native::EventLoop loop;
    const muzaiten::native::EventLoopScope scope(&loop);
    std::string error;
    switch (store) {
    case Store::Library: {
        Database library("legacy-copy-" + muzaiten::native::randomUuidV4());
        if (!library.open(file, false)) error = library.lastError();
        break;
    }
    case Store::Playlists: {
        PlaylistDatabase playlists("legacy-copy-" + muzaiten::native::randomUuidV4());
        if (!playlists.open(file)) error = playlists.lastError();
        break;
    }
    case Store::History: {
        const ListenHistoryStore history(file);
        if (!history.isOpen()) error = history.lastError();
        break;
    }
    case Store::State: {
        const auto settings = SettingsStore::openStorage(file);
        if (!settings.ready) error = settings.lastError;
        break;
    }
    }
    if (!error.empty()) refuse(store, source, "Cannot bring the older database to the current schema: " + error);
}

int oldestVersion(Store store)
{
    switch (store) {
    case Store::Library: return 19;
    case Store::Playlists: return 4;
    case Store::History: return 8;
    case Store::State: return 1;
    }
    std::abort();
}

void migrateCopy(Store store, const std::string &file, const std::string &source, const CaptureOptions &options)
{
    // Schemas the converter reads directly stay exactly as they were captured.
    if (ReadStore(store, source, file, false, options).completeVersion() >= oldestVersion(store)) return;
    openWithOwner(store, file, source);
    checkCancel(options);
}

void syncPath(Store store, const std::string &path, int flags)
{
    const Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | flags));
    if (fd.get() < 0 || ::fsync(fd.get()) != 0) refuse(store, path, "Cannot store the new empty database safely");
}

void checkAbsent(Store store, const std::string &path)
{
    for (const auto *suffix : {"-wal", "-shm", "-journal"})
        if (exists(path + suffix)) refuse(store, path, "The database is missing but its journal is present");
}

// Releases before library schema 6 kept the player's state in the library. The
// player reads it from the State database, which keeps any value it has.
void bringEarlyState(const std::string &library, const std::string &state)
{
    using namespace muzaiten::domain::detail;
    const muzaiten::domain::detail::Database destination(state, true);
    Query(destination, "ATTACH ?1 AS library", library).next();
    destination.exec("INSERT OR IGNORE INTO settings(key,value,updated_at) SELECT key,value,updated_at FROM library.app_settings"
        " WHERE key IN ('queue.state','playback.state') OR key GLOB 'mpd.*' OR key GLOB '*.view'"
        " OR key GLOB 'fileExplorer.*'; DETACH library");
}

// An empty store appears under its name complete or not at all.
void createEmpty(Store store, const std::string &path)
{
    checkAbsent(store, path);
    const auto directory = std::filesystem::path(path).parent_path().string();
    const auto staged = pathIn(directory, "." + mainName(store) + ".new");
    for (const auto *suffix : {"", "-wal", "-shm", "-journal"}) {
        const auto stale = staged + suffix;
        if (::unlink(stale.c_str()) != 0 && errno != ENOENT)
            refuse(store, stale, "Cannot clear an unfinished empty database");
    }
    openWithOwner(store, staged, path);
    // SQLite keeps the WAL when a failed checkpoint left the main file behind it.
    if (exists(staged + "-wal")) refuse(store, path, "Cannot complete the new empty database");
    if (::chmod(staged.c_str(), 0600) != 0) refuse(store, staged, "Cannot make the new empty database private");
    syncPath(store, staged, 0);
    if (::renameat2(AT_FDCWD, staged.c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE) != 0)
        refuse(store, path, "Cannot create the missing database");
    syncPath(store, directory, O_DIRECTORY);
}

struct OwnedProfile {
    Fd lease;
    std::unique_ptr<muzaiten::native::LockFile> instance;
};

OwnedProfile ownProfile(const StoreGeneration &generation, const CaptureOptions &options)
{
    const std::string stateDir = AppPaths::stateDir(generation.profile(), false);
    if (!exists(stateDir))
        refuse(Store::State, sourcePath(generation, Store::State), "The legacy source database is missing");
    const std::string instancePath = IpcSocket::lockPath(stateDir);
    OwnedProfile owned{exclusiveDirectoryLock(stateDir), nullptr};
    if (options.instanceOwned) return owned;
    if (exists(instancePath)) {
        struct stat info{};
        if (::lstat(instancePath.c_str(), &info) != 0 ||
            !S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_uid != ::geteuid())
            refuse("profile", instancePath, "The runtime ownership file is unsafe");
    }
    owned.instance = std::make_unique<muzaiten::native::LockFile>(std::filesystem::path(instancePath));
    owned.instance->setKernelOwnership();
    if (!owned.instance->tryLock())
        refuse("profile", instancePath, "Muzaiten or an offline owner holds the profile lock");
    return owned;
}

} // namespace

std::string_view storeName(Store store)
{
    switch (store) {
    case Store::Library: return "library";
    case Store::Playlists: return "playlists";
    case Store::History: return "history";
    case Store::State: return "state";
    }
    std::abort();
}

int newestVersion(Store store)
{
    switch (store) {
    case Store::Library: return Schema::currentVersion;
    case Store::Playlists: return PlaylistDatabase::currentSchemaVersion;
    case Store::History: return ListenHistoryStore::currentSchemaVersion;
    case Store::State: return SettingsStore::currentSchemaVersion;
    }
    std::abort();
}

std::vector<StoreSurvey> survey(const StoreGeneration &generation, const CaptureOptions &options)
{
    std::vector<StoreSurvey> result;
    for (Store store : stores) {
        const auto path = sourcePath(generation, store);
        result.push_back({store, path, exists(path)});
    }
    if (std::ranges::none_of(result, &StoreSurvey::present)) return result;
    std::optional<OwnedProfile> owned;
    if (exists(AppPaths::stateDir(generation.profile(), false)))
        owned = ownProfile(generation, options);
    for (auto &found : result) {
        checkCancel(options);
        if (!found.present) {
            checkAbsent(found.store, found.path);
            continue;
        }
        const LockedStore source(found.store, found.path);
        found.bytes = source.bytes();
        const auto read = [&](const std::string &file, bool immutable) {
            const ReadStore db(found.store, found.path, file, immutable, options);
            found.version = db.completeVersion();
            const auto tables = [&] {
                switch (found.store) {
                case Store::Library: return std::vector{"tracks", "tracks", "user_track_ratings"};
                case Store::Playlists: return std::vector{"playlist_items"};
                case Store::History: return std::vector{"listens", "imported_listens", "play_events", "rating_events"};
                case Store::State: return std::vector<const char *>{};
                }
                std::abort();
            }();
            for (const auto *table : tables)
                if (db.object("table", table)) found.rows += db.count(std::string("SELECT count(*) FROM ") + table);
            if (found.store == Store::History)
                found.deliveries = db.count(db.object("table", "listen_deliveries") ? "SELECT count(*) FROM listen_deliveries"
                    : "SELECT coalesce(sum(owed_lastfm)+sum(owed_listenbrainz),0) FROM listens");
            if (found.store != Store::Library) return;
            // Schemas before 5 have no switch for a folder.
            const auto folders = db.prepare(found.version < 5 ? "SELECT path FROM scan_roots ORDER BY id"
                : "SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY id");
            while (db.next(folders))
                if (const auto *folder = reinterpret_cast<const char *>(sqlite3_column_text(folders.get(), 0)))
                    found.folders.emplace_back(folder);
        };
        if (source.walPresent && source.wal->size()) {
            const Scratch scratch(options.scratchParent, "legacy-survey", source.bytes());
            source.copy(scratch.path(found.store), options, false);
            read(scratch.path(found.store), false);
        } else {
            read(found.path, true);
        }
        source.checkUnchanged();
    }
    return result;
}

void removeScratch(const std::string &scratchParent)
{
    const auto root = pathIn(scratchParent, captureScratch);
    if (!exists(root)) return;
    { const Scratch stale(scratchParent, captureScratch); }
    // An end before the marker was written leaves the cut empty.
    (void)::rmdir(pathIn(root, "cut").c_str());
    (void)::rmdir(root.c_str());
}

void inspectForStartup(Store store, const std::string &path, const std::string &scratchParent, bool legacyStores)
{
    LockedStore source(store, path);
    if (source.walPresent && source.wal->size()) {
        Scratch scratch(scratchParent, "legacy-startup", source.bytes());
        source.copy(scratch.path(store), {}, false);
        ReadStore(store, path, scratch.path(store), false).version(true, legacyStores);
    } else {
        ReadStore(store, path, path, true).version(true, legacyStores);
    }
    source.checkUnchanged();
}

struct Capture::Data {
    OwnedProfile owned;
    std::vector<LockedStore> locked;
    std::unique_ptr<Scratch> scratch;
    muzaiten::native::Json preview = muzaiten::native::Json::object();
    std::string originIdentity;
};

Capture::Capture() : m_data(std::make_unique<Data>()) {}
Capture::~Capture() = default;

std::string Capture::path(Store store) const { return m_data->scratch->path(store); }
const muzaiten::native::Json &Capture::preview() const { return m_data->preview; }
const std::string &Capture::originIdentity() const { return m_data->originIdentity; }
void Capture::recheck() const
{
    for (const auto &store : m_data->locked) store.checkUnchanged();
}

std::unique_ptr<Capture> capture(const StoreGeneration &generation, const CaptureOptions &options)
{
    checkCancel(options);
    if (options.createMissing) (void)AppPaths::stateDir(generation.profile(), true);
    auto owned = ownProfile(generation, options);

    std::vector<LockedStore> locked;
    locked.reserve(stores.size());
    std::int64_t bytes = 0;
    for (Store store : stores) {
        const auto path = sourcePath(generation, store);
        if (!exists(path)) {
            if (!options.createMissing) refuse(store, path, "The legacy source database is missing");
            createEmpty(store, path);
        }
        locked.emplace_back(store, path);
        bytes += locked.back().bytes();
    }
    for (const auto &store : locked) store.checkUnchanged();

    const std::string parent = options.scratchParent.empty()
        ? generation.profile().cache
        : options.scratchParent;
    const auto scratchPath = StorePaths::resolvedPath(pathIn(parent, captureScratch));
    for (const auto &dir : {generation.profile().state, generation.profile().data}) {
        if (options.scratchInProfile) continue;
        const auto sourceDir = StorePaths::resolvedPath(dir);
        if (StorePaths::within(scratchPath, sourceDir) || StorePaths::within(sourceDir, scratchPath))
            refuse("scratch", parent, "Choose scratch space outside the source data and state directories");
    }
    auto cut = std::unique_ptr<Capture>(new Capture);
    cut->m_data->scratch = std::make_unique<Scratch>(parent, captureScratch, bytes);
    auto copies = muzaiten::native::Json::object();
    muzaiten::native::Sha256Hasher digest;
    muzaiten::native::Sha256Hasher identity;
    for (const auto &store : locked) {
        const auto hashes = store.copy(cut->path(store.store), options);
        const std::string storePathUtf8 = store.path;
        identity.update(std::string_view(storePathUtf8.data(), static_cast<size_t>(storePathUtf8.size())));
        identity.update(std::string_view("\0", 1));
        const std::string mainId = store.main.identity();
        identity.update(std::string_view(mainId.data(), static_cast<size_t>(mainId.size())));
        identity.update(std::string_view("\0", 1));
        for (const char *key : {"main_sha256", "wal_sha256"}) {
            const std::string h = muzaiten::native::getString(hashes, key, std::string(64, '-'));
            digest.update(h);
        }
        copies[name(store.store)] = hashes;
    }
    for (const auto &store : locked) store.checkUnchanged();
    if (options.retainOwners) {
        cut->m_data->owned = std::move(owned);
        cut->m_data->locked = std::move(locked);
    } else locked.clear();

    auto versions = muzaiten::native::Json::object();
    auto counts = muzaiten::native::Json::object();
    bool early = false;
    for (Store store : stores) {
        checkCancel(options);
        if (options.migrateCopies) {
            early = early || (store == Store::Library && ReadStore(store, sourcePath(generation, store), cut->path(store),
                false, options).storedVersion(false) < firstLibraryBesideState);
            migrateCopy(store, cut->path(store), sourcePath(generation, store), options);
            if (store == Store::State && early) bringEarlyState(cut->path(Store::Library), cut->path(store));
        }
        ReadStore db(store, sourcePath(generation, store), cut->path(store), false, options);
        const auto version = db.version(false);
        db.checkIntegrity();
        const std::string storeKey = name(store);
        versions[storeKey] = version;
        counts[storeKey] = db.counts(version);
    }
    checkCancel(options);
    cut->m_data->originIdentity = identity.finalizeHex();
    cut->m_data->preview = muzaiten::native::Json{
        {"schema", "muzaiten-legacy-source/1"},
        {"ok", true},
        {"copy_bytes", bytes},
        {"source_digest", digest.finalizeHex()},
        {"stores", std::move(versions)},
        {"rows", std::move(counts)},
        {"copies", std::move(copies)},
        {"mpd", "Rebuildable catalogue. Unpublished rows are counted separately from published rows."},
    };
    return cut;
}

void withPairSeal(const std::string &core, const std::string &history, const CaptureOptions &options,
    const std::function<void(const std::string &)> &use)
{
    const LockedStore coreStore(Store::Library, core);
    const LockedStore historyStore(Store::History, history);
    if (coreStore.bytes(maxPairBytes) + historyStore.bytes(maxPairBytes) > maxPairBytes)
        refuse("prepared", core, "The prepared pair exceeds the sealing size limit");
    muzaiten::native::Sha256Hasher hash;
    for (const auto *held : {&coreStore, &historyStore}) {
        const std::string mainHash = held->main.copy({}, options);
        hash.update(std::string_view(mainHash.data(), static_cast<size_t>(mainHash.size())));
        const std::string walHash = held->wal && held->wal->size() ? held->wal->copy({}, options) : std::string(64, '-');
        hash.update(std::string_view(walHash.data(), static_cast<size_t>(walHash.size())));
        const auto witness = SourceFile(held->store, held->path + ".accepted", false);
        if (witness.size() > 4096) witness.fail("Invalid prepared write witness");
        const std::string witnessHash = witness.copy({}, options);
        hash.update(std::string_view(witnessHash.data(), static_cast<size_t>(witnessHash.size())));
        held->checkUnchanged();
        witness.checkUnchanged();
    }
    use(hash.finalizeHex());
}

namespace {

constexpr std::ptrdiff_t scrobbleCacheMaxBytes = 4 * 1024 * 1024;

muzaiten::native::Json statWitnessJson(const SourceFile &file)
{
    const auto &info = file.statInfo();
    const auto dev = static_cast<std::uint64_t>(info.st_dev);
    const auto fsid = muzaiten::fs_identity::isAnonymousDevice(dev) ? file.filesystemId() : 0;
    const auto volume = muzaiten::fs_identity::stableVolumeToken(dev, fsid);
    return muzaiten::native::Json{
        {"dev", volume},
        {"ino", std::to_string(static_cast<unsigned long long>(info.st_ino))},
        {"size", std::to_string(static_cast<long long>(info.st_size))},
        {"mtime_sec", std::to_string(static_cast<long long>(info.st_mtim.tv_sec))},
        {"mtime_nsec", std::to_string(static_cast<long long>(info.st_mtim.tv_nsec))},
        {"ctime_sec", std::to_string(static_cast<long long>(info.st_ctim.tv_sec))},
        {"ctime_nsec", std::to_string(static_cast<long long>(info.st_ctim.tv_nsec))},
    };
}

bool statWitnessJsonMatches(const muzaiten::native::Json &stored, const muzaiten::native::Json &expected)
{
    if (!stored.is_object() || !expected.is_object()) return false;
    if (stored == expected) return true;
    if (stored.size() != expected.size()) return false;
    for (const char *key : {"ino", "size", "mtime_sec", "mtime_nsec", "ctime_sec", "ctime_nsec"}) {
        const auto *sv = muzaiten::native::findField(stored, key);
        const auto *ev = muzaiten::native::findField(expected, key);
        if (!sv || !ev || *sv != *ev) return false;
    }
    const std::string storedDev = muzaiten::native::getString(stored, "dev");
    const std::string expectedDev = muzaiten::native::getString(expected, "dev");
    if (muzaiten::fs_identity::deviceStringsMatchPersisted(storedDev, expectedDev)) return true;
    // Accept pre-upgrade anonymous decimal st_dev cached before fsid tokens were written.
    if (muzaiten::fs_identity::parseFsidToken(expectedDev)) {
        const auto parsedStored = muzaiten::fs_identity::parseDecimalU64(storedDev);
        return parsedStored.has_value() && muzaiten::fs_identity::isAnonymousDevice(*parsedStored);
    }
    return false;
}

bool scrobbleWitnessMatches(const muzaiten::native::Json &stored, const muzaiten::native::Json &expected)
{
    namespace nj = muzaiten::native;
    if (!stored.is_object() || !expected.is_object()) return false;
    if (stored == expected) return true;
    if (stored.size() != expected.size()) return false;
    const auto *sLib = nj::findField(stored, "library");
    const auto *eLib = nj::findField(expected, "library");
    if (!sLib || !eLib || *sLib != *eLib) return false;
    const auto *sWalPres = nj::findField(stored, "wal_present");
    const auto *eWalPres = nj::findField(expected, "wal_present");
    if (!sWalPres || !eWalPres || *sWalPres != *eWalPres) return false;
    if (!statWitnessJsonMatches(nj::getObjectOrEmpty(stored, "main"),
                                nj::getObjectOrEmpty(expected, "main")))
        return false;
    const bool hasWal = nj::hasField(expected, "wal");
    if (nj::hasField(stored, "wal") != hasWal) return false;
    if (hasWal && !statWitnessJsonMatches(nj::getObjectOrEmpty(stored, "wal"),
                                          nj::getObjectOrEmpty(expected, "wal")))
        return false;
    return true;
}

muzaiten::native::Json scrobbleSourceWitness(const std::string &library, const LockedStore &source)
{
    std::error_code ec;
    std::string absLib = std::filesystem::absolute(std::filesystem::path(library), ec).lexically_normal().string();
    while (absLib.size() > 1 && absLib.back() == '/') absLib.pop_back();
    muzaiten::native::Json witness{
        {"library", absLib},
        {"main", statWitnessJson(source.main)},
        {"wal_present", source.walPresent},
    };
    if (source.wal) witness["wal"] = statWitnessJson(*source.wal);
    return witness;
}

std::optional<std::unordered_map<std::string, std::string>> readScrobbleSettingsCache(const std::string &cachePath, const muzaiten::native::Json *expectedWitness)
{
    namespace nj = muzaiten::native;
    if (cachePath.empty()) return std::nullopt;
    const auto encoded = cachePath;
    const Fd fd(::open(encoded.data(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (fd.get() < 0) return std::nullopt;
    struct stat info{};
    if (::fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid()
        || info.st_nlink != 1 || (info.st_mode & 077) != 0
        || info.st_size <= 0 || info.st_size > scrobbleCacheMaxBytes)
        return std::nullopt;
    std::string bytes(static_cast<std::size_t>(info.st_size), '\0');
    for (std::size_t done = 0; done < bytes.size();) {
        const auto got = ::read(fd.get(), bytes.data() + done, bytes.size() - done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return std::nullopt;
        done += static_cast<std::size_t>(got);
    }
    char extra = 0;
    if (::read(fd.get(), &extra, 1) != 0) return std::nullopt;
    const auto parsedRoot = nj::parseJsonObject(bytes);
    if (!parsedRoot) return std::nullopt;
    const auto &root = *parsedRoot;
    if (nj::getInt(root, "version", 0) != 1) return std::nullopt;
    if (expectedWitness && !scrobbleWitnessMatches(nj::getObjectOrEmpty(root, "witness"), *expectedWitness)) return std::nullopt;
    const auto *settingsVal = nj::findField(root, "settings");
    if (!settingsVal || !settingsVal->is_object()) return std::nullopt;
    std::unordered_map<std::string, std::string> result;
    std::ptrdiff_t remaining = scrobbleCacheMaxBytes;
    for (auto it = settingsVal->begin(); it != settingsVal->end(); ++it) {
        if (!it.value().is_string()) return std::nullopt;
        const auto &valStr = it.value().get_ref<const std::string &>();
        const auto keyBytes = static_cast<std::ptrdiff_t>(it.key().size());
        const auto valueBytes = static_cast<std::ptrdiff_t>(valStr.size());
        if (keyBytes > 512 || valueBytes > 16 * 1024 || keyBytes + valueBytes > remaining) return std::nullopt;
        remaining -= keyBytes + valueBytes;
        result.insert_or_assign(it.key(), valStr);
    }
    return result;
}

void writeScrobbleSettingsCache(const std::string &cachePath, const muzaiten::native::Json &witness, const std::unordered_map<std::string, std::string> &settings)
{
    if (cachePath.empty()) return;
    std::error_code ec;
    const std::filesystem::path targetFs = std::filesystem::absolute(std::filesystem::path(cachePath), ec).lexically_normal();
    const std::string dirPath = targetFs.parent_path().string();
    const Fd dirFd(::open(dirPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat dirInfo{};
    if (dirFd.get() < 0 || ::fstat(dirFd.get(), &dirInfo) != 0 || !S_ISDIR(dirInfo.st_mode)
        || dirInfo.st_uid != ::geteuid() || (dirInfo.st_mode & 077) != 0)
        return;

    auto settingsObj = muzaiten::native::Json::object();
    for (const auto &[k, v] : settings)
        settingsObj[k] = v;
    const muzaiten::native::Json payload{
        {"version", 1},
        {"witness", witness},
        {"settings", std::move(settingsObj)},
    };
    const std::string bytes = muzaiten::native::dumpJson(payload);
    if (static_cast<std::ptrdiff_t>(bytes.size()) > scrobbleCacheMaxBytes) return;

    const std::string baseName = targetFs.filename().string();
    const std::string tempName = baseName + ".tmp." + muzaiten::native::randomHex(16);
    Fd tempFd(::openat(dirFd.get(), tempName.data(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (tempFd.get() < 0) return;
    bool ok = ::fchmod(tempFd.get(), 0600) == 0;
    for (std::size_t written = 0; ok && written < bytes.size();) {
        const auto out = ::write(tempFd.get(), bytes.data() + written, bytes.size() - written);
        if (out < 0 && errno == EINTR) continue;
        if (out <= 0) ok = false;
        else written += static_cast<std::size_t>(out);
    }
    if (ok) ok = ::fsync(tempFd.get()) == 0;
    tempFd = Fd();
    if (!ok || ::renameat(dirFd.get(), tempName.data(), dirFd.get(), baseName.data()) != 0) {
        ::unlinkat(dirFd.get(), tempName.data(), 0);
        return;
    }
    (void)::fsync(dirFd.get());
}

} // namespace

std::unordered_map<std::string, std::string> readOriginalScrobbleSettings(const std::string &library, const std::string &scratchParent,
    const std::string &cachePath)
{
    const LockedStore source(Store::Library, library);
    const auto witness = cachePath.empty() ? muzaiten::native::Json::object() : scrobbleSourceWitness(library, source);
    if (!cachePath.empty()) {
        if (auto cached = readScrobbleSettingsCache(cachePath, &witness)) {
            source.checkUnchanged();
            return std::move(*cached);
        }
    }
    const bool hasWal = source.wal && source.wal->size();
    std::unique_ptr<Scratch> scratch;
    auto path = library;
    if (hasWal) {
        scratch = std::make_unique<Scratch>(scratchParent, "legacy-scrobble-settings", source.bytes());
        path = scratch->path(Store::Library);
        source.copy(path, {}, false);
    }
    ReadStore db(Store::Library, library, path, !hasWal);
    db.table("app_settings", "key,value");
    const auto rows = db.prepare("SELECT key,value FROM app_settings WHERE key IN ("
        "'lastfm.sessionKey','lastfm.username','lastfm.apiKey','lastfm.sharedSecret','listenbrainz.token')"
        " OR key GLOB 'scrobble.destination.*.token'");
    std::unordered_map<std::string, std::string> result;
    std::ptrdiff_t remaining = scrobbleCacheMaxBytes;
    while (db.next(rows)) {
        const auto keyBytes = sqlite3_column_bytes(rows.get(), 0);
        const auto valueBytes = sqlite3_column_bytes(rows.get(), 1);
        if (keyBytes > 512 || valueBytes > 16 * 1024 || keyBytes + valueBytes > remaining)
            db.fail("The original scrobbler settings exceed their private read limit");
        remaining -= keyBytes + valueBytes;
        const auto text = [&](int column, int length) {
            const auto *p = reinterpret_cast<const char *>(sqlite3_column_text(rows.get(), column));
            return (p != nullptr && length > 0) ? std::string(p, static_cast<std::size_t>(length)) : std::string{};
        };
        result.insert_or_assign(text(0, keyBytes), text(1, valueBytes));
    }
    source.checkUnchanged();
    if (!cachePath.empty()) writeScrobbleSettingsCache(cachePath, witness, result);
    return result;
}

bool Capture::keepScrobbleSettings(const std::string &scratchParent, const std::string &cachePath) const
{
    const auto settings = readOriginalScrobbleSettings(path(Store::Library), scratchParent);
    const auto library = std::ranges::find(m_data->locked, Store::Library, &LockedStore::store);
    if (library == m_data->locked.end()) return false;
    const auto witness = scrobbleSourceWitness(library->path, *library);
    writeScrobbleSettingsCache(cachePath, witness, settings);
    return readScrobbleSettingsCache(cachePath, &witness) == settings;
}

std::unordered_map<std::string, std::string> readSettledScrobbleSettings(const std::string &library,
    const std::string &scratchParent, const std::string &cachePath)
{
    if (auto kept = readScrobbleSettingsCache(cachePath, nullptr)) return std::move(*kept);
    try {
        return readOriginalScrobbleSettings(library, scratchParent, cachePath);
    } catch (const StartupStorage::Failure &failure) {
        muzaiten::native::logWarn("The scrobbler sign-ins kept from the old library are unavailable: "
            + std::string(failure.what()));
        return {};
    }
}

void settleAdoption(const StoreGeneration &generation)
{
    const auto &home = generation.profile();
    if (!generation.legacyBridge()
        || StoreGeneration::legacyAdoption(home) != StoreGeneration::LegacyAdoption::Active) return;
    if (const auto runtime = generation.legacyContinuityProfile()) {
        const auto library = pathIn(home.data, mainName(Store::Library));
        const auto kept = pathIn(runtime->state, muzaiten::domain::legacyScrobbleSettingsName);
        (void)readOriginalScrobbleSettings(library, runtime->cache, kept);
        const auto witness = scrobbleSourceWitness(library, LockedStore(Store::Library, library));
        if (!readScrobbleSettingsCache(kept, &witness))
            throw StoreGeneration::Refusal(kept, "The original library's scrobbler sign-ins cannot be kept");
    }
    (void)StoreGeneration::settleLegacyAdoption(home);
}

bool keepsScrobbleSettings(const StoreGeneration &generation)
{
    const auto runtime = generation.legacyContinuityProfile();
    const auto library = pathIn(generation.profile().data, mainName(Store::Library));
    std::error_code ec;
    if (!runtime || !std::filesystem::exists(library, ec)) return true;
    const auto kept = readScrobbleSettingsCache(pathIn(runtime->state, muzaiten::domain::legacyScrobbleSettingsName), nullptr);
    try {
        return kept && *kept == readOriginalScrobbleSettings(library, runtime->cache);
    } catch (const StartupStorage::Failure &) {
        return false;
    }
}

std::string changedSinceAdoption(const StoreGeneration &generation, const Capture &source)
{
    namespace nj = muzaiten::native;
    const auto receipt = muzaiten::native::readFileText(
        std::filesystem::path(generation.profile().data) / "generations" / muzaiten::domain::legacyAdoptionName);
    if (!receipt) return {};
    const auto adoption = nj::parseJsonObject(*receipt);
    if (!adoption) return {};
    const auto reviewed = nj::getObjectOrEmpty(
        nj::getObjectOrEmpty(nj::getObjectOrEmpty(*adoption, "preview"), "source"), "copies");
    const auto current = nj::getObjectOrEmpty(source.preview(), "copies");
    std::string changed;
    for (const auto store : stores)
        if (nj::getObjectOrEmpty(reviewed, name(store)) != nj::getObjectOrEmpty(current, name(store)))
            changed += (changed.empty() ? "" : ", ") + mainName(store);
    return changed;
}

} // namespace LegacySource
