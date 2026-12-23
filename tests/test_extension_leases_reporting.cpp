#include "app/AppCore.h"
#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "TestJsonQt.h"
#include "core/MediaRef.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "TestSqlUtilQt.h"
#include "domain/CoreStore.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionMediaResolver.h"
#include "extensions/ExtensionOutbox.h"
#include "extensions/ExtensionProcess.h"
#include "mpris/MprisService.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include <any>
#include <QMutex>
#include <QTimer>
#define private public
#include "playback/GStreamerPlaybackBackend.h"
#undef private
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"
#include "runtime/QueueSession.h"
#include "runtime/RuntimeHost.h"
#include "scrobble/HistoryWriter.h"
#include "scrobble/ListenTracker.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QScopeGuard>
#include <QSemaphore>
#include "NativeSignalSpy.h"
#include "NativeSignalSpy.h"
#include <QSignalSpy>
#include "NativeTestSockets.h"
#include <QTemporaryDir>
#include <QThreadPool>
#include <QElapsedTimer>
#include <QTest>
#include <QUuid>

#include <algorithm>
#include <chrono>
#include <sqlite3.h>
#include <csignal>
#include <memory>
#include <optional>
#include <utility>
#include <sqlite3.h>

using namespace Qt::StringLiterals;
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

QJsonObject toQObj(const muzaiten::native::Json &j)
{
    return QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(j)).object();
}

muzaiten::native::Json fromQObj(const QJsonObject &o)
{
    return muzaiten::jsonqt::parseJsonObject(QJsonDocument(o).toJson(QJsonDocument::Compact))
        .value_or(muzaiten::native::Json::object());
}

QString e1bFixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_E1B_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(u"../../tests/fixtures/extension_e1b_fixture.py"_s)).canonicalFilePath()
        : override;
}

QString v1FixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_EXTENSION_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(u"../../tests/fixtures/extension_fixture.py"_s)).canonicalFilePath()
        : override;
}

QString secretsFixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_SECRETS_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(u"../../tests/fixtures/extension_secrets_fixture.py"_s)).canonicalFilePath()
        : override;
}

class FakeBackend final : public PlaybackBackend {
public:
    FakeBackend() = default;
    void setProfile(const PlaybackProfile &) override {}
    void setTimingAttempt(std::uint64_t attempt) override { m_timingAttempt = attempt; }
    void play(const std::string &url) override
    {
        noteTransportRequest();
        m_current = QString::fromStdString(url);
        m_hasSource = !url.empty();
        m_position = 0;
        playUrls.append(m_current);
        setState(State::Playing);
        emit positionChanged(0);
    }
    void loadPaused(const std::string &url) override
    {
        noteTransportRequest();
        m_current = QString::fromStdString(url);
        m_hasSource = !url.empty();
        m_position = 0;
        playUrls.append(m_current);
        setState(State::Paused);
    }
    void prepareNext(const std::string &url) override
    {
        m_prepared = QString::fromStdString(url);
    }
    void setServiceStreamInfo(const std::string &, const ServiceStreamInfo &info) override
    {
        if (allowServiceHandoff && info.readFinished) info.readFinished();
    }
    bool canArmServiceHandoff() const override { return allowServiceHandoff; }
    bool armServiceHandoff(std::uint64_t generation, std::uint64_t attempt) override
    {
        if (!allowServiceHandoff) return false;
        m_handoffArmed = true;
        m_armedGeneration = generation;
        m_armedAttempt = attempt;
        return true;
    }
    void withdrawServiceHandoff() override
    {
        m_handoffArmed = false;
        m_armedGeneration = 0;
        m_armedAttempt = 0;
    }
    void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool) override
    {
        if (allowServiceHandoff) {
            m_preparedOpeningUrl = QString::fromStdString(url);
            m_preparedOpeningKey = QString::fromStdString(info.openingKey);
            if (info.readFinished) info.readFinished();
            if (!info.openingKey.empty()) emit serviceOpeningReady(info.openingKey);
        }
    }
    bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey) const override
    {
        return allowServiceHandoff && QString::fromStdString(url) == m_preparedOpeningUrl
            && (openingKey.empty() || QString::fromStdString(openingKey) == m_preparedOpeningKey);
    }
    void discardPreparedServiceOpening() override
    {
        m_preparedOpeningUrl.clear();
        m_preparedOpeningKey.clear();
    }
    void pause() override
    {
        if (m_hasSource) setState(State::Paused);
    }
    void resume() override
    {
        if (m_hasSource) setState(State::Playing);
    }
    void stop() override
    {
        noteTransportRequest();
        m_hasSource = false;
        m_current.clear();
        m_prepared.clear();
        m_position = 0;
        setState(State::Stopped);
    }
    void seek(std::int64_t positionMs) override
    {
        noteTransportRequest();
        m_position = std::max<qint64>(0, positionMs);
        seeks.append(m_position);
        emit positionChanged(m_position);
    }
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return m_hasSource; }
    std::int64_t position() const override { return m_position; }
    std::int64_t duration() const override { return 180000; }

    void advancePosition(qint64 posMs)
    {
        m_position = posMs;
        emit positionChanged(posMs);
    }
    void triggerAboutToNeedNext() { emit aboutToNeedNext(); }
    void triggerFirstAudio() { emit firstAudioRendered(std::exchange(m_timingAttempt, 0)); }
    void triggerGaplessAdvance()
    {
        if (allowServiceHandoff && m_prepared.isEmpty() && !m_preparedOpeningUrl.isEmpty()) {
            m_current = m_preparedOpeningUrl;
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            m_handoffArmed = false;
        } else {
            m_current = m_prepared;
            m_prepared.clear();
        }
        emit preparedTrackStarted();
    }
    void triggerNaturalEnd() { emit finished(); }

    QString m_current;
    QString m_prepared;
    QString m_preparedOpeningUrl;
    QString m_preparedOpeningKey;
    QVector<QString> playUrls;
    QVector<qint64> seeks;
    State m_state = State::Stopped;
    bool m_hasSource = false;
    bool allowServiceHandoff = false;
    bool m_handoffArmed = false;
    quint64 m_armedGeneration = 0;
    quint64 m_armedAttempt = 0;
    qint64 m_position = 0;
    quint64 m_timingAttempt = 0;

private:
    void setState(State next)
    {
        if (m_state == next) return;
        m_state = next;
        emit stateChanged(next);
    }
};

QVector<QJsonObject> readJsonl(const QString &path)
{
    QVector<QJsonObject> rows;
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) return rows;
    for (const auto &line : file.readAll().split('\n')) {
        if (line.trimmed().isEmpty()) continue;
        rows.append(QJsonDocument::fromJson(line).object());
    }
    return rows;
}

bool vecContains(const std::vector<std::string> &v, std::string_view needle)
{
    return std::ranges::find(v, needle) != v.end();
}

QByteArray readRawFile(const QString &path)
{
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

QByteArray readRawFile(const std::string &path)
{
    return readRawFile(QString::fromStdString(path));
}

bool touchFile(const QString &path, QByteArrayView data = {})
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data.data(), data.size()) == data.size();
}

QVariant outboxQuery(const QString &path, const QString &statement, const QVariantList &arguments = {});

QVariant outboxQuery(const std::string &path, const QString &statement, const QVariantList &arguments = {})
{
    return outboxQuery(QString::fromStdString(path), statement, arguments);
}

QVariant outboxQuery(const QString &path, const QString &statement, const QVariantList &arguments)
{
    QVariant result;
    muzaiten::native::SqliteOpenOptions opts;
    opts.busyTimeoutMs = 500;
    if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts)) {
        if (auto query = db->prepare(SqlUtil::toUtf8(statement))) {
            int index = 1;
            for (const auto &argument : arguments) {
                if (!argument.isValid() || argument.isNull()) {
                    query->bindNull(index);
                } else if (argument.metaType().id() == QMetaType::QByteArray) {
                    SqlUtil::bindBlob(*query, index, argument.toByteArray());
                } else if (argument.metaType().id() == QMetaType::Int
                           || argument.metaType().id() == QMetaType::LongLong
                           || argument.metaType().id() == QMetaType::UInt
                           || argument.metaType().id() == QMetaType::ULongLong
                           || argument.metaType().id() == QMetaType::Bool) {
                    query->bind(index, argument.toLongLong());
                } else if (argument.metaType().id() == QMetaType::Double
                           || argument.metaType().id() == QMetaType::Float) {
                    query->bind(index, argument.toDouble());
                } else {
                    SqlUtil::bindText(*query, index, argument.toString());
                }
                ++index;
            }
            if (auto row = query->step(); row.has_value()) {
                if (*row) {
                    switch (sqlite3_column_type(query->raw(), 0)) {
                    case SQLITE_INTEGER:
                        result = QVariant::fromValue<qint64>(query->columnInt64(0));
                        break;
                    case SQLITE_FLOAT:
                        result = query->columnDouble(0);
                        break;
                    case SQLITE_BLOB:
                        result = SqlUtil::columnBytesQt(*query, 0);
                        break;
                    case SQLITE_TEXT:
                        result = SqlUtil::columnStringQt(*query, 0);
                        break;
                    default:
                        result = QVariant();
                        break;
                    }
                } else {
                    result = QVariant(true);
                }
            }
        }
    }
    return result;
}

QString selectedDatabase(const AppPaths::Profile &profile, const GenerationId &generation, const QString &name)
{
    return QDir(QString::fromStdString(profile.data)).filePath(u"generations/"_s + QString::fromStdString(generation.text()) + u'/' + name);
}

class WitnessFault {
public:
    explicit WitnessFault(const QString &database) : m_path(database + u".accepted"_s) {}
    ~WitnessFault() { if (m_blocked) restore(); }

    bool block()
    {
        if (!QFile::rename(m_path, m_path + u".saved"_s)) return false;
        m_blocked = true;
        return QDir().mkdir(m_path);
    }

    bool restore()
    {
        if (QFileInfo(m_path).isDir() && !QDir().rmdir(m_path)) return false;
        if (!QFile::rename(m_path + u".saved"_s, m_path)) return false;
        m_blocked = false;
        return true;
    }

private:
    QString m_path;
    bool m_blocked = false;
};

struct QueueReadBarrier {
    std::atomic_bool armed = false;
    std::atomic_bool blocked = false;
    QSemaphore entered, resume;
};

std::atomic<QueueReadBarrier *> queueReadBarrier;

int holdQueueRead(unsigned event, void *, void *statement, void *)
{
    if (event != SQLITE_TRACE_STMT) return 0;
    auto *gate = queueReadBarrier.load();
    const auto *sql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
    if (gate && sql && QByteArrayView(sql).startsWith("SELECT playlist_rid FROM ops_queue_doc WHERE role='current'")
        && gate->armed.exchange(false)) {
        gate->blocked = true;
        gate->entered.release();
        gate->resume.tryAcquire(1, 5000);
        gate->blocked = false;
    }
    return 0;
}

int traceQueueRead(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, holdQueueRead, nullptr);
}

struct HostFixture {
    QTemporaryDir dir;
    ExtensionHost::Paths paths;
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;

    HostFixture()
    {
        paths.profileRoot = dir.path().toStdString();
        paths.configRoot = dir.filePath(u"config"_s).toStdString();
        paths.manifestDirs = {dir.filePath(u"manifests"_s).toStdString()};
        paths.dataRoot = dir.filePath(u"data"_s).toStdString();
        paths.stateRoot = dir.filePath(u"state"_s).toStdString();
        paths.cacheRoot = dir.filePath(u"cache"_s).toStdString();
        paths.outboxPath = dir.filePath(u"extensions.sqlite"_s).toStdString();
        QDir().mkpath(QString::fromStdString(paths.manifestDirs.front()));
        QDir().mkpath(dir.filePath(u"bin"_s));
        QDir().mkpath(QString::fromStdString(paths.configRoot));
    }
    ~HostFixture()
    {
        close();
        closeSettings();
    }
    bool closeSettings()
    {
        bool ok = true;
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<std::optional<bool>>();
            mirror->flush({}, [flushed](bool r) { *flushed = r; });
            ok = QTest::qWaitFor([flushed] { return flushed->has_value(); }, 5000) && flushed->value();
            auto stopped = std::make_shared<bool>(false);
            auto stopConn = mirror->stopped.connectScoped([stopped] { *stopped = true; });
            mirror->stop();
            ok = QTest::qWaitFor([stopped] { return *stopped; }, 5000) && ok;
        }
        settings.reset();
        return ok;
    }
    QString stateDir(const QString &id) const { return QDir(QString::fromStdString(paths.stateRoot)).filePath(id); }
    QString cacheDir(const QString &id) const { return QDir(QString::fromStdString(paths.cacheRoot)).filePath(id); }

    bool addE1b(const QString &id, const QString &fault = {},
                const QJsonArray &required = {u"actions"_s, u"media.resolve"_s, u"playback.report"_s},
                const QJsonArray &optional = {u"connections"_s, u"lease"_s, u"library.read"_s, u"library.command"_s, u"library.files"_s},
                const QString &account = u"acct-1"_s,
                const QJsonObject &streamingCapacity = {}, bool supportsPrefetch = true)
    {
        const QString exe = dir.filePath(u"bin/"_s + id + u".py"_s);
        QFile::remove(exe);
        if (!QFile::copy(e1bFixturePath(), exe)) return false;
        if (!QFile::setPermissions(exe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        QJsonArray args{u"--id"_s, id, u"--account"_s, account};
        if (!fault.isEmpty()) { args.append(u"--fault"_s); args.append(fault); }
        QJsonArray actions{
            QJsonObject{{u"id"_s, u"lib-read"_s}, {u"label"_s, u"Read"_s}, {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}},
            QJsonObject{{u"id"_s, u"lib-command"_s}, {u"label"_s, u"Cmd"_s}, {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}},
            QJsonObject{{u"id"_s, u"invalidate-lease"_s}, {u"label"_s, u"Inv"_s}, {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}},
            QJsonObject{{u"id"_s, u"switch-account"_s}, {u"label"_s, u"Switch"_s}, {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}},
            QJsonObject{{u"id"_s, u"crash"_s}, {u"label"_s, u"Crash"_s}, {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}},
        };
        QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"E1b Synthetic"_s},
            {u"requires_features"_s, QJsonArray{u"stream-transport"_s}},
            {u"optional_features"_s, supportsPrefetch ? QJsonArray{u"streaming-capacity"_s, u"prefetch"_s}
                                                      : QJsonArray{u"streaming-capacity"_s}},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, exe}, {u"args"_s, args},
            {u"protocol_versions"_s, QJsonArray{1}}, {u"capabilities"_s, required},
            {u"optional_capabilities"_s, optional}, {u"actions"_s, actions},
        };
        if (!streamingCapacity.isEmpty()) manifest.insert(u"streaming_capacity"_s, streamingCapacity);
        QFile file(QDir(QString::fromStdString(paths.manifestDirs.front())).filePath(id + u".extension.json"_s));
        if (!file.open(QIODevice::WriteOnly)) return false;
        const auto bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return file.write(bytes) == bytes.size();
    }

    bool addV1RequiredOnly(const QString &id)
    {
        const QString exe = dir.filePath(u"bin/"_s + id + u".py"_s);
        QFile::remove(exe);
        if (!QFile::copy(v1FixturePath(), exe)) return false;
        if (!QFile::setPermissions(exe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"V1 Required Only"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, exe}, {u"args"_s, QJsonArray{u"--id"_s, id}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"actions"_s, u"media.resolve"_s, u"playback.report"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{{u"id"_s, u"fixture"_s}, {u"label"_s, u"Fixture"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s}}}},
        };
        QFile file(QDir(QString::fromStdString(paths.manifestDirs.front())).filePath(id + u".extension.json"_s));
        if (!file.open(QIODevice::WriteOnly)) return false;
        const auto bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return file.write(bytes) == bytes.size();
    }

    bool start(bool expectStorageReady = true)
    {
        if (!settings) settings = std::make_unique<SettingsStore>(dir.filePath(u"settings.sqlite"_s).toStdString());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        if (!expectStorageReady) {
            return QTest::qWaitFor([this] {
                return !muzaiten::jsonqt::qstr(
                    host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_error").isEmpty();
            }, 5000);
        }
        return QTest::qWaitFor([this] {
            return muzaiten::jsonqt::boolField(
                host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready");
        }, 5000);
    }

    bool close(std::chrono::milliseconds budget = std::chrono::milliseconds(2000), bool *cleanOut = nullptr)
    {
        if (!host) return true;
        auto done = std::make_shared<std::optional<bool>>();
        host->shutdown(budget, [done](bool clean) { *done = clean; });
        const bool ok = QTest::qWaitFor([done] { return done->has_value(); }, 5000);
        if (cleanOut && done->has_value()) *cleanOut = **done;
        host.reset();
        return ok;
    }

    bool enableAndConnect(const QString &id, const QStringList &grants)
    {
        std::vector<std::string> grantVec;
        grantVec.reserve(grants.size());
        for (const auto &g : grants) grantVec.push_back(g.toStdString());
        const std::string idStd = id.toStdString();
        if (!host->setEnabled(idStd, true, false, grantVec)) return false;
        if (!grants.contains(u"connections"_s)) return true;
        if (!muzaiten::jsonqt::boolField(
                host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"))
            return false;
        return QTest::qWaitFor([this, idStd] {
            for (const auto &st : host->extensions()) {
                if (st.id != idStd) continue;
                for (const auto &c : st.connections)
                    if (!c.retired && c.connected) return true;
            }
            return false;
        }, 5000);
    }

    std::optional<ExtensionConnectionStatus> activeConnection(const QString &id) const
    {
        const std::string idStd = id.toStdString();
        for (const auto &st : host->extensions()) {
            if (st.id != idStd) continue;
            for (const auto &c : st.connections)
                if (!c.retired && c.connected) return c;
        }
        return std::nullopt;
    }

    std::optional<ExtensionStatus> status(const QString &id) const
    {
        const std::string idStd = id.toStdString();
        for (const auto &st : host->extensions())
            if (st.id == idStd) return st;
        return std::nullopt;
    }

    QJsonObject callAction(const QString &id, const QString &action, const QJsonObject &input)
    {
        auto result = std::make_shared<std::optional<Async::Result<ActionResult>>>();
        host->invokeAction(id.toStdString(), action.toStdString(), fromQObj(input), [result](Async::Result<ActionResult> r) { *result = std::move(r); });
        if (!QTest::qWaitFor([result] { return result->has_value(); }, 5000)) return {};
        if (!(*result)->ok()) return {{u"action_error"_s, QString::fromStdString((*result)->error.code)}};
        return QJsonDocument::fromJson(QByteArray::fromStdString((*result)->value->message)).object();
    }

    QVector<QJsonObject> outboxEvents(const QString &id, bool unackedOnly = false) const
    {
        QVector<QJsonObject> rows;
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.busyTimeoutMs = 500;
        if (auto db = muzaiten::native::SqliteDb::open(std::filesystem::path(paths.outboxPath), opts)) {
            if (auto q = db->prepare(unackedOnly
                    ? "SELECT payload FROM events WHERE extension_id=? AND acked_ms IS NULL ORDER BY seq"
                    : "SELECT payload FROM events WHERE extension_id=? ORDER BY seq")) {
                SqlUtil::bindText(*q, 1, id);
                while (true) {
                    auto row = q->step();
                    if (!row || !*row) break;
                    rows.append(QJsonDocument::fromJson(SqlUtil::columnBytesQt(*q, 0)).object());
                }
            }
        }
        return rows;
    }
};

Track makeExtTrack(const QString &extId, const QString &item, const QString &title = u"Track"_s,
                   const QString &listing = {})
{
    Track t;
    t.path = MediaRef{extId.toStdString(), item.toStdString()}.toUri();
    t.title = title.toStdString();
    t.artistName = "Synthetic Artist";
    t.albumTitle = "Synthetic Album";
    t.durationMs = 180000;
    t.extensionListingId = listing.toStdString();
    return t;
}

} // namespace

class ExtensionLeasesReportingTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void mediaResolveQualityPolicyAndPerTrackEntitlement();
    void renditionVerification_data();
    void renditionVerification();
    void streamModeContract();
    void speculativeCapacityAndPushback();
    void rejectedTimelyMediaResponseReleasesAllocatedLease();
    void leaseLifecycleReleaseInvalidateRevalidateAndLiveness();
    void acknowledgementsAndPlaybackFollowTheRecordedAccount();
    void qualityChangeCancelsWireResolveAndFencesPausedSource();
    void nativeDelayedServiceSource_data();
    void nativeDelayedServiceSource();
    void lateResolveReservesReleaseAtProcessLimit();
    void nativeAdvanceRequiresDurableStart();
    void nativeLoopbackDeliveryRefusesRedirects();
    void activeLoopbackLeaseSurvivesIdleTimeout();
    void loopbackGatewayRangeSeeking();
    void nativeShutdownCorrelatesAcceptedHistory();
    void selectedHistoryRecoversCommittedSessionCorrelation();
    void selectedHistoryOwnsTheListen_data();
    void selectedHistoryOwnsTheListen();
    void connectionlessBarePlaybackCreatesFlaggableCoreRecording();
    void listingOwnershipEnforcesPublicManifestAndAccountScope();
    void outboxDurabilityLocalFailureStopsAdmissionUpstreamOutageContinues();
    void disableBehaviorAndBoundedShutdown();
    void libraryReadAndCommandTypedScopedAndIdempotent();
    void libraryReadRetiresQueuedAndRunningWork();
    void redactionReservedCapabilitiesAndV1Compatibility();
    void listenTrackerUpdateDurationShortensThreshold();
    void coldStartScopedWaitsForSecrets();
    void coldStartQueuedRequestsKeepDeadlines();
    void mediaResolveParsesProvisionalArtworkFlag();
    void prospectiveGaplessStartWireMarkerAndSettlement();
    void armedPreparedHandleRefreshesBeforeExpiryKeepsGapless();
    void mediaResolverConfinesLocalFileUrls();
};

void ExtensionLeasesReportingTest::initTestCase()
{
    qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    QVERIFY2(QFileInfo(e1bFixturePath()).isExecutable(), qPrintable(e1bFixturePath()));
    QVERIFY2(QFileInfo(v1FixturePath()).isExecutable(), qPrintable(v1FixturePath()));
}

void ExtensionLeasesReportingTest::mediaResolveQualityPolicyAndPerTrackEntitlement()
{
    const QString id = u"example.e1b"_s;
    const QString dishonestId = u"example.strictlie"_s;
    const QString badUrlId = u"example.badurl"_s;
    const QString shortTtlId = u"example.shortttl"_s;
    const QString badCtxId = u"example.badctx"_s;

    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.addE1b(dishonestId, u"strict-lie"_s));
    QVERIFY(fx.addE1b(badUrlId, u"bad-url"_s));
    QVERIFY(fx.addE1b(shortTtlId, u"short-ttl"_s));
    QVERIFY(fx.addE1b(badCtxId, u"url-in-context"_s));
    QVERIFY(fx.start());
    const QStringList grants{u"connections"_s, u"lease"_s};
    QVERIFY(fx.enableAndConnect(id, grants));
    QVERIFY(fx.enableAndConnect(dishonestId, grants));
    QVERIFY(fx.enableAndConnect(badUrlId, grants));
    QVERIFY(fx.enableAndConnect(shortTtlId, grants));
    QVERIFY(fx.enableAndConnect(badCtxId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // 1. BestAvailable policy with 24/96 requested on a track whose album advertises hi-res
    //    but whose own entitlement is 16/44.1: resolves with actual 16/44.1 (never album quality).
    QualityPolicy bestPolicy;
    bestPolicy.mode = QualityPolicy::Mode::BestAvailable;
    bestPolicy.requested = {.codec = "flac", .bitDepth = 24, .sampleRateHz = 96000, .channels = 2};
    player.setQualityPolicy(bestPolicy);

    const QString listingId = QString::fromStdString(TypeId::mint("listing").format());
    player.resetQueue({makeExtTrack(id, u"track-cd-on-hires-album"_s, u"CD Track on HiRes Album"_s, listingId)});
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));

    QCOMPARE(player.activeSource().actualRendition.bitDepth, 16);
    QCOMPARE(player.activeSource().actualRendition.sampleRateHz, 44100);
    QCOMPARE(player.activeSource().requestedRendition.bitDepth, 24);
    QVERIFY(player.activeSource().lease.valid());
    QVERIFY(!player.activeSource().connectionId.empty());
    QCOMPARE(QString::fromStdString(player.currentTrack().extensionArtworkRef), u"art-ref-track-cd-on-hires-album"_s);
    QCOMPARE(QString::fromStdString(player.currentTrack().sourceAttribution), u"Synthetic Provider Label"_s);
    QCOMPARE(player.currentTrack().extensionListingId, listingId);

    // Verify wire request carried occurrence, listing, connection, purpose=play, policy.
    const auto resolves = readJsonl(QDir(fx.stateDir(id)).filePath(u"resolves.jsonl"_s));
    QVERIFY(!resolves.isEmpty());
    QCOMPARE(resolves.last().value(u"purpose"_s).toString(), u"play"_s);
    QCOMPARE(resolves.last().value(u"occurrence"_s).toString(), player.currentOccurrenceId());
    QCOMPARE(resolves.last().value(u"listing"_s).toString(), listingId);
    QVERIFY(!resolves.last().value(u"connection"_s).toString().isEmpty());

    // 2. Strict policy requesting 24-bit on 16-bit track refuses with rendition_unavailable
    //    and records terminal resolve_failed event into the outbox.
    player.stop();
    QualityPolicy strict24;
    strict24.mode = QualityPolicy::Mode::Strict;
    strict24.requested = {.codec = "flac", .bitDepth = 24, .sampleRateHz = 96000, .channels = 2};
    player.setQualityPolicy(strict24);
    muzaiten::test::NativeSignalSpy skipped(player.trackStartSkipped);
    player.resetQueue({makeExtTrack(id, u"track-cd-on-hires-album"_s, u"CD Only"_s)});
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return skipped.count() >= 1; }, 5000));
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &ev : fx.outboxEvents(id)) {
            if (ev.value(u"reason"_s).toString() == u"resolve_failed"_s
                && ev.value(u"error"_s).toString() == u"rendition_unavailable"_s)
                return true;
        }
        return false;
    }, 5000));

    // 3. Strict 24/96 succeeds on genuinely entitled hi-res track.
    player.resetQueue({makeExtTrack(id, u"track-hires"_s, u"True HiRes"_s)});
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    QCOMPARE(player.activeSource().actualRendition.bitDepth, 24);
    QCOMPARE(player.activeSource().actualRendition.sampleRateHz, 96000);

    // 4. Negative control: dishonest helper returns 16-bit under Strict 24-bit -> host refuses!
    player.stop();
    auto dishonestResult = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    Track dishonestTrack = makeExtTrack(dishonestId, u"track-cd-on-hires-album"_s);
    dishonestTrack.queueOccurrenceId = TypeId::mint("occurrence").format();
    fx.host->resolver().resolve(dishonestTrack, ResolvePurpose::Play, strict24,
        [dishonestResult](Async::Result<PlayableSource> r) { *dishonestResult = std::move(r); });
    QVERIFY(QTest::qWaitFor([dishonestResult] { return dishonestResult->has_value(); }, 5000));
    QVERIFY(!(*dishonestResult)->ok());
    QCOMPARE((*dishonestResult)->error.code, std::string("rendition_unavailable"));

    // 5. Loopback-gateway delivery accepted; bad non-loopback HTTP, short TTL, and URL-in-context rejected.
    auto resolveDirect = [&](const QString &ext, const QString &item) -> std::optional<Async::Result<PlayableSource>> {
        auto out = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track t = makeExtTrack(ext, item);
        t.queueOccurrenceId = TypeId::mint("occurrence").format();
        fx.host->resolver().resolve(t, ResolvePurpose::Play, QualityPolicy{},
            [out](Async::Result<PlayableSource> r) { *out = std::move(r); });
        if (!QTest::qWaitFor([out] { return out->has_value(); }, 5000)) return std::nullopt;
        return *out;
    };
    const auto gw = resolveDirect(id, u"track-gateway"_s);
    QVERIFY(gw.has_value() && gw->ok());
    QCOMPARE(gw->value->deliveryKind, u"loopback-gateway"_s);
    if (gw->value->lease.valid()) fx.host->resolver().releaseLease(gw->value->lease);

    const auto badUrlRes = resolveDirect(badUrlId, u"any"_s);
    QVERIFY(badUrlRes.has_value() && !badUrlRes->ok());
    const auto shortTtlRes = resolveDirect(shortTtlId, u"any"_s);
    QVERIFY(shortTtlRes.has_value() && !shortTtlRes->ok());
    const auto badCtxRes = resolveDirect(badCtxId, u"any"_s);
    QVERIFY(badCtxRes.has_value() && !badCtxRes->ok());
}

void ExtensionLeasesReportingTest::renditionVerification_data()
{
    QTest::addColumn<QJsonValue>("verified");
    QTest::addColumn<QJsonObject>("actual");
    QTest::addColumn<QJsonObject>("format");
    QTest::addColumn<bool>("strict");
    QTest::addColumn<QString>("errorCode");
    const QJsonObject empty;
    const QJsonObject opus{{u"codec"_s, u"opus"_s}, {u"bitrate_kbps"_s, 256}};
    const QJsonValue absent(QJsonValue::Undefined);
    const QString invalid = u"invalid_media_handle"_s;
    const QString unavailable = u"rendition_unavailable"_s;
    QTest::newRow("best-unverified") << QJsonValue(false) << empty << empty << false << QString{};
    QTest::newRow("best-unverified-partial") << QJsonValue(false) << empty << QJsonObject{{u"codec"_s, u"opus"_s}}
                                            << false << QString{};
    QTest::newRow("best-verified") << QJsonValue(true) << opus << opus << false << QString{};
    QTest::newRow("best-absent") << absent << opus << opus << false << QString{};
    QTest::newRow("strict-empty") << QJsonValue(false) << empty << empty << true << unavailable;
    QTest::newRow("strict-matching") << QJsonValue(false) << opus << opus << true << unavailable;
    QTest::newRow("strict-verified") << QJsonValue(true) << opus << opus << true << QString{};
    QTest::newRow("strict-absent") << absent << empty << opus << true << QString{};
    for (const auto &[name, value] : {std::pair{"null", QJsonValue(QJsonValue::Null)},
                                      std::pair{"number", QJsonValue(1)},
                                      std::pair{"string", QJsonValue(u"false"_s)}}) {
        QTest::newRow(name) << value << empty << empty << false << invalid;
    }
    for (const auto &[name, value] : {std::pair{"zero", QJsonValue(0)},
                                      std::pair{"null", QJsonValue(QJsonValue::Null)}}) {
        const QJsonObject bad{{u"bitrate_kbps"_s, value}};
        QTest::addRow("actual-bitrate-%s", name) << QJsonValue(false) << bad << empty << false << invalid;
        QTest::addRow("format-bitrate-%s", name) << QJsonValue(false) << opus << bad << false << invalid;
    }
}

void ExtensionLeasesReportingTest::renditionVerification()
{
    QFETCH(QJsonValue, verified);
    QFETCH(QJsonObject, actual);
    QFETCH(QJsonObject, format);
    QFETCH(bool, strict);
    QFETCH(QString, errorCode);
    Track track = makeExtTrack(u"example.quality"_s, u"fixture-song"_s);
    track.queueOccurrenceId = "fixture-occurrence";
    const QualityPolicy policy{strict ? QualityPolicy::Mode::Strict : QualityPolicy::Mode::BestAvailable,
                               {.codec = "opus", .bitrateKbps = 256}};
    QJsonObject rendition{{u"requested"_s, toQObj(policy.requested.toJson())}, {u"actual"_s, actual}};
    rendition.insert(u"verified"_s, verified);
    const QJsonObject handle{{u"url"_s, u"http://127.0.0.1/stream"_s}, {u"ttl_ms"_s, 600000},
                             {u"report_context"_s, QJsonObject{}}, {u"format"_s, format}};
    const QJsonObject reply{{u"rendition"_s, rendition}, {u"handle"_s, handle},
                            {u"occurrence"_s, QString::fromStdString(track.queueOccurrenceId)}, {u"lease"_s, u"fixture-lease"_s}};
    QList<MediaLease> registered, released;
    ExtensionMediaHooks hooks;
    hooks.hasLeaseGrant = [](const std::string &) { return true; };
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        done({1, 0, Async::Status::Ok, fromQObj(reply), {}});
        return 1;
    };
    hooks.registerLease = [&](const MediaLease &lease) { registered.append(lease); return true; };
    hooks.releaseLease = [&](const MediaLease &lease) { released.append(lease); };
    ExtensionMediaResolver resolver(std::move(hooks));
    Async::Result<PlayableSource> result;
    resolver.resolve(track, ResolvePurpose::Play, policy, [&](auto r) { result = std::move(r); });
    QCOMPARE(result.error.code, errorCode.toStdString());
    if (!errorCode.isEmpty()) {
        QVERIFY(!result.ok());
        QVERIFY(registered.isEmpty());
        QCOMPARE(released.size(), 1);
        QCOMPARE(released.first().leaseId, std::string("fixture-lease"));
        QCOMPARE(released.first().occurrenceId, track.queueOccurrenceId);
        if (errorCode == u"rendition_unavailable"_s)
            QVERIFY2(QString::fromStdString(result.error.message).contains(u"unverified"_s, Qt::CaseInsensitive),
                     result.error.message.c_str());
        return;
    }
    QVERIFY(result.ok());
    QCOMPARE(registered.size(), 1);
    QCOMPARE(registered.first(), result.value->lease);
    QCOMPARE(toQObj(result.value->actualRendition.toJson()), actual.isEmpty() ? format : actual);
    QCOMPARE(result.value->renditionVerified, verified.isBool() ? std::optional{verified.toBool()} : std::nullopt);
    QVERIFY(released.isEmpty());
}

