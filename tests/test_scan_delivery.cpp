#include <sstream>
#include <any>
#include <memory>
#include <atomic>
#include <algorithm>
#include <expected>
#include <functional>
#include <vector>
#define private public
#include "runtime/ScanService.h"
#include "native/EventLoop.h"
#include "scanner/ScanPipeline.h"
#include "app/AppCore.h"
#undef private
#include "NativeSignalSpy.h"
#include "RuntimeFixture.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "TestSqlUtilQt.h"
#include "FingerprintCursorFixture.h"
#include "player/PlayerCore.h"
#include "native/EventLoop.h"
#include "scanner/ScanPipeline.h"
#include "scanner/ScanDelivery.h"

#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSemaphore>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimer>
#include <optional>

// Queued frontend scan commands reach a real runtime service and ingestion
// worker. Inline permits owning-thread setup of their isolated fixture stores.
class ScanDeliveryTest final : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void tagBatchFailureStopsScanOnce();
    void fillFailureStopsFillOnce();
    void fingerprintsAreReadOffTheWindowConnection();
    void cancelDuringFingerprintReadStartsNothing();
    void scanWritesNeverRunOnTheWindowConnection();
    void scanKeepsTheRuntimeSelection();
    void windowWriteDuringScanIsKeptAndScanCompletes();
    void cancelMarksNothingMissing();
    void viewsReceiveCommittedRows();
    void returnRestoresOnlyScanMarkedOccurrences();
    void scanAndFillUseTheSelectedStore();
    void nestedRootsShareOneScanRegardlessOfOrder_data();
    void nestedRootsShareOneScanRegardlessOfOrder();
    void availabilityAndStampRefusalsAreReported();
    void repairsPlaylistAvailabilityAfterRefusal();

private:
    bool writeWav(const QString &path);
    QStringList writeAlbum(const QString &root, int count);
    QStringList writeFiles(const QString &directory, int count);
    int countTracks(const QString &where) const;
    void startObserver(bool holdFill);
    muzaiten::native::SqliteDb &libraryConnection() const;
    Track knownTrack(const QString &path, qint64 size) const;
    void submitScan(const QString &root);
    void submitRoots(const QVector<ScanRoot> &roots);

    std::unique_ptr<QTemporaryDir> m_state;
    std::unique_ptr<RuntimeFixture> m_runtime;
    AppCore *m_core = nullptr;
    ScanService *m_service = nullptr;
    QVector<ScanOutcome> m_outcomes;
    QStringList m_notices;
    muzaiten::native::ScopedConnection m_finishedConn;
    muzaiten::native::ScopedConnection m_noticeConn;
    QHash<QByteArray, std::optional<QByteArray>> m_previous;
};

