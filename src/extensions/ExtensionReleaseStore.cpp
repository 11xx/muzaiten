#include "extensions/ExtensionReleaseStore.h"
#include "runtime/JsonQt.h"
#include "extensions/ExtensionReleaseWorkerEmbed.h"
#include "core/Version.h"
#include "native/EventLoop.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Process.h"
#include "native/ThreadPool.h"

#include <QHash>
#include <QSet>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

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

constexpr bool isAsciiAlpha(char16_t u) noexcept
{
    return (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z');
}

constexpr bool isAsciiDigit(char16_t u) noexcept
{
    return u >= u'0' && u <= u'9';
}

constexpr bool isLowerAlnum(char16_t u) noexcept
{
    return (u >= u'a' && u <= u'z') || isAsciiDigit(u);
}

constexpr bool isLowerHex(char16_t u) noexcept
{
    return isAsciiDigit(u) || (u >= u'a' && u <= u'f');
}

bool isValidIdentifier(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 64 || !isLowerAlnum(s[0].unicode())) return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (!isLowerAlnum(u) && u != u'.' && u != u'-') return false;
    }
    return true;
}

bool isValidVersionDir(QStringView s) noexcept
{
    // \A[0-9.]{1,40}-[0-9a-f]{32}\z
    const qsizetype dash = s.lastIndexOf(u'-');
    if (dash < 1 || dash > 40 || s.size() - dash - 1 != 32) return false;
    for (qsizetype i = 0; i < dash; ++i) {
        const char16_t u = s[i].unicode();
        if (!isAsciiDigit(u) && u != u'.') return false;
    }
    for (qsizetype i = dash + 1; i < s.size(); ++i) {
        if (!isLowerHex(s[i].unicode())) return false;
    }
    return true;
}

bool isLowerHex64(QStringView s) noexcept
{
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        if (!isLowerHex(c.unicode())) return false;
    }
    return true;
}

bool validSafeRelativePath(const QString &path)
{
    if (path.isEmpty() || path.size() > 220) return false;
    const auto parts = path.split(QLatin1Char('/'));
    for (const auto &part : parts) {
        if (part.isEmpty() || part.size() > 120) return false;
        const char16_t first = part[0].unicode();
        if (!isAsciiAlpha(first) && !isAsciiDigit(first) && first != u'_') return false;
        for (qsizetype i = 1; i < part.size(); ++i) {
            const char16_t u = part[i].unicode();
            if (!isAsciiAlpha(u) && !isAsciiDigit(u) && u != u'.' && u != u'_' && u != u'+' && u != u'-') {
                return false;
            }
        }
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

    muzaiten::native::Sha256Hasher hash;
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
        hash.update(std::string_view(buf.data(), static_cast<size_t>(n)));
    }
    struct stat after {};
    const bool stable = ::fstat(fd, &after) == 0 && after.st_dev == st.st_dev && after.st_ino == st.st_ino
        && after.st_size == st.st_size && after.st_mtim.tv_sec == st.st_mtim.tv_sec
        && after.st_mtim.tv_nsec == st.st_mtim.tv_nsec && after.st_ctim.tv_sec == st.st_ctim.tv_sec
        && after.st_ctim.tv_nsec == st.st_ctim.tv_nsec;
    const std::string hex = hash.finalizeHex();
    hexDigest = QByteArray(hex.data(), static_cast<qsizetype>(hex.size()));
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
        const QString name = QString::fromUtf8(ent->d_name);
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

std::string canonicalString(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto canon = std::filesystem::canonical(path, ec);
    return ec ? std::string{} : canon.string();
}
} // namespace

ExtensionReleaseStore::~ExtensionReleaseStore()
{
    cancelDownload();
}