void ExtensionLeasesReportingTest::streamModeContract()
{
    Track track = makeExtTrack(u"example.stream"_s, u"fixture-song"_s);
    track.queueOccurrenceId = "stream-occurrence";
    const auto expiry = QDateTime::currentMSecsSinceEpoch() + 600000;
    QJsonObject handle{{u"url"_s, u"http://127.0.0.1/stream"_s},
                       {u"expires_at_ms"_s, expiry}, {u"report_context"_s, QJsonObject{}}};
    QJsonObject sent;
    ExtensionMediaHooks hooks;
    hooks.request = [&](std::string, std::string, muzaiten::native::Json params, auto done, std::uint64_t) {
        sent = toQObj(params);
        done({1, 0, Async::Status::Ok, fromQObj(QJsonObject{{u"handle"_s, handle}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const auto resolve = [&](ResolvePurpose purpose) {
        Async::Result<PlayableSource> result;
        resolver.resolve(track, purpose, QualityPolicy{}, [&](auto value) { result = std::move(value); });
        return result;
    };

    auto result = resolve(ResolvePurpose::Play);
    QVERIFY(result.ok());
    QCOMPARE(result.value->representation.mode, StreamRepresentation::Mode::Sequential);
    QVERIFY(!result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v1\"", {}));

    handle.insert(u"stream_mode"_s, u"ranged"_s);
    handle.insert(u"content_length"_s, 8);
    result = resolve(ResolvePurpose::Play);
    QCOMPARE(result.error.code, std::string("invalid_media_handle"));
    handle.insert(u"etag"_s, u"\"v1\""_s);
    result = resolve(ResolvePurpose::Play);
    QVERIFY(result.ok());
    const auto &representation = result.value->representation;
    QCOMPARE(representation.mode, StreamRepresentation::Mode::Ranged);
    QVERIFY(representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v1\"", {}));
    QVERIFY(!representation.acceptsContinuation(4, 206, "bytes 4-7/8", "\"v2\"", {}));
    QVERIFY(!representation.acceptsContinuation(4, 206, "bytes 4-7/9", "\"v1\"", {}));
    QVERIFY(!representation.acceptsContinuation(4, 200, "bytes 4-7/8", "\"v1\"", {}));

    handle.insert(u"etag"_s, u"W/\"weak\""_s);
    result = resolve(ResolvePurpose::Play);
    QCOMPARE(result.error.code, u"invalid_media_handle"_s);

    handle.remove(u"etag"_s);
    handle.insert(u"representation_id"_s, u"fixture-identity"_s);
    result = resolve(ResolvePurpose::Play);
    QVERIFY(result.ok());
    QVERIFY(result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", {}, "fixture-identity"));
    QVERIFY(!result.value->representation.acceptsContinuation(4, 206, "bytes 4-7/8", {}, "other"));

    handle.remove(u"representation_id"_s);
    handle.remove(u"content_length"_s);
    handle.insert(u"stream_mode"_s, u"sequential"_s);
    result = resolve(ResolvePurpose::Prefetch);
    QVERIFY(result.ok());
    QCOMPARE(sent.value(u"purpose"_s).toString(), u"prefetch"_s);
    QCOMPARE(sent.value(u"prefetch_depth"_s).toInt(), 0);
}

void ExtensionLeasesReportingTest::speculativeCapacityAndPushback()
{
    const QJsonObject cap{{u"peak_live_leases"_s, 1}, {u"concurrent_reads"_s, 2},
                          {u"min_speculative_resolve_interval_ms"_s, 0}, {u"max_prefetch_depth"_s, 1}};
    qint64 now = 100000;
    HostFixture fx;
    fx.timing.monotonicClock = [&] { return now; };
    QVERIFY(fx.dir.isValid());
    const QString ordinary = u"example.speculative"_s;
    const QString multi = u"example.multistream"_s;
    auto multiCapacity = cap;
    multiCapacity.insert(u"peak_live_leases"_s, 2);
    QVERIFY(fx.addE1b(multi, {}, {u"actions"_s, u"media.resolve"_s, u"playback.report"_s},
                      {u"connections"_s, u"lease"_s}, u"acct-3"_s, multiCapacity));
    const QString pushback = u"example.pushback"_s;
    QVERIFY(fx.addE1b(ordinary, {}, {u"actions"_s, u"media.resolve"_s, u"playback.report"_s},
                      {u"connections"_s, u"lease"_s}, u"acct-1"_s, cap));
    QVERIFY(fx.addE1b(pushback, u"prefetch-pushback"_s,
                      {u"actions"_s, u"media.resolve"_s, u"playback.report"_s},
                      {u"connections"_s, u"lease"_s}, u"acct-2"_s, cap));
    const QString onDemand = u"example.on-demand"_s;
    QVERIFY(fx.addE1b(onDemand, {}, {u"actions"_s, u"media.resolve"_s, u"playback.report"_s},
                      {u"connections"_s, u"lease"_s}, u"acct-3"_s, cap, false));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(onDemand, {u"lease"_s, u"connections"_s}));
    QVERIFY(fx.enableAndConnect(ordinary, {u"connections"_s, u"lease"_s}));
    QVERIFY(fx.enableAndConnect(pushback, {u"connections"_s, u"lease"_s}));
    QVERIFY(fx.enableAndConnect(multi, {u"connections"_s, u"lease"_s}));
    const auto status = fx.status(ordinary);
    QVERIFY(status.has_value());
    QCOMPARE(status->streamingCapacity.peakLiveLeases, 1);
    QCOMPARE(toQObj(extensionStatusJson(*status)).value(u"streaming_capacity"_s).toObject()
                 .value(u"max_prefetch_depth"_s).toInt(), 1);

    const auto resolve = [&](const QString &id, ResolvePurpose purpose, QString occurrence) {
        auto result = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track track = makeExtTrack(id, u"speculative-song"_s);
        track.queueOccurrenceId = occurrence.toStdString();
        fx.host->resolver().resolve(track, purpose, QualityPolicy{},
            [result](auto reply) { *result = std::move(reply); });
        if (!QTest::qWaitFor([result] { return result->has_value(); }, 5000)) {
            QTest::qFail("Speculative resolve did not finish", __FILE__, __LINE__);
            return std::optional<Async::Result<PlayableSource>>{};
        }
        return *result;
    };
    auto skipped = resolve(onDemand, ResolvePurpose::Prefetch, u"occ-off"_s);
    QVERIFY(skipped.has_value());
    QCOMPARE(skipped->error.code, u"prefetch_declined"_s);
    const auto wire = QDir(fx.stateDir(onDemand)).filePath(u"resolves.jsonl"_s);
    QVERIFY(readJsonl(wire).isEmpty());
    auto played = resolve(onDemand, ResolvePurpose::Play, u"occ-play"_s);
    QVERIFY(played.has_value() && played->ok());
    QCOMPARE(readJsonl(wire).size(), 1);

    auto first = resolve(ordinary, ResolvePurpose::Prefetch, u"occ-one"_s);
    QVERIFY(first.has_value());
    QVERIFY(first->ok());
    auto excess = resolve(ordinary, ResolvePurpose::Prefetch, u"occ-two"_s);
    QVERIFY(excess.has_value());
    QCOMPARE(excess->error.code, u"capacity_exhausted"_s);
    QCOMPARE(readJsonl(QDir(fx.stateDir(ordinary)).filePath(u"resolves.jsonl"_s)).size(), 1);
    auto play = resolve(ordinary, ResolvePurpose::Play, u"occ-three"_s);
    QVERIFY(play.has_value());
    QVERIFY(play->ok());
    QTRY_COMPARE(readJsonl(QDir(fx.stateDir(ordinary)).filePath(u"lease_releases.jsonl"_s)).size(), 1);
    fx.host->resolver().releaseLease(play->value->lease);

    auto prepared = resolve(multi, ResolvePurpose::PrepareNext, u"promoted"_s);
    QVERIFY(prepared && prepared->ok());
    auto &resolver = fx.host->resolver();
    const auto adoptedRead = resolver.beginRead(*prepared->value, true);
    QVERIFY(adoptedRead);
    QVERIFY(resolver.promoteSource(*prepared->value));
    QVERIFY(!prepared->value->lease.speculative);
    auto read = resolver.beginRead(*prepared->value, true);
    QVERIFY(read);
    resolver.endRead(multi.toStdString(), *adoptedRead);
    auto nextPlay = resolve(multi, ResolvePurpose::Play, u"other-occurrence"_s);
    QVERIFY(nextPlay && nextPlay->ok());
    QVERIFY(resolver.sourceIsCurrent(*prepared->value));
    const auto playingRead = resolver.beginRead(*nextPlay->value, false);
    QVERIFY(playingRead);
    QVERIFY(!resolver.beginRead(*prepared->value, true));
    resolver.endRead(multi.toStdString(), *playingRead);
    QVERIFY(!resolver.beginRead(*prepared->value, true));
    resolver.endRead(multi.toStdString(), *read);
    const auto reopened = resolver.beginRead(*prepared->value, true);
    QVERIFY(reopened);
    resolver.endRead(multi.toStdString(), *reopened);
    resolver.releaseLease(prepared->value->lease);
    resolver.releaseLease(nextPlay->value->lease);

    // The foreground resolve owns a prospective lease before its wire reply.
    auto foreground = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    Track prospective = makeExtTrack(ordinary, u"speculative-song"_s);
    prospective.queueOccurrenceId = "prospective";
    resolver.resolve(prospective, ResolvePurpose::Play, QualityPolicy{},
                     [foreground](auto result) { *foreground = std::move(result); });
    const auto denied = resolve(ordinary, ResolvePurpose::PrepareNext, u"while-resolving"_s);
    QVERIFY(denied);
    QCOMPARE(denied->error.code, u"capacity_exhausted"_s);
    QTRY_VERIFY(foreground->has_value());
    QVERIFY((*foreground)->ok());
    resolver.releaseLease((*foreground)->value->lease);

    auto declined = resolve(pushback, ResolvePurpose::Prefetch, u"occ-four"_s);
    QVERIFY(declined.has_value());
    QCOMPARE(declined->error.code, u"capacity_exhausted"_s);
    auto suppressed = resolve(pushback, ResolvePurpose::Prefetch, u"occ-five"_s);
    QVERIFY(suppressed.has_value());
    QCOMPARE(suppressed->error.code, u"prefetch_declined"_s);
    QCOMPARE(readJsonl(QDir(fx.stateDir(pushback)).filePath(u"resolves.jsonl"_s)).size(), 1);
    now += 60001;
    auto withoutHint = resolve(pushback, ResolvePurpose::Prefetch, u"no-hint"_s);
    QVERIFY(withoutHint);
    QCOMPARE(withoutHint->error.code, u"prefetch_declined"_s);
    QCOMPARE(readJsonl(QDir(fx.stateDir(pushback)).filePath(u"resolves.jsonl"_s)).size(), 2);
    now += 60001;
    auto stillDeclined = resolve(pushback, ResolvePurpose::Prefetch, u"still-declined"_s);
    QVERIFY(stillDeclined);
    QCOMPARE(stillDeclined->error.code, u"prefetch_declined"_s);
    QCOMPARE(readJsonl(QDir(fx.stateDir(pushback)).filePath(u"resolves.jsonl"_s)).size(), 2);
    auto recovered = resolve(pushback, ResolvePurpose::Play, u"occ-six"_s);
    QVERIFY(recovered.has_value());
    QVERIFY(recovered->ok());
    QCOMPARE(readJsonl(QDir(fx.stateDir(pushback)).filePath(u"resolves.jsonl"_s)).size(), 3);
    fx.host->resolver().releaseLease(recovered->value->lease);

    // Fill the ordinary wire slots, then leave the speculative cancel unacknowledged.
    Track held = makeExtTrack(ordinary, u"held-prepare"_s);
    held.queueOccurrenceId = "held";
    auto canceled = std::make_shared<bool>(false);
    resolver.resolve(held, ResolvePurpose::PrepareNext, QualityPolicy{},
                     [canceled](auto result) { *canceled = result.status == Async::Status::Canceled; });
    const QDir state(fx.stateDir(ordinary));
    QTRY_COMPARE(readJsonl(state.filePath(u"resolves.jsonl"_s)).last().value(u"item"_s).toString(), u"held-prepare"_s);
    for (int i = 0; i < 14; ++i)
        fx.host->invokeAction(ordinary.toStdString(), "lib-read", muzaiten::native::Json{{"hold_transport", true}}, [](auto) {});
    QTRY_COMPARE(readJsonl(state.filePath(u"held-actions.jsonl"_s)).size(), 14);
    QCOMPARE(fx.callAction(ordinary, u"lib-read"_s, {{u"hold_transport"_s, true}}).value(u"action_error"_s).toString(),
             u"extension_busy"_s);
    const auto priorityPlay = resolve(ordinary, ResolvePurpose::Play, u"foreground-at-capacity"_s);
    QVERIFY(*canceled);
    QVERIFY(priorityPlay && priorityPlay->ok());
    QCOMPARE(readJsonl(state.filePath(u"resolves.jsonl"_s)).last().value(u"occurrence"_s).toString(),
             u"foreground-at-capacity"_s);

    auto pendingRelease = resolve(multi, ResolvePurpose::PrepareNext, u"cleanup-at-capacity"_s);
    QVERIFY(pendingRelease && pendingRelease->ok());
    const QDir multiState(fx.stateDir(multi));
    for (int i = 0; i < 14; ++i)
        fx.host->invokeAction(multi.toStdString(), "lib-read", muzaiten::native::Json{{"hold_transport", true}}, [](auto) {});
    QTRY_COMPARE(readJsonl(multiState.filePath(u"held-actions.jsonl"_s)).size(), 14);
    auto afterCleanup = resolve(multi, ResolvePurpose::Play, u"play-during-release"_s);
    QVERIFY(afterCleanup && afterCleanup->ok());
    QCOMPARE(readJsonl(multiState.filePath(u"lease_releases.jsonl"_s)).last().value(u"lease"_s).toString(),
             QString::fromStdString(pendingRelease->value->lease.leaseId));
}

void ExtensionLeasesReportingTest::rejectedTimelyMediaResponseReleasesAllocatedLease()
{
    const QString missingOccId = u"example.missingocc"_s;
    const QString mismatchedOccId = u"example.mismatchedocc"_s;
    const QString missingConnId = u"example.missingconn"_s;
    const QString collideId = u"example.collide"_s;

    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(missingOccId, u"missing-occurrence"_s));
    QVERIFY(fx.addE1b(mismatchedOccId, u"mismatched-occurrence"_s));
    QVERIFY(fx.addE1b(missingConnId, u"missing-connection"_s));
    QVERIFY(fx.addE1b(collideId));
    QVERIFY(fx.start());

    const QStringList grants{u"connections"_s, u"lease"_s};
    QVERIFY(fx.enableAndConnect(missingOccId, grants));
    QVERIFY(fx.enableAndConnect(mismatchedOccId, grants));
    QVERIFY(fx.enableAndConnect(missingConnId, grants));
    QVERIFY(fx.enableAndConnect(collideId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    const auto verifyRejectedAndReleased = [&](const QString &extId, const QString &expectedError) {
        const auto conn = fx.activeConnection(extId);
        QVERIFY(conn.has_value());

        // 1. Direct resolver call: rejected AND allocated lease released with
        //    the original request's occurrence and connection scope.
        auto directResult = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        Track directTrack = makeExtTrack(extId, u"item-direct"_s);
        directTrack.queueOccurrenceId = TypeId::mint("occurrence").format();
        fx.host->resolver().resolve(directTrack, ResolvePurpose::Play, QualityPolicy{},
            [directResult](Async::Result<PlayableSource> r) { *directResult = std::move(r); });
        QVERIFY(QTest::qWaitFor([directResult] { return directResult->has_value(); }, 5000));
        QVERIFY(!(*directResult)->ok());
        QCOMPARE((*directResult)->error.code, expectedError);

        const QString releasesPath = QDir(fx.stateDir(extId)).filePath(u"lease_releases.jsonl"_s);
        QVERIFY(QTest::qWaitFor([&] { return readJsonl(releasesPath).size() >= 1; }, 5000));
        const auto directRelease = readJsonl(releasesPath).first();
        QCOMPARE(directRelease.value(u"lease"_s).toString(), u"lease-1"_s);
        QCOMPARE(directRelease.value(u"occurrence"_s).toString(), directTrack.queueOccurrenceId);
        QCOMPARE(ExtensionConnectionRef::read(fromQObj(directRelease)), std::optional{conn->ref});

        // 2. End-to-end PlayerCore playback: playback is rejected and the
        //    allocated lease is still released in the helper.
        muzaiten::test::NativeSignalSpy skipped(player.trackStartSkipped);
        player.resetQueue({makeExtTrack(extId, u"item-play"_s, u"Rejected Track"_s)});
        const QString playOccurrence = QString::fromStdString(player.queue().front().queueOccurrenceId);
        QVERIFY(!playOccurrence.isEmpty());
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return skipped.count() >= 1; }, 5000));
        QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
        QVERIFY(backend->playUrls.isEmpty());
        QVERIFY(!player.activeSource().lease.valid());

        QVERIFY(QTest::qWaitFor([&] { return readJsonl(releasesPath).size() >= 2; }, 5000));
        const auto playRelease = readJsonl(releasesPath).at(1);
        QCOMPARE(playRelease.value(u"lease"_s).toString(), u"lease-2"_s);
        QCOMPARE(playRelease.value(u"occurrence"_s).toString(), playOccurrence);
        QCOMPARE(ExtensionConnectionRef::read(fromQObj(playRelease)), std::optional{conn->ref});
    };

    verifyRejectedAndReleased(missingOccId, u"invalid_media_handle"_s);
    verifyRejectedAndReleased(mismatchedOccId, u"invalid_media_handle"_s);
    verifyRejectedAndReleased(missingConnId, u"stale_connection"_s);

    // 3. Live-token collision guard: a malformed reply for occurrence B that
    //    repeats a lease token held by live occurrence A (including missing
    //    connection scope, missing occurrence, or mismatched occurrence) must
    //    never release A's allocation in the helper or host lease table, and a
    //    wrong-connection-generation releaseLease call must also leave A live.
    Track trackA = makeExtTrack(collideId, u"item-live-a"_s);
    trackA.queueOccurrenceId = TypeId::mint("occurrence").format();
    auto resA = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
    fx.host->resolver().resolve(trackA, ResolvePurpose::Play, QualityPolicy{},
        [resA](Async::Result<PlayableSource> r) { *resA = std::move(r); });
    QVERIFY(QTest::qWaitFor([resA] { return resA->has_value(); }, 5000));
    QVERIFY((*resA)->ok());
    const PlayableSource sourceA = *(*resA)->value;
    QCOMPARE(sourceA.lease.leaseId, std::string("lease-1"));
    QVERIFY(fx.host->resolver().sourceIsCurrent(sourceA));

    const auto expectRejectedCollision = [&](const QString &item, const QString &expectedCode) {
        Track trackB = makeExtTrack(collideId, item);
        trackB.queueOccurrenceId = TypeId::mint("occurrence").format();
        auto resB = std::make_shared<std::optional<Async::Result<PlayableSource>>>();
        fx.host->resolver().resolve(trackB, ResolvePurpose::Play, QualityPolicy{},
            [resB](Async::Result<PlayableSource> r) { *resB = std::move(r); });
        QVERIFY(QTest::qWaitFor([resB] { return resB->has_value(); }, 5000));
        QVERIFY(!(*resB)->ok());
        QCOMPARE((*resB)->error.code, expectedCode);
    };
    expectRejectedCollision(u"collide-missing-connection"_s, u"stale_connection"_s);
    expectRejectedCollision(u"collide-missing-occurrence"_s, u"invalid_media_handle"_s);
    expectRejectedCollision(u"collide-mismatched-occurrence"_s, u"invalid_media_handle"_s);

    // Wrong connection generation on releaseLease must NOT erase A's live lease.
    MediaLease wrongGenLease = sourceA.lease;
    wrongGenLease.connectionGeneration += 1;
    fx.host->resolver().releaseLease(wrongGenLease);
    QTest::qWait(100);

    const QString collideReleasesPath = QDir(fx.stateDir(collideId)).filePath(u"lease_releases.jsonl"_s);
    QVERIFY(readJsonl(collideReleasesPath).isEmpty());
    QVERIFY(fx.host->resolver().sourceIsCurrent(sourceA));

    // Verify helper still treats occurrence A's lease-1 as live via lease.check.
    auto checkRes = std::make_shared<std::optional<Async::Result<LeaseCheckResult>>>();
    fx.host->resolver().checkLease(sourceA.lease,
        [checkRes](Async::Result<LeaseCheckResult> r) { *checkRes = std::move(r); });
    QVERIFY(QTest::qWaitFor([checkRes] { return checkRes->has_value(); }, 5000));
    QVERIFY((*checkRes)->ok());

    // Finally release occurrence A's genuine lease and verify clean release.
    fx.host->resolver().releaseLease(sourceA.lease);
    QVERIFY(QTest::qWaitFor([&] { return readJsonl(collideReleasesPath).size() >= 1; }, 5000));
    QCOMPARE(readJsonl(collideReleasesPath).first().value(u"lease"_s).toString(), u"lease-1"_s);
    QCOMPARE(readJsonl(collideReleasesPath).first().value(u"occurrence"_s).toString(), trackA.queueOccurrenceId);
}

void ExtensionLeasesReportingTest::leaseLifecycleReleaseInvalidateRevalidateAndLiveness()
{
    const QString id = u"example.leases"_s;
    const QString expiringId = u"example.expiring"_s;

    HostFixture fx;
    fx.timing.maintenanceMs = 50;
    fx.timing.idleMs = 200;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.addE1b(expiringId, u"expire-check"_s));
    QVERIFY(fx.start());
    const QStringList grants{u"connections"_s, u"lease"_s};
    QVERIFY(fx.enableAndConnect(id, grants));
    QVERIFY(fx.enableAndConnect(expiringId, grants));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    qint64 fakeClock = QDateTime::currentMSecsSinceEpoch();
    player.setClock([&] { return fakeClock; });
    player.setLongPauseThresholdMs(5000);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // 1. Play track 1 with track 2 queued: active + prepared leases held; active lease prevents idle stop.
    player.resetQueue({
        makeExtTrack(id, u"item-1"_s, u"One"_s),
        makeExtTrack(id, u"item-2"_s, u"Two"_s),
    });
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();
    QVERIFY(QTest::qWaitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && readJsonl(QDir(fx.stateDir(id)).filePath(u"resolves.jsonl"_s)).size() >= 2;
    }, 5000));
    const QString firstLease = QString::fromStdString(player.activeSource().lease.leaseId);
    const QString firstOcc = QString::fromStdString(player.currentOccurrenceId());

    // Wait longer than idleMs (200ms) -> active lease MUST keep helper Ready (liveness).
    QTest::qWait(350);
    QCOMPARE(fx.status(id)->state, ExtensionStatus::State::Ready);

    // 2. Unrelated queue edit (append row 3, remove row 3) preserves current play & active lease.
    player.appendTracks({makeExtTrack(id, u"item-3"_s, u"Three"_s)});
    player.removeRows({2});
    QCOMPARE(player.currentOccurrenceId(), firstOcc);
    QVERIFY(player.activeSource().lease.valid());
    QCOMPARE(player.activeSource().lease.leaseId, firstLease);
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);

    // 3. Long pause revalidation: pause, advance fake clock past threshold, resume -> lease.check runs!
    backend->advancePosition(15000);
    player.togglePlayPause();
    QCOMPARE(backend->state(), PlaybackBackend::State::Paused);
    fakeClock += 10000;
    const qsizetype checksBefore = readJsonl(QDir(fx.stateDir(id)).filePath(u"lease_checks.jsonl"_s)).size();
    player.play();
    QVERIFY(QTest::qWaitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && readJsonl(QDir(fx.stateDir(id)).filePath(u"lease_checks.jsonl"_s)).size() > checksBefore;
    }, 5000));

    // 4. Skip releases previous lease; stop releases active + prepared leases.
    player.next();
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &rel : readJsonl(QDir(fx.stateDir(id)).filePath(u"lease_releases.jsonl"_s)))
            if (rel.value(u"lease"_s).toString() == firstLease) return true;
        return false;
    }, 5000));

    // 5. Extension-originated lease.invalidated triggers revalidation on active lease.
    QVERIFY(QTest::qWaitFor([&] { return player.activeSource().lease.valid(); }, 5000));
    const QString secondLease = QString::fromStdString(player.activeSource().lease.leaseId);
    const auto invRes = fx.callAction(id, u"invalidate-lease"_s, {{u"lease"_s, secondLease}, {u"reason"_s, u"revoked"_s}});
    Q_UNUSED(invRes);
    QVERIFY(QTest::qWaitFor([&] {
        return player.activeSource().lease.valid() && player.activeSource().lease.leaseId != secondLease.toStdString();
    }, 5000));

    // 5b. Quality policy change invalidates active & prepared leases and resolves under new policy.
    {
        const QString beforeQualityLease = QString::fromStdString(player.activeSource().lease.leaseId);
        QualityPolicy changedPolicy;
        changedPolicy.mode = QualityPolicy::Mode::BestAvailable;
        changedPolicy.requested = {.codec = "flac", .bitDepth = 16, .sampleRateHz = 44100, .channels = 2};
        player.setQualityPolicy(changedPolicy);
        QVERIFY(QTest::qWaitFor([&] {
            return player.activeSource().lease.valid() && player.activeSource().lease.leaseId != beforeQualityLease;
        }, 5000));
        QVERIFY(QTest::qWaitFor([&] {
            for (const auto &rel : readJsonl(QDir(fx.stateDir(id)).filePath(u"lease_releases.jsonl"_s)))
                if (rel.value(u"lease"_s).toString() == beforeQualityLease) return true;
            return false;
        }, 5000));
    }

    // 5c. Stale resolve cannot start or prepare the wrong occurrence and releases its orphaned lease.
    {
        class StaleGuardResolver final : public MediaResolver {
        public:
            Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
            {
                return resolve(track, purpose, QualityPolicy{}, std::move(done));
            }
            Async::RequestId resolve(const Track &track, ResolvePurpose purpose, const QualityPolicy &, Done done, std::uint64_t = 0) override
            {
                const Async::RequestId id = ++nextId;
                if (purpose == ResolvePurpose::Play && track.path.ends_with("/slow-a")) {
                    staleDone = std::move(done);
                    staleOcc = QString::fromStdString(track.queueOccurrenceId);
                    return id;
                }
                PlayableSource src;
                src.url = "file:///tmp/fast-b.wav";
                src.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 3600000;
                src.lease = {"example.guard", "lease-fast-" + std::to_string(id), track.queueOccurrenceId, "c1", 1, 1, src.expiresAtMs};
                done({id, 0, Async::Status::Ok, std::move(src), {}});
                return id;
            }
            void cancel(Async::RequestId) override {}
            void releaseLease(const MediaLease &lease) override { released.append(QString::fromStdString(lease.leaseId)); }
            Async::RequestId nextId = 0;
            Done staleDone;
            QString staleOcc;
            QStringList released;
        };
        auto *guardBackend = new FakeBackend();
        PlayerCore guardPlayer(guardBackend);
        StaleGuardResolver guardResolver;
        guardPlayer.setMediaResolver(&guardResolver);
        guardPlayer.resetQueue({
            makeExtTrack(u"example.guard"_s, u"slow-a"_s, u"Slow A"_s),
            makeExtTrack(u"example.guard"_s, u"fast-b"_s, u"Fast B"_s),
        });
        guardPlayer.playAt(0);
        QVERIFY(static_cast<bool>(guardResolver.staleDone));
        guardPlayer.playAt(1);
        QCOMPARE(guardPlayer.queueIndex(), 1);
        QCOMPARE(guardBackend->m_current, u"file:///tmp/fast-b.wav"_s);
        // Now deliver the stale resolve for occurrence A: MUST NOT hijack occurrence B and MUST release its lease!
        PlayableSource staleSrc;
        staleSrc.url = "file:///tmp/stale-a.wav";
        staleSrc.expiresAtMs = QDateTime::currentMSecsSinceEpoch() + 3600000;
        staleSrc.lease = {"example.guard", "lease-stale-a", guardResolver.staleOcc.toStdString(), "c1", 1, 1, staleSrc.expiresAtMs};
        guardResolver.staleDone({1, 0, Async::Status::Ok, std::move(staleSrc), {}});
        QCOMPARE(guardPlayer.queueIndex(), 1);
        QCOMPARE(guardBackend->m_current, u"file:///tmp/fast-b.wav"_s);
        QVERIFY(guardResolver.released.contains(u"lease-stale-a"_s));
        guardPlayer.setMediaResolver(nullptr);
    }

    const auto retired = fx.activeConnection(id)->ref;
    fx.callAction(id, u"switch-account"_s, {{u"account"_s, u"acct-replacement"_s}});
    QTRY_COMPARE(backend->state(), PlaybackBackend::State::Stopped);
    QTRY_VERIFY(!fx.outboxEvents(id, true).isEmpty());
    for (const auto &event : fx.outboxEvents(id, true))
        QCOMPARE(event.value(u"connection"_s).toString(), retired.id);

    // 7. Prepared lease expiry at gapless boundary: lease.check fails -> re-resolves with purpose="revalidate"!
    player.resetQueue({
        makeExtTrack(expiringId, u"item-a"_s, u"A"_s),
        makeExtTrack(expiringId, u"item-b"_s, u"B"_s),
    });
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();
    QVERIFY(QTest::qWaitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing
            && readJsonl(QDir(fx.stateDir(expiringId)).filePath(u"resolves.jsonl"_s)).size() >= 2;
    }, 5000));
    QVERIFY(backend->m_prepared.isEmpty());
    backend->triggerAboutToNeedNext();
    QVERIFY(QTest::qWaitFor([&] {
        return !readJsonl(QDir(fx.stateDir(expiringId)).filePath(u"lease_checks.jsonl"_s)).isEmpty();
    }, 2000));
    backend->triggerNaturalEnd();
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &r : readJsonl(QDir(fx.stateDir(expiringId)).filePath(u"resolves.jsonl"_s)))
            if (r.value(u"purpose"_s).toString() == u"revalidate"_s && r.value(u"item"_s).toString() == u"item-b"_s)
                return true;
        return false;
    }, 5000));

    // A helper with released leases and acknowledged reports can idle out.
    player.stop();
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fx.status(expiringId);
        return st && st->outboxBacklog == 0 && st->state == ExtensionStatus::State::Stopped;
    }, 5000));
}