void ScanDeliveryTest::init()
{
    m_state = std::make_unique<QTemporaryDir>();
    QVERIFY(m_state->isValid());
    const auto environment = [this](const QByteArray &key, const QByteArray &value) {
        m_previous.insert(key, qEnvironmentVariableIsSet(key.constData())
            ? std::optional<QByteArray>(qgetenv(key.constData())) : std::nullopt);
        qputenv(key.constData(), value);
    };
    const QString root = m_state->filePath(QStringLiteral("state"));
    environment("MUZAITEN_STATE_ROOT", root.toUtf8());
    for (const auto &kind : {QByteArray("DATA"), QByteArray("STATE"), QByteArray("CACHE"), QByteArray("CONFIG")})
        environment("MUZAITEN_" + kind + "_DIR", QDir(root).filePath(QString::fromLatin1(kind.toLower())).toUtf8());
    environment("MUZAITEN_EXTENSIONS_PATH", {});
    environment("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    m_outcomes.clear();
    m_notices.clear();
    m_runtime = std::make_unique<RuntimeFixture>([] { return new RuntimeTest::InertPlayback; });
    QVERIFY2(m_runtime->start(), qPrintable(m_runtime->startupError()));
    m_core = &m_runtime->core();
    m_service = m_core->scanService();
}

void ScanDeliveryTest::cleanup()
{
    m_finishedConn.disconnect();
    m_noticeConn.disconnect();
    m_runtime.reset();
    m_core = nullptr;
    m_service = nullptr;
    m_state.reset();
    for (auto it = m_previous.cbegin(); it != m_previous.cend(); ++it) {
        if (it.value()) qputenv(it.key().constData(), *it.value());
        else qunsetenv(it.key().constData());
    }
    m_previous.clear();
}

bool ScanDeliveryTest::writeWav(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QDataStream data(&file);
    data.setByteOrder(QDataStream::LittleEndian);
    data.writeRawData("RIFF", 4);
    data << quint32{100};
    data.writeRawData("WAVEfmt ", 8);
    data << quint32{16} << quint16{1} << quint16{2} << quint32{44100} << quint32{176400}
         << quint16{4} << quint16{16};
    data.writeRawData("data", 4);
    data << quint32{64};
    for (int i = 0; i < 32; ++i) data << qint16{0};
    return data.status() == QDataStream::Ok;
}

QStringList ScanDeliveryTest::writeAlbum(const QString &root, int count)
{
    return writeFiles(root + QStringLiteral("/Artist/Album"), count);
}

QStringList ScanDeliveryTest::writeFiles(const QString &directory, int count)
{
    QStringList paths;
    if (!QDir().mkpath(directory)) return {};
    for (int i = 0; i < count; ++i) {
        const QString path = directory + QStringLiteral("/%1.wav").arg(i, 4, 10, QLatin1Char('0'));
        if (!writeWav(path)) return {};
        paths.append(path);
    }
    return paths;
}

int ScanDeliveryTest::countTracks(const QString &where) const
{
    auto query = libraryConnection().prepare(SqlUtil::toUtf8(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE ") + where));
    if (!query) return -1;
    auto row = query->step();
    if (!row || !*row) return -1;
    return query->columnInt(0);
}

void ScanDeliveryTest::startObserver(bool holdFill)
{
    m_outcomes.clear();
    m_notices.clear();
    m_finishedConn.disconnect();
    m_noticeConn.disconnect();
    m_finishedConn = m_runtime->client().scanFinished.connectScoped([this](const ScanOutcome &outcome) {
        m_outcomes.append(outcome);
    });
    m_noticeConn = m_runtime->host().notice.connectScoped([this](const std::string &message, int) {
        if (!message.empty()) m_notices.append(QString::fromStdString(message));
    });
    m_runtime->client().post([holdFill](AppCore &core) {
        core.scanService()->setLocalSource(!holdFill);
        if (!holdFill) core.scanService()->pumpMetadataFill();
    });
    QVERIFY(m_runtime->drain());
}

void ScanDeliveryTest::submitScan(const QString &root)
{
    m_runtime->client().post([root = root.toStdString()](AppCore &core) { core.scanService()->startScan(root); });
    QVERIFY(m_runtime->drain());
}
void ScanDeliveryTest::submitRoots(const QVector<ScanRoot> &roots)
{
    std::vector<ScanRoot> rootsStd(roots.begin(), roots.end());
    m_runtime->client().post([rootsStd = std::move(rootsStd)](AppCore &core) { core.scanService()->scanSourceRoots(rootsStd); });
    QVERIFY(m_runtime->drain());
}

// A scan accepted by this runtime writes through its worker into the library
// selected at startup, even if a fresh resolver would now select a sibling.
void ScanDeliveryTest::scanKeepsTheRuntimeSelection()
{
    const QString sibling = m_state->filePath(QStringLiteral("sibling/data"));
    QVERIFY(QDir().mkpath(sibling));
    const QString siblingFile = QDir(sibling).filePath(QStringLiteral("library.sqlite"));
    {
        Database sentinel("scan-generation-sentinel");
        QVERIFY2(sentinel.open(siblingFile.toStdString()), sentinel.lastError().c_str());
    }
    QFile sentinel(siblingFile);
    QVERIFY(sentinel.open(QIODevice::ReadOnly));
    const QByteArray before = sentinel.readAll();
    sentinel.close();
    const auto entries = QDir(sibling).entryList(QDir::Files);

    const QByteArray selected = qgetenv("MUZAITEN_DATA_DIR");
    const auto restore = qScopeGuard([selected] { qputenv("MUZAITEN_DATA_DIR", selected); });
    qputenv("MUZAITEN_DATA_DIR", sibling.toUtf8());

    const QString music = m_state->filePath(QStringLiteral("Music"));
    const auto paths = writeAlbum(music, 1);
    QCOMPARE(paths.size(), 1);
    muzaiten::test::NativeSignalSpy finished(m_service->finished);
    m_runtime->client().post([music = music.toStdString()](AppCore &core) { core.scanService()->startScan(music); });
    QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && !m_service->running(), 10000);
    const auto outcome = finished.first().first().value<ScanOutcome>();
    QVERIFY2(outcome.error.empty(), outcome.error.c_str());
    QVERIFY(!outcome.canceled);
    QCOMPARE(m_core->database()->trackForPath(paths.first().toStdString()).path, paths.first().toStdString());
    QCOMPARE(QDir(sibling).entryList(QDir::Files), entries);
    QVERIFY(sentinel.open(QIODevice::ReadOnly));
    QCOMPARE(sentinel.readAll(), before);
}

muzaiten::native::SqliteDb &ScanDeliveryTest::libraryConnection() const
{
    return m_core->database()->sqliteDb();
}

Track ScanDeliveryTest::knownTrack(const QString &path, qint64 size) const
{
    const QFileInfo info(path);
    Track track;
    track.path = path.toStdString();
    track.parentDir = info.absolutePath().toStdString();
    track.filename = info.fileName().toStdString();
    track.title = info.completeBaseName().toStdString();
    track.fileSize = size;
    track.fileMtime = info.exists() ? info.lastModified().toSecsSinceEpoch() : 1;
    return track;
}

// Claim: a tag batch that cannot be committed stops the scan and reports one
// error; nothing after it is committed or marked missing, the scan is not
// reported complete, and the connection stays usable. Rejects one modal
// warning per batch followed by "Scan complete".
void ScanDeliveryTest::tagBatchFailureStopsScanOnce()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    const QStringList paths = writeAlbum(root, 600);
    QCOMPARE(paths.size(), 600);
    Database *database = m_core->database();
    QVERIFY(database->beginTransaction());
    for (const QString &path : paths) {
        // Known and scanned with a stale size, so the scan re-reads every file.
        QVERIFY2(database->upsertTrack(knownTrack(path, -1)), database->lastError().c_str());
    }
    const QString absent = root + QStringLiteral("/Artist/Album/absent.wav");
    QVERIFY(database->upsertTrack(knownTrack(absent, 1)));
    QVERIFY(database->commitTransaction());
    ScanRoot scanRoot;
    scanRoot.name = "Music";
    scanRoot.path = root.toStdString();
    QVERIFY(database->saveScanRoot(scanRoot));
    startObserver(true);

    // In the file, so the ingestion service's connection meets it too.
    QVERIFY(libraryConnection().exec(
        "CREATE TRIGGER fail_tag_batches BEFORE UPDATE ON tracks "
        "BEGIN SELECT RAISE(ABORT, 'injected tag batch failure'); END").has_value());

    const auto enabled = database->enabledScanRoots();
    submitRoots(QVector<ScanRoot>(enabled.begin(), enabled.end()));
    QVERIFY(m_service->m_scanRun > 0);
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
    QVERIFY(m_runtime->drain());

    QCOMPARE(m_outcomes.size(), 1);
    QVERIFY(m_outcomes.first().error.contains("injected tag batch failure"));
    QVERIFY(database->scanRoots().at(0).lastError.find("injected tag batch failure") != std::string::npos);
    QVERIFY(!database->trackForPath(absent.toStdString()).missing);
    {
        auto count = libraryConnection().prepare("SELECT COUNT(*) FROM tracks WHERE file_size = -1");
        QVERIFY(count.has_value());
        auto row = count->step();
        QVERIFY(row.has_value() && *row);
        QCOMPARE(count->columnInt(0), 600);
    }

    QVERIFY(libraryConnection().exec("DROP TRIGGER fail_tag_batches").has_value());
    QVERIFY2(database->beginTransaction(), database->lastError().c_str());
    QVERIFY(database->upsertTrack(knownTrack(paths.first(), 2)));
    QVERIFY2(database->commitTransaction(), database->lastError().c_str());
}

// Claim: a background fill whose batch cannot be committed stops after one
// reported error and is not restarted against the same paths, while scan roots
// the user queued stay queued. Rejects a modal warning per batch, a fill that
// re-pumps the failing chunk forever, and a fill failure that drops the queue.
void ScanDeliveryTest::fillFailureStopsFillOnce()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    const QStringList paths = writeAlbum(root, 300);
    QCOMPARE(paths.size(), 300);
    std::vector<Track> placeholders;
    for (const QString &path : paths) placeholders.push_back(knownTrack(path, QFileInfo(path).size()));
    Database *database = m_core->database();
    QVERIFY2(database->insertEnumeratedPlaceholders(placeholders), database->lastError().c_str());
    QCOMPARE(database->enumeratedOnlyCount(), 300);
    QVERIFY(libraryConnection().exec(
        "CREATE TRIGGER fail_fill BEFORE UPDATE ON tracks "
        "BEGIN SELECT RAISE(ABORT, 'injected fill failure'); END").has_value());
    int fills = 0;
    auto fillConn = m_service->finished.connectScoped([&](const ScanOutcome &outcome) {
        if (outcome.background) ++fills;
    });
    ScanRoot queued;
    queued.id = 7;
    queued.path = root.toStdString();
    m_service->m_pendingRoots = {queued};
    startObserver(false);
    QTRY_VERIFY_WITH_TIMEOUT(fills == 1 && !m_service->m_fillActive, 20000);
    QVERIFY(m_runtime->drain());
    m_runtime->client().post([](AppCore &core) { core.scanService()->pumpMetadataFill(); });
    QVERIFY(m_runtime->drain());
    QCOMPARE(fills, 1);
    QVERIFY(!m_service->m_fillActive);
    QCOMPARE(m_outcomes.size(), 1);
    QVERIFY(m_outcomes.first().background);
    QVERIFY(m_outcomes.first().error.contains("injected fill failure"));
    QCOMPARE(database->enumeratedOnlyCount(), 300);
    QVERIFY(!m_service->m_session);
    QCOMPARE(m_service->m_pendingRoots.size(), std::size_t{1});
    QCOMPARE(m_service->m_pendingRoots.front().id, 7);
    QVERIFY(libraryConnection().exec("DROP TRIGGER fail_fill").has_value());
    QVERIFY2(database->beginTransaction(), database->lastError().c_str());
    QVERIFY2(database->commitTransaction(), database->lastError().c_str());
}

// Claim: fingerprints are read over the scan worker's own connection. Rejects
// reading them over the owning runtime's connection, where the local view
// injects an error without affecting the worker's connection.
void ScanDeliveryTest::fingerprintsAreReadOffTheWindowConnection()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    const QStringList paths = writeAlbum(root, 50);
    QCOMPARE(paths.size(), 50);
    Database *database = m_core->database();
    QVERIFY(database->beginTransaction());
    for (const QString &path : paths) {
        QVERIFY2(database->upsertTrack(knownTrack(path, QFileInfo(path).size())), database->lastError().c_str());
    }
    QVERIFY(database->commitTransaction());
    startObserver(true);
    const QString fixtureError = FingerprintCursorFixture::install(libraryConnection());
    QVERIFY2(fixtureError.isEmpty(), qPrintable(fixtureError));

    submitScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
    QVERIFY(m_runtime->drain());
    QCOMPARE(m_outcomes.size(), 1);
    QVERIFY2(m_outcomes.first().error.empty(), m_outcomes.first().error.c_str());
    QCOMPARE(m_outcomes.first().indexed, 0);
    QCOMPARE(m_outcomes.first().skipped, 50);
}

