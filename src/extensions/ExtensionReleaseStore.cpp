#include "extensions/ExtensionReleaseStore.h"
#include "core/Version.h"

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
#include <mutex>
#include <fcntl.h>
#include <unistd.h>

using namespace Qt::StringLiterals;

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