void ExtensionLeasesReportingTest::acknowledgementsAndPlaybackFollowTheRecordedAccount()
{
    const auto id = u"example.accounts"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id, u"ack-second-account"_s));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    const auto first = fx.activeConnection(id)->ref;
    const auto eventsPath = QDir(fx.stateDir(id)).filePath(u"events.jsonl"_s);
    const auto resolvePath = QDir(fx.stateDir(id)).filePath(u"resolves.jsonl"_s);
    const auto record = [&](const ExtensionConnectionRef &account, const QString &item) {
        PlaybackSessionEvent event;
        event.sessionId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Stopped;
        event.trackPath = makeExtTrack(id, item).path;
        event.connectionId = account.id;
        event.connectionGeneration = account.generation;
        event.atMs = QDateTime::currentMSecsSinceEpoch();
        fx.host->recordSessionEvent(event);
    };
    record(first, u"for-first"_s);
    QTRY_COMPARE(readJsonl(eventsPath).size(), 1);
    QCOMPARE(fx.outboxEvents(id, true).size(), 1);
    fx.callAction(id, u"switch-account"_s, {{u"account"_s, u"second"_s}});
    QTRY_VERIFY(fx.activeConnection(id) && fx.activeConnection(id)->ref.id != first.id);
    const auto second = fx.activeConnection(id)->ref;
    record(first, u"still-for-first"_s);
    record(second, u"for-second"_s);
    QTRY_COMPARE(readJsonl(eventsPath).size(), 2);
    QCOMPARE(readJsonl(eventsPath).last().value(u"data"_s).toObject().value(u"item"_s).toString(), u"for-second"_s);
    QTRY_COMPARE(fx.outboxEvents(id, true).size(), 2);
    for (const auto &event : fx.outboxEvents(id, true))
        QCOMPARE(event.value(u"connection"_s).toString(), QString::fromStdString(first.id));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    auto track = makeExtTrack(id, u"retained-first"_s);
    track.extensionConnectionId = first.id;
    muzaiten::test::NativeSignalSpy blocked(player.trackStartBlocked);
    muzaiten::test::NativeSignalSpy skipped(player.trackStartSkipped);
    muzaiten::test::NativeSignalSpy attempts(player.playbackSessionEvent);
    player.resetQueue({track}, 0, 1);
    player.playAt(0);
    QCOMPARE(blocked.size(), 1);
    QVERIFY(skipped.isEmpty());
    QVERIFY(attempts.isEmpty());
    QCOMPARE(player.queueIndex(), 0);
    QCOMPARE(player.playNextInsertIndex(), 1);
    QVERIFY(backend->playUrls.isEmpty());
    QVERIFY(readJsonl(resolvePath).isEmpty());
    QCOMPARE(fx.outboxEvents(id).size(), 3);

    track.extensionConnectionId = second.id;
    player.resetQueue({track});
    player.playAt(0);
    QTRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(readJsonl(resolvePath).last().value(u"connection"_s).toString(), QString::fromStdString(second.id));
    QCOMPARE(player.activeSource().connectionId, second.id);

    const auto lazyId = u"example.lazy-account"_s;
    HostFixture lazy;
    lazy.timing.maintenanceMs = 50;
    lazy.timing.idleMs = 300;
    QVERIFY(lazy.addE1b(lazyId, {}, {u"actions"_s, u"media.resolve"_s}));
    QVERIFY(lazy.start());
    QVERIFY(lazy.enableAndConnect(lazyId, {u"connections"_s, u"lease"_s}));
    const auto stored = lazy.activeConnection(lazyId)->ref;
    QTRY_COMPARE(lazy.status(lazyId)->state, ExtensionStatus::State::Stopped);
    auto *lazyBackend = new FakeBackend;
    PlayerCore lazyPlayer(lazyBackend);
    lazyPlayer.setMediaResolver(&lazy.host->resolver());
    muzaiten::test::NativeSignalSpy lazySkipped(lazyPlayer.trackStartSkipped);
    muzaiten::test::NativeSignalSpy lazyBlocked(lazyPlayer.trackStartBlocked);
    auto retained = makeExtTrack(lazyId, u"lazy-occurrence"_s);
    retained.extensionConnectionId = stored.id;
    lazyPlayer.resetQueue({retained});
    lazyPlayer.playAt(0);
    QTRY_COMPARE(lazyBackend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(lazyPlayer.activeSource().connectionId, stored.id);
    QVERIFY(lazyPlayer.activeSource().connectionGeneration > stored.generation);

    QVERIFY(muzaiten::jsonqt::boolField(
        lazy.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", lazyId.toStdString()}}), "ok"));
    lazy.callAction(lazyId, u"switch-account"_s, {{u"account"_s, u"replacement"_s}});
    QTRY_VERIFY(lazy.activeConnection(lazyId) && lazy.activeConnection(lazyId)->ref.id != stored.id);
    const auto replacement = lazy.activeConnection(lazyId)->ref;
    QTRY_COMPARE(lazy.status(lazyId)->state, ExtensionStatus::State::Stopped);
    retained.extensionConnectionId = replacement.id;
    lazyPlayer.resetQueue({retained});
    lazyPlayer.playAt(0);
    QTRY_COMPARE(lazyBlocked.size(), 1);
    QVERIFY(lazySkipped.isEmpty());
    QCOMPARE(lazyBackend->playUrls.size(), 1);
    QCOMPARE(readJsonl(QDir(lazy.stateDir(lazyId)).filePath(u"resolves.jsonl"_s)).size(), 1);

}

void ExtensionLeasesReportingTest::qualityChangeCancelsWireResolveAndFencesPausedSource()
{
    const auto id = u"example.policy"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id, u"hold-first-resolve"_s));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    const QDir fixture(fx.stateDir(id));
    const auto resolves = fixture.filePath(u"resolves.jsonl"_s);
    const auto releases = fixture.filePath(u"lease_releases.jsonl"_s);
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.resetQueue({makeExtTrack(id, u"track-hires"_s)});

    player.playAt(0);
    QTRY_COMPARE(readJsonl(resolves).size(), 1);
    QualityPolicy cd{QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 16}};
    player.setQualityPolicy(cd);
    QVERIFY(touchFile(fixture.filePath(u"complete-resolve"_s)));
    QTRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(backend->playUrls.size(), 1);
    QCOMPARE(player.activeSource().actualRendition.bitDepth, 16);
    QTRY_VERIFY(std::ranges::any_of(readJsonl(releases), [](const auto &row) {
        return row.value(u"lease"_s).toString() == u"lease-1"_s;
    }));

    player.togglePlayPause();
    QCOMPARE(backend->state(), PlaybackBackend::State::Paused);
    const QString session = QString::fromStdString(player.currentPlaybackSessionId());
    player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 24}});
    player.play();
    QCOMPARE(backend->state(), PlaybackBackend::State::Paused);
    QTRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(backend->playUrls.size(), 2);
    QCOMPARE(player.activeSource().actualRendition.bitDepth, 24);
    QCOMPARE(player.currentPlaybackSessionId(), session);
}

void ExtensionLeasesReportingTest::nativeDelayedServiceSource_data()
{
    QTest::addColumn<bool>("outputAvailable");
    QTest::addColumn<bool>("changeQuality");
    QTest::addColumn<bool>("sharedEndpointLoss");
    QTest::addColumn<bool>("expiresWhileHeld");
    QTest::addColumn<bool>("grantLease");
    QTest::newRow("revoke-held") << false << false << false << false << true;
    QTest::newRow("supersede-held") << false << true << false << false << true;
    QTest::newRow("supersede-preroll") << true << true << false << false << true;
    QTest::newRow("revoke-after-endpoint-loss") << true << false << true << false << true;
    QTest::newRow("expired-direct-return") << false << false << false << true << true;
    QTest::newRow("expired-shared-return-without-lease") << true << false << true << true << false;
}

void ExtensionLeasesReportingTest::nativeDelayedServiceSource()
{
    QFETCH(bool, outputAvailable);
    QFETCH(bool, changeQuality);
    QFETCH(bool, sharedEndpointLoss);
    QFETCH(bool, expiresWhileHeld);
    QFETCH(bool, grantLease);
    const auto id = u"example.delayed"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.start());
    QStringList grants{u"connections"_s};
    if (grantLease) grants.append(u"lease"_s);
    QVERIFY(fx.enableAndConnect(id, grants));
    muzaiten::test::NativeTestTcpServer origin;
    QVERIFY(origin.listen());
    const auto wav = readRawFile(QDir(QString::fromStdString(fx.paths.dataRoot)).filePath(id + u"/fixture.wav"_s));
    QVERIFY(!wav.isEmpty());
    QVERIFY(touchFile(QDir(fx.stateDir(id)).filePath(u"fixture-http"_s), QByteArray::number(origin.serverPort())));
    QList<QByteArray> opened;
    QPointer<muzaiten::test::NativeTestSocket> audioRequest;
    origin.onNewConnection([&] {
        auto *socket = origin.nextPendingConnection();
        socket->onDisconnected([socket] { socket->deleteLater(); });
        socket->onReadyRead([&, socket] {
            if (!socket->peek(4096).contains("\r\n\r\n")) return;
            const auto path = socket->readAll().split(' ').value(1);
            opened.append(path);
            if (path.contains("/native-delayed/2/")) audioRequest = socket;
        });
    });

    const bool startsInPreroll = outputAvailable;
    auto *backend = new GStreamerPlaybackBackend;
    PlaybackProfile profile;
    profile.mode = "bit-perfect";
    backend->setProfile(profile);
    backend->setDirectDeviceCheck([&](const auto &, const auto &) {
        return PlaybackBackend::DirectDevice{outputAvailable, "hw:0", "Fixture"};
    });
    qint64 clock = QDateTime::currentMSecsSinceEpoch();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.setClock([&] { return clock; });
    const int initialDepth = grantLease ? 16 : 24;
    player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = initialDepth}});
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    muzaiten::test::NativeSignalSpy finished(backend->finished);
    player.resetQueue({makeExtTrack(id, u"native-delayed"_s)});
    player.playAt(0);
    QTRY_VERIFY(backend->hasSource());
    if (startsInPreroll) {
        QTRY_COMPARE(opened.size(), 1);
        QVERIFY(opened.front().contains("/native-delayed/1/" + QByteArray::number(initialDepth)));
    } else {
        QCOMPARE(backend->state(), PlaybackBackend::State::Buffering);
        QVERIFY(opened.isEmpty());
    }
    const std::string endpoint = "fixture-shared-endpoint";
    if (sharedEndpointLoss) {
        // Send the endpoint transition through the production callbacks while
        // the real playbin uses the silent test sink.
        backend->m_sinkFactory = "pipewiresink";
        backend->m_profile.mode = "shared";
        backend->m_profile.sharedEndpoint = endpoint;
        backend->m_profile.sharedEndpointFallback = false;
        backend->handleEndpointRemoved(endpoint);
        QCOMPARE(backend->state(), PlaybackBackend::State::Buffering);
    }
    const QString session = QString::fromStdString(player.currentPlaybackSessionId());
    QVERIFY(!session.isEmpty());
    const auto storedStart = QJsonDocument::fromJson(outboxQuery(fx.paths.outboxPath,
        u"SELECT payload FROM events WHERE extension_id=? AND session=? AND event_seq=1"_s, {id, session}).toByteArray()).object();
    QCOMPARE(storedStart.value(u"kind"_s).toString(), u"started"_s);
    if (expiresWhileHeld) {
        QCOMPARE(player.activeSource().lease.valid(), grantLease);
        clock = player.activeSource().expiresAtMs + 1;
        // The producer of the next handle uses wall time. Only the old
        // handle's expiry needs the advanced clock at the reopen boundary.
        backend->serviceSourceOpenBlocked.connect([&](qint64, bool) {
            clock = QDateTime::currentMSecsSinceEpoch();
        });
    } else if (changeQuality) {
        player.setQualityPolicy({QualityPolicy::Mode::Strict, {.codec = "flac", .bitDepth = 24}});
    } else {
        fx.callAction(id, u"invalidate-lease"_s, {{u"lease"_s, u"lease-1"_s}});
        QTRY_VERIFY(!player.activeSource().lease.valid());
    }
    outputAvailable = true;
    if (sharedEndpointLoss) backend->handleEndpointAdded(endpoint);
    else backend->retryDirectDevice();
    if (!expiresWhileHeld) {
        QTest::qWait(100);
        QCOMPARE(opened.size(), startsInPreroll ? 1 : 0);
        QVERIFY(!audioRequest);
        QVERIFY(!backend->hasSource());
        QCOMPARE(finished.size(), 0);
        player.play();
    }
    QTRY_VERIFY(audioRequest);
    QCOMPARE(opened.size(), startsInPreroll ? 2 : 1);
    const auto rendition = QByteArray::number(changeQuality ? 24 : initialDepth);
    QVERIFY(opened.back().contains("/native-delayed/2/" + rendition));
    QCOMPARE(player.activeSource().lease.leaseId, grantLease ? std::string("lease-2") : std::string());
    QCOMPARE(player.currentPlaybackSessionId(), session.toStdString());
    audioRequest->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: audio/wav\r\nContent-Length: "
                       + QByteArray::number(wav.size()) + "\r\n\r\n" + wav);
    audioRequest->disconnectFromHost();
    QTRY_COMPARE(finished.size(), 1);
    QTRY_COMPARE(outboxQuery(fx.paths.outboxPath,
        u"SELECT ended FROM sessions WHERE extension_id=? AND session=?"_s, {id, session}).toInt(), 1);
    QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT count(*) FROM sessions WHERE extension_id=?"_s, {id}).toInt(), 1);
    const auto terminal = QJsonDocument::fromJson(outboxQuery(fx.paths.outboxPath,
        u"SELECT payload FROM sessions WHERE extension_id=? AND session=?"_s, {id, session}).toByteArray()).object();
    QCOMPARE(terminal.value(u"kind"_s).toString(), u"ended"_s);
    QCOMPARE(terminal.value(u"reason"_s).toString(), u"natural"_s);
}

void ExtensionLeasesReportingTest::lateResolveReservesReleaseAtProcessLimit()
{
    const auto id = u"example.late-resolve"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id, u"duplicate-late-success"_s));
    auto manifest = ExtensionManifestReader::read(
        QDir(QString::fromStdString(fx.paths.manifestDirs.front())).filePath(id + u".extension.json"_s).toStdString());
    QVERIFY(manifest.valid);
    manifest.status.granted = manifest.status.capabilities;
    manifest.status.granted.push_back("lease");
    manifest.status.granted.push_back("connections");
    ExtensionProcess process(manifest, fx.dir.filePath(u"data"_s).toStdString(),
                             fx.dir.filePath(u"state"_s).toStdString(),
                             fx.dir.filePath(u"cache"_s).toStdString());
    const ExtensionConnectionRef scope{std::string(32, '1'), 7};
    process.requested = [&](const auto &method, const auto &, const auto &, auto reply) {
        if (method == "connections.open") reply(scope.toJson(), {});
        else reply({}, "unknown_method");
    };
    QVERIFY(process.start());
    QTRY_VERIFY(process.ready());
    QTRY_COMPARE(readJsonl(fx.dir.filePath(u"state/connections.jsonl"_s)).size(), 1);
    auto params = scope.toJson();
    params["item"] = "held";
    params["occurrence"] = "synthetic-occurrence";
    int terminal = 0;
    QString timedOut, reentrant;
    process.request(1, "media.resolve", params, 100, [&](auto result) {
        ++terminal;
        timedOut = QString::fromStdString(result.error.code);
        process.request(17, "media.resolve", params, 2000, [&](auto again) { reentrant = QString::fromStdString(again.error.code); });
    });
    for (int i = 2; i <= 16; ++i)
        process.request(i, "fixture.fill", {}, 2000, [](auto) {});
    // Drive the actual process wire read past the deadline before the Qt timeout
    // event runs, so the late success itself retires the caller.
    QTest::qSleep(150);
    QVERIFY(touchFile(fx.dir.filePath(u"state/complete-resolve"_s)));
    QVERIFY(process.waitForReadyRead(1000));
    QCOMPARE(terminal, 1);
    QCOMPARE(timedOut, u"timeout"_s);
    const auto releases = fx.dir.filePath(u"state/lease_releases.jsonl"_s);
    QTRY_COMPARE(readJsonl(releases).size(), 1);
    QCOMPARE(reentrant, u"extension_busy"_s);
    const auto release = readJsonl(releases).front();
    QCOMPARE(release.value(u"lease"_s).toString(), u"lease-1"_s);
    QCOMPARE(release.value(u"occurrence"_s).toString(), u"synthetic-occurrence"_s);
    QCOMPARE(ExtensionConnectionRef::read(fromQObj(release)), std::optional{scope});
    QTRY_VERIFY(process.idle());
    QString laterLease;
    process.request(18, "media.resolve", params, 2000, [&](auto result) {
        if (result.ok()) laterLease = muzaiten::jsonqt::qstr(*result.value, "lease");
    });
    QTRY_COMPARE(laterLease, u"lease-2"_s);
    QCOMPARE(terminal, 1);
    QCOMPARE(readJsonl(releases).size(), 1);
}

void ExtensionLeasesReportingTest::nativeAdvanceRequiresDurableStart()
{
    const auto id = u"example.native-advance"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id, u"expire-check"_s));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    muzaiten::test::NativeSignalSpy skipped(player.trackStartSkipped);
    muzaiten::test::NativeSignalSpy preparedStarted(backend->preparedTrackStarted);
    const auto resolves = QDir(fx.stateDir(id)).filePath(u"resolves.jsonl"_s);
    const auto run = [&] {
        player.resetQueue({makeExtTrack(id, u"native-first"_s), makeExtTrack(id, u"native-second"_s)});
        player.playAt(0);
    };
    run();
    QTRY_VERIFY(player.currentTrack().path.ends_with("/native-second"));
    QCOMPARE(preparedStarted.size(), 0);
    QVERIFY(std::ranges::any_of(readJsonl(resolves), [](const auto &row) {
        return row.value(u"item"_s).toString() == u"native-second"_s
            && row.value(u"purpose"_s).toString() == u"revalidate"_s;
    }));
    player.stop();

    // A write-only fault installed after the worker initialized permits the
    // first stream and the successor resolve. The successor cannot open.
    QVERIFY(outboxQuery(fx.paths.outboxPath, uR"(CREATE TRIGGER reject_second_start BEFORE INSERT ON events
        WHEN json_extract(NEW.payload,'$.kind')='started'
         AND json_extract(NEW.payload,'$.item')='native-second'
        BEGIN SELECT RAISE(ABORT,'fixture write fault'); END)"_s).isValid());
    run();
    QTRY_COMPARE(skipped.size(), 1);
    QCOMPARE(preparedStarted.size(), 0);
    QVERIFY(player.currentTrack().path.ends_with("/native-first"));
    QVERIFY(!backend->hasSource());
    QVERIFY(!fx.host->isStorageHealthy());
}

void ExtensionLeasesReportingTest::nativeLoopbackDeliveryRefusesRedirects()
{
    const auto id = u"example.loopback"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id, u"timing"_s));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    const auto wav = readRawFile(QDir(QString::fromStdString(fx.paths.dataRoot)).filePath(id + u"/fixture.wav"_s));
    QVERIFY(!wav.isEmpty());

    muzaiten::test::NativeTestTcpServer origin, redirected;
    QVERIFY(origin.listen());
    QVERIFY(redirected.listen());
    int requests = 0;
    int redirects = 0;
    origin.onNewConnection([&] {
        auto *socket = origin.nextPendingConnection();
        socket->onDisconnected([socket] { socket->deleteLater(); });
        socket->onReadyRead([&, socket] {
            if (socket->bytesAvailable() < 4 || !socket->peek(4096).contains("\r\n\r\n")) return;
            const auto request = socket->readAll();
            ++requests;
            if (request.contains("/native-redirect")) {
                ++redirects;
                socket->write("HTTP/1.1 302 Found\r\nConnection: close\r\nContent-Length: 0\r\nLocation: http://127.0.0.1:"
                              + QByteArray::number(redirected.serverPort()) + "/track.wav\r\n\r\n");
            } else {
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(wav.size()) + "\r\n\r\n" + wav);
            }
            socket->disconnectFromHost();
        });
    });
    QVERIFY(touchFile(QDir(fx.stateDir(id)).filePath(u"fixture-http"_s), QByteArray::number(origin.serverPort())));
    const auto originalProxy = qgetenv("http_proxy");
    const auto restore = qScopeGuard([&] {
        if (originalProxy.isNull()) qunsetenv("http_proxy");
        else qputenv("http_proxy", originalProxy);
    });
    qputenv("http_proxy", "http://127.0.0.1:" + QByteArray::number(redirected.serverPort()));
    int prohibited = 0;
    redirected.onNewConnection([&] { ++prohibited; });
    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    muzaiten::test::NativeSignalSpy errors(backend->errorOccurred);
    muzaiten::test::NativeSignalSpy finished(backend->finished);
    player.resetQueue({makeExtTrack(id, u"native-http"_s)});
    player.playAt(0);
    QTRY_COMPARE(finished.size(), 1);
    QCOMPARE(errors.size(), 0);
    QVERIFY(requests >= 1);
    player.resetQueue({makeExtTrack(id, u"native-redirect"_s)});
    player.playAt(0);
    QTRY_VERIFY(!errors.isEmpty());
    QVERIFY(redirects >= 1);
    QCOMPARE(prohibited, 0);
}

void ExtensionLeasesReportingTest::activeLoopbackLeaseSurvivesIdleTimeout()
{
    const auto id = u"example.loopback-idle"_s;
    HostFixture fx;
    fx.timing.maintenanceMs = 25;
    fx.timing.idleMs = 180;
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));

    auto *backend = new FakeBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    player.resetQueue({makeExtTrack(id, u"track-gateway"_s)});
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    QCOMPARE(player.activeSource().deliveryKind, u"loopback-gateway"_s);
    QVERIFY(player.activeSource().lease.valid());

    // Pause and wait beyond idleMs: active lease must keep the loopback gateway process alive.
    player.togglePlayPause();
    QCOMPARE(backend->state(), PlaybackBackend::State::Paused);
    QTest::qWait(420);
    QCOMPARE(fx.status(id)->state, ExtensionStatus::State::Ready);

    // Stopping releases the lease and allows the idle timer to reclaim the extension cleanly.
    player.stop();
    QVERIFY(QTest::qWaitFor([&] { return fx.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
}

void ExtensionLeasesReportingTest::loopbackGatewayRangeSeeking()
{
    const auto id = u"example.loopback-range"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    const auto wav = readRawFile(QDir(QString::fromStdString(fx.paths.dataRoot)).filePath(id + u"/fixture.wav"_s));
    QVERIFY(wav.size() > 64);

    muzaiten::test::NativeTestTcpServer origin, decoy;
    QVERIFY(origin.listen());
    QVERIFY(decoy.listen());
    int requests = 0;
    int rangeRequests = 0;
    origin.onNewConnection([&] {
        auto *socket = origin.nextPendingConnection();
        socket->onDisconnected([socket] { socket->deleteLater(); });
        socket->onReadyRead([&, socket] {
            if (socket->bytesAvailable() < 4 || !socket->peek(8192).contains("\r\n\r\n")) return;
            const auto request = socket->readAll();
            ++requests;
            const qsizetype total = wav.size();
            qsizetype start = 0;
            qsizetype end = total - 1;
            bool partial = false;
            const auto lines = request.split('\n');
            for (const auto &rawLine : lines) {
                const auto line = rawLine.trimmed();
                if (line.toLower().startsWith("range: bytes=")) {
                    const auto spec = line.mid(13);
                    const auto dash = spec.indexOf('-');
                    if (dash >= 0) {
                        bool okStart = false;
                        const qsizetype parsedStart = spec.left(dash).toLongLong(&okStart);
                        if (okStart && parsedStart >= 0 && parsedStart < total) {
                            start = parsedStart;
                            const auto endPart = spec.mid(dash + 1);
                            bool okEnd = false;
                            const qsizetype parsedEnd = endPart.toLongLong(&okEnd);
                            if (okEnd && parsedEnd >= start && parsedEnd < total) end = parsedEnd;
                            partial = true;
                            ++rangeRequests;
                        }
                    }
                }
            }
            const QByteArray slice = wav.mid(start, end - start + 1);
            if (partial) {
                socket->write("HTTP/1.1 206 Partial Content\r\nConnection: close\r\nAccept-Ranges: bytes\r\n"
                              "Content-Type: audio/wav\r\nContent-Range: bytes "
                              + QByteArray::number(start) + "-" + QByteArray::number(end) + "/"
                              + QByteArray::number(total) + "\r\nContent-Length: "
                              + QByteArray::number(slice.size()) + "\r\n\r\n" + slice);
            } else {
                socket->write("HTTP/1.1 200 OK\r\nConnection: close\r\nAccept-Ranges: bytes\r\n"
                              "Content-Type: audio/wav\r\nContent-Length: "
                              + QByteArray::number(slice.size()) + "\r\n\r\n" + slice);
            }
            socket->disconnectFromHost();
        });
    });

    QVERIFY(touchFile(QDir(fx.stateDir(id)).filePath(u"fixture-http"_s), QByteArray::number(origin.serverPort())));
    const auto originalProxy = qgetenv("http_proxy");
    const auto restore = qScopeGuard([&] {
        if (originalProxy.isNull()) qunsetenv("http_proxy");
        else qputenv("http_proxy", originalProxy);
    });
    qputenv("http_proxy", "http://127.0.0.1:" + QByteArray::number(decoy.serverPort()));
    int prohibited = 0;
    decoy.onNewConnection([&] { ++prohibited; });

    auto *backend = new GStreamerPlaybackBackend;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });
    muzaiten::test::NativeSignalSpy errors(backend->errorOccurred);
    muzaiten::test::NativeSignalSpy finished(backend->finished);

    player.resetQueue({makeExtTrack(id, u"native-http"_s)});
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    player.seekTo(50);
    QTRY_COMPARE(finished.size(), 1);
    QCOMPARE(errors.size(), 0);
    QVERIFY(requests >= 1);
    QCOMPARE(prohibited, 0);
}

void ExtensionLeasesReportingTest::nativeShutdownCorrelatesAcceptedHistory()
{
    const auto id = u"example.shutdown-history"_s;
    HostFixture fx;
    const auto original = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restore = qScopeGuard([&] {
        if (original.isNull()) qunsetenv("MUZAITEN_STATE_ROOT");
        else qputenv("MUZAITEN_STATE_ROOT", original);
    });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.dir.path()));
    auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    QVERIFY(QDir().mkpath(QString::fromStdString(fx.paths.manifestDirs.front())));
    QVERIFY(fx.addE1b(id));
    auto *backend = new FakeBackend;
    AppCore app(std::move(stores), backend, nullptr);
    auto *host = app.extensionHost();
    QTRY_VERIFY(host->isStorageHealthy());
    QVERIFY(host->setEnabled(id.toStdString(), true, false, {"lease"}));
    app.player()->resetQueue({makeExtTrack(id, u"correlated"_s)});
    app.player()->playAt(0);
    QTRY_COMPARE(backend->state(), PlaybackBackend::State::Playing);
    const auto session = app.player()->currentPlaybackSessionId();
    QVERIFY(!session.empty());

    auto release = std::make_shared<QSemaphore>();
    app.historyWriter()->write([release](auto &) -> qint64 { return release->tryAcquire(1, 2500) ? 0 : -1; });
    emit app.listenTracker()->listenReached(app.player()->currentTrack(), QDateTime::currentSecsSinceEpoch());
    std::optional<bool> clean;
    app.beginShutdown([&](bool ok) { clean = ok; }, std::chrono::milliseconds(3000));
    QVERIFY(!clean.has_value());
    QTimer::singleShot(75, QCoreApplication::instance(), [release] { release->release(); });
    QTRY_VERIFY(clean.has_value());
    QVERIFY(*clean);
    QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT session FROM session_listens"_s).toString(), QString::fromStdString(session));
    QVERIFY(outboxQuery(fx.paths.outboxPath, u"SELECT listen_id FROM session_listens"_s).toString().startsWith(u"legacy:"_s));
}

void ExtensionLeasesReportingTest::selectedHistoryRecoversCommittedSessionCorrelation()
{
    const auto id = u"example.selected-history"_s;
    HostFixture fx;
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreEnv = qScopeGuard([&] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.dir.path()));
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    QVERIFY(QDir().mkpath(QString::fromStdString(fx.paths.manifestDirs.front())));
    QVERIFY(fx.addE1b(id));
    const auto generation = GenerationId::mint();
    const auto path = HistoryPath::checked(stores.profile(), generation);
    QVERIFY(path);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready.has_value());
        QVERIFY(*ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        QTRY_VERIFY(closed);
    }

    const auto historyFile = selectedDatabase(stores.profile(), generation, u"history.sqlite"_s);
    const auto acceptedHistory = historyFile + u".accepted"_s;
    QByteArray priorWitness;
    QVERIFY(!readRawFile(acceptedHistory).isEmpty());
    const auto stageCount = u"SELECT count(*) FROM scrobble_meta WHERE key LIKE 'session-listen/%'"_s;
    const auto pendingCount = u"SELECT count(*) FROM history_runtime WHERE kind='native-listen-association'"_s;
    const auto mappingCount = u"SELECT count(*) FROM session_listens"_s;
    QString playbackSession, connection, occurrence, listen, deliveryFile;
    ScrobbleDeliveryPath deliveryPath;
    WitnessFault witness(historyFile);
    const auto backend = [] { return new FakeBackend; };
    {
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        muzaiten::test::NativeSignalSpy environment(runtime.environmentReady);
        muzaiten::test::NativeSignalSpy stopped(runtime.stopped);
        runtime.start(stores, generation);
        QTRY_VERIFY(runtime.isReady());
        deliveryPath = environment.first().first().value<RuntimeEnvironment>().scrobbleDelivery;
        deliveryFile = QString::fromStdString(deliveryPath.file.path());
        auto *app = runtime.inlineRuntime();
        QVERIFY(app);
        auto *host = app->extensionHost();
        QTRY_VERIFY(host->isStorageHealthy());
        QVERIFY(host->setEnabled(id.toStdString(), true, false, {"connections", "lease"}));
        QVERIFY(muzaiten::jsonqt::boolField(
            host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", id.toStdString()}}), "ok"));
        QTRY_VERIFY(std::ranges::any_of(host->extensions(), [&](const auto &extension) {
            return extension.id == id.toStdString() && std::ranges::any_of(extension.connections, [](const auto &account) {
                return account.connected;
            });
        }));
        app->player()->resetQueue({makeExtTrack(id, u"selected"_s)});
        app->player()->playAt(0);
        QTRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
        playbackSession = QString::fromStdString(app->player()->currentPlaybackSessionId());
        connection = QString::fromStdString(app->player()->activeSource().connectionId);
        occurrence = QString::fromStdString(app->player()->currentTrack().queueOccurrenceId);
        QVERIFY(!playbackSession.isEmpty() && !connection.isEmpty());

        QVERIFY(witness.block());
        // Startup and playback can commit before the fault. Compare with the
        // exact accepted witness that the fault displaced, before the listen.
        priorWitness = readRawFile(acceptedHistory + u".saved"_s);
        QVERIFY(!priorWitness.isEmpty());
        QCOMPARE(outboxQuery(historyFile, u"SELECT count(*) FROM ops_command WHERE kind='native-listen'"_s).toInt(), 0);
        muzaiten::test::NativeSignalSpy notices(app->notice);
        emit app->listenTracker()->listenReached(app->player()->currentTrack(), 1700000100);
        QTRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
            return args.first().toString().startsWith(u"Listening history write failed"_s);
        }));
        listen = outboxQuery(historyFile, u"SELECT listen_id FROM ops_command WHERE kind='native-listen'"_s).toString();
        QVERIFY(listen.startsWith(u"listen_"_s));
        QCOMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 0);
        QCOMPARE(outboxQuery(deliveryFile, stageCount).toInt(), 0);
        QCOMPARE(outboxQuery(historyFile, pendingCount).toInt(), 1);
        {
            const auto snapshot = HistoryStore::open(*path);
            QVERIFY(snapshot);
            const auto row = snapshot->find(listen.toStdString());
            QVERIFY(row && *row);
            const auto &body = (*row)->body;
            const auto portable = QByteArrayView(reinterpret_cast<const char *>(body.data()), static_cast<qsizetype>(body.size()));
            QVERIFY(!portable.contains(playbackSession.toUtf8()));
            QVERIFY(!portable.contains(connection.toUtf8()));
        }
        runtime.shutdown();
        QTRY_COMPARE(stopped.size(), 1);
        QVERIFY(!stopped.first().first().toBool());
    }
    QVERIFY(witness.restore());
    QCOMPARE(readRawFile(acceptedHistory), priorWitness);

    // A staged association without a native receipt has no delivery effect.
    {
        ScrobbleDeliveryStore delivery(deliveryPath);
        QVERIFY(delivery.isOpen());
        QVERIFY(delivery.stageSessionListen({TypeId::mint("listen").format(),
            id.toStdString(), "rejected-session", {}, {}, connection.toStdString()}));
    }
    QVERIFY(outboxQuery(fx.paths.outboxPath, uR"(CREATE TRIGGER reject_mapping BEFORE INSERT ON session_listens
        BEGIN SELECT RAISE(ABORT,'fixture correlation write fault'); END)"_s).isValid());
    for (int restart = 0; restart < 3; ++restart) {
        const bool outboxFault = restart == 0;
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        muzaiten::test::NativeSignalSpy stopped(runtime.stopped);
        muzaiten::test::NativeSignalSpy notices(runtime.notice);
        runtime.start(stores, generation);
        QTRY_VERIFY(runtime.isReady());
        QVERIFY(readRawFile(acceptedHistory) != priorWitness);
        if (outboxFault) {
            QTRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
                return args.first().toString().startsWith(u"Listening history write failed"_s);
            }));
            QCOMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 0);
            QCOMPARE(outboxQuery(historyFile, pendingCount).toInt(), 1);
        } else {
            QTRY_COMPARE(outboxQuery(fx.paths.outboxPath, mappingCount).toInt(), 1);
            QTRY_COMPARE(outboxQuery(deliveryFile, stageCount).toInt(), 0);
            QTRY_COMPARE(outboxQuery(historyFile, pendingCount).toInt(), 0);
            QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT session FROM session_listens"_s).toString(), playbackSession);
            QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT listen_id FROM session_listens"_s).toString(), listen);
            QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT connection_id FROM session_listens"_s).toString(), connection);
            QCOMPARE(outboxQuery(historyFile, u"SELECT count(*) FROM ops_command WHERE kind='native-listen'"_s).toInt(), 1);
        }
        runtime.shutdown();
        QTRY_COMPARE(stopped.size(), 1);
        if (outboxFault) QVERIFY(outboxQuery(fx.paths.outboxPath, u"DROP TRIGGER reject_mapping"_s).isValid());
        if (restart == 1) {
            // The outbox may have committed before the pending row could be retired.
            // Replay the committed association exactly. The service track
            // can already have a held recording when the listen is written.
            const auto recording = outboxQuery(fx.paths.outboxPath,
                u"SELECT recording_id FROM session_listens"_s);
            QVERIFY(recording.isValid());
            QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT occurrence_id FROM session_listens"_s).toString(), occurrence);
            ScrobbleDeliveryStore delivery(deliveryPath);
            QVERIFY(delivery.stageSessionListen({listen.toStdString(), id.toStdString(), playbackSession.toStdString(),
                recording.toString().toStdString(), occurrence.toStdString(), connection.toStdString()}));
        }
    }
}

void ExtensionLeasesReportingTest::selectedHistoryOwnsTheListen_data()
{
    QTest::addColumn<bool>("grantReports");
    QTest::addColumn<bool>("refuseHistory");
    QTest::newRow("metadata-fault-without-report-grant") << false << false;
    QTest::newRow("metadata-fault-after-durable-report-start") << true << false;
    QTest::newRow("history-refuses-before-commit") << true << true;
}