// Regression guard: a scan canceled while its fingerprints load enumerates and
// writes nothing, and no second scan starts until the first has ended.
void ScanDeliveryTest::cancelDuringFingerprintReadStartsNothing()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    QCOMPARE(writeAlbum(root, 50).size(), 50);
    startObserver(true);
    auto gate = std::make_shared<QSemaphore>();
    auto entered = std::make_shared<std::atomic_bool>(false);
    const auto release = qScopeGuard([gate] { gate->release(); });
    auto admission = m_service->busyChanged.connectScoped([&](bool active) {
        if (!active || !m_service->m_scan) return;
        auto load = m_service->m_scan->m_options.loadFingerprints;
        m_service->m_scan->m_options.loadFingerprints = [load = std::move(load), gate, entered]() {
            entered->store(true);
            if (!gate->tryAcquire(1, 10000))
                return std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string>(
                    std::unexpected(std::string("Fingerprint fixture gate timed out")));
            return load();
        };
    });
    m_runtime->client().post([root = root.toStdString()](AppCore &core) {
        core.scanService()->startScan(root);
        core.scanService()->cancel();
        core.scanService()->startScan(root);
    });
    QVERIFY(m_runtime->drain());
    QTRY_VERIFY(entered->load());
    admission.disconnect();
    QTRY_VERIFY(m_notices.contains(QStringLiteral("A scan is already running")));
    gate->release();
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
    QVERIFY(m_runtime->drain());
    QCOMPARE(m_core->database()->enumeratedOnlyCount(), 0);
    QCOMPARE(m_outcomes.size(), 1);
    QVERIFY(m_outcomes.first().canceled);

    submitScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
    QVERIFY(m_runtime->drain());
    QCOMPARE(m_core->database()->enumeratedOnlyCount(), 50);
}

// Claim: scan and fill writes use the ingestion connection: placeholders,
// re-read tags, missing marks, root stamps and filled tags all commit there.
// Rejects writes through the owning runtime's connection, where local triggers
// abort every write to tracks or scan_roots.
void ScanDeliveryTest::scanWritesNeverRunOnTheWindowConnection()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    const QStringList fresh = writeAlbum(root, 600);
    QCOMPARE(fresh.size(), 600);
    const QStringList changed = writeFiles(root + QStringLiteral("/Artist/Known"), 3);
    QCOMPARE(changed.size(), 3);
    Database *database = m_core->database();
    QVERIFY(database->beginTransaction());
    for (const QString &path : changed) QVERIFY(database->upsertTrack(knownTrack(path, -1)));
    const QString gone = root + QStringLiteral("/Artist/Known/gone.wav");
    QVERIFY(database->upsertTrack(knownTrack(gone, 1)));
    QVERIFY(database->commitTransaction());
    ScanRoot scanRoot;
    scanRoot.name = "Music";
    scanRoot.path = root.toStdString();
    QVERIFY(database->saveScanRoot(scanRoot));
    startObserver(false);

    for (const QString &statement : {QStringLiteral("INSERT ON main.tracks"), QStringLiteral("UPDATE ON main.tracks"),
                                     QStringLiteral("UPDATE ON main.scan_roots")}) {
        const QString name = QStringLiteral("window_write_%1").arg(QString(statement).replace(QRegularExpression(QStringLiteral("\\W")), QStringLiteral("_")));
        auto res = libraryConnection().exec(SqlUtil::toUtf8(
            QStringLiteral("CREATE TEMP TRIGGER %1 BEFORE %2 BEGIN SELECT RAISE(ABORT, 'scan write on the window connection'); END")
                .arg(name, statement)));
        QVERIFY2(res.has_value(), res.error().c_str());
    }

    const auto enabled = database->enabledScanRoots();
    submitRoots(QVector<ScanRoot>(enabled.begin(), enabled.end()));
    QVERIFY(m_service->m_scanRun > 0);
    QTRY_VERIFY_WITH_TIMEOUT(std::ranges::any_of(m_outcomes, [](const ScanOutcome &o) {
        return o.drained || !o.error.empty();
    }), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive && !m_service->m_fillActive, 20000);
    QVERIFY(m_runtime->drain());

    for (const auto &outcome : m_outcomes) {
        QVERIFY2(outcome.error.empty(), outcome.error.c_str());
    }
    QVERIFY(std::ranges::any_of(m_outcomes, [](const ScanOutcome &o) { return !o.background && o.error.empty(); }));
    QVERIFY(std::ranges::any_of(m_outcomes, [](const ScanOutcome &o) { return o.background && o.drained; }));
    QCOMPARE(database->enumeratedOnlyCount(), 0);
    QCOMPARE(countTracks(QStringLiteral("metadata_scanned = 1 AND missing = 0")), 603);
    QCOMPARE(countTracks(QStringLiteral("file_size = -1")), 0);
    QCOMPARE(database->missingTrackPaths(), (std::vector<std::string>{gone.toStdString()}));
    const ScanRoot stamped = database->scanRoots().at(0);
    QVERIFY(stamped.lastError.empty());
    QVERIFY(!stamped.lastScannedAt.empty());
}

// Claim: an independent caller's rating edit while a scan commits, whose
// transaction holds the library's write lock across event-loop turns
// and then ratings written between scan commits, is kept, and the scan waits
// for it and completes. Rejects scan writes that share the caller's
// connection or fail with "database is locked" instead of waiting.
void ScanDeliveryTest::windowWriteDuringScanIsKeptAndScanCompletes()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    const QStringList known = writeAlbum(root, 600);
    QCOMPARE(known.size(), 600);
    QCOMPARE(writeFiles(root + QStringLiteral("/Artist/New"), 600).size(), 600);
    Database *database = m_core->database();
    QVERIFY(database->beginTransaction());
    for (const QString &path : known) QVERIFY(database->upsertTrack(knownTrack(path, -1)));
    QVERIFY(database->commitTransaction());
    startObserver(true);

    QObject observations;
    auto placeholdersSubmitted = std::make_shared<std::atomic_bool>(false);
    auto reading = std::make_shared<std::atomic_bool>(false);
    auto tagGate = std::make_shared<QSemaphore>();
    bool transactionOpen = false;
    const auto release = qScopeGuard([&] {
        tagGate->release();
        if (transactionOpen) database->rollbackTransaction();
    });
    auto busyConn = m_service->busyChanged.connectScoped([&](bool active) {
        if (!active || !m_service->m_scan) return;
        m_service->m_scan->enumeratedReady.connect(
                [placeholdersSubmitted](const std::vector<Track> &) { placeholdersSubmitted->store(true); });
        m_service->m_scan->progress.connect(
                [tagGate, reading](std::int64_t, std::int64_t, std::int64_t, const std::string &phase) {
            if (phase == "reading" && !reading->exchange(true)) tagGate->tryAcquire(1, 10000);
        });
    });
    bool heldForTags = false;
    bool committedForTags = false;
    QStringList lockErrors;
    auto progressConn = m_runtime->client().scanProgress.connectScoped([&](const ScanProgress &progress) {
        if (heldForTags || progress.phase != QStringLiteral("reading")) return;
        heldForTags = true;
        transactionOpen = database->beginTransaction();
        if (!transactionOpen || !database->setUserTrackRating(known.last().toStdString(), 70)) lockErrors.append(QString::fromStdString(database->lastError()));
        tagGate->release();
        QTimer::singleShot(300, &observations, [&] {
            if (!database->commitTransaction()) lockErrors.append(QString::fromStdString(database->lastError()));
            else transactionOpen = false;
            committedForTags = true;
        });
    });
    // Hold the independent caller connection before admitting the scan. The
    // first placeholder submission proves its ingestion write is queued.
    QVERIFY(database->beginTransaction());
    transactionOpen = true;
    QVERIFY2(database->setUserTrackRating(known.first().toStdString(), 60), database->lastError().c_str());
    submitScan(root);
    QVERIFY(m_service->m_scanRun > 0);
    QTRY_VERIFY(placeholdersSubmitted->load());
    for (const QString &path : known) QVERIFY2(database->setUserTrackRating(path.toStdString(), 60), database->lastError().c_str());
    QVERIFY2(database->commitTransaction(), database->lastError().c_str());
    transactionOpen = false;

    int next = 0;
    QStringList rejected;
    QTimer edits;
    connect(&edits, &QTimer::timeout, &observations, [&] {
        if (next < known.size() && !database->setUserTrackRating(known.at(next++).toStdString(), 80)) rejected.append(QString::fromStdString(database->lastError()));
    });
    edits.start(2);
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 30000);
    edits.stop();
    QVERIFY(m_runtime->drain());
    QTRY_VERIFY(committedForTags);

    QTRY_VERIFY(heldForTags);
    QVERIFY2(lockErrors.isEmpty(), qPrintable(lockErrors.join(QLatin1Char('\n'))));
    QVERIFY2(rejected.isEmpty(), qPrintable(rejected.join(QLatin1Char('\n'))));
    QCOMPARE(m_outcomes.size(), 1);
    QVERIFY2(m_outcomes.first().error.empty(), m_outcomes.first().error.c_str());
    QCOMPARE(m_outcomes.first().enumerated, 1200);
    QCOMPARE(m_outcomes.first().indexed, 600);
    QCOMPARE(m_outcomes.first().skipped, 0);
    QCOMPARE(countTracks(QStringLiteral("file_size = -1")), 0);
    QCOMPARE(database->enumeratedOnlyCount(), 600);
    {
        auto ratings = libraryConnection().prepare("SELECT COUNT(*), MIN(rating_0_100) FROM user_track_ratings");
        QVERIFY(ratings.has_value());
        auto row = ratings->step();
        QVERIFY(row.has_value() && *row);
        QCOMPARE(ratings->columnInt(0), 600);
        QVERIFY(ratings->columnInt(1) >= 60);
    }
    QVERIFY(database->trackRatingSnapshot(known.first().toStdString()).hasUserRating);
}

