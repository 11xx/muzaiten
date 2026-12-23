#include "TestJsonQt.h"
#include "core/MediaRef.h"
#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "TestSqlUtilQt.h"
#include "extensions/ExtensionArtworkWorker.h"
#include "extensions/ExtensionHost.h"
#include "extensions/ExtensionCatalogueWire.h"
#include "extensions/ExtensionManifest.h"
#include "extensions/ExtensionProcess.h"
#include "extensions/ExtensionSecrets.h"
#include "extensions/ExtensionSettings.h"
#include "player/PlaybackSessionEvent.h"
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <utime.h>
#endif

#include <QCoreApplication>
#include <QDateTime>
#include <QDeadlineTimer>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>
#include <QVariant>
#include <algorithm>
#include <chrono>
#include <memory>
#include <optional>

namespace {
bool vecContains(const std::vector<std::string> &v, std::string_view needle)
{
    return std::ranges::find(v, needle) != v.end();
}
QJsonObject toQObj(const muzaiten::native::Json &j)
{
    return QJsonDocument::fromJson(muzaiten::jsonqt::toJsonBytes(j)).object();
}
muzaiten::native::Json fromQObj(const QJsonObject &o)
{
    return muzaiten::jsonqt::parseJsonObject(QJsonDocument(o).toJson(QJsonDocument::Compact))
        .value_or(muzaiten::native::Json::object());
}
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
    ExtensionHost::Timing timing;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ExtensionHost> host;
    Fixture()
    {
        paths.manifestDirs = {directory.filePath(QStringLiteral("manifests")).toStdString()};
        paths.dataRoot = directory.filePath(QStringLiteral("data")).toStdString();
        paths.stateRoot = directory.filePath(QStringLiteral("state")).toStdString();
        paths.cacheRoot = directory.filePath(QStringLiteral("cache")).toStdString();
        paths.outboxPath = directory.filePath(QStringLiteral("extensions.sqlite")).toStdString();
        QDir().mkpath(QString::fromStdString(paths.manifestDirs.front()));
        QDir().mkpath(directory.filePath(QStringLiteral("bin")));
    }
    ~Fixture()
    {
        close();
        if (!closeSettings()) QTest::qFail("Extension settings writer did not flush and stop", __FILE__, __LINE__);
    }
    bool closeSettings()
    {
        bool ok = true;
        if (settings && settings->mirror()) {
            auto mirror = settings->mirror();
            auto flushed = std::make_shared<std::optional<bool>>();
            mirror->flush({}, [flushed](bool result) { *flushed = result; });
            ok = QTest::qWaitFor([flushed] { return flushed->has_value(); }, 5000) && flushed->value();
            auto stopped = std::make_shared<bool>(false);
            auto stopConn = mirror->stopped.connectScoped([stopped] { *stopped = true; });
            mirror->stop();
            ok = QTest::qWaitFor([stopped] { return *stopped; }, 5000) && ok;
        }
        settings.reset();
        return ok;
    }
    QString executable(const QString &id) const { return directory.filePath(QStringLiteral("bin/") + id + QStringLiteral(".py")); }
    QString extensionState(const QString &id) const { return QDir(QString::fromStdString(paths.stateRoot)).filePath(id); }
    QString manifestPath(const QString &id) const
    {
        return QDir(QString::fromStdString(paths.manifestDirs.front())).filePath(id + QStringLiteral(".extension.json"));
    }
    bool add(const QString &id, const QString &fault = {}, QJsonArray optional = {},
             bool sessions = false, const QJsonArray &extraRequired = {})
    {
        const auto source = sessions
            ? QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_session_fixture.py")) : fixturePath();
        if (!QFile::copy(source, executable(id))) return false;
        if (!QFile::setPermissions(executable(id), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner)) return false;
        QJsonArray arguments{QStringLiteral("--id"), id};
        if (!fault.isEmpty()) { arguments.append(QStringLiteral("--fault")); arguments.append(fault); }
        QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1}, {QStringLiteral("id"), id},
            {QStringLiteral("name"), QStringLiteral("Offline fixture")}, {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), executable(id)}, {QStringLiteral("args"), arguments},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("requires_features"), QJsonArray{QStringLiteral("stream-transport")}},
            {QStringLiteral("optional_features"), QJsonArray{QStringLiteral("prefetch")}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions"), QStringLiteral("media.resolve"), QStringLiteral("playback.report")}},
            {QStringLiteral("actions"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("fixture")}, {QStringLiteral("label"), QStringLiteral("Fixture")},
                {QStringLiteral("placement"), QStringLiteral("extensions-menu")}, {QStringLiteral("input"), QStringLiteral("none")}}}}};
        if (!optional.isEmpty()) manifest.insert(QStringLiteral("optional_capabilities"), optional);
        auto required = manifest.value(QStringLiteral("capabilities")).toArray();
        for (const auto &cap : extraRequired) required.append(cap);
        manifest.insert(QStringLiteral("capabilities"), required);
        QFile file(manifestPath(id));
        if (!file.open(QIODevice::WriteOnly)) return false;
        const auto bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        return file.write(bytes) == bytes.size();
    }
    bool start()
    {
        if (!settings) settings = std::make_unique<SettingsStore>(directory.filePath(QStringLiteral("settings.sqlite")).toStdString());
        if (!settings->isOpen()) return false;
        host = std::make_unique<ExtensionHost>(paths, *settings, timing);
        return QTest::qWaitFor([this] {
            return muzaiten::jsonqt::boolField(
                host->handleIpc("extensions-status", muzaiten::native::Json::object()),
                "storage_ready");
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
        const std::string target = id.toStdString();
        for (const auto &value : host->extensions()) if (value.id == target) return value;
        return std::nullopt;
    }
    QJsonObject command(const QString &verb, const QString &id, QJsonObject args = {})
    {
        args.insert(QStringLiteral("id"), id);
        return toQObj(host->handleIpc(("extensions-" + verb.toStdString()), fromQObj(args)));
    }
    bool accepted(const QString &verb, const QString &id, QJsonObject args = {})
    {
        return command(verb, id, std::move(args)).value(QStringLiteral("ok")).toBool();
    }
    bool update(const QString &id)
    {
        std::optional<bool> result;
        host->approveUpdate(id.toStdString(), {}, [&](bool ok, std::string) { result = ok; });
        return QTest::qWaitFor([&] { return result.has_value(); }) && *result;
    }
    int fixtureLines(const QString &id, const QString &fileName) const
    {
        QFile file(QDir(extensionState(id)).filePath(fileName));
        return file.open(QIODevice::ReadOnly) ? static_cast<int>(file.readAll().count('\n')) : 0;
    }
    int launches(const QString &id) const { return fixtureLines(id, QStringLiteral("launches")); }
    std::optional<ExtensionConnectionStatus> connection(const QString &id) const
    {
        if (const auto value = status(id))
            for (const auto &row : value->connections) if (!row.retired) return row;
        return {};
    }
    bool retained(const QString &id, qint64 expected) const
    {
        const auto value = status(id);
        return value && value->outboxBacklog == expected && (expected == 0 || value->oldestUnackedMs > 0);
    }
    std::shared_ptr<ActionReplies> invoke(const QString &id, const QJsonObject &input = {})
    {
        auto replies = std::make_shared<ActionReplies>();
        host->invokeAction(id.toStdString(), "fixture", fromQObj(input), [replies](Async::Result<ActionResult> result) {
            replies->values.append(std::move(result));
        });
        return replies;
    }
    void session(const QString &id)
    {
        PlaybackSessionEvent event;
        event.sessionId = (id + QStringLiteral(".session")).toStdString();
        event.trackPath = MediaRef{id.toStdString(), "fixture"}.toUri();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Started;
        event.atMs = QDateTime::currentMSecsSinceEpoch();
        event.reportContext = muzaiten::native::Json{{"stream_id", "offline"}};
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
        qint64 count = -1;
        muzaiten::native::SqliteOpenOptions opts;
        opts.readOnly = true;
        opts.createIfMissing = false;
        opts.walMode = false;
        opts.busyTimeoutMs = 100;
        if (auto db = muzaiten::native::SqliteDb::open(SqlUtil::fsPath(path), opts)) {
            if (auto query = db->prepare(receipts ? "SELECT COUNT(*) FROM receipts"
                                                  : "SELECT COUNT(*) FROM accepted")) {
                if (auto row = query->step(); row && *row) count = query->columnInt64(0);
            }
        }
        return count;
    }
};
}

class ExtensionHostTest final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase();
    void disabledIntrospectionDoesNotStartCode();
    void compatibilityChangePreventsLaunch();
    void changedExecutableRequiresApprovalBeforeAction();
    void restartVerifiesBeforePublishingGrants();
    void disabledChangedExecutableWithSavedConnectionApprovesCleanly();
    void restartWaitsForAccountIdentity_data();
    void restartWaitsForAccountIdentity();
    void disableRequiresAcknowledgementAndRestartRetainsReports();
    void foreignAckBelowCommittedOwnSequenceIsRejected();
    void shutdownBudgetReportsUnclean();
    void optionalGrantsRequireExplicitApprovalForTheFingerprint();
    void manifestServicesAndServiceItemsValidation();
    void finiteQueueReplay();
    void finiteQueueReplayBounds();
    void directionalRequestsAndConnectionRetirement();
    void reportActionsPinBindingAndLetHeldHelpersSleep();
    void durableWakeRespectsDisableAndCurrentBinding();
    void activeWorkHasABoundedIdleHold();
    void catalogueRoutePreventsIdleStop();
    void manifestSettingsValidation();
    void extensionSettingsPersistenceUpgradeAndRestart();
    void replaceProcessDuringIdleStoppingDrainsIdleMediaRequests();
    void fingerprintIncludesScriptArgsAndCacheInvalidatesOnChange();
    void artworkPinRootAllowsSymlinkedAncestorAndRejectsSymlinkLeaf();
    void secretsWipeAndPassphraseAreCowSafeAndGuardDeleteIfEqual();
};

void ExtensionHostTest::initTestCase()
{
    QVERIFY2(QFileInfo(fixturePath()).isExecutable(), qPrintable(fixturePath()));
}

void ExtensionHostTest::finiteQueueReplay()
{
    using namespace ExtensionCatalogue;
    using Step = Wire::QueueReplay::Step;
    const auto member = [](const std::string &key, const std::string &occurrence) {
        Item item;
        item.source.ref = {"example", "video", key};
        item.occurrenceKey = occurrence;
        return item;
    };
    const auto a = member("song", "a"), b = member("song", "b");
    const auto c = member("other", {}), d = member("song", "d");
    const auto page = [](std::vector<Item> items, std::string next = {}) {
        Wire::Decoded result;
        result.collectionKind = "finite";
        result.ordering = "manual";
        result.content.emplace<Item>();
        result.detailItems = std::move(items);
        result.next = std::move(next);
        return result;
    };
    Wire::Pagination source;
    auto first = page({a, b}, "first");
    QVERIFY(source.accept(first).empty());
    QVERIFY(!source.canRestart());
    source.forkQueue(first.detailItems);
    // Removing an occurrence from Queue must never change the saved source prefix.
    first.detailItems.erase(first.detailItems.begin());
    auto second = page({b, c, c}, "expired");
    QVERIFY(source.accept(second).empty());
    QCOMPARE(source.rows, 4);
    QVERIFY(source.canRestart());
    Wire::QueueReplay replay;
    auto start = page({a}, "new1");
    QCOMPARE(replay.advance(source, start), Step::More);
    auto middle = page({a, b, c}, "new2");
    QCOMPARE(replay.advance(source, middle), Step::More);
    auto last = page({c, d}, "new3");
    QCOMPARE(replay.advance(source, last), Step::Deliver);
    QCOMPARE(last.detailItems.size(), std::size_t(1));
    QCOMPARE(last.detailItems.front().occurrenceKey, d.occurrenceKey);
    QVERIFY(replay.fresh.canRestart());
    QCOMPARE(replay.fresh.rows, 5);
    QCOMPARE(source.rows, 4);
    QVERIFY(!source.cursors.contains(last.next));

    auto changed = a;
    changed.source.ref.service = "elsewhere";
    auto withoutKey = a;
    withoutKey.occurrenceKey.clear();
    for (auto bad : {page({b, a, c, c, d}), page({changed, b, c, c, d}),
                     page({withoutKey, b, c, c, d}), page({a, b, c, d}), page({a, b, c}),
                     page({}, "another")}) {
        QCOMPARE(Wire::QueueReplay{}.advance(source, bad), Step::Reject);
    }
    auto same = page({a, b, c, c});
    same.ordering = "newest-first";
    QCOMPARE(Wire::QueueReplay{}.advance(source, same), Step::Reject);
    same.ordering = "manual";
    same.collectionKind = "generated";
    QCOMPARE(Wire::QueueReplay{}.advance(source, same), Step::Reject);
    same.collectionKind = "finite";
    QCOMPARE(Wire::QueueReplay{}.advance(source, same), Step::Deliver);
    QVERIFY(same.detailItems.empty());

    const ExtensionServiceItem playable{"recording", "example", "video"};
    const muzaiten::native::Json track{{"item", "song"}, {"occurrence_key", "a"}};
    Wire::Pagination seed;
    seed.seedQueue(muzaiten::native::Json::array({track, track}), playable);
    QVERIFY(!seed.canRestart());
    seed.seedQueue(muzaiten::native::Json::array({track, muzaiten::native::Json{{"item", "song"}, {"occurrence_key", "b"}}}), playable);
    QVERIFY(seed.canRestart());
    auto seeded = page({a, b, d});
    QCOMPARE(Wire::QueueReplay{}.advance(seed, seeded), Step::Deliver);
    QCOMPARE(seeded.detailItems.size(), std::size_t(1));
    QCOMPARE(seeded.detailItems.front().occurrenceKey, d.occurrenceKey);
}