void ExtensionLeasesReportingTest::selectedHistoryOwnsTheListen()
{
    QFETCH(bool, grantReports);
    QFETCH(bool, refuseHistory);
    const auto id = u"example.native-listen"_s;
    HostFixture fx;
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreEnv = qScopeGuard([&] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.dir.path()));
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    QVERIFY(QDir().mkpath(QString::fromStdString(fx.paths.manifestDirs.front())));
    QJsonArray required{u"actions"_s, u"media.resolve"_s};
    if (grantReports) required.append(u"playback.report"_s);
    QVERIFY(fx.addE1b(id, {}, required));
    const auto generation = GenerationId::mint();
    const auto path = HistoryPath::checked(stores.profile(), generation);
    QVERIFY(path);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready && *ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        QTRY_VERIFY(closed);
    }

    const auto historyFile = selectedDatabase(stores.profile(), generation, u"history.sqlite"_s);
    const auto count = u"SELECT count(*) FROM ops_command WHERE kind='native-listen'"_s;
    const auto first = u"SELECT listen_id FROM ops_command WHERE kind='native-listen'"_s;
    const auto mappings = u"SELECT count(*) FROM session_listens"_s;
    const auto pending = u"SELECT count(*) FROM history_runtime WHERE kind='native-listen-association'"_s;
    const auto writeFault = u"SELECT count(*) FROM sqlite_master WHERE name='refuse_session_stage'"_s;
    const auto backend = [] { return new FakeBackend; };
    QString delivery, listen, session, connection;
    {
        RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
        muzaiten::test::NativeSignalSpy environment(runtime.environmentReady);
        muzaiten::test::NativeSignalSpy stopped(runtime.stopped);
        runtime.start(stores, generation);
        QTRY_VERIFY(runtime.isReady());
        delivery = QString::fromStdString(environment.first().first().value<RuntimeEnvironment>().scrobbleDelivery.file.path());
        auto *app = runtime.inlineRuntime();
        auto *host = app->extensionHost();
        QTRY_VERIFY(host->isStorageHealthy());
        QVERIFY(host->setEnabled(id.toStdString(), true, false, {"connections"}));
        QVERIFY(muzaiten::jsonqt::boolField(
            host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", id.toStdString()}}), "ok"));
        QTRY_VERIFY(std::ranges::any_of(host->extensions(), [&](const auto &extension) {
            return extension.id == id.toStdString() && std::ranges::any_of(extension.connections, [](const auto &account) {
                return account.connected;
            });
        }));
        app->player()->resetQueue({makeExtTrack(id, u"selected"_s)});
        app->player()->playAt(0);
        QTRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
        auto *transport = static_cast<FakeBackend *>(app->backend());
        transport->advancePosition(1);
        transport->advancePosition(2);
        session = QString::fromStdString(app->player()->currentPlaybackSessionId());
        connection = QString::fromStdString(app->player()->activeSource().connectionId);
        QVERIFY(!session.isEmpty() && !connection.isEmpty());
        QVERIFY(!app->player()->activeSource().lease.valid());
        QVERIFY(outboxQuery(delivery, uR"(CREATE TRIGGER refuse_session_stage BEFORE INSERT ON scrobble_meta
            WHEN NEW.key LIKE 'session-listen/%'
            BEGIN SELECT RAISE(ABORT,'fixture metadata write failure'); END)"_s).isValid());

        sqlite3 *writer = nullptr;
        const auto releaseLock = qScopeGuard([&] { if (writer) sqlite3_close(writer); });
        if (refuseHistory) {
            QCOMPARE(sqlite3_open_v2(QFile::encodeName(historyFile).constData(), &writer, SQLITE_OPEN_READWRITE, nullptr), SQLITE_OK);
            QCOMPARE(sqlite3_exec(writer, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        }
        muzaiten::test::NativeSignalSpy notices(app->notice);
        emit app->listenTracker()->listenReached(app->player()->currentTrack(), 1700000100);
        if (refuseHistory) {
            QTRY_VERIFY(std::ranges::any_of(notices, [](const auto &args) {
                return args.first().toString().startsWith(u"Listening history write failed"_s);
            }));
            QCOMPARE(sqlite3_exec(writer, "ROLLBACK", nullptr, nullptr, nullptr), SQLITE_OK);
        } else {
            QTRY_COMPARE(outboxQuery(historyFile, count).toInt(), 1);
            listen = outboxQuery(historyFile, first).toString();
            QVERIFY(listen.startsWith(u"listen_"_s));
        }
        runtime.shutdown();
        QTRY_COMPARE(stopped.size(), 1);
        QCOMPARE(stopped.first().first().toBool(), !refuseHistory);
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline, backend);
    muzaiten::test::NativeSignalSpy stopped(runtime.stopped);
    runtime.start(stores, generation);
    QTRY_VERIFY(runtime.isReady());
    QCOMPARE(outboxQuery(delivery, writeFault).toInt(), 1);
    QCOMPARE(outboxQuery(historyFile, count).toInt(), refuseHistory ? 0 : 1);
    if (!refuseHistory) QCOMPARE(outboxQuery(historyFile, first).toString(), listen);
    QCOMPARE(outboxQuery(historyFile, pending).toInt(), 0);
    QCOMPARE(outboxQuery(fx.paths.outboxPath, mappings).toInt(), grantReports && !refuseHistory ? 1 : 0);
    if (grantReports && !refuseHistory) {
        QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT listen_id FROM session_listens"_s).toString(), listen);
        QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT session FROM session_listens"_s).toString(), session);
        QCOMPARE(outboxQuery(fx.paths.outboxPath, u"SELECT connection_id FROM session_listens"_s).toString(), connection);
    }
    runtime.shutdown();
    QTRY_COMPARE(stopped.size(), 1);
    QVERIFY(stopped.first().first().toBool());
}

void ExtensionLeasesReportingTest::connectionlessBarePlaybackCreatesFlaggableCoreRecording()
{
    HostFixture fx;
    const auto previous = qgetenv("MUZAITEN_STATE_ROOT");
    const auto restoreEnv = qScopeGuard([&] { qputenv("MUZAITEN_STATE_ROOT", previous); });
    qputenv("MUZAITEN_STATE_ROOT", QFile::encodeName(fx.dir.path()));
    const auto stores = StoreGeneration::select();
    fx.paths = ExtensionHost::defaultPaths(stores.profile());
    QVERIFY(QDir().mkpath(QString::fromStdString(fx.paths.manifestDirs.front())));

    const auto patchMetadataTitle = [&](const QString &extId, const QByteArray &title) {
        QFile script(fx.dir.filePath(u"bin/"_s + extId + u".py"_s));
        if (!script.open(QIODevice::ReadWrite)) return false;
        QByteArray content = script.readAll();
        const QByteArray anchor = "\"source_attribution\": \"Synthetic Provider Label\",\n";
        const QByteArray replacement = anchor + "            \"metadata\": {\"title\": \"" + title + "\"},\n";
        if (!content.contains(anchor)) return false;
        content.replace(anchor, replacement);
        if (!script.resize(0) || !script.seek(0)) return false;
        return script.write(content) == content.size();
    };
    const auto addYtmManifestFields = [&](const QString &extId) {
        QFile manifestFile(QDir(QString::fromStdString(fx.paths.manifestDirs.front())).filePath(extId + u".extension.json"_s));
        if (!manifestFile.open(QIODevice::ReadWrite)) return false;
        auto manifest = QJsonDocument::fromJson(manifestFile.readAll()).object();
        manifest.insert(u"services"_s, QJsonArray{u"youtube-music"_s, u"youtube"_s});
        manifest.insert(u"service_items"_s, QJsonObject{{u"recording"_s, QJsonObject{
            {u"service"_s, u"youtube"_s}, {u"item"_s, u"video"_s}, {u"playable"_s, true}}}});
        const auto encoded = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        if (!manifestFile.resize(0) || !manifestFile.seek(0)) return false;
        return manifestFile.write(encoded) == encoded.size();
    };

    const auto connlessId = u"example.connectionless"_s;
    const auto connectedId = u"example.connected"_s;
    const auto signedOutId = u"example.signedout"_s;
    const auto connlessItem = u"Abc_def-123"_s;
    const auto connectedItem = u"ConnVid_001"_s;
    QVERIFY(fx.addE1b(connlessId, {}, {u"actions"_s, u"media.resolve"_s}, {}));
    QVERIFY(patchMetadataTitle(connlessId, "Connectionless synthetic track"));
    QVERIFY(addYtmManifestFields(connlessId));

    QVERIFY(fx.addE1b(connectedId, {}, {u"actions"_s, u"connections"_s, u"media.resolve"_s}, {}, u"acct-conn"_s));
    QVERIFY(patchMetadataTitle(connectedId, "Connected synthetic track"));
    QVERIFY(addYtmManifestFields(connectedId));

    QVERIFY(fx.addE1b(signedOutId, {}, {u"actions"_s, u"connections"_s, u"media.resolve"_s}, {}, u"acct-out"_s));
    QVERIFY(patchMetadataTitle(signedOutId, "Signed-out synthetic track"));
    QVERIFY(addYtmManifestFields(signedOutId));

    const auto generation = GenerationId::mint();
    const auto history = HistoryPath::checked(stores.profile(), generation);
    QVERIFY(history);
    {
        std::optional<CoreResult<void>> ready;
        DomainCoordinator seed(*history, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
        QTRY_VERIFY(ready && *ready);
        bool closed = false;
        seed.close([&] { closed = true; });
        QTRY_VERIFY(closed);
    }

    RuntimeHost runtime(RuntimeHost::Mode::Inline, [] { return new FakeBackend; });
    muzaiten::test::NativeSignalSpy stopped(runtime.stopped);
    runtime.start(stores, generation);
    QTRY_VERIFY(runtime.isReady());
    auto *app = runtime.inlineRuntime();
    auto *host = app->extensionHost();
    QTRY_VERIFY(muzaiten::jsonqt::boolField(
        host->handleIpc("extensions-status", muzaiten::native::Json::object()), "storage_ready"));

    QVERIFY2(host->setEnabled(connlessId.toStdString(), true), host->lastError().c_str());
    QVERIFY2(host->setEnabled(connectedId.toStdString(), true), host->lastError().c_str());
    QVERIFY2(host->setEnabled(signedOutId.toStdString(), true), host->lastError().c_str());
    QVERIFY(muzaiten::jsonqt::boolField(
        host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", connectedId.toStdString()}}), "ok"));
    QString connectedAccount;
    QTRY_VERIFY(!(connectedAccount = QString::fromStdString(host->activeConnectionId(connectedId.toStdString()))).isEmpty());

    const auto declared = host->serviceRouting()->extension(connlessId.toStdString());
    QVERIFY(declared.has_value());
    QVERIFY(!declared->usesConnections);
    QCOMPARE(declared->primaryService(), std::string("youtube-music"));
    QVERIFY(declared->playableServiceItem().has_value());
    QVERIFY(host->activeConnectionId(connlessId.toStdString()).empty());

    const auto file = selectedDatabase(stores.profile(), generation, u"core.sqlite"_s);
    const auto queryId = [&](const QString &ext, const QString &acct, const QString &svc,
                             const QString &itemKind, const QString &key, const QString &recKind) {
        return outboxQuery(file, uR"(SELECT COALESCE((SELECT public_id FROM ops_observation_identity
            WHERE scope = 1 AND extension = ? AND account = ? AND service = ? AND item = ?
              AND opaque_key = ? AND record_kind = ?), ''))"_s,
            {ext, acct, svc, itemKind, key, recKind}).toString();
    };

    // Part 1: Connectionless bare playback commits under scope=1, account='@extension' with private-metadata/1,
    // accepted listing-of, zero identified-by, durable recording, and durable never_radio flag.
    Track connlessTrack;
    connlessTrack.path = MediaRef{connlessId.toStdString(), connlessItem.toStdString()}.toUri();
    QVERIFY(connlessTrack.extensionConnectionId.empty());
    QVERIFY(connlessTrack.extensionListingId.empty());
    QVERIFY(!connlessTrack.extensionListing.has_value());
    QVERIFY(!connlessTrack.localCatalogue.has_value());

    app->player()->resetQueue({connlessTrack});
    app->player()->playAt(0);
    QTRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
    QCOMPARE(QString::fromStdString(app->player()->currentTrack().title), u"Connectionless synthetic track"_s);
    QVERIFY(app->player()->activeSource().connectionId.empty());
    QVERIFY(app->player()->activeSource().listingId.empty());

    QString recId;
    QString lstId;
    QTRY_VERIFY((recId = queryId(connlessId, u"@extension"_s, u"youtube"_s, u"video"_s, connlessItem, u"recording"_s))
                    .startsWith(u"recording_"_s));
    QTRY_VERIFY((lstId = queryId(connlessId, u"@extension"_s, u"youtube-music"_s, u"video"_s, connlessItem, u"listing"_s))
                    .startsWith(u"listing_"_s));
    QCOMPARE(outboxQuery(file, u"SELECT count(*) FROM ops_observation_identity WHERE account = 'media'"_s).toInt(), 0);
    QCOMPARE(outboxQuery(file, u"SELECT count(*) FROM ops_observation_identity WHERE scope = 0"_s).toInt(), 0);

    {
        const auto held = CoreStore::open(history->corePath());
        QVERIFY(held);
        const auto recRow = held->find(recId.toStdString());
        QVERIFY(recRow && *recRow);
        QCOMPARE(QString::fromStdString((*recRow)->kind), u"recording"_s);

        const auto lstRow = held->find(lstId.toStdString());
        QVERIFY(lstRow && *lstRow);
        const auto lstBody = decodeRecord((*lstRow)->body);
        QCOMPARE(QString::fromStdString(std::string(textMember(lstBody, "scope"))), u"account"_s);
        QCOMPARE(QString::fromStdString(std::string(textMember(lstBody, "service"))), u"youtube-music"_s);
        QCOMPARE(QString::fromStdString(std::string(textMember(lstBody, "key"))), connlessItem);
        QCOMPARE(QString::fromStdString(std::string(textMember(lstBody, "instance"))),
                 connlessId + u"/@extension/video/recording"_s);

        const auto resolved = held->recordingForHeldListing(lstId.toStdString());
        QVERIFY(resolved && resolved->has_value());
        QCOMPARE(QString::fromStdString(**resolved), recId);

        const auto linkHead = held->linkHeads({lstId.toStdString(), "listing-of", EntityTarget{recId.toStdString()}});
        QVERIFY(linkHead.has_value());
        QCOMPARE(linkHead->state, LinkState::Accepted);

        const auto evCount = outboxQuery(file,
            u"SELECT count(*) FROM record WHERE kind = 'evidence'"_s).toInt();
        QVERIFY(evCount >= 1);
        const auto idByCount = outboxQuery(file,
            u"SELECT count(*) FROM link_key WHERE relation = 'identified-by'"_s).toInt();
        QCOMPARE(idByCount, 0);
    }

    std::vector<std::string> changed;
    QVERIFY(app->setTrackFlagForSong(connlessTrack.path, "never_radio", true, &changed));
    QCOMPARE(changed, std::vector<std::string>{connlessTrack.path});

    // Part 2 (Connected-extension control): A connected extension's bare playback lands on its active connection ID
    // and never on @extension; a signed-out connection-capable extension refuses admission instead of using @extension.
    Track connTrack;
    connTrack.path = MediaRef{connectedId.toStdString(), connectedItem.toStdString()}.toUri();
    app->player()->resetQueue({connTrack});
    app->player()->playAt(0);
    QTRY_COMPARE(app->backend()->state(), PlaybackBackend::State::Playing);
    QCOMPARE(QString::fromStdString(app->player()->currentTrack().title), u"Connected synthetic track"_s);
    QTRY_VERIFY(queryId(connectedId, connectedAccount, u"youtube"_s, u"video"_s, connectedItem, u"recording"_s)
                    .startsWith(u"recording_"_s));
    QTRY_VERIFY(queryId(connectedId, connectedAccount, u"youtube-music"_s, u"video"_s, connectedItem, u"listing"_s)
                    .startsWith(u"listing_"_s));
    QCOMPARE(outboxQuery(file,
        u"SELECT count(*) FROM ops_observation_identity WHERE extension = ? AND account = '@extension'"_s,
        {connectedId}).toInt(), 0);

    Track signedOutTrack;
    signedOutTrack.path = MediaRef{signedOutId.toStdString(), "OutVid_0001"}.toUri();
    signedOutTrack.title = "Signed-out synthetic track";
    const auto refused = host->prepareExtensionTrackObservation(signedOutTrack);
    QVERIFY(!refused.has_value());
    QCOMPARE(outboxQuery(file,
        u"SELECT count(*) FROM ops_observation_identity WHERE extension = ? AND account = '@extension'"_s,
        {signedOutId}).toInt(), 0);

    runtime.shutdown();
    QTRY_COMPARE(stopped.size(), 1);
    QVERIFY(stopped.first().first().toBool());
}

// Exercises two helper processes, an account rotation, and 30+ Core read, enqueue,
// and link-proposal round trips without fixed sleeps (~2 s total).
void ExtensionLeasesReportingTest::listingOwnershipEnforcesPublicManifestAndAccountScope()
{
    const QString ownerId = u"example.owner"_s;
    const QString otherId = u"example.other"_s;
    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(ownerId, {}, {u"actions"_s, u"media.resolve"_s},
                      {u"connections"_s, u"library.read"_s, u"library.command"_s}, u"acct-A"_s));
    QVERIFY(fx.addE1b(otherId, {}, {u"actions"_s, u"media.resolve"_s},
                      {u"connections"_s, u"library.read"_s, u"library.command"_s}, u"acct-other"_s));
    const auto setServices = [&](const QString &extId, const QJsonArray &services) {
        QFile mf(QDir(QString::fromStdString(fx.paths.manifestDirs.front())).filePath(extId + u".extension.json"_s));
        if (!mf.open(QIODevice::ReadWrite)) return false;
        auto obj = QJsonDocument::fromJson(mf.readAll()).object();
        obj.insert(u"services"_s, services);
        const auto encoded = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        return mf.resize(0) && mf.seek(0) && mf.write(encoded) == encoded.size();
    };
    QVERIFY(setServices(ownerId, QJsonArray{u"youtube-music"_s}));
    QVERIFY(setServices(otherId, QJsonArray{u"qobuz"_s}));
    QVERIFY(fx.start());

    auto profile = AppPaths::Profile{};
    profile.root = QFileInfo(fx.dir.path()).canonicalFilePath().toStdString();
    profile.data = fx.dir.filePath(u"core-data"_s).toStdString();
    profile.state = fx.dir.filePath(u"core-state"_s).toStdString();
    profile.cache = fx.dir.filePath(u"core-cache"_s).toStdString();
    profile.config = fx.dir.filePath(u"core-config"_s).toStdString();
    for (const auto &d : {profile.data, profile.state, profile.cache, profile.config}) {
        const QString qd = QString::fromStdString(d);
        QVERIFY(QDir().mkpath(qd));
        QVERIFY(QFile::setPermissions(qd, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    const auto gen = GenerationId::mint();
    const auto corePath = CorePath::checked(profile, gen);
    const auto histPath = HistoryPath::checked(profile, gen);
    QVERIFY(corePath && histPath);

    std::optional<CoreResult<void>> ready;
    DomainCoordinator coordinator(*histPath, DomainOpen::InitializePair, [&](auto r) { ready = std::move(r); });
    QTRY_VERIFY(ready && *ready);
    fx.host->bindCatalogueOwner(coordinator);

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    Database library("ownership-library");
    PlaylistDatabase playlists("ownership-playlists");
    QueueSession session(player, library, playlists, *fx.settings, false);
    session.bindCore(coordinator);
    session.loadQueueState();
    fx.host->setQueueBridge({
        .currentQueue = [&] { return player.queue(); },
        .beginEnqueue = [&](bool playNext) { return session.beginExtensionEnqueue(playNext); },
    });

    QVERIFY(fx.enableAndConnect(ownerId, {u"connections"_s, u"library.read"_s, u"library.command"_s}));
    QVERIFY(fx.enableAndConnect(otherId, {u"connections"_s, u"library.read"_s, u"library.command"_s}));
    const auto connAOpt = fx.activeConnection(ownerId);
    const auto connOtherOpt = fx.activeConnection(otherId);
    QVERIFY(connAOpt && connOtherOpt);
    const QString connA = QString::fromStdString(connAOpt->ref.id);

    const std::string recPubYtm = TypeId::mint("recording").format();
    const std::string lstPubYtm = TypeId::mint("listing").format();
    const std::string recPubQobuz = TypeId::mint("recording").format();
    const std::string lstPubQobuz = TypeId::mint("listing").format();
    const std::string recAcctA = TypeId::mint("recording").format();
    const std::string lstAcctA = TypeId::mint("listing").format();
    const std::string recBadInst = TypeId::mint("recording").format();
    const std::string lstBadInst = TypeId::mint("listing").format();
    const std::string recExtOwned = TypeId::mint("recording").format();
    const std::string lstExtOwned = TypeId::mint("listing").format();
    const std::string recTarget = TypeId::mint("recording").format();

    const auto submitSync = [&](muzaiten::domain::CoreCommand cmd) -> CoreResult<CoreCommandOutcome> {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(cmd), [&](auto r) { out = std::move(r); });
        if (!req) return std::unexpected(req.error());
        if (!QTest::qWaitFor([&] { return out.has_value(); }, 5000))
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "timeout"});
        return *out;
    };

    {
        auto coreSnap = CoreStore::open(*corePath);
        QVERIFY(coreSnap);
        const auto install = coreSnap->installation();
        QVERIFY(install);
        const auto nowMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
        auto makeAnchor = [](std::string_view eid) {
            auto m = object();
            setMember(m, "id", stringValue(eid));
            return encodeRecord(m);
        };
        auto makePublicListing = [](std::string_view lid, std::string_view service, std::string_view key) {
            auto m = object();
            setMember(m, "id", stringValue(lid));
            setMember(m, "scope", stringValue("public"));
            setMember(m, "service", stringValue(service));
            setMember(m, "key", stringValue(key));
            return encodeRecord(m);
        };
        auto makeAccountListing = [](std::string_view lid, std::string_view service,
                                     std::string_view key, std::string_view instance) {
            auto m = object();
            setMember(m, "id", stringValue(lid));
            setMember(m, "scope", stringValue("account"));
            setMember(m, "service", stringValue(service));
            setMember(m, "key", stringValue(key));
            setMember(m, "instance", stringValue(instance));
            return encodeRecord(m);
        };
        auto makeLink = [&](std::string_view from, std::string_view to) {
            auto m = object();
            setMember(m, "id", stringValue(TypeId::mint("link").format()));
            setMember(m, "origin", stringValue(install->writerOrigin));
            setMember(m, "from", stringValue(from));
            setMember(m, "relation", stringValue("listing-of"));
            setMember(m, "to", stringValue(to));
            setMember(m, "state", stringValue("accepted"));
            setMember(m, "at", Value{nowMs});
            setMember(m, "supersedes", Value{Value::Array{}});
            return encodeRecord(m);
        };

        AdmitCatalogue batch;
        batch.origin = install->writerOrigin;
        for (const auto &r : {recPubYtm, recPubQobuz, recAcctA, recBadInst, recExtOwned, recTarget})
            batch.records.push_back({RecordKind::Recording, makeAnchor(r)});
        batch.records.push_back({RecordKind::Listing, makePublicListing(lstPubYtm, "youtube-music", "ytm-pub-1")});
        batch.records.push_back({RecordKind::Listing, makePublicListing(lstPubQobuz, "qobuz", "qobuz-pub-1")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstAcctA, "youtube-music", "acct-a-1", ownerId.toStdString() + "/" + connA.toStdString() + "/video/recording")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstBadInst, "youtube-music", "bad-inst-1", ownerId.toStdString() + "/wrong-conn/video/recording")});
        batch.records.push_back({RecordKind::Listing, makeAccountListing(
            lstExtOwned, "youtube-music", "ext-own-1", ownerId.toStdString() + "/@extension/video/recording")});
        batch.records.push_back({RecordKind::Link, makeLink(lstPubYtm, recPubYtm)});
        batch.records.push_back({RecordKind::Link, makeLink(lstPubQobuz, recPubQobuz)});
        batch.records.push_back({RecordKind::Link, makeLink(lstAcctA, recAcctA)});
        batch.records.push_back({RecordKind::Link, makeLink(lstBadInst, recBadInst)});
        batch.records.push_back({RecordKind::Link, makeLink(lstExtOwned, recExtOwned)});
        const auto seeded = submitSync({TypeId::mint("ext").format(), std::move(batch), {}});
        QVERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());

        for (const auto &[rec, score] : std::array<std::pair<std::string, unsigned>, 4>{{
                 {recPubYtm, 85U}, {recPubQobuz, 75U}, {recAcctA, 90U}, {recExtOwned, 70U}}}) {
            const auto rated = submitSync({TypeId::mint("edit").format(),
                EditAnnotation{install->listener, rec, static_cast<std::int64_t>(nowMs), RatingEdit{score}}, {}});
            QVERIFY(rated.has_value());
        }
    }

    // Seed v30 account observation ownership rows for lstAcctA, lstBadInst, and lstExtOwned.
    {
        bool flushed = false;
        coordinator.flush(coordinator.aliveToken(), [&](bool) { flushed = true; });
        QTRY_VERIFY(flushed);
        const auto dbFile = QString::fromStdString(corePath->filePath());
        const auto insertObs = [&](const QString &acct, const QString &key, const std::string &lid) {
            return outboxQuery(dbFile,
                u"INSERT INTO ops_observation_identity(scope,extension,account,service,item,opaque_key,record_kind,public_id) "
                u"VALUES(1, ?, ?, 'youtube-music', 'video', ?, 'listing', ?)"_s,
                {ownerId, acct, key, QString::fromStdString(lid)}).isValid();
        };
        QVERIFY(insertObs(connA, u"acct-a-1"_s, lstAcctA));
        QVERIFY(insertObs(connA, u"bad-inst-1"_s, lstBadInst));
        QVERIFY(insertObs(u"@extension"_s, u"ext-own-1"_s, lstExtOwned));
    }

    // An accepted enqueue changes the live queue, and the queue session saves
    // it to Core after a debounce, advancing the frontier. Saving it first
    // keeps that write from landing between this read and the command.
    auto currentFrontier = [&]() -> qint64 {
        std::optional<bool> saved;
        session.flushCoreQueue([&](bool ok) { saved = ok; });
        if (!QTest::qWaitFor([&] { return saved.has_value(); }, 5000) || !*saved) return -1;
        const auto snap = CoreStore::open(*corePath);
        if (!snap) return -1;
        const auto inst = snap->installation();
        return inst ? static_cast<qint64>(inst->frontier) : -1;
    };
    int opSeq = 0;
    const auto errorCode = [](const QJsonObject &reply) {
        return reply.value(u"error"_s).toObject().value(u"code"_s).toString();
    };
    const auto checkRead = [&](const QString &ext, const std::string &listing, bool expectAllowed, int expectedScore = 0) {
        const auto src = fx.callAction(ext, u"lib-read"_s, {
            {u"query"_s, u"sources"_s}, {u"listings"_s, QJsonArray{QString::fromStdString(listing)}},
        });
        const auto pers = fx.callAction(ext, u"lib-read"_s, {
            {u"query"_s, u"personal"_s}, {u"listings"_s, QJsonArray{QString::fromStdString(listing)}},
        });
        if (expectAllowed) {
            QVERIFY2(src.contains(u"result"_s), QJsonDocument(src).toJson(QJsonDocument::Compact).constData());
            QVERIFY2(pers.contains(u"result"_s), QJsonDocument(pers).toJson(QJsonDocument::Compact).constData());
            const auto items = pers.value(u"result"_s).toObject().value(u"items"_s).toArray();
            QCOMPARE(items.size(), 1);
            QCOMPARE(items.first().toObject().value(u"rating"_s).toObject().value(u"score"_s).toInt(), expectedScore);
        } else {
            QCOMPARE(errorCode(src), u"scope_denied"_s);
            QCOMPARE(errorCode(pers), u"scope_denied"_s);
        }
    };
    const auto checkEnqueue = [&](const QString &ext, const std::string &listing, bool expectAllowed) {
        const auto rev = currentFrontier();
        QVERIFY(rev >= 0);
        const auto reply = fx.callAction(ext, u"lib-command"_s, {
            {u"operation_id"_s, QStringLiteral("op-enq-%1").arg(++opSeq)},
            {u"command"_s, u"enqueue"_s},
            {u"expected_revision"_s, rev},
            {u"args"_s, QJsonObject{{u"items"_s, QJsonArray{QJsonObject{
                {u"item"_s, QStringLiteral("item-%1").arg(opSeq)},
                {u"listing"_s, QString::fromStdString(listing)},
                {u"title"_s, u"Owned Check"_s},
            }}}}},
        });
        if (expectAllowed) {
            QVERIFY2(reply.contains(u"result"_s), QJsonDocument(reply).toJson(QJsonDocument::Compact).constData());
        } else {
            QCOMPARE(errorCode(reply), u"scope_denied"_s);
        }
    };
    const auto checkProposeLink = [&](const QString &ext, const std::string &listing, bool expectAllowed) {
        const auto rev = currentFrontier();
        QVERIFY(rev >= 0);
        const auto reply = fx.callAction(ext, u"lib-command"_s, {
            {u"operation_id"_s, QStringLiteral("op-link-%1").arg(++opSeq)},
            {u"command"_s, u"propose-link"_s},
            {u"expected_revision"_s, rev},
            {u"args"_s, QJsonObject{
                {u"listing"_s, QString::fromStdString(listing)},
                {u"recording"_s, QString::fromStdString(recTarget)},
                {u"evidence"_s, QJsonObject{{u"isrc"_s, u"GBARL9300135"_s}, {u"confidence"_s, 90}}},
            }},
        });
        if (expectAllowed) {
            QVERIFY2(reply.contains(u"result"_s), QJsonDocument(reply).toJson(QJsonDocument::Compact).constData());
        } else {
            QCOMPARE(errorCode(reply), u"scope_denied"_s);
        }
    };

    // 1. example.owner under connA:
    //    - public youtube-music (declared): allowed across read, enqueue, propose-link
    //    - public qobuz (undeclared): scope_denied across all three
    //    - account lstAcctA (exact owner + consistent instance): allowed across all three
    //    - account lstBadInst (inconsistent instance): scope_denied across all three
    //    - @extension lstExtOwned (same extension): allowed across all three
    checkRead(ownerId, lstPubYtm, true, 85);
    checkEnqueue(ownerId, lstPubYtm, true);
    checkProposeLink(ownerId, lstPubYtm, true);

    checkRead(ownerId, lstPubQobuz, false);
    checkEnqueue(ownerId, lstPubQobuz, false);
    checkProposeLink(ownerId, lstPubQobuz, false);

    checkRead(ownerId, lstAcctA, true, 90);
    checkEnqueue(ownerId, lstAcctA, true);
    checkProposeLink(ownerId, lstAcctA, true);

    checkRead(ownerId, lstBadInst, false);
    checkEnqueue(ownerId, lstBadInst, false);
    checkProposeLink(ownerId, lstBadInst, false);

    checkRead(ownerId, lstExtOwned, true, 70);
    checkEnqueue(ownerId, lstExtOwned, true);
    checkProposeLink(ownerId, lstExtOwned, true);

    // 2. example.other (declares only qobuz):
    //    - public qobuz: allowed across all three
    //    - public youtube-music: scope_denied across all three
    //    - example.owner's @extension listing: scope_denied across all three
    checkRead(otherId, lstPubQobuz, true, 75);
    checkEnqueue(otherId, lstPubQobuz, true);
    checkProposeLink(otherId, lstPubQobuz, true);

    checkRead(otherId, lstPubYtm, false);
    checkEnqueue(otherId, lstPubYtm, false);
    checkProposeLink(otherId, lstPubYtm, false);

    checkRead(otherId, lstExtOwned, false);
    checkEnqueue(otherId, lstExtOwned, false);
    checkProposeLink(otherId, lstExtOwned, false);

    // 3. Account-switch control: switch example.owner from acct-A (connA) to acct-B (connB).
    //    Declared public youtube-music remains authorized across all three surfaces, while
    //    Account A's private listing becomes scope_denied across all three.
    fx.callAction(ownerId, u"switch-account"_s, {{u"account"_s, u"acct-B"_s}});
    QTRY_VERIFY(fx.activeConnection(ownerId) && fx.activeConnection(ownerId)->ref.id != connA);

    checkRead(ownerId, lstPubYtm, true, 85);
    checkEnqueue(ownerId, lstPubYtm, true);
    checkProposeLink(ownerId, lstPubYtm, true);

    checkRead(ownerId, lstAcctA, false);
    checkEnqueue(ownerId, lstAcctA, false);
    checkProposeLink(ownerId, lstAcctA, false);

    bool closed = false;
    coordinator.close([&] { closed = true; });
    QTRY_VERIFY(closed);
    QVERIFY(fx.close());
}