ExtensionReleaseStore::ExtensionReleaseStore(QString root) : m_root(std::move(root))
{
    if (m_root.isEmpty()) return;
    std::error_code ec;
    const std::filesystem::path rootFs(m_root.toStdString());
    if (!std::filesystem::is_directory(rootFs, ec) || ec) return;
    for (const auto &entry : std::filesystem::directory_iterator(rootFs, ec)) {
        if (ec) break;
        std::error_code dirEc;
        if (!entry.is_directory(dirEc) || dirEc) continue;
        const QString id = QString::fromStdString(entry.path().filename().string());
        const auto activePath = entry.path() / "active.json";
        std::error_code existsEc;
        if (!std::filesystem::exists(activePath, existsEc) || existsEc) continue;
        const auto content = muzaiten::native::readFileText(activePath, 256 * 1024);
        if (content) {
            const auto parsed = muzaiten::native::parseJson(*content);
            if (parsed && parsed->is_object() && !manifest(id, *parsed).isEmpty()) {
                m_records[muzaiten::jsonqt::jstr(id)] = *parsed;
                continue;
            }
        }
        m_unreadable.append(id);
    }
}

QString ExtensionReleaseStore::manifestInRoot(const QString &root, const QString &id, const muzaiten::native::Json &record)
{
    const auto directory = muzaiten::jsonqt::qstr(record, "directory");
    if (root.isEmpty() || !isValidIdentifier(id) || !isValidVersionDir(directory))
        return {};
    const auto fsPath = std::filesystem::path(root.toStdString())
        / id.toStdString() / directory.toStdString() / (id.toStdString() + ".extension.json");
    const std::string expected = fsPath.string();
    if (canonicalString(fsPath) != expected) return {};
    return QString::fromStdString(expected);
}

QString ExtensionReleaseStore::manifest(const QString &id, const muzaiten::native::Json &record) const
{
    return manifestInRoot(m_root, id, record);
}

bool ExtensionReleaseStore::verifyManagedFiles(const QString &id, const muzaiten::native::Json &record) const
{
    return verifyManagedFilesInRoot(m_root, id, record);
}