void ExtensionHostTest::finiteQueueReplayBounds()
{
    using namespace ExtensionCatalogue;
    using Step = Wire::QueueReplay::Step;
    Wire::Pagination source;
    std::vector<Item> items;
    for (int i = 0; i < 700; ++i) {
        Item item;
        item.source.ref = {"example", "video", std::to_string(i)};
        items.push_back(std::move(item));
    }
    const auto page = [&](int offset, int count, std::string next) {
        Wire::Decoded result;
        result.collectionKind = "finite";
        std::get<Page>(result.content).items.assign(items.begin() + offset, items.begin() + offset + count);
        result.next = std::move(next);
        return result;
    };
    for (int i = 0; i < 675; i += 25) {
        auto part = page(i, 25, "old" + std::to_string(i));
        QVERIFY(source.accept(part).empty());
    }
    source.forkQueue(std::vector<Item>(items.begin(), items.begin() + 675));
    Wire::QueueReplay replay;
    for (int i = 0; i < 675; i += 25) {
        auto part = page(i, 25, "new" + std::to_string(i));
        QCOMPARE(replay.advance(source, part), Step::More);
    }
    auto end = page(675, 25, {});
    QCOMPARE(replay.advance(source, end), Step::Deliver);
    QCOMPARE(std::get<Page>(end.content).items.size(), std::size_t(25));
    QCOMPARE(replay.fresh.rows, 700);
    Wire::QueueReplay repeating;
    auto one = page(0, 1, "same"), two = page(1, 1, "same");
    QCOMPARE(repeating.advance(source, one), Step::More);
    QCOMPARE(repeating.advance(source, two), Step::Reject);
    Wire::QueueReplay slow;
    for (int i = 0; i < Wire::QueueReplay::maxPages; ++i) {
        auto part = page(i, 1, std::to_string(i));
        QCOMPARE(slow.advance(source, part), i + 1 == Wire::QueueReplay::maxPages ? Step::Reject : Step::More);
    }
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
    const auto listed = toQObj(fixture.host->handleIpc("extensions-list", muzaiten::native::Json::object()));
    QVERIFY(listed.value(QStringLiteral("ok")).toBool());
    QCOMPARE(listed.value(QStringLiteral("extensions")).toArray().size(), 1);
    const auto rejected = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return rejected->values.size() == 1; }, 5000));
    QCOMPARE(rejected->values.first().status, Async::Status::Failed);
    QVERIFY(!QFileInfo::exists(fixture.extensionState(id)));
    QVERIFY(!QFileInfo::exists(QDir(QString::fromStdString(fixture.paths.dataRoot)).filePath(id + QStringLiteral("/fixture.wav"))));
}

void ExtensionHostTest::compatibilityChangePreventsLaunch()
{
    Fixture fixture;
    const QString id = QStringLiteral("example.fixture");
    QVERIFY(fixture.add(id));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(!fixture.host->needsCompatibilityReleaseCheck(id.toStdString(), true));

    QFile file(fixture.manifestPath(id));
    QVERIFY(file.open(QIODevice::ReadOnly));
    auto descriptor = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    descriptor.insert(QStringLiteral("requires_features"),
                      QJsonArray{QStringLiteral("presentation"), QStringLiteral("unlisted-private-name")});
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    const auto bytes = QJsonDocument(descriptor).toJson();
    QCOMPARE(file.write(bytes), bytes.size());
    file.close();

    const auto rejected = fixture.invoke(id);
    QTRY_COMPARE(rejected->values.size(), 1);
    QCOMPARE(rejected->values.first().status, Async::Status::Failed);
    const auto status = fixture.status(id);
    QVERIFY(status.has_value());
    QCOMPARE(status->state, ExtensionStatus::State::NeedsUpdate);
    QCOMPARE(status->missingRequirements, (std::vector<std::string>{"presentation", "unknown-feature"}));
    QVERIFY(!fixture.host->needsCompatibilityReleaseCheck(id.toStdString(), false));
    QVERIFY(fixture.host->needsCompatibilityReleaseCheck(id.toStdString(), true));
    QVERIFY(!fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(!QFileInfo::exists(fixture.extensionState(id)));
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
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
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
    QVERIFY(!fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(fixture.update(id));
    const auto accepted = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return accepted->values.size() == 1; }, 5000));
    QVERIFY(accepted->values.first().ok());
    QCOMPARE(accepted->values.first().value->kind, std::string("enqueue"));
    QCOMPARE(accepted->values.first().value->tracks.size(), std::size_t(1));
    const std::string identity = MediaRef{id.toStdString(), "fixture"}.toUri();
    QCOMPARE(accepted->values.first().value->tracks.front().path, identity);
}

void ExtensionHostTest::restartVerifiesBeforePublishingGrants()
{
    Fixture fixture;
    const QString id = QStringLiteral("example.fixture");
    QVERIFY(fixture.add(id));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(fixture.close());
    fixture.host = std::make_unique<ExtensionHost>(fixture.paths, *fixture.settings, fixture.timing);
    QVERIFY(fixture.status(id)->granted.empty());
    QTRY_COMPARE(fixture.status(id)->state, ExtensionStatus::State::Stopped);
    QVERIFY(vecContains(fixture.status(id)->granted, "actions"));
    QVERIFY(fixture.close());
    QFile executable(fixture.executable(id));
    QVERIFY(executable.open(QIODevice::Append));
    QVERIFY(executable.write("\n# changed\n") > 0);
    executable.close();
    QVERIFY(fixture.start());
    const auto status = fixture.status(id);
    QVERIFY(status && status->state == ExtensionStatus::State::NeedsApproval);
    QVERIFY(status->updateAvailable && status->granted.empty());
    const auto refused = fixture.invoke(id);
    QTRY_COMPARE(refused->values.size(), 1);
    QVERIFY(!refused->values.first().ok());
    QCOMPARE(fixture.launches(id), 0);
}

void ExtensionHostTest::disabledChangedExecutableWithSavedConnectionApprovesCleanly()
{
    Fixture fixture;
    const QString id = QStringLiteral("example.connected");
    QVERIFY(fixture.add(id, {}, {}, true, {QStringLiteral("connections")}));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(fixture.accepted(QStringLiteral("connect"), id));
    QTRY_VERIFY(!fixture.host->activeConnectionId(id.toStdString()).empty());
    QVERIFY(fixture.close());

    // Simulate a profile whose state.sqlite lacks the prior approval record while
    // extensions.sqlite retains the saved account connection from the older binary.
    QVERIFY(fixture.settings->setSetting("extensions/approval/" + id.toStdString(), ""));
    QFile executable(fixture.executable(id));
    QVERIFY(executable.open(QIODevice::Append));
    QVERIFY(executable.write("\n# local rebuild\n") > 0);
    executable.close();

    QVERIFY(fixture.start());
    QTRY_COMPARE(fixture.host->serviceRouting()->connectionStorage(), ServiceRoutingTable::ConnectionStorage::Loaded);
    QTRY_VERIFY(fixture.status(id).has_value() && fixture.status(id)->state == ExtensionStatus::State::NeedsApproval);
    const auto status = fixture.status(id);
    QVERIFY(status->updateAvailable);
    QVERIFY(status->hasMigratableSession);
    QVERIFY(!fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(fixture.host->lastError().contains("Local extension files changed since approval"));
    QVERIFY(fixture.update(id));
    QTRY_VERIFY(!fixture.host->activeConnectionId(id.toStdString()).empty());
    QVERIFY(fixture.close());
}

void ExtensionHostTest::restartWaitsForAccountIdentity_data()
{
    QTest::addColumn<bool>("checkAdmission");
    QTest::addColumn<bool>("pinned");
    QTest::newRow("bare-owner") << false << false;
    QTest::newRow("bare-admission") << true << false;
    QTest::newRow("pinned-owner") << false << true;
    QTest::newRow("pinned-admission") << true << true;
}

void ExtensionHostTest::restartWaitsForAccountIdentity()
{
    QFETCH(bool, checkAdmission);
    QFETCH(bool, pinned);
    Fixture fixture;
    const QString id = QStringLiteral("example.connected");
    QVERIFY(fixture.add(id, {}, {}, true, {QStringLiteral("connections")}));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(fixture.accepted(QStringLiteral("connect"), id));
    QTRY_VERIFY(!fixture.host->activeConnectionId(id.toStdString()).empty());
    const QString account = QString::fromStdString(fixture.host->activeConnectionId(id.toStdString()));
    QVERIFY(fixture.close());
    fixture.host = std::make_unique<ExtensionHost>(fixture.paths, *fixture.settings, fixture.timing);
    Track track;
    track.path = MediaRef{id.toStdString(), "item-1"}.toUri();
    track.title = "Account Track";
    if (pinned) track.extensionConnectionId = account.toStdString();
    const auto routing = fixture.host->serviceRouting();
    QVERIFY(routing->checkingFingerprints());
    if (checkAdmission) {
        const auto observation = fixture.host->prepareExtensionTrackObservation(track);
        QVERIFY(!observation);
        QCOMPARE(observation.error(), std::string("Extension account storage is not ready"));
    } else {
        QVERIFY(!extensionTrackOwnerKey(track, routing.get()));
    }
    QVERIFY(routing->extension(id.toStdString())->hasAccountConnections());
    QTRY_COMPARE(fixture.host->serviceRouting()->connectionStorage(), ServiceRoutingTable::ConnectionStorage::Loaded);
    const auto owner = extensionTrackOwnerKey(track, fixture.host->serviceRouting().get());
    QVERIFY(owner);
    QCOMPARE(QString::fromStdString(owner->account), account);
    const auto observation = fixture.host->prepareExtensionTrackObservation(track);
    QVERIFY(observation);
    QCOMPARE(QString::fromStdString(observation->selection()->domainSubjectIdentity().account), account);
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
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(QTest::qWaitFor([&] { return fixture.acceptedRows(id, true) == 2; }, 5000));
    QCOMPARE(fixture.acceptedRows(id), qint64(2));
    QVERIFY(!fixture.host->setEnabled(id.toStdString(), false));
    QVERIFY(!fixture.host->lastError().empty());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Ready);
    QVERIFY(fixture.host->setEnabled(id.toStdString(), false, true));
    QVERIFY(fixture.close());
    QVERIFY(fixture.start());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Disabled);
    QVERIFY(fixture.retained(id, 2));
    QCOMPARE(fixture.acceptedRows(id, true), qint64(2));
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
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
    QVERIFY(fixture.host->setEnabled(b.toStdString(), true));
    QVERIFY(QTest::qWaitFor([&] {
        return fixture.retained(b, 0) && fixture.acceptedRows(b) == 2;
    }, 5000));
    const auto invocation = fixture.invoke(b, {{QStringLiteral("ack_sequence"), 1}});
    QVERIFY(QTest::qWaitFor([&] {
        const auto value = fixture.status(b);
        return value && value->state == ExtensionStatus::State::Refused;
    }, 5000));
    QCOMPARE(fixture.status(b)->lastError, std::string("extension_invalid_ack"));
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

