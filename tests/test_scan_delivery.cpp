#include <sstream>
#include <memory>
#define private public
#include "app/AppCore.h"
#include "ui/MainWindow.h"
#include "ui/ScanController.h"
#undef private
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "FingerprintCursorFixture.h"
#include "scanner/ScanPipeline.h"

#include <QApplication>
#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMessageBox>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTest>
#include <QThread>
#include <QTimer>

// Scan ingestion at the ScanController boundary: a real AppCore, MainWindow,
// ScanPipeline and library database in an isolated state root.
class ScanDeliveryTest final : public QObject {
    Q_OBJECT

private slots:
    void init();
    void cleanup();
    void tagBatchFailureStopsScanOnce();
    void fillFailureStopsFillOnce();
    void fingerprintsAreReadOffTheWindowConnection();
    void cancelDuringFingerprintReadStartsNothing();

private:
    bool writeWav(const QString &path);
    QStringList writeAlbum(const QString &root, int count);
    void startWindow(bool holdFill);
    QSqlDatabase libraryConnection() const;
    Track knownTrack(const QString &path, qint64 size) const;

    std::unique_ptr<QTemporaryDir> m_state;
    std::unique_ptr<AppCore> m_core;
    std::unique_ptr<MainWindow> m_window;
    QStringList m_messages;
    QStringList m_dialogs;
    QTimer m_dismiss;
};

void ScanDeliveryTest::init()
{
    m_state = std::make_unique<QTemporaryDir>();
    QVERIFY(m_state->isValid());
    qputenv("MUZAITEN_STATE_ROOT", m_state->filePath(QStringLiteral("state")).toUtf8());
    qputenv("MUZAITEN_DEMO_SILENT_AUDIO", "1");
    m_messages.clear();
    m_dialogs.clear();
    m_core = std::make_unique<AppCore>();
}

void ScanDeliveryTest::cleanup()
{
    m_dismiss.stop();
    m_dismiss.disconnect();
    m_window.reset();
    m_core.reset();
    m_state.reset();
    qunsetenv("MUZAITEN_STATE_ROOT");
    qunsetenv("MUZAITEN_DEMO_SILENT_AUDIO");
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
    const QString album = root + QStringLiteral("/Artist/Album");
    QStringList paths;
    if (!QDir().mkpath(album)) return {};
    for (int i = 0; i < count; ++i) {
        const QString path = album + QStringLiteral("/%1.wav").arg(i, 4, 10, QLatin1Char('0'));
        if (!writeWav(path)) return {};
        paths.append(path);
    }
    return paths;
}

void ScanDeliveryTest::startWindow(bool holdFill)
{
    m_window = std::make_unique<MainWindow>(m_core.get());
    if (holdFill) {
        // A never-started thread in the fill slot keeps the lazy tag fill idle.
        m_window->m_fillThread = new QThread(m_window.get());
    }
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

    QSqlQuery fault(libraryConnection());
    QVERIFY(fault.exec(QStringLiteral(
        "CREATE TEMP TRIGGER fail_tag_batches BEFORE UPDATE ON main.tracks "
        "BEGIN SELECT RAISE(ABORT, 'injected tag batch failure'); END")));

    m_window->scanSourceRoots(database->enabledScanRoots());
    QVERIFY(m_window->m_scanThread != nullptr);
    QTRY_VERIFY_WITH_TIMEOUT(m_window->m_scanThread == nullptr, 20000);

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
        "CREATE TEMP TRIGGER fail_fill BEFORE UPDATE ON main.tracks "
        "BEGIN SELECT RAISE(ABORT, 'injected fill failure'); END")));
    int fills = 0;
    startWindow(false);
    // The window resumes the placeholder fill on the next event-loop turn.
    QTRY_VERIFY_WITH_TIMEOUT(m_window->m_fillThread != nullptr, 5000);
    ++fills;
    ScanRoot queued;
    queued.id = 7;
    queued.path = root;
    m_window->m_pendingScanRoots = {queued};
    QTimer watch;
    QThread *seen = m_window->m_fillThread;
    connect(&watch, &QTimer::timeout, this, [&] {
        if (m_window->m_fillThread != nullptr && m_window->m_fillThread != seen) {
            seen = m_window->m_fillThread;
            ++fills;
        }
    });
    watch.start(1);
    QTRY_VERIFY_WITH_TIMEOUT(m_window->m_fillThread == nullptr, 20000);
    QTest::qWait(500);
    watch.stop();

    QCOMPARE(fills, 1);
    QVERIFY(m_window->m_fillThread == nullptr);
    QVERIFY2(m_dialogs.isEmpty(), qPrintable(m_dialogs.join(QLatin1Char('\n'))));
    const QStringList failures = m_messages.filter(QStringLiteral("Metadata fill stopped:"));
    QCOMPARE(failures.size(), 1);
    QVERIFY(failures.first().contains(QStringLiteral("injected fill failure")));
    QCOMPARE(database->enumeratedOnlyCount(), 300);
    QVERIFY(!m_window->m_ingestSessionActive);
    QCOMPARE(m_window->m_pendingScanRoots.size(), 1);
    QCOMPARE(m_window->m_pendingScanRoots.first().id, 7);
    QVERIFY(fault.exec(QStringLiteral("DROP TRIGGER fail_fill")));
    QVERIFY2(database->beginTransaction(), qPrintable(database->lastError()));
    QVERIFY2(database->commitTransaction(), qPrintable(database->lastError()));
}

// Claim: scan start reads the known tracks over the scan's own connection, so
// the window's connection does no fingerprint read. Rejects a GUI-thread read:
// the fault below exists only on the window's connection and aborts that read.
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

    m_window->startScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(m_window->m_scanThread == nullptr, 20000);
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
    m_window->startScan(root);
    QVERIFY(m_window->m_scanThread != nullptr);
    m_window->cancelScan();
    m_window->startScan(root);
    QVERIFY(m_messages.contains(QStringLiteral("A scan is already running")));
    QTRY_VERIFY_WITH_TIMEOUT(m_window->m_scanThread == nullptr, 20000);
    QCOMPARE(m_core->database()->enumeratedOnlyCount(), 0);
    QVERIFY(!m_messages.filter(QStringLiteral("Scan canceled")).isEmpty());

    m_window->startScan(root);
    QTRY_VERIFY_WITH_TIMEOUT(m_window->m_scanThread == nullptr, 20000);
    QCOMPARE(m_core->database()->enumeratedOnlyCount(), 50);
}

QTEST_MAIN(ScanDeliveryTest)
#include "test_scan_delivery.moc"