// Regression guard: a scan canceled after its first committed placeholder
// chunk keeps what was committed, writes no later chunk, marks nothing
// missing and reports the cancel once. Rejects a missing-file pass that runs
// for a canceled scan.
void ScanDeliveryTest::cancelMarksNothingMissing()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    QCOMPARE(writeAlbum(root, 2048).size(), 2048);
    Database *database = m_core->database();
    const QString gone = root + QStringLiteral("/Artist/Album/gone.wav");
    QVERIFY(database->upsertTrack(knownTrack(gone, 1)));
    ScanRoot scanRoot;
    scanRoot.name = "Music";
    scanRoot.path = root.toStdString();
    QVERIFY(database->saveScanRoot(scanRoot));
    startObserver(true);
    auto gate = std::make_shared<QSemaphore>();
    auto first = std::make_shared<std::atomic_bool>(true);
    const auto release = qScopeGuard([gate] { gate->release(); });
    muzaiten::native::AliveGuard observations;
    auto busyConn = m_service->busyChanged.connectScoped([&](bool active) {
        if (!active || !m_service->m_scan) return;
        m_service->m_scan->enumeratedReady.connect(
                [gate, first](const std::vector<Track> &) {
            if (first->exchange(false)) gate->tryAcquire(1, 10000);
        });
    });
    auto placeConn = m_service->m_store->placeholdersCommitted.connectScoped([this, gate, tok = observations.token()](std::uint64_t, std::size_t) {
        m_runtime->client().post([](AppCore &core) { core.scanService()->cancel(); });
        m_runtime->client().barrier(tok, [gate] { gate->release(); });
    });
    const auto enabled = database->enabledScanRoots();
    submitRoots(QVector<ScanRoot>(enabled.begin(), enabled.end()));
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
    QVERIFY(m_runtime->drain());
    QCOMPARE(m_outcomes.size(), 1);
    QVERIFY2(m_outcomes.first().error.empty(), m_outcomes.first().error.c_str());
    QVERIFY(m_outcomes.first().canceled);
    QVERIFY(!database->trackForPath(gone.toStdString()).missing);
    QCOMPARE(countTracks(QStringLiteral("missing <> 0")), 0);
    const int committed = database->enumeratedOnlyCount();
    QVERIFY2(committed >= 512 && committed < 2048, qPrintable(QString::number(committed)));
    QCOMPARE(committed % 512, 0);
    QCOMPARE(database->scanRoots().at(0).lastError, std::string("Canceled"));
}

// Claim: when the frontend hears of a commit, an independent connection sees
// the committed rows and an incremental refresh is scheduled; committed tag
// results also update the play queue. Rejects a notification that runs ahead
// of its commit or reaches no view.
void ScanDeliveryTest::viewsReceiveCommittedRows()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    QCOMPARE(writeAlbum(root, 1100).size(), 1100);
    const QStringList changed = writeFiles(root + QStringLiteral("/Artist/Known"), 3);
    QCOMPARE(changed.size(), 3);
    Database *database = m_core->database();
    QVERIFY(database->beginTransaction());
    for (const QString &path : changed) QVERIFY(database->upsertTrack(knownTrack(path, -1)));
    QVERIFY(database->commitTransaction());
    startObserver(true);
    Track queued = database->trackForPath(changed.first().toStdString());
    queued.title = "Stale queued title";
    auto *player = m_runtime->client().player();
    player->appendTracks({queued});

    QVERIFY(m_runtime->drain());
    QTRY_COMPARE(player->queue().size(), std::size_t(1));
    QCOMPARE(player->queue().front().title, std::string("Stale queued title"));
    ScanStore *store = m_service->m_store.get();
    qsizetype committed = 0;
    QStringList seen;
    int libraryNotifications = 0;
    auto libConn = m_runtime->client().libraryChanged.connectScoped([&] { ++libraryNotifications; });
    auto *obsLoop = &muzaiten::native::EventLoop::requireCurrent();
    muzaiten::native::AliveGuard obsAlive;
    auto pConn = store->placeholdersCommitted.connectScoped(obsAlive.token(), [&, obsLoop, tok = obsAlive.token()](std::uint64_t, std::size_t rows) {
        muzaiten::native::postGuarded(*obsLoop, tok, [&, rows]() {
            committed += static_cast<qsizetype>(rows);
            seen.append(QStringLiteral("placeholders %1 visible %2")
                            .arg(committed).arg(countTracks(QStringLiteral("metadata_scanned = 0")) >= committed));
        });
    });
    auto tConn = store->tracksCommitted.connectScoped(obsAlive.token(), [&, obsLoop, tok = obsAlive.token()](std::uint64_t, const std::vector<Track> &tracks) {
        muzaiten::native::postGuarded(*obsLoop, tok, [&, sz = tracks.size()]() {
            seen.append(QStringLiteral("tracks %1 visible %2")
                            .arg(sz).arg(countTracks(QStringLiteral("file_size <> -1 AND metadata_scanned = 1"))));
        });
    });
    submitScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(!m_service->m_scanActive, 20000);
    QVERIFY(m_runtime->drain());

    QCOMPARE(seen, (QStringList{
        QStringLiteral("placeholders 512 visible 1"),
        QStringLiteral("placeholders 1024 visible 1"),
        QStringLiteral("placeholders 1100 visible 1"),
        QStringLiteral("tracks 3 visible 3"),
    }));
    QVERIFY(libraryNotifications >= 4);
    QTRY_VERIFY(player->queue().front().title != "Stale queued title");
    QCOMPARE(player->queue().front().path, changed.first().toStdString());
}