// A legacy fingerprint grants only required methods. The same manifest can
// gain a supported optional method after explicit approval. An unsupported
// optional declaration never causes refusal or appears in the handshake.
void ExtensionHostTest::optionalGrantsRequireExplicitApprovalForTheFingerprint()
{
    Fixture fixture;
    const QString id = QStringLiteral("example.sessions");
    const QString refused = QStringLiteral("example.refused");
    const QString duplicate = QStringLiteral("example.duplicate");
    const QString connections = QStringLiteral("connections");
    const QString reserved = QStringLiteral("ui.surface");
    QVERIFY(fixture.add(id, {}, QJsonArray{connections, reserved}, true));
    QVERIFY(fixture.add(refused, {}, {}, true, QJsonArray{reserved}));
    QVERIFY(fixture.add(duplicate, {}, QJsonArray{QStringLiteral("actions")}, true));
    fixture.settings = std::make_unique<SettingsStore>(fixture.directory.filePath(QStringLiteral("settings.sqlite")).toStdString());
    const auto manifest = ExtensionManifestReader::read(fixture.manifestPath(id).toStdString());
    QVERIFY(manifest.valid);
    QVERIFY(fixture.settings->setSetting("extensions/approval/" + id.toStdString(), manifest.fingerprint));
    QVERIFY(fixture.start());
    QVERIFY(!fixture.accepted(QStringLiteral("enable"), refused));
    QVERIFY(!fixture.accepted(QStringLiteral("enable"), duplicate));
    QCOMPARE(fixture.status(refused)->state, ExtensionStatus::State::Refused);
    QCOMPARE(fixture.status(duplicate)->state, ExtensionStatus::State::Refused);
    QCOMPARE(fixture.launches(refused), 0);
    QCOMPARE(fixture.launches(duplicate), 0);

    QCOMPARE(fixture.status(id)->granted, manifest.status.capabilities);
    QVERIFY(!fixture.accepted(QStringLiteral("connect"), id));
    const auto denied = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return denied->values.size() == 1; }, 5000));
    QVERIFY(denied->values.first().ok());
    QCOMPARE(denied->values.first().value->message, std::string("capability_denied"));
    QVERIFY(!fixture.connection(id));
    QVERIFY(!fixture.accepted(QStringLiteral("enable"), id, {{QStringLiteral("grants"), QJsonArray{reserved}}}));
    QVERIFY(fixture.accepted(QStringLiteral("enable"), id, {{QStringLiteral("grants"), QJsonArray{connections}}}));
    QVERIFY(vecContains(fixture.status(id)->granted, connections.toStdString()));
    QVERIFY(!vecContains(fixture.status(id)->granted, reserved.toStdString()));
    QVERIFY(fixture.close());
    QVERIFY(fixture.closeSettings());
    QVERIFY(fixture.start());
    QVERIFY(vecContains(fixture.status(id)->granted, connections.toStdString()));
    QCOMPARE(fixture.launches(id), 1);

    QFile executable(fixture.executable(id));
    QVERIFY(executable.open(QIODevice::Append));
    QCOMPARE(executable.write("\n# synthetic revision\n"), qint64(22));
    executable.close();
    const auto changed = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return changed->values.size() == 1; }, 5000));
    QVERIFY(!changed->values.first().ok());
    QCOMPARE(fixture.launches(id), 1);
    QVERIFY(!fixture.accepted(QStringLiteral("enable"), id));
    QVERIFY(fixture.update(id));
    QVERIFY(vecContains(fixture.status(id)->granted, connections.toStdString()));
}

void ExtensionHostTest::reportActionsPinBindingAndLetHeldHelpersSleep()
{
    Fixture fixture;
    fixture.timing.maintenanceMs = 20;
    fixture.timing.idleMs = 800;
    const QString id = "example.reporting";
    QVERIFY(fixture.add(id, "no-ack", {}, true, {"connections", "work.status"}));
    QVERIFY(fixture.start());
    QVERIFY(fixture.host->setEnabled(id.toStdString(), true));
    QVERIFY(fixture.accepted("connect", id));
    QTRY_VERIFY(fixture.connection(id) && fixture.connection(id)->connected);
    const auto original = fixture.connection(id)->ref;
    auto record = [&](QString session, ExtensionConnectionRef ref = {}) {
        PlaybackSessionEvent event;
        event.sessionId = session.toStdString();
        event.eventSeq = 1;
        event.kind = PlaybackSessionEvent::Kind::Ended;
        event.endReason = PlaybackSessionEvent::EndReason::Natural;
        event.atMs = QDateTime::currentMSecsSinceEpoch();
        event.trackPath = MediaRef{id.toStdString(), "fixture"}.toUri();
        event.connectionId = ref.id;
        event.connectionGeneration = ref.generation;
        fixture.host->recordSessionEvent(event);
    };
    auto group = [&](const QString &reason) {
        const auto rows = fixture.command("status", id)["extensions"].toArray().first().toObject()["report_groups"].toArray();
        for (const auto row : rows)
            if (row.toObject()["reason"] == reason) return row.toObject();
        return QJsonObject{};
    };
    auto manage = [&](const QString &action, const QJsonObject &selection, QJsonObject extra = {}) {
        extra.insert("action", action);
        extra.insert("id", id);
        extra.insert("target", selection["target"]);
        auto result = std::make_shared<QJsonObject>();
        fixture.host->manageReports(fromQObj(extra), [result](muzaiten::native::Json value) { *result = toQObj(value); });
        return QTest::qWaitFor([&] { return !result->isEmpty(); }) && result->value("ok").toBool();
    };
    record("bound", original);
    QTRY_COMPARE(fixture.fixtureLines(id, "receipts"), 1);
    QTRY_VERIFY(group("pending")["can_retry"].toBool());
    const auto selected = group("pending");
    record("single-connection-legacy");
    QTRY_COMPARE(fixture.fixtureLines(id, "receipts"), 2);
    QVERIFY(!manage("retry", selected, {{"connection", "other"}}));
    QVERIFY(manage("retry", selected));
    QTRY_COMPARE(fixture.fixtureLines(id, "receipts"), 3);
    const auto beforeSwitch = selected;
    const auto replace = fixture.invoke(id, {{"op", "replace"}});
    QTRY_VERIFY(!replace->values.isEmpty() && fixture.connection(id) && fixture.connection(id)->ref.id != original.id);
    QVERIFY(!manage("retry", beforeSwitch));
    QVERIFY(!manage("discard", beforeSwitch, {{"confirmed", true}}));
    QTRY_VERIFY(fixture.retained(id, 2) && !group("unbound").isEmpty() && !group("retired").isEmpty());
    QVERIFY(!manage("retry", group("unbound")));
    QVERIFY(!manage("retry", group("retired")));
    QVERIFY(!manage("discard", group("retired")));
    QVERIFY(manage("hide", group("unbound")));
    QTRY_COMPARE(group("unbound")["visible"].toInt(-1), 0);
    QTRY_COMPARE(fixture.status(id)->state, ExtensionStatus::State::Stopped);
    QTRY_VERIFY(!fixture.host->maintenanceTimerActiveForTest());
    QCOMPARE(fixture.launches(id), 1);
    QCOMPARE(fixture.fixtureLines(id, "receipts"), 3);
    QVERIFY(fixture.close());
    QVERIFY(fixture.start());
    QCOMPARE(group("unbound")["visible"].toInt(-1), 0);
    QVERIFY(fixture.retained(id, 2));
    const auto stale = group("unbound");
    record("another");
    QTRY_COMPARE(group("unbound")["visible"].toInt(), 1);
    QVERIFY(!manage("discard", stale, {{"confirmed", true}}));
    QVERIFY(manage("discard", group("retired"), {{"confirmed", true}}));
    QTRY_VERIFY(fixture.retained(id, 2) && group("retired").isEmpty());
    QCOMPARE(group("unbound")["count"].toInt(), 2);
    QCOMPARE(fixture.launches(id), 1);
    QCOMPARE(fixture.fixtureLines(id, "receipts"), 3);

    // Replacement persists the helper's account. Reset only the stopped
    // helper to its first account, leaving the host pinned to the second.
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Stopped);
    QVERIFY(fixture.connection(id));
    const auto replacement = fixture.connection(id)->ref;
    QVERIFY(replacement.id != original.id);
    const auto beforeWake = fixture.host->serviceRouting()->extension(id.toStdString());
    QVERIFY(beforeWake && beforeWake->activeConnectionId == replacement.id);
    QVERIFY(QFile::remove(QDir(fixture.extensionState(id)).filePath("account")));
    record("disconnected", replacement);
    QTRY_COMPARE(fixture.launches(id), 2);
    QTRY_COMPARE(fixture.status(id)->state, ExtensionStatus::State::Stopped);
    QTRY_VERIFY(!fixture.host->maintenanceTimerActiveForTest());
    const auto afterWake = fixture.host->serviceRouting()->extension(id.toStdString());
    QVERIFY(afterWake && afterWake->activeConnectionId.empty());
    QCOMPARE(group("disconnected")["count"].toInt(), 1);
    QVERIFY(!manage("retry", group("disconnected")));
    QVERIFY(fixture.connection(id));
    QCOMPARE(fixture.connection(id)->ref.id, replacement.id);
    QCOMPARE(fixture.connection(id)->ref.generation, replacement.generation);
    QCOMPARE(fixture.fixtureLines(id, "receipts"), 3);
    QVERIFY(fixture.accepted("remove-connection", id, toQObj(replacement.toJson())));
    QTRY_VERIFY(!fixture.connection(id));
    QCOMPARE(group("retired")["count"].toInt(), 1);
    QVERIFY(!manage("retry", group("retired")));
    QCOMPARE(fixture.launches(id), 2);
}

