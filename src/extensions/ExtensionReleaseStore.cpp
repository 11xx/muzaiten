#include "extensions/ExtensionReleaseStore.h"
#include "core/Version.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTimer>
#include <array>
#include <cerrno>
#include <mutex>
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

bool hashRegularFd(int fd, qint64 maxBytes, QByteArray &hexDigest)
{
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || st.st_size > maxBytes)
        return false;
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
    hexDigest = hash.result().toHex();
    return true;
}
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

QString ExtensionReleaseStore::manifest(const QString &id, const QJsonObject &record) const
{
    static const QRegularExpression identifier(u"\\A[a-z0-9][a-z0-9.-]{0,63}\\z"_s);
    static const QRegularExpression versionDir(u"\\A[0-9.]{1,40}-[0-9a-f]{32}\\z"_s);
    const auto directory = record.value("directory").toString();
    if (m_root.isEmpty() || !identifier.match(id).hasMatch() || !versionDir.match(directory).hasMatch())
        return {};
    const auto path = QDir(m_root).filePath(id + '/' + directory + '/' + id + u".extension.json"_s);
    if (QFileInfo(path).canonicalFilePath() != path) return {};
    return path;
}

bool ExtensionReleaseStore::verifyManagedFiles(const QString &id, const QJsonObject &record) const
{
    constexpr qint64 metaLimit = 256LL << 10;
    constexpr qint64 entryLimit = 32LL << 20;
    constexpr int fileLimit = 256;
    static const QRegularExpression sha256Pattern(u"\\A[a-f0-9]{64}\\z"_s);

    const QString manifestPath = manifest(id, record);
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

    for (auto it = files.constBegin(); it != files.constEnd(); ++it) {
        const QString relPath = it.key();
        if (!validSafeRelativePath(relPath) || !it.value().isString()) return false;
        const QString expectedDigest = it.value().toString();
        if (!sha256Pattern.match(expectedDigest).hasMatch()) return false;

        const QStringList parts = relPath.split(QLatin1Char('/'));
        int currentDirFd = versionDir.fd;
        ScopedFd ownedDir;
        for (qsizetype i = 0; i + 1 < parts.size(); ++i) {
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
    return true;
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
    const int directory = ::open(QFile::encodeName(QFileInfo(f.fileName()).absolutePath()).constData(), O_DIRECTORY | O_CLOEXEC);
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
    if (m_download) m_download->kill();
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
    auto *process = new QProcess(owner);
    if (operation != u"install") m_download = process;
    QProcessEnvironment environment;
    environment.insert("PATH", "/usr/bin:/bin");
    environment.insert("LC_ALL", "C.UTF-8");
    process->setProcessEnvironment(environment);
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
    QTimer::singleShot(60000, process, [process] { process->kill(); });
    process->start(u"/usr/bin/python3"_s, {u"-ISB"_s, u"-c"_s, QString::fromUtf8(script.readAll())});
}
