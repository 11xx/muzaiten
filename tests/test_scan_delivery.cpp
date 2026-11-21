#include <sstream>
#include <memory>
#include <atomic>
#include <algorithm>
#include <expected>
#include <functional>
#include <vector>
#define private public
#include "runtime/ScanService.h"
#include "scanner/ScanPipeline.h"
#include "app/AppCore.h"
#include "ui/MainWindow.h"
#include "ui/ScanController.h"
#undef private
#include "NavigationFixture.h"
#include "db/Database.h"
#include "db/PlaylistDatabase.h"
#include "db/SettingsStore.h"
#include "FingerprintCursorFixture.h"
#include "player/PlayerCore.h"
#include "scanner/ScanPipeline.h"
#include "scanner/ScanDelivery.h"

#include <QApplication>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QRegularExpression>
#include <QSemaphore>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStatusBar>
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
    void startWindow(bool holdFill);
    QSqlDatabase libraryConnection() const;
    Track knownTrack(const QString &path, qint64 size) const;
    void submitScan(const QString &root);
    void submitRoots(const QVector<ScanRoot> &roots);

    std::unique_ptr<QTemporaryDir> m_state;
    std::unique_ptr<NavigationFixture> m_runtime;
    AppCore *m_core = nullptr;
    ScanService *m_service = nullptr;
    std::unique_ptr<MainWindow> m_window;
    QStringList m_messages;
    QStringList m_dialogs;
    QTimer m_dismiss;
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
    m_messages.clear();
    m_dialogs.clear();
    m_runtime = std::make_unique<NavigationFixture>([] { return new RuntimeTest::InertPlayback; });
    QVERIFY2(m_runtime->start(), qPrintable(m_runtime->startupError()));
    m_core = &m_runtime->core();
    m_service = m_core->scanService();
}

void ScanDeliveryTest::cleanup()
{
    m_dismiss.stop();
    m_dismiss.disconnect();
    m_window.reset();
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
    QSqlQuery query(libraryConnection());
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE ") + where) || !query.next()) return -1;
    return query.value(0).toInt();
}

void ScanDeliveryTest::startWindow(bool holdFill)
{
    m_window = m_runtime->makeWindow();
    m_runtime->client()->post([holdFill](AppCore &core) { core.scanService()->setLocalSource(!holdFill); });
    connect(m_window->statusBar(), &QStatusBar::messageChanged, m_window.get(), [this](const QString &message) {
        if (!message.isEmpty()) m_messages.append(message);
    });
    connect(&m_dismiss, &QTimer::timeout, this, [this] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            m_dialogs.append(box->text());
            box->reject();
        }
    });
    m_dismiss.start(10);
    QVERIFY(m_runtime->drain());
}

void ScanDeliveryTest::submitScan(const QString &root)
{
    m_window->startScan(root);
    QVERIFY(m_runtime->drain());
}
void ScanDeliveryTest::submitRoots(const QVector<ScanRoot> &roots)
{
    m_window->scanSourceRoots(roots);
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
        Database sentinel(QStringLiteral("scan-generation-sentinel"));
        QVERIFY2(sentinel.open(siblingFile), qPrintable(sentinel.lastError()));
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
    QSignalSpy finished(m_service, &ScanService::finished);
    m_runtime->client()->post([music](AppCore &core) { core.scanService()->startScan(music); });
    QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && !m_service->running(), 10000);
    const auto outcome = finished.first().first().value<ScanOutcome>();
    QVERIFY2(outcome.error.isEmpty(), qPrintable(outcome.error));
    QVERIFY(!outcome.canceled);
    QCOMPARE(m_core->database()->trackForPath(paths.first()).path, paths.first());
    QCOMPARE(QDir(sibling).entryList(QDir::Files), entries);
    QVERIFY(sentinel.open(QIODevice::ReadOnly));
    QCOMPARE(sentinel.readAll(), before);
}

QSqlDatabase ScanDeliveryTest::libraryConnection() const
{
    for (const QString &name : QSqlDatabase::connectionNames()) {
        if (!name.startsWith(QStringLiteral("main-"))) continue;
        const auto connection = QSqlDatabase::database(name);
        if (connection.databaseName() == m_core->databasePath()) return connection;
    }
    return {};
}