// The pipe can carry action 1 and helper request 1 concurrently. The native
// caller sees stale outcomes once, while account data stays with its owner.
void ExtensionHostTest::directionalRequestsAndConnectionRetirement()
{
    Fixture fixture;
    const QString id = QStringLiteral("example.sessions"), other = QStringLiteral("example.other");
    const QString connections = QStringLiteral("connections"), work = QStringLiteral("work.status");
    QVERIFY(fixture.add(id, {}, QJsonArray{connections, work}, true));
    QVERIFY(fixture.add(other, {}, QJsonArray{connections, work}, true));
    QVERIFY(fixture.start());
    const QJsonObject grants{{QStringLiteral("grants"), QJsonArray{connections, work}}};
    QVERIFY(fixture.accepted(QStringLiteral("enable"), id, grants));
    QVERIFY(fixture.accepted(QStringLiteral("enable"), other, grants));
    const auto action = fixture.invoke(id);
    QVERIFY(QTest::qWaitFor([&] { return action->values.size() == 1; }, 5000));
    QVERIFY(action->values.first().ok());
    QCOMPARE(action->values.first().value->message, std::string("shared-id"));
    QVERIFY(fixture.connection(id).has_value());
    const auto first = fixture.connection(id)->ref;
    QVERIFY(fixture.connection(id)->connected);
    QVERIFY(!fixture.connection(id)->work.pending);
    QVERIFY(fixture.command(QStringLiteral("status"), id).value(QStringLiteral("extensions")).toArray().first()
        .toObject().value(QStringLiteral("connections")).toArray().first().toObject()
        .value(QStringLiteral("work")).toObject().value(QStringLiteral("unknown")).isNull());

    const auto invoke = [&](const QString &op, QJsonObject input = {}) {
        input.insert(QStringLiteral("op"), op);
        return fixture.invoke(id, input);
    };
    const auto unknown = invoke(QStringLiteral("unknown-method"));
    QVERIFY(QTest::qWaitFor([&] { return unknown->values.size() == 1; }, 5000));
    QVERIFY(unknown->values.first().ok());
    QCOMPARE(unknown->values.first().value->message, std::string("unknown_method"));

    QVERIFY(fixture.accepted(QStringLiteral("connect"), other));
    QVERIFY(QTest::qWaitFor([&] { return fixture.connection(other).has_value(); }, 5000));
    const auto foreign = invoke(QStringLiteral("foreign"), {{QStringLiteral("foreign"), toQObj(fixture.connection(other)->ref.toJson())}});
    QVERIFY(QTest::qWaitFor([&] { return foreign->values.size() == 1; }, 5000));
    QVERIFY(foreign->values.first().ok());
    QCOMPARE(foreign->values.first().value->message, std::string("stale_connection"));
    QVERIFY(!fixture.connection(id)->work.pending);
    QVERIFY(!fixture.connection(other)->work.pending);

    const auto status = invoke(QStringLiteral("readiness"));
    QVERIFY(QTest::qWaitFor([&] { return status->values.size() == 1 && fixture.status(id)->readiness.size() == 2; }, 5000));
    const auto readiness = fixture.status(id)->readiness;
    QCOMPARE(readiness.back().capability, work.toStdString());
    QCOMPARE(readiness.back().state, ExtensionReadiness::State::NeedsSignIn);
    QVERIFY(readiness.back().reason.empty());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::NeedsSignIn);
    QVERIFY(vecContains(fixture.status(id)->granted, work.toStdString()));

    fixture.session(id);
    const qint64 scheduled = QDateTime::currentMSecsSinceEpoch() + 60000;
    const auto owed = invoke(QStringLiteral("work"), {{QStringLiteral("work"),
        QJsonObject{{QStringLiteral("active"), 0}, {QStringLiteral("pending"), 3}, {QStringLiteral("unknown"), 2},
                    {QStringLiteral("next_wake_ms"), scheduled}}}});
    QVERIFY(QTest::qWaitFor([&] {
        return owed->values.size() == 1 && fixture.fixtureLines(id, QStringLiteral("receipts")) == 2 && fixture.retained(id, 0) && fixture.connection(id)->work.unknown == 2;
    }, 5000));
    const auto wrong = invoke(QStringLiteral("wrong-scope"));
    QVERIFY(QTest::qWaitFor([&] { return wrong->values.size() == 1; }, 5000));
    QCOMPARE(wrong->values.first().error.code, std::string("stale_connection"));

    const auto reopen = invoke(QStringLiteral("reopen"));
    QVERIFY(QTest::qWaitFor([&] {
        return reopen->values.size() == 1 && fixture.connection(id)->ref.generation == first.generation + 1;
    }, 5000));
    QCOMPARE(reopen->values.first().error.code, std::string("stale_connection"));
    QCOMPARE(fixture.connection(id)->ref.id, first.id);
    const auto replace = invoke(QStringLiteral("replace"));
    QVERIFY(QTest::qWaitFor([&] {
        return replace->values.size() == 1 && fixture.connection(id)->ref.id != first.id
            && fixture.status(id)->readiness.size() == 2;
    }, 5000));
    QCOMPARE(replace->values.first().error.code, std::string("stale_connection"));
    const auto replacement = fixture.connection(id)->ref;
    const auto rows = fixture.status(id)->connections;
    QCOMPARE(rows.size(), std::size_t(2));
    const auto original = std::find_if(rows.cbegin(), rows.cend(), [&first](const auto &row) { return row.ref.id == first.id; });
    QVERIFY(original != rows.cend());
    QVERIFY(original->retired);
    QCOMPARE(original->work.pending, 3);
    QCOMPARE(original->work.unknown, 2);
    QCOMPARE(original->work.nextWakeMs, 0);
    QVERIFY(!fixture.connection(id)->work.unknown);
    QVERIFY(!fixture.accepted(QStringLiteral("remove-connection"), id, toQObj(first.toJson())));
    QVERIFY(fixture.accepted(QStringLiteral("remove-connection"), id, toQObj(replacement.toJson())));
    QVERIFY(QTest::qWaitFor([&] {
        const auto readiness = fixture.status(id)->readiness;
        return !fixture.connection(id) && readiness.size() == 1 && readiness.front().reason == "storage_unavailable";
    }, 5000));
    QCOMPARE(fixture.launches(id), 1);
    QVERIFY(fixture.accepted(QStringLiteral("connect"), id));
    QVERIFY(QTest::qWaitFor([&] { return fixture.connection(id).has_value(); }, 5000));
    QVERIFY(fixture.connection(id)->ref.id != replacement.id);
    QVERIFY(fixture.connection(id)->ref.id != first.id);
    QCOMPARE(fixture.launches(id), 2);
}

// Host restart reloads a due wake even with no local delivery backlog. It
// waits while disabled, launches once on enable, and binds only the same account.
void ExtensionHostTest::durableWakeRespectsDisableAndCurrentBinding()
{
    Fixture fixture;
    qint64 clock = QDateTime::currentMSecsSinceEpoch();
    fixture.timing.wakeClock = [&clock] { return clock; };
    const qint64 wake = clock + 60000;
    const QString id = QStringLiteral("example.sessions"), idle = QStringLiteral("example.idle");
    const QJsonArray capabilities{QStringLiteral("connections"), QStringLiteral("work.status")};
    QVERIFY(fixture.add(id, {}, capabilities, true));
    QVERIFY(fixture.add(idle, {}, capabilities, true));
    QVERIFY(fixture.start());
    const QJsonObject grants{{QStringLiteral("grants"), capabilities}};
    QVERIFY(fixture.accepted(QStringLiteral("enable"), id, grants));
    QVERIFY(fixture.accepted(QStringLiteral("enable"), idle, grants));
    QVERIFY(fixture.accepted(QStringLiteral("connect"), id));
    QVERIFY(QTest::qWaitFor([&] { return fixture.connection(id).has_value(); }, 5000));
    const auto first = fixture.connection(id)->ref;
    const auto report = fixture.invoke(id, {{QStringLiteral("op"), QStringLiteral("work")}, {QStringLiteral("work"),
        QJsonObject{{QStringLiteral("active"), 0}, {QStringLiteral("pending"), 2}, {QStringLiteral("unknown"), 2},
                    {QStringLiteral("next_wake_ms"), wake}}}});
    QVERIFY(QTest::qWaitFor([&] {
        return report->values.size() == 1 && fixture.connection(id)->work.nextWakeMs == wake;
    }, 5000));
    QVERIFY(fixture.accepted(QStringLiteral("disable"), id));
    QVERIFY(fixture.close());
    QVERIFY(fixture.closeSettings());
    clock = wake + 1;
    QVERIFY(fixture.start());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Disabled);
    QVERIFY(!fixture.connection(id)->connected);
    QCOMPARE(fixture.connection(id)->work.nextWakeMs, wake);
    QCOMPARE(fixture.launches(id), 1);
    QCOMPARE(fixture.launches(idle), 0);
    QVERIFY(fixture.accepted(QStringLiteral("enable"), id));
    QVERIFY(QTest::qWaitFor([&] {
        const auto row = fixture.connection(id);
        return row && row->connected && row->work.nextWakeMs == 0;
    }, 5000));
    QCOMPARE(fixture.connection(id)->ref.id, first.id);
    QCOMPARE(fixture.connection(id)->ref.generation, first.generation + 1);
    QCOMPARE(fixture.connection(id)->work.unknown, 2);
    QCOMPARE(fixture.launches(id), 2);
    QCOMPARE(fixture.launches(idle), 0);
    QVERIFY(fixture.close());
    QVERIFY(fixture.start());
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Stopped);
    QCOMPARE(fixture.launches(id), 2);
    QCOMPARE(fixture.connection(id)->work.unknown, 2);
    QCOMPARE(fixture.connection(id)->work.nextWakeMs, 0);
}