// The normal runtime retains file IDs, archived tags and separate playlist
// and queue occurrences through an outage and same-signature reappearance.
void ScanDeliveryTest::returnRestoresOnlyScanMarkedOccurrences()
{
    const QString root = m_state->filePath(QStringLiteral("Music%_"));
    const auto topLevel = writeFiles(root, 1);
    const QString subdirectory = root + QStringLiteral("/subdirectory");
    const auto nested = writeFiles(subdirectory, 1);
    QCOMPARE(topLevel.size(), 1);
    QCOMPARE(nested.size(), 1);
    const QString target = topLevel.first();
    const QString other = nested.first();
    const QString sibling = root + QStringLiteral("-sibling/no-audio.wav");
    const QString differentCase = m_state->filePath(QStringLiteral("music%_/different-case.wav"));
    auto &db = *m_core->database();
    auto &playlists = *m_core->playlistDatabase();
    QVERIFY(db.upsertTrack(knownTrack(sibling, 1)));
    QVERIFY(db.upsertTrack(knownTrack(differentCase, 1)));
    QVERIFY(db.saveScanRoot(ScanRoot{.path = root.toStdString()}));
    const int rootId = db.scanRoots().front().id;

    muzaiten::test::NativeSignalSpy finished(m_service->finished);
    const auto scan = [&] {
        const auto previous = finished.size();
        m_runtime->client().post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(); });
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !m_service->running(), 10000);
        QVERIFY(m_runtime->drain());
    };
    qInfo("presence stage initial");
    scan();
    QCOMPARE(finished.size(), 2);
    QCOMPARE(db.enumeratedOnlyCount(), 0);
    QVERIFY(finished.last().first().value<ScanOutcome>().drained);
    const Track stored = db.trackForPath(target.toStdString());
    QVERIFY(!stored.path.empty());
    QCOMPARE(stored.scanError, std::string());
    QVERIFY(db.setUserTrackRating(target.toStdString(), 90));
    const qint64 playlist = playlists.createPlaylist("Repeated tracks");
    const PlaylistItem repeat{.trackPath = target.toStdString(), .titleSnapshot = stored.title};
    const PlaylistItem unrelated{.trackPath = other.toStdString()};
    PlaylistItem intentionallyMissing = repeat;
    intentionallyMissing.status = PlaylistItemStatus::Missing;
    PlaylistItem unresolved = repeat;
    unresolved.status = PlaylistItemStatus::MultiMatch;
    const auto ids = playlists.appendItems(playlist, {repeat, unrelated, repeat, intentionallyMissing, unresolved});
    QCOMPARE(ids.size(), std::size_t(5));
    Track queued = db.trackForPath(target.toStdString());
    queued.title = "Retained queue title";
    m_core->player()->appendTracks({queued, db.trackForPath(other.toStdString()), queued});
    auto *player = m_runtime->client().player();
    QTRY_COMPARE(player->queue().size(), std::size_t(3));

    const auto raw = [&] {
        auto query = libraryConnection().prepare(
            "SELECT t.id, m.data, t.scanned_at FROM tracks t "
            "JOIN track_metadata m ON m.track_id = t.id WHERE t.path = ?");
        if (!query) return QVariantList{};
        SqlUtil::bindText(*query, 1, target);
        auto row = query->step();
        if (!row || !*row) return QVariantList{};
        return QVariantList{QVariant::fromValue<qint64>(query->columnInt64(0)),
                            SqlUtil::columnBytesQt(*query, 1),
                            SqlUtil::columnStringQt(*query, 2)};
    };
    const auto original = raw();
    QCOMPARE(original.size(), 3);
    QVERIFY(!original.at(1).toByteArray().isEmpty());
    QVERIFY(libraryConnection().exec("CREATE TABLE presence_changes (kind TEXT NOT NULL)").has_value());
    QVERIFY(libraryConnection().exec("CREATE TRIGGER measure_presence AFTER UPDATE ON tracks "
                                     "BEGIN INSERT INTO presence_changes VALUES('track'); END").has_value());
    QVERIFY(libraryConnection().exec("CREATE TRIGGER measure_archive AFTER UPDATE ON track_metadata "
                                     "BEGIN INSERT INTO presence_changes VALUES('archive'); END").has_value());
    const auto writes = [&] {
        auto query = libraryConnection().prepare("SELECT kind FROM presence_changes ORDER BY rowid");
        if (!query) return QStringList{};
        QStringList rows;
        while (true) {
            auto r = query->step();
            if (!r || !*r) break;
            rows.append(SqlUtil::columnStringQt(*query, 0));
        }
        return rows;
    };
    QStringList receipts;
    muzaiten::test::NativeSignalSpy libraryChanges(m_service->libraryChanged);
    muzaiten::test::NativeSignalSpy playlistChanges(m_service->playlistsChanged);
    auto tagsConn = m_service->tracksCommitted.connectScoped([&](const std::vector<Track> &) { receipts.append(QStringLiteral("tags")); });
    auto missingConn = m_service->tracksMarkedMissing.connectScoped([&](const std::vector<std::string> &paths) {
        QCOMPARE(paths, (std::vector<std::string>{target.toStdString()}));
        QVERIFY(db.trackForPath(target.toStdString()).missing);
        QCOMPARE(playlists.items(playlist).front().status, PlaylistItemStatus::Missing);
        receipts.append(QStringLiteral("missing"));
    });
    auto presentConn = m_service->tracksMarkedPresent.connectScoped([&](const std::vector<std::string> &paths) {
        QCOMPARE(paths, (std::vector<std::string>{target.toStdString()}));
        QVERIFY(!db.trackForPath(target.toStdString()).missing);
        QCOMPARE(playlists.items(playlist).front().status, PlaylistItemStatus::Matched);
        receipts.append(QStringLiteral("present"));
    });
    auto finConn = m_service->finished.connectScoped([&](const ScanOutcome &outcome) {
        if (outcome.enumerationIncomplete) {
            QVERIFY(!db.scanRoots().front().lastError.empty());
        }
        receipts.append(QStringLiteral("finished"));
    });

    const QString away = m_state->filePath(QStringLiteral("away.wav"));
    qInfo("presence stage nonempty missing");
    QVERIFY(QFile::rename(target, away));
    scan();
    QCOMPARE(receipts, (QStringList{QStringLiteral("missing"), QStringLiteral("finished")}));
    QCOMPARE(writes(), QStringList{QStringLiteral("track")});
    QCOMPARE(db.missingTrackPaths(), (std::vector<std::string>{target.toStdString()}));
    QCOMPARE(libraryChanges.size(), 2);
    QCOMPARE(playlistChanges.size(), 1);
    QTRY_VERIFY(player->queue().at(0).missing && player->queue().at(2).missing);

    qInfo("presence stage unchanged return");
    libraryChanges.clear();
    playlistChanges.clear();
    const auto fingerprint = QFileInfo(away).lastModified();
    QVERIFY(QFile::rename(away, target));
    QCOMPARE(QFileInfo(target).lastModified(), fingerprint);
    QCOMPARE(QFileInfo(target).size(), stored.fileSize);
    QVERIFY(libraryConnection().exec("DELETE FROM presence_changes").has_value());
    receipts.clear();
    scan();
    QCOMPARE(receipts, (QStringList{QStringLiteral("present"), QStringLiteral("finished")}));
    QCOMPARE(writes(), QStringList{QStringLiteral("track")});
    QCOMPARE(raw(), original);
    QCOMPARE(libraryChanges.size(), 2);
    QCOMPARE(playlistChanges.size(), 1);
    QCOMPARE(db.trackForPath(target.toStdString()).effectiveRating0To100, 90);
    QCOMPARE(db.tracksForDirectory(root.toStdString()).size(), std::size_t(1));
    QCOMPARE(db.tracksForDirectory(subdirectory.toStdString()).size(), std::size_t(1));
    QTRY_VERIFY(!player->queue().at(0).missing && !player->queue().at(2).missing);
    QCOMPARE(player->queue().at(0).title, queued.title);
    QCOMPARE(player->queue().at(1).path, other.toStdString());
    const auto rows = playlists.items(playlist);
    QCOMPARE(rows.size(), ids.size());
    for (std::size_t index = 0; index < ids.size(); ++index) {
        QCOMPARE(rows.at(index).id, ids.at(index));
        QCOMPARE(rows.at(index).ordinal, static_cast<int>(index));
    }
    QCOMPARE(rows.at(0).status, PlaylistItemStatus::Matched);
    QCOMPARE(rows.at(2).status, PlaylistItemStatus::Matched);
    QCOMPARE(rows.at(3).status, PlaylistItemStatus::Missing);
    QCOMPARE(rows.at(4).status, PlaylistItemStatus::MultiMatch);

    qInfo("presence stage no change");
    libraryChanges.clear();
    playlistChanges.clear();
    QVERIFY(libraryConnection().exec("DELETE FROM presence_changes").has_value());
    receipts.clear();
    scan();
    QCOMPARE(receipts, QStringList{QStringLiteral("finished")});
    QVERIFY(writes().isEmpty());
    QCOMPARE(finished.last().first().value<ScanOutcome>().skipped, 2);
    QCOMPARE(libraryChanges.size(), 1);
    QCOMPARE(playlistChanges.size(), 0);

    qInfo("presence stage partial");
    const auto permissions = QFile::permissions(subdirectory);
    QVERIFY(QFile::setPermissions(subdirectory, {}));
    const auto restore = qScopeGuard([&] { QFile::setPermissions(subdirectory, permissions); });
    receipts.clear();
    scan();
    QCOMPARE(receipts, QStringList{QStringLiteral("finished")});
    QVERIFY(finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QVERIFY(db.missingTrackPaths().empty());
    QVERIFY(writes().isEmpty());
    QVERIFY(QFile::setPermissions(subdirectory, permissions));

    qInfo("presence stage empty");
    const QString unmounted = m_state->filePath(QStringLiteral("unmounted"));
    QVERIFY(QDir().rename(root, unmounted));
    QVERIFY(QDir().mkpath(root));
    receipts.clear();
    scan();
    QCOMPARE(receipts, QStringList{QStringLiteral("finished")});
    QVERIFY(writes().isEmpty());
    QVERIFY(finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QVERIFY(db.scanRoots().front().lastError.find("no audio files") != std::string::npos);
    QVERIFY(db.missingTrackPaths().empty());
    QCOMPARE(playlists.items(playlist).front().status, PlaylistItemStatus::Matched);
    QVERIFY(!player->queue().front().missing);

    qInfo("presence stage mount absent");
    QVERIFY(QDir().rmdir(root));
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QVERIFY(db.scanRoots().front().lastError.find("unavailable") != std::string::npos);
    QVERIFY(writes().isEmpty());
    QVERIFY(db.missingTrackPaths().empty());

    qInfo("presence stage prepare changed file");
    QVERIFY(QDir().rename(unmounted, root));
    QFile file(target);
    QVERIFY(file.open(QIODevice::ReadWrite));
    QVERIFY(file.setFileTime(fingerprint.addSecs(8), QFileDevice::FileModificationTime));
    file.close();
    receipts.clear();
    libraryChanges.clear();
    playlistChanges.clear();
    qInfo("presence stage changed file");
    scan();
    QCOMPARE(receipts, (QStringList{QStringLiteral("tags"), QStringLiteral("finished")}));
    QCOMPARE(writes().count(QStringLiteral("track")), 1);
    QCOMPARE(writes().count(QStringLiteral("archive")), 1);
    QCOMPARE(libraryChanges.size(), 2);
    QCOMPARE(playlistChanges.size(), 0);
    QCOMPARE(finished.last().first().value<ScanOutcome>().indexed, 1);
    QCOMPARE(db.scanRoots().front().id, rootId);
    QVERIFY(db.scanRoots().front().lastError.empty());
    qInfo("presence stage done");
}

namespace {

class RecordingScanStore final : public ScanStore {
public:
    std::vector<ScanRoot> enabledRoots() const override
    {
        ++rootReads;
        return roots;
    }

    std::vector<std::string> pendingPaths(const std::string &directory, int limit) const override
    {
        pendingReads.append({QString::fromStdString(directory), limit});
        std::vector<std::string> paths;
        const QString dirQ = QString::fromStdString(directory);
        for (auto it = rows.cbegin(); it != rows.cend() && static_cast<int>(paths.size()) < limit; ++it) {
            if (!it->metadataScanned && !it->missing
                && (directory.empty() || QFileInfo(it.key()).absolutePath() == dirQ)) {
                paths.push_back(it.key().toStdString());
            }
        }
        return paths;
    }

    int pendingCount() const override
    {
        ++countReads;
        return std::count_if(rows.cbegin(), rows.cend(), [](const TrackFingerprint &row) {
            return !row.metadataScanned && !row.missing;
        });
    }

    std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> fingerprints(const std::string &root) const override
    {
        ++fingerprintReads;
        if (refuseRead) return std::unexpected(std::string("selected reader refused"));
        std::unordered_map<std::string, TrackFingerprint> result;
        const QString prefix = QString::fromStdString(root) + QLatin1Char('/');
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            if (it.key().startsWith(prefix)) result.emplace(it.key().toStdString(), it.value());
        }
        return result;
    }

    void beginSession() override { events.append(QStringLiteral("begin")); }
    void endSession() override { events.append(QStringLiteral("end")); }
    void shutdown() override { stoppedState = true; stopped(); }
    bool isStopped() const override { return stoppedState; }

    void submitPlaceholders(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, tracks = std::move(tracks)] {
            events.append(QStringLiteral("placeholders"));
            submittedRuns.append(run);
            for (const auto &track : tracks) rows.insert(QString::fromStdString(track.path), {track.fileMtime, track.fileSize, false});
            placeholdersCommitted(run.id, tracks.size());
        });
    }

    void submitTracks(const Run &run, std::vector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, tracks = std::move(tracks)] {
            events.append(QStringLiteral("tags"));
            submittedRuns.append(run);
            for (const auto &track : tracks) {
                rows.insert(QString::fromStdString(track.path), {track.fileMtime, track.fileSize, true});
                if (!track.fullMetadataBlob.empty()) ++archivedTags;
            }
            tracksCommitted(run.id, tracks);
        });
    }

    void submitMissing(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, paths = std::move(paths)] {
            events.append(QStringLiteral("missing"));
            submittedRuns.append(run);
            for (const auto &path : paths) rows[QString::fromStdString(path)].missing = true;
            missingCommitted(paths);
        });
    }

    void submitPresent(const Run &run, std::vector<std::string> paths, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, paths = std::move(paths)] {
            events.append(QStringLiteral("present"));
            submittedRuns.append(run);
            presenceSizes.append(static_cast<qsizetype>(paths.size()));
            for (const auto &path : paths) rows[QString::fromStdString(path)].missing = false;
            presentCommitted(paths);
        });
    }

    void stampRoot(const Run &run, std::string error, ScanRootAvailability) override
    {
        events.append(QStringLiteral("stamp"));
        stamp = QString::fromStdString(error);
        submittedRuns.append(run);
    }

    void whenCommitted(std::function<void()> done) override
    {
        muzaiten::native::postGuarded(*m_loop, aliveToken(), std::move(done));
    }

    std::vector<ScanRoot> roots;
    QHash<QString, TrackFingerprint> rows;
    QStringList events;
    QString stamp;
    QVector<Run> submittedRuns;
    QVector<qsizetype> presenceSizes;
    mutable QVector<QPair<QString, int>> pendingReads;
    mutable int rootReads = 0;
    mutable int countReads = 0;
    mutable std::atomic_int fingerprintReads = 0;
    int archivedTags = 0;
    int peakOutstanding = 0;
    bool refuseRead = false;

