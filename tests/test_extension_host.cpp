#include "core/MediaRef.h"
#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "extensions/ExtensionHost.h"
#include "player/PlaybackSessionEvent.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <QVariant>
#include <chrono>
#include <memory>
#include <optional>

namespace {
QString fixturePath()
{
    const QString override = qEnvironmentVariable("MUZAITEN_EXTENSION_FIXTURE");
    return override.isEmpty()
        ? QFileInfo(QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("../../tests/fixtures/extension_fixture.py"))).canonicalFilePath()
        : override;
}
struct ActionReplies {
    QVector<Async::Result<ActionResult>> values;
};
class Fixture {
public:
    QTemporaryDir directory;
    ExtensionHost::Paths paths;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;
    Fixture()
    {
        paths.manifestDirs = {directory.filePath(QStringLiteral("manifests"))};
        paths.dataRoot = directory.filePath(QStringLiteral("data"));
        paths.stateRoot = directory.filePath(QStringLiteral("state"));
        paths.cacheRoot = directory.filePath(QStringLiteral("cache"));
        paths.outboxPath = directory.filePath(QStringLiteral("extensions.sqlite"));
        QDir().mkpath(paths.manifestDirs.first());
        QDir().mkpath(directory.filePath(QStringLiteral("bin")));
    }
    ~Fixture()
    {
        close();
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<bool>(false);
            mirror->flush(QCoreApplication::instance(), [flushed](bool) { *flushed = true; });
            if (!QTest::qWaitFor([flushed] { return *flushed; }, 5000))
                QTest::qFail("Extension settings did not flush", __FILE__, __LINE__);
            auto stopped = std::make_shared<bool>(false);
            QObject::connect(mirror.get(), &SettingsMirror::stopped, QCoreApplication::instance(), [stopped] { *stopped = true; });
            mirror->stop();
            if (!QTest::qWaitFor([stopped] { return *stopped; }, 5000))
                QTest::qFail("Extension settings writer did not stop", __FILE__, __LINE__);
        }
    }
    QString executable(const QString &id) const { return directory.filePath(QStringLiteral("bin/") + id + QStringLiteral(".py")); }
    QString extensionState(const QString &id) const { return QDir(paths.stateRoot).filePath(id); }
    bool add(const QString &id, const QString &fault = {})
    {
        if (!QFile::copy(fixturePath(), executable(id))) return false;
        if (!QFile::setPermissions(executable(id), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        QJsonArray arguments{QStringLiteral("--id"), id};
        if (!fault.isEmpty()) { arguments.append(QStringLiteral("--fault")); arguments.append(fault); }
        const QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1}, {QStringLiteral("id"), id},
            {QStringLiteral("name"), QStringLiteral("Offline fixture")}, {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), executable(id)}, {QStringLiteral("args"), arguments},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions"), QStringLiteral("media.resolve"), QStringLiteral("playback.report")}},
            {QStringLiteral("actions"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("fixture")}, {QStringLiteral("label"), QStringLiteral("Fixture")},
                {QStringLiteral("placement"), QStringLiteral("extensions-menu")}, {QStringLiteral("input"), QStringLiteral("none")}}}}};
        QFile file(QDir(paths.manifestDirs.first()).filePath(id + QStringLiteral(".extension.json")));
        if (!file.open(QIODevice::WriteOnly)) return false;
        const auto bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return file.write(bytes) == bytes.size();
    }
    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(directory.filePath(QStringLiteral("settings.sqlite")));
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings);
        return QTest::qWaitFor([this] {
            return host->handleIpc(QStringLiteral("extensions-status"), {}).value(QStringLiteral("storage_ready")).toBool();
        }, 5000);
    }
    bool close()
    {
        if (!host) return true;
        auto closed = std::make_shared<bool>(false);
        host->shutdown(std::chrono::milliseconds(2000), [closed](bool) { *closed = true; });
        const bool completed = QTest::qWaitFor([closed] { return *closed; }, 5000);
        host.reset();
        return completed;
    }
    std::optional<ExtensionStatus> status(const QString &id) const
    {
        for (const auto &value : host->extensions()) if (value.id == id) return value;
        return std::nullopt;
    }
    bool retained(const QString &id, qint64 expected) const
    {
        const auto value = status(id);
        return value && value->outboxBacklog == expected && (expected == 0 || value->oldestUnackedMs > 0);
    }
    std::shared_ptr<ActionReplies> invoke(const QString &id, const QJsonObject &input = {})
    {
        auto replies = std::make_shared<ActionReplies>();
        host->invokeAction(id, QStringLiteral("fixture"), input, [replies](Async::Result<ActionResult> result) {
            replies->values.append(std::move(result));
        });
        return replies;
    }
    void session(const QString &id)
    {
        PlaybackSessionEvent event;
        event.sessionId = id + QStringLiteral(".session");
        event.trackPath = MediaRef{id, QStringLiteral("fixture")}.toUri();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Started;
        event.atMs = QDateTime::currentMSecsSinceEpoch();
        event.reportContext = {{QStringLiteral("stream_id"), QStringLiteral("offline")}};
        host->recordSessionEvent(event);
        event.eventSeq = 2;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Natural;
        ++event.atMs;
        event.audibleMs = 100;
        host->recordSessionEvent(event);
    }
    qint64 acceptedRows(const QString &id, bool receipts = false) const
    {
        const QString path = QDir(extensionState(id)).filePath(QStringLiteral("accepted.sqlite"));
        if (!QFileInfo::exists(path)) return -1;
        const QString connection = QUuid::createUuid().toString(QUuid::Id128);
        qint64 count = -1;
        {
            auto db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
            db.setDatabaseName(path);
            db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=100"));
            if (db.open()) {
                QSqlQuery query(db);
                if (query.exec(receipts ? QStringLiteral("SELECT COUNT(*) FROM receipts") : QStringLiteral("SELECT COUNT(*) FROM accepted")) && query.next())
                    count = query.value(0).toLongLong();
            }
            db.close();
        }
        QSqlDatabase::removeDatabase(connection);
        return count;
    }
};
}

class ExtensionHostTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void disabledIntrospectionDoesNotStartCode();
    void changedExecutableRequiresApprovalBeforeAction();
    void disableRequiresAcknowledgementAndRestartRetainsReports();
    void foreignAckBelowCommittedOwnSequenceIsRejected();
    void shutdownBudgetReportsUnclean();
};

void ExtensionHostTest::initTestCase()
{
    QVERIFY2(QFileInfo(fixturePath()).isExecutable(), qPrintable(fixturePath()));
}

// Claim: discovery and read-only status leave default-disabled code unstarted.
// Rejects spawning a helper during introspection or a refused disabled action.
void ExtensionHostTest::disabledIntrospectionDoesNotStartCode()
{
    Fixture fixture;
    const QString id = QStringLiteral("example.fixture");
    QVERIFY(fixture.directory.isValid());
    QVERIFY(fixture.add(id));
    QVERIFY(fixture.start());
    const auto status = fixture.status(id);
    QVERIFY(status.has_value());
    QCOMPARE(status->state, ExtensionStatus::State::Disabled);
    const auto listed = fixture.host->handleIpc(QStringLiteral("extensions-list"), {});
    QVERIFY(listed.value(QStringLiteral("ok")).toBool());
    QCOMPARE(listed.value(QStringLiteral("extensions")).toArray().size(), 1);
    const auto rejected = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return rejected->values.size() == 1; }, 5000));
    QCOMPARE(rejected->values.first().status, Async::Status::Failed);
    QVERIFY(!QFileInfo::exists(fixture.extensionState(id)));
    QVERIFY(!QFileInfo::exists(QDir(fixture.paths.dataRoot).filePath(id + QStringLiteral("/fixture.wav"))));
}

// Claim: changing approved executable bytes prevents startup until reapproval.
// Rejects running changed code under the old pin; also exercises action items
// becoming stable extension identities after explicit reapproval.
void ExtensionHostTest::changedExecutableRequiresApprovalBeforeAction()
{
    Fixture fixture;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.fixture");
    QVERIFY(fixture.add(id));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id, true));
    {
        QFile executable(fixture.executable(id));
        QVERIFY(executable.open(QIODevice::Append));
        const QByteArray comment("\n# fingerprint change\n");
        QCOMPARE(executable.write(comment), comment.size());
    }
    const auto refused = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return refused->values.size() == 1; }, 5000));
    QVERIFY(!refused->values.first().ok());
    QVERIFY(fixture.status(id).has_value());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::NeedsApproval);
    QVERIFY(!QFileInfo::exists(fixture.extensionState(id)));
    QVERIFY(fixture.host->setEnabled(id, true));
    const auto accepted = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return accepted->values.size() == 1; }, 5000));
    QVERIFY(accepted->values.first().ok());
    QCOMPARE(accepted->values.first().value->kind, QStringLiteral("enqueue"));
    QCOMPARE(accepted->values.first().value->tracks.size(), 1);
    const QString identity = MediaRef{id, QStringLiteral("fixture")}.toUri();
    QCOMPARE(accepted->values.first().value->tracks.first().path, identity);
}