Track ScanDeliveryTest::knownTrack(const QString &path, qint64 size) const
{
    const QFileInfo info(path);
    Track track;
    track.path = path;
    track.parentDir = info.absolutePath();
    track.filename = info.fileName();
    track.title = info.completeBaseName();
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
        QVERIFY2(database->upsertTrack(knownTrack(path, -1)), qPrintable(database->lastError()));
    }
    const QString absent = root + QStringLiteral("/Artist/Album/absent.wav");
    QVERIFY(database->upsertTrack(knownTrack(absent, 1)));
    QVERIFY(database->commitTransaction());
    ScanRoot scanRoot;
    scanRoot.name = QStringLiteral("Music");
    scanRoot.path = root;
    QVERIFY(database->saveScanRoot(scanRoot));
    startWindow(true);

    // In the file, so the ingestion service's connection meets it too.
    QSqlQuery fault(libraryConnection());
    QVERIFY(fault.exec(QStringLiteral(
        "CREATE TRIGGER fail_tag_batches BEFORE UPDATE ON tracks "
        "BEGIN SELECT RAISE(ABORT, 'injected tag batch failure'); END")));

    submitRoots(database->enabledScanRoots());
    QVERIFY(m_service->m_scanRun > 0);
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr, 20000);
    QVERIFY(m_runtime->drain());

    QVERIFY2(m_dialogs.isEmpty(), qPrintable(m_dialogs.join(QLatin1Char('\n'))));
    const QStringList failures = m_messages.filter(QStringLiteral("Scan failed:"));
    QCOMPARE(failures.size(), 1);
    QVERIFY(failures.first().contains(QStringLiteral("injected tag batch failure")));
    QVERIFY2(m_messages.filter(QStringLiteral("complete")).isEmpty(), qPrintable(m_messages.join(QLatin1Char('\n'))));
    QCOMPARE(database->scanRoots().value(0).lastError, failures.first());
    QVERIFY(!database->trackForPath(absent).missing);
    QSqlQuery count(libraryConnection());
    QVERIFY(count.exec(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE file_size = -1")) && count.next());
    QCOMPARE(count.value(0).toInt(), 600);

    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER fail_tag_batches")));
    QVERIFY2(database->beginTransaction(), qPrintable(database->lastError()));
    QVERIFY(database->upsertTrack(knownTrack(paths.first(), 2)));
    QVERIFY2(database->commitTransaction(), qPrintable(database->lastError()));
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
    QVector<Track> placeholders;
    for (const QString &path : paths) placeholders.append(knownTrack(path, QFileInfo(path).size()));
    Database *database = m_core->database();
    QVERIFY2(database->insertEnumeratedPlaceholders(placeholders), qPrintable(database->lastError()));
    QCOMPARE(database->enumeratedOnlyCount(), 300);
    QSqlQuery fault(libraryConnection());
    QVERIFY(fault.exec(QStringLiteral(
        "CREATE TRIGGER fail_fill BEFORE UPDATE ON tracks "
        "BEGIN SELECT RAISE(ABORT, 'injected fill failure'); END")));
    int fills = 0;
    QObject observations;
    connect(m_service, &ScanService::finished, &observations, [&](const ScanOutcome &outcome) {
        if (outcome.background) ++fills;
    });
    ScanRoot queued;
    queued.id = 7;
    queued.path = root;
    m_service->m_pendingRoots = {queued};
    startWindow(false);
    QTRY_VERIFY_WITH_TIMEOUT(fills == 1 && m_service->m_fillThread == nullptr, 20000);
    QVERIFY(m_runtime->drain());
    m_runtime->client()->post([](AppCore &core) { core.scanService()->pumpMetadataFill(); });
    QVERIFY(m_runtime->drain());
    QCOMPARE(fills, 1);
    QVERIFY(m_service->m_fillThread == nullptr);
    QVERIFY2(m_dialogs.isEmpty(), qPrintable(m_dialogs.join(QLatin1Char('\n'))));
    const QStringList failures = m_messages.filter(QStringLiteral("Metadata fill stopped:"));
    QCOMPARE(failures.size(), 1);
    QVERIFY(failures.first().contains(QStringLiteral("injected fill failure")));
    QCOMPARE(database->enumeratedOnlyCount(), 300);
    QVERIFY(!m_service->m_session);
    QCOMPARE(m_service->m_pendingRoots.size(), 1);
    QCOMPARE(m_service->m_pendingRoots.first().id, 7);
    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER fail_fill")));
    QVERIFY2(database->beginTransaction(), qPrintable(database->lastError()));
    QVERIFY2(database->commitTransaction(), qPrintable(database->lastError()));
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
        QVERIFY2(database->upsertTrack(knownTrack(path, QFileInfo(path).size())), qPrintable(database->lastError()));
    }
    QVERIFY(database->commitTransaction());
    startWindow(true);
    const QString fixtureError = FingerprintCursorFixture::install(libraryConnection());
    QVERIFY2(fixtureError.isEmpty(), qPrintable(fixtureError));

    submitScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr, 20000);
    QVERIFY(m_runtime->drain());
    QVERIFY2(m_messages.filter(QStringLiteral("Scan aborted")).isEmpty(), qPrintable(m_messages.join(QLatin1Char('\n'))));
    QVERIFY2(m_messages.contains(QStringLiteral("Scan complete: 50 files (0 changed, 50 unchanged)")),
             qPrintable(m_messages.join(QLatin1Char('\n'))));
}