void ExtensionLeasesReportingTest::outboxDurabilityLocalFailureStopsAdmissionUpstreamOutageContinues()
{
    // Part A: Failed local outbox storage MUST stop admission of new reportable playback.
    {
        HostFixture badStore;
        QVERIFY(badStore.dir.isValid());
        QVERIFY(badStore.addE1b(u"example.storefail"_s));
        QVERIFY(badStore.start());
        QVERIFY(badStore.host->setEnabled("example.storefail", true));
        QVERIFY(badStore.close());

        // The approved provider restarts with a path that cannot hold the outbox.
        badStore.paths.outboxPath = badStore.dir.filePath(u"unavailable.sqlite"_s).toStdString();
        QVERIFY(QDir().mkpath(QString::fromStdString(badStore.paths.outboxPath)));
        QVERIFY(badStore.start(/*expectStorageReady=*/false));
        QTRY_COMPARE(badStore.host->serviceRouting()->connectionStorage(),
                     ServiceRoutingTable::ConnectionStorage::Unavailable);
        QVERIFY(!badStore.host->isStorageHealthy());
        std::string err;
        QVERIFY(!badStore.host->canAdmitReportablePlayback("example.storefail", &err));
        QVERIFY(!err.empty());

        auto *backend = new FakeBackend();
        PlayerCore player(backend);
        player.setMediaResolver(&badStore.host->resolver());
        muzaiten::test::NativeSignalSpy skipped(player.trackStartSkipped);
        player.resetQueue({makeExtTrack(u"example.storefail"_s, u"item-1"_s)});
        player.playAt(0);
        QVERIFY(QTest::qWaitFor([&] { return skipped.count() == 1; }, 5000));
        QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
        QVERIFY(backend->playUrls.isEmpty());
    }

    // Part B: Upstream outage / helper crash NEVER stops active playback; outbox preserves rows;
    //         output switch keeps logical session; gapless transition suppresses spurious seek;
    //         listen correlation attaches listen_id cleanly.
    const QString id = u"example.outage"_s;
    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(id, u"no-ack"_s));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));

    QVector<PlaybackSessionEvent> capturedEvents;
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) {
        capturedEvents.append(ev);
        fx.host->recordSessionEvent(ev);
    });

    player.resetQueue({
        makeExtTrack(id, u"item-1"_s, u"Song 1"_s),
        makeExtTrack(id, u"item-2"_s, u"Song 2"_s),
    });
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] {
        return backend->state() == PlaybackBackend::State::Playing;
    }, 5000));

    backend->advancePosition(20);
    const QString sessionId = QString::fromStdString(player.currentPlaybackSessionId());
    QVERIFY(!sessionId.isEmpty());
    QTest::qWait(40);
    backend->advancePosition(60);

    // Correlate completed listen with active outbox session.
    const QString listenId = QString::fromStdString(TypeId::mint("listen").format());
    player.attachListenId(sessionId.toStdString(), listenId.toStdString());
    auto corrOk = std::make_shared<std::optional<bool>>();
    fx.host->correlateSessionListen(id.toStdString(), sessionId.toStdString(), listenId.toStdString(), {},
        player.currentOccurrenceId(), player.activeSource().connectionId,
        [corrOk](bool ok, std::string) { *corrOk = ok; });
    QVERIFY(QTest::qWaitFor([corrOk] { return corrOk->has_value() && **corrOk; }, 5000));

    // Output switch keeps the exact same logical sessionId and emits no EndReason::Replaced.
    player.resumeCurrentAfterOutputSwitch(0, 60, true);
    QCOMPARE(player.currentPlaybackSessionId(), sessionId.toStdString());
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    for (const auto &ev : capturedEvents) {
        QVERIFY(ev.endReason != PlaybackSessionEvent::EndReason::Replaced);
    }

    // Crash the helper mid-song -> active playback MUST NOT stop!
    fx.callAction(id, u"crash"_s, {});
    QVERIFY(QTest::qWaitFor([&] { return fx.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    QVERIFY(QTest::qWaitFor([&] { return fx.outboxEvents(id, /*unackedOnly=*/true).size() >= 1; }, 5000));

    // Gapless transition: trailing outgoing sample followed by successor 0ms MUST NOT emit spurious seeked!
    player.stop();
    capturedEvents.clear();
    Track localA; localA.path = "/tmp/local-a.flac"; localA.title = "A"; localA.durationMs = 10000;
    Track localB; localB.path = "/tmp/local-b.flac"; localB.title = "B"; localB.durationMs = 10000;
    player.setPathResolver([](const Track &t) { return t.path; });
    player.resetQueue({localA, localB});
    player.playAt(0);
    backend->advancePosition(9500);
    backend->triggerGaplessAdvance();
    // Stale outgoing trailing position (9800ms) then real successor baseline (50ms) and steady progress: zero seeked events!
    backend->advancePosition(9800);
    backend->advancePosition(50);
    backend->advancePosition(80);
    const bool hadSpuriousSeek = std::ranges::any_of(capturedEvents, [](const PlaybackSessionEvent &ev) {
        return ev.kind == PlaybackSessionEvent::Kind::Seeked;
    });
    QVERIFY(!hadSpuriousSeek);
    // Real user seek DOES emit Seeked.
    player.seekTo(5000);
    const bool hadRealSeek = std::ranges::any_of(capturedEvents, [](const PlaybackSessionEvent &ev) {
        return ev.kind == PlaybackSessionEvent::Kind::Seeked;
    });
    QVERIFY(hadRealSeek);
}

void ExtensionLeasesReportingTest::disableBehaviorAndBoundedShutdown()
{
    const QString id = u"example.disable"_s;
    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(id, u"no-ack"_s));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));

    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setPathResolver([](const Track &t) { return t.path; });
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    // Start provider playback -> helper running, active lease held, events unacked in outbox.
    player.resetQueue({makeExtTrack(id, u"item-1"_s, u"Provider Song"_s)});
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->advancePosition(20);
    QVERIFY(QTest::qWaitFor([&] { return fx.outboxEvents(id, true).size() >= 1; }, 5000));
    const qint64 helperPid = readRawFile(QDir(fx.stateDir(id)).filePath(u"pid"_s)).trimmed().toLongLong();
    QVERIFY(helperPid > 0);
    const qsizetype launchesBeforeDisable = readRawFile(QDir(fx.stateDir(id)).filePath(u"launches"_s)).count('\n');

    // Disabling with backlog without acknowledge_backlog fails.
    QVERIFY(!fx.host->setEnabled(id.toStdString(), false, /*acknowledgeBacklog=*/false));
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);

    // Disabling with acknowledge_backlog: ends affected provider playback, records final Disabled event locally,
    // releases active leases, stops helper within bounded time, preserves outbox without re-contacting helper.
    QVERIFY(fx.host->setEnabled(id.toStdString(), false, /*acknowledgeBacklog=*/true));
    QCOMPARE(backend->state(), PlaybackBackend::State::Stopped);
    QVERIFY(QTest::qWaitFor([&] { return ::kill(static_cast<pid_t>(helperPid), 0) != 0; }, 5000));
    QVERIFY(QTest::qWaitFor([&] {
        for (const auto &ev : fx.outboxEvents(id, true))
            if (ev.value(u"reason"_s).toString() == u"disabled"_s) return true;
        return false;
    }, 5000));
    // New work rejected and disabled helper NOT relaunched.
    QCOMPARE(readRawFile(QDir(fx.stateDir(id)).filePath(u"launches"_s)).count('\n'), launchesBeforeDisable);
    QCOMPARE(fx.status(id)->state, ExtensionStatus::State::Disabled);

    // Unrelated local playback continues uninterrupted when an extension is disabled.
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    Track localTrack;
    localTrack.path = "/tmp/unrelated-local.flac";
    localTrack.title = "Local Song";
    player.resetQueue({localTrack});
    player.playAt(0);
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    QVERIFY(fx.host->setEnabled(id.toStdString(), false, /*acknowledgeBacklog=*/true));
    QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
    QCOMPARE(player.currentTrack().path, localTrack.path);
    player.stop();

    // Bounded shutdown: re-enable, start helper, shut down cleanly; no post-exit helper process,
    // and unacknowledged rows remain retained on restart (never fabricated upstream ack).
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    const qint64 secondPid = readRawFile(QDir(fx.stateDir(id)).filePath(u"pid"_s)).trimmed().toLongLong();
    QVERIFY(secondPid > 0);
    const qsizetype unackedBeforeShutdown = fx.outboxEvents(id, true).size();
    QVERIFY(unackedBeforeShutdown >= 2);
    bool clean = false;
    player.setMediaResolver(nullptr);
    QVERIFY(fx.close(std::chrono::milliseconds(2000), &clean));
    QVERIFY(clean);
    QVERIFY(QTest::qWaitFor([&] { return ::kill(static_cast<pid_t>(secondPid), 0) != 0; }, 5000));
    // Reopen outbox: every unacknowledged row is still unacknowledged!
    QVERIFY(fx.start());
    QCOMPARE(fx.outboxEvents(id, true).size(), unackedBeforeShutdown);
}

void ExtensionLeasesReportingTest::libraryReadAndCommandTypedScopedAndIdempotent()
{
    const QString id = u"example.lib"_s;
    const QString foreignId = u"example.foreign"_s;

    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.start());

    // Initialize an isolated Core + History DomainCoordinator pair in fx.dir.
    const QString canonicalRoot = QFileInfo(fx.dir.path()).canonicalFilePath();
    AppPaths::Profile profile;
    profile.root = canonicalRoot.toStdString();
    profile.data = QDir(canonicalRoot).filePath(u"core-data"_s).toStdString();
    profile.state = QDir(canonicalRoot).filePath(u"core-state"_s).toStdString();
    profile.cache = QDir(canonicalRoot).filePath(u"core-cache"_s).toStdString();
    profile.config = QDir(canonicalRoot).filePath(u"core-config"_s).toStdString();
    for (const auto &d : {profile.data, profile.state, profile.cache, profile.config}) {
        const QString qd = QString::fromStdString(d);
        QVERIFY(QDir().mkpath(qd));
        QVERIFY(QFile::setPermissions(qd, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    const auto gen = GenerationId::mint();
    const auto corePathRes = CorePath::checked(profile, gen);
    QVERIFY2(corePathRes.has_value(), corePathRes ? "" : corePathRes.error().detail.c_str());
    const auto histPathRes = HistoryPath::checked(profile, gen);
    QVERIFY2(histPathRes.has_value(), histPathRes ? "" : histPathRes.error().detail.c_str());

    std::optional<CoreResult<void>> coordReady;
    DomainCoordinator coordinator(*histPathRes, DomainOpen::InitializePair,
        [&](CoreResult<void> res) { coordReady = std::move(res); });
    QVERIFY(QTest::qWaitFor([&] { return coordReady.has_value(); }, 5000));
    QVERIFY(coordReady->has_value());
    fx.host->bindCatalogueOwner(coordinator);

    const std::string ownedListing = TypeId::mint("listing").format();
    const std::string foreignListing = TypeId::mint("listing").format();
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    Database library("fixture-library");
    PlaylistDatabase playlists("fixture-playlists");
    QueueSession session(player, library, playlists, *fx.settings, false);
    session.bindCore(coordinator);
    session.loadQueueState();
    Track localRow; localRow.path = "/fixture/private-local.flac"; localRow.title = "Private Local";
    Track foreignRow = makeExtTrack(foreignId, u"foreign-item"_s, u"Foreign Track"_s);
    Track ambiguous = makeExtTrack(id, u"ambiguous"_s, u"Ambiguous"_s, QString::fromStdString(foreignListing));
    player.resetQueue({localRow, foreignRow, ambiguous});
    fx.host->setQueueBridge({
        .currentQueue = [&] { return player.queue(); },
        .beginEnqueue = [&](bool playNext) { return session.beginExtensionEnqueue(playNext); },
    });

    // Enable with connections only first (NO library.read / library.command / library.files).
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s}));
    const auto conn = fx.activeConnection(id);
    QVERIFY(conn.has_value());
    const QString connId = QString::fromStdString(conn->ref.id);

    // Seed Core with:
    // - ownedListing (instance: example.lib/<connId>/track/recording) -> accepted listing-of -> rec1
    // - file1 (locator: /music/secret/track1.flac) -> accepted file-of -> rec1
    // - foreignListing (instance: example.foreign/other-conn/track/recording) -> accepted listing-of -> rec2
    // - rec1 rating=80, preference=like; rec2 rating=60
    const std::string rec1 = TypeId::mint("recording").format();
    const std::string rec2 = TypeId::mint("recording").format();
    const std::string file1 = TypeId::mint("file").format();

    const auto submitSync = [&](muzaiten::domain::CoreCommand cmd) -> CoreResult<CoreCommandOutcome> {
        std::optional<CoreResult<CoreCommandOutcome>> out;
        auto req = coordinator.submit(coordinator.aliveToken(), std::move(cmd), [&](CoreResult<CoreCommandOutcome> r) { out = std::move(r); });
        if (!req) return std::unexpected(req.error());
        if (!QTest::qWaitFor([&] { return out.has_value(); }, 5000))
            return std::unexpected(CoreError{CoreErrorCode::Cancelled, "Timed out waiting for coordinator"});
        return *out;
    };

    {
        auto coreSnap = CoreStore::open(*corePathRes);
        QVERIFY(coreSnap.has_value());
        const auto install = coreSnap->installation();
        QVERIFY(install.has_value());
        const auto nowMs = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());

        auto makeAnchor = [](std::string_view entityId) {
            auto m = object();
            setMember(m, "id", stringValue(entityId));
            return encodeRecord(m);
        };
        auto makeListing = [](std::string_view listingId, std::string_view instance, std::string_view key) {
            auto m = object();
            setMember(m, "id", stringValue(listingId));
            setMember(m, "scope", stringValue("account"));
            setMember(m, "service", stringValue("synthetic"));
            setMember(m, "key", stringValue(key));
            setMember(m, "instance", stringValue(instance));
            return encodeRecord(m);
        };
        auto makeFile = [](std::string_view fileId, std::string_view locator) {
            auto m = object();
            setMember(m, "id", stringValue(fileId));
            setMember(m, "locator", stringValue(locator));
            return encodeRecord(m);
        };
        auto makeAcceptedLink = [&](std::string_view from, std::string_view rel, std::string_view to) {
            auto m = object();
            setMember(m, "id", stringValue(TypeId::mint("link").format()));
            setMember(m, "origin", stringValue(install->writerOrigin));
            setMember(m, "from", stringValue(from));
            setMember(m, "relation", stringValue(rel));
            setMember(m, "to", stringValue(to));
            setMember(m, "state", stringValue("accepted"));
            setMember(m, "at", Value{nowMs});
            setMember(m, "supersedes", Value{Value::Array{}});
            return encodeRecord(m);
        };

        AdmitCatalogue batch;
        batch.origin = install->writerOrigin;
        batch.records.push_back({RecordKind::Recording, makeAnchor(rec1)});
        batch.records.push_back({RecordKind::Recording, makeAnchor(rec2)});
        batch.records.push_back({RecordKind::Listing, makeListing(ownedListing,
            id.toStdString() + "/" + connId.toStdString() + "/track/recording", "k1")});
        batch.records.push_back({RecordKind::Listing, makeListing(foreignListing,
            foreignId.toStdString() + "/foreign-conn/track/recording", "k2")});
        batch.records.push_back({RecordKind::File, makeFile(file1, "/music/secret/track1.flac")});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(ownedListing, "listing-of", rec1)});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(file1, "file-of", rec1)});
        batch.records.push_back({RecordKind::Link, makeAcceptedLink(foreignListing, "listing-of", rec2)});
        const auto seeded = submitSync({TypeId::mint("ext").format(), std::move(batch), {}});
        QVERIFY2(seeded.has_value(), seeded ? "" : seeded.error().detail.c_str());

        const auto rate1 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec1, static_cast<std::int64_t>(nowMs), RatingEdit{80U}}, {}});
        QVERIFY(rate1.has_value());
        const auto pref1 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec1, static_cast<std::int64_t>(nowMs), PreferenceEdit{Preference::Like}}, {}});
        QVERIFY(pref1.has_value());
        const auto rate2 = submitSync({TypeId::mint("edit").format(),
            EditAnnotation{install->listener, rec2, static_cast<std::int64_t>(nowMs), RatingEdit{60U}}, {}});
        QVERIFY(rate2.has_value());
    }

    // 1. Without library.read / library.command grants, both are refused with capability_denied.
    const auto deniedRead = fx.callAction(id, u"lib-read"_s, {{u"query"_s, u"sources"_s}});
    QCOMPARE(deniedRead.value(u"error"_s).toObject().value(u"code"_s).toString(), u"capability_denied"_s);
    const auto deniedCmd = fx.callAction(id, u"lib-command"_s, {
        {u"operation_id"_s, u"op-denied"_s}, {u"command"_s, u"enqueue"_s}, {u"expected_revision"_s, 0},
        {u"args"_s, QJsonObject{{u"items"_s, QJsonArray{QJsonObject{{u"item"_s, u"x"_s}, {u"title"_s, u"X"_s}}}}}},
    });
    QCOMPARE(deniedCmd.value(u"error"_s).toObject().value(u"code"_s).toString(), u"capability_denied"_s);

    // 2. Grant library.read + library.command (WITHOUT library.files).
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"library.read"_s, u"library.command"_s}));

    // Keep the live fallback in use until the bounded-read witnesses finish.
    const auto finishReadFixture = session.beginExtensionEnqueue(false);
    const auto fallback = fx.callAction(id, u"lib-read"_s, {{u"query"_s, u"queue-occurrences"_s}});
    QVERIFY(fallback.contains(u"result"_s));
    QVERIFY(fallback.value(u"result"_s).toObject().value(u"items"_s).toArray().isEmpty());

    const std::vector<Track> originalQueue = player.queue();
    auto large = makeExtTrack(id, u"large"_s, QString(12000, u'界'));
    large.extensionConnectionId = fx.activeConnection(id)->ref.id;
    std::vector<Track> queue(128, ambiguous);
    queue.insert(queue.end(), 64, large);
    player.resetQueue(queue);
    const auto pageLog = QDir(fx.stateDir(id)).filePath(u"library-pages.jsonl"_s);
    const QJsonObject queueRead{{u"query"_s, u"queue-occurrences"_s}, {u"limit"_s, 64}, {u"_capture"_s, true}};
    fx.callAction(id, u"lib-read"_s, queueRead);
    QCOMPARE(readJsonl(pageLog).size(), 1);
    const auto emptyPage = readJsonl(pageLog).last().value(u"result"_s).toObject();
    QVERIFY(emptyPage.value(u"items"_s).toArray().isEmpty());
    QVERIFY(!emptyPage.value(u"next"_s).toString().isEmpty());
    auto continuation = queueRead;
    continuation.insert(u"cursor"_s, emptyPage.value(u"next"_s));
    fx.callAction(id, u"lib-read"_s, continuation);
    QCOMPARE(readJsonl(pageLog).size(), 2);
    const auto bigPage = readJsonl(pageLog).last().value(u"result"_s).toObject();
    const auto bigItems = bigPage.value(u"items"_s).toArray();
    QVERIFY(!bigItems.isEmpty() && bigItems.size() < 64);
    QVERIFY(QJsonDocument(bigPage).toJson(QJsonDocument::Compact).size() < 530 * 1024);
    QVERIFY(!bigPage.value(u"next"_s).toString().isEmpty());
    const auto canceledRead = fx.callAction(id, u"lib-read"_s, {{u"query"_s, u"queue-occurrences"_s}, {u"_cancel"_s, true}});
    QCOMPARE(canceledRead.value(u"error"_s).toObject().value(u"code"_s).toString(), u"canceled"_s);
    player.resetQueue(originalQueue);
    finishReadFixture(nullptr);
    auto saved = std::make_shared<std::optional<bool>>();
    session.flushCoreQueue([saved](bool ok) { *saved = ok; });
    QVERIFY(QTest::qWaitFor([saved] { return saved->value_or(false); }));

    // Raw SQL / invalid query refused.
    const auto badQuery = fx.callAction(id, u"lib-read"_s, {{u"query"_s, u"SELECT * FROM entity"_s}});
    QCOMPARE(badQuery.value(u"error"_s).toObject().value(u"code"_s).toString(), u"invalid_library_request"_s);

    // sources on owned listing returns file1 WITHOUT locator.
    const auto srcNoFiles = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"sources"_s}, {u"listings"_s, QJsonArray{QString::fromStdString(ownedListing)}},
    });
    QVERIFY(srcNoFiles.contains(u"result"_s));
    const auto srcItems = srcNoFiles.value(u"result"_s).toObject().value(u"items"_s).toArray();
    bool sawFile1WithoutLocator = false;
    for (const auto &v : srcItems) {
        const auto obj = v.toObject();
        if (obj.value(u"source"_s).toString() == QString::fromStdString(file1)) {
            QVERIFY(!obj.contains(u"locator"_s));
            sawFile1WithoutLocator = true;
        }
        QVERIFY(obj.value(u"source"_s).toString() != QString::fromStdString(foreignListing));
    }
    QVERIFY(sawFile1WithoutLocator);

    // Requesting file locators without library.files fails with capability_denied.
    const auto deniedFiles = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"sources"_s},
        {u"listings"_s, QJsonArray{QString::fromStdString(ownedListing)}},
        {u"include_file_locators"_s, true},
    });
    QCOMPARE(deniedFiles.value(u"error"_s).toObject().value(u"code"_s).toString(), u"capability_denied"_s);

    // Querying foreign listing fails with scope_denied.
    const auto foreignSrc = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"sources"_s}, {u"listings"_s, QJsonArray{QString::fromStdString(foreignListing)}},
    });
    QCOMPARE(foreignSrc.value(u"error"_s).toObject().value(u"code"_s).toString(), u"scope_denied"_s);

    // personal on owned listing returns rating=80 & preference=like; unowned rec2 fails with scope_denied.
    const auto persOwned = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"personal"_s}, {u"listings"_s, QJsonArray{QString::fromStdString(ownedListing)}},
    });
    QVERIFY(persOwned.contains(u"result"_s));
    const auto persItems = persOwned.value(u"result"_s).toObject().value(u"items"_s).toArray();
    QCOMPARE(persItems.size(), 1);
    QCOMPARE(persItems.first().toObject().value(u"rating"_s).toObject().value(u"score"_s).toInt(), 80);
    QCOMPARE(persItems.first().toObject().value(u"preference"_s).toObject().value(u"value"_s).toString(), u"like"_s);

    const auto persForeign = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"personal"_s}, {u"subjects"_s, QJsonArray{QString::fromStdString(rec2)}},
    });
    QCOMPARE(persForeign.value(u"error"_s).toObject().value(u"code"_s).toString(), u"scope_denied"_s);

    // 3. library.command enqueue: revision precondition, artwork & attribution propagation, URL refusal.
    const qint64 rev0 = persOwned.value(u"result"_s).toObject().value(u"revision"_s).toInteger();
    const auto staleEnqueue = fx.callAction(id, u"lib-command"_s, {
        {u"operation_id"_s, u"op-stale"_s}, {u"command"_s, u"enqueue"_s}, {u"expected_revision"_s, rev0 + 99},
        {u"args"_s, QJsonObject{{u"items"_s, QJsonArray{QJsonObject{{u"item"_s, u"q1"_s}, {u"title"_s, u"Q1"_s}}}}}},
    });
    QCOMPARE(staleEnqueue.value(u"error"_s).toObject().value(u"code"_s).toString(), u"stale_revision"_s);

    const auto urlEnqueue = fx.callAction(id, u"lib-command"_s, {
        {u"operation_id"_s, u"op-url"_s}, {u"command"_s, u"enqueue"_s}, {u"expected_revision"_s, rev0},
        {u"args"_s, QJsonObject{{u"items"_s, QJsonArray{QJsonObject{
            {u"item"_s, u"https://evil.example/stream"_s}, {u"title"_s, u"Evil"_s}}}}}},
    });
    QCOMPARE(urlEnqueue.value(u"error"_s).toObject().value(u"code"_s).toString(), u"invalid_library_request"_s);

    const QJsonObject enqueuePayload{
        {u"operation_id"_s, u"op-enq-1"_s}, {u"command"_s, u"enqueue"_s}, {u"expected_revision"_s, rev0},
        {u"args"_s, QJsonObject{{u"items"_s, QJsonArray{
            QJsonObject{{u"item"_s, u"q1"_s}, {u"listing"_s, QString::fromStdString(ownedListing)},
                        {u"title"_s, u"Enqueued 1"_s}, {u"artist"_s, u"Art 1"_s},
                        {u"source_attribution"_s, u"Label One"_s},
                        {u"artwork"_s, QJsonObject{{u"ref"_s, u"art-q1"_s}, {u"sha256"_s, QString(64, u'b')},
                                                   {u"width"_s, 500}, {u"height"_s, 500}}}},
            QJsonObject{{u"item"_s, u"q2"_s}, {u"title"_s, u"Enqueued 2"_s}, {u"artist"_s, u"Art 2"_s}},
        }}}},
    };
    // Cancel through the wire after the production coordinator reports the
    // commit, before the command's live projection callback can execute.
    const auto cancelMarker = QDir(fx.stateDir(id)).filePath(u"cancel-enqueue"_s);
    const auto cancelReply = QDir(fx.stateDir(id)).filePath(u"enqueue-cancel-reply"_s);
    bool canceledAtCommit = false;
    coordinator.observeQueueChanges(coordinator.aliveToken(), [&](bool snapshots) {
        if (snapshots || canceledAtCommit) return;
        QVERIFY(touchFile(cancelMarker));
        QVERIFY(QTest::qWaitFor([&] { return QFileInfo::exists(cancelReply); }, 1800));
        canceledAtCommit = true;
        // A native save can run here while the durable append is waiting to
        // reach the player. It must wait until the new rows join the live copy.
        session.saveQueueState();
    });
    auto canceledPayload = enqueuePayload;
    canceledPayload.insert(u"_cancel_after_commit"_s, true);
    const auto canceled = fx.callAction(id, u"lib-command"_s, canceledPayload);
    QVERIFY(canceledAtCommit);
    QCOMPARE(canceled.value(u"error"_s).toObject().value(u"code"_s).toString(), u"canceled"_s);
    QCOMPARE(player.queue().size(), 5);
    const auto replay = fx.callAction(id, u"lib-command"_s, enqueuePayload);
    QVERIFY2(replay.contains(u"result"_s), QJsonDocument(replay).toJson(QJsonDocument::Compact).constData());
    const auto enqRes = replay.value(u"result"_s).toObject();
    QVERIFY(enqRes.value(u"replayed"_s).toBool());
    const auto occIds = enqRes.value(u"occurrences"_s).toArray();
    QCOMPARE(occIds.size(), 2);
    QCOMPARE(player.queue().size(), 5);
    QCOMPARE(player.queue().at(3).queueOccurrenceId, occIds.at(0).toString());
    QCOMPARE(player.queue().at(3).extensionArtworkRef, u"art-q1"_s);
    QCOMPARE(player.queue().at(3).sourceAttribution, u"Label One"_s);
    QCOMPARE(player.queue().at(4).queueOccurrenceId, occIds.at(1).toString());
    saved->reset();
    session.flushCoreQueue([saved](bool ok) { *saved = ok; });
    QVERIFY(QTest::qWaitFor([saved] { return saved->value_or(false); }));
    {
        const auto store = CoreStore::open(*corePathRes);
        QVERIFY(store.has_value());
        const auto current = store->currentQueue();
        QVERIFY(current && *current);
        QCOMPARE((*current)->occurrences.size(), 5);
    }

    // queue-occurrences read with limit=1 + cursor paging returns ONLY our 2 owned occurrences (excludes local & foreign).
    const auto page1 = fx.callAction(id, u"lib-read"_s, {{u"query"_s, u"queue-occurrences"_s}, {u"limit"_s, 1}});
    QVERIFY(page1.contains(u"result"_s));
    const auto p1Res = page1.value(u"result"_s).toObject();
    QCOMPARE(p1Res.value(u"items"_s).toArray().size(), 1);
    QCOMPARE(p1Res.value(u"items"_s).toArray().first().toObject().value(u"occurrence"_s).toString(), occIds.at(0).toString());
    const QString cursor1 = p1Res.value(u"next"_s).toString();
    QVERIFY(!cursor1.isEmpty());

    const auto page2 = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"queue-occurrences"_s}, {u"limit"_s, 1}, {u"cursor"_s, cursor1},
    });
    const auto p2Res = page2.value(u"result"_s).toObject();
    QCOMPARE(p2Res.value(u"items"_s).toArray().size(), 1);
    QCOMPARE(p2Res.value(u"items"_s).toArray().first().toObject().value(u"occurrence"_s).toString(), occIds.at(1).toString());
    QVERIFY(p2Res.value(u"next"_s).isNull());

    // Reusing consumed cursor returns stale_cursor.
    const auto reusedCursor = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"queue-occurrences"_s}, {u"limit"_s, 1}, {u"cursor"_s, cursor1},
    });
    QCOMPARE(reusedCursor.value(u"error"_s).toObject().value(u"code"_s).toString(), u"stale_cursor"_s);

    // 4. library.command propose-link: lands strictly as Candidate with evidence, NEVER auto-accepted!
    const qint64 rev1 = p2Res.value(u"revision"_s).toInteger();
    const QJsonObject proposePayload{
        {u"operation_id"_s, u"op-link-1"_s}, {u"command"_s, u"propose-link"_s}, {u"expected_revision"_s, rev1},
        {u"args"_s, QJsonObject{
            {u"listing"_s, QString::fromStdString(ownedListing)},
            {u"recording"_s, QString::fromStdString(rec2)},
            {u"evidence"_s, QJsonObject{{u"isrc"_s, u"USRC17607839"_s}, {u"confidence"_s, 95}}},
        }},
    };
    const auto propOk = fx.callAction(id, u"lib-command"_s, proposePayload);
    QVERIFY2(propOk.contains(u"result"_s), QJsonDocument(propOk).toJson(QJsonDocument::Compact).constData());
    const auto propRes = propOk.value(u"result"_s).toObject();
    QCOMPARE(propRes.value(u"state"_s).toString(), u"candidate"_s);
    QCOMPARE(propRes.value(u"replayed"_s).toBool(), false);
    const QString mintedLink = propRes.value(u"link"_s).toString();
    const QString mintedEvidence = propRes.value(u"evidence"_s).toString();
    QVERIFY(mintedLink.startsWith(u"link_"_s));
    QVERIFY(mintedEvidence.startsWith(u"evidence_"_s));

    // Verify in Core directly: LinkState::Candidate, and NOT in accepted recordingSources(rec2).
    {
        auto coreSnap = CoreStore::open(*corePathRes);
        QVERIFY(coreSnap.has_value());
        const auto heads = coreSnap->linkHeads({ownedListing, "listing-of", EntityTarget{rec2}});
        QVERIFY(heads.has_value());
        QCOMPARE(heads->state, LinkState::Candidate);
        const auto sources = coreSnap->recordingSources(rec2);
        QVERIFY(sources.has_value());
        for (const auto &s : *sources) QVERIFY(s.id != ownedListing);
    }

    // Exact replay returns replayed=true with identical link/evidence.
    const auto replayProp = fx.callAction(id, u"lib-command"_s, proposePayload);
    QVERIFY(replayProp.contains(u"result"_s));
    QCOMPARE(replayProp.value(u"result"_s).toObject().value(u"replayed"_s).toBool(), true);
    QCOMPARE(replayProp.value(u"result"_s).toObject().value(u"link"_s).toString(), mintedLink);
    QCOMPARE(replayProp.value(u"result"_s).toObject().value(u"evidence"_s).toString(), mintedEvidence);

    // Changed payload under same operation_id fails with command_conflict.
    QJsonObject conflictPayload = proposePayload;
    auto cArgs = conflictPayload.value(u"args"_s).toObject();
    cArgs.insert(u"evidence"_s, QJsonObject{{u"isrc"_s, u"DIFFERENT"_s}});
    conflictPayload.insert(u"args"_s, cArgs);
    const auto conflictRes = fx.callAction(id, u"lib-command"_s, conflictPayload);
    QCOMPARE(conflictRes.value(u"error"_s).toObject().value(u"code"_s).toString(), u"command_conflict"_s);

    // propose-link on foreign listing fails with scope_denied.
    const auto rev2 = propRes.value(u"revision"_s).toInteger();
    const auto foreignLink = fx.callAction(id, u"lib-command"_s, {
        {u"operation_id"_s, u"op-foreign-link"_s}, {u"command"_s, u"propose-link"_s}, {u"expected_revision"_s, rev2},
        {u"args"_s, QJsonObject{
            {u"listing"_s, QString::fromStdString(foreignListing)},
            {u"recording"_s, QString::fromStdString(rec1)},
            {u"evidence"_s, QJsonObject{{u"note"_s, u"nope"_s}}},
        }},
    });
    QCOMPARE(foreignLink.value(u"error"_s).toObject().value(u"code"_s).toString(), u"scope_denied"_s);

    // 5. Grant optional-only library.files -> file locators now returned when requested!
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"library.read"_s, u"library.command"_s, u"library.files"_s}));
    const auto srcWithFiles = fx.callAction(id, u"lib-read"_s, {
        {u"query"_s, u"sources"_s},
        {u"listings"_s, QJsonArray{QString::fromStdString(ownedListing)}},
        {u"include_file_locators"_s, true},
    });
    QVERIFY(srcWithFiles.contains(u"result"_s));
    bool sawLocator = false;
    for (const auto &v : srcWithFiles.value(u"result"_s).toObject().value(u"items"_s).toArray()) {
        const auto obj = v.toObject();
        if (obj.value(u"source"_s).toString() == QString::fromStdString(file1)) {
            QCOMPARE(obj.value(u"locator"_s).toString(), u"/music/secret/track1.flac"_s);
            sawLocator = true;
        }
    }
    QVERIFY(sawLocator);

    const auto coreFile = selectedDatabase(profile, gen, u"core.sqlite"_s);
    const auto listingBodyQuery = u"SELECT body FROM record WHERE rid=(SELECT rid FROM identity WHERE public_id=?)"_s;
    const auto updateListing = u"UPDATE record SET body=? WHERE rid=(SELECT rid FROM identity WHERE public_id=?)"_s;
    const auto ownedId = QString::fromStdString(ownedListing);
    {
        const auto originalBody = outboxQuery(coreFile, listingBodyQuery, {ownedId}).toByteArray();
        QVERIFY(!originalBody.isEmpty());
        QVERIFY(outboxQuery(coreFile, updateListing, {QByteArray(65 * 1024, '\0'), ownedId}).isValid());
        auto restoreListing = qScopeGuard([&] { outboxQuery(coreFile, updateListing, {originalBody, ownedId}); });
        const auto refused = fx.callAction(id, u"lib-read"_s, {{u"query"_s, u"queue-occurrences"_s}, {u"limit"_s, 1}});
        QVERIFY(!refused.contains(u"result"_s));
        QCOMPARE(refused.value(u"error"_s).toObject().value(u"code"_s).toString(), u"resource_limit"_s);
        QVERIFY(outboxQuery(coreFile, updateListing, {originalBody, ownedId}).isValid());
        restoreListing.dismiss();
    }
    const auto nativeOrder = [&] {
        QStringList order;
        for (const auto &track : player.queue()) order.append(QString::fromStdString(track.queueOccurrenceId));
        return order;
    };
    const auto storedOrder = [&] {
        QStringList order;
        auto store = CoreStore::open(*corePathRes);
        if (store) {
            const auto current = store->currentQueue();
            if (current && *current) for (const auto &row : (*current)->occurrences)
                order.append(QString::fromStdString(std::string(textMember(row.body, "id"))));
        }
        return order;
    };
    {
        const auto before = nativeOrder();
        QCOMPARE(storedOrder(), before);
        auto interrupted = enqueuePayload;
        interrupted.insert(u"operation_id"_s, u"op-lost-publication"_s);
        {
            const auto store = CoreStore::open(*corePathRes);
            QVERIFY(store);
            const auto initial = store->installation();
            QVERIFY(initial);
            interrupted.insert(u"expected_revision"_s, static_cast<qint64>(initial->frontier));
        }
        WitnessFault fault(coreFile);
        QVERIFY(fault.block());
        const auto failed = fx.callAction(id, u"lib-command"_s, interrupted);
        const auto committed = storedOrder();
        QCOMPARE(committed.size(), before.size() + 2);
        QCOMPARE(committed.sliced(0, before.size()), before);
        QCOMPARE(nativeOrder(), committed);
        QCOMPARE(failed.value(u"error"_s).toObject().value(u"code"_s).toString(), u"storage_unavailable"_s);
        QVERIFY(fault.restore());

        player.moveRows({static_cast<int>(committed.size() - 1)}, 0);
        player.removeRows({static_cast<int>(committed.size() - 1)});
        const auto edited = nativeOrder();
        QCOMPARE(edited.front(), committed.back());
        QVERIFY(!edited.contains(committed.at(committed.size() - 2)));

        // Replay while the timer still owes the native remove and reorder.
        const auto exact = fx.callAction(id, u"lib-command"_s, interrupted).value(u"result"_s).toObject();
        QVERIFY(exact.value(u"replayed"_s).toBool());
        QCOMPARE(exact.value(u"occurrences"_s).toArray(),
            (QJsonArray{committed.at(committed.size() - 2), committed.back()}));
        QCOMPARE(nativeOrder(), edited);
        saved->reset();
        session.flushCoreQueue([saved](bool ok) { *saved = ok; });
        QTRY_VERIFY(saved->has_value());
        QVERIFY(**saved);
        QCOMPARE(storedOrder(), edited);

        const auto installed = CoreStore::open(*corePathRes);
        QVERIFY(installed);
        const auto liveRevision = installed->installation();
        QVERIFY(liveRevision);
        const auto rejected = fx.callAction(id, u"lib-command"_s, {
            {u"operation_id"_s, u"op-definitive-rejection"_s}, {u"command"_s, u"enqueue"_s},
            {u"expected_revision"_s, static_cast<qint64>(liveRevision->frontier)},
            {u"args"_s, QJsonObject{{u"items"_s, QJsonArray{QJsonObject{{u"item"_s, u"foreign"_s},
                {u"listing"_s, QString::fromStdString(foreignListing)}, {u"title"_s, u"Foreign"_s}}}}}},
        });
        QCOMPARE(rejected.value(u"error"_s).toObject().value(u"code"_s).toString(), u"scope_denied"_s);
        QCOMPARE(nativeOrder(), edited);
        QCOMPARE(storedOrder(), edited);
    }

    // Interleave a native edit between the extension commit and its live projection.
    // Only an append keeps the queue that admitted the two committed rows.
    for (const bool replace : {true, false}) {
        const auto before = nativeOrder();
        const auto admittedId = session.queueId();
        QVERIFY(!admittedId.empty());
        const auto native = makeExtTrack(id, replace ? u"native-replacement"_s : u"native-append"_s);
        fx.host->setQueueBridge({
            .currentQueue = [&] { return player.queue(); },
            .beginEnqueue = [&, replace, native](bool next) {
                auto project = session.beginExtensionEnqueue(next);
                return [&, replace, native, project = std::move(project)](const CoreCommandOutcome *outcome) {
                    QVERIFY(outcome);
                    QCOMPARE(outcome->committedQueueKey, session.queueId());
                    QCOMPARE(outcome->committedQueueAppend.size(), std::size_t{2});
                    if (replace) {
                        session.markQueueAsSpontaneous({}, /*preserveGenerated=*/false);
                        player.resetQueue({native}, 0);
                    } else {
                        session.markQueueAsSpontaneous();
                        player.appendTracks({native});
                    }
                    const auto nativeId = session.queueId();
                    project(outcome);
                    QCOMPARE(session.queueId(), nativeId);
                };
            },
        });
        auto outgoing = enqueuePayload;
        outgoing.insert(u"operation_id"_s, replace ? u"op-replaced-during-publication"_s : u"op-appended-during-publication"_s);
        const auto current = CoreStore::open(*corePathRes);
        QVERIFY(current);
        const auto installation = current->installation();
        QVERIFY(installation);
        outgoing.insert(u"expected_revision"_s, static_cast<qint64>(installation->frontier));
        const auto reply = fx.callAction(id, u"lib-command"_s, outgoing);
        QVERIFY2(reply.contains(u"result"_s), QJsonDocument(reply).toJson(QJsonDocument::Compact).constData());
        if (replace) {
            QVERIFY(!session.queueId().empty());
            QVERIFY(session.queueId() != admittedId);
            QCOMPARE(player.queue().size(), std::size_t(1));
            QCOMPARE(player.queue().front().path, native.path);
        } else {
            QCOMPARE(session.queueId(), admittedId);
            const auto ids = reply.value(u"result"_s).toObject().value(u"occurrences"_s).toArray();
            QCOMPARE(ids.size(), 2);
            QCOMPARE(player.queue().size(), static_cast<std::size_t>(before.size() + 3));
            const auto &appended = player.queue().at(before.size());
            QCOMPARE(appended.path, native.path);
            QCOMPARE(nativeOrder(), (before + QStringList{QString::fromStdString(appended.queueOccurrenceId),
                ids.at(0).toString(), ids.at(1).toString()}));
        }
        saved->reset();
        session.flushCoreQueue([saved](bool ok) { *saved = ok; });
        QTRY_VERIFY(saved->value_or(false));
        QCOMPARE(storedOrder(), nativeOrder());
    }

    bool closed = false;
    coordinator.close([&] { closed = true; });
    QVERIFY(QTest::qWaitFor([&] { return closed; }, 5000));
    const auto refused = fx.callAction(id, u"lib-command"_s, proposePayload);
    QCOMPARE(refused.value(u"error"_s).toObject().value(u"code"_s).toString(), u"storage_unavailable"_s);
}

