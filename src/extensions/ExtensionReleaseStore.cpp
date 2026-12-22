#include "extensions/ExtensionReleaseStore.h"
#include "core/Version.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QTimer>
#include <array>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <mutex>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

using namespace Qt::StringLiterals;

namespace {
struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int value = -1) : fd(value) {}
    ~ScopedFd()
    {
        if (fd >= 0) ::close(fd);
    }
    ScopedFd(const ScopedFd &) = delete;
    ScopedFd &operator=(const ScopedFd &) = delete;
    ScopedFd(ScopedFd &&other) noexcept : fd(other.fd) { other.fd = -1; }
    ScopedFd &operator=(ScopedFd &&other) noexcept
    {
        if (this != &other) {
            if (fd >= 0) ::close(fd);
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    bool valid() const { return fd >= 0; }
};

bool validSafeRelativePath(const QString &path)
{
    if (path.isEmpty() || path.size() > 220) return false;
    static const QRegularExpression component(u"\\A[A-Za-z0-9_][A-Za-z0-9._+-]{0,119}\\z"_s);
    const auto parts = path.split(QLatin1Char('/'));
    for (const auto &part : parts) {
        if (!component.match(part).hasMatch()) return false;
    }
    return true;
}

bool readRegularFd(int fd, qint64 maxBytes, bool allowEmpty, QByteArray &out)
{
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes)
        return false;
    out.clear();
    out.reserve(static_cast<qsizetype>(st.st_size));
    std::array<char, 16384> buf{};
    qint64 total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        total += n;
        if (total > maxBytes) return false;
        out.append(buf.data(), static_cast<qsizetype>(n));
    }
    return allowEmpty || total > 0;
}

struct ManagedDigestEntry {
    off_t size = 0;
    timespec mtim{};
    timespec ctim{};
    qint64 recordedWallNs = 0;
    QByteArray hexDigest;
};

qint64 realtimeNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

qint64 timespecToNs(const timespec &ts)
{
    return static_cast<qint64>(ts.tv_sec) * 1000000000LL + static_cast<qint64>(ts.tv_nsec);
}

bool managedStatMatches(const ManagedDigestEntry &entry, const struct stat &st)
{
    constexpr qint64 kRacyThresholdNs = 20LL * 1000 * 1000;
    const qint64 latestTouchNs = std::max(timespecToNs(st.st_mtim), timespecToNs(st.st_ctim));
    if (entry.recordedWallNs - latestTouchNs < kRacyThresholdNs) return false;
    return entry.size == st.st_size
        && entry.mtim.tv_sec == st.st_mtim.tv_sec && entry.mtim.tv_nsec == st.st_mtim.tv_nsec
        && entry.ctim.tv_sec == st.st_ctim.tv_sec && entry.ctim.tv_nsec == st.st_ctim.tv_nsec;
}

bool hashRegularFd(int fd, qint64 maxBytes, QByteArray &hexDigest)
{
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes)
        return false;

    const QPair<quint64, quint64> key{static_cast<quint64>(st.st_dev), static_cast<quint64>(st.st_ino)};
    static std::mutex cacheMutex;
    static QHash<QPair<quint64, quint64>, ManagedDigestEntry> cache;
    static QVector<QPair<quint64, quint64>> order;
    {
        std::scoped_lock lock(cacheMutex);
        if (const auto it = cache.constFind(key); it != cache.cend() && managedStatMatches(*it, st)) {
            hexDigest = it->hexDigest;
            return true;
        }
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    std::array<char, 65536> buf{};
    qint64 total = 0;
    for (;;) {
        const ssize_t n = ::read(fd, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) break;
        total += n;
        if (total > maxBytes) return false;
        hash.addData(QByteArrayView(buf.data(), static_cast<qsizetype>(n)));
    }
    struct stat after {};
    const bool stable = ::fstat(fd, &after) == 0 && after.st_dev == st.st_dev && after.st_ino == st.st_ino
        && after.st_size == st.st_size && after.st_mtim.tv_sec == st.st_mtim.tv_sec
        && after.st_mtim.tv_nsec == st.st_mtim.tv_nsec && after.st_ctim.tv_sec == st.st_ctim.tv_sec
        && after.st_ctim.tv_nsec == st.st_ctim.tv_nsec;
    hexDigest = hash.result().toHex();
    if (stable) {
        const qint64 nowNs = realtimeNowNs();
        std::scoped_lock lock(cacheMutex);
        if (!cache.contains(key)) {
            if (order.size() >= 1024) cache.remove(order.takeFirst());
            order.append(key);
        }
        cache.insert(key, ManagedDigestEntry{after.st_size, after.st_mtim, after.st_ctim, nowNs, hexDigest});
    }
    return true;
}