// Regression guard: a scan canceled while its fingerprints load enumerates and
// writes nothing, and no second scan starts until the first has ended.
void ScanDeliveryTest::cancelDuringFingerprintReadStartsNothing()
{
    const QString root = m_state->filePath(QStringLiteral("Music"));
    QCOMPARE(writeAlbum(root, 50).size(), 50);
    startWindow(true);
    auto gate = std::make_shared<QSemaphore>();
    auto entered = std::make_shared<std::atomic_bool>(false);
    const auto release = qScopeGuard([gate] { gate->release(); });
    QObject observations;
    const auto admission = connect(m_service, &ScanService::busyChanged, &observations, [&](bool active) {
        if (!active || !m_service->m_scan) return;
        auto load = m_service->m_scan->m_options.loadFingerprints;
        m_service->m_scan->m_options.loadFingerprints = [load = std::move(load), gate, entered]() {
            entered->store(true);
            if (!gate->tryAcquire(1, 10000))
                return std::expected<QHash<QString, TrackFingerprint>, QString>(std::unexpected(QStringLiteral("Fingerprint fixture gate timed out")));
            return load();
        };
    }, Qt::DirectConnection);
    m_window->startScan(root);
    m_window->cancelScan();
    m_window->startScan(root);
    QVERIFY(m_runtime->drain());
    QTRY_VERIFY(entered->load());
    disconnect(admission);
    QTRY_VERIFY(m_messages.contains(QStringLiteral("A scan is already running")));
    gate->release();
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr, 20000);
    QVERIFY(m_runtime->drain());
    QCOMPARE(m_core->database()->enumeratedOnlyCount(), 0);
    QVERIFY(!m_messages.filter(QStringLiteral("Scan canceled")).isEmpty());

    submitScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr, 20000);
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
    scanRoot.name = QStringLiteral("Music");
    scanRoot.path = root;
    QVERIFY(database->saveScanRoot(scanRoot));
    startWindow(false);

    QSqlQuery guard(libraryConnection());
    for (const QString &statement : {QStringLiteral("INSERT ON main.tracks"), QStringLiteral("UPDATE ON main.tracks"),
                                     QStringLiteral("UPDATE ON main.scan_roots")}) {
        const QString name = QStringLiteral("window_write_%1").arg(QString(statement).replace(QRegularExpression(QStringLiteral("\\W")), QStringLiteral("_")));
        QVERIFY2(guard.exec(QStringLiteral("CREATE TEMP TRIGGER %1 BEFORE %2 BEGIN SELECT RAISE(ABORT, 'scan write on the window connection'); END")
                                .arg(name, statement)), qPrintable(guard.lastError().text()));
    }

    submitRoots(database->enabledScanRoots());
    QVERIFY(m_service->m_scanRun > 0);
    QTRY_VERIFY_WITH_TIMEOUT(m_messages.contains(QStringLiteral("Library metadata complete"))
                                 || !m_messages.filter(QStringLiteral("failed")).isEmpty()
                                 || !m_messages.filter(QStringLiteral("stopped")).isEmpty(), 60000);
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr && m_service->m_fillThread == nullptr, 20000);
    QVERIFY(m_runtime->drain());

    QVERIFY2(m_messages.filter(QStringLiteral("Scan failed")).isEmpty(), qPrintable(m_messages.join(QLatin1Char('\n'))));
    QVERIFY2(m_messages.filter(QStringLiteral("Metadata fill stopped")).isEmpty(), qPrintable(m_messages.join(QLatin1Char('\n'))));
    QVERIFY(m_messages.contains(QStringLiteral("Source scans complete")));
    QCOMPARE(database->enumeratedOnlyCount(), 0);
    QCOMPARE(countTracks(QStringLiteral("metadata_scanned = 1 AND missing = 0")), 603);
    QCOMPARE(countTracks(QStringLiteral("file_size = -1")), 0);
    QCOMPARE(database->missingTrackPaths(), QStringList{gone});
    const ScanRoot stamped = database->scanRoots().value(0);
    QVERIFY(stamped.lastError.isEmpty());
    QVERIFY(!stamped.lastScannedAt.isEmpty());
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
    startWindow(true);

    QObject observations;
    auto placeholdersSubmitted = std::make_shared<std::atomic_bool>(false);
    auto reading = std::make_shared<std::atomic_bool>(false);
    auto tagGate = std::make_shared<QSemaphore>();
    bool transactionOpen = false;
    const auto release = qScopeGuard([&] {
        tagGate->release();
        if (transactionOpen) database->rollbackTransaction();
    });
    connect(m_service, &ScanService::busyChanged, &observations, [&](bool active) {
        if (!active || !m_service->m_scan) return;
        connect(m_service->m_scan, &ScanPipeline::enumeratedReady, &observations,
                [placeholdersSubmitted](const QVector<Track> &) { placeholdersSubmitted->store(true); }, Qt::DirectConnection);
        connect(m_service->m_scan, &ScanPipeline::progress, &observations,
                [tagGate, reading](qint64, qint64, qint64, const QString &phase) {
            if (phase == QStringLiteral("reading") && !reading->exchange(true)) tagGate->tryAcquire(1, 10000);
        }, Qt::DirectConnection);
    }, Qt::DirectConnection);
    bool heldForTags = false;
    bool committedForTags = false;
    QStringList lockErrors;
    connect(m_runtime->client(), &CoreClient::scanProgress, &observations, [&](const ScanProgress &progress) {
        if (heldForTags || progress.phase != QStringLiteral("reading")) return;
        heldForTags = true;
        transactionOpen = database->beginTransaction();
        if (!transactionOpen || !database->setUserTrackRating(known.last(), 70)) lockErrors.append(database->lastError());
        tagGate->release();
        QTimer::singleShot(300, &observations, [&] {
            if (!database->commitTransaction()) lockErrors.append(database->lastError());
            else transactionOpen = false;
            committedForTags = true;
        });
    });
    // Hold the independent caller connection before admitting the scan. The
    // first placeholder submission proves its ingestion write is queued.
    QVERIFY(database->beginTransaction());
    transactionOpen = true;
    QVERIFY2(database->setUserTrackRating(known.first(), 60), qPrintable(database->lastError()));
    submitScan(root);
    QVERIFY(m_service->m_scanRun > 0);
    QTRY_VERIFY(placeholdersSubmitted->load());
    for (const QString &path : known) QVERIFY2(database->setUserTrackRating(path, 60), qPrintable(database->lastError()));
    QVERIFY2(database->commitTransaction(), qPrintable(database->lastError()));
    transactionOpen = false;

    int next = 0;
    QStringList rejected;
    QTimer edits;
    connect(&edits, &QTimer::timeout, &observations, [&] {
        if (next < known.size() && !database->setUserTrackRating(known.at(next++), 80)) rejected.append(database->lastError());
    });
    edits.start(2);
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr, 30000);
    edits.stop();
    QVERIFY(m_runtime->drain());
    QTRY_VERIFY(committedForTags);

    QTRY_VERIFY(heldForTags);
    QVERIFY2(lockErrors.isEmpty(), qPrintable(lockErrors.join(QLatin1Char('\n'))));
    QVERIFY2(rejected.isEmpty(), qPrintable(rejected.join(QLatin1Char('\n'))));
    QVERIFY2(m_messages.filter(QStringLiteral("Scan failed")).isEmpty(), qPrintable(m_messages.join(QLatin1Char('\n'))));
    QVERIFY2(!m_messages.filter(QStringLiteral("Scan complete: 1200 files (600 changed, 0 unchanged)")).isEmpty(),
             qPrintable(m_messages.join(QLatin1Char('\n'))));
    QCOMPARE(countTracks(QStringLiteral("file_size = -1")), 0);
    QCOMPARE(database->enumeratedOnlyCount(), 600);
    QSqlQuery ratings(libraryConnection());
    QVERIFY(ratings.exec(QStringLiteral("SELECT COUNT(*), MIN(rating_0_100) FROM user_track_ratings")) && ratings.next());
    QCOMPARE(ratings.value(0).toInt(), 600);
    QVERIFY(ratings.value(1).toInt() >= 60);
    QVERIFY(database->trackRatingSnapshot(known.first()).hasUserRating);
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
    scanRoot.name = QStringLiteral("Music");
    scanRoot.path = root;
    QVERIFY(database->saveScanRoot(scanRoot));
    startWindow(true);
    auto gate = std::make_shared<QSemaphore>();
    auto first = std::make_shared<std::atomic_bool>(true);
    const auto release = qScopeGuard([gate] { gate->release(); });
    QObject observations;
    connect(m_service, &ScanService::busyChanged, &observations, [&](bool active) {
        if (!active || !m_service->m_scan) return;
        connect(m_service->m_scan, &ScanPipeline::enumeratedReady, &observations,
                [gate, first](const QVector<Track> &) {
            if (first->exchange(false)) gate->tryAcquire(1, 10000);
        }, Qt::DirectConnection);
    }, Qt::DirectConnection);
    connect(m_service->m_store.get(), &ScanStore::placeholdersCommitted, &observations, [this, gate, &observations] {
        m_window->cancelScan();
        m_runtime->client()->barrier(&observations, [gate] { gate->release(); });
    });
    submitRoots(database->enabledScanRoots());
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr, 20000);
    QVERIFY(m_runtime->drain());
    QVERIFY2(m_messages.filter(QStringLiteral("Scan failed")).isEmpty(), qPrintable(m_messages.join(QLatin1Char('\n'))));
    QCOMPARE(m_messages.filter(QStringLiteral("Scan canceled")).size(), 1);
    QVERIFY(!database->trackForPath(gone).missing);
    QCOMPARE(countTracks(QStringLiteral("missing <> 0")), 0);
    const int committed = database->enumeratedOnlyCount();
    QVERIFY2(committed >= 512 && committed < 2048, qPrintable(QString::number(committed)));
    QCOMPARE(committed % 512, 0);
    QCOMPARE(database->scanRoots().value(0).lastError, QStringLiteral("Canceled"));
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
    startWindow(true);
    Track queued = database->trackForPath(changed.first());
    queued.title = QStringLiteral("Stale queued title");
    m_window->m_player->appendTracks({queued});

    QVERIFY(m_runtime->drain());
    QTRY_COMPARE(m_window->m_player->queue().size(), 1);
    QCOMPARE(m_window->m_player->queue().first().title, QStringLiteral("Stale queued title"));
    ScanStore *store = m_service->m_store.get();
    qsizetype committed = 0;
    QStringList seen;
    QObject observations;
    connect(store, &ScanStore::placeholdersCommitted, &observations, [&](quint64, qsizetype rows) {
        // Later chunks may already be committed too; this one must be.
        committed += rows;
        seen.append(QStringLiteral("placeholders %1 visible %2 refresh %3")
                        .arg(committed).arg(countTracks(QStringLiteral("metadata_scanned = 0")) >= committed)
                        .arg(m_window->m_scanController->m_refresh->isActive()));
    }, Qt::QueuedConnection);
    connect(store, &ScanStore::tracksCommitted, &observations, [&](quint64, const QVector<Track> &tracks) {
        seen.append(QStringLiteral("tracks %1 visible %2 refresh %3")
                        .arg(tracks.size()).arg(countTracks(QStringLiteral("file_size <> -1 AND metadata_scanned = 1")))
                        .arg(m_window->m_scanController->m_refresh->isActive()));
    }, Qt::QueuedConnection);
    submitScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(m_service->m_scanThread == nullptr, 20000);
    QVERIFY(m_runtime->drain());

    QCOMPARE(seen, (QStringList{
        QStringLiteral("placeholders 512 visible 1 refresh 1"),
        QStringLiteral("placeholders 1024 visible 1 refresh 1"),
        QStringLiteral("placeholders 1100 visible 1 refresh 1"),
        QStringLiteral("tracks 3 visible 3 refresh 1"),
    }));
    QTRY_VERIFY(m_window->m_player->queue().first().title != QStringLiteral("Stale queued title"));
    QCOMPARE(m_window->m_player->queue().first().path, changed.first());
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
    QVERIFY(db.saveScanRoot(ScanRoot{.path = root}));
    const int rootId = db.scanRoots().first().id;

    QSignalSpy finished(m_service, &ScanService::finished);
    const auto scan = [&] {
        const auto previous = finished.size();
        m_runtime->client()->post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(); });
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !m_service->running(), 10000);
        QVERIFY(m_runtime->drain());
    };
    qInfo("presence stage initial");
    scan();
    QCOMPARE(finished.size(), 2);
    QCOMPARE(db.enumeratedOnlyCount(), 0);
    QVERIFY(finished.last().first().value<ScanOutcome>().drained);
    const Track stored = db.trackForPath(target);
    QVERIFY(!stored.path.isEmpty());
    QCOMPARE(stored.scanError, QString());
    QVERIFY(db.setUserTrackRating(target, 90));
    const qint64 playlist = playlists.createPlaylist(QStringLiteral("Repeated tracks"));
    const PlaylistItem repeat{.trackPath = target, .titleSnapshot = stored.title};
    const PlaylistItem unrelated{.trackPath = other};
    PlaylistItem intentionallyMissing = repeat;
    intentionallyMissing.status = PlaylistItemStatus::Missing;
    PlaylistItem unresolved = repeat;
    unresolved.status = PlaylistItemStatus::MultiMatch;
    const auto ids = playlists.appendItems(playlist, {repeat, unrelated, repeat, intentionallyMissing, unresolved});
    QCOMPARE(ids.size(), 5);
    Track queued = db.trackForPath(target);
    queued.title = QStringLiteral("Retained queue title");
    m_core->player()->appendTracks({queued, db.trackForPath(other), queued});
    auto *player = m_runtime->client()->player();
    QTRY_COMPARE(player->queue().size(), 3);

    QSqlQuery sql(libraryConnection());
    const auto raw = [&] {
        QSqlQuery query(libraryConnection());
        query.prepare(QStringLiteral("SELECT t.id, m.data, t.scanned_at FROM tracks t "
                                     "JOIN track_metadata m ON m.track_id = t.id WHERE t.path = ?"));
        query.addBindValue(target);
        if (!query.exec() || !query.next()) return QVariantList{};
        return QVariantList{query.value(0), query.value(1), query.value(2)};
    };
    const auto original = raw();
    QCOMPARE(original.size(), 3);
    QVERIFY(!original.at(1).toByteArray().isEmpty());
    QVERIFY(sql.exec(QStringLiteral("CREATE TABLE presence_changes (kind TEXT NOT NULL)")));
    QVERIFY(sql.exec(QStringLiteral("CREATE TRIGGER measure_presence AFTER UPDATE ON tracks "
                                    "BEGIN INSERT INTO presence_changes VALUES('track'); END")));
    QVERIFY(sql.exec(QStringLiteral("CREATE TRIGGER measure_archive AFTER UPDATE ON track_metadata "
                                    "BEGIN INSERT INTO presence_changes VALUES('archive'); END")));
    const auto writes = [&] {
        QSqlQuery query(libraryConnection());
        if (!query.exec(QStringLiteral("SELECT kind FROM presence_changes ORDER BY rowid"))) return QStringList{};
        QStringList rows;
        while (query.next()) rows.append(query.value(0).toString());
        return rows;
    };
    QStringList receipts;
    QSignalSpy libraryChanges(m_service, &ScanService::libraryChanged);
    QSignalSpy playlistChanges(m_service, &ScanService::playlistsChanged);
    QObject observations;
    connect(m_service, &ScanService::tracksCommitted, &observations, [&] { receipts.append(QStringLiteral("tags")); });
    connect(m_service, &ScanService::tracksMarkedMissing, &observations, [&](const QStringList &paths) {
        QCOMPARE(paths, QStringList{target});
        QVERIFY(db.trackForPath(target).missing);
        QCOMPARE(playlists.items(playlist).first().status, PlaylistItemStatus::Missing);
        receipts.append(QStringLiteral("missing"));
    });
    connect(m_service, &ScanService::tracksMarkedPresent, &observations, [&](const QStringList &paths) {
        QCOMPARE(paths, QStringList{target});
        QVERIFY(!db.trackForPath(target).missing);
        QCOMPARE(playlists.items(playlist).first().status, PlaylistItemStatus::Matched);
        receipts.append(QStringLiteral("present"));
    });
    connect(m_service, &ScanService::finished, &observations, [&](const ScanOutcome &outcome) {
        if (outcome.enumerationIncomplete) {
            QVERIFY(!db.scanRoots().first().lastError.isEmpty());
        }
        receipts.append(QStringLiteral("finished"));
    });

    const QString away = m_state->filePath(QStringLiteral("away.wav"));
    qInfo("presence stage nonempty missing");
    QVERIFY(QFile::rename(target, away));
    scan();
    QCOMPARE(receipts, (QStringList{QStringLiteral("missing"), QStringLiteral("finished")}));
    QCOMPARE(writes(), QStringList{QStringLiteral("track")});
    QCOMPARE(db.missingTrackPaths(), QStringList{target});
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
    QVERIFY(sql.exec(QStringLiteral("DELETE FROM presence_changes")));
    receipts.clear();
    scan();
    QCOMPARE(receipts, (QStringList{QStringLiteral("present"), QStringLiteral("finished")}));
    QCOMPARE(writes(), QStringList{QStringLiteral("track")});
    QCOMPARE(raw(), original);
    QCOMPARE(libraryChanges.size(), 2);
    QCOMPARE(playlistChanges.size(), 1);
    QCOMPARE(db.trackForPath(target).effectiveRating0To100, 90);
    QCOMPARE(db.tracksForDirectory(root).size(), 1);
    QCOMPARE(db.tracksForDirectory(subdirectory).size(), 1);
    QTRY_VERIFY(!player->queue().at(0).missing && !player->queue().at(2).missing);
    QCOMPARE(player->queue().at(0).title, queued.title);
    QCOMPARE(player->queue().at(1).path, other);
    const auto rows = playlists.items(playlist);
    QCOMPARE(rows.size(), ids.size());
    for (qsizetype index = 0; index < ids.size(); ++index) {
        QCOMPARE(rows.at(index).id, ids.at(index));
        QCOMPARE(rows.at(index).ordinal, index);
    }
    QCOMPARE(rows.at(0).status, PlaylistItemStatus::Matched);
    QCOMPARE(rows.at(2).status, PlaylistItemStatus::Matched);
    QCOMPARE(rows.at(3).status, PlaylistItemStatus::Missing);
    QCOMPARE(rows.at(4).status, PlaylistItemStatus::MultiMatch);

    qInfo("presence stage no change");
    libraryChanges.clear();
    playlistChanges.clear();
    QVERIFY(sql.exec(QStringLiteral("DELETE FROM presence_changes")));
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
    QVERIFY(db.missingTrackPaths().isEmpty());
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
    QVERIFY(db.scanRoots().first().lastError.contains(QStringLiteral("no audio files")));
    QVERIFY(db.missingTrackPaths().isEmpty());
    QCOMPARE(playlists.items(playlist).first().status, PlaylistItemStatus::Matched);
    QVERIFY(!player->queue().first().missing);

    qInfo("presence stage mount absent");
    QVERIFY(QDir().rmdir(root));
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QVERIFY(db.scanRoots().first().lastError.contains(QStringLiteral("unavailable")));
    QVERIFY(writes().isEmpty());
    QVERIFY(db.missingTrackPaths().isEmpty());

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
    QCOMPARE(db.scanRoots().first().id, rootId);
    QVERIFY(db.scanRoots().first().lastError.isEmpty());
    qInfo("presence stage done");
}

