#include <sstream>
#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <vector>

#define private public
#include "runtime/ScanService.h"
#include "scanner/ScanPipeline.h"
#undef private

#include "RuntimeFixture.h"
#include "db/Database.h"

#define private public
#include "ui/MainWindow.h"
#include "ui/SearchView.h"
#undef private
#include "search/SearchWorker.h"
#include "ui/ScanController.h"

#include "NavigationFixture.h"
#include "FingerprintCursorFixture.h"

#include <QApplication>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QMessageBox>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <QtTest>
#include <optional>

namespace {
bool writeSilentWav(const QString &path)
{
    constexpr quint32 rate = 8000;
    constexpr quint32 bytes = rate * 2;
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QDataStream out(&file);
    out.setByteOrder(QDataStream::LittleEndian);
    out.writeRawData("RIFF", 4);
    out << quint32{36 + bytes};
    out.writeRawData("WAVEfmt ", 8);
    out << quint32{16} << quint16{1} << quint16{1} << rate << quint32{rate * 2} << quint16{2} << quint16{16};
    out.writeRawData("data", 4);
    out << bytes;
    for (quint32 i = 0; i < rate; ++i) out << qint16{0};
    return out.status() == QDataStream::Ok;
}
QString stateTemplate()
{
    const QString evidence = qEnvironmentVariable("MUZAITEN_TEST_EVIDENCE_DIR");
    return QDir(evidence.isEmpty() ? QDir::tempPath() : evidence).filePath(QStringLiteral("scan-navigation-XXXXXX"));
}
bool writeFeatureStoreSchema(const QString &path)
{
    const QString connection = QStringLiteral("scan-features-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    bool ok = false;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        db.setDatabaseName(path);
        if (db.open()) {
            QSqlQuery query(db);
            ok = query.exec(QStringLiteral("CREATE TABLE meta(key TEXT PRIMARY KEY, value TEXT)"))
                && query.exec(QStringLiteral("INSERT INTO meta(key, value) VALUES('schema_version', '4')"));
        }
        db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    return ok;
}
int foregroundCount(const QSignalSpy &finished)
{
    int count = 0;
    for (const auto &arguments : finished)
        if (!qvariant_cast<ScanOutcome>(arguments.first()).background) ++count;
    return count;
}
}

class ScanNavigationTest final : public QObject {
    Q_OBJECT
private slots:
    void init();
    void cleanup();
    void scanAbortsWhenFingerprintReadFails_data();
    void scanAbortsWhenFingerprintReadFails();
    void featureStoreReopensAfterFileAppears();
    void incrementalRefreshKeepsSearchIndex();
    void backgroundFillLeavesScanControlsHidden();
private:
    QTemporaryDir m_stateRoot{stateTemplate()};
    QHash<QByteArray, std::optional<QByteArray>> m_previous;
    void environment(const QByteArray &key, const QByteArray &value)
    {
        m_previous.insert(key, qEnvironmentVariableIsSet(key.constData())
            ? std::optional<QByteArray>(qgetenv(key.constData())) : std::nullopt);
        qputenv(key.constData(), value);
    }
};

void ScanNavigationTest::init()
{
    QVERIFY(m_stateRoot.isValid());
    if (!qEnvironmentVariableIsEmpty("MUZAITEN_TEST_EVIDENCE_DIR")) {
        m_stateRoot.setAutoRemove(false);
        qInfo("Retained fixture: %s", qPrintable(m_stateRoot.path()));
    }
    const QString state = m_stateRoot.filePath(QString::fromLatin1(QTest::currentDataTag()));
    QVERIFY(QDir().mkpath(state));
    environment("MUZAITEN_STATE_ROOT", state.toUtf8());
    for (const auto &kind : {QByteArray("DATA"), QByteArray("STATE"), QByteArray("CACHE"), QByteArray("CONFIG")})
        environment("MUZAITEN_" + kind + "_DIR", QDir(state).filePath(QString::fromLatin1(kind.toLower())).toUtf8());
    environment("MUZAITEN_EXTENSIONS_PATH", {});
    environment("MUZAITEN_DEMO_SILENT_AUDIO", "1");
}
void ScanNavigationTest::cleanup()
{
    for (auto it = m_previous.cbegin(); it != m_previous.cend(); ++it) {
        if (it.value()) qputenv(it.key().constData(), *it.value());
        else qunsetenv(it.key().constData());
    }
    m_previous.clear();
}
void ScanNavigationTest::scanAbortsWhenFingerprintReadFails_data()
{
    QTest::addColumn<bool>("lateFetch");
    QTest::newRow("prepare-error") << false;
    QTest::newRow("late-fetch-error") << true;
}

// Claim: a prepare or late cursor failure aborts before enumeration, emits one
// actionable error, stamps only the failed root and cancels queued roots without
// marking files missing. After repair, the queued frontend command retries both
// roots and completes even when its originating window is released.
void ScanNavigationTest::scanAbortsWhenFingerprintReadFails()
{
    QFETCH(bool, lateFetch);
    QTemporaryDir music;
    QVERIFY(music.isValid());
    const QString rootA = QDir(music.path()).filePath(QStringLiteral("a"));
    const QString rootB = QDir(music.path()).filePath(QStringLiteral("b"));
    for (const auto &root : {rootA, rootB}) {
        QVERIFY(QDir().mkpath(root));
        QVERIFY(writeSilentWav(QDir(root).filePath(QStringLiteral("new.wav"))));
    }
    NavigationFixture runtime([] { return new RuntimeTest::InertPlayback; });
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    AppCore &core = runtime.core();
    Database *database = core.database();
    Track gone;
    gone.path = QDir(rootA).filePath(QStringLiteral("gone.wav"));
    gone.parentDir = rootA;
    gone.filename = QStringLiteral("gone.wav");
    gone.title = QStringLiteral("Gone");
    gone.fileSize = 1;
    gone.fileMtime = 1;
    QVERIFY2(database->upsertTrack(gone), qPrintable(database->lastError()));
    QStringList gonePaths{gone.path};
    if (lateFetch) {
        Track late = gone;
        late.filename = QStringLiteral("late.wav");
        late.path = QDir(rootA).filePath(late.filename);
        QVERIFY2(database->upsertTrack(late), qPrintable(database->lastError()));
        gonePaths.append(late.path);
    }
    for (const auto &root : {rootA, rootB}) {
        ScanRoot scanRoot;
        scanRoot.name = QFileInfo(root).fileName();
        scanRoot.path = root;
        QVERIFY2(database->saveScanRoot(scanRoot), qPrintable(database->lastError()));
    }
    QCOMPARE(database->enabledScanRoots().size(), 2);

    const QString connection = QStringLiteral("fingerprint-fault-") + QUuid::createUuid().toString(QUuid::Id128);
    const auto removeConnection = qScopeGuard([&] { QSqlDatabase::removeDatabase(connection); });
    {
        auto fixture = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connection);
        fixture.setDatabaseName(core.databasePath());
        QVERIFY(fixture.open());
    }
    bool faultInstalled = false;
    const auto restoreFault = qScopeGuard([&] {
        if (!faultInstalled) return;
        const auto fixture = QSqlDatabase::database(connection);
        FingerprintCursorFixture::removePersistent(fixture);
    });
    const auto countTracks = [&connection](const QString &where) {
        QSqlQuery query(QSqlDatabase::database(connection));
        return query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE ") + where) && query.next()
            ? query.value(0).toInt() : -1;
    };
    QCOMPARE(countTracks(QStringLiteral("1")), gonePaths.size());
    runtime.showWindow();
    MainWindow *window = runtime.window();
    QVERIFY(window);
    QString expectedError = QStringLiteral("metadata_scanned");
    QObject fingerprintFaultContext;
    QMetaObject::Connection prepareFault;
    auto prepareFailed = std::make_shared<std::atomic_bool>(false);
    if (lateFetch) {
        const auto fixture = QSqlDatabase::database(connection);
        const QString fixtureError = FingerprintCursorFixture::installPersistent(fixture);
        QVERIFY2(fixtureError.isEmpty(), qPrintable(fixtureError));
        faultInstalled = true;
        QSqlQuery query(fixture);
        QVERIFY(query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks")) && query.next());
        QCOMPARE(query.value(0).toInt(), gonePaths.size());
        QVERIFY(query.prepare(QStringLiteral("SELECT path, file_mtime, file_size, metadata_scanned FROM tracks WHERE path = ? OR path LIKE ? ESCAPE '\\'")));
        query.addBindValue(rootA);
        query.addBindValue(rootA + QStringLiteral("/%"));
        QVERIFY(query.exec());
        QVERIFY(!query.lastError().isValid());
        QVERIFY(query.next());
        QCOMPARE(query.value(0).toString(), gone.path);
        QVERIFY(!query.lastError().isValid());
        QVERIFY(!query.next());
        QVERIFY(query.lastError().isValid());
        QCOMPARE(query.lastError().databaseText(), QStringLiteral("integer overflow"));
        expectedError = query.lastError().text();
    } else {
        // The prepare fault is local to the fingerprint reader. Browsing uses
        // independent connections whose queries must retain their real schema.
        prepareFault = connect(core.scanService(), &ScanService::busyChanged, &fingerprintFaultContext,
            [service = core.scanService(), path = core.databasePath(), rootA, prepareFailed](bool active) {
                if (!active || !service->m_scan) return;
                service->m_scan->m_options.loadFingerprints = [path, rootA, prepareFailed]() {
                    const QString name = QStringLiteral("fingerprint-prepare-") + QUuid::createUuid().toString(QUuid::Id128);
                    Database fingerprints(name);
                    if (!fingerprints.openReadOnly(path))
                        return std::expected<QHash<QString, TrackFingerprint>, QString>(std::unexpected(fingerprints.lastError()));
                    QSqlQuery fault(QSqlDatabase::database(name));
                    if (!fault.exec(QStringLiteral("PRAGMA query_only=OFF"))
                        || !fault.exec(QStringLiteral("CREATE TEMP VIEW tracks AS SELECT path,file_mtime,file_size FROM main.tracks"))
                        || !fault.exec(QStringLiteral("PRAGMA query_only=ON")))
                        return std::expected<QHash<QString, TrackFingerprint>, QString>(std::unexpected(fault.lastError().text()));
                    auto result = fingerprints.trackFingerprints(rootA);
                    prepareFailed->store(!result && result.error().contains(QStringLiteral("metadata_scanned")));
                    return result;
                };
            }, Qt::DirectConnection);
    }
    QStringList messages, notices, dialogs;
    QObject observations;
    connect(window->statusBar(), &QStatusBar::messageChanged, &observations, [&messages](const QString &message) {
        if (!message.isEmpty()) messages.append(message);
    });
    connect(runtime.client(), &CoreClient::notice, &observations, [&notices](const QString &message, int) {
        if (!message.isEmpty()) notices.append(message);
    });
    QTimer dismiss;
    connect(&dismiss, &QTimer::timeout, &observations, [&dialogs] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            dialogs.append(box->text());
            box->reject();
        }
    });
    dismiss.start(10);
    QSignalSpy finished(runtime.client(), &CoreClient::scanFinished);
    QSignalSpy missing(runtime.client(), &CoreClient::tracksMarkedMissing);
    QSignalSpy busy(runtime.client(), &CoreClient::scanBusyChanged);

    window->scanSourceRoots(database->enabledScanRoots());
    QVERIFY(runtime.drain());
    QTRY_COMPARE_WITH_TIMEOUT(foregroundCount(finished), 1, 10000);
    QTRY_VERIFY_WITH_TIMEOUT(core.scanService()->idle(), 10000);
    QVERIFY(runtime.drain());
    QTRY_VERIFY(!runtime.client()->snapshot().scanBusy);
    QTRY_VERIFY(window->m_scanProgress->isHidden());
    QTRY_VERIFY(window->m_stopScanButton->isHidden());
    QVERIFY(!window->m_stopScanButton->isEnabled());
    QVERIFY(dialogs.isEmpty());
    QCOMPARE(missing.size(), 0);
    const auto outcome = qvariant_cast<ScanOutcome>(finished.first().first());
    if (!lateFetch) QVERIFY(prepareFailed->load());
    QCOMPARE(outcome.enumerated, qint64(0));
    QCOMPARE(outcome.indexed, qint64(0));
    const QStringList failures = messages.filter(QStringLiteral("Scan aborted"));
    QCOMPARE(failures.size(), 1);
    QCOMPARE(notices.filter(QStringLiteral("Scan aborted")).size(), 1);
    QVERIFY(failures.first().contains(rootA));
    QVERIFY2(failures.first().contains(expectedError), qPrintable(failures.first()));
    QCOMPARE(window->statusBar()->currentMessage(), failures.first());
    QCOMPARE(outcome.error, failures.first());
    QCOMPARE(countTracks(QStringLiteral("1")), gonePaths.size());
    QCOMPARE(countTracks(QStringLiteral("COALESCE(missing, 0) <> 0")), 0);
    const auto failedRoots = database->scanRoots();
    QCOMPARE(failedRoots.size(), 2);
    QCOMPARE(failedRoots.at(0).path, rootA);
    QCOMPARE(failedRoots.at(0).lastError, failures.first());
    QVERIFY(failedRoots.at(1).lastScannedAt.isEmpty());
    QVERIFY(!notices.contains(QStringLiteral("Scanning %1").arg(rootB)));

    if (lateFetch) {
        const QString error = FingerprintCursorFixture::removePersistent(QSqlDatabase::database(connection));
        QVERIFY2(error.isEmpty(), qPrintable(error));
    } else {
        disconnect(prepareFault);
    }
    faultInstalled = false;
    messages.clear(); notices.clear(); finished.clear(); busy.clear();
    QPointer<MainWindow> original(window);
    bool releaseAdmitted = false;
    bool deletedAtAdmission = false;
    // Inline's owning-thread observation releases the frontend at admission,
    // before startScan starts its worker. The queued command owns its roots.
    const auto releaseWindow = connect(core.scanService(), &ScanService::busyChanged, &observations, [&](bool active) {
        if (!active || releaseAdmitted) return;
        releaseAdmitted = true;
        runtime.shell().releaseWindow();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        deletedAtAdmission = original.isNull();
    }, Qt::DirectConnection);
    window->scanSourceRoots(database->enabledScanRoots());
    QVERIFY(runtime.drain());
    QVERIFY(releaseAdmitted);
    QVERIFY(deletedAtAdmission);
    disconnect(releaseWindow);
    QVERIFY(original.isNull());
    QVERIFY(runtime.window() == nullptr);
    QTRY_COMPARE_WITH_TIMEOUT(foregroundCount(finished), 2, 20000);
    QTRY_VERIFY_WITH_TIMEOUT(core.scanService()->idle(), 20000);
    QVERIFY(runtime.drain());
    QVERIFY(dialogs.isEmpty());
    QVERIFY(notices.filter(QStringLiteral("Scan aborted")).isEmpty());
    QVERIFY(notices.contains(QStringLiteral("Scanning %1").arg(rootA)));
    QVERIFY(notices.contains(QStringLiteral("Scanning %1").arg(rootB)));
    const qsizetype firstDone = notices.indexOf(QStringLiteral("Source scan complete: %1").arg(rootA));
    QVERIFY(firstDone >= 0);
    QVERIFY(notices.lastIndexOf(QStringLiteral("Source scans complete")) > firstDone);
    QVERIFY(!busy.isEmpty());
    QVERIFY(busy.first().first().toBool());
    QCOMPARE(database->missingTrackPaths(), gonePaths);
    QCOMPARE(countTracks(QStringLiteral("path LIKE '%/new.wav'")), 2);
    for (const auto &root : database->scanRoots()) {
        QVERIFY(root.lastError.isEmpty());
        QVERIFY(!root.lastScannedAt.isEmpty());
    }
    runtime.showWindow();
    QVERIFY(runtime.window());
    QTRY_VERIFY(runtime.window()->m_scanProgress->isHidden());
    QTRY_VERIFY(runtime.window()->m_stopScanButton->isHidden());
    QVERIFY(!runtime.window()->m_stopScanButton->isEnabled());
}