// Claim: a no-ack helper retains reports, disable demands explicit backlog
// acknowledgement, and host restart/re-enable redelivers the same event keys.
// Rejects silent discard, automatic startup while disabled, or fresh keys on
// replay. The fixture's receipts count actual deliveries; accepted stays unique.
void ExtensionHostTest::disableRequiresAcknowledgementAndRestartRetainsReports()
{
    Fixture fixture;
    QVERIFY(fixture.directory.isValid());
    const QString id = QStringLiteral("example.fixture");
    QVERIFY(fixture.add(id, QStringLiteral("no-ack")));
    QVERIFY(fixture.start());
    fixture.session(id);
    QVERIFY(QTest::qWaitFor([&] { return fixture.retained(id, 2); }, 5000));
    QVERIFY(fixture.host->setEnabled(id, true));
    QVERIFY(QTest::qWaitFor([&] { return fixture.acceptedRows(id, true) == 2; }, 5000));
    QCOMPARE(fixture.acceptedRows(id), qint64(2));
    QVERIFY(!fixture.host->setEnabled(id, false));
    QVERIFY(!fixture.host->lastError().isEmpty());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Ready);
    QVERIFY(fixture.host->setEnabled(id, false, true));
    QVERIFY(fixture.close());
    QVERIFY(fixture.start());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Disabled);
    QVERIFY(fixture.retained(id, 2));
    QCOMPARE(fixture.acceptedRows(id, true), qint64(2));
    QVERIFY(fixture.host->setEnabled(id, true));
    QVERIFY(QTest::qWaitFor([&] { return fixture.acceptedRows(id, true) == 4; }, 5000));
    QCOMPARE(fixture.acceptedRows(id), qint64(2));
    QVERIFY(fixture.retained(id, 2));
}

// Claim: after B commits its own higher sequence, B still cannot acknowledge
// A's lower sequence as a duplicate. Rejects checking only seq <= lastAck or a
// global delivered high-water mark instead of extension-specific delivery.
void ExtensionHostTest::foreignAckBelowCommittedOwnSequenceIsRejected()
{
    Fixture fixture;
    QVERIFY(fixture.directory.isValid());
    const QString a = QStringLiteral("example.a");
    const QString b = QStringLiteral("example.b");
    QVERIFY(fixture.add(a));
    QVERIFY(fixture.add(b, QStringLiteral("foreign-ack-on-action")));
    QVERIFY(fixture.start());
    fixture.session(a);
    fixture.session(b);
    QVERIFY(QTest::qWaitFor([&] { return fixture.retained(a, 2) && fixture.retained(b, 2); }, 5000));
    QVERIFY(fixture.host->setEnabled(b, true));
    QVERIFY(QTest::qWaitFor([&] {
        return fixture.retained(b, 0) && fixture.acceptedRows(b) == 2;
    }, 5000));
    const auto invocation = fixture.invoke(b, {{QStringLiteral("ack_sequence"), 1}});
    QVERIFY(QTest::qWaitFor([&] {
        const auto value = fixture.status(b);
        return value && value->state == ExtensionStatus::State::Refused;
    }, 5000));
    QCOMPARE(fixture.status(b)->lastError, QStringLiteral("extension_invalid_ack"));
    QVERIFY(fixture.retained(a, 2));
    QVERIFY(fixture.retained(b, 0));
    QVERIFY(QTest::qWaitFor([&] { return invocation->values.size() == 1; }, 5000));
    QVERIFY(!invocation->values.first().ok());
}

// Claim: a shutdown that cannot finish inside its budget reports unclean.
// Rejects a completion that always reports success.
void ExtensionHostTest::shutdownBudgetReportsUnclean()
{
    Fixture fixture;
    QVERIFY(fixture.directory.isValid());
    QVERIFY(fixture.start());
    auto clean = std::make_shared<std::optional<bool>>();
    fixture.host->shutdown(std::chrono::milliseconds(0), [clean](bool result) { *clean = result; });
    QVERIFY(QTest::qWaitFor([&] { return clean->has_value(); }, 5000));
    QCOMPARE(*clean, false);
}

QTEST_GUILESS_MAIN(ExtensionHostTest)
#include "test_extension_host.moc"
