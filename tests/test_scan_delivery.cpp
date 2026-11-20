#include <sstream>
#include <memory>
#include <atomic>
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
#include "db/SettingsStore.h"
#include "FingerprintCursorFixture.h"
#include "player/PlayerCore.h"
#include "scanner/ScanIngestService.h"
#include "scanner/ScanPipeline.h"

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
    auto &ingest = m_service->ingest();
    connect(&ingest, &ScanIngestService::placeholdersCommitted, &observations, [this, gate, &observations] {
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
    ScanIngestService *ingest = &m_service->ingest();
    QVERIFY(ingest != nullptr);
    qsizetype committed = 0;
    QStringList seen;
    QObject observations;
    connect(ingest, &ScanIngestService::placeholdersCommitted, &observations, [&](quint64, qsizetype rows) {
        // Later chunks may already be committed too; this one must be.
        committed += rows;
        seen.append(QStringLiteral("placeholders %1 visible %2 refresh %3")
                        .arg(committed).arg(countTracks(QStringLiteral("metadata_scanned = 0")) >= committed)
                        .arg(m_window->m_scanController->m_refresh->isActive()));
    }, Qt::QueuedConnection);
    connect(ingest, &ScanIngestService::tracksCommitted, &observations, [&](quint64, const QVector<Track> &tracks) {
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

QTEST_MAIN(ScanDeliveryTest)
#include "test_scan_delivery.moc"