// Claim: a background metadata fill is not a foreground scan. Rejects a fill
// that shows the progress bar and an enabled Stop button that cancels nothing.
void ScanNavigationTest::backgroundFillLeavesScanControlsHidden()
{
    QTemporaryDir music;
    QVERIFY(music.isValid());
    const QString path = QDir(music.path()).filePath(QStringLiteral("queued.wav"));
    QVERIFY(writeSilentWav(path));
    NavigationFixture runtime;
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    runtime.showWindow();
    MainWindow *window = runtime.window();
    QVERIFY(window != nullptr);
    AppCore &core = runtime.core();
    auto gate = std::make_shared<QSemaphore>();
    const auto releaseGate = qScopeGuard([gate] { gate->release(); });
    auto held = std::make_shared<std::atomic_bool>(false);
    QObject observations;
    connect(core.scanService(), &ScanService::busyChanged, &observations,
        [service = core.scanService(), gate, held, &observations](bool active) {
            if (!active || !service->m_fill) return;
            QObject::connect(service->m_fill, &ScanPipeline::progress, &observations,
                [gate, held](qint64, qint64, qint64, const QString &phase) {
                    if (phase == QStringLiteral("filling") && !held->exchange(true)) gate->tryAcquire(1, 10000);
                }, Qt::DirectConnection);
        }, Qt::DirectConnection);

    core.scanService()->startMetadataFill({path});
    QTRY_VERIFY_WITH_TIMEOUT(held->load() || core.scanService()->idle(), 5000);
    QCoreApplication::processEvents();
    QVERIFY(window->m_scanProgress->isHidden());
    QVERIFY(window->m_stopScanButton->isHidden());
    QVERIFY(!window->m_stopScanButton->isEnabled());

    gate->release();
    QTRY_VERIFY_WITH_TIMEOUT(core.scanService()->idle(), 10000);
}