bool verifyDirectoryTreeContainsOnlyExpected(int dirFd, const QString &prefix,
                                             const QSet<QString> &expectedFiles,
                                             const QSet<QString> &expectedDirs,
                                             int depth, int &entryCount, int maxEntries)
{
    if (depth > 16) return false;
    const int dupFd = ::fcntl(dirFd, F_DUPFD_CLOEXEC, 0);
    if (dupFd < 0) return false;
    DIR *dir = ::fdopendir(dupFd);
    if (!dir) {
        ::close(dupFd);
        return false;
    }
    bool ok = true;
    for (;;) {
        errno = 0;
        const struct dirent *ent = ::readdir(dir);
        if (!ent) {
            if (errno != 0) ok = false;
            break;
        }
        if (std::strcmp(ent->d_name, ".") == 0 || std::strcmp(ent->d_name, "..") == 0) continue;
        if (++entryCount > maxEntries) { ok = false; break; }
        const QString name = QFile::decodeName(ent->d_name);
        const QString rel = prefix.isEmpty() ? name : (prefix + QLatin1Char('/') + name);
        struct stat st {};
        if (::fstatat(dirFd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) { ok = false; break; }
        if (S_ISDIR(st.st_mode)) {
            if (!expectedDirs.contains(rel)) { ok = false; break; }
            ScopedFd subDir(::openat(dirFd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!subDir.valid()
                || !verifyDirectoryTreeContainsOnlyExpected(subDir.fd, rel, expectedFiles, expectedDirs,
                                                            depth + 1, entryCount, maxEntries)) {
                ok = false;
                break;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (prefix == u".release"_s) {
                if (name != u"metadata.json"_s && name != u"metadata.sig"_s && name != u"publisher.gpg"_s) {
                    ok = false;
                    break;
                }
            } else if (!expectedFiles.contains(rel)) {
                ok = false;
                break;
            }
        } else {
            ok = false;
            break;
        }
    }
    ::closedir(dir);
    return ok;
}

void killWorkerProcess(QProcess *process)
{
    if (!process) return;
#ifdef Q_OS_UNIX
    const qint64 pid = process->processId();
    if (pid > 0 && pid != static_cast<qint64>(::getpid()) && pid != static_cast<qint64>(::getpgrp())) {
        ::kill(-static_cast<pid_t>(pid), SIGTERM);
        ::kill(-static_cast<pid_t>(pid), SIGKILL);
    }
#endif
    if (process->state() != QProcess::NotRunning) process->kill();
}
}

ExtensionReleaseStore::~ExtensionReleaseStore()
{
    cancelDownload();
}

ExtensionReleaseStore::ExtensionReleaseStore(QString root) : m_root(std::move(root))
{
    static std::once_flag resources;
    std::call_once(resources, [] { Q_INIT_RESOURCE(extension_release_worker); });
    if (m_root.isEmpty() || !QFileInfo::exists(m_root)) return;
    const QDir rootDir(m_root);
    for (const auto &id : rootDir.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile f(rootDir.filePath(id + u"/active.json"_s));
        if (!f.exists()) continue;
        if (f.open(QIODevice::ReadOnly) && f.size() <= 256 * 1024) {
            const auto record = QJsonDocument::fromJson(f.readAll()).object();
            if (!manifest(id, record).isEmpty()) {
                m_records.insert(id, record);
                continue;
            }
        }
        m_unreadable.append(id);
    }
}

QString ExtensionReleaseStore::manifestInRoot(const QString &root, const QString &id, const QJsonObject &record)
{
    static const QRegularExpression identifier(u"\\A[a-z0-9][a-z0-9.-]{0,63}\\z"_s);
    static const QRegularExpression versionDir(u"\\A[0-9.]{1,40}-[0-9a-f]{32}\\z"_s);
    const auto directory = record.value("directory").toString();
    if (root.isEmpty() || !identifier.match(id).hasMatch() || !versionDir.match(directory).hasMatch())
        return {};
    const auto path = QDir(root).filePath(id + '/' + directory + '/' + id + u".extension.json"_s);
    if (QFileInfo(path).canonicalFilePath() != path) return {};
    return path;
}

QString ExtensionReleaseStore::manifest(const QString &id, const QJsonObject &record) const
{
    return manifestInRoot(m_root, id, record);
}

bool ExtensionReleaseStore::verifyManagedFiles(const QString &id, const QJsonObject &record) const
{
    return verifyManagedFilesInRoot(m_root, id, record);
}

bool ExtensionReleaseStore::verifyManagedFilesInRoot(const QString &root, const QString &id, const QJsonObject &record)
{
    constexpr qint64 metaLimit = 256LL << 10;
    constexpr qint64 entryLimit = 32LL << 20;
    constexpr int fileLimit = 256;
    static const QRegularExpression sha256Pattern(u"\\A[a-f0-9]{64}\\z"_s);

    const QString manifestPath = manifestInRoot(root, id, record);
    if (manifestPath.isEmpty()) return false;
    const QString versionDirPath = QFileInfo(manifestPath).absolutePath();
    if (QFileInfo(versionDirPath).canonicalFilePath() != versionDirPath) return false;

    const QString expectedMetaDigest = record.value(u"installed_digest"_s).toString();
    if (!sha256Pattern.match(expectedMetaDigest).hasMatch()) return false;

    ScopedFd versionDir(::open(QFile::encodeName(versionDirPath).constData(),
                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!versionDir.valid()) return false;

    ScopedFd releaseDir(::openat(versionDir.fd, ".release", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!releaseDir.valid()) return false;

    ScopedFd metaFd(::openat(releaseDir.fd, "metadata.json", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (!metaFd.valid()) return false;

    QByteArray metaBytes;
    if (!readRegularFd(metaFd.fd, metaLimit, false, metaBytes)) return false;
    if (QCryptographicHash::hash(metaBytes, QCryptographicHash::Sha256).toHex() != expectedMetaDigest.toLatin1())
        return false;

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(metaBytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) return false;
    const QJsonObject meta = doc.object();
    const QString expectedVersion = record.value(u"version"_s).toString();
    if (meta.value(u"format"_s).toString() != u"muzaiten-release/1"_s || meta.value(u"id"_s).toString() != id
        || (!expectedVersion.isEmpty() && meta.value(u"version"_s).toString() != expectedVersion))
        return false;

    const QJsonValue filesValue = meta.value(u"files"_s);
    if (!filesValue.isObject()) return false;
    const QJsonObject files = filesValue.toObject();
    if (files.isEmpty() || files.size() > fileLimit || !files.contains(id + u".extension.json"_s))
        return false;

    QSet<QString> expectedFiles;
    QSet<QString> expectedDirs{u".release"_s};
    for (auto it = files.constBegin(); it != files.constEnd(); ++it) {
        const QString relPath = it.key();
        if (!validSafeRelativePath(relPath) || !it.value().isString()) return false;
        const QString expectedDigest = it.value().toString();
        if (!sha256Pattern.match(expectedDigest).hasMatch()) return false;
        expectedFiles.insert(relPath);

        const QStringList parts = relPath.split(QLatin1Char('/'));
        int currentDirFd = versionDir.fd;
        ScopedFd ownedDir;
        QString dirPrefix;
        for (qsizetype i = 0; i + 1 < parts.size(); ++i) {
            dirPrefix = dirPrefix.isEmpty() ? parts.at(i) : (dirPrefix + QLatin1Char('/') + parts.at(i));
            expectedDirs.insert(dirPrefix);
            const QByteArray name = parts.at(i).toUtf8();
            ScopedFd nextDir(::openat(currentDirFd, name.constData(),
                                      O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
            if (!nextDir.valid()) return false;
            ownedDir = std::move(nextDir);
            currentDirFd = ownedDir.fd;
        }
        const QByteArray leaf = parts.last().toUtf8();
        ScopedFd fileFd(::openat(currentDirFd, leaf.constData(),
                                 O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
        if (!fileFd.valid()) return false;

        QByteArray actualDigest;
        if (!hashRegularFd(fileFd.fd, entryLimit, actualDigest)) return false;
        if (actualDigest != expectedDigest.toLatin1()) return false;
    }
    int entryCount = 0;
    return verifyDirectoryTreeContainsOnlyExpected(
        versionDir.fd, {}, expectedFiles, expectedDirs, 0, entryCount, fileLimit + 64);
}

QStringList ExtensionReleaseStore::directories() const
{
    QStringList result;
    for (auto it = m_records.begin(); it != m_records.end(); ++it) {
        const auto path = manifest(it.key(), it.value().toObject());
        if (!path.isEmpty()) result.append(QFileInfo(path).absolutePath());
    }
    return result;
}

bool ExtensionReleaseStore::save(const QString &id, const QJsonObject &record)
{
    if (manifest(id, record).isEmpty()) return false;
    const auto prior = m_records.value(id).toObject();
    const auto active = QDir(m_root).filePath(id + u"/active.json"_s);
    QLockFile writer(QDir(m_root).filePath(id + u"/release.lock"_s));
    writer.setStaleLockTime(0);
    if (!writer.tryLock(0)) return false;
    QFile current(active);
    if (current.exists()) {
        if (!m_records.contains(id) || !current.open(QIODevice::ReadOnly) || current.size() > 256 * 1024
            || QJsonDocument::fromJson(current.readAll()).object() != prior) return false;
    } else if (m_records.contains(id)) return false;
    if (prior == record) return true;
    QSaveFile f(active);
    const auto data = QJsonDocument(record).toJson(QJsonDocument::Compact);
    if (!f.open(QIODevice::WriteOnly) || f.write(data) != data.size() || !f.commit()) return false;
    const int directory = ::open(QFile::encodeName(QFileInfo(f.fileName()).absolutePath()).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    const bool durable = directory >= 0 && ::fsync(directory) == 0;
    if (directory >= 0) ::close(directory);
    m_records.insert(id, record);
    const auto previous = prior.value("previous").toString();
    if (durable && !previous.isEmpty() && previous != record.value("previous").toString()
        && previous != record.value("directory").toString()) {
        const auto obsolete = manifest(id, {{"directory", previous}});
        if (!obsolete.isEmpty()) QDir(QFileInfo(obsolete).absolutePath()).removeRecursively();
    }
    return durable;
}

void ExtensionReleaseStore::cancelDownload()
{
    const auto workers = std::exchange(m_workers, {});
    for (const auto &worker : workers) {
        if (worker) killWorkerProcess(worker.data());
    }
}

void ExtensionReleaseStore::prepare(QObject *owner, QString operation, const QJsonObject &choices,
                                    const QStringList &local, std::function<void(QJsonObject)> done)
{
    QFile script(u":/release/release_worker.py"_s);
    if (m_root.isEmpty() || !script.open(QIODevice::ReadOnly)) {
        done({{"error", u"Managed extension installer unavailable"_s}});
        return;
    }
    QJsonObject req{{"operation", operation}, {"root", m_root}, {"records", m_records},
                    {"host_version", QString::fromLatin1(muzaiten::buildVersion)},
                    {"local", QJsonArray::fromStringList(local + m_unreadable)}};
    for (const auto key : {"archive", "signature", "id", "confirm_key", "confirm_unsigned"})
        if (choices.contains(key)) req.insert(key, choices.value(key));
#ifdef MUZAITEN_RELEASE_FIXTURES
    req.insert("policy", QJsonObject{{"key", qEnvironmentVariable("MUZAITEN_FIXTURE_CERTIFICATE")},
                                    {"fingerprint", qEnvironmentVariable("MUZAITEN_FIXTURE_FINGERPRINT")},
                                    {"test_origin", qEnvironmentVariable("MUZAITEN_FIXTURE_RELEASE_ORIGIN")},
                                    {"interrupt_version", qEnvironmentVariable("MUZAITEN_FIXTURE_INTERRUPT_VERSION")}});
#endif
    m_workers.removeIf([](const QPointer<QProcess> &p) { return p.isNull(); });
    auto *process = new QProcess(owner);
    m_workers.append(process);
    QProcessEnvironment environment;
    environment.insert("PATH", "/usr/bin:/bin");
    environment.insert("LC_ALL", "C.UTF-8");
    process->setProcessEnvironment(environment);
#ifdef Q_OS_UNIX
    const pid_t parentPid = ::getpid();
    process->setChildProcessModifier([parentPid] {
        ::setpgid(0, 0);
#ifdef __linux__
        ::prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (::getppid() != parentPid) ::_exit(127);
#endif
    });
#endif
    QObject::connect(process, &QProcess::started, owner, [process, data = QJsonDocument(req).toJson()] {
        process->write(data);
        process->closeWriteChannel();
    });
    QObject::connect(process, &QProcess::errorOccurred, owner, [process, done](QProcess::ProcessError error) {
        if (error != QProcess::FailedToStart) return;
        process->deleteLater();
        done({{"error", u"Cannot start the isolated release verifier"_s}});
    });
    QObject::connect(process, &QProcess::finished, owner, [process, done](int code, QProcess::ExitStatus status) {
        const auto result = QJsonDocument::fromJson(process->readAllStandardOutput()).object();
        process->deleteLater();
        if (code || status != QProcess::NormalExit || result.isEmpty())
            done({{"error", u"The isolated release verifier did not finish"_s}});
        else done(result);
    });
    QTimer::singleShot(60000, process, [process] { killWorkerProcess(process); });
    process->start(u"/usr/bin/python3"_s, {u"-ISB"_s, u"-c"_s, QString::fromUtf8(script.readAll())});
}