// A qualified active count delays idle stop. Pending/unknown alone remains
// inspectable after the bounded lifetime and cannot hold the process open.
void ExtensionHostTest::activeWorkHasABoundedIdleHold()
{
    Fixture fixture;
    fixture.timing.maintenanceMs = 10;
    fixture.timing.idleMs = 250;
    fixture.timing.activeWorkMs = 700;
    const QString id = QStringLiteral("example.sessions");
    const QJsonArray capabilities{QStringLiteral("connections"), QStringLiteral("work.status")};
    QVERIFY(fixture.add(id, {}, capabilities, true));
    QVERIFY(fixture.start());
    QVERIFY(fixture.accepted(QStringLiteral("enable"), id, {{QStringLiteral("grants"), capabilities}}));
    QVERIFY(fixture.accepted(QStringLiteral("connect"), id));
    QVERIFY(QTest::qWaitFor([&] { return fixture.connection(id).has_value(); }, 5000));
    const auto report = fixture.invoke(id, {{QStringLiteral("op"), QStringLiteral("work")}, {QStringLiteral("work"),
        QJsonObject{{QStringLiteral("active"), 1}, {QStringLiteral("pending"), 2}, {QStringLiteral("unknown"), 1}}}});
    QVERIFY(QTest::qWaitFor([&] { return report->values.size() == 1 && fixture.connection(id)->work.active == 1; }, 5000));
    const auto acrossIdle = QDeadlineTimer(300);
    QVERIFY(QTest::qWaitFor([&] { return acrossIdle.hasExpired(); }, 1000));
    QVERIFY(fixture.connection(id)->connected);
    QCOMPARE(fixture.connection(id)->work.active, 1);
    QVERIFY(QTest::qWaitFor([&] { return fixture.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
    const auto after = fixture.connection(id);
    QVERIFY(after && !after->connected);
    QCOMPARE(after->work.active, 0);
    QCOMPARE(after->work.pending, 2);
    QCOMPARE(after->work.unknown, 1);
    QCOMPARE(fixture.launches(id), 1);
}

void ExtensionHostTest::catalogueRoutePreventsIdleStop()
{
    using namespace Qt::StringLiterals;
    Fixture fixture;
    fixture.timing.maintenanceMs = 10;
    fixture.timing.idleMs = 250;
    const QString id = u"example.catalogue.idle"_s;
    const QString exePath = fixture.executable(id);
    {
        QFile py(exePath);
        QVERIFY(py.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray script = R"PY(#!/usr/bin/python3
import json, sys

owner = sys.argv[1]
context = {}
def send(kind, **body):
    print(json.dumps(dict(v=1, type=kind, **body)), flush=True)

for line in sys.stdin:
    msg = json.loads(line)
    kind = msg["type"]
    if kind == "hello":
        send("hello", protocol_version=1, extension={"id": owner, "version": "1.0.0"},
             capabilities=msg["granted"])
        send("request", id=1, method="connections.open", deadline_ms=4000,
             params={"account": "cat-account", "name": "Cat Account"})
    elif kind == "reply" and msg["id"] == 1:
        data = msg.get("result", {})
        context = {"connection": data["connection"], "generation": data["generation"]}
        send("notify", name="status", data=dict(context, capability="catalogue", state="ready"))
    elif kind == "request":
        rid = msg["id"]
        method = msg["method"]
        if method == "catalogue.page":
            send("reply", id=rid, result=dict(context, items=[], next=None))
        elif method == "shutdown":
            send("reply", id=rid, result={})
            break
        else:
            send("reply", id=rid, error=dict(context, code="unsupported"))
)PY";
        QCOMPARE(py.write(script), script.size());
        py.close();
        QVERIFY(QFile::setPermissions(exePath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
    }
    {
        const QJsonObject manifest{
            {u"manifest_version"_s, 1}, {u"id"_s, id}, {u"name"_s, u"Catalogue Idle Fixture"_s},
            {u"version"_s, u"1.0.0"_s}, {u"executable"_s, exePath}, {u"args"_s, QJsonArray{id}},
            {u"protocol_versions"_s, QJsonArray{1}},
            {u"capabilities"_s, QJsonArray{u"connections"_s, u"catalogue"_s}},
            {u"destinations"_s, QJsonArray{QJsonObject{{u"id"_s, u"home"_s}, {u"label"_s, u"Home"_s}}}},
        };
        QFile mf(fixture.manifestPath(id));
        QVERIFY(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        QCOMPARE(mf.write(bytes), bytes.size());
        mf.close();
    }

    QVERIFY(fixture.start());
    QVERIFY(fixture.accepted(u"enable"_s, id));
    QVERIFY(fixture.accepted(u"connect"_s, id));
    QVERIFY(QTest::qWaitFor([&] {
        const auto st = fixture.status(id);
        return st && st->state == ExtensionStatus::State::Ready
            && std::ranges::any_of(st->readiness, [](const auto &r) {
                   return r.capability == ExtensionCatalogue::capability
                       && r.state == ExtensionReadiness::State::Ready;
               });
    }, 5000));

    const std::string routeId = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    bool openedOk = false;
    bool invalidated = false;
    auto catConn = fixture.host->catalogueUpdated.connectScoped(
        [&](const ExtensionCatalogue::Update &update) {
            if (update.route != routeId) return;
            if (update.serial == 1 && update.reply.ok()) openedOk = true;
            if (update.serial == 0) invalidated = true;
        });
    fixture.host->openCatalogueRoute(routeId, 1, id.toStdString(), "home");
    QVERIFY(QTest::qWaitFor([&] { return openedOk; }, 5000));
    QVERIFY(fixture.host->hasCatalogueRoute(routeId));

    // Wait well past idleMs: active catalogue route must keep the worker alive.
    const auto acrossIdle = QDeadlineTimer(450);
    QVERIFY(QTest::qWaitFor([&] { return acrossIdle.hasExpired(); }, 1500));
    QCOMPARE(fixture.status(id)->state, ExtensionStatus::State::Ready);
    QVERIFY(fixture.host->hasCatalogueRoute(routeId));
    QVERIFY(!invalidated);

    // Closing the route allows normal idle expiry to stop the worker.
    fixture.host->closeCatalogueRoute(routeId);
    QVERIFY(!fixture.host->hasCatalogueRoute(routeId));
    QVERIFY(QTest::qWaitFor([&] { return fixture.status(id)->state == ExtensionStatus::State::Stopped; }, 5000));
}

void ExtensionHostTest::manifestServicesAndServiceItemsValidation()
{
    Fixture fixture;
    const QString exe = fixture.executable(QStringLiteral("svc"));
    QVERIFY(QFile::copy(fixturePath(), exe));
    QVERIFY(QFile::setPermissions(exe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    auto writeAndRead = [&](const QString &name, QJsonObject extra) -> ExtensionManifest {
        QJsonObject manifest{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), name},
            {QStringLiteral("name"), QStringLiteral("Service Test")},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), exe},
            {QStringLiteral("args"), QJsonArray{QStringLiteral("--id"), name}},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("media.resolve")}},
        };
        for (auto it = extra.constBegin(); it != extra.constEnd(); ++it)
            manifest.insert(it.key(), it.value());
        const QString path = fixture.manifestPath(name);
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) return {};
        const QByteArray bytes = QJsonDocument(manifest).toJson(QJsonDocument::Compact);
        if (file.write(bytes) != bytes.size()) return {};
        file.close();
        return ExtensionManifestReader::read(path.toStdString());
    };

    // Manifests omitting services and service_items keep working.
    const auto bare = writeAndRead(QStringLiteral("example.bare"), {});
    QVERIFY2(bare.valid, bare.status.message.c_str());
    QVERIFY(bare.status.services.empty());
    QVERIFY(bare.status.serviceItems.empty());
    QVERIFY(bare.status.primaryService().empty());
    QVERIFY(!bare.status.playableServiceItem().has_value());
    QCOMPARE(bare.status.streamingCapacity.maxPrefetchDepth, 1);
    QVERIFY(!bare.status.streamingCapacity.declared);

    const QJsonObject capacity{{QStringLiteral("peak_live_leases"), 2},
                               {QStringLiteral("concurrent_reads"), 2},
                               {QStringLiteral("min_speculative_resolve_interval_ms"), 500},
                               {QStringLiteral("max_prefetch_depth"), 1}};
    const auto capped = writeAndRead(QStringLiteral("example.capped"),
                                     {{QStringLiteral("streaming_capacity"), capacity}});
    QVERIFY2(capped.valid, capped.status.message.c_str());
    QVERIFY(capped.status.streamingCapacity.declared);
    QVERIFY(vecContains(capped.negotiatedFeatures, ExtensionProtocol::prefetch));
    QVERIFY(!vecContains(bare.negotiatedFeatures, ExtensionProtocol::prefetch));
    QCOMPARE(capped.status.streamingCapacity.concurrentReads, 2);
    QCOMPARE(toQObj(extensionStatusJson(capped.status)).value(QStringLiteral("streaming_capacity")).toObject()
                 .value(QStringLiteral("min_speculative_resolve_interval_ms")).toInt(), 500);
    auto invalidCapacity = capacity;
    invalidCapacity.insert(QStringLiteral("concurrent_reads"), 0);
    QVERIFY(!writeAndRead(QStringLiteral("example.bad-capacity"),
                          {{QStringLiteral("streaming_capacity"), invalidCapacity}}).valid);

    // Valid services + service_items, including default service and secondary key space.
    const QJsonObject validItems{
        {QStringLiteral("recording"), QJsonObject{{QStringLiteral("service"), QStringLiteral("youtube")}, {QStringLiteral("item"), QStringLiteral("video")}}},
        {QStringLiteral("release"), QJsonObject{{QStringLiteral("item"), QStringLiteral("album")}}},
        {QStringLiteral("artist"), QJsonObject{{QStringLiteral("service"), QStringLiteral("youtube")}, {QStringLiteral("item"), QStringLiteral("channel")}}},
        {QStringLiteral("playlist"), QJsonObject{{QStringLiteral("item"), QStringLiteral("playlist")}}},
        {QStringLiteral("genre"), QJsonObject{{QStringLiteral("item"), QStringLiteral("genre")}}},
    };
    const auto valid = writeAndRead(QStringLiteral("org.muzaiten.ytm"), {
        {QStringLiteral("requires_features"), QJsonArray{QStringLiteral("stream-transport"), QStringLiteral("services")}},
        {QStringLiteral("optional_features"), QJsonArray{QStringLiteral("streaming-capacity"), QStringLiteral("prefetch")}},
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube-music"), QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), validItems},
    });
    QVERIFY2(valid.valid, valid.status.message.c_str());
    QCOMPARE(valid.negotiatedFeatures, (std::vector<std::string>{"stream-transport", "services",
                                                                 "streaming-capacity", "prefetch"}));
    QCOMPARE(valid.status.services, (std::vector<std::string>{"youtube-music", "youtube"}));
    QCOMPARE(valid.status.primaryService(), std::string("youtube-music"));
    const auto recItem = valid.status.serviceItemFor("recording");
    QVERIFY(recItem.has_value());
    QCOMPARE(recItem->service, std::string("youtube"));
    QCOMPARE(recItem->item, std::string("video"));
    const auto relItem = valid.status.serviceItemFor("release");
    QVERIFY(relItem.has_value());
    QCOMPARE(relItem->service, std::string("youtube-music"));
    QCOMPARE(relItem->item, std::string("album"));
    const auto playable = valid.status.playableServiceItem();
    QVERIFY(playable.has_value());
    QCOMPARE(playable->subjectKind, std::string("recording"));

    // Changing services or service_items changes the manifest fingerprint.
    const auto changedServices = writeAndRead(QStringLiteral("example.valid"), {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube-music")}},
    });
    QVERIFY(changedServices.valid);
    QVERIFY(changedServices.fingerprint != valid.fingerprint);
    const auto changedItem = writeAndRead(QStringLiteral("example.valid"), {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube-music"), QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonObject{
            {QStringLiteral("recording"), QJsonObject{{QStringLiteral("service"), QStringLiteral("youtube")}, {QStringLiteral("item"), QStringLiteral("clip")}}},
        }},
    });
    QVERIFY(changedItem.valid);
    QVERIFY(changedItem.fingerprint != valid.fingerprint);

    // Declaring both recording and track is valid when playable: true disambiguates.
    const auto disambiguated = writeAndRead(QStringLiteral("example.dual"), {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("qobuz")}},
        {QStringLiteral("service_items"), QJsonObject{
            {QStringLiteral("recording"), QJsonObject{{QStringLiteral("item"), QStringLiteral("recording")}}},
            {QStringLiteral("track"), QJsonObject{{QStringLiteral("item"), QStringLiteral("track")}, {QStringLiteral("playable"), true}}},
        }},
    });
    QVERIFY2(disambiguated.valid, disambiguated.status.message.c_str());
    QVERIFY(disambiguated.status.playableServiceItem().has_value());
    QCOMPARE(disambiguated.status.playableServiceItem()->subjectKind, std::string("track"));

    // Malformed services and service_items are rejected with clear reasons.
    auto expectRejected = [&](const char *label, QJsonObject extra) {
        const auto m = writeAndRead(QStringLiteral("example.bad"), std::move(extra));
        QVERIFY2(!m.valid, label);
        QCOMPARE(m.status.state, ExtensionStatus::State::Refused);
        QVERIFY2(!m.status.message.empty(), label);
    };

    expectRejected("services not an array", {{QStringLiteral("services"), QStringLiteral("youtube-music")}});
    expectRejected("services empty", {{QStringLiteral("services"), QJsonArray{}}});
    {
        QJsonArray tooMany;
        for (int i = 0; i < 17; ++i) tooMany.append(QStringLiteral("svc-%1").arg(i));
        expectRejected("services > 16", {{QStringLiteral("services"), tooMany}});
    }
    expectRejected("services uppercase token", {{QStringLiteral("services"), QJsonArray{QStringLiteral("YouTube")}}});
    expectRejected("services slash token", {{QStringLiteral("services"), QJsonArray{QStringLiteral("youtube/video")}}});
    expectRejected("services consecutive dots", {{QStringLiteral("services"), QJsonArray{QStringLiteral("a..b")}}});
    expectRejected("services duplicate token", {{QStringLiteral("services"), QJsonArray{QStringLiteral("youtube"), QStringLiteral("youtube")}}});
    expectRejected("services non-string element", {{QStringLiteral("services"), QJsonArray{42}}});

    expectRejected("service_items without services", {
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("recording"), QJsonObject{{QStringLiteral("item"), QStringLiteral("video")}}}}},
    });
    expectRejected("service_items not an object", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonArray{}},
    });
    expectRejected("service_items invalid subject kind (album)", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube-music")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("album"), QJsonObject{{QStringLiteral("item"), QStringLiteral("album")}}}}},
    });
    expectRejected("service_items invalid subject kind (listing)", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("listing"), QJsonObject{{QStringLiteral("item"), QStringLiteral("video")}}}}},
    });
    expectRejected("service_items non-object entry", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("recording"), QStringLiteral("video")}}},
    });
    expectRejected("service_items unknown field", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("recording"), QJsonObject{{QStringLiteral("item"), QStringLiteral("video")}, {QStringLiteral("unknown"), true}}}}},
    });
    expectRejected("service_items missing item", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("recording"), QJsonObject{{QStringLiteral("service"), QStringLiteral("youtube")}}}}},
    });
    expectRejected("service_items invalid item token", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("recording"), QJsonObject{{QStringLiteral("item"), QStringLiteral("Bad_Item")}}}}},
    });
    expectRejected("service_items incompatible well-known item", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube-music")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("release"), QJsonObject{{QStringLiteral("item"), QStringLiteral("artist")}}}}},
    });
    expectRejected("service_items undeclared service", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube-music")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("recording"), QJsonObject{{QStringLiteral("service"), QStringLiteral("youtube")}, {QStringLiteral("item"), QStringLiteral("video")}}}}},
    });
    expectRejected("service_items non-boolean playable", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("recording"), QJsonObject{{QStringLiteral("item"), QStringLiteral("video")}, {QStringLiteral("playable"), QStringLiteral("yes")}}}}},
    });
    expectRejected("service_items playable on release", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("youtube-music")}},
        {QStringLiteral("service_items"), QJsonObject{{QStringLiteral("release"), QJsonObject{{QStringLiteral("item"), QStringLiteral("album")}, {QStringLiteral("playable"), true}}}}},
    });
    expectRejected("service_items both recording and track without playable", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("qobuz")}},
        {QStringLiteral("service_items"), QJsonObject{
            {QStringLiteral("recording"), QJsonObject{{QStringLiteral("item"), QStringLiteral("recording")}}},
            {QStringLiteral("track"), QJsonObject{{QStringLiteral("item"), QStringLiteral("track")}}},
        }},
    });
    expectRejected("service_items both recording and track marked playable", {
        {QStringLiteral("services"), QJsonArray{QStringLiteral("qobuz")}},
        {QStringLiteral("service_items"), QJsonObject{
            {QStringLiteral("recording"), QJsonObject{{QStringLiteral("item"), QStringLiteral("recording")}, {QStringLiteral("playable"), true}}},
            {QStringLiteral("track"), QJsonObject{{QStringLiteral("item"), QStringLiteral("track")}, {QStringLiteral("playable"), true}}},
        }},
    });
}

