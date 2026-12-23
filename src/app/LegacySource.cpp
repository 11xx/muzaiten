#include "app/LegacySource.h"

#include "app/StoreGeneration.h"
#include "core/FileIdentity.h"
#include "runtime/JsonQt.h"
#include "domain/LegacyPreparation.h"
#include "domain/SqliteWalHeader.h"
#include "ipc/IpcSocket.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"

#include <QSet>
#include "native/BinaryStream.h"
#include "native/Log.h"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <utility>
#include <vector>
#ifdef __linux__
#include <linux/fs.h>
#endif

namespace LegacySource {
namespace {

constexpr off_t pendingByte = 0x40000000;
constexpr off_t shmLocks = 120;
constexpr qint64 maxCopyBytes = 16LL * 1024 * 1024 * 1024;
constexpr qint64 freeReserve = 64LL * 1024 * 1024;
constexpr qsizetype chunkBytes = 256 * 1024;
constexpr std::array stores{Store::Library, Store::Playlists, Store::History, Store::State};

QString mainName(Store store)
{
    switch (store) {
    case Store::Library: return QStringLiteral("library.sqlite");
    case Store::Playlists: return QStringLiteral("playlists.sqlite");
    case Store::History: return QStringLiteral("history.sqlite");
    case Store::State: return QStringLiteral("state.sqlite");
    }
    qFatal("Unknown legacy store");
}

QString name(Store store)
{
    return mainName(store).chopped(7);
}

QString pathIn(const QString &dir, const QString &file)
{
    if (dir.isEmpty()) return file;
    if (file.isEmpty()) return dir;
    if (file.startsWith(QLatin1Char('/'))) return file;
    return dir.endsWith(QLatin1Char('/')) ? (dir + file) : (dir + QLatin1Char('/') + file);
}

QString sourcePath(const StoreGeneration &profile, Store store)
{
    switch (store) {
    case Store::Library: return QString::fromStdString(profile.library(false).path());
    case Store::Playlists: return QString::fromStdString(profile.playlists(false).path());
    case Store::History: return QString::fromStdString(profile.history(false).path());
    case Store::State: return QString::fromStdString(profile.settings(false).path());
    }
    qFatal("Unknown legacy store");
}

[[noreturn]] void refuse(const QString &store, const QString &path, const QString &reason)
{
    throw StartupStorage::Failure({{{store, path, reason, true}}, QStringLiteral("legacy-source")});
}

[[noreturn]] void refuse(Store store, const QString &path, const QString &reason)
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

Fd exclusiveDirectoryLock(const QString &path)
{
    const std::string encoded = path.toStdString();
    Fd fd(::open(encoded.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (fd.get() < 0 || ::flock(fd.get(), LOCK_EX | LOCK_NB) != 0)
        refuse(QStringLiteral("profile"), path, QStringLiteral("Cannot acquire the profile lease. Close Muzaiten and offline tools."));
    return fd;
}

bool exists(const QString &path)
{
    struct stat info{};
    const std::string encoded = path.toStdString();
    if (::lstat(encoded.c_str(), &info) == 0) return true;
    if (errno == ENOENT) return false;
    refuse(QStringLiteral("profile"), path, QStringLiteral("Cannot inspect the source path"));
}

void checkCancel(const CaptureOptions &options)
{
    if (options.stopped && options.stopped())
        refuse(QStringLiteral("profile"), {}, QStringLiteral("Legacy source inspection cancelled"));
}

class SourceFile {
public:
    SourceFile(Store store, QString path, bool lockable)
        : m_store(store), m_path(std::move(path)),
          m_fd(::open(m_path.toUtf8().constData(),
              (lockable ? O_RDWR : O_RDONLY) | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK))
    {
        if (m_fd.get() < 0 || ::fstat(m_fd.get(), &m_original) != 0 ||
            !S_ISREG(m_original.st_mode) || m_original.st_nlink != 1 || m_original.st_uid != ::geteuid())
            fail(QStringLiteral("Expected a regular, user-owned source file with a single link"));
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
            fail(errno == EAGAIN || errno == EACCES ? QStringLiteral("An active SQLite connection owns the source")
                                                  : QStringLiteral("Cannot acquire the SQLite source lock"));
    }

    void readAt(char *destination, qsizetype length, qint64 offset) const
    {
        for (qsizetype done = 0; done < length;) {
            const auto read = ::pread(m_fd.get(), destination + done, static_cast<size_t>(length - done), offset + done);
            if (read < 0 && errno == EINTR) continue;
            if (read <= 0) fail(QStringLiteral("Cannot read the complete source file"));
            done += read;
        }
    }

    QByteArray header(qsizetype length) const
    {
        QByteArray bytes(length, Qt::Uninitialized);
        readAt(bytes.data(), length, 0);
        return bytes;
    }

    qint64 size() const { return m_original.st_size; }
    const struct stat &statInfo() const { return m_original; }
    std::uint64_t filesystemId() const { return muzaiten::fs_identity::filesystemIdForFd(m_fd.get()); }
    QByteArray identity() const
    {
        struct statfs sfs{};
        if (m_fd.get() >= 0 && ::fstatfs(m_fd.get(), &sfs) == 0) {
            const auto hi = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[0]));
            const auto lo = static_cast<std::uint64_t>(static_cast<std::uint32_t>(sfs.f_fsid.__val[1]));
            if (const auto fsid = (hi << 32) | lo; fsid != 0) {
                return QByteArrayLiteral("fsid:")
                    + QByteArray::number(qulonglong(fsid), 16).rightJustified(16, '0')
                    + ':' + QByteArray::number(qulonglong(m_original.st_ino));
            }
        }
        return QByteArray::number(qulonglong(m_original.st_dev)) + ':' +
               QByteArray::number(qulonglong(m_original.st_ino));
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
        const QByteArray encodedPath = m_path.toUtf8();
        if (::fstat(m_fd.get(), &current) != 0 || ::lstat(encodedPath.constData(), &entry) != 0 ||
            !same(current) || !same(entry))
            fail(QStringLiteral("Source changed during inspection"));
    }

    QByteArray copy(const QString &to, const CaptureOptions &options, bool computeHash = true) const
    {
        if (!computeHash && !to.isEmpty()) {
            const Fd dst(::open(to.toUtf8().constData(),
                O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
            if (dst.get() < 0) fail(QStringLiteral("Cannot create the private copy"));
#ifdef FICLONE
            if (::ioctl(dst.get(), FICLONE, m_fd.get()) == 0) {
                struct stat cloned{};
                if (::fstat(dst.get(), &cloned) == 0 && cloned.st_size == size()) return {};
                if (::ftruncate(dst.get(), 0) != 0) fail(QStringLiteral("Cannot reset the private copy"));
            }
#endif
            QByteArray buffer(chunkBytes, Qt::Uninitialized);
            for (qint64 offset = 0; offset < size();) {
                checkCancel(options);
                const auto count = std::min<qint64>(buffer.size(), size() - offset);
                readAt(buffer.data(), count, offset);
                for (qint64 written = 0; written < count;) {
                    const auto out = ::write(dst.get(), buffer.constData() + written, static_cast<size_t>(count - written));
                    if (out < 0 && errno == EINTR) continue;
                    if (out <= 0) fail(QStringLiteral("Cannot write the private copy"));
                    written += out;
                }
                offset += count;
            }
            return {};
        }
        Fd output;
        if (!to.isEmpty()) {
            output = Fd(::open(to.toUtf8().constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
            if (output.get() < 0 || ::fchmod(output.get(), 0600) != 0)
                fail(QStringLiteral("Cannot create the private copy"));
        }
        QByteArray buffer(chunkBytes, Qt::Uninitialized);
        muzaiten::native::Sha256Hasher hash;
        for (qint64 offset = 0; offset < size();) {
            checkCancel(options);
            const auto count = std::min<qint64>(buffer.size(), size() - offset);
            readAt(buffer.data(), count, offset);
            if (output.get() >= 0) {
                for (qint64 written = 0; written < count;) {
                    const auto out = ::write(output.get(), buffer.constData() + written, static_cast<size_t>(count - written));
                    if (out < 0 && errno == EINTR) continue;
                    if (out <= 0) fail(QStringLiteral("Cannot write the private copy"));
                    written += out;
                }
            }
            hash.update(std::span<const uint8_t>(reinterpret_cast<const uint8_t *>(buffer.constData()), static_cast<size_t>(count)));
            offset += count;
        }
        return QByteArray::fromStdString(hash.finalizeHex());
    }

    [[noreturn]] void fail(const QString &reason) const { refuse(m_store, m_path, reason); }

private:
    Store m_store;
    QString m_path;
    Fd m_fd;
    struct stat m_original{};
};

void validateWal(const SourceFile &wal, const SourceFile &source, int pageSize, const CaptureOptions &options)
{
    using muzaiten::domain::detail::SqliteWalHeader;
    const QByteArray header = wal.header(SqliteWalHeader::size);
    const auto headerBytes = std::span<const std::uint8_t>(
        reinterpret_cast<const std::uint8_t *>(header.constData()),
        static_cast<std::size_t>(header.size()));
    const auto parsed = SqliteWalHeader::parse(headerBytes);
    if (!parsed || parsed->pageSize != static_cast<quint32>(pageSize))
        source.fail(QStringLiteral("Invalid SQLite WAL header"));
    auto checksum = parsed->checksum;

    // A reused WAL may retain frames from a previous salt. Within the
    // current salt, a complete frame with a bad checksum is ambiguous.
    QByteArray frame(24 + pageSize, Qt::Uninitialized);
    const QByteArrayView salt(header.constData() + 16, 8);
    for (qint64 offset = 32; frame.size() <= wal.size() - offset; offset += frame.size()) {
        checkCancel(options);
        wal.readAt(frame.data(), frame.size(), offset);
        if (QByteArrayView(frame.constData() + 8, 8) != salt) break;
        const auto frameBytes = std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t *>(frame.constData()),
            static_cast<std::size_t>(frame.size()));
        checksum.add(frameBytes.first(8));
        checksum.add(frameBytes.subspan(24));
        if (frame.size() < 24 || !muzaiten::native::readBe32(frameBytes.data()) || !checksum.matches(frame.constData() + 16))
            source.fail(QStringLiteral("Invalid frame in the current SQLite WAL"));
    }
}

struct LockedStore {
    LockedStore(Store kind, const QString &source)
        : store(kind), path(source), main(kind, source, true)
    {
        main.lock(pendingByte, 512);
        main.checkUnchanged();
        if (main.size()) {
            const QByteArray header = main.header(100);
            if (!header.startsWith(QByteArrayView("SQLite format 3\0", 16)) ||
                (header[18] != 1 && header[18] != 2) || header[18] != header[19])
                main.fail(QStringLiteral("Invalid SQLite database header"));
            walMode = header[18] == 2;
            pageSize = muzaiten::native::readBe16(header.constData() + 16);
            if (pageSize == 1) pageSize = 65536;
            if (pageSize < 512 || pageSize > 65536 || (pageSize & (pageSize - 1)))
                main.fail(QStringLiteral("Invalid SQLite page size"));
        }
        walPresent = exists(path + QStringLiteral("-wal"));
        shmPresent = exists(path + QStringLiteral("-shm"));
        if ((!walMode && (walPresent || shmPresent)) || (shmPresent && !walPresent))
            main.fail(QStringLiteral("Inconsistent SQLite WAL companions"));
        if (shmPresent) {
            shm.emplace(store, path + QStringLiteral("-shm"), true);
            shm->lock(shmLocks, 8);
        }
        if (walPresent) wal.emplace(store, path + QStringLiteral("-wal"), false);
        checkUnchanged();
    }

    void checkUnchanged() const
    {
        if (exists(path + QStringLiteral("-journal")))
            main.fail(QStringLiteral("A rollback journal is present. Close SQLite cleanly before inspection."));
        if (exists(path + QStringLiteral("-wal")) != walPresent ||
            exists(path + QStringLiteral("-shm")) != shmPresent)
            main.fail(QStringLiteral("SQLite companions changed during inspection"));
        main.checkUnchanged();
        if (wal) wal->checkUnchanged();
        if (shm) shm->checkUnchanged();
    }

    qint64 bytes() const
    {
        if (main.size() > maxCopyBytes || (wal && wal->size() > maxCopyBytes))
            main.fail(QStringLiteral("The source exceeds the private copy size limit"));
        return main.size() + (wal ? wal->size() : 0);
    }

    muzaiten::native::Json copy(const QString &destination, const CaptureOptions &options, bool computeHash = true) const
    {
        auto result = muzaiten::native::Json::object();
        const auto mainHash = main.copy(destination, options, computeHash);
        if (computeHash) result["main_sha256"] = mainHash.toStdString();
        if (wal) {
            const auto walPath = destination + QStringLiteral("-wal");
            const auto walHash = wal->copy(walPath, options, computeHash);
            if (computeHash) result["wal_sha256"] = walHash.toStdString();
            if (wal->size()) validateWal(SourceFile(store, walPath, false), *wal, pageSize, options);
        }
        return result;
    }

    Store store;
    QString path;
    SourceFile main;
    int pageSize = 0;
    bool walMode = false, walPresent = false, shmPresent = false;
    std::optional<SourceFile> wal, shm;
};

class Scratch {
public:
    Scratch(const QString &parent, const QString &purpose, qint64 bytes)
        : m_root(pathIn(parent, purpose)), m_path(pathIn(m_root, QStringLiteral("cut")))
    {
        if (bytes > maxCopyBytes)
            fail(QStringLiteral("The source exceeds the private copy size limit"));
        if (parent.isEmpty() || !muzaiten::native::ensureDir(std::filesystem::path(parent.toStdString())))
            fail(QStringLiteral("Cannot prepare the scratch parent directory"));
        mkdirPrivate(m_root);
        m_lock = exclusiveDirectoryLock(m_root);
        removeCut();
        struct statvfs vfs{};
        const std::string rootNative = m_root.toStdString();
        const bool spaceValid = ::statvfs(rootNative.c_str(), &vfs) == 0;
        const std::uint64_t availBytes = spaceValid
            ? static_cast<std::uint64_t>(vfs.f_bavail) * static_cast<std::uint64_t>(vfs.f_frsize)
            : 0;
        if (!spaceValid || availBytes < static_cast<std::uint64_t>(2 * bytes + freeReserve))
            fail(QStringLiteral("Insufficient free space for the private SQLite copies"));
        mkdirPrivate(m_path);
        const std::string markerPath = pathIn(m_path, ownerMarker()).toStdString();
        const Fd marker(::open(markerPath.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
        if (marker.get() < 0 || ::fchmod(marker.get(), 0600) != 0)
            fail(QStringLiteral("Cannot mark the private scratch cut as owned"));
    }

    ~Scratch()
    {
        try {
            removeCut();
        } catch (const StartupStorage::Failure &failure) {
            muzaiten::native::logWarn(failure.what());
        }
    }

    QString path(Store store) const { return pathIn(m_path, mainName(store)); }

private:
    void mkdirPrivate(const QString &path) const
    {
        const auto encoded = path.toUtf8();
        if (::mkdir(encoded.constData(), 0700) != 0 && errno != EEXIST)
            fail(QStringLiteral("Cannot create private scratch space"));
        struct stat info{};
        if (::lstat(encoded.constData(), &info) != 0 || !S_ISDIR(info.st_mode) ||
            info.st_uid != ::geteuid() || (info.st_mode & 077))
            fail(QStringLiteral("Scratch space must be a private directory owned by your user"));
    }

    QString ownerMarker() const
    {
        const auto encoded = m_path.toUtf8();
        struct stat info{};
        if (::lstat(encoded.constData(), &info) != 0 ||
            !S_ISDIR(info.st_mode) || info.st_uid != ::geteuid() || (info.st_mode & 077))
            fail(QStringLiteral("The scratch cut directory is unsafe"));
        if (const auto fsid = muzaiten::fs_identity::filesystemIdForPath(encoded.constData()); fsid != 0) {
            return QStringLiteral(".muzaiten-legacy-cut-v2-%1-%2")
                .arg(qulonglong(fsid), 16, 16, QLatin1Char('0'))
                .arg(qulonglong(info.st_ino));
        }
        return QStringLiteral(".muzaiten-legacy-cut-v1-%1-%2")
            .arg(qulonglong(info.st_dev)).arg(qulonglong(info.st_ino));
    }

    void removeCut() const
    {
        if (!exists(m_path)) return;
        const std::string encodedPath = m_path.toStdString();
        const Fd cutFd(::open(encodedPath.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
        struct stat dirInfo{};
        if (cutFd.get() < 0 || ::fstat(cutFd.get(), &dirInfo) != 0 ||
            !S_ISDIR(dirInfo.st_mode) || dirInfo.st_uid != ::geteuid() || (dirInfo.st_mode & 077))
            fail(QStringLiteral("The scratch cut directory is unsafe"));
        const auto fsid = muzaiten::fs_identity::filesystemIdForFd(cutFd.get());
        const auto v2Marker = fsid != 0
            ? QStringLiteral(".muzaiten-legacy-cut-v2-%1-%2")
                .arg(qulonglong(fsid), 16, 16, QLatin1Char('0'))
                .arg(qulonglong(dirInfo.st_ino))
            : QString();
        const auto v1Marker = QStringLiteral(".muzaiten-legacy-cut-v1-%1-%2")
            .arg(qulonglong(dirInfo.st_dev)).arg(qulonglong(dirInfo.st_ino));
        QStringList entries;
        const int dupFd = ::fcntl(cutFd.get(), F_DUPFD_CLOEXEC, 3);
        if (dupFd < 0) fail(QStringLiteral("Cannot inspect the scratch cut directory"));
        DIR *dirStream = ::fdopendir(dupFd);
        if (!dirStream) {
            ::close(dupFd);
            fail(QStringLiteral("Cannot inspect the scratch cut directory"));
        }
        while (const dirent *ent = ::readdir(dirStream)) {
            const std::string_view name(ent->d_name);
            if (name == "." || name == "..") continue;
            entries.append(QString::fromUtf8(name.data(), static_cast<qsizetype>(name.size())));
        }
        ::closedir(dirStream);
        if (entries.isEmpty()) return; // Process exit between mkdir and marker creation, or after final unlink.
        QString marker;
        if (!v2Marker.isEmpty() && entries.contains(v2Marker)) {
            marker = v2Marker;
        } else if (entries.contains(v1Marker)) {
            marker = v1Marker;
        } else if (muzaiten::fs_identity::isAnonymousDevice(static_cast<std::uint64_t>(dirInfo.st_dev))) {
            const QString prefix = QStringLiteral(".muzaiten-legacy-cut-v1-");
            const QString suffix = QStringLiteral("-%1").arg(qulonglong(dirInfo.st_ino));
            QStringList matched;
            for (const auto &entry : entries) {
                if (entry.size() <= prefix.size() + suffix.size()
                    || !entry.startsWith(prefix) || !entry.endsWith(suffix))
                    continue;
                const QByteArray devText = entry.mid(prefix.size(), entry.size() - prefix.size() - suffix.size()).toLatin1();
                const auto devVal = muzaiten::fs_identity::parseDecimalU64(
                    std::string_view(devText.constData(), static_cast<std::size_t>(devText.size())));
                if (devVal && muzaiten::fs_identity::isAnonymousDevice(*devVal))
                    matched.append(entry);
            }
            if (matched.size() == 1) marker = matched.front();
        }
        const auto markerEncoded = marker.toUtf8();
        struct stat info{};
        if (marker.isEmpty() || !entries.removeOne(marker)
            || ::fstatat(cutFd.get(), markerEncoded.constData(), &info, AT_SYMLINK_NOFOLLOW) != 0 ||
            !S_ISREG(info.st_mode) || info.st_uid != ::geteuid() || info.st_size != 0 ||
            info.st_nlink != 1 || (info.st_mode & 07777) != 0600)
            fail(QStringLiteral("The existing scratch cut has no valid Muzaiten ownership marker"));
        QStringList known{QStringLiteral("conversion.sqlite"), QStringLiteral("lineage.sqlite"),
            QStringLiteral("lineage.sqlite-journal"), QString::fromLatin1(muzaiten::domain::legacySelectionStageName),
            QStringLiteral("scrobble-delivery.sqlite"), QStringLiteral("scrobble-delivery.sqlite-wal"),
            QStringLiteral("scrobble-delivery.sqlite-shm"), QStringLiteral("scrobble-delivery.sqlite-journal")};
        for (Store store : stores) {
            for (const auto &suffix : {QString(), QStringLiteral("-wal"), QStringLiteral("-shm"), QStringLiteral("-journal")})
                known.append(mainName(store) + suffix);
        }
        const auto isLegacyPlaybackStageName = [](const QString &entry) {
            QStringView stem(entry);
            if (stem.endsWith(QStringLiteral("-journal"))) stem.chop(8);
            if (!stem.startsWith(QStringLiteral("playback.")) || stem.size() != 15) return false;
            for (const QChar ch : stem.sliced(9)) {
                const auto u = ch.unicode();
                if (!((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '-'))
                    return false;
            }
            return true;
        };
        const auto isOwnedCutFile = [&](const QString &entry) {
            struct stat entryInfo{};
            const QByteArray name = entry.toUtf8();
            return ::fstatat(cutFd.get(), name.constData(), &entryInfo, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(entryInfo.st_mode) && entryInfo.st_uid == ::geteuid() && entryInfo.st_nlink == 1 &&
                (entryInfo.st_mode & 07777) == 0600;
        };
        for (const auto &entry : entries)
            if ((!known.contains(entry) && !isLegacyPlaybackStageName(entry)) || !isOwnedCutFile(entry))
                fail(QStringLiteral("Unexpected files in the scratch cut directory"));
        for (const auto &entry : entries) {
            const QByteArray name = entry.toUtf8();
            if (::unlinkat(cutFd.get(), name.constData(), 0) != 0)
                fail(QStringLiteral("Cannot remove the private SQLite copy"));
        }
        if (::unlinkat(cutFd.get(), markerEncoded.constData(), 0) != 0 || ::rmdir(encodedPath.c_str()) != 0)
            fail(QStringLiteral("Cannot remove the scratch cut directory"));
    }

    [[noreturn]] void fail(const QString &message) const { refuse(QStringLiteral("scratch"), m_root, message); }

    QString m_root, m_path;
    Fd m_lock;
};

class ReadStore {
public:
    ReadStore(Store store, const QString &source, const QString &file, bool immutable,
              const CaptureOptions &options = {})
        : m_store(store), m_source(source), m_options(options)
    {
        sqlite3 *raw = nullptr;
        const std::string uri = muzaiten::native::fileUrlFromLocalPath(file.toStdString()) + (immutable ? "?immutable=1" : "");
        const int result = sqlite3_open_v2(uri.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, "unix");
        m_db.reset(raw);
        if (result != SQLITE_OK) fail(QStringLiteral("Cannot open SQLite for source inspection"));
        sqlite3_db_config(raw, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
        sqlite3_db_config(raw, SQLITE_DBCONFIG_DQS_DML, 0, nullptr);
        if (options.stopped)
            sqlite3_progress_handler(raw, 1000, [](void *context) {
                const auto &self = *static_cast<ReadStore *>(context);
                return self.m_options.stopped() ? 1 : 0;
            }, this);
    }

    using Query = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;

    Query prepare(const QByteArray &sql) const
    {
        sqlite3_stmt *raw = nullptr;
        const auto result = sqlite3_prepare_v3(m_db.get(), sql.constData(), -1, SQLITE_PREPARE_NO_VTAB, &raw, nullptr);
        Query query(raw, sqlite3_finalize);
        if (result != SQLITE_OK) fail(QStringLiteral("Unrecognized database schema or unreadable SQLite contents"));
        return query;
    }

    bool next(const Query &query) const
    {
        int result = sqlite3_step(query.get());
        if (result == SQLITE_ROW) return true;
        if (result != SQLITE_DONE) {
            checkCancel(m_options);
            fail(QStringLiteral("Cannot read the SQLite source contents"));
        }
        return false;
    }

    bool object(const QByteArray &type, const QByteArray &table) const
    {
        return next(prepare("SELECT 1 FROM sqlite_master WHERE type='" + type + "' AND name='" + table + "'"));
    }

    void table(const QByteArray &name, const QByteArray &columns) const
    {
        if (!object("table", name)) fail(QStringLiteral("Unrecognized database schema. Expected table %1.").arg(QString::fromLatin1(name)));
        next(prepare("SELECT " + columns + " FROM main." + name + " LIMIT 0"));
    }

    void tableSchema(const QByteArray &name, const QByteArray &columns) const
    {
        if (!object("table", name)) fail(QStringLiteral("Unrecognized database schema. Expected table %1.").arg(QString::fromLatin1(name)));
        QSet<QByteArray> actual;
        const auto query = prepare("PRAGMA main.table_info(" + name + ")");
        while (next(query)) {
            const auto *column = reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 1));
            if (column != nullptr) {
                actual.insert(QByteArray(column, sqlite3_column_bytes(query.get(), 1)).toLower());
            }
        }
        for (const auto &raw : columns.split(',')) {
            const auto column = raw.trimmed().toLower();
            if (!column.isEmpty() && !actual.contains(column)) {
                fail(QStringLiteral("Unrecognized database schema or unreadable SQLite contents"));
            }
        }
    }

    qint64 count(const QByteArray &sql) const
    {
        const auto query = prepare(sql);
        if (!next(query)) fail(QStringLiteral("Cannot count source rows"));
        return sqlite3_column_int64(query.get(), 0);
    }

    void checkIntegrity() const
    {
        const auto query = prepare("PRAGMA quick_check");
        if (!next(query) || QByteArrayView(reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 0))) != "ok"
            || next(query))
            fail(QStringLiteral("The SQLite copy did not pass its quick integrity check"));
    }

    int version(bool allowEmpty, bool legacyStores = true) const;
    muzaiten::native::Json counts(int version) const;

    [[noreturn]] void fail(const QString &reason) const { refuse(m_store, m_source, reason); }

private:
    Store m_store;
    QString m_source;
    CaptureOptions m_options;
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> m_db{nullptr, sqlite3_close_v2};
};

int ReadStore::version(bool allowEmpty, bool legacyStores) const
{
    if (allowEmpty && !next(prepare("SELECT 1 FROM sqlite_master LIMIT 1"))) return 0;
    const bool migrations = m_store == Store::Library || m_store == Store::Playlists;
    const auto versionTable = migrations ? "schema_migrations" : "meta";
    if (!object("table", versionTable)) fail(QStringLiteral("Missing schema version metadata"));
    auto query = prepare(migrations ? "SELECT MAX(version) FROM schema_migrations"
                                    : "SELECT value FROM meta WHERE key='schemaVersion'");
    const bool row = next(query);
    const int type = row ? sqlite3_column_type(query.get(), 0) : SQLITE_NULL;
    const auto *text = row ? reinterpret_cast<const char *>(sqlite3_column_text(query.get(), 0)) : nullptr;
    bool valid = false;
    const auto value = QByteArray(text, row ? sqlite3_column_bytes(query.get(), 0) : 0).toLongLong(&valid);
    if (!valid || (type != SQLITE_TEXT && type != SQLITE_INTEGER) ||
        (migrations && type != SQLITE_INTEGER) || QByteArray::number(value) != text || next(query))
        fail(QStringLiteral("Invalid schema version metadata"));
    query.reset();

    if (m_store == Store::Library && value == 18)
        fail(QStringLiteral("Library schema 18 requires a preparatory release. Open a verified copy with Muzaiten 2026.10.11 and close it cleanly."));
    const bool supported = [&] {
        switch (m_store) {
        case Store::Library: return value == 19 || value == 20;
        case Store::Playlists: return value == 4 || value == 5;
        case Store::History: return value == 8 || value == 9;
        case Store::State: return value == 1;
        }
        return false;
    }();
    if (!supported) fail(QStringLiteral("Unsupported schema version %1").arg(value));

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
                fail(QStringLiteral("Library schema 20 is missing its MPD publication views"));
        } else if (object("table", "mpd_import_batches") || object("table", "mpd_import_tracks") ||
                   object("table", "mpd_catalogues") || object("view", "published_mpd_catalogue") ||
                   object("view", "visible_mpd_tracks")) {
            fail(QStringLiteral("Library schema 19 has schema 20 MPD objects"));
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
            if (QByteArrayView(column) == "scan_missing") scanMissing = true;
        }
        if (scanMissing != (value == 5)) fail(QStringLiteral("Playlist schema and scan-missing provenance disagree"));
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
            return QByteArray(reinterpret_cast<const char *>(sqlite3_column_text(statement.get(), index)),
                sqlite3_column_bytes(statement.get(), index));
        };
        int providerColumns = 0;
        bool localId = false;
        const auto columns = prepare("PRAGMA main.table_xinfo(imported_listens)");
        while (next(columns)) {
            const auto key = field(columns, 1);
            if (key == "id") localId = field(columns, 2).toUpper() == "INTEGER" &&
                sqlite3_column_int(columns.get(), 5) == 1 && sqlite3_column_int(columns.get(), 6) == 0;
            const bool evidence = key == "provider_evidence";
            if (key != "provider_account" && key != "provider_row" && !evidence) continue;
            if (field(columns, 2).toUpper() != (evidence ? "BLOB" : "TEXT") ||
                sqlite3_column_int(columns.get(), 3) || sqlite3_column_int(columns.get(), 5) ||
                sqlite3_column_int(columns.get(), 6))
                fail(QStringLiteral("Imported History provider columns do not match the native shape"));
            ++providerColumns;
        }
        const QList<QByteArray> localKey{"source", "listened_at", "artist", "title"};
        const QList<QByteArray> providerKey{"source", "provider_account", "provider_row"};
        bool hasLocalKey = false, hasProviderKey = false;
        const auto indexes = prepare("PRAGMA main.index_list(imported_listens)");
        while (next(indexes)) {
            if (!sqlite3_column_int(indexes.get(), 2)) continue;
            auto name = field(indexes, 1);
            name.replace("'", "''");
            const auto members = prepare("PRAGMA main.index_xinfo('" + name + "')");
            QList<QByteArray> key;
            while (next(members)) {
                if (!sqlite3_column_int(members.get(), 5)) continue;
                if (field(members, 4).toUpper() != "BINARY")
                    fail(QStringLiteral("Imported History has an incompatible identity collation"));
                key.append(field(members, 2));
            }
            const bool partial = sqlite3_column_int(indexes.get(), 4) != 0;
            if (key == localKey && !hasLocalKey && partial == (value == 9)) hasLocalKey = true;
            else if (value == 9 && key == providerKey && !hasProviderKey && !partial) hasProviderKey = true;
            else
                fail(QStringLiteral("Imported History has an incompatible uniqueness constraint"));
            if (partial) {
                const auto definition = prepare("SELECT sql FROM sqlite_master WHERE type='index' AND name='" + name + "'");
                if (!next(definition)) fail(QStringLiteral("Imported History is missing its provider index definition"));
                auto sql = field(definition, 0).toLower().simplified();
                const auto predicate = sql.indexOf(" where ");
                if (predicate < 0) fail(QStringLiteral("Imported History is missing its provider index predicate"));
                sql = sql.mid(predicate + 7).replace(" ", "").replace("(", "").replace(")", "");
                if (sql != "provider_rowisnull")
                    fail(QStringLiteral("Imported History has an incompatible provider index predicate"));
            }
        }
        if (!localId || providerColumns != (value == 9 ? 3 : 0) || !hasLocalKey || hasProviderKey != (value == 9))
            fail(QStringLiteral("Imported History does not match its schema version"));
        if (value == 9) {
            const auto definition = prepare("SELECT sql FROM sqlite_master WHERE type='table' AND name='imported_listens'");
            if (!next(definition)) fail(QStringLiteral("Imported History is missing its table definition"));
            const auto sql = field(definition, 0).toLower().simplified().replace(" ", "");
            if (!sql.contains(",check((provider_accountisnull)=(provider_rowisnull))"))
                fail(QStringLiteral("Imported History is missing paired provider nullability"));
        }
        table("playcount_baselines", "source, artist, title, mb_recording_id, matched_track_path, count, synced_at");
        break;
    }
    case Store::State:
        table("meta", "key, value");
        table("settings", "key, value, updated_at");
        break;
    }
    return static_cast<int>(value);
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

} // namespace

void inspectForStartup(Store store, const QString &path, const QString &scratchParent, bool legacyStores)
{
    LockedStore source(store, path);
    if (source.walPresent && source.wal->size()) {
        Scratch scratch(scratchParent, QStringLiteral("legacy-startup"), source.bytes());
        source.copy(scratch.path(store), {}, false);
        ReadStore(store, path, scratch.path(store), false).version(true, legacyStores);
    } else {
        ReadStore(store, path, path, true).version(true, legacyStores);
    }
    source.checkUnchanged();
}

struct Capture::Data {
    Fd lease;
    std::unique_ptr<muzaiten::native::LockFile> instance;
    std::vector<LockedStore> locked;
    std::unique_ptr<Scratch> scratch;
    muzaiten::native::Json preview = muzaiten::native::Json::object();
    QString originIdentity;
};

Capture::Capture() : m_data(std::make_unique<Data>()) {}
Capture::~Capture() = default;

QString Capture::path(Store store) const { return m_data->scratch->path(store); }
const muzaiten::native::Json &Capture::preview() const { return m_data->preview; }
const QString &Capture::originIdentity() const { return m_data->originIdentity; }
void Capture::recheck() const
{
    for (const auto &store : m_data->locked) store.checkUnchanged();
}

std::unique_ptr<Capture> capture(const StoreGeneration &generation, const CaptureOptions &options)
{
    checkCancel(options);
    const std::string stateDirStd = AppPaths::stateDir(generation.profile(), false);
    const QString stateDir = QString::fromStdString(stateDirStd);
    if (!exists(stateDir))
        refuse(Store::State, sourcePath(generation, Store::State), QStringLiteral("The legacy source database is missing"));
    const std::string instancePathStd = IpcSocket::lockPath(stateDirStd);
    const QString instancePath = QString::fromStdString(instancePathStd);
    auto lease = exclusiveDirectoryLock(stateDir);
    if (exists(instancePath)) {
        struct stat info{};
        if (::lstat(instancePathStd.c_str(), &info) != 0 ||
            !S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_uid != ::geteuid())
            refuse(QStringLiteral("profile"), instancePath, QStringLiteral("The runtime ownership file is unsafe"));
    }
    auto instance = std::make_unique<muzaiten::native::LockFile>(std::filesystem::path(instancePathStd));
    instance->setStaleLockTimeMs(0);
    if (!instance->tryLock())
        refuse(QStringLiteral("profile"), instancePath, QStringLiteral("Muzaiten or an offline owner holds the profile lock"));

    std::vector<LockedStore> locked;
    locked.reserve(stores.size());
    qint64 bytes = 0;
    for (Store store : stores) {
        const auto path = sourcePath(generation, store);
        if (!exists(path)) refuse(store, path, QStringLiteral("The legacy source database is missing"));
        locked.emplace_back(store, path);
        bytes += locked.back().bytes();
    }
    for (const auto &store : locked) store.checkUnchanged();

    const QString parent = options.scratchParent.isEmpty()
        ? QString::fromStdString(generation.profile().cache)
        : options.scratchParent;
    const auto scratchPath = StorePaths::resolvedPath(pathIn(parent, QStringLiteral("legacy-bridge")).toStdString());
    for (const auto &dir : {generation.profile().state, generation.profile().data}) {
        const auto sourceDir = StorePaths::resolvedPath(dir);
        if (StorePaths::within(scratchPath, sourceDir) || StorePaths::within(sourceDir, scratchPath))
            refuse(QStringLiteral("scratch"), parent, QStringLiteral("Choose scratch space outside the source data and state directories"));
    }
    auto cut = std::unique_ptr<Capture>(new Capture);
    cut->m_data->scratch = std::make_unique<Scratch>(parent, QStringLiteral("legacy-bridge"), bytes);
    auto copies = muzaiten::native::Json::object();
    muzaiten::native::Sha256Hasher digest;
    muzaiten::native::Sha256Hasher identity;
    for (const auto &store : locked) {
        const auto hashes = store.copy(cut->path(store.store), options);
        const QByteArray storePathUtf8 = store.path.toUtf8();
        identity.update(std::string_view(storePathUtf8.constData(), static_cast<size_t>(storePathUtf8.size())));
        identity.update(std::string_view("\0", 1));
        const QByteArray mainId = store.main.identity();
        identity.update(std::string_view(mainId.constData(), static_cast<size_t>(mainId.size())));
        identity.update(std::string_view("\0", 1));
        for (const char *key : {"main_sha256", "wal_sha256"}) {
            const std::string h = muzaiten::native::getString(hashes, key, std::string(64, '-'));
            digest.update(h);
        }
        copies[muzaiten::jsonqt::jstr(name(store.store))] = hashes;
    }
    for (const auto &store : locked) store.checkUnchanged();
    if (options.retainOwners) {
        cut->m_data->lease = std::move(lease);
        cut->m_data->instance = std::move(instance);
        cut->m_data->locked = std::move(locked);
    } else locked.clear();

    auto versions = muzaiten::native::Json::object();
    auto counts = muzaiten::native::Json::object();
    for (Store store : stores) {
        checkCancel(options);
        ReadStore db(store, sourcePath(generation, store), cut->path(store), false, options);
        const auto version = db.version(false);
        db.checkIntegrity();
        const std::string storeKey = muzaiten::jsonqt::jstr(name(store));
        versions[storeKey] = version;
        counts[storeKey] = db.counts(version);
    }
    checkCancel(options);
    cut->m_data->originIdentity = QString::fromStdString(identity.finalizeHex());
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

void withPairSeal(const QString &core, const QString &history, const CaptureOptions &options,
    const std::function<void(const QString &)> &use)
{
    const LockedStore coreStore(Store::Library, core);
    const LockedStore historyStore(Store::History, history);
    if (coreStore.bytes() + historyStore.bytes() > maxCopyBytes)
        refuse(QStringLiteral("prepared"), core, QStringLiteral("The prepared pair exceeds the sealing size limit"));
    muzaiten::native::Sha256Hasher hash;
    for (const auto *held : {&coreStore, &historyStore}) {
        const QByteArray mainHash = held->main.copy({}, options);
        hash.update(std::string_view(mainHash.constData(), static_cast<size_t>(mainHash.size())));
        const QByteArray walHash = held->wal && held->wal->size() ? held->wal->copy({}, options) : QByteArray(64, '-');
        hash.update(std::string_view(walHash.constData(), static_cast<size_t>(walHash.size())));
        const auto witness = SourceFile(held->store, held->path + QStringLiteral(".accepted"), false);
        if (witness.size() > 4096) witness.fail(QStringLiteral("Invalid prepared write witness"));
        const QByteArray witnessHash = witness.copy({}, options);
        hash.update(std::string_view(witnessHash.constData(), static_cast<size_t>(witnessHash.size())));
        held->checkUnchanged();
        witness.checkUnchanged();
    }
    use(QString::fromStdString(hash.finalizeHex()));
}

namespace {

constexpr qsizetype scrobbleCacheMaxBytes = 4 * 1024 * 1024;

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
        const auto *sv = muzaiten::jsonqt::findField(stored, key);
        const auto *ev = muzaiten::jsonqt::findField(expected, key);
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
    namespace jsonqt = muzaiten::jsonqt;
    if (!stored.is_object() || !expected.is_object()) return false;
    if (stored == expected) return true;
    if (stored.size() != expected.size()) return false;
    const auto *sLib = jsonqt::findField(stored, "library");
    const auto *eLib = jsonqt::findField(expected, "library");
    if (!sLib || !eLib || *sLib != *eLib) return false;
    const auto *sWalPres = jsonqt::findField(stored, "wal_present");
    const auto *eWalPres = jsonqt::findField(expected, "wal_present");
    if (!sWalPres || !eWalPres || *sWalPres != *eWalPres) return false;
    if (!statWitnessJsonMatches(jsonqt::fieldObject(stored, "main"),
                                jsonqt::fieldObject(expected, "main")))
        return false;
    const bool hasWal = jsonqt::hasField(expected, "wal");
    if (jsonqt::hasField(stored, "wal") != hasWal) return false;
    if (hasWal && !statWitnessJsonMatches(jsonqt::fieldObject(stored, "wal"),
                                          jsonqt::fieldObject(expected, "wal")))
        return false;
    return true;
}

muzaiten::native::Json scrobbleSourceWitness(const QString &library, const LockedStore &source)
{
    std::error_code ec;
    std::string absLib = std::filesystem::absolute(std::filesystem::path(library.toStdString()), ec).lexically_normal().string();
    while (absLib.size() > 1 && absLib.back() == '/') absLib.pop_back();
    muzaiten::native::Json witness{
        {"library", absLib},
        {"main", statWitnessJson(source.main)},
        {"wal_present", source.walPresent},
    };
    if (source.wal) witness["wal"] = statWitnessJson(*source.wal);
    return witness;
}

std::optional<QHash<QString, QString>> readScrobbleSettingsCache(const QString &cachePath, const muzaiten::native::Json &expectedWitness)
{
    namespace jsonqt = muzaiten::jsonqt;
    if (cachePath.isEmpty()) return std::nullopt;
    const auto encoded = cachePath.toUtf8();
    const Fd fd(::open(encoded.constData(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    if (fd.get() < 0) return std::nullopt;
    struct stat info{};
    if (::fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != ::geteuid()
        || info.st_nlink != 1 || (info.st_mode & 077) != 0
        || info.st_size <= 0 || info.st_size > scrobbleCacheMaxBytes)
        return std::nullopt;
    QByteArray bytes(static_cast<qsizetype>(info.st_size), Qt::Uninitialized);
    for (qsizetype done = 0; done < bytes.size();) {
        const auto got = ::read(fd.get(), bytes.data() + done, static_cast<size_t>(bytes.size() - done));
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return std::nullopt;
        done += got;
    }
    char extra = 0;
    if (::read(fd.get(), &extra, 1) != 0) return std::nullopt;
    const auto parsedRoot = jsonqt::parseJsonObject(bytes);
    if (!parsedRoot) return std::nullopt;
    const auto &root = *parsedRoot;
    if (jsonqt::intField(root, "version", 0) != 1) return std::nullopt;
    if (!scrobbleWitnessMatches(jsonqt::fieldObject(root, "witness"), expectedWitness)) return std::nullopt;
    const auto *settingsVal = jsonqt::findField(root, "settings");
    if (!settingsVal || !settingsVal->is_object()) return std::nullopt;
    QHash<QString, QString> result;
    qsizetype remaining = scrobbleCacheMaxBytes;
    for (auto it = settingsVal->begin(); it != settingsVal->end(); ++it) {
        if (!it.value().is_string()) return std::nullopt;
        const auto &valStr = it.value().get_ref<const std::string &>();
        const auto keyBytes = static_cast<qsizetype>(it.key().size());
        const auto valueBytes = static_cast<qsizetype>(valStr.size());
        if (keyBytes > 512 || valueBytes > 16 * 1024 || keyBytes + valueBytes > remaining) return std::nullopt;
        remaining -= keyBytes + valueBytes;
        result.insert(QString::fromUtf8(it.key().data(), keyBytes), QString::fromUtf8(valStr.data(), valueBytes));
    }
    return result;
}

void writeScrobbleSettingsCache(const QString &cachePath, const muzaiten::native::Json &witness, const QHash<QString, QString> &settings)
{
    if (cachePath.isEmpty()) return;
    std::error_code ec;
    const std::filesystem::path targetFs = std::filesystem::absolute(std::filesystem::path(cachePath.toStdString()), ec).lexically_normal();
    const std::string dirPath = targetFs.parent_path().string();
    const Fd dirFd(::open(dirPath.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat dirInfo{};
    if (dirFd.get() < 0 || ::fstat(dirFd.get(), &dirInfo) != 0 || !S_ISDIR(dirInfo.st_mode)
        || dirInfo.st_uid != ::geteuid() || (dirInfo.st_mode & 077) != 0)
        return;

    auto settingsObj = muzaiten::native::Json::object();
    for (auto it = settings.constBegin(); it != settings.constEnd(); ++it)
        settingsObj[muzaiten::jsonqt::jstr(it.key())] = muzaiten::jsonqt::jstr(it.value());
    const muzaiten::native::Json payload{
        {"version", 1},
        {"witness", witness},
        {"settings", std::move(settingsObj)},
    };
    const QByteArray bytes = muzaiten::jsonqt::toJsonBytes(payload);
    if (bytes.size() > scrobbleCacheMaxBytes) return;

    const QByteArray baseName = QByteArray::fromStdString(targetFs.filename().string());
    const QByteArray tempName = baseName + ".tmp." + QByteArray::fromStdString(muzaiten::native::randomHex(16));
    Fd tempFd(::openat(dirFd.get(), tempName.constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
    if (tempFd.get() < 0) return;
    bool ok = ::fchmod(tempFd.get(), 0600) == 0;
    for (qsizetype written = 0; ok && written < bytes.size();) {
        const auto out = ::write(tempFd.get(), bytes.constData() + written, static_cast<size_t>(bytes.size() - written));
        if (out < 0 && errno == EINTR) continue;
        if (out <= 0) ok = false;
        else written += out;
    }
    if (ok) ok = ::fsync(tempFd.get()) == 0;
    tempFd = Fd();
    if (!ok || ::renameat(dirFd.get(), tempName.constData(), dirFd.get(), baseName.constData()) != 0) {
        ::unlinkat(dirFd.get(), tempName.constData(), 0);
        return;
    }
    (void)::fsync(dirFd.get());
}

} // namespace

QHash<QString, QString> readOriginalScrobbleSettings(const QString &library, const QString &scratchParent,
    const QString &cachePath)
{
    const LockedStore source(Store::Library, library);
    const auto witness = cachePath.isEmpty() ? muzaiten::native::Json::object() : scrobbleSourceWitness(library, source);
    if (!cachePath.isEmpty()) {
        if (auto cached = readScrobbleSettingsCache(cachePath, witness)) {
            source.checkUnchanged();
            return std::move(*cached);
        }
    }
    const bool hasWal = source.wal && source.wal->size();
    std::unique_ptr<Scratch> scratch;
    auto path = library;
    if (hasWal) {
        scratch = std::make_unique<Scratch>(scratchParent, QStringLiteral("legacy-scrobble-settings"), source.bytes());
        path = scratch->path(Store::Library);
        source.copy(path, {}, false);
    }
    ReadStore db(Store::Library, library, path, !hasWal);
    db.table("app_settings", "key,value");
    const auto rows = db.prepare("SELECT key,value FROM app_settings WHERE key IN ("
        "'lastfm.sessionKey','lastfm.username','lastfm.apiKey','lastfm.sharedSecret','listenbrainz.token')"
        " OR key GLOB 'scrobble.destination.*.token'");
    QHash<QString, QString> result;
    qsizetype remaining = scrobbleCacheMaxBytes;
    while (db.next(rows)) {
        const auto keyBytes = sqlite3_column_bytes(rows.get(), 0);
        const auto valueBytes = sqlite3_column_bytes(rows.get(), 1);
        if (keyBytes > 512 || valueBytes > 16 * 1024 || keyBytes + valueBytes > remaining)
            db.fail(QStringLiteral("The original scrobbler settings exceed their private read limit"));
        remaining -= keyBytes + valueBytes;
        const auto text = [&](int column, int length) {
            return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(rows.get(), column)), length);
        };
        result.insert(text(0, keyBytes), text(1, valueBytes));
    }
    source.checkUnchanged();
    if (!cachePath.isEmpty()) writeScrobbleSettingsCache(cachePath, witness, result);
    return result;
}

} // namespace LegacySource