private:
    void receive(std::shared_ptr<ScanDelivery> delivery, std::function<void()> commit)
    {
        muzaiten::native::postGuarded(*m_loop, aliveToken(), [this, delivery = std::move(delivery), commit = std::move(commit)] {
            const auto state = delivery->state();
            peakOutstanding = std::max(peakOutstanding, state.emitted - state.released);
            if (!state.closed) commit();
            delivery->release();
        });
    }

    muzaiten::native::EventLoop *m_loop = &muzaiten::native::EventLoop::requireCurrent();
    bool stoppedState = false;
};

} // namespace

void ScanDeliveryTest::nestedRootsShareOneScanRegardlessOfOrder_data()
{
    QTest::addColumn<QList<int>>("selection");
    QTest::addColumn<QList<int>>("expected");
    QTest::newRow("nested first") << QList<int>{1, 2, 0} << QList<int>{13, 11};
    QTest::newRow("outer first") << QList<int>{0, 1, 2} << QList<int>{11, 13};
    QTest::newRow("nested alone") << QList<int>{1} << QList<int>{12};
}

// One request scans the outermost selected roots. A nested root can still
// be scanned explicitly, and a similarly named sibling is independent.
void ScanDeliveryTest::nestedRootsShareOneScanRegardlessOfOrder()
{
    QFETCH(QList<int>, selection);
    QFETCH(QList<int>, expected);
    const auto outer = m_state->filePath(QStringLiteral("albums"));
    const auto nested = outer + QStringLiteral("/edition");
    const auto sibling = outer + QStringLiteral("-extra");
    QVERIFY(QDir().mkpath(nested));
    QVERIFY(QDir().mkpath(sibling));
    const std::vector<ScanRoot> configured{{.id = 11, .path = outer.toStdString()},
                                           {.id = 12, .path = nested.toStdString()},
                                           {.id = 13, .path = sibling.toStdString()}};
    auto selected = std::make_unique<RecordingScanStore>();
    auto &store = *selected;
    for (int index : std::as_const(selection))
        store.roots.push_back(configured[index]);
    ScanService service(std::move(selected), *m_core->settings());
    muzaiten::test::NativeSignalSpy finished(service.finished);
    const auto stop = qScopeGuard([&] {
        service.shutdown();
        if (!QTest::qWaitFor([&] { return service.idle(); }, 10000))
            QTest::qFail("Scan service did not stop", __FILE__, __LINE__);
    });
    service.scanEnabledSourceDirectories();
    QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && !service.running(), 10000);
    QList<int> stamped;
    for (const auto &run : std::as_const(store.submittedRuns))
        stamped.append(run.rootId);
    QCOMPARE(stamped, expected);
}