void ExtensionLeasesReportingTest::libraryReadRetiresQueuedAndRunningWork()
{
    const auto id = u"example.cancel-read"_s;
    HostFixture fx;
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.start());
    auto profile = AppPaths::Profile{};
    profile.root = QFileInfo(fx.dir.path()).canonicalFilePath().toStdString();
    profile.data = fx.dir.filePath(u"core-data"_s).toStdString();
    profile.state = fx.dir.filePath(u"core-state"_s).toStdString();
    profile.cache = fx.dir.filePath(u"core-cache"_s).toStdString();
    profile.config = fx.dir.filePath(u"core-config"_s).toStdString();
    for (const auto &dir : {profile.data, profile.state, profile.cache, profile.config}) {
        const QString qdir = QString::fromStdString(dir);
        QVERIFY(QDir().mkpath(qdir));
        QVERIFY(QFile::setPermissions(qdir, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    }
    const auto path = HistoryPath::checked(profile, GenerationId::mint());
    QVERIFY(path);
    std::optional<CoreResult<void>> ready;
    DomainCoordinator owner(*path, DomainOpen::InitializePair, [&](auto result) { ready = std::move(result); });
    QTRY_VERIFY(ready.has_value());
    QVERIFY(*ready);
    fx.host->bindCatalogueOwner(owner);
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"library.read"_s}));

    const QJsonObject query{{u"query"_s, u"queue-occurrences"_s}};
    const auto error = [](const QJsonObject &reply) { return reply.value(u"error"_s).toObject().value(u"code"_s).toString(); };
    auto *pool = QThreadPool::globalInstance();
    {
        auto blocker = std::make_shared<QueueReadBarrier>();
        const auto initialThreads = pool->maxThreadCount();
        const auto release = qScopeGuard([&] { blocker->resume.release(); pool->setMaxThreadCount(initialThreads); });
        pool->setMaxThreadCount(1);
        pool->start([blocker] {
            blocker->entered.release();
            blocker->resume.tryAcquire(1, 5000);
        });
        QVERIFY(blocker->entered.tryAcquire(1, 1000));
        auto canceled = query;
        canceled.insert(u"_cancel"_s, true);
        QCOMPARE(error(fx.callAction(id, u"lib-read"_s, canceled)), u"canceled"_s);
        QCOMPARE(error(fx.callAction(id, u"lib-read"_s, canceled)), u"canceled"_s);
    }
    QVERIFY(fx.callAction(id, u"lib-read"_s, query).contains(u"result"_s));

    QueueReadBarrier gate;
    queueReadBarrier = &gate;
    const auto stopTrace = qScopeGuard([&] {
        gate.resume.release();
        pool->waitForDone(5000);
        queueReadBarrier = nullptr;
        sqlite3_cancel_auto_extension(reinterpret_cast<void (*)()>(traceQueueRead));
    });
    QCOMPARE(sqlite3_auto_extension(reinterpret_cast<void (*)()>(traceQueueRead)), SQLITE_OK);
    const auto cancelRunning = [&](const QString &marker) {
        QTimer notify;
        bool hit = false;
        connect(&notify, &QTimer::timeout, this, [&] {
            if (gate.entered.tryAcquire()) {
                hit = touchFile(QDir(fx.stateDir(id)).filePath(marker));
                notify.stop();
            }
        });
        notify.start(1);
        gate.armed = true;
        auto canceled = query;
        canceled.insert(u"_cancel_marker"_s, marker);
        const auto reply = fx.callAction(id, u"lib-read"_s, canceled);
        return hit ? error(reply) : u"worker-did-not-enter"_s;
    };
    QCOMPARE(cancelRunning(u"cancel-active-read"_s), u"canceled"_s);
    QCOMPARE(error(fx.callAction(id, u"lib-read"_s, query)), u"extension_busy"_s);
    gate.resume.release();
    QTRY_VERIFY(fx.callAction(id, u"lib-read"_s, query).contains(u"result"_s));
    QCOMPARE(cancelRunning(u"cancel-before-shutdown"_s), u"canceled"_s);
    bool clean = false;
    bool blockedAtRelease = false;
    QTimer releaseTimer;
    releaseTimer.setSingleShot(true);
    QObject::connect(&releaseTimer, &QTimer::timeout, this, [&] {
        blockedAtRelease = gate.blocked;
        gate.resume.release();
    });
    releaseTimer.start(1300);
    QElapsedTimer shutdownTime;
    shutdownTime.start();
    QVERIFY(fx.close(std::chrono::milliseconds(1000), &clean));
    QVERIFY(!clean);
    QVERIFY(shutdownTime.elapsed() >= 1000);
    QVERIFY(blockedAtRelease);
    QVERIFY(pool->waitForDone(5000));
}

void ExtensionLeasesReportingTest::redactionReservedCapabilitiesAndV1Compatibility()
{
    const QString id = u"example.redact"_s;
    const QString reservedReq = u"example.reservedreq"_s;
    const QString reservedOpt = u"example.reservedopt"_s;
    const QString undeclared = u"example.undeclared"_s;
    const QString v1Only = u"example.v1only"_s;

    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(id));
    QVERIFY(fx.addE1b(reservedReq, {}, {u"actions"_s, u"operations"_s}, {}));
    QVERIFY(fx.addE1b(reservedOpt, {}, {u"actions"_s, u"media.resolve"_s, u"playback.report"_s}, {u"operations"_s, u"ui.surface"_s}));
    QVERIFY(fx.addE1b(undeclared, u"undeclared-grant"_s, {u"actions"_s, u"media.resolve"_s, u"playback.report"_s}, {}));
    QVERIFY(fx.addV1RequiredOnly(v1Only));
    QVERIFY(fx.start());

    // 1. Reserved capabilities: operations & ui.surface refused as required and NEVER advertised/granted as optional.
    QVERIFY(!fx.host->setEnabled(reservedReq.toStdString(), true));
    QCOMPARE(fx.status(reservedReq)->state, ExtensionStatus::State::Refused);
    QVERIFY(fx.host->setEnabled(reservedOpt.toStdString(), true));
    QVERIFY(!vecContains(fx.status(reservedOpt)->granted, "operations"));
    QVERIFY(!vecContains(fx.status(reservedOpt)->granted, "ui.surface"));
    QVERIFY(!vecContains(fx.status(reservedOpt)->availableOptional, "operations"));
    QVERIFY(!vecContains(fx.status(reservedOpt)->availableOptional, "ui.surface"));

    // 2. Negative control: helper echoing undeclared grant fails handshake.
    QVERIFY(fx.host->setEnabled(undeclared.toStdString(), true));
    const auto badHandshake = fx.callAction(undeclared, u"lib-read"_s, {});
    QVERIFY(badHandshake.contains(u"action_error"_s));

    // 3. Redaction: play secret URL and loopback-gateway URL; verify ZERO leakage in IPC, Track,
    //    QueueSession snapshot, outbox SQLite, and host.log.
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));
    auto *backend = new FakeBackend();
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    MprisService mpris(/*registerImmediately=*/false);
    player.resetQueue({
        makeExtTrack(id, u"track-secret-url"_s, u"Secret Track"_s),
        makeExtTrack(id, u"track-gateway"_s, u"Gateway Track"_s),
    });
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    mpris.setTrack(player.currentTrack());
    const QByteArray mprisMeta1 = muzaiten::jsonqt::toJsonBytes(mpris.metadata());
    const QByteArray mprisJson1 = QByteArray::fromStdString(mpris.currentTrackJson());
    backend->advancePosition(20);
    player.next();
    QVERIFY(QTest::qWaitFor([&] {
        return player.queueIndex() == 1 && backend->state() == PlaybackBackend::State::Playing;
    }, 5000));
    mpris.setTrack(player.currentTrack());
    const QByteArray mprisMeta2 = muzaiten::jsonqt::toJsonBytes(mpris.metadata());
    const QByteArray mprisJson2 = QByteArray::fromStdString(mpris.currentTrackJson());
    backend->advancePosition(20);
    player.stop();
    QVERIFY(QTest::qWaitFor([&] { return fx.outboxEvents(id).size() >= 4; }, 5000));

    const QByteArray ipcBytes = muzaiten::jsonqt::toJsonBytes(fx.host->handleIpc("extensions-status", muzaiten::native::Json::object()));
    const QByteArray snapBytes = muzaiten::jsonqt::toJsonBytes(QueueSession::snapshotTrackToJson(player.currentTrack(), true));
    const QByteArray logBytes = readRawFile(QDir(fx.cacheDir(id)).filePath(u"host.log"_s));
    const QByteArray outboxBytes = readRawFile(fx.paths.outboxPath) + readRawFile(fx.paths.outboxPath + "-wal");
    const auto events = fx.outboxEvents(id);
    for (const auto &event : events) {
        const auto correlation = event.value(u"lease"_s).toString();
        QVERIFY(!QUuid::fromString(correlation).isNull());
    }

    const QList<QByteArray> forbidden{
        "lease-1",
        "lease-2",
        "SECRET_STREAM_TOKEN_777",
        "SECRET_GW_TOKEN_999",
        "cdn.example.invalid",
        "127.0.0.1:18080",
    };
    for (const auto &secret : forbidden) {
        QVERIFY2(!ipcBytes.contains(secret), secret.constData());
        QVERIFY2(!snapBytes.contains(secret), secret.constData());
        QVERIFY2(!mprisMeta1.contains(secret), secret.constData());
        QVERIFY2(!mprisJson1.contains(secret), secret.constData());
        QVERIFY2(!mprisMeta2.contains(secret), secret.constData());
        QVERIFY2(!mprisJson2.contains(secret), secret.constData());
        QVERIFY2(!logBytes.contains(secret), secret.constData());
        QVERIFY2(!outboxBytes.contains(secret), secret.constData());
    }

    // 4. Required-only v1 helper compatibility: resolves, plays, and reports without lease/connections grants.
    QVERIFY(fx.host->setEnabled(v1Only.toStdString(), true));
    player.resetQueue({makeExtTrack(v1Only, u"fixture"_s, u"Legacy V1"_s)});
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->advancePosition(20);
    QVERIFY(!player.activeSource().lease.valid());
    player.stop();
    QVERIFY(QTest::qWaitFor([&] { return fx.status(v1Only)->outboxBacklog == 0 && !fx.outboxEvents(v1Only).isEmpty(); }, 5000));
}

void ExtensionLeasesReportingTest::listenTrackerUpdateDurationShortensThreshold()
{
    ListenTracker tracker;
    muzaiten::test::NativeSignalSpy reached(tracker.listenReached);
    Track extTrack;
    extTrack.path = "muzaiten-ext://org.muzaiten.ytm/item/abc123";
    extTrack.title = "Unknown Upfront Duration";
    extTrack.artistName = "Artist";
    extTrack.durationMs = 0; // Missing upfront duration defaults to 240s threshold.
    tracker.resumeTrack(extTrack, 75000, true);
    QCOMPARE(reached.count(), 0);
    // Real duration arrives from GStreamer (140s -> 70s threshold); 75s elapsed now qualifies.
    tracker.updateDuration(140000);
    QCOMPARE(reached.count(), 1);
    const auto emitted = reached.first().first().value<Track>();
    QCOMPARE(emitted.durationMs, qint64{140000});
    // Subsequent duration jitter must not duplicate the listen.
    tracker.updateDuration(142000);
    QCOMPARE(reached.count(), 1);
}

// Runs slightly over 1 s (~1.1 s) because it exercises five offline Python helper
// launches (direct ExtensionProcess, raw JSONL deadline expiry, and three full
// ExtensionHost cold-start cycles across SessionMemory and Keyring backends).
void ExtensionLeasesReportingTest::coldStartScopedWaitsForSecrets()
{
    const QString secretsExe = secretsFixturePath();
    QVERIFY2(QFileInfo(secretsExe).isExecutable(), qPrintable(secretsExe));

    // Part A: Extension-owned readiness in the offline secrets fixture (ExtensionProcess direct):
    // holds incoming connection-scoped requests while post-open secrets.get is in flight,
    // honours cancel and deadline_ms, flushes on success, and never dispatches canceled or
    // expired held requests after secrets.get completes.
    {
        QTemporaryDir procDir;
        QVERIFY(procDir.isValid());
        const QString statePath = procDir.filePath(u"state"_s);
        const QString traceFile = QDir(statePath).filePath(u"trace.jsonl"_s);
        ExtensionManifest manifest;
        manifest.valid = true;
        manifest.protocolVersions = muzaiten::native::Json::array({1});
        manifest.status.id = "example.secretsdirect";
        manifest.status.version = "1.0";
        manifest.status.executable = secretsExe.toStdString();
        manifest.arguments = {manifest.status.id, manifest.status.version,
                              "--bootstrap-slot", "credential", "--trace", "trace.jsonl"};
        manifest.status.capabilities = {"connections", "actions", "media.resolve"};
        manifest.status.availableOptional = {"secrets"};
        manifest.status.granted = {"connections", "actions", "media.resolve", "secrets"};
        manifest.secretSlots = {"credential"};

        ExtensionProcess process(manifest, procDir.filePath(u"data"_s).toStdString(),
                                 statePath.toStdString(), procDir.filePath(u"cache"_s).toStdString());
        const QJsonObject boundRef{{u"connection"_s, u"00112233445566778899aabbccddeeff"_s}, {u"generation"_s, 1}};
        ExtensionProcess::IncomingReply heldSecretReply;
        bool openReplied = false;
        process.requested = [&](std::string method, muzaiten::native::Json, std::shared_ptr<ExtensionProcess::Incoming>,
                                ExtensionProcess::IncomingReply reply) {
            if (method == "connections.open") {
                openReplied = true;
                reply(fromQObj(boundRef), {});
            } else if (method == "secrets.get") {
                heldSecretReply = std::move(reply);
            } else {
                reply(muzaiten::native::Json::object(), "unknown_method");
            }
        };
        QVERIFY(process.start());
        QVERIFY(QTest::qWaitFor([&] { return openReplied && static_cast<bool>(heldSecretReply); }, 5000));

        // While post-open secrets.get is held, send three connection-scoped requests:
        // 1) canceled via cancel message, 2) expires on its own deadline_ms, 3) succeeds once secrets.get replies.
        std::optional<Async::Result<muzaiten::native::Json>> canceledReply, expiredReply, okReply;
        QJsonObject cancelActionParams = boundRef;
        cancelActionParams.insert(u"action"_s, u"fixture"_s);
        cancelActionParams.insert(u"input"_s, QJsonObject{{u"op"_s, u"use-secret"_s}, {u"expect"_s, u"first"_s},
                                                         {u"tag"_s, u"canceled-req"_s}});

        QJsonObject okActionParams = boundRef;
        okActionParams.insert(u"action"_s, u"fixture"_s);
        okActionParams.insert(u"input"_s, QJsonObject{{u"op"_s, u"use-secret"_s}, {u"expect"_s, u"first"_s},
                                                     {u"tag"_s, u"ok-req"_s}});

        QJsonObject mediaParams = boundRef;
        mediaParams.insert(u"item"_s, u"track-exp"_s);
        mediaParams.insert(u"purpose"_s, u"play"_s);

        process.request(101, "actions.invoke", fromQObj(cancelActionParams), 4000, [&](auto r) { canceledReply = std::move(r); });
        process.request(102, "media.resolve", fromQObj(mediaParams), 120, [&](auto r) { expiredReply = std::move(r); });
        process.request(103, "actions.invoke", fromQObj(okActionParams), 4000, [&](auto r) { okReply = std::move(r); });

        // Confirm all three requests entered the fixture's hold queue before canceling.
        QVERIFY(QTest::qWaitFor([&] {
            int heldCount = 0;
            for (const auto &ev : readJsonl(traceFile)) {
                if (ev.value(u"event"_s).toString() == u"held"_s) ++heldCount;
            }
            return heldCount == 3;
        }, 5000));

        process.cancel(101);
        QVERIFY(QTest::qWaitFor([&] { return canceledReply.has_value(); }, 5000));
        QCOMPARE(canceledReply->status, Async::Status::Canceled);
        QCOMPARE(canceledReply->error.code, std::string("canceled"));

        QVERIFY(QTest::qWaitFor([&] { return expiredReply.has_value(); }, 5000));
        QCOMPARE(expiredReply->status, Async::Status::Failed);
        QCOMPARE(expiredReply->error.code, u"timeout"_s);
        QVERIFY(!okReply.has_value());

        // Deliver the loaded credential; only the surviving held request may be dispatched.
        QJsonObject secretResult = boundRef;
        secretResult.insert(u"value"_s, QStringLiteral("\ufeff synthetic-credential-fixture-first") + QChar::Null + QStringLiteral(" \U0001f642 "));
        heldSecretReply(fromQObj(secretResult), {});
        QVERIFY(QTest::qWaitFor([&] { return okReply.has_value(); }, 5000));
        QVERIFY2(okReply->ok(), okReply->error.code.c_str());
        QCOMPARE(muzaiten::jsonqt::qstr(*okReply->value, "text"), u"loaded"_s);

        process.stop();
        QVERIFY(QTest::qWaitFor([&] { return !process.running(); }, 5000));

        // Assert from fixture trace that neither the canceled action nor the expired resolve was
        // dispatched after secrets.get replied, and only ok-req ran.
        const auto traceEvents = readJsonl(traceFile);
        bool sawHeldCancel = false;
        int mediaDispatches = 0;
        QStringList dispatchedActionTags;
        for (const auto &ev : traceEvents) {
            const QString kind = ev.value(u"event"_s).toString();
            if (kind == u"held_canceled"_s && ev.value(u"tag"_s).toString() == u"canceled-req"_s)
                sawHeldCancel = true;
            else if (kind == u"media.resolve"_s)
                ++mediaDispatches;
            else if (kind == u"actions.invoke"_s)
                dispatchedActionTags.append(ev.value(u"tag"_s).toString());
        }
        QVERIFY(sawHeldCancel);
        QCOMPARE(mediaDispatches, 0);
        QCOMPARE(dispatchedActionTags, QStringList{u"ok-req"_s});
    }

    // Part A2: Raw JSONL exchange with the fixture without sending any host cancel on the timed-out
    // request, proving the fixture enforces deadline_ms itself and drops both canceled and expired
    // held requests rather than executing them after secrets.get replies.
    {
        QTemporaryDir rawDir;
        QVERIFY(rawDir.isValid());
        const QString statePath = rawDir.filePath(u"state"_s);
        const QString dataPath = rawDir.filePath(u"data"_s);
        const QString traceFile = QDir(statePath).filePath(u"direct-trace.jsonl"_s);
        QVERIFY(QDir().mkpath(statePath));
        QVERIFY(QDir().mkpath(dataPath));

        QProcess proc;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(u"MUZAITEN_EXTENSION_STATE_DIR"_s, statePath);
        env.insert(u"MUZAITEN_EXTENSION_DATA_DIR"_s, dataPath);
        proc.setProcessEnvironment(env);
        proc.start(secretsExe, {u"example.secretsraw"_s, u"1.0"_s,
                                u"--bootstrap-slot"_s, u"credential"_s, u"--trace"_s, u"direct-trace.jsonl"_s});
        QVERIFY(proc.waitForStarted(5000));

        QByteArray stdoutBuf;
        QVector<QJsonObject> messages;
        auto pumpStdout = [&] {
            stdoutBuf += proc.readAllStandardOutput();
            qsizetype nl = -1;
            while ((nl = stdoutBuf.indexOf('\n')) >= 0) {
                const QByteArray line = stdoutBuf.left(nl).trimmed();
                stdoutBuf.remove(0, nl + 1);
                if (!line.isEmpty()) messages.append(QJsonDocument::fromJson(line).object());
            }
        };
        QObject::connect(&proc, &QProcess::readyReadStandardOutput, &proc, pumpStdout);
        auto sendJson = [&](const QJsonObject &obj) {
            const QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact) + '\n';
            QCOMPARE(proc.write(line), line.size());
        };
        auto findMsg = [&](auto pred) -> std::optional<QJsonObject> {
            for (const auto &m : messages) {
                if (pred(m)) return m;
            }
            return std::nullopt;
        };

        sendJson({{u"v"_s, 1}, {u"type"_s, u"hello"_s}, {u"protocol_versions"_s, QJsonArray{1}},
                  {u"host"_s, QJsonObject{{u"name"_s, u"muzaiten"_s}, {u"version"_s, u"test"_s}}},
                  {u"granted"_s, QJsonArray{u"connections"_s, u"actions"_s, u"media.resolve"_s, u"secrets"_s}}});
        std::optional<QJsonObject> openReq;
        QVERIFY(QTest::qWaitFor([&] {
            pumpStdout();
            openReq = findMsg([](const QJsonObject &m) {
                return m.value(u"type"_s) == u"request"_s && m.value(u"method"_s) == u"connections.open"_s;
            });
            return openReq.has_value();
        }, 5000));

        const QJsonObject boundRef{{u"connection"_s, u"00112233445566778899aabbccddeeff"_s}, {u"generation"_s, 1}};
        sendJson({{u"v"_s, 1}, {u"type"_s, u"reply"_s}, {u"id"_s, openReq->value(u"id"_s)}, {u"result"_s, boundRef}});
        std::optional<QJsonObject> secretReq;
        QVERIFY(QTest::qWaitFor([&] {
            pumpStdout();
            secretReq = findMsg([](const QJsonObject &m) {
                return m.value(u"type"_s) == u"request"_s && m.value(u"method"_s) == u"secrets.get"_s;
            });
            return secretReq.has_value();
        }, 5000));

        // Send three held requests; cancel id=1, let id=2 expire on deadline_ms with NO host cancel.
        QJsonObject cancelParams = boundRef;
        cancelParams.insert(u"action"_s, u"fixture"_s);
        cancelParams.insert(u"input"_s, QJsonObject{{u"op"_s, u"use-secret"_s}, {u"expect"_s, u"first"_s},
                                                   {u"tag"_s, u"direct-cancel"_s}});
        QJsonObject expParams = boundRef;
        expParams.insert(u"item"_s, u"direct-exp"_s);
        expParams.insert(u"purpose"_s, u"play"_s);
        QJsonObject okParams = boundRef;
        okParams.insert(u"action"_s, u"fixture"_s);
        okParams.insert(u"input"_s, QJsonObject{{u"op"_s, u"use-secret"_s}, {u"expect"_s, u"first"_s},
                                               {u"tag"_s, u"direct-ok"_s}});
        sendJson({{u"v"_s, 1}, {u"type"_s, u"request"_s}, {u"id"_s, 1},
                  {u"method"_s, u"actions.invoke"_s}, {u"params"_s, cancelParams}, {u"deadline_ms"_s, 4000}});
        sendJson({{u"v"_s, 1}, {u"type"_s, u"request"_s}, {u"id"_s, 2},
                  {u"method"_s, u"media.resolve"_s}, {u"params"_s, expParams}, {u"deadline_ms"_s, 80}});
        sendJson({{u"v"_s, 1}, {u"type"_s, u"request"_s}, {u"id"_s, 3},
                  {u"method"_s, u"actions.invoke"_s}, {u"params"_s, okParams}, {u"deadline_ms"_s, 4000}});

        QVERIFY(QTest::qWaitFor([&] {
            int heldCount = 0;
            for (const auto &ev : readJsonl(traceFile)) {
                if (ev.value(u"event"_s).toString() == u"held"_s) ++heldCount;
            }
            return heldCount == 3;
        }, 5000));

        sendJson({{u"v"_s, 1}, {u"type"_s, u"cancel"_s}, {u"id"_s, 1}});
        std::optional<QJsonObject> r1, r2, r3;
        QVERIFY(QTest::qWaitFor([&] {
            pumpStdout();
            r1 = findMsg([](const QJsonObject &m) { return m.value(u"type"_s) == u"reply"_s && m.value(u"id"_s) == 1; });
            r2 = findMsg([](const QJsonObject &m) { return m.value(u"type"_s) == u"reply"_s && m.value(u"id"_s) == 2; });
            return r1.has_value() && r2.has_value();
        }, 5000));
        QCOMPARE(r1->value(u"error"_s).toObject().value(u"code"_s).toString(), u"canceled"_s);
        QCOMPARE(r2->value(u"error"_s).toObject().value(u"code"_s).toString(), u"timeout"_s);
        QVERIFY(!findMsg([](const QJsonObject &m) { return m.value(u"type"_s) == u"reply"_s && m.value(u"id"_s) == 3; }).has_value());

        QJsonObject secretResult = boundRef;
        secretResult.insert(u"value"_s, QStringLiteral("\ufeff synthetic-credential-fixture-first") + QChar::Null + QStringLiteral(" \U0001f642 "));
        sendJson({{u"v"_s, 1}, {u"type"_s, u"reply"_s}, {u"id"_s, secretReq->value(u"id"_s)}, {u"result"_s, secretResult}});
        QVERIFY(QTest::qWaitFor([&] {
            pumpStdout();
            r3 = findMsg([](const QJsonObject &m) { return m.value(u"type"_s) == u"reply"_s && m.value(u"id"_s) == 3; });
            return r3.has_value();
        }, 5000));
        QCOMPARE(r3->value(u"result"_s).toObject().value(u"text"_s).toString(), u"loaded"_s);

        proc.closeWriteChannel();
        QVERIFY(proc.waitForFinished(5000));

        const auto directTrace = readJsonl(traceFile);
        bool sawCancel = false, sawTimeout = false;
        int mediaDispatches = 0;
        QStringList dispatchedTags;
        for (const auto &ev : directTrace) {
            const QString kind = ev.value(u"event"_s).toString();
            if (kind == u"held_canceled"_s && ev.value(u"tag"_s).toString() == u"direct-cancel"_s) sawCancel = true;
            else if (kind == u"held_timeout"_s && ev.value(u"item"_s).toString() == u"direct-exp"_s) sawTimeout = true;
            else if (kind == u"media.resolve"_s) ++mediaDispatches;
            else if (kind == u"actions.invoke"_s) dispatchedTags.append(ev.value(u"tag"_s).toString());
        }
        QVERIFY(sawCancel);
        QVERIFY(sawTimeout);
        QCOMPARE(mediaDispatches, 0);
        QCOMPARE(dispatchedTags, QStringList{u"direct-ok"_s});
    }

    // Part B: End-to-end ExtensionHost with the real offline secrets fixture (which publishes NO status
    // notifications): host flushes queued media.resolve and actions.invoke immediately on connections.open
    // reply; the fixture holds both until post-open secrets.get finishes and fails them at once on error.
    {
        const QString id = u"example.coldsecrets"_s;
        HostFixture fx;
        QVERIFY(fx.dir.isValid());

        QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Cold Secrets Fixture"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, secretsExe},
            {u"args"_s, QJsonArray{id, u"1.0"_s, u"--bootstrap-slot"_s, u"credential"_s, u"--trace"_s, u"trace.jsonl"_s}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"actions"_s, u"media.resolve"_s}},
            {u"optional_capabilities"_s, QJsonArray{u"secrets"_s}},
            {u"secret_slots"_s, QJsonArray{u"credential"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"fixture"_s}, {u"label"_s, u"Fixture"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"text"_s},
            }}},
        };
        QFile mfile(QDir(QString::fromStdString(fx.paths.manifestDirs.front())).filePath(id + u".extension.json"_s));
        QVERIFY(mfile.open(QIODevice::WriteOnly));
        const auto mbytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mfile.write(mbytes), mbytes.size());
        mfile.close();

        const std::string idStd = id.toStdString();
        QVERIFY(fx.start());
        QVERIFY(fx.host->selectSecretBackend(ExtensionSecretBackend::SessionMemory));
        QVERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        QVERIFY(muzaiten::jsonqt::boolField(
            fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
        QVERIFY(QTest::qWaitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

        // Launch 1: store a credential in SessionMemory so launch 2 loads it via post-open secrets.get.
        std::optional<Async::Result<ActionResult>> putReply;
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "put"}, {"expect", "first"}},
            [&](auto r) { putReply = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return putReply.has_value(); }, 5000));
        QVERIFY(putReply->ok());
        QCOMPARE(putReply->value->message, std::string("ok"));

        // Stop cleanly while retaining saved connection and SessionMemory secret.
        QVERIFY(fx.host->setEnabled(idStd, false));
        QVERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        QVERIFY(!fx.activeConnection(id).has_value());

        // Launch 2: cold-start media.resolve AND actions.invoke both queue across connections.open,
        // flush without any status notification, are held by the fixture during secrets.get, and succeed.
        Track track = makeExtTrack(id, u"track-cold"_s, u"Cold Track"_s);
        std::optional<Async::Result<PlayableSource>> resolved;
        std::optional<Async::Result<ActionResult>> actionRes;
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        QVERIFY2(resolved->ok(), (resolved->error.code + ": " + resolved->error.message).c_str());
        QVERIFY2(actionRes->ok(), (actionRes->error.code + ": " + actionRes->error.message).c_str());
        QCOMPARE(actionRes->value->message, std::string("loaded"));

        // Verify trace shows secrets.get succeeded before both requests ran, with zero status barrier.
        const auto lines = readJsonl(QDir(fx.stateDir(id)).filePath(u"trace.jsonl"_s));
        int openPos = -1, getPos = -1, resolvePos = -1, actionPos = -1;
        for (int i = 0; i < lines.size(); ++i) {
            const auto &obj = lines.at(i);
            if (obj.value(u"launch"_s).toInt() != 2) continue;
            const QString ev = obj.value(u"event"_s).toString();
            if (ev == u"connections.open"_s) openPos = i;
            else if (ev == u"secrets.get"_s) { QVERIFY(obj.value(u"ok"_s).toBool()); getPos = i; }
            else if (ev == u"media.resolve"_s) { QVERIFY(obj.value(u"secrets_loaded"_s).toBool()); resolvePos = i; }
            else if (ev == u"actions.invoke"_s) { QVERIFY(obj.value(u"secrets_loaded"_s).toBool()); actionPos = i; }
        }
        QVERIFY(openPos >= 0 && getPos > openPos && resolvePos > getPos && actionPos > getPos);

        // Launch 3: delete the saved secret, cold-start again -> held requests fail at once with needs_sign_in.
        std::optional<Async::Result<ActionResult>> delReply;
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "delete"}}, [&](auto r) { delReply = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return delReply.has_value(); }, 5000));
        QVERIFY(delReply->ok());

        QVERIFY(fx.host->setEnabled(idStd, false));
        QVERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        resolved.reset();
        actionRes.reset();
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        QVERIFY(!resolved->ok());
        QCOMPARE(resolved->error.code, std::string("needs_sign_in"));
        QVERIFY(!actionRes->ok());
        QCOMPARE(actionRes->error.code, std::string("needs_sign_in"));

        // Launch 4: Keyring backend with no Secret Service on private D-Bus -> fails at once with storage_unavailable.
        QVERIFY(fx.host->selectSecretBackend(ExtensionSecretBackend::Keyring));
        QVERIFY(fx.host->setEnabled(idStd, false));
        QVERIFY(fx.host->setEnabled(idStd, true, false, {"secrets"}));
        resolved.reset();
        actionRes.reset();
        fx.host->resolver().resolve(track, ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { resolved = std::move(r); });
        fx.host->invokeAction(idStd, "fixture", muzaiten::native::Json{{"op", "use-secret"}, {"expect", "first"}},
            [&](auto r) { actionRes = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return resolved.has_value() && actionRes.has_value(); }, 5000));
        QVERIFY(!resolved->ok());
        QCOMPARE(resolved->error.code, std::string("storage_unavailable"));
        QVERIFY(!actionRes->ok());
        QCOMPARE(actionRes->error.code, std::string("storage_unavailable"));
        QVERIFY(fx.close());
    }

    // Part C: Every connection-scoped method (including actions.invoke) queues during cold start when a saved
    // connection exists, and flushes on connections.open reply without any status notification or secrets grant.
    {
        const QString id = u"example.scopedall"_s;
        HostFixture fx;
        QVERIFY(fx.dir.isValid());

        muzaiten::test::NativeTestTcpServer gate;
        QVERIFY(gate.listen(0));
        QPointer<muzaiten::test::NativeTestSocket> client;
        gate.onNewConnection([&] {
            if (client) client->deleteLater();
            client = gate.nextPendingConnection();
        });

        const QString exe = fx.dir.filePath(u"bin/scoped_all.py"_s);
        const QByteArray script = R"PY(#!/usr/bin/env python3
import json, os, socket, sys, wave
from pathlib import Path

port = int(sys.argv[1])
state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
data_dir.mkdir(parents=True, exist_ok=True)
wav_path = data_dir / "tone.wav"
if not wav_path.exists():
    with wave.open(str(wav_path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(b"\0\0" * 400)

log_path = state_dir / "requests.jsonl"
launch_path = state_dir / "launch"
launch = int(launch_path.read_text().strip()) + 1 if launch_path.exists() else 1
launch_path.write_text(str(launch))

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

binding = {}
for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.scopedall", "version": "1.0"},
              "capabilities": msg["granted"]})
        if launch >= 2:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            sock.makefile("r").readline()
            sock.close()
        emit({"type": "request", "id": 1, "method": "connections.open",
              "params": {"account": "acct-1", "name": "Synthetic"}, "deadline_ms": 4000})
    elif t == "reply" and msg.get("id") == 1:
        binding = msg.get("result", {})
    elif t == "request":
        method = msg["method"]
        params = msg.get("params", {})
        with log_path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"launch": launch, "method": method, "bound": bool(binding),
                                 "has_scope": ("connection" in params and "generation" in params)}) + "\n")
        if method == "actions.invoke":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "kind": "message", "text": "ok"}})
        elif method == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding,
                             "handle": {"url": wav_path.as_uri(), "expires_at_ms": 4102444800000,
                                        "report_context": {},
                                        "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1}}}})
        elif method == "playlists.list":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "playlists": [], "next": None}})
        elif method == "playlists.read":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "playlist_id": "pl-1", "title": "PL", "revision": "r1",
                             "editable": True, "items": [], "next": None}})
        elif method == "playlists.apply_diff":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "playlist_id": "pl-1", "revision": "r2"}})
        elif method == "track.feedback":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "item": "t1", "feedback": "like"}})
        elif method in ("radio.start", "radio.next", "radio.tune"):
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "session_id": "s1", "title": "R", "tracks": []}})
        elif method == "accounts.list":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "accounts": [{"id": "a1", "label": "Primary", "active": True}]}})
        elif method == "accounts.switch":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "account_label": "Primary"}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {"code": "unknown_method"}})
)PY";
        QFile pyFile(exe);
        QVERIFY(pyFile.open(QIODevice::WriteOnly));
        QCOMPARE(pyFile.write(script), script.size());
        pyFile.close();
        QVERIFY(QFile::setPermissions(exe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Scoped All Fixture"_s},
            {u"version"_s, u"1.0"_s}, {u"executable"_s, exe},
            {u"args"_s, QJsonArray{QString::number(gate.serverPort())}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"actions"_s, u"media.resolve"_s, u"playlists.write"_s, u"radio"_s}},
            {u"actions"_s, QJsonArray{QJsonObject{
                {u"id"_s, u"ping"_s}, {u"label"_s, u"Ping"_s},
                {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
            }}},
        };
        QFile mfile(QDir(QString::fromStdString(fx.paths.manifestDirs.front())).filePath(id + u".extension.json"_s));
        QVERIFY(mfile.open(QIODevice::WriteOnly));
        const auto mbytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mfile.write(mbytes), mbytes.size());
        mfile.close();

        const std::string idStd = id.toStdString();
        QVERIFY(fx.start());
        QVERIFY(fx.host->setEnabled(idStd, true));
        QVERIFY(muzaiten::jsonqt::boolField(
            fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
        QVERIFY(QTest::qWaitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

        // Stop cleanly while keeping saved connection; on launch 2, helper pauses before connections.open.
        QVERIFY(fx.host->setEnabled(idStd, false));
        QVERIFY(fx.host->setEnabled(idStd, true));
        QVERIFY(!fx.activeConnection(id).has_value());

        int okCount = 0;
        int doneCount = 0;
        auto finish = [&](bool ok) { ++doneCount; if (ok) ++okCount; };

        fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { finish(r.ok()); });
        fx.host->resolver().resolve(makeExtTrack(id, u"t1"_s, u"T1"_s), ResolvePurpose::Play, QualityPolicy{},
            [&](auto r) { finish(r.ok()); });
        fx.host->listExtensionPlaylists(idStd, {}, [&](auto r) { finish(r.ok()); });
        fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { finish(r.ok()); });
        fx.host->applyExtensionPlaylistDiff(idStd, "pl-1", "r1", {}, [&](auto r) { finish(r.ok()); });
        fx.host->sendTrackFeedback(idStd, "t1", "like", [&](auto r) { finish(r.ok()); });
        ExtensionRadioSeed seed;
        seed.kind = "item";
        seed.id = "t1";
        fx.host->startExtensionRadio(idStd, seed, {}, [&](auto r) { finish(r.ok()); });
        const std::string pin = fx.host->serviceRouting()->extension(idStd)->activeConnectionId;
        fx.host->nextExtensionRadio(idStd, "s1", "c1", [&](auto r) { finish(r.ok()); }, pin);
        fx.host->tuneExtensionRadio(idStd, "s1", "chill", [&](auto r) { finish(r.ok()); }, pin);
        fx.host->listAccounts(idStd, [&](auto r) { finish(r.ok()); });
        fx.host->switchAccount(idStd, "a1", "Primary", {}, [&](auto r) { finish(r.ok()); });

        // Helper has completed hello and paused before connections.open; ZERO requests may have arrived yet.
        QVERIFY(QTest::qWaitFor([&] { return client != nullptr; }, 5000));
        QCOMPARE(doneCount, 0);
        QVERIFY(readJsonl(QDir(fx.stateDir(id)).filePath(u"requests.jsonl"_s)).isEmpty());

        // Release connections.open; all 11 connection-scoped methods flush with connection + generation.
        client->write("open\n");
        client->flush();
        QVERIFY(QTest::qWaitFor([&] { return doneCount == 11; }, 5000));
        QCOMPARE(okCount, 11);

        const auto seen = readJsonl(QDir(fx.stateDir(id)).filePath(u"requests.jsonl"_s));
        QCOMPARE(seen.size(), 11);
        for (const auto &row : seen) {
            QVERIFY2(row.value(u"bound"_s).toBool(), qPrintable(row.value(u"method"_s).toString()));
            QVERIFY2(row.value(u"has_scope"_s).toBool(), qPrintable(row.value(u"method"_s).toString()));
        }
        QVERIFY(fx.close());
    }
}