void ExtensionHostTest::manifestSettingsValidation()
{
    // 1. Validate the shipped sample manifest directly.
    const QString samplePath = QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_preferences_sample.extension.json"));
    const auto sample = ExtensionManifestReader::read(samplePath.toStdString());
    QVERIFY2(sample.valid, sample.status.message.c_str());
    QCOMPARE(sample.status.id, std::string("example.preferences"));
    QCOMPARE(sample.status.settings.size(), std::size_t(4));
    QCOMPARE(sample.status.settings[0].type, ExtensionSettingType::Bool);
    QCOMPARE(sample.status.settings[1].type, ExtensionSettingType::Choice);
    QCOMPARE(sample.status.settings[1].options.size(), std::size_t(3));
    QCOMPARE(sample.status.settings[2].type, ExtensionSettingType::Int);
    QCOMPARE(sample.status.settings[2].min, 10);
    QCOMPARE(sample.status.settings[2].max, 200);
    QCOMPARE(sample.status.settings[2].step, 10);
    QCOMPARE(sample.status.settings[3].type, ExtensionSettingType::Text);
    QVERIFY(sample.status.settings[3].description.empty());
    QCOMPARE(sample.status.settings[3].maxLength, 16);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString exe = dir.filePath(QStringLiteral("dummy.sh"));
    {
        QFile f(exe);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("#!/bin/sh\nexit 0\n");
    }
    QVERIFY(QFile::setPermissions(exe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

    auto readWithSettings = [&](const QJsonValue &settingsVal) -> ExtensionManifest {
        QJsonObject obj{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), QStringLiteral("example.settings.test")},
            {QStringLiteral("name"), QStringLiteral("Settings Test")},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), exe},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions")}},
        };
        if (!settingsVal.isUndefined()) obj.insert(QStringLiteral("settings"), settingsVal);
        const QString path = dir.filePath(QStringLiteral("example.settings.test.extension.json"));
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return {};
        f.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        f.close();
        return ExtensionManifestReader::read(path.toStdString());
    };

    // 2. Boundary acceptance: 24 fields, 48-char key, 80-char label, 240-char description,
    //    24 choice options with 64-char id, 256 UTF-8 byte text.
    {
        QJsonArray maxFields;
        QJsonArray maxOptions;
        for (int i = 0; i < 24; ++i) {
            const QString id = QStringLiteral("opt_%1_").arg(i, 2, 10, QLatin1Char('0'))
                + QString(57, QLatin1Char('a'));
            QCOMPARE(id.size(), 64);
            maxOptions.append(QJsonObject{{QStringLiteral("id"), id}, {QStringLiteral("label"), QString(80, QLatin1Char('L'))}});
        }
        const QString maxKey(48, QLatin1Char('k'));
        maxFields.append(QJsonObject{
            {QStringLiteral("key"), maxKey},
            {QStringLiteral("type"), QStringLiteral("choice")},
            {QStringLiteral("label"), QString(80, QLatin1Char('X'))},
            {QStringLiteral("description"), QString(240, QLatin1Char('D'))},
            {QStringLiteral("default"), maxOptions.first().toObject().value(QStringLiteral("id")).toString()},
            {QStringLiteral("options"), maxOptions},
        });
        // 85 * 3-byte UTF-8 chars + 1 ASCII char = 256 UTF-8 bytes exactly.
        const QString utf8Max = QString(85, QChar(0x3042)) + QLatin1Char('z');
        QCOMPARE(utf8Max.toUtf8().size(), 256);
        maxFields.append(QJsonObject{
            {QStringLiteral("key"), QStringLiteral("utf8_text-1")},
            {QStringLiteral("type"), QStringLiteral("text")},
            {QStringLiteral("label"), QStringLiteral("UTF-8 Text")},
            {QStringLiteral("default"), utf8Max},
            {QStringLiteral("max_length"), 256},
        });
        for (int i = 2; i < 24; ++i) {
            maxFields.append(QJsonObject{
                {QStringLiteral("key"), QStringLiteral("flag_%1").arg(i)},
                {QStringLiteral("type"), QStringLiteral("bool")},
                {QStringLiteral("label"), QStringLiteral("Flag %1").arg(i)},
                {QStringLiteral("default"), false},
            });
        }
        const auto m = readWithSettings(maxFields);
        QVERIFY2(m.valid, m.status.message.c_str());
        QCOMPARE(m.status.settings.size(), std::size_t(24));
    }

    // 3. Reject out-of-bounds, bad types, duplicates, unknown fields, and secrets.
    auto expectBad = [&](const char *label, const QJsonValue &val) {
        const auto m = readWithSettings(val);
        QVERIFY2(!m.valid, label);
        QCOMPARE(m.status.state, ExtensionStatus::State::Refused);
    };

    expectBad("settings not an array", QJsonObject{});
    {
        QJsonArray over24;
        for (int i = 0; i < 25; ++i) {
            over24.append(QJsonObject{
                {QStringLiteral("key"), QStringLiteral("k_%1").arg(i)},
                {QStringLiteral("type"), QStringLiteral("bool")},
                {QStringLiteral("label"), QStringLiteral("L")},
                {QStringLiteral("default"), false},
            });
        }
        expectBad("more than 24 settings", over24);
    }
    expectBad("duplicate key", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("dup")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("A")}, {QStringLiteral("default"), true}},
        QJsonObject{{QStringLiteral("key"), QStringLiteral("dup")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("B")}, {QStringLiteral("default"), false}},
    });
    expectBad("key empty", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("A")}, {QStringLiteral("default"), true}},
    });
    expectBad("key > 48", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QString(49, QLatin1Char('a'))}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("A")}, {QStringLiteral("default"), true}},
    });
    expectBad("key invalid char (dot)", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("bad.key")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("A")}, {QStringLiteral("default"), true}},
    });
    expectBad("secret key password", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("user_password")}, {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("label"), QStringLiteral("Password")}, {QStringLiteral("default"), QStringLiteral("")}},
    });
    expectBad("secret key api_key", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("api_key")}, {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("label"), QStringLiteral("API Key")}, {QStringLiteral("default"), QStringLiteral("")}},
    });
    expectBad("secret key oauth_token", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("oauth_token")}, {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("label"), QStringLiteral("Token")}, {QStringLiteral("default"), QStringLiteral("")}},
    });
    expectBad("unsupported type secret", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("auth")}, {QStringLiteral("type"), QStringLiteral("secret")},
                    {QStringLiteral("label"), QStringLiteral("Auth")}, {QStringLiteral("default"), QStringLiteral("")}},
    });
    expectBad("unknown scope field", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("flag")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("Flag")}, {QStringLiteral("default"), true},
                    {QStringLiteral("scope"), QStringLiteral("connection")}},
    });
    expectBad("label > 80", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("flag")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QString(81, QLatin1Char('a'))}, {QStringLiteral("default"), true}},
    });
    expectBad("label > 80 UTF-8 bytes", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("flag")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QString(27, QChar(0x754c))}, {QStringLiteral("default"), true}},
    });
    expectBad("description > 240", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("flag")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("Flag")},
                    {QStringLiteral("description"), QString(241, QLatin1Char('d'))},
                    {QStringLiteral("default"), true}},
    });
    expectBad("bool non-bool default", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("flag")}, {QStringLiteral("type"), QStringLiteral("bool")},
                    {QStringLiteral("label"), QStringLiteral("Flag")}, {QStringLiteral("default"), 1}},
    });
    expectBad("choice empty options", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("mode")}, {QStringLiteral("type"), QStringLiteral("choice")},
                    {QStringLiteral("label"), QStringLiteral("Mode")}, {QStringLiteral("default"), QStringLiteral("a")},
                    {QStringLiteral("options"), QJsonArray{}}},
    });
    {
        QJsonArray over24Opts;
        for (int i = 0; i < 25; ++i) {
            over24Opts.append(QJsonObject{{QStringLiteral("id"), QStringLiteral("o%1").arg(i)},
                                          {QStringLiteral("label"), QStringLiteral("Option %1").arg(i)}});
        }
        expectBad("choice > 24 options", QJsonArray{
            QJsonObject{{QStringLiteral("key"), QStringLiteral("mode")}, {QStringLiteral("type"), QStringLiteral("choice")},
                        {QStringLiteral("label"), QStringLiteral("Mode")}, {QStringLiteral("default"), QStringLiteral("o0")},
                        {QStringLiteral("options"), over24Opts}},
        });
    }
    expectBad("choice duplicate option id", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("mode")}, {QStringLiteral("type"), QStringLiteral("choice")},
                    {QStringLiteral("label"), QStringLiteral("Mode")}, {QStringLiteral("default"), QStringLiteral("a")},
                    {QStringLiteral("options"), QJsonArray{
                        QJsonObject{{QStringLiteral("id"), QStringLiteral("a")}, {QStringLiteral("label"), QStringLiteral("A")}},
                        QJsonObject{{QStringLiteral("id"), QStringLiteral("a")}, {QStringLiteral("label"), QStringLiteral("A2")}},
                    }}},
    });
    expectBad("choice option id > 64", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("mode")}, {QStringLiteral("type"), QStringLiteral("choice")},
                    {QStringLiteral("label"), QStringLiteral("Mode")},
                    {QStringLiteral("default"), QString(65, QLatin1Char('a'))},
                    {QStringLiteral("options"), QJsonArray{
                        QJsonObject{{QStringLiteral("id"), QString(65, QLatin1Char('a'))}, {QStringLiteral("label"), QStringLiteral("A")}},
                    }}},
    });
    expectBad("choice default missing from options", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("mode")}, {QStringLiteral("type"), QStringLiteral("choice")},
                    {QStringLiteral("label"), QStringLiteral("Mode")}, {QStringLiteral("default"), QStringLiteral("missing")},
                    {QStringLiteral("options"), QJsonArray{
                        QJsonObject{{QStringLiteral("id"), QStringLiteral("a")}, {QStringLiteral("label"), QStringLiteral("A")}},
                    }}},
    });
    expectBad("int missing bounds", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("n")}, {QStringLiteral("type"), QStringLiteral("int")},
                    {QStringLiteral("label"), QStringLiteral("N")}, {QStringLiteral("default"), 5}},
    });
    expectBad("int min > max", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("n")}, {QStringLiteral("type"), QStringLiteral("int")},
                    {QStringLiteral("label"), QStringLiteral("N")}, {QStringLiteral("default"), 5},
                    {QStringLiteral("min"), 10}, {QStringLiteral("max"), 5}},
    });
    expectBad("int float default", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("n")}, {QStringLiteral("type"), QStringLiteral("int")},
                    {QStringLiteral("label"), QStringLiteral("N")}, {QStringLiteral("default"), 5.5},
                    {QStringLiteral("min"), 0}, {QStringLiteral("max"), 10}},
    });
    expectBad("int unaligned step default", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("n")}, {QStringLiteral("type"), QStringLiteral("int")},
                    {QStringLiteral("label"), QStringLiteral("N")}, {QStringLiteral("default"), 15},
                    {QStringLiteral("min"), 10}, {QStringLiteral("max"), 100}, {QStringLiteral("step"), 10}},
    });
    expectBad("text max_length > 256", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("t")}, {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("label"), QStringLiteral("T")}, {QStringLiteral("default"), QStringLiteral("")},
                    {QStringLiteral("max_length"), 257}},
    });
    expectBad("text default > 256 UTF-8 bytes", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("t")}, {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("label"), QStringLiteral("T")},
                    {QStringLiteral("default"), QString(86, QChar(0x3042))}},
    });
    expectBad("text multiline default", QJsonArray{
        QJsonObject{{QStringLiteral("key"), QStringLiteral("t")}, {QStringLiteral("type"), QStringLiteral("text")},
                    {QStringLiteral("label"), QStringLiteral("T")}, {QStringLiteral("default"), QStringLiteral("a\nb")}},
    });
}