// A selected store supplies all scan state and receives the real producer's
// raw tag results, availability batches and completion. A legacy read or a
// receipt ahead of the selected writer cannot satisfy these assertions.
void ScanDeliveryTest::scanAndFillUseTheSelectedStore()
{
    auto selected = std::make_unique<RecordingScanStore>();
    auto &store = *selected;
    ScanService service(std::move(selected), *m_core->settings());
    const auto stop = qScopeGuard([&] {
        service.shutdown();
        if (!QTest::qWaitFor([&] { return service.idle(); }, 10000)) {
            QTest::qFail("The selected scan service did not stop", __FILE__, __LINE__);
        }
    });
    auto finConn = service.finished.connectScoped([&](const ScanOutcome &) {
        store.events.append(QStringLiteral("finished"));
    });
    muzaiten::test::NativeSignalSpy finished(service.finished);
    const auto scan = [&] {
        const auto previous = finished.size();
        service.scanEnabledSourceDirectories();
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !service.running(), 10000);
    };
    const QString root = m_state->filePath(QStringLiteral("routed"));
    const auto stable = writeFiles(root, 1);
    QCOMPARE(stable.size(), 1);
    const QString priority = root + QStringLiteral("/return");
    const auto returning = writeFiles(priority, 260);
    QCOMPARE(returning.size(), 260);
    const QString empty = m_state->filePath(QStringLiteral("new-empty"));
    QVERIFY(QDir().mkpath(empty));
    store.roots = {ScanRoot{.id = 42, .path = empty.toStdString()}};
    scan();
    QVERIFY(!finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QCOMPARE(store.events, (QStringList{QStringLiteral("begin"), QStringLiteral("stamp"),
                                        QStringLiteral("finished"), QStringLiteral("end")}));

    store.roots = {ScanRoot{.id = 43, .path = root.toStdString()}};
    store.events.clear();
    service.scanEnabledSourceDirectories();
    service.ensureDirectoryScanned(priority.toStdString());
    QTRY_VERIFY_WITH_TIMEOUT(!service.running(), 10000);
    QCOMPARE(store.rows.size(), 261);
    QCOMPARE(store.archivedTags, 261);
    QCOMPARE(store.events.value(1), QStringLiteral("placeholders"));
    QCOMPARE(store.events.value(2), QStringLiteral("stamp"));
    QCOMPARE(store.events.value(3), QStringLiteral("finished"));
    QCOMPARE(store.events.count(QStringLiteral("tags")), 6);
    QVERIFY(store.pendingReads.contains({priority, 256}));
    QVERIFY(store.pendingReads.contains({{}, 512}));
    QVERIFY(store.pendingReads.contains({{}, 1}));
    QVERIFY(store.countReads > 0);
    QCOMPARE(store.submittedRuns.at(1).rootPath, root.toStdString());
    QCOMPARE(store.submittedRuns.at(1).rootId, 43);
    QCOMPARE(store.submittedRuns.at(1).kind, ScanStore::Kind::Directory);
    QCOMPARE(store.submittedRuns.at(3).kind, ScanStore::Kind::MetadataFill);
    QVERIFY(finished.last().first().value<ScanOutcome>().drained);

    const auto permissions = QFile::permissions(priority);
    QVERIFY(QFile::setPermissions(priority, {}));
    const auto restore = qScopeGuard([&] { QFile::setPermissions(priority, permissions); });
    store.events.clear();
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QCOMPARE(finished.last().first().value<ScanOutcome>().enumerated, 1);
    QVERIFY(!store.events.contains(QStringLiteral("missing")));
    QVERIFY(store.stamp.contains(QStringLiteral("could not be read")));
    QVERIFY(QFile::setPermissions(priority, permissions));

    store.events.clear();
    const QString aside = m_state->filePath(QStringLiteral("aside"));
    QVERIFY(QDir().rename(priority, aside));
    scan();
    QCOMPARE(store.events.count(QStringLiteral("missing")), 1);
    QCOMPARE(std::count_if(store.rows.cbegin(), store.rows.cend(), [](const auto &row) { return row.missing; }), 260);
    QVERIFY(QDir().rename(aside, priority));
    store.events.clear();
    scan();
    QCOMPARE(store.events, (QStringList{QStringLiteral("begin"), QStringLiteral("present"), QStringLiteral("present"),
                                        QStringLiteral("stamp"), QStringLiteral("finished"), QStringLiteral("end")}));
    QCOMPARE(store.presenceSizes, (QVector<qsizetype>{256, 4}));
    QCOMPARE(store.peakOutstanding, 1);
    QCOMPARE(store.archivedTags, 261);

    QVERIFY(QDir().rename(root, aside));
    QVERIFY(QDir().mkpath(root));
    store.events.clear();
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QVERIFY(store.stamp.contains(QStringLiteral("no audio files")));
    QCOMPARE(store.events, (QStringList{QStringLiteral("begin"), QStringLiteral("stamp"),
                                        QStringLiteral("finished"), QStringLiteral("end")}));

    store.refuseRead = true;
    store.events.clear();
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains("selected reader refused"));
    QVERIFY(store.stamp.contains(QStringLiteral("selected reader refused")));
    QCOMPARE(store.rootReads, 7);
    QCOMPARE(store.fingerprintReads.load(), 7);
    QCOMPARE(countTracks(QStringLiteral("1")), 0);
}

// A rejected availability batch retains its old state and issues no receipt.
// A root stamp refusal also reaches the caller before completion.
void ScanDeliveryTest::availabilityAndStampRefusalsAreReported()
{
    const QString root = m_state->filePath(QStringLiteral("refusals"));
    const auto paths = writeFiles(root, 2);
    QCOMPARE(paths.size(), 2);
    auto &db = *m_core->database();
    for (const auto &path : paths) QVERIFY(db.upsertTrack(knownTrack(path, QFileInfo(path).size())));
    QVERIFY(db.saveScanRoot(ScanRoot{.path = root.toStdString()}));
    const QString target = paths.first();
    const QString aside = m_state->filePath(QStringLiteral("away.wav"));
    muzaiten::test::NativeSignalSpy finished(m_service->finished);
    muzaiten::test::NativeSignalSpy missing(m_service->tracksMarkedMissing);
    muzaiten::test::NativeSignalSpy present(m_service->tracksMarkedPresent);
    const auto scan = [&] {
        const auto previous = finished.size();
        m_runtime->client().post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(); });
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !m_service->running(), 10000);
    };

    QVERIFY(QFile::rename(target, aside));
    QVERIFY(libraryConnection().exec("CREATE TRIGGER refuse_absence BEFORE UPDATE OF missing ON tracks "
                                     "WHEN NEW.missing = 1 BEGIN SELECT RAISE(ABORT, 'absence refused'); END").has_value());
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains("absence refused"));
    QCOMPARE(missing.size(), 0);
    QVERIFY(!db.trackForPath(target.toStdString()).missing);
    QVERIFY(libraryConnection().exec("DROP TRIGGER refuse_absence").has_value());

    scan();
    QCOMPARE(missing.size(), 1);
    QVERIFY(db.trackForPath(target.toStdString()).missing);
    QVERIFY(QFile::rename(aside, target));
    QVERIFY(libraryConnection().exec("CREATE TRIGGER refuse_presence BEFORE UPDATE OF missing ON tracks "
                                     "WHEN NEW.missing = 0 BEGIN SELECT RAISE(ABORT, 'presence refused'); END").has_value());
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains("presence refused"));
    QCOMPARE(present.size(), 0);
    QVERIFY(db.trackForPath(target.toStdString()).missing);
    QVERIFY(libraryConnection().exec("DROP TRIGGER refuse_presence").has_value());
    scan();
    QCOMPARE(present.size(), 1);
    QVERIFY(!db.trackForPath(target.toStdString()).missing);

    QVERIFY(libraryConnection().exec("CREATE TRIGGER refuse_stamp BEFORE UPDATE ON scan_roots "
                                     "BEGIN SELECT RAISE(ABORT, 'stamp refused'); END").has_value());
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains("stamp refused"));
    QVERIFY(libraryConnection().exec("DROP TRIGGER refuse_stamp").has_value());
}