void ExtensionLeasesReportingTest::coldStartQueuedRequestsKeepDeadlines()
{
    const QString id = u"example.colddeadlines"_s;

    muzaiten::test::NativeTestTcpServer gate;
    QVERIFY(gate.listen(0));
    QPointer<muzaiten::test::NativeTestSocket> client;
    int gateConnections = 0;
    gate.onNewConnection([&] {
        if (client) client->deleteLater();
        client = gate.nextPendingConnection();
        ++gateConnections;
    });

    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    qint64 fakeNowMs = 1'000'000;
    fx.timing.maintenanceMs = 10;
    fx.timing.monotonicClock = [&] { return fakeNowMs; };

    const QString exe = fx.dir.filePath(u"bin/cold_deadlines.py"_s);
    const QByteArray script = R"PY(#!/usr/bin/env python3
import json, os, socket, sys, wave
from pathlib import Path

port = int(sys.argv[1])
version = sys.argv[2] if len(sys.argv) > 2 else "1.0"
state_dir = Path(os.environ["MUZAITEN_EXTENSION_STATE_DIR"])
data_dir = Path(os.environ["MUZAITEN_EXTENSION_DATA_DIR"])
state_dir.mkdir(parents=True, exist_ok=True)
data_dir.mkdir(parents=True, exist_ok=True)
wav_path = data_dir / "tone.wav"
if not wav_path.exists():
    with wave.open(str(wav_path), "wb") as w:
        w.setnchannels(1); w.setsampwidth(2); w.setframerate(8000); w.writeframes(b"\0\0" * 400)

dl_path = state_dir / "deadlines.jsonl"
launch_path = state_dir / "launch"
launch = int(launch_path.read_text().strip()) + 1 if launch_path.exists() else 1
launch_path.write_text(str(launch))

def emit(msg):
    sys.stdout.write(json.dumps({"v": 1, **msg}, separators=(",", ":")) + "\n")
    sys.stdout.flush()

seq = 0
pending = {}
binding = {}
def req(method, params, cb):
    global seq
    seq += 1
    pending[seq] = cb
    emit({"type": "request", "id": seq, "method": method, "params": params, "deadline_ms": 4000})

for raw in sys.stdin:
    raw = raw.strip()
    if not raw: continue
    msg = json.loads(raw)
    t = msg.get("type")
    if t == "hello":
        emit({"type": "hello", "protocol_version": 1,
              "extension": {"id": "example.colddeadlines", "version": version},
              "capabilities": msg["granted"]})
        cmd = "open"
        if launch >= 2:
            sock = socket.create_connection(("127.0.0.1", port), timeout=5)
            cmd = sock.makefile("r").readline().strip()
            sock.close()
        if cmd == "exit":
            sys.exit(0)
        def on_open(reply):
            global binding
            if "result" in reply:
                binding = reply["result"]
        if cmd == "open-wrong":
            req("connections.open", {"account": "acct-other", "name": "Other"}, on_open)
        elif cmd == "open-invalid":
            req("connections.open", {"account": "", "name": "Broken"}, on_open)
        else:
            req("connections.open", {"account": "acct-1", "name": "Synthetic"}, on_open)
    elif t == "reply":
        cb = pending.pop(msg.get("id"), None)
        if cb: cb(msg)
    elif t == "request":
        method = msg.get("method", "")
        with dl_path.open("a", encoding="utf-8") as fh:
            fh.write(json.dumps({"launch": launch, "method": method, "deadline_ms": msg.get("deadline_ms", 0)}) + "\n")
        if method == "playlists.read":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "playlist_id": "pl-1", "title": "PL", "revision": "r1",
                             "editable": True, "items": [], "next": None}})
        elif method == "accounts.list":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding, "accounts": [{"id": "primary", "label": "Primary", "active": True}]}})
        elif method == "actions.invoke":
            emit({"type": "reply", "id": msg["id"], "result": {**binding, "kind": "message", "text": "ok"}})
        elif method == "media.resolve":
            emit({"type": "reply", "id": msg["id"],
                  "result": {**binding,
                             "handle": {"url": wav_path.as_uri(), "expires_at_ms": 4102444800000,
                                        "report_context": {},
                                        "format": {"codec": "pcm", "sample_rate_hz": 8000, "bit_depth": 16, "channels": 1}}}})
        else:
            emit({"type": "reply", "id": msg["id"], "error": {"code": "unknown_method"}})
)PY";
    QFile pyFile(exe);
    QVERIFY(pyFile.open(QIODevice::WriteOnly));
    QCOMPARE(pyFile.write(script), script.size());
    pyFile.close();
    QVERIFY(QFile::setPermissions(exe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    QJsonObject manifest{
        {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Cold Deadlines Fixture"_s},
        {u"version"_s, u"1.0"_s}, {u"executable"_s, exe},
        {u"args"_s, QJsonArray{QString::number(gate.serverPort()), u"1.0"_s}},
        {u"protocol_versions"_s, QJsonArray{1}},
        {u"capabilities"_s, QJsonArray{u"connections"_s, u"actions"_s, u"media.resolve"_s, u"playlists.write"_s}},
        {u"optional_capabilities"_s, QJsonArray{u"radio"_s}},
        {u"actions"_s, QJsonArray{QJsonObject{
            {u"id"_s, u"ping"_s}, {u"label"_s, u"Ping"_s},
            {u"placement"_s, u"extensions-menu"_s}, {u"input"_s, u"none"_s},
        }}},
    };
    const QString manifestPath = QDir(QString::fromStdString(fx.paths.manifestDirs.front())).filePath(id + u".extension.json"_s);
    auto writeManifest = [&](const QJsonObject &obj) {
        QFile mfile(manifestPath);
        QVERIFY(mfile.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const auto mbytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        QCOMPARE(mfile.write(mbytes), mbytes.size());
        mfile.close();
    };
    writeManifest(manifest);

    const std::string idStd = id.toStdString();
    QVERIFY(fx.start());
    QVERIFY(fx.host->setEnabled(idStd, true));
    QVERIFY(muzaiten::jsonqt::boolField(
        fx.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", idStd}}), "ok"));
    QVERIFY(QTest::qWaitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

    auto resetColdStart = [&] {
        client = nullptr;
        QVERIFY(fx.host->setEnabled(idStd, false));
        QVERIFY(fx.host->setEnabled(idStd, true, false, {}));
        QVERIFY(!fx.activeConnection(id).has_value());
    };

    // Part A: Controlled-clock deadline accounting + expiry while still queued.
    // 1) Queue media.resolve (8s deadline) at t=1_000_000.
    // 2) Advance clock by 4s and queue playlists.read (30s), accounts.list (15s), actions.invoke (30s).
    // 3) Advance clock another 4.5s (total 8.5s for media.resolve, 4.5s for the rest):
    //    - media.resolve MUST expire while still queued with "timeout" and NEVER be dispatched.
    //    - Remaining three MUST dispatch with time spent queued deducted (neither clamped to 8s
    //      nor restarted to full 30s/15s budgets).
    resetColdStart();
    std::optional<Async::Result<PlayableSource>> mediaReply;
    std::optional<Async::Result<ExtensionPlaylistDetail>> plReply;
    std::optional<Async::Result<std::vector<ExtensionAccountEntry>>> acctReply;
    std::optional<Async::Result<ActionResult>> actReply;

    fx.host->resolver().resolve(makeExtTrack(id, u"t-exp"_s, u"Exp"_s), ResolvePurpose::Play, QualityPolicy{},
        [&](auto r) { mediaReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return client != nullptr; }, 5000));

    fakeNowMs += 4000;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->listAccounts(idStd, [&](auto r) { acctReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });

    fakeNowMs += 4500;
    QVERIFY(QTest::qWaitFor([&] { return mediaReply.has_value(); }, 5000));
    QVERIFY(!mediaReply->ok());
    QCOMPARE(mediaReply->error.code, std::string("timeout"));
    QVERIFY(!plReply.has_value() && !acctReply.has_value() && !actReply.has_value());

    client->write("open\n");
    client->flush();
    QVERIFY(QTest::qWaitFor([&] { return plReply.has_value() && acctReply.has_value() && actReply.has_value(); }, 5000));
    QVERIFY2(plReply->ok(), plReply->error.code.c_str());
    QVERIFY2(acctReply->ok(), acctReply->error.code.c_str());
    QVERIFY2(actReply->ok(), actReply->error.code.c_str());

    QHash<QString, qint64> observed;
    for (const auto &obj : readJsonl(QDir(fx.stateDir(id)).filePath(u"deadlines.jsonl"_s))) {
        if (obj.value(u"launch"_s).toInt() != 2) continue;
        observed.insert(obj.value(u"method"_s).toString(), obj.value(u"deadline_ms"_s).toInteger());
    }
    QVERIFY(!observed.contains(u"media.resolve"_s));
    const qint64 plDl = observed.value(u"playlists.read"_s);
    const qint64 acctDl = observed.value(u"accounts.list"_s);
    const qint64 actDl = observed.value(u"actions.invoke"_s);
    QVERIFY2(plDl > 20000 && plDl <= 26000, qPrintable(u"playlists.read deadline_ms=%1"_s.arg(plDl)));
    QVERIFY2(acctDl > 8500 && acctDl <= 11000, qPrintable(u"accounts.list deadline_ms=%1"_s.arg(acctDl)));
    QVERIFY2(actDl > 20000 && actDl <= 26000, qPrintable(u"actions.invoke deadline_ms=%1"_s.arg(actDl)));

    // Part B: Failed connections.open (reopen account mismatch -> stale_connection) fails every queued request
    // immediately with stale_connection rather than timeout.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return client != nullptr; }, 5000));
    client->write("open-wrong\n");
    client->flush();
    QVERIFY(QTest::qWaitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    QVERIFY(!plReply->ok() && !actReply->ok());
    QCOMPARE(plReply->error.code, std::string("stale_connection"));
    QCOMPARE(actReply->error.code, std::string("stale_connection"));

    // Part C: Synchronously rejected connections.open (invalid params -> invalid_connection) fails every queued
    // request immediately with invalid_connection rather than timeout.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return client != nullptr; }, 5000));
    client->write("open-invalid\n");
    client->flush();
    QVERIFY(QTest::qWaitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    QVERIFY(!plReply->ok() && !actReply->ok());
    QCOMPARE(plReply->error.code, std::string("invalid_connection"));
    QCOMPARE(actReply->error.code, std::string("invalid_connection"));

    // Part D (preservation witness): Process exit before connections.open fails every queued request
    // immediately with extension_unavailable.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return client != nullptr; }, 5000));
    client->write("exit\n");
    client->flush();
    QVERIFY(QTest::qWaitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    QVERIFY(!plReply->ok() && !actReply->ok());
    QCOMPARE(plReply->error.code, std::string("extension_unavailable"));
    QCOMPARE(actReply->error.code, std::string("extension_unavailable"));

    // Part F: Process replacement via capability reapproval (setEnabled(id, true, false, optionalGrants))
    // while requests are queued before connections.open fails every queued request immediately with
    // extension_unavailable rather than stranding them after generation increments.
    resetColdStart();
    plReply.reset();
    actReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return client != nullptr; }, 5000));
    const int preReapproveLaunch = readRawFile(QDir(fx.stateDir(id)).filePath(u"launch"_s)).trimmed().toInt();
    QVERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    QVERIFY(QTest::qWaitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    QVERIFY(!plReply->ok() && !actReply->ok());
    QCOMPARE(plReply->error.code, std::string("extension_unavailable"));
    QCOMPARE(actReply->error.code, std::string("extension_unavailable"));
    for (const auto &obj : readJsonl(QDir(fx.stateDir(id)).filePath(u"deadlines.jsonl"_s))) {
        QVERIFY(obj.value(u"launch"_s).toInt() != preReapproveLaunch);
    }

    // Subsequent cold-start request after reapproval succeeds cleanly.
    const int beforeReapproveOpen = gateConnections;
    plReply.reset();
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return gateConnections > beforeReapproveOpen && client != nullptr; }, 5000));
    client->write("open\n");
    client->flush();
    QVERIFY(QTest::qWaitFor([&] { return plReply.has_value(); }, 5000));
    QVERIFY2(plReply->ok(), plReply->error.code.c_str());

    // Part G: Sibling process replacement via approveUpdate (with session migration) while requests
    // are queued before connections.open fails every queued request immediately with extension_unavailable.
    client = nullptr;
    QVERIFY(fx.host->setEnabled(idStd, false));
    QVERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    QVERIFY(!fx.activeConnection(id).has_value());
    plReply.reset();
    actReply.reset();
    const int beforeUpdateGate = gateConnections;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return gateConnections > beforeUpdateGate && client != nullptr; }, 5000));
    const int preUpdateLaunch = readRawFile(QDir(fx.stateDir(id)).filePath(u"launch"_s)).trimmed().toInt();

    QJsonObject updatedManifest = manifest;
    updatedManifest.insert(u"version"_s, u"1.1"_s);
    updatedManifest.insert(u"args"_s, QJsonArray{QString::number(gate.serverPort()), u"1.1"_s});
    writeManifest(updatedManifest);

    std::optional<bool> updateOk;
    std::string updateErr;
    const int beforeMigratedStart = gateConnections;
    fx.host->approveUpdate(idStd, {"radio"}, [&](bool ok, std::string err) {
        updateOk = ok;
        updateErr = std::move(err);
    });
    QVERIFY(QTest::qWaitFor([&] { return updateOk.has_value() && plReply.has_value() && actReply.has_value(); }, 5000));
    QVERIFY2(*updateOk, updateErr.c_str());
    QVERIFY(!plReply->ok() && !actReply->ok());
    QCOMPARE(plReply->error.code, std::string("extension_unavailable"));
    QCOMPARE(actReply->error.code, std::string("extension_unavailable"));
    for (const auto &obj : readJsonl(QDir(fx.stateDir(id)).filePath(u"deadlines.jsonl"_s))) {
        QVERIFY(obj.value(u"launch"_s).toInt() != preUpdateLaunch);
    }
    // Let the migrated launch open so the saved connection is ready for Part H.
    QVERIFY(QTest::qWaitFor([&] { return gateConnections > beforeMigratedStart && client != nullptr; }, 5000));
    client->write("open\n");
    client->flush();
    QVERIFY(QTest::qWaitFor([&] { return fx.activeConnection(id).has_value(); }, 5000));

    // Part H: Removing the saved connection while requests are queued before connections.open fails
    // every queued request immediately with stale_connection and never dispatches them.
    client = nullptr;
    QVERIFY(fx.host->setEnabled(idStd, false));
    QVERIFY(fx.host->setEnabled(idStd, true, false, {"radio"}));
    QVERIFY(!fx.activeConnection(id).has_value());
    std::optional<ExtensionConnectionRef> savedRef;
    for (const auto &c : fx.status(id)->connections) {
        if (!c.retired) { savedRef = c.ref; break; }
    }
    QVERIFY(savedRef.has_value());

    plReply.reset();
    actReply.reset();
    const int beforeRemoveGate = gateConnections;
    fx.host->readExtensionPlaylist(idStd, "pl-1", {}, [&](auto r) { plReply = std::move(r); });
    fx.host->invokeAction(idStd, "ping", {}, [&](auto r) { actReply = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return gateConnections > beforeRemoveGate && client != nullptr; }, 5000));
    const int preRemoveLaunch = readRawFile(QDir(fx.stateDir(id)).filePath(u"launch"_s)).trimmed().toInt();

    const auto removeRes = toQObj(fx.host->handleIpc("extensions-remove-connection", muzaiten::native::Json{
        {"id", idStd},
        {"connection", savedRef->id},
        {"generation", static_cast<int64_t>(savedRef->generation)},
    }));
    QVERIFY2(removeRes.value(u"ok"_s).toBool(), qPrintable(removeRes.value(u"error"_s).toString()));
    QVERIFY(QTest::qWaitFor([&] { return plReply.has_value() && actReply.has_value(); }, 5000));
    QVERIFY(!plReply->ok() && !actReply->ok());
    QCOMPARE(plReply->error.code, std::string("stale_connection"));
    QCOMPARE(actReply->error.code, std::string("stale_connection"));
    client->write("open\n");
    client->flush();
    QVERIFY(QTest::qWaitFor([&] { return !fx.activeConnection(id).has_value(); }, 5000));
    for (const auto &obj : readJsonl(QDir(fx.stateDir(id)).filePath(u"deadlines.jsonl"_s))) {
        QVERIFY(obj.value(u"launch"_s).toInt() != preRemoveLaunch);
    }

    QVERIFY(fx.close());

    // Part E: Request already expired when flushPendingScoped runs (before maintenance tick fires)
    // must fail with "timeout" without ever being dispatched to the helper.
    {
        HostFixture fxFlush;
        QVERIFY(fxFlush.dir.isValid());
        qint64 flushNowMs = 5'000'000;
        fxFlush.timing.maintenanceMs = 60000;
        fxFlush.timing.monotonicClock = [&] { return flushNowMs; };

        const QString flushId = u"example.coldflush"_s;
        const std::string flushIdStd = flushId.toStdString();
        const QString flushExe = fxFlush.dir.filePath(u"bin/cold_flush.py"_s);
        QByteArray flushScript = script;
        flushScript.replace("example.colddeadlines", "example.coldflush");
        QFile fpy(flushExe);
        QVERIFY(fpy.open(QIODevice::WriteOnly));
        QCOMPARE(fpy.write(flushScript), flushScript.size());
        fpy.close();
        QVERIFY(QFile::setPermissions(flushExe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        QJsonObject fman = manifest;
        fman.insert(u"id"_s, flushId);
        fman.insert(u"executable"_s, flushExe);
        QFile fmf(QDir(QString::fromStdString(fxFlush.paths.manifestDirs.front())).filePath(flushId + u".extension.json"_s));
        QVERIFY(fmf.open(QIODevice::WriteOnly));
        const auto fbytes = QJsonDocument(fman).toJson(QJsonDocument::Compact);
        QCOMPARE(fmf.write(fbytes), fbytes.size());
        fmf.close();

        QVERIFY(fxFlush.start());
        QVERIFY(fxFlush.host->setEnabled(flushIdStd, true));
        QVERIFY(muzaiten::jsonqt::boolField(
            fxFlush.host->handleIpc("extensions-connect", muzaiten::native::Json{{"id", flushIdStd}}), "ok"));
        QVERIFY(QTest::qWaitFor([&] { return fxFlush.activeConnection(flushId).has_value(); }, 5000));

        client = nullptr;
        QVERIFY(fxFlush.host->setEnabled(flushIdStd, false));
        QVERIFY(fxFlush.host->setEnabled(flushIdStd, true));
        QVERIFY(!fxFlush.activeConnection(flushId).has_value());

        std::optional<Async::Result<PlayableSource>> staleMedia;
        std::optional<Async::Result<ActionResult>> liveAction;
        fxFlush.host->resolver().resolve(makeExtTrack(flushId, u"t-stale"_s, u"Stale"_s), ResolvePurpose::Play,
            QualityPolicy{}, [&](auto r) { staleMedia = std::move(r); });
        QVERIFY(QTest::qWaitFor([&] { return client != nullptr; }, 5000));

        flushNowMs += 9000; // Past media.resolve's 8s deadline, while maintenance timer is 60s away.
        fxFlush.host->invokeAction(flushIdStd, "ping", {}, [&](auto r) { liveAction = std::move(r); });
        QVERIFY(!staleMedia.has_value());
        client->write("open\n");
        client->flush();
        QVERIFY(QTest::qWaitFor([&] { return staleMedia.has_value() && liveAction.has_value(); }, 5000));
        QVERIFY(!staleMedia->ok());
        QCOMPARE(staleMedia->error.code, std::string("timeout"));
        QVERIFY2(liveAction->ok(), liveAction->error.code.c_str());

        QHash<QString, qint64> flushSeen;
        for (const auto &obj : readJsonl(QDir(fxFlush.stateDir(flushId)).filePath(u"deadlines.jsonl"_s))) {
            if (obj.value(u"launch"_s).toInt() != 2) continue;
            flushSeen.insert(obj.value(u"method"_s).toString(), obj.value(u"deadline_ms"_s).toInteger());
        }
        QVERIFY(!flushSeen.contains(u"media.resolve"_s));
        QVERIFY(flushSeen.contains(u"actions.invoke"_s));
        QVERIFY(fxFlush.close());
    }
}

void ExtensionLeasesReportingTest::mediaResolveParsesProvisionalArtworkFlag()
{
    Track track = makeExtTrack(u"example.art"_s, u"fixture-song"_s);
    track.queueOccurrenceId = "art-occurrence";
    const auto expiry = QDateTime::currentMSecsSinceEpoch() + 600000;
    const QJsonObject handle{{u"url"_s, u"http://127.0.0.1/stream"_s},
                             {u"expires_at_ms"_s, expiry}, {u"report_context"_s, QJsonObject{}}};
    QJsonObject replyArtwork;
    ExtensionMediaHooks hooks;
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        done({1, 0, Async::Status::Ok, fromQObj(QJsonObject{{u"handle"_s, handle}, {u"artwork"_s, replyArtwork}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const auto resolveOnce = [&] {
        Async::Result<PlayableSource> result;
        resolver.resolve(track, ResolvePurpose::Play, QualityPolicy{}, [&](auto value) { result = std::move(value); });
        return result;
    };

    // 1. Provisional flag true propagates onto MediaArtworkRef.
    replyArtwork = QJsonObject{{u"ref"_s, u"art-hqdefault"_s}, {u"provisional"_s, true}};
    auto result = resolveOnce();
    QVERIFY(result.ok());
    QCOMPARE(result.value->artwork.ref, std::string("art-hqdefault"));
    QCOMPARE(result.value->artwork.provisional, true);

    // 2. Omitted provisional flag defaults to false.
    replyArtwork = QJsonObject{{u"ref"_s, u"art-real-lh3"_s}};
    result = resolveOnce();
    QVERIFY(result.ok());
    QCOMPARE(result.value->artwork.ref, u"art-real-lh3"_s);
    QCOMPARE(result.value->artwork.provisional, false);

    // 3. Explicit non-bool provisional value is rejected with invalid_media_handle.
    replyArtwork = QJsonObject{{u"ref"_s, u"art-bad-prov"_s}, {u"provisional"_s, u"yes"_s}};
    result = resolveOnce();
    QVERIFY(!result.ok());
    QCOMPARE(result.error.code, u"invalid_media_handle"_s);
}

// Claim: an armed gapless successor delivers a durable `started` event marked
// `prospective: true` with `gapless_from`, persists that marker in the outbox,
// omits `prospective` on non-prospective starts and `ended` events (including
// crash-recovered `ended`), and settles a disarmed successor with
// `ended(replaced)` at zero audible time.
void ExtensionLeasesReportingTest::prospectiveGaplessStartWireMarkerAndSettlement()
{
    const QString id = u"example.prospective"_s;
    const QJsonObject capacity{
        {u"peak_live_leases"_s, 3},
        {u"concurrent_reads"_s, 2},
        {u"min_speculative_resolve_interval_ms"_s, 0},
        {u"max_prefetch_depth"_s, 1},
    };
    HostFixture fx;
    QVERIFY(fx.dir.isValid());
    QVERIFY(fx.addE1b(id, {}, {u"actions"_s, u"media.resolve"_s, u"playback.report"_s},
                      {u"connections"_s, u"lease"_s}, u"acct-1"_s, capacity));
    QVERIFY(fx.start());
    QVERIFY(fx.enableAndConnect(id, {u"connections"_s, u"lease"_s}));

    const QString eventsPath = QDir(fx.stateDir(id)).filePath(u"events.jsonl"_s);
    const auto deliveredData = [&]() -> QVector<QJsonObject> {
        QVector<QJsonObject> out;
        for (const auto &row : readJsonl(eventsPath))
            out.append(row.value(u"data"_s).toObject());
        return out;
    };
    const auto findEvent = [](const QVector<QJsonObject> &events, const QString &item, const QString &kind) -> std::optional<QJsonObject> {
        for (const auto &ev : events) {
            if (ev.value(u"item"_s).toString() == item && ev.value(u"kind"_s).toString() == kind)
                return ev;
        }
        return std::nullopt;
    };

    auto *backend = new FakeBackend();
    backend->allowServiceHandoff = true;
    PlayerCore player(backend);
    player.setMediaResolver(&fx.host->resolver());
    const auto clearResolver = qScopeGuard([&] { player.setMediaResolver(nullptr); });
    player.playbackSessionEvent.connect([host = fx.host.get()](const PlaybackSessionEvent &ev) { host->recordSessionEvent(ev); });

    player.resetQueue({
        makeExtTrack(id, u"item-1"_s, u"Track 1"_s),
        makeExtTrack(id, u"item-2"_s, u"Track 2"_s),
        makeExtTrack(id, u"item-3"_s, u"Track 3"_s),
    });
    player.playAt(0);
    QVERIFY(QTest::qWaitFor([&] { return backend->state() == PlaybackBackend::State::Playing; }, 5000));
    backend->triggerFirstAudio();

    // 1. Ordinary non-prospective start delivers `started` without `prospective`.
    QVERIFY(QTest::qWaitFor([&] { return findEvent(deliveredData(), u"item-1"_s, u"started"_s).has_value(); }, 5000));
    const QJsonObject start1 = *findEvent(deliveredData(), u"item-1"_s, u"started"_s);
    const QString session1 = start1.value(u"session"_s).toString();
    QVERIFY(!session1.isEmpty());
    QVERIFY2(!start1.contains(u"prospective"_s), "Non-prospective started event must omit prospective");
    QVERIFY(!start1.contains(u"gapless_from"_s));

    // 2. Advancing near end of Track 1 arms Track 2 and commits + delivers a prospective start.
    QVERIFY(QTest::qWaitFor([&] { return !backend->m_preparedOpeningKey.isEmpty(); }, 5000));
    backend->advancePosition(175000);
    QVERIFY(QTest::qWaitFor([&] {
        return backend->m_handoffArmed && findEvent(deliveredData(), u"item-2"_s, u"started"_s).has_value();
    }, 5000));

    const QJsonObject start2 = *findEvent(deliveredData(), u"item-2"_s, u"started"_s);
    const QString session2 = start2.value(u"session"_s).toString();
    QVERIFY(!session2.isEmpty());
    QVERIFY(session2 != session1);
    QCOMPARE(start2.value(u"gapless_from"_s).toString(), session1);
    QVERIFY2(start2.value(u"prospective"_s).isBool() && start2.value(u"prospective"_s).toBool(),
             "Armed gapless successor started event must carry prospective: true");
    QCOMPARE(start2.value(u"audible_ms"_s).toInteger(), qint64(0));
    QCOMPARE(start2.value(u"position_ms"_s).toInteger(), qint64(0));

    // Verify persisted outbox payload retains prospective: true across storage.
    const auto persisted = fx.outboxEvents(id);
    const auto persistedStart2 = findEvent(persisted, u"item-2"_s, u"started"_s);
    QVERIFY(persistedStart2.has_value());
    QVERIFY(persistedStart2->value(u"prospective"_s).isBool() && persistedStart2->value(u"prospective"_s).toBool());

    // 3. Disarming the armed successor settles it with ended(replaced) and zero audible time.
    player.removeRows({1});
    QVERIFY(!backend->m_handoffArmed);
    QVERIFY(QTest::qWaitFor([&] {
        return findEvent(deliveredData(), u"item-2"_s, u"ended"_s).has_value();
    }, 5000));
    const QJsonObject end2 = *findEvent(deliveredData(), u"item-2"_s, u"ended"_s);
    QCOMPARE(end2.value(u"session"_s).toString(), session2);
    QCOMPARE(end2.value(u"reason"_s).toString(), u"replaced"_s);
    QCOMPARE(end2.value(u"audible_ms"_s).toInteger(), qint64(0));
    QCOMPARE(end2.value(u"position_ms"_s).toInteger(), qint64(0));
    QVERIFY2(!end2.contains(u"prospective"_s), "ended(replaced) must omit prospective");

    // 4. Arming Track 3 and completing the natural gapless handoff ends Track 1 naturally
    //    and confirms Track 3 without emitting a duplicate started event.
    QVERIFY(QTest::qWaitFor([&] { return !backend->m_preparedOpeningKey.isEmpty(); }, 5000));
    backend->advancePosition(176000);
    QVERIFY(QTest::qWaitFor([&] {
        return backend->m_handoffArmed && findEvent(deliveredData(), u"item-3"_s, u"started"_s).has_value();
    }, 5000));
    const QJsonObject start3 = *findEvent(deliveredData(), u"item-3"_s, u"started"_s);
    const QString session3 = start3.value(u"session"_s).toString();
    QCOMPARE(start3.value(u"gapless_from"_s).toString(), session1);
    QVERIFY(start3.value(u"prospective"_s).isBool() && start3.value(u"prospective"_s).toBool());

    backend->triggerGaplessAdvance();
    QVERIFY(QTest::qWaitFor([&] { return findEvent(deliveredData(), u"item-1"_s, u"ended"_s).has_value(); }, 5000));
    const QJsonObject end1 = *findEvent(deliveredData(), u"item-1"_s, u"ended"_s);
    QCOMPARE(end1.value(u"session"_s).toString(), session1);
    QCOMPARE(end1.value(u"reason"_s).toString(), u"natural"_s);
    QVERIFY(!end1.contains(u"prospective"_s));
    QCOMPARE(player.currentPlaybackSessionId(), session3);

    player.stop();
    QVERIFY(QTest::qWaitFor([&] { return findEvent(deliveredData(), u"item-3"_s, u"ended"_s).has_value(); }, 5000));
    const QJsonObject end3 = *findEvent(deliveredData(), u"item-3"_s, u"ended"_s);
    QCOMPARE(end3.value(u"session"_s).toString(), session3);
    QVERIFY(!end3.contains(u"prospective"_s));
    player.setMediaResolver(nullptr);
    QVERIFY(fx.close());

    // 5. Restart recovery on an un-ended prospective start preserves prospective: true on the
    //    persisted started row and omits prospective from the synthesized ended(interrupted) row.
    {
        QTemporaryDir boxDir;
        QVERIFY(boxDir.isValid());
        const std::string dbPath = boxDir.filePath(u"outbox.sqlite"_s).toStdString();
        const std::string idStd = id.toStdString();
        {
            ExtensionOutbox box(dbPath);
            auto initDone = std::make_shared<std::optional<bool>>();
            box.initialize([initDone](bool ok, std::string) { *initDone = ok; });
            QVERIFY(QTest::qWaitFor([initDone] { return initDone->has_value() && **initDone; }, 5000));
            auto appDone = std::make_shared<std::optional<bool>>();
            box.append(idStd, fromQObj(start2), [appDone](bool ok, std::string) { *appDone = ok; });
            QVERIFY(QTest::qWaitFor([appDone] { return appDone->has_value() && **appDone; }, 5000));
            auto shutDone = std::make_shared<bool>(false);
            box.shutdown([shutDone] { *shutDone = true; });
            QVERIFY(QTest::qWaitFor([shutDone] { return *shutDone; }, 5000));
        }
        {
            ExtensionOutbox reopened(dbPath);
            auto initDone = std::make_shared<std::optional<bool>>();
            reopened.initialize([initDone](bool ok, std::string) { *initDone = ok; });
            QVERIFY(QTest::qWaitFor([initDone] { return initDone->has_value() && **initDone; }, 5000));
            auto pending = std::make_shared<std::optional<std::vector<ExtensionOutboxEvent>>>();
            reopened.pending(idStd, 0, 16, [pending](std::vector<ExtensionOutboxEvent> rows, std::string err) {
                if (err.empty()) *pending = std::move(rows);
            });
            QVERIFY(QTest::qWaitFor([pending] { return pending->has_value(); }, 5000));
            QCOMPARE(pending->value().size(), std::size_t{2});
            const QJsonObject persistedStarted = toQObj(pending->value().at(0).data);
            const QJsonObject recoveredEnded = toQObj(pending->value().at(1).data);
            QCOMPARE(persistedStarted.value(u"kind"_s).toString(), u"started"_s);
            QVERIFY(persistedStarted.value(u"prospective"_s).isBool() && persistedStarted.value(u"prospective"_s).toBool());
            QCOMPARE(recoveredEnded.value(u"kind"_s).toString(), u"ended"_s);
            QCOMPARE(recoveredEnded.value(u"reason"_s).toString(), u"interrupted"_s);
            QVERIFY(recoveredEnded.value(u"recovered"_s).toBool());
            QVERIFY2(!recoveredEnded.contains(u"prospective"_s), "Recovered ended event must omit prospective");
            auto shutDone = std::make_shared<bool>(false);
            reopened.shutdown([shutDone] { *shutDone = true; });
            QVERIFY(QTest::qWaitFor([shutDone] { return *shutDone; }, 5000));
        }
    }
}

void ExtensionLeasesReportingTest::armedPreparedHandleRefreshesBeforeExpiryKeepsGapless()
{
    class HandoffBackend final : public PlaybackBackend {
    public:
        HandoffBackend() = default;
        void setProfile(const PlaybackProfile &) override {}
        void setTimingAttempt(std::uint64_t attempt) override { m_timingAttempt = attempt; }
        void play(const std::string &url) override
        {
            noteTransportRequest();
            m_current = QString::fromStdString(url);
            m_hasSource = !url.empty();
            m_position = 0;
            playUrls.append(m_current);
            setState(State::Playing);
            emit positionChanged(0);
        }
        void loadPaused(const std::string &url) override
        {
            noteTransportRequest();
            m_current = QString::fromStdString(url);
            m_hasSource = !url.empty();
            m_position = 0;
            playUrls.append(m_current);
            setState(State::Paused);
        }
        void prepareNext(const std::string &url) override { m_prepared = QString::fromStdString(url); }
        void pause() override { if (m_hasSource) setState(State::Paused); }
        void resume() override { if (m_hasSource) setState(State::Playing); }
        void stop() override
        {
            noteTransportRequest();
            m_hasSource = false;
            m_current.clear();
            m_prepared.clear();
            m_position = 0;
            m_armedGen = 0;
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            discardPreparedServiceOpening();
            setState(State::Stopped);
        }
        void seek(std::int64_t positionMs) override
        {
            noteTransportRequest();
            m_position = std::max<qint64>(0, positionMs);
            emit positionChanged(m_position);
        }
        void setVolume(double) override {}
        State state() const override { return m_state; }
        bool hasSource() const override { return m_hasSource; }
        std::int64_t position() const override { return m_position; }
        std::int64_t duration() const override { return m_duration; }

        bool canArmServiceHandoff() const override { return m_state == State::Playing && !m_boundaryClosed; }
        bool armServiceHandoff(std::uint64_t generation, std::uint64_t) override
        {
            if (m_armedGen != 0 || !canArmServiceHandoff() || m_preparedOpeningUrl.isEmpty()) return false;
            m_armedGen = generation;
            ++armCalls;
            return true;
        }
        void withdrawServiceHandoff() override
        {
            if (m_armedGen != 0) {
                m_armedGen = 0;
                ++withdrawCalls;
            }
        }
        void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool) override
        {
            discardPreparedServiceOpening();
            m_preparedOpeningUrl = QString::fromStdString(url);
            m_preparedOpeningKey = QString::fromStdString(info.openingKey);
            m_preparedReadFinished = info.readFinished;
            emit serviceOpeningReady(info.openingKey);
        }
        bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey = {}) const override
        {
            return !m_preparedOpeningUrl.isEmpty() && QString::fromStdString(url) == m_preparedOpeningUrl
                && (openingKey.empty() || QString::fromStdString(openingKey) == m_preparedOpeningKey);
        }
        void discardPreparedServiceOpening() override
        {
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            if (auto cb = std::exchange(m_preparedReadFinished, {})) cb();
        }
        void purgeServiceOpenings(const std::string &, const std::string &, const std::string &) override
        {
            discardPreparedServiceOpening();
        }

        void advancePosition(qint64 posMs)
        {
            m_position = posMs;
            emit positionChanged(posMs);
        }
        void triggerFirstAudio() { emit firstAudioRendered(std::exchange(m_timingAttempt, 0)); }
        void triggerServiceHandoff()
        {
            QVERIFY(m_armedGen != 0);
            m_armedGen = 0;
            m_current = m_preparedOpeningUrl;
            m_preparedOpeningUrl.clear();
            m_preparedOpeningKey.clear();
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            m_activeReadFinished = std::exchange(m_preparedReadFinished, {});
            m_position = 0;
            emit preparedTrackStarted();
        }
        void triggerNaturalEnd()
        {
            m_boundaryClosed = true;
            if (auto cb = std::exchange(m_activeReadFinished, {})) cb();
            emit finished();
            m_boundaryClosed = false;
        }

        QVector<QString> playUrls;
        QString m_current;
        QString m_prepared;
        QString m_preparedOpeningUrl;
        QString m_preparedOpeningKey;
        std::function<void()> m_preparedReadFinished;
        std::function<void()> m_activeReadFinished;
        State m_state = State::Stopped;
        bool m_hasSource = false;
        bool m_boundaryClosed = false;
        qint64 m_position = 0;
        qint64 m_duration = 180000;
        quint64 m_timingAttempt = 0;
        quint64 m_armedGen = 0;
        int armCalls = 0;
        int withdrawCalls = 0;

    private:
        void setState(State next)
        {
            if (m_state == next) return;
            m_state = next;
            emit stateChanged(next);
        }
    };

    class CapacityGuardResolver final : public MediaResolver {
    public:
        struct PendingResolve {
            Async::RequestId id = 0;
            Track track;
            ResolvePurpose purpose = ResolvePurpose::Play;
            Done done;
        };

        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override
        {
            return resolve(track, purpose, QualityPolicy{}, std::move(done));
        }
        Async::RequestId resolve(const Track &track, ResolvePurpose purpose, const QualityPolicy &, Done done,
                                 std::uint64_t = 0) override
        {
            const Async::RequestId id = ++nextReqId;
            const int projected = liveLeases.size() + pending.size() + 1;
            maxProjectedLeases = std::max(maxProjectedLeases, projected);
            resolvePurposes.append({QString::fromStdString(track.queueOccurrenceId), purpose});
            pending.push_back({id, track, purpose, std::move(done)});
            return id;
        }
        void cancel(Async::RequestId request) override
        {
            pending.erase(std::remove_if(pending.begin(), pending.end(),
                                         [request](const PendingResolve &p) { return p.id == request; }),
                          pending.end());
        }
        bool requiresPlaybackAdmission(const Track &) const override { return true; }
        void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override
        {
            admittedEvents.append(event);
            done(true, {});
        }
        bool sourceIsCurrent(const PlayableSource &source) const override
        {
            return !source.lease.valid() || liveLeases.contains(QString::fromStdString(source.lease.leaseId));
        }
        bool promoteSource(PlayableSource &source) override
        {
            if (!sourceIsCurrent(source)) return false;
            source.lease.speculative = false;
            const QString leaseQ = QString::fromStdString(source.lease.leaseId);
            if (source.lease.valid()) {
                liveLeases[leaseQ].speculative = false;
            }
            for (auto it = liveReads.begin(); it != liveReads.end(); ++it) {
                if (it->leaseId == leaseQ) it->speculative = false;
            }
            return true;
        }
        void releaseLease(const MediaLease &lease) override
        {
            if (!lease.valid()) return;
            const QString leaseQ = QString::fromStdString(lease.leaseId);
            releasedLeases.append(leaseQ);
            liveLeases.remove(leaseQ);
        }
        std::optional<std::uint64_t> beginRead(const PlayableSource &source, bool speculative) override
        {
            if (speculative) {
                if (liveReads.size() >= concurrentReads) return std::nullopt;
                const int specCount = std::ranges::count_if(liveReads, [](const ReadEntry &r) { return r.speculative; });
                if (specCount >= concurrentReads - 1) return std::nullopt;
            }
            const std::uint64_t token = ++nextReadToken;
            liveReads.insert(token, {QString::fromStdString(source.lease.leaseId), speculative});
            maxConcurrentReads = std::max<int>(maxConcurrentReads, liveReads.size());
            return token;
        }
        void endRead(const std::string &, std::uint64_t reservation) override
        {
            liveReads.remove(reservation);
        }

        QString completeNext(const QString &url, qint64 expiresAtMs, const QString &streamTag = {})
        {
            Q_ASSERT(!pending.isEmpty());
            auto req = std::move(pending.front());
            pending.removeFirst();
            const QString leaseId = u"lease-"_s + QString::number(++nextLeaseNum);
            PlayableSource src;
            src.url = url.toStdString();
            src.expiresAtMs = expiresAtMs;
            src.local = false;
            src.extensionId = "example.refresh";
            src.connectionId = "conn-1";
            src.connectionGeneration = 1;
            src.processGeneration = 1;
            src.deliveryKind = "loopback-gateway";
            src.mediaPath = req.track.path;
            src.queueOccurrenceId = req.track.queueOccurrenceId;
            src.reportContext = muzaiten::native::Json{
                {"stream_id", muzaiten::jsonqt::jstr(streamTag.isEmpty() ? leaseId : streamTag)},
            };
            src.lease = {src.extensionId, leaseId.toStdString(), req.track.queueOccurrenceId, src.connectionId, 1, 1, expiresAtMs,
                         req.purpose != ResolvePurpose::Play && req.purpose != ResolvePurpose::Revalidate};
            liveLeases.insert(leaseId, src.lease);
            maxConcurrentLeases = std::max<int>(maxConcurrentLeases, liveLeases.size());
            req.done({req.id, 0, Async::Status::Ok, std::move(src), {}});
            return leaseId;
        }

        void failNext(const QString &code = u"source_unavailable"_s)
        {
            Q_ASSERT(!pending.isEmpty());
            auto req = std::move(pending.front());
            pending.removeFirst();
            req.done({req.id, 0, Async::Status::Failed, {}, {code.toStdString(), "Refresh failed"}});
        }

        struct ReadEntry {
            QString leaseId;
            bool speculative = false;
        };

        int peakLiveLeases = 2;
        int concurrentReads = 2;
        int maxConcurrentLeases = 0;
        int maxProjectedLeases = 0;
        int maxConcurrentReads = 0;
        Async::RequestId nextReqId = 0;
        quint64 nextReadToken = 0;
        int nextLeaseNum = 0;
        QVector<PendingResolve> pending;
        QVector<std::pair<QString, ResolvePurpose>> resolvePurposes;
        QVector<PlaybackSessionEvent> admittedEvents;
        QHash<QString, MediaLease> liveLeases;
        QHash<quint64, ReadEntry> liveReads;
        QStringList releasedLeases;
    };

    // Part 1: Already-armed successor nears expiry before boundary -> refreshes via Revalidate,
    // keeps gapless service handoff (not a fresh start), emits no duplicate prospective started,
    // and never leaks or double-holds a lease beyond peak_live_leases = 2.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        qint64 fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        QVector<PlaybackSessionEvent> sessionEvents;
        player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { sessionEvents.append(ev); });
        const auto detach = qScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack(u"example.refresh"_s, u"track-a"_s, u"Track A"_s),
            makeExtTrack(u"example.refresh"_s, u"track-b"_s, u"Track B"_s),
        });
        const QString occB = QString::fromStdString(player.queue().at(1).queueOccurrenceId);
        player.playAt(0);
        QCOMPARE(resolver.pending.size(), 1);
        const QString leaseA = resolver.completeNext(u"http://127.0.0.1/a"_s, fakeClock + 3'600'000);
        QCOMPARE(backend->state(), PlaybackBackend::State::Playing);
        QCOMPARE(backend->playUrls.size(), 1);
        const QString sessionA = QString::fromStdString(player.currentPlaybackSessionId());
        QVERIFY(!sessionA.isEmpty());

        backend->triggerFirstAudio();
        QCOMPARE(resolver.pending.size(), 1);
        QCOMPARE(resolver.pending.front().purpose, ResolvePurpose::PrepareNext);
        const qint64 initialBExpiry = fakeClock + 225'000;
        const QString leaseB1 = resolver.completeNext(u"http://127.0.0.1/b-v1"_s, initialBExpiry, u"b-v1"_s);
        QVERIFY(!player.hasArmedServiceHandoff());

        // Enter the 8s arming window with enough margin above requiredUntil (210s < 225s) to arm.
        fakeClock += 172'000;
        backend->advancePosition(172'000);
        QVERIFY(player.hasArmedServiceHandoff());
        QCOMPARE(backend->armCalls, 1);
        QCOMPARE(resolver.admittedEvents.size(), 2); // Track A + prospective Track B
        const QString sessionB = QString::fromStdString(resolver.admittedEvents.last().sessionId);
        QCOMPARE(QString::fromStdString(resolver.admittedEvents.last().gaplessFrom), sessionA);

        // Time advances while armed so initialBExpiry is within the refresh lead window of requiredUntil.
        fakeClock += 12'000;
        backend->advancePosition(172'500);
        QCOMPARE(resolver.pending.size(), 1);
        QCOMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        QCOMPARE(resolver.pending.front().track.queueOccurrenceId, occB);
        QVERIFY(resolver.releasedLeases.contains(leaseB1));
        QVERIFY(!resolver.liveLeases.contains(leaseB1));
        QVERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);
        QVERIFY(resolver.maxConcurrentLeases <= resolver.peakLiveLeases);

        const QString refreshedUrl(u"http://127.0.0.1/b-v2"_s);
        const QString leaseB2 = resolver.completeNext(refreshedUrl, fakeClock + 3'600'000, u"b-v2"_s);
        QVERIFY(player.hasArmedServiceHandoff());
        QCOMPARE(backend->armCalls, 2);
        QCOMPARE(backend->m_preparedOpeningUrl, refreshedUrl);
        // Re-arming after refresh must NOT commit a second prospective started or settle the first one.
        QCOMPARE(resolver.admittedEvents.size(), 2);
        QVERIFY(std::ranges::none_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == sessionB && ev.kind == PlaybackSessionEvent::Kind::Ended;
        }));

        // Advance past the old handle's expiry and cross the boundary via gapless service handoff.
        fakeClock = initialBExpiry + 5'000;
        backend->triggerServiceHandoff();
        QCOMPARE(backend->playUrls.size(), 1); // Service handoff, not a fresh play().
        QCOMPARE(player.currentOccurrenceId(), occB);
        QCOMPARE(player.activeSource().url, refreshedUrl);
        QCOMPARE(player.activeSource().lease.leaseId, leaseB2);
        QCOMPARE(player.currentPlaybackSessionId(), sessionB);
        QCOMPARE(resolver.admittedEvents.size(), 2);
        const int startedForB = std::ranges::count_if(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.occurrenceId == occB && ev.kind == PlaybackSessionEvent::Kind::Started;
        });
        QCOMPARE(startedForB, 1);
        QVERIFY(std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == sessionA
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Natural;
        }));

        player.stop();
        QCoreApplication::processEvents();
        QVERIFY(resolver.releasedLeases.contains(leaseA));
        QVERIFY(resolver.releasedLeases.contains(leaseB1));
        QVERIFY(resolver.releasedLeases.contains(leaseB2));
        QVERIFY(resolver.liveLeases.isEmpty());
        QVERIFY(resolver.liveReads.isEmpty());
        QVERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);
        QVERIFY(resolver.maxConcurrentReads <= resolver.concurrentReads);
    }

    // Part 2: Unarmed prepared successor whose handle expires before the arming window
    // is refreshed ahead of the boundary and still completes as a gapless service handoff.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        qint64 fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        const auto detach = qScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack(u"example.refresh"_s, u"long-a"_s, u"Long A"_s),
            makeExtTrack(u"example.refresh"_s, u"short-b"_s, u"Short B"_s),
        });
        const QString occB = QString::fromStdString(player.queue().at(1).queueOccurrenceId);
        player.playAt(0);
        const QString leaseA = resolver.completeNext(u"http://127.0.0.1/long-a"_s, fakeClock + 3'600'000);
        backend->triggerFirstAudio();
        const QString leaseB1 = resolver.completeNext(u"http://127.0.0.1/short-b-v1"_s, fakeClock + 60'000);

        // Approaching the boundary well after leaseB1 expired: proactively refreshes before arming.
        fakeClock += 165'000;
        backend->advancePosition(165'000);
        QCOMPARE(resolver.pending.size(), 1);
        QCOMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        QVERIFY(resolver.releasedLeases.contains(leaseB1));
        QVERIFY(resolver.maxProjectedLeases <= resolver.peakLiveLeases);

        const QString refreshedUrl(u"http://127.0.0.1/short-b-v2"_s);
        const QString leaseB2 = resolver.completeNext(refreshedUrl, fakeClock + 3'600'000);

        fakeClock += 8'000;
        backend->advancePosition(173'000);
        QVERIFY(player.hasArmedServiceHandoff());
        QCOMPARE(resolver.admittedEvents.size(), 2);

        backend->triggerServiceHandoff();
        QCOMPARE(backend->playUrls.size(), 1);
        QCOMPARE(player.currentOccurrenceId(), occB);
        QCOMPARE(player.activeSource().url, refreshedUrl);
        QCOMPARE(player.activeSource().lease.leaseId, leaseB2);

        player.stop();
        QCoreApplication::processEvents();
        QVERIFY(resolver.releasedLeases.contains(leaseA));
        QVERIFY(resolver.releasedLeases.contains(leaseB1));
        QVERIFY(resolver.releasedLeases.contains(leaseB2));
        QVERIFY(resolver.liveLeases.isEmpty());
        QVERIFY(resolver.liveReads.isEmpty());
    }

    // Part 3: Failed pre-expiry refresh settles the unused prospective started cleanly
    // and leaves today's fresh boundary Revalidate fallback intact.
    {
        auto *backend = new HandoffBackend();
        PlayerCore player(backend);
        CapacityGuardResolver resolver;
        qint64 fakeClock = 1'700'000'000'000LL;
        player.setClock([&] { return fakeClock; });
        player.setSessionClock([&] { return fakeClock; }, [&] { return fakeClock; });
        player.setMediaResolver(&resolver);
        QVector<PlaybackSessionEvent> sessionEvents;
        player.playbackSessionEvent.connect([&](const PlaybackSessionEvent &ev) { sessionEvents.append(ev); });
        const auto detach = qScopeGuard([&] { player.setMediaResolver(nullptr); });

        player.resetQueue({
            makeExtTrack(u"example.refresh"_s, u"fail-a"_s, u"Fail A"_s),
            makeExtTrack(u"example.refresh"_s, u"fail-b"_s, u"Fail B"_s),
        });
        const QString occB = QString::fromStdString(player.queue().at(1).queueOccurrenceId);
        player.playAt(0);
        const QString leaseA = resolver.completeNext(u"http://127.0.0.1/fail-a"_s, fakeClock + 3'600'000);
        backend->triggerFirstAudio();
        const QString leaseB1 = resolver.completeNext(u"http://127.0.0.1/fail-b-v1"_s, fakeClock + 225'000);

        fakeClock += 172'000;
        backend->advancePosition(172'000);
        QVERIFY(player.hasArmedServiceHandoff());
        const QString abandonedSessionB = QString::fromStdString(resolver.admittedEvents.last().sessionId);

        fakeClock += 12'000;
        backend->advancePosition(172'500);
        QCOMPARE(resolver.pending.size(), 1);
        QCOMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        resolver.failNext(u"source_unavailable"_s);
        QVERIFY(!player.hasArmedServiceHandoff());
        QVERIFY(std::ranges::any_of(sessionEvents, [&](const PlaybackSessionEvent &ev) {
            return ev.sessionId == abandonedSessionB
                && ev.kind == PlaybackSessionEvent::Kind::Ended
                && ev.endReason == PlaybackSessionEvent::EndReason::Replaced
                && ev.audibleMs == 0 && ev.positionMs == 0;
        }));

        // Subsequent position updates must not spin-retry a failed refresh.
        backend->advancePosition(173'000);
        QVERIFY(resolver.pending.isEmpty());

        // At natural end, today's fallback resolves Track B fresh with ResolvePurpose::Revalidate.
        backend->triggerNaturalEnd();
        QCOMPARE(resolver.pending.size(), 1);
        QCOMPARE(resolver.pending.front().purpose, ResolvePurpose::Revalidate);
        QCOMPARE(resolver.pending.front().track.queueOccurrenceId, occB);
        const QString leaseB2 = resolver.completeNext(u"http://127.0.0.1/fail-b-fallback"_s, fakeClock + 3'600'000);
        QCOMPARE(backend->playUrls.size(), 2);
        QCOMPARE(player.currentOccurrenceId(), occB);
        QCOMPARE(player.activeSource().lease.leaseId, leaseB2);

        player.stop();
        QCoreApplication::processEvents();
        QVERIFY(resolver.releasedLeases.contains(leaseA));
        QVERIFY(resolver.releasedLeases.contains(leaseB1));
        QVERIFY(resolver.releasedLeases.contains(leaseB2));
        QVERIFY(resolver.liveLeases.isEmpty());
        QVERIFY(resolver.liveReads.isEmpty());
    }
}

void ExtensionLeasesReportingTest::mediaResolverConfinesLocalFileUrls()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString allowedDir = dir.filePath(u"allowed"_s);
    const QString outsideDir = dir.filePath(u"outside"_s);
    QVERIFY(QDir().mkpath(allowedDir));
    QVERIFY(QDir().mkpath(outsideDir));
    const QString insideFile = QDir(allowedDir).filePath(u"track.wav"_s);
    const QString outsideFile = QDir(outsideDir).filePath(u"secret.wav"_s);
    const QString escapeLink = QDir(allowedDir).filePath(u"escape.wav"_s);
    for (const QString &p : {insideFile, outsideFile}) {
        QFile f(p);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write("RIFF", 4), 4);
    }
    QVERIFY(QFile::link(outsideFile, escapeLink));

    const auto expiry = QDateTime::currentMSecsSinceEpoch() + 600000;
    QString returnedUrl;
    ExtensionMediaHooks hooks;
    hooks.allowedLocalRoots = [&](const std::string &) { return std::vector<std::string>{allowedDir.toStdString()}; };
    hooks.request = [&](std::string, std::string, muzaiten::native::Json, auto done, std::uint64_t) {
        const QJsonObject handle{{u"url"_s, returnedUrl},
                                 {u"expires_at_ms"_s, expiry},
                                 {u"report_context"_s, QJsonObject{}}};
        done({1, 0, Async::Status::Ok, fromQObj(QJsonObject{{u"handle"_s, handle}}), {}});
        return 1;
    };
    ExtensionMediaResolver resolver(std::move(hooks));
    const Track track = makeExtTrack(u"example.local"_s, u"song-1"_s);
    const auto resolveUrl = [&](const QString &urlText) {
        returnedUrl = urlText;
        Async::Result<PlayableSource> res;
        resolver.resolve(track, ResolvePurpose::Play, QualityPolicy{}, [&](auto r) { res = std::move(r); });
        return res;
    };

    // Regular file inside allowedLocalRoots succeeds.
    QVERIFY(resolveUrl(QUrl::fromLocalFile(insideFile).toString()).ok());
    // File outside allowedLocalRoots is rejected.
    QCOMPARE(resolveUrl(QUrl::fromLocalFile(outsideFile).toString()).error.code, std::string("invalid_media_handle"));
    // Symlink inside allowedLocalRoots pointing outside is rejected.
    QCOMPARE(resolveUrl(QUrl::fromLocalFile(escapeLink).toString()).error.code, std::string("invalid_media_handle"));
    // Special device file /dev/zero is rejected.
    QCOMPARE(resolveUrl(u"file:///dev/zero"_s).error.code, std::string("invalid_media_handle"));
}

QTEST_MAIN(ExtensionLeasesReportingTest)
#include "test_extension_leases_reporting.moc"