bool ExtensionReleaseStore::verifyManagedFilesInRoot(const QString &root, const QString &id, const muzaiten::native::Json &record)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    constexpr qint64 metaLimit = 256LL << 10;
    constexpr qint64 entryLimit = 32LL << 20;
    constexpr int fileLimit = 256;

    const QString manifestPath = manifestInRoot(root, id, record);
    if (manifestPath.isEmpty()) return false;
    const auto versionDirFs = std::filesystem::path(manifestPath.toStdString()).parent_path();
    if (canonicalString(versionDirFs) != versionDirFs.string()) return false;

    const QString expectedMetaDigest = jsonqt::qstr(record, "installed_digest");
    if (!isLowerHex64(expectedMetaDigest)) return false;

    ScopedFd versionDir(::open(versionDirFs.c_str(),
                               O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!versionDir.valid()) return false;

    ScopedFd releaseDir(::openat(versionDir.fd, ".release", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    if (!releaseDir.valid()) return false;

    ScopedFd metaFd(::openat(releaseDir.fd, "metadata.json", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC));
    if (!metaFd.valid()) return false;

    QByteArray metaBytes;
    if (!readRegularFd(metaFd.fd, metaLimit, false, metaBytes)) return false;
    const std::string actualMetaHex = muzaiten::native::sha256Hex(
        std::string_view(metaBytes.constData(), static_cast<size_t>(metaBytes.size())));
    if (QByteArray(actualMetaHex.data(), static_cast<qsizetype>(actualMetaHex.size()))
        != expectedMetaDigest.toLatin1())
        return false;

    const auto parsedMeta = jsonqt::parseJsonObject(metaBytes);
    if (!parsedMeta) return false;
    const Json &meta = *parsedMeta;
    const QString expectedVersion = jsonqt::qstr(record, "version");
    if (muzaiten::native::getString(meta, "format") != "muzaiten-release/1" || jsonqt::qstr(meta, "id") != id
        || (!expectedVersion.isEmpty() && jsonqt::qstr(meta, "version") != expectedVersion))
        return false;

    const Json *filesPtr = muzaiten::native::getObject(meta, "files");
    if (filesPtr == nullptr) return false;
    const Json &files = *filesPtr;
    if (files.empty() || static_cast<int>(files.size()) > fileLimit
        || !files.contains(jsonqt::jstr(id + u".extension.json"_s)))
        return false;

    QSet<QString> expectedFiles;
    QSet<QString> expectedDirs{u".release"_s};
    for (auto it = files.begin(); it != files.end(); ++it) {
        const QString relPath = QString::fromStdString(it.key());
        if (!validSafeRelativePath(relPath) || !it.value().is_string()) return false;
        const QString expectedDigest = jsonqt::qstrVal(it.value());
        if (!isLowerHex64(expectedDigest)) return false;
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
    if (!m_records.is_object()) return result;
    for (auto it = m_records.begin(); it != m_records.end(); ++it) {
        const auto path = manifest(QString::fromStdString(it.key()), it.value());
        if (!path.isEmpty()) {
            result.append(QString::fromStdString(std::filesystem::path(path.toStdString()).parent_path().string()));
        }
    }
    return result;
}

bool ExtensionReleaseStore::save(const QString &id, const muzaiten::native::Json &record)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    if (manifest(id, record).isEmpty()) return false;
    const std::string idKey = jsonqt::jstr(id);
    const Json prior = jsonqt::fieldObject(m_records, idKey);
    const auto extDir = std::filesystem::path(m_root.toStdString()) / idKey;
    const auto activeFs = extDir / "active.json";
    muzaiten::native::LockFile writer(extDir / "release.lock");
    writer.setStaleLockTimeMs(0);
    if (!writer.tryLock()) return false;
    std::error_code existsEc;
    if (std::filesystem::exists(activeFs, existsEc) && !existsEc) {
        if (!m_records.contains(idKey)) return false;
        const auto existing = muzaiten::native::readFileText(activeFs, 256 * 1024);
        if (!existing) return false;
        const auto parsed = muzaiten::native::parseJson(*existing);
        const Json parsedObj = (parsed && parsed->is_object()) ? *parsed : Json::object();
        if (parsedObj != prior) return false;
    } else if (m_records.contains(idKey)) return false;
    if (prior == record) return true;
    const std::string data = muzaiten::native::dumpJson(record);
    const bool durable = muzaiten::native::atomicWriteFile(activeFs, std::string_view(data), 0644).has_value();
    if (!durable) return false;
    m_records[idKey] = record;
    const auto previous = jsonqt::qstr(prior, "previous");
    if (!previous.isEmpty() && previous != jsonqt::qstr(record, "previous")
        && previous != jsonqt::qstr(record, "directory")) {
        const auto obsolete = manifest(id, Json{{"directory", jsonqt::jstr(previous)}});
        if (!obsolete.isEmpty()) {
            std::error_code rmEc;
            std::filesystem::remove_all(std::filesystem::path(obsolete.toStdString()).parent_path(), rmEc);
        }
    }
    return true;
}

void ExtensionReleaseStore::cancelDownload()
{
    const auto cancels = std::exchange(m_workerCancels, {});
    for (const auto &flag : cancels) {
        if (flag) flag->store(true, std::memory_order_release);
    }
}

void ExtensionReleaseStore::prepare(muzaiten::native::AliveToken owner, QString operation, const muzaiten::native::Json &choices,
                                    const QStringList &local, std::function<void(muzaiten::native::Json)> done)
{
    namespace jsonqt = muzaiten::jsonqt;
    using muzaiten::native::Json;
    const auto embedded = muzaiten::extensions::embeddedExtensionReleaseWorker();
    const QByteArray scriptBytes(reinterpret_cast<const char *>(embedded.data()),
                                 static_cast<qsizetype>(embedded.size()));
    if (m_root.isEmpty() || scriptBytes.isEmpty()) {
        done(Json{{"error", "Managed extension installer unavailable"}});
        return;
    }
    Json req{
        {"operation", jsonqt::jstr(operation)},
        {"root", jsonqt::jstr(m_root)},
        {"records", m_records},
        {"host_version", std::string(muzaiten::buildVersion)},
        {"local", jsonqt::toJsonStringArray(local + m_unreadable)},
    };
    for (const char *key : {"archive", "signature", "id", "confirm_key", "confirm_unsigned"}) {
        if (const Json *val = muzaiten::native::findField(choices, key); val != nullptr) {
            req[key] = *val;
        }
    }
#ifdef MUZAITEN_RELEASE_FIXTURES
    req["policy"] = Json{
        {"key", jsonqt::jstr(qEnvironmentVariable("MUZAITEN_FIXTURE_CERTIFICATE"))},
        {"fingerprint", jsonqt::jstr(qEnvironmentVariable("MUZAITEN_FIXTURE_FINGERPRINT"))},
        {"test_origin", jsonqt::jstr(qEnvironmentVariable("MUZAITEN_FIXTURE_RELEASE_ORIGIN"))},
        {"interrupt_version", jsonqt::jstr(qEnvironmentVariable("MUZAITEN_FIXTURE_INTERRUPT_VERSION"))},
    };
#endif

    m_workerCancels.removeIf([](const std::shared_ptr<std::atomic<bool>> &f) {
        return !f || f->load(std::memory_order_acquire);
    });
    auto cancelFlag = std::make_shared<std::atomic<bool>>(false);
    m_workerCancels.append(cancelFlag);

    const bool hasOwner = !owner.isEmpty();
    auto *ownerLoop = &muzaiten::native::EventLoop::requireCurrent();

    std::string stdinStr = muzaiten::native::dumpJson(req);
    std::string scriptStr(scriptBytes.constData(), static_cast<size_t>(scriptBytes.size()));

    muzaiten::native::ThreadPool::global().submitDetached(
        [ownerLoop, owner = std::move(owner), hasOwner, cancelFlag, stdinStr = std::move(stdinStr),
         scriptStr = std::move(scriptStr), done = std::move(done)]() mutable {
            muzaiten::native::ProcessSpec spec;
            spec.executable = "/usr/bin/python3";
            spec.args = {"-ISB", "-c", std::move(scriptStr)};
            spec.inheritEnvironment = false;
            spec.env = {{"PATH", "/usr/bin:/bin"}, {"LC_ALL", "C.UTF-8"}};
            spec.newProcessGroup = true;
            spec.killOnParentDeath = true;

            const auto res = muzaiten::native::runSync(
                spec,
                std::chrono::milliseconds(60000),
                stdinStr,
                16 * 1024 * 1024,
                [cancelFlag, hasOwner, owner]() {
                    return cancelFlag->load(std::memory_order_acquire) || (hasOwner && !owner.alive());
                });

            Json reply;
            if (!res.error.empty()) {
                reply = Json{{"error", "Cannot start the isolated release verifier"}};
            } else {
                const auto parsed = muzaiten::native::parseJson(res.stdoutData);
                if (!res.ok() || !parsed || !parsed->is_object() || parsed->empty()) {
                    reply = Json{{"error", "The isolated release verifier did not finish"}};
                } else {
                    reply = *parsed;
                }
            }

            if (hasOwner) {
                if (!owner.alive()) return;
                muzaiten::native::postGuarded(*ownerLoop, owner, [done = std::move(done), reply = std::move(reply)]() mutable {
                    if (done) done(std::move(reply));
                });
            } else {
                ownerLoop->post([done = std::move(done), reply = std::move(reply)]() mutable {
                    if (done) done(std::move(reply));
                });
            }
        });
}