namespace {

class RecordingScanStore final : public ScanStore {
public:
    QVector<ScanRoot> enabledRoots() const override
    {
        ++rootReads;
        return roots;
    }

    QStringList pendingPaths(const QString &directory, int limit) const override
    {
        pendingReads.append({directory, limit});
        QStringList paths;
        for (auto it = rows.cbegin(); it != rows.cend() && paths.size() < limit; ++it) {
            if (!it->metadataScanned && !it->missing
                && (directory.isEmpty() || QFileInfo(it.key()).absolutePath() == directory)) {
                paths.append(it.key());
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

    std::expected<QHash<QString, TrackFingerprint>, QString> fingerprints(const QString &root) const override
    {
        ++fingerprintReads;
        if (refuseRead) return std::unexpected(QStringLiteral("selected reader refused"));
        QHash<QString, TrackFingerprint> result;
        const QString prefix = root + QLatin1Char('/');
        for (auto it = rows.cbegin(); it != rows.cend(); ++it) {
            if (it.key().startsWith(prefix)) result.insert(it.key(), it.value());
        }
        return result;
    }

    void beginSession() override { events.append(QStringLiteral("begin")); }
    void endSession() override { events.append(QStringLiteral("end")); }
    void shutdown() override { stoppedState = true; emit stopped(); }
    bool isStopped() const override { return stoppedState; }

    void submitPlaceholders(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, tracks = std::move(tracks)] {
            events.append(QStringLiteral("placeholders"));
            submittedRuns.append(run);
            for (const auto &track : tracks) rows.insert(track.path, {track.fileMtime, track.fileSize, false});
            emit placeholdersCommitted(run.id, tracks.size());
        });
    }

    void submitTracks(const Run &run, QVector<Track> tracks, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, tracks = std::move(tracks)] {
            events.append(QStringLiteral("tags"));
            submittedRuns.append(run);
            for (const auto &track : tracks) {
                rows.insert(track.path, {track.fileMtime, track.fileSize, true});
                if (!track.fullMetadataBlob.isEmpty()) ++archivedTags;
            }
            emit tracksCommitted(run.id, tracks);
        });
    }