// The playlist write can fail after a real library commit. An ordinary retry
// repairs both occurrences, without replaying a library receipt or a user edit.
void ScanDeliveryTest::repairsPlaylistAvailabilityAfterRefusal()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    const QString aside = m_state->filePath(QStringLiteral("away.wav"));
    const auto paths = writeFiles(root, 2);
    QCOMPARE(paths.size(), 2);
    const QString target = paths.first();
    auto &db = *m_core->database();
    auto &playlists = *m_core->playlistDatabase();

    muzaiten::test::NativeSignalSpy finished(m_service->finished);
    muzaiten::test::NativeSignalSpy missing(m_service->tracksMarkedMissing);
    muzaiten::test::NativeSignalSpy present(m_service->tracksMarkedPresent);
    muzaiten::test::NativeSignalSpy tags(m_service->tracksCommitted);
    QStringList receipts;
    auto plConn = m_service->playlistsChanged.connectScoped([&] { receipts.append(QStringLiteral("playlist")); });
    auto finConn = m_service->finished.connectScoped([&](const ScanOutcome &) { receipts.append(QStringLiteral("finished")); });
    const auto scan = [&] {
        finished.clear();
        receipts.clear();
        m_runtime->client().post([root = root.toStdString()](AppCore &core) { core.scanService()->startScan(root); });
        QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && !m_service->running(), 10000);
        QVERIFY(m_runtime->drain());
    };
    scan();
    const auto outcome = [&] { return finished.first().first().value<ScanOutcome>(); };
    const auto stored = db.trackForPath(target.toStdString());
    QVERIFY(!stored.path.empty());
    QCOMPARE(outcome().error, std::string());
    m_core->player()->appendTracks({stored, db.trackForPath(paths.last().toStdString()), stored});
    const auto *player = m_runtime->client().player();
    QTRY_COMPARE(player->queue().size(), std::size_t(3));
    tags.clear();

    const auto playlist = playlists.createPlaylist("Repeated tracks");
    const PlaylistItem repeat{.trackPath = target.toStdString()};
    const auto ids = playlists.appendItems(playlist, {repeat, repeat, repeat});
    QCOMPARE(ids.size(), std::size_t(3));

    PlaylistDatabase editor("lease-playlist-availability");
    QVERIFY2(editor.open(m_core->playlistDatabasePath()), editor.lastError().c_str());
    auto faultDb = muzaiten::native::SqliteDb::open(std::filesystem::path(m_core->playlistDatabasePath()));
    QVERIFY(faultDb.has_value());
    const auto faultExec = [&](std::string_view statement) { return faultDb->exec(statement).has_value(); };
    const std::string_view refuse =
        "CREATE TRIGGER refuse_presence BEFORE UPDATE OF scan_missing ON playlist_items "
        "BEGIN SELECT RAISE(ABORT, 'playlist availability refused'); END";
    const std::string_view accept = "DROP TRIGGER refuse_presence";
    const auto statuses = [&] {
        QVector<PlaylistItemStatus> result;
        for (const auto &item : playlists.items(playlist)) result.append(item.status);
        return result;
    };
    using Status = PlaylistItemStatus;
    const QVector<Status> matched{Status::Matched, Status::Matched, Status::Matched};
    const QVector<Status> allMissing{Status::Missing, Status::Missing, Status::Missing};
    const QVector<Status> restored{Status::Matched, Status::Matched, Status::Missing};
    const QStringList playlistThenFinished{QStringLiteral("playlist"), QStringLiteral("finished")};
    const QStringList onlyFinished{QStringLiteral("finished")};

    QVERIFY(QFile::rename(target, aside));
    QVERIFY(faultExec(refuse));
    scan();
    QVERIFY(outcome().error.contains("playlist availability refused"));
    QVERIFY(db.trackForPath(target.toStdString()).missing);
    QCOMPARE(missing.size(), 1);
    QCOMPARE(receipts, onlyFinished);
    QCOMPARE(statuses(), matched);
    QTRY_VERIFY(player->queue().at(0).missing && player->queue().at(2).missing);

    QVERIFY(faultExec(accept));
    scan();
    QCOMPARE(outcome().error, std::string());
    QCOMPARE(statuses(), allMissing);
    QCOMPARE(receipts, playlistThenFinished);
    QCOMPARE(missing.size(), 1);

    QVERIFY(QFile::rename(aside, target));
    QVERIFY(faultExec(refuse));
    scan();
    QVERIFY(outcome().error.contains("playlist availability refused"));
    QVERIFY(!db.trackForPath(target.toStdString()).missing);
    QCOMPARE(present.size(), 1);
    QCOMPARE(statuses(), allMissing);
    QCOMPARE(receipts, onlyFinished);
    QTRY_VERIFY(!player->queue().at(0).missing && !player->queue().at(2).missing);

    QVERIFY(faultExec(accept));
    auto item = playlists.items(playlist).at(0);
    item.comment = "Keep the comment on the recovered occurrence";
    QVERIFY(editor.updateItem(item));
    auto retargeted = playlists.items(playlist).at(2);
    retargeted.trackPath = paths.last().toStdString();
    QVERIFY(editor.updateItem(retargeted));
    scan();
    QCOMPARE(outcome().error, std::string());
    QCOMPARE(outcome().skipped, 2);
    QCOMPARE(statuses(), restored);
    QCOMPARE(receipts, playlistThenFinished);
    QCOMPARE(present.size(), 1);
    QVERIFY(tags.isEmpty());
    QCOMPARE(db.trackForPath(target.toStdString()).fileMtime, stored.fileMtime);
    const auto recovered = playlists.items(playlist);
    QCOMPARE(recovered.at(0).comment, item.comment);
    QCOMPARE(recovered.at(2).trackPath, retargeted.trackPath);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        QCOMPARE(recovered.at(i).id, ids.at(i));
        QCOMPARE(recovered.at(i).ordinal, static_cast<int>(i));
    }
    scan();
    QCOMPARE(receipts, onlyFinished);

    // A newer disappearance wins over a previously refused restoration.
    QVERIFY(QFile::rename(target, aside));
    scan();
    QCOMPARE(statuses(), allMissing);
    QVERIFY(QFile::rename(aside, target));
    QVERIFY(faultExec(refuse));
    scan();
    QVERIFY(outcome().error.contains("playlist availability refused"));
    QVERIFY(QFile::rename(target, aside));
    QVERIFY(faultExec(accept));
    scan();
    QCOMPARE(outcome().error, std::string());
    QVERIFY(db.trackForPath(target.toStdString()).missing);
    QCOMPARE(statuses(), allMissing);
    QCOMPARE(receipts, onlyFinished);

    // A changed return can still refresh metadata before repairing the
    // playlist on the retry, even though availability already committed.
    QVERIFY(QFile::rename(aside, target));
    QFile changed(target);
    QVERIFY(changed.open(QIODevice::ReadWrite));
    QVERIFY(changed.setFileTime(QFileInfo(target).lastModified().addSecs(8), QFileDevice::FileModificationTime));
    changed.close();
    QVERIFY(faultExec(refuse));
    scan();
    QVERIFY(outcome().error.contains("playlist availability refused"));
    QVERIFY(faultExec(accept));
    scan();
    QCOMPARE(outcome().error, std::string());
    QCOMPARE(outcome().indexed, 1);
    QCOMPARE(tags.size(), 1);
    QCOMPARE(statuses(), restored);
    QCOMPARE(receipts, playlistThenFinished);
}

QTEST_MAIN(ScanDeliveryTest)
#include "test_scan_delivery.moc"