void ExtensionHostTest::extensionSettingsPersistenceUpgradeAndRestart()
{
    Fixture fx;
    const QString prefsFixture = QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_preferences_fixture.py"));
    const QString samplePath = QFileInfo(fixturePath()).dir().filePath(QStringLiteral("extension_preferences_sample.extension.json"));
    QVERIFY2(QFileInfo(prefsFixture).isExecutable(), qPrintable(prefsFixture));

    // Install declaring extension from the tested sample manifest.
    const QString declId = QStringLiteral("example.preferences");
    const QString declExe = fx.executable(declId);
    QVERIFY(QFile::copy(prefsFixture, declExe));
    QVERIFY(QFile::setPermissions(declExe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    QJsonObject sampleManifest;
    {
        QFile sf(samplePath);
        QVERIFY(sf.open(QIODevice::ReadOnly));
        sampleManifest = QJsonDocument::fromJson(sf.readAll()).object();
    }
    sampleManifest.insert(QStringLiteral("executable"), declExe);
    {
        QFile out(fx.manifestPath(declId));
        QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(sampleManifest).toJson(QJsonDocument::Compact);
        QCOMPARE(out.write(bytes), bytes.size());
    }

    // Install undeclared extension using the same probe executable (no settings key in manifest).
    const QString undeclId = QStringLiteral("example.undeclared");
    const QString undeclExe = fx.executable(undeclId);
    QVERIFY(QFile::copy(prefsFixture, undeclExe));
    QVERIFY(QFile::setPermissions(undeclExe, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
    {
        QJsonObject m{
            {QStringLiteral("manifest_version"), 1},
            {QStringLiteral("id"), undeclId},
            {QStringLiteral("name"), QStringLiteral("Undeclared Sample")},
            {QStringLiteral("version"), QStringLiteral("1.0")},
            {QStringLiteral("executable"), undeclExe},
            {QStringLiteral("args"), QJsonArray{QStringLiteral("--id"), undeclId, QStringLiteral("--version"), QStringLiteral("1.0")}},
            {QStringLiteral("protocol_versions"), QJsonArray{1}},
            {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions")}},
            {QStringLiteral("actions"), QJsonArray{QJsonObject{
                {QStringLiteral("id"), QStringLiteral("inspect-settings")},
                {QStringLiteral("label"), QStringLiteral("Inspect settings")},
                {QStringLiteral("placement"), QStringLiteral("extensions-menu")},
                {QStringLiteral("input"), QStringLiteral("none")},
            }}},
        };
        QFile out(fx.manifestPath(undeclId));
        QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(m).toJson(QJsonDocument::Compact);
        QCOMPARE(out.write(bytes), bytes.size());
    }

    QVERIFY(fx.start());

    // 1. Offline inspection, edit, validation rejection, and reset while disabled (zero launches).
    const std::string declIdStd = declId.toStdString();
    QCOMPARE(fx.status(declId)->state, ExtensionStatus::State::Disabled);
    const auto initial = fx.host->extensionSettings(declIdStd);
    QVERIFY(initial.ok);
    QCOMPARE(initial.snapshot.extensionId, declIdStd);
    QCOMPARE(initial.snapshot.settings.size(), std::size_t(4));
    QCOMPARE(initial.snapshot.restartRequired, false);
    QCOMPARE(muzaiten::jsonqt::boolField(initial.snapshot.values, "prefer_high_quality"), true);
    QCOMPARE(muzaiten::jsonqt::qstr(initial.snapshot.values, "preferred_codec"), QStringLiteral("opus"));
    QCOMPARE(muzaiten::jsonqt::intField(initial.snapshot.values, "catalogue_page_size"), 50);
    QCOMPARE(muzaiten::jsonqt::qstr(initial.snapshot.values, "content_region"), QStringLiteral(""));
    QCOMPARE(fx.launches(declId), 0);

    // Invalid updates are rejected atomically without mutating disk.
    QVERIFY(!fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"unknown_key", true}}).ok);
    QVERIFY(!fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"prefer_high_quality", "yes"}}).ok);
    QVERIFY(!fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"preferred_codec", "flac"}}).ok);
    QVERIFY(!fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"catalogue_page_size", 55}}).ok);
    QVERIFY(!fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"catalogue_page_size", 250}}).ok);
    QVERIFY(!fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"content_region", std::string(17, 'x')}}).ok);
    QVERIFY(!fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"content_region", "US\nJP"}}).ok);

    QStringList changedEvents;
    auto settingsConn = fx.host->extensionSettingsChanged.connectScoped(
        [&](const std::string &id) { changedEvents.append(QString::fromStdString(id)); });

    const auto updated = fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{
        {"prefer_high_quality", false},
        {"preferred_codec", "aac"},
        {"catalogue_page_size", 120},
        {"content_region", "JP"},
    });
    QVERIFY2(updated.ok, updated.errorMessage.c_str());
    QCOMPARE(updated.snapshot.restartRequired, false);
    QCOMPARE(muzaiten::jsonqt::qstr(updated.snapshot.values, "preferred_codec"), QStringLiteral("aac"));
    QCOMPARE(muzaiten::jsonqt::intField(updated.snapshot.values, "catalogue_page_size"), 120);
    QCOMPARE(changedEvents, QStringList{declId});
    QCOMPARE(fx.launches(declId), 0);

    // Persisted in isolated host-owned per-extension JSON file, not in state.sqlite.
    const QString storeDir = QDir(QFileInfo(QString::fromStdString(fx.paths.outboxPath)).absolutePath()).filePath(QStringLiteral("extension-settings"));
    const QString storeFile = QString::fromStdString(ExtensionSettings::storeFilePath(storeDir.toStdString(), declIdStd));
    QVERIFY(QFileInfo::exists(storeFile));
    QVERIFY(fx.settings->setting("extensions/settings/" + declIdStd).empty());

    // Offline reset while disabled clears overrides and returns defaults.
    const auto resetOffline = fx.host->resetExtensionSettings(declIdStd);
    QVERIFY(resetOffline.ok);
    QCOMPARE(resetOffline.snapshot.restartRequired, false);
    QCOMPARE(muzaiten::jsonqt::qstr(resetOffline.snapshot.values, "preferred_codec"), QStringLiteral("opus"));
    QVERIFY(!QFileInfo::exists(storeFile));
    QCOMPARE(fx.launches(declId), 0);

    // Set non-default values before first startup so helper receives them at session open.
    QVERIFY(fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{
        {"prefer_high_quality", false},
        {"preferred_codec", "aac"},
        {"catalogue_page_size", 100},
        {"content_region", "DE"},
    }).ok);

    // 2. Enable and invoke action: declaring helper gets settings in hello; undeclared does not.
    auto invokeInspect = [&](const QString &extId) -> QJsonObject {
        QVector<Async::Result<ActionResult>> replies;
        fx.host->invokeAction(extId.toStdString(), "inspect-settings", {}, [&](Async::Result<ActionResult> r) {
            replies.append(std::move(r));
        });
        if (!QTest::qWaitFor([&] { return !replies.isEmpty(); }, 5000)) return {};
        if (!replies.first().ok()) return {};
        return QJsonDocument::fromJson(QByteArray::fromStdString(replies.first().value->message)).object();
    };

    QVERIFY(fx.accepted(QStringLiteral("enable"), declId));
    QVERIFY(fx.accepted(QStringLiteral("enable"), undeclId));

    const QJsonObject firstObserved = invokeInspect(declId);
    QCOMPARE(firstObserved.value(QStringLiteral("has_settings")).toBool(), true);
    QCOMPARE(firstObserved.value(QStringLiteral("settings")).toObject().value(QStringLiteral("preferred_codec")).toString(),
             QStringLiteral("aac"));
    QCOMPARE(firstObserved.value(QStringLiteral("settings")).toObject().value(QStringLiteral("catalogue_page_size")).toInt(), 100);
    QCOMPARE(firstObserved.value(QStringLiteral("settings")).toObject().value(QStringLiteral("content_region")).toString(),
             QStringLiteral("DE"));
    QCOMPARE(fx.launches(declId), 1);

    const QJsonObject undeclObserved = invokeInspect(undeclId);
    QCOMPARE(undeclObserved.value(QStringLiteral("has_settings")).toBool(), false);
    QVERIFY(undeclObserved.value(QStringLiteral("settings")).isNull());

    // 3. Running helper: edit sets restart_required=true without restarting helper; reverting clears it.
    QCOMPARE(fx.host->extensionSettings(declIdStd).snapshot.restartRequired, false);
    const auto liveEdit = fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"preferred_codec", "auto"}});
    QVERIFY(liveEdit.ok);
    QCOMPARE(liveEdit.snapshot.restartRequired, true);
    QCOMPARE(fx.launches(declId), 1);
    QCOMPARE(fx.host->extensionSettings(declIdStd).snapshot.restartRequired, true);

    // Active helper still holds original startup values (apply on next start).
    const QJsonObject stillOld = invokeInspect(declId);
    QCOMPARE(stillOld.value(QStringLiteral("settings")).toObject().value(QStringLiteral("preferred_codec")).toString(),
             QStringLiteral("aac"));
    QCOMPARE(fx.launches(declId), 1);

    // Reverting to delivered value clears restart_required.
    const auto reverted = fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{{"preferred_codec", "aac"}});
    QVERIFY(reverted.ok);
    QCOMPARE(reverted.snapshot.restartRequired, false);

    // Apply new edit, then restart helper (disable -> enable -> invoke) to verify next start delivers it.
    QVERIFY(fx.host->setExtensionSettings(declIdStd, muzaiten::native::Json{
        {"preferred_codec", "auto"},
        {"catalogue_page_size", 180},
    }).snapshot.restartRequired);
    QVERIFY(fx.accepted(QStringLiteral("disable"), declId));
    QVERIFY(QTest::qWaitFor([&] { return fx.status(declId)->state == ExtensionStatus::State::Disabled; }, 5000));
    QCOMPARE(fx.host->extensionSettings(declIdStd).snapshot.restartRequired, false);
    QVERIFY(fx.accepted(QStringLiteral("enable"), declId));
    const QJsonObject secondObserved = invokeInspect(declId);
    QCOMPARE(fx.launches(declId), 2);
    QCOMPARE(secondObserved.value(QStringLiteral("settings")).toObject().value(QStringLiteral("preferred_codec")).toString(),
             QStringLiteral("auto"));
    QCOMPARE(secondObserved.value(QStringLiteral("settings")).toObject().value(QStringLiteral("catalogue_page_size")).toInt(), 180);
    QCOMPARE(fx.host->extensionSettings(declIdStd).snapshot.restartRequired, false);

    // 4. Safe upgrade defaults: remove "auto" choice, narrow int max to 100, add a new field, drop content_region.
    QJsonObject upgradedManifest = sampleManifest;
    upgradedManifest.insert(QStringLiteral("version"), QStringLiteral("2.0"));
    upgradedManifest.insert(QStringLiteral("args"), QJsonArray{QStringLiteral("--id"), declId, QStringLiteral("--version"), QStringLiteral("2.0")});
    upgradedManifest.insert(QStringLiteral("settings"), QJsonArray{
        QJsonObject{
            {QStringLiteral("key"), QStringLiteral("prefer_high_quality")},
            {QStringLiteral("type"), QStringLiteral("bool")},
            {QStringLiteral("label"), QStringLiteral("Prefer higher stream quality")},
            {QStringLiteral("default"), true},
        },
        QJsonObject{
            {QStringLiteral("key"), QStringLiteral("preferred_codec")},
            {QStringLiteral("type"), QStringLiteral("choice")},
            {QStringLiteral("label"), QStringLiteral("Preferred audio codec")},
            {QStringLiteral("default"), QStringLiteral("opus")},
            {QStringLiteral("options"), QJsonArray{
                QJsonObject{{QStringLiteral("id"), QStringLiteral("opus")}, {QStringLiteral("label"), QStringLiteral("Opus")}},
            }},
        },
        QJsonObject{
            {QStringLiteral("key"), QStringLiteral("catalogue_page_size")},
            {QStringLiteral("type"), QStringLiteral("int")},
            {QStringLiteral("label"), QStringLiteral("Catalogue page size")},
            {QStringLiteral("default"), 40},
            {QStringLiteral("min"), 10},
            {QStringLiteral("max"), 100},
            {QStringLiteral("step"), 10},
        },
        QJsonObject{
            {QStringLiteral("key"), QStringLiteral("enable_prefetch_hints")},
            {QStringLiteral("type"), QStringLiteral("bool")},
            {QStringLiteral("label"), QStringLiteral("Enable prefetch hints")},
            {QStringLiteral("default"), true},
        },
    });
    {
        QFile out(fx.manifestPath(declId));
        QVERIFY(out.open(QIODevice::WriteOnly | QIODevice::Truncate));
        const QByteArray bytes = QJsonDocument(upgradedManifest).toJson(QJsonDocument::Compact);
        QCOMPARE(out.write(bytes), bytes.size());
    }
    QVERIFY(fx.update(declId));

    const auto afterUpgrade = fx.host->extensionSettings(declIdStd);
    QVERIFY(afterUpgrade.ok);
    // Still-valid override survives upgrade:
    QCOMPARE(muzaiten::jsonqt::boolField(afterUpgrade.snapshot.values, "prefer_high_quality"), false);
    // Removed choice ("auto") and out-of-range int (180 > 100) safely fall back to v2 defaults:
    QCOMPARE(muzaiten::jsonqt::qstr(afterUpgrade.snapshot.values, "preferred_codec"), QStringLiteral("opus"));
    QCOMPARE(muzaiten::jsonqt::intField(afterUpgrade.snapshot.values, "catalogue_page_size"), 40);
    // Newly added field gets its v2 default; removed field is omitted:
    QCOMPARE(muzaiten::jsonqt::boolField(afterUpgrade.snapshot.values, "enable_prefetch_hints"), true);
    QVERIFY(!afterUpgrade.snapshot.values.contains("content_region"));

    const QJsonObject upgradedObserved = invokeInspect(declId);
    QCOMPARE(upgradedObserved.value(QStringLiteral("settings")).toObject(), toQObj(afterUpgrade.snapshot.values));

    // 5. Corrupt persisted file falls back safely to defaults and can be reset cleanly.
    {
        QFile corrupt(storeFile);
        QVERIFY(corrupt.open(QIODevice::WriteOnly | QIODevice::Truncate));
        corrupt.write("{corrupt-json");
    }
    const auto recovered = fx.host->extensionSettings(declIdStd);
    QVERIFY(recovered.ok);
    QCOMPARE(muzaiten::jsonqt::boolField(recovered.snapshot.values, "prefer_high_quality"), true);
    QVERIFY(fx.host->resetExtensionSettings(declIdStd).ok);
    QVERIFY(!QFileInfo::exists(storeFile));
}