// Claim: the throttled incremental refresh touches browse views only. Rejects
// a refresh that restarts the search-index build on every committed batch.
void ScanNavigationTest::incrementalRefreshKeepsSearchIndex()
{
    NavigationFixture runtime;
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    runtime.showWindow();
    MainWindow *window = runtime.window();
    QVERIFY(window != nullptr);
    SearchView *search = window->ensureSearchView();
    QVERIFY(search != nullptr);
    search->ensureIndexLoaded(window->databasePath());
    QVERIFY(search->m_worker != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(search->m_indexLoaded, 10000);
    QTest::qWait(300);
    QSignalSpy builds(search->m_worker, &Search::SearchWorker::cacheDecision);
    const int buildsBefore = builds.count();

    window->m_scanController->scheduleIncrementalRefresh();
    QTest::qWait(2000);

    QCOMPARE(builds.count(), buildsBefore);
    QVERIFY(search->m_indexLoaded);
}

// Claim: a reader lane that started before any analysis ran sees
// features.sqlite once it appears, instead of keeping a closed store for the
// session. Rejects a lane that builds its feature store only once.
void ScanNavigationTest::featureStoreReopensAfterFileAppears()
{
    NavigationFixture runtime;
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    LibraryReader *reader = runtime.reader();
    QVERIFY(reader != nullptr);
    const QString featuresPath = runtime.client()->environment().featuresPath;
    QVERIFY(!QFileInfo::exists(featuresPath));

    QObject context;
    QVector<bool> observed;
    const auto probe = [&] {
        bool delivered = false;
        reader->read(&context, 1, [](LibraryReader::Stores &stores) {
            return stores.features.isOpen();
        }, [&observed, &delivered](Async::Result<bool> result) {
            if (result.ok()) observed.append(*result.value);
            delivered = true;
        });
        QTRY_VERIFY_WITH_TIMEOUT(delivered, 5000);
    };
    probe();
    probe();
    QCOMPARE(observed, (QVector<bool>{false, false}));

    QVERIFY(writeFeatureStoreSchema(featuresPath));
    probe();
    probe();
    QCOMPARE(observed.mid(2), (QVector<bool>{true, true}));
}

QTEST_MAIN(ScanNavigationTest)
#include "test_scan_navigation.moc"