    void submitMissing(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, paths = std::move(paths)] {
            events.append(QStringLiteral("missing"));
            submittedRuns.append(run);
            for (const auto &path : paths) rows[path].missing = true;
            emit missingCommitted(paths);
        });
    }

    void submitPresent(const Run &run, QStringList paths, std::shared_ptr<ScanDelivery> delivery) override
    {
        receive(delivery, [this, run, paths = std::move(paths)] {
            events.append(QStringLiteral("present"));
            submittedRuns.append(run);
            presenceSizes.append(paths.size());
            for (const auto &path : paths) rows[path].missing = false;
            emit presentCommitted(paths);
        });
    }

    void stampRoot(const Run &run, QString error, ScanRootAvailability) override
    {
        events.append(QStringLiteral("stamp"));
        stamp = error;
        submittedRuns.append(run);
    }

    void whenCommitted(std::function<void()> done) override
    {
        QMetaObject::invokeMethod(this, std::move(done), Qt::QueuedConnection);
    }

    QVector<ScanRoot> roots;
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
        QMetaObject::invokeMethod(this, [this, delivery = std::move(delivery), commit = std::move(commit)] {
            const auto state = delivery->state();
            peakOutstanding = std::max(peakOutstanding, state.emitted - state.released);
            if (!state.closed) commit();
            delivery->release();
        }, Qt::QueuedConnection);
    }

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
    const QVector<ScanRoot> configured{{.id = 11, .path = outer}, {.id = 12, .path = nested},
                                       {.id = 13, .path = sibling}};
    auto selected = std::make_unique<RecordingScanStore>();
    auto &store = *selected;
    for (int index : std::as_const(selection))
        store.roots.append(configured[index]);
    ScanService service(std::move(selected), *m_core->settings());
    QSignalSpy finished(&service, &ScanService::finished);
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
    connect(&service, &ScanService::finished, &service, [&](const ScanOutcome &) {
        store.events.append(QStringLiteral("finished"));
    });
    QSignalSpy finished(&service, &ScanService::finished);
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
    store.roots = {ScanRoot{.id = 42, .path = empty}};
    scan();
    QVERIFY(!finished.last().first().value<ScanOutcome>().enumerationIncomplete);
    QCOMPARE(store.events, (QStringList{QStringLiteral("begin"), QStringLiteral("stamp"),
                                        QStringLiteral("finished"), QStringLiteral("end")}));

    store.roots = {ScanRoot{.id = 43, .path = root}};
    store.events.clear();
    service.scanEnabledSourceDirectories();
    service.ensureDirectoryScanned(priority);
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
    QCOMPARE(store.submittedRuns.at(1).rootPath, root);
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
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains(QStringLiteral("selected reader refused")));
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
    QVERIFY(db.saveScanRoot(ScanRoot{.path = root}));
    const QString target = paths.first();
    const QString aside = m_state->filePath(QStringLiteral("away.wav"));
    QSignalSpy finished(m_service, &ScanService::finished);
    QSignalSpy missing(m_service, &ScanService::tracksMarkedMissing);
    QSignalSpy present(m_service, &ScanService::tracksMarkedPresent);
    const auto scan = [&] {
        const auto previous = finished.size();
        m_runtime->client()->post([](AppCore &core) { core.scanService()->scanEnabledSourceDirectories(); });
        QTRY_VERIFY_WITH_TIMEOUT(finished.size() > previous && !m_service->running(), 10000);
    };

    QSqlQuery fault(libraryConnection());
    QVERIFY(QFile::rename(target, aside));
    QVERIFY(fault.exec(QStringLiteral("CREATE TRIGGER refuse_absence BEFORE UPDATE OF missing ON tracks "
                                      "WHEN NEW.missing = 1 BEGIN SELECT RAISE(ABORT, 'absence refused'); END")));
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains(QStringLiteral("absence refused")));
    QCOMPARE(missing.size(), 0);
    QVERIFY(!db.trackForPath(target).missing);
    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER refuse_absence")));

    scan();
    QCOMPARE(missing.size(), 1);
    QVERIFY(db.trackForPath(target).missing);
    QVERIFY(QFile::rename(aside, target));
    QVERIFY(fault.exec(QStringLiteral("CREATE TRIGGER refuse_presence BEFORE UPDATE OF missing ON tracks "
                                      "WHEN NEW.missing = 0 BEGIN SELECT RAISE(ABORT, 'presence refused'); END")));
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains(QStringLiteral("presence refused")));
    QCOMPARE(present.size(), 0);
    QVERIFY(db.trackForPath(target).missing);
    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER refuse_presence")));
    scan();
    QCOMPARE(present.size(), 1);
    QVERIFY(!db.trackForPath(target).missing);

    QVERIFY(fault.exec(QStringLiteral("CREATE TRIGGER refuse_stamp BEFORE UPDATE ON scan_roots "
                                      "BEGIN SELECT RAISE(ABORT, 'stamp refused'); END")));
    scan();
    QVERIFY(finished.last().first().value<ScanOutcome>().error.contains(QStringLiteral("stamp refused")));
    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER refuse_stamp")));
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

    QSignalSpy finished(m_service, &ScanService::finished);
    QSignalSpy missing(m_service, &ScanService::tracksMarkedMissing);
    QSignalSpy present(m_service, &ScanService::tracksMarkedPresent);
    QSignalSpy tags(m_service, &ScanService::tracksCommitted);
    QStringList receipts;
    QObject observations;
    connect(m_service, &ScanService::playlistsChanged, &observations, [&] { receipts.append(QStringLiteral("playlist")); });
    connect(m_service, &ScanService::finished, &observations, [&] { receipts.append(QStringLiteral("finished")); });
    const auto scan = [&] {
        finished.clear();
        receipts.clear();
        m_runtime->client()->post([root](AppCore &core) { core.scanService()->startScan(root); });
        QTRY_VERIFY_WITH_TIMEOUT(!finished.isEmpty() && !m_service->running(), 10000);
        QVERIFY(m_runtime->drain());
    };
    scan();
    const auto outcome = [&] { return finished.first().first().value<ScanOutcome>(); };
    const auto stored = db.trackForPath(target);
    QVERIFY(!stored.path.isEmpty());
    QCOMPARE(outcome().error, QString());
    m_core->player()->appendTracks({stored, db.trackForPath(paths.last()), stored});
    const auto *player = m_runtime->client()->player();
    QTRY_COMPARE(player->queue().size(), 3);
    tags.clear();

    const auto playlist = playlists.createPlaylist(QStringLiteral("Repeated tracks"));
    const PlaylistItem repeat{.trackPath = target};
    const auto ids = playlists.appendItems(playlist, {repeat, repeat, repeat});
    QCOMPARE(ids.size(), 3);

    PlaylistDatabase editor(QStringLiteral("lease-playlist-availability"));
    QVERIFY2(editor.open(m_core->playlistDatabasePath()), qPrintable(editor.lastError()));
    QSqlQuery fault(QSqlDatabase::database(QStringLiteral("lease-playlist-availability")));
    const QString refuse = QStringLiteral(
        "CREATE TRIGGER refuse_presence BEFORE UPDATE OF scan_missing ON playlist_items "
        "BEGIN SELECT RAISE(ABORT, 'playlist availability refused'); END");
    const QString accept = QStringLiteral("DROP TRIGGER refuse_presence");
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
    QVERIFY(fault.exec(refuse));
    scan();
    QVERIFY(outcome().error.contains(QStringLiteral("playlist availability refused")));
    QVERIFY(db.trackForPath(target).missing);
    QCOMPARE(missing.size(), 1);
    QCOMPARE(receipts, onlyFinished);
    QCOMPARE(statuses(), matched);
    QTRY_VERIFY(player->queue().at(0).missing && player->queue().at(2).missing);

    QVERIFY(fault.exec(accept));
    scan();
    QCOMPARE(outcome().error, QString());
    QCOMPARE(statuses(), allMissing);
    QCOMPARE(receipts, playlistThenFinished);
    QCOMPARE(missing.size(), 1);

    QVERIFY(QFile::rename(aside, target));
    QVERIFY(fault.exec(refuse));
    scan();
    QVERIFY(outcome().error.contains(QStringLiteral("playlist availability refused")));
    QVERIFY(!db.trackForPath(target).missing);
    QCOMPARE(present.size(), 1);
    QCOMPARE(statuses(), allMissing);
    QCOMPARE(receipts, onlyFinished);
    QTRY_VERIFY(!player->queue().at(0).missing && !player->queue().at(2).missing);

    QVERIFY(fault.exec(accept));
    auto item = playlists.items(playlist).at(0);
    item.comment = QStringLiteral("Keep the comment on the recovered occurrence");
    QVERIFY(editor.updateItem(item));
    auto retargeted = playlists.items(playlist).at(2);
    retargeted.trackPath = paths.last();
    QVERIFY(editor.updateItem(retargeted));
    scan();
    QCOMPARE(outcome().error, QString());
    QCOMPARE(outcome().skipped, 2);
    QCOMPARE(statuses(), restored);
    QCOMPARE(receipts, playlistThenFinished);
    QCOMPARE(present.size(), 1);
    QVERIFY(tags.isEmpty());
    QCOMPARE(db.trackForPath(target).fileMtime, stored.fileMtime);
    const auto recovered = playlists.items(playlist);
    QCOMPARE(recovered.at(0).comment, item.comment);
    QCOMPARE(recovered.at(2).trackPath, retargeted.trackPath);
    for (qsizetype i = 0; i < ids.size(); ++i) {
        QCOMPARE(recovered.at(i).id, ids.at(i));
        QCOMPARE(recovered.at(i).ordinal, i);
    }
    scan();
    QCOMPARE(receipts, onlyFinished);

    // A newer disappearance wins over a previously refused restoration.
    QVERIFY(QFile::rename(target, aside));
    scan();
    QCOMPARE(statuses(), allMissing);
    QVERIFY(QFile::rename(aside, target));
    QVERIFY(fault.exec(refuse));
    scan();
    QVERIFY(outcome().error.contains(QStringLiteral("playlist availability refused")));
    QVERIFY(QFile::rename(target, aside));
    QVERIFY(fault.exec(accept));
    scan();
    QCOMPARE(outcome().error, QString());
    QVERIFY(db.trackForPath(target).missing);
    QCOMPARE(statuses(), allMissing);
    QCOMPARE(receipts, onlyFinished);

    // A changed return can still refresh metadata before repairing the
    // playlist on the retry, even though availability already committed.
    QVERIFY(QFile::rename(aside, target));
    QFile changed(target);
    QVERIFY(changed.open(QIODevice::ReadWrite));
    QVERIFY(changed.setFileTime(QFileInfo(target).lastModified().addSecs(8), QFileDevice::FileModificationTime));
    changed.close();
    QVERIFY(fault.exec(refuse));
    scan();
    QVERIFY(outcome().error.contains(QStringLiteral("playlist availability refused")));
    QVERIFY(fault.exec(accept));
    scan();
    QCOMPARE(outcome().error, QString());
    QCOMPARE(outcome().indexed, 1);
    QCOMPARE(tags.size(), 1);
    QCOMPARE(statuses(), restored);
    QCOMPARE(receipts, playlistThenFinished);
}

QTEST_MAIN(ScanDeliveryTest)
#include "test_scan_delivery.moc"