void ExtensionHostTest::replaceProcessDuringIdleStoppingDrainsIdleMediaRequests()
{
    Fixture fx;
    QVERIFY(fx.directory.isValid());
    fx.timing.maintenanceMs = 20;
    fx.timing.idleMs = 150;
    const QString id = QStringLiteral("example.idlereplace");
    QVERIFY(fx.add(id, {}, QJsonArray{QStringLiteral("work.status")}));
    QVERIFY(fx.start());
    QVERIFY(fx.host->setEnabled(id.toStdString(), true));

    Track track;
    track.path = MediaRef{id.toStdString(), "song-1"}.toUri();
    track.title = "Song 1";

    // Start the helper via an initial media.resolve so it becomes Ready.
    std::optional<Async::Result<PlayableSource>> initial;
    fx.host->resolver().resolve(track, ResolvePurpose::Play, [&](auto r) { initial = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return initial.has_value(); }, 5000));
    QVERIFY2(initial->ok(), initial->error.code.c_str());

    auto *proc = fx.host->processForTest(id.toStdString());
    QVERIFY(proc != nullptr);
    QElapsedTimer waitIdle;
    waitIdle.start();
    while (!proc->stopping() && waitIdle.elapsed() < 3000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
    QVERIFY2(proc->stopping(), "Expected helper to enter idleStopping window");

    // Queue media.resolve during idleStopping, then immediately trigger replaceProcess().
    std::optional<Async::Result<PlayableSource>> queuedDuringIdleStop;
    fx.host->resolver().resolve(track, ResolvePurpose::Play, [&](auto r) { queuedDuringIdleStop = std::move(r); });
    QVERIFY2(fx.host->setEnabled(id.toStdString(), true, false, {"work.status"}),
             fx.host->lastError().c_str());

    QVERIFY(QTest::qWaitFor([&] { return queuedDuringIdleStop.has_value(); }, 5000));
    QCOMPARE(queuedDuringIdleStop->status, Async::Status::Failed);
    QCOMPARE(queuedDuringIdleStop->error.code, std::string("extension_unavailable"));

    // Subsequent media.resolve must NOT deadlock in idleStopping.
    std::optional<Async::Result<PlayableSource>> afterReplace;
    fx.host->resolver().resolve(track, ResolvePurpose::Play, [&](auto r) { afterReplace = std::move(r); });
    QVERIFY(QTest::qWaitFor([&] { return afterReplace.has_value(); }, 5000));
    QVERIFY2(afterReplace->ok(), afterReplace->error.code.c_str());
}

void ExtensionHostTest::fingerprintIncludesScriptArgsAndCacheInvalidatesOnChange()
{
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString scriptPath = dir.filePath(QStringLiteral("helper.py"));
    const QString manifestPath = dir.filePath(QStringLiteral("example.script.extension.json"));

    auto writeBytes = [](const QString &path, const QByteArray &data) {
        QFile f(path);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) return false;
        return f.write(data) == data.size();
    };
    QVERIFY(writeBytes(scriptPath, "print('v1')\n"));
    const QJsonObject manifestObj{
        {QStringLiteral("manifest_version"), 1},
        {QStringLiteral("id"), QStringLiteral("example.script")},
        {QStringLiteral("name"), QStringLiteral("Script Fixture")},
        {QStringLiteral("version"), QStringLiteral("1.0")},
        {QStringLiteral("executable"), QStringLiteral("/usr/bin/python3")},
        {QStringLiteral("args"), QJsonArray{QStringLiteral("-u"), QStringLiteral("helper.py")}},
        {QStringLiteral("protocol_versions"), QJsonArray{1}},
        {QStringLiteral("capabilities"), QJsonArray{QStringLiteral("actions")}},
    };
    QVERIFY(writeBytes(manifestPath, QJsonDocument(manifestObj).toJson(QJsonDocument::Compact)));

#ifdef Q_OS_UNIX
    // Backdate script mtime by 10 seconds to exercise the steady-state SHA-256 cache hit path.
    struct utimbuf past{std::time(nullptr) - 10, std::time(nullptr) - 10};
    ::utime(QFile::encodeName(scriptPath).constData(), &past);
#endif

    const auto firstRead = ExtensionManifestReader::read(manifestPath.toStdString());
    QVERIFY2(firstRead.valid, firstRead.status.message.c_str());
    const auto secondRead = ExtensionManifestReader::read(manifestPath.toStdString());
    QVERIFY(secondRead.valid);
    QCOMPARE(secondRead.fingerprint, firstRead.fingerprint);

    // Same-length in-place modification immediately invalidates cached fingerprint.
    QVERIFY(writeBytes(scriptPath, "print('v2')\n"));
    const auto thirdRead = ExtensionManifestReader::read(manifestPath.toStdString());
    QVERIFY(thirdRead.valid);
    QVERIFY(thirdRead.fingerprint != firstRead.fingerprint);

    // Immediate second same-length write (within coarse timer tick) also invalidates.
    QVERIFY(writeBytes(scriptPath, "print('v3')\n"));
    const auto fourthRead = ExtensionManifestReader::read(manifestPath.toStdString());
    QVERIFY(fourthRead.valid);
    QVERIFY(fourthRead.fingerprint != thirdRead.fingerprint);
}

void ExtensionHostTest::artworkPinRootAllowsSymlinkedAncestorAndRejectsSymlinkLeaf()
{
#ifndef Q_OS_UNIX
    QSKIP("Symlink pinRoot test requires POSIX");
#else
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString realBase = dir.filePath(QStringLiteral("real"));
    const QString realCache = QDir(realBase).filePath(QStringLiteral("ext-cache"));
    QVERIFY(QDir().mkpath(realCache));

    const QString symBase = dir.filePath(QStringLiteral("sym-home"));
    QVERIFY(QFile::link(realBase, symBase));
    const QString throughSymlinkAncestor = QDir(symBase).filePath(QStringLiteral("ext-cache"));

    const ExtensionArtwork::Permit permit;
    const auto root = ExtensionArtwork::pinRoot(throughSymlinkAncestor.toStdString(), permit);
    QVERIFY2(root != nullptr, "pinRoot must succeed when an ancestor directory is a symlink");
    QVERIFY(ExtensionArtwork::rootMatchesPath(*root, throughSymlinkAncestor.toStdString()));
    QVERIFY(ExtensionArtwork::rootMatchesPath(*root, realCache.toStdString()));

    // A symlink at the cache directory leaf itself must still be rejected.
    const QString symLeaf = dir.filePath(QStringLiteral("leaf-link"));
    QVERIFY(QFile::link(realCache, symLeaf));
    QVERIFY(ExtensionArtwork::pinRoot(symLeaf.toStdString(), permit) == nullptr);
#endif
}

void ExtensionHostTest::secretsWipeAndPassphraseAreCowSafeAndGuardDeleteIfEqual()
{
    // 1. Owned std::string is zeroed in place.
    std::string ownedBytes("secret-value-1234", 17);
    QVERIFY(ownedBytes[0] == 's');
    ExtensionSecrets::wipe(ownedBytes);
    QVERIFY(ownedBytes.empty());

    // 2. Copying a std::string creates an independent buffer; wiping one does not touch the other.
    std::string original("shared-token-9876", 17);
    std::string copy = original;
    ExtensionSecrets::wipe(copy);
    QVERIFY(copy.empty());
    QCOMPARE(original, std::string("shared-token-9876"));
    ExtensionSecrets::wipe(original);
    QVERIFY(original.empty());

    // 3. Passphrase stores bytes in locked Sensitive storage and wipes owned std::string cleanly.
    std::string ownedPass("vault-pass-42");
    const auto value = ExtensionSecrets::passphrase(std::move(ownedPass));
    QVERIFY(value != nullptr);
    QCOMPARE(value->bytes, std::string("vault-pass-42"));

    // 4. DeleteIfEqual on SessionMemory returns Unsupported instead of crashing.
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const std::string dirStd = dir.path().toStdString();
    ExtensionSecrets secrets({dirStd}, dirStd, ExtensionSecretBackend::SessionMemory);
    std::optional<ExtensionSecrets::Result> observed;
    secrets.request("example.ext", "fp", "conn",
                    "slot", ExtensionSecrets::Operation::DeleteIfEqual,
                    "val", muzaiten::native::Deadline(1000), [] { return true; },
                    [&](ExtensionSecrets::Result r, std::string_view) { observed = r; });
    QVERIFY(observed.has_value());
    QCOMPARE(*observed, ExtensionSecrets::Result::Unsupported);
}

QTEST_GUILESS_MAIN(ExtensionHostTest)
#include "test_extension_host.moc"
