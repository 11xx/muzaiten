#include "StoreFixtureFile.h"
// The library's WAL with its writers: the window's connection, which hands its
// checkpoints to a WalCheckpointer, and the scan writer's connection, which
// checkpoints its own commits and brakes on a large WAL.
#include "app/AppCore.h"
#include "RuntimeFixture.h"
#include "db/Database.h"
#include "db/WalCheckpointer.h"
#include "playback/PlaybackBackend.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QProcessEnvironment>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>
#include <QtEndian>
#include <QtTest>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <thread>

using namespace std::chrono_literals;

namespace {

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const QUrl &url) override { m_source = url; m_state = State::Playing; }
    void prepareNext(const QUrl &) override {}
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override { m_source.clear(); m_state = State::Stopped; }
    void seek(qint64) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.isEmpty(); }
    qint64 position() const override { return 0; }
    qint64 duration() const override { return 180000; }

private:
    QUrl m_source;
    State m_state = State::Stopped;
};

// The WAL file header (sqlite.org/fileformat2.html#walformat) holds the page
// size at offset 8 and a checkpoint sequence number at offset 12 that each
// restart of the WAL increments.
struct WalHeader {
    quint32 pageSize = 0;
    quint32 checkpointSequence = 0;
    qint64 frames = 0;
};

std::optional<WalHeader> walHeader(const QString &databasePath)
{
    QFile wal(databasePath + QStringLiteral("-wal"));
    if (!wal.open(QIODevice::ReadOnly)) return std::nullopt;
    const QByteArray bytes = wal.read(32);
    if (bytes.size() < 32) return std::nullopt;
    WalHeader header;
    header.pageSize = qFromBigEndian<quint32>(bytes.constData() + 8);
    header.checkpointSequence = qFromBigEndian<quint32>(bytes.constData() + 12);
    header.frames = (wal.size() - 32) / (header.pageSize + 24);
    return header;
}

QString trackPath(const QString &root, int i)
{
    return root + QStringLiteral("/music/Artist %1/Album/%2.flac").arg(i / 100).arg(i, 6, 10, QLatin1Char('0'));
}

QVector<Track> placeholders(const QString &root, int first, int count)
{
    QVector<Track> tracks;
    for (int i = first; i < first + count; ++i) {
        Track track;
        track.path = trackPath(root, i);
        track.parentDir = QFileInfo(track.path).path();
        track.filename = QFileInfo(track.path).fileName();
        track.title = QStringLiteral("Placeholder title for a reasonably long row %1").arg(i);
        track.fileSize = 1000 + i;
        track.fileMtime = 1700000000;
        tracks.append(track);
    }
    return tracks;
}

QVector<Track> tagged(const QString &root, int first, int count)
{
    QVector<Track> tracks = placeholders(root, first, count);
    for (Track &track : tracks) {
        track.artistName = QStringLiteral("Artist %1").arg(track.fileSize / 100);
        track.albumArtistName = track.artistName;
        track.albumTitle = QStringLiteral("Album");
        track.trackNumber = static_cast<int>(track.fileSize % 100);
    }
    return tracks;
}

bool acquire(ScanDelivery &delivery)
{
    const std::atomic_bool cancel = false;
    return delivery.acquire(cancel);
}

bool releasedWithin(const ScanDelivery &delivery, int released, int ms)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        if (delivery.state().released >= released) return true;
        QTest::qWait(2);
    }
    return delivery.state().released >= released;
}

int ratingCount(const QString &path)
{
    const QString name = QStringLiteral("library-ratings-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    int count = -1;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(path);
        QSqlQuery query(db);
        if (db.open() && query.exec(QStringLiteral("SELECT COUNT(*) FROM user_track_ratings")) && query.next()) {
            count = query.value(0).toInt();
        }
        query.finish();
        db.close();
    }
    QSqlDatabase::removeDatabase(name);
    return count;
}

// Every row of the tables a scan and the window write, without the columns
// that hold the time of the write.
QStringList libraryRows(const QString &path, const QString &root)
{
    const QString name = QStringLiteral("library-rows-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    QStringList rows;
    {
        QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
        db.setDatabaseName(path);
        if (db.open()) {
            QSqlQuery query(db);
            const QStringList statements{
                QStringLiteral("SELECT * FROM tracks ORDER BY path"),
                QStringLiteral("SELECT * FROM artists ORDER BY id"),
                QStringLiteral("SELECT * FROM albums ORDER BY id"),
                QStringLiteral("SELECT track_path, rating_0_100 FROM user_track_ratings ORDER BY track_path"),
            };
            for (const QString &statement : statements) {
                if (!query.exec(statement)) {
                    rows.append(query.lastError().text());
                    continue;
                }
                const QSqlRecord record = query.record();
                while (query.next()) {
                    QStringList row;
                    for (int column = 0; column < record.count(); ++column) {
                        const QString field = record.fieldName(column);
                        if (field == QLatin1String("scanned_at") || field == QLatin1String("updated_at")) continue;
                        row.append(field + QLatin1Char('=') + query.value(column).toString().replace(root, QStringLiteral("<root>")));
                    }
                    rows.append(row.join(QLatin1Char('|')));
                }
            }
            query.finish();
            db.close();
        }
    }
    QSqlDatabase::removeDatabase(name);
    return rows;
}

} // namespace

class LibraryWalTest final : public QObject {
    Q_OBJECT

private slots:
    void initTestCase();
    void ratingsNeverCheckpointOnTheWindowConnection();
    void windowConnectionOpensWithAFrameAndHandsItsCheckpointsOff();
    void passiveCheckpointDuringAnotherCountsNothingCheckpointed();
    void scanWithWindowWritesAndTheCheckpointerKeepsEveryRow();

private:
    struct ScanResult {
        QStringList failures;
        QStringList rows;
        int placeholderCommits = 0;
        int tagCommits = 0;
        qint64 mostFrames = 0;
    };
    ScanResult scanWithWindowRatings(bool checkpointer);
};

void LibraryWalTest::initTestCase()
{
    const auto environment = QProcessEnvironment::systemEnvironment();
    for (const QString &key : environment.keys()) {
        if (key.startsWith(QLatin1String("MUZAITEN_"))) qunsetenv(key.toUtf8().constData());
    }
}

// Claim: once its checkpoints are handed off, the window's library connection
// writes 2,000 ratings without ever checkpointing or restarting the WAL. Rejects
// a connection that still checkpoints automatically: about every 330 ratings
// one rating's commit runs the checkpoint and the next restarts the WAL, both on
// the GUI thread.
void LibraryWalTest::ratingsNeverCheckpointOnTheWindowConnection()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("library.sqlite"));
    Database window(QStringLiteral("library-wal-window"));
    QVERIFY2(window.open(path), qPrintable(window.lastError()));
    QVERIFY(window.writeWalFrame());
    QVERIFY(window.disableAutoCheckpoint());
    const std::optional<WalHeader> before = walHeader(path);
    QVERIFY(before.has_value());

    for (int i = 0; i < 2000; ++i) QVERIFY(window.setUserTrackRating(trackPath(dir.path(), i), 20 + (i % 5) * 20));

    const std::optional<WalHeader> after = walHeader(path);
    QVERIFY(after.has_value());
    QCOMPARE(after->checkpointSequence, before->checkpointSequence);
    QVERIFY2(after->frames > 1000, "the ratings must outgrow the automatic checkpoint threshold");
    QCOMPARE(ratingCount(path), 2000);
}

// Claim: the app opens its library connection with a WAL frame already
// written, so the session's first rating appends to a live WAL instead of
// syncing a fresh one's header, and the WalCheckpointer, not that connection,
// checkpoints and restarts the WAL its ratings grow. Rejects an open that
// leaves the WAL empty, and a window connection that checkpoints its own
// ratings.
void LibraryWalTest::windowConnectionOpensWithAFrameAndHandsItsCheckpointsOff()
{
    QTemporaryDir root(QDir::tempPath() + QStringLiteral("/library-wal-XXXXXX"));
    QVERIFY(root.isValid());
    qputenv("MUZAITEN_STATE_ROOT", root.path().toUtf8());
    QString path;
    {
        RuntimeFixture runtime([] { return new FakePlayback; });
        QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
        AppCore &core = runtime.core();
        path = core.databasePath();
    }
    QVERIFY2(!QFileInfo::exists(path + QStringLiteral("-wal")), "closing the last connection removes the WAL");

    RuntimeFixture runtime([] { return new FakePlayback; });
    QVERIFY2(runtime.start(), qPrintable(runtime.startupError()));
    AppCore &core = runtime.core();
    const std::optional<WalHeader> opened = walHeader(path);
    QVERIFY2(opened.has_value() && opened->frames >= 1, "the open must leave a WAL frame behind");

    QSqlDatabase window;
    for (const QString &name : QSqlDatabase::connectionNames()) {
        if (!name.startsWith(QLatin1String("main-"))) continue;
        const QSqlDatabase connection = QSqlDatabase::database(name, false);
        if (connection.databaseName() == path) window = connection;
    }
    QVERIFY(window.isOpen());
    QSqlQuery pragma(window);
    QVERIFY(pragma.exec(QStringLiteral("PRAGMA wal_autocheckpoint")) && pragma.next());
    QCOMPARE(pragma.value(0).toInt(), 0);
    pragma.finish();

    for (int i = 0; i < 600; ++i) QVERIFY(core.database()->setUserTrackRating(trackPath(root.path(), i), 60));
    // Restarted by the checkpointer, which truncates the file at its restart; a
    // restart by the window would leave the file at its full size.
    QTRY_VERIFY_WITH_TIMEOUT(walHeader(path)->checkpointSequence != opened->checkpointSequence
                                 && walHeader(path)->frames < WalCheckpointer::kIdleCheckpointFrames, 10000);
    QCOMPARE(ratingCount(path), 600);
}

// Claim: a PASSIVE checkpoint that finds another connection's checkpoint
// running reports the WAL as not checkpointed, so the scan writer's WAL brake
// keeps holding its producer until a checkpoint of its own succeeds. Rejects
// passing on SQLite's counts for that case (-1 and -1), which read as a fully
// checkpointed WAL and release the brake while the WAL keeps growing.
void LibraryWalTest::passiveCheckpointDuringAnotherCountsNothingCheckpointed()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("library.sqlite"));
    Database writer(QStringLiteral("library-wal-writer"));
    QVERIFY2(writer.open(path), qPrintable(writer.lastError()));
    for (int i = 0; i < 100; ++i) QVERIFY(writer.setUserTrackRating(trackPath(dir.path(), i), 40));

    // A FULL checkpoint holds the checkpoint lock while it waits for a reader
    // that still reads an older snapshot.
    const QString readerName = QStringLiteral("library-wal-reader");
    std::optional<WalHeader> written;
    Database::WalCheckpoint probe;
    {
        QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerName);
        reader.setDatabaseName(path);
        QVERIFY(reader.open());
        QSqlQuery pin(reader);
        QVERIFY(pin.exec(QStringLiteral("BEGIN")));
        QVERIFY(pin.exec(QStringLiteral("SELECT COUNT(*) FROM user_track_ratings")) && pin.next());
        for (int i = 100; i < 200; ++i) QVERIFY(writer.setUserTrackRating(trackPath(dir.path(), i), 40));
        written = walHeader(path);
        QVERIFY(written.has_value() && written->frames > 0);

        std::atomic_bool checkpointing = false;
        std::thread full([&path, &checkpointing] {
            const QString name = QStringLiteral("library-wal-full");
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                db.setDatabaseName(path);
                db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=1500"));
                if (db.open()) {
                    QSqlQuery query(db);
                    checkpointing = true;
                    query.exec(QStringLiteral("PRAGMA wal_checkpoint(FULL)"));
                    query.finish();
                }
                db.close();
            }
            QSqlDatabase::removeDatabase(name);
        });
        QElapsedTimer started;
        started.start();
        while (!checkpointing && started.elapsed() < 1000) QThread::msleep(1);
        QThread::msleep(200);
        probe = writer.checkpointWalPassive();
        full.join();
        pin.finish();
        QVERIFY(pin.exec(QStringLiteral("COMMIT")));
        reader.close();
    }
    QSqlDatabase::removeDatabase(readerName);

    QVERIFY(probe.ok);
    QVERIFY(probe.busy);
    QCOMPARE(probe.logFrames, written->frames);
    QCOMPARE(probe.checkpointedFrames, 0);
}

LibraryWalTest::ScanResult LibraryWalTest::scanWithWindowRatings(bool checkpointer)
{
    constexpr int kChunks = 40;
    constexpr int kChunkRows = 200;
    ScanResult result;
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("library.sqlite"));
    Database window(QStringLiteral("library-wal-scan-window-%1").arg(checkpointer));
    if (!window.open(path)) {
        result.failures.append(window.lastError());
        return result;
    }
    std::unique_ptr<WalCheckpointer> walCheckpointer;
    if (checkpointer) {
        window.writeWalFrame();
        walCheckpointer = std::make_unique<WalCheckpointer>(5ms);
        if (!walCheckpointer->watch(StoreFixtureFile::at(path)) || !window.disableAutoCheckpoint()) {
            result.failures.append(QStringLiteral("the checkpointer could not watch the library"));
            return result;
        }
    }
    ScanIngestService::Options options;
    // Above the size at which the checkpointer starts, so both run.
    options.walBrakeBytes = 8 * 1024 * 1024;
    options.walBrakeRetry = 5ms;
    {
        ScanIngestService service(StoreFixtureFile::at(path), options);
        connect(&service, &ScanIngestService::failed, this,
                [&](quint64, const QString &error) { result.failures.append(error); });
        connect(&service, &ScanIngestService::placeholdersCommitted, this,
                [&](quint64, qsizetype) { ++result.placeholderCommits; });
        connect(&service, &ScanIngestService::tracksCommitted, this,
                [&](quint64, const QVector<Track> &) { ++result.tagCommits; });
        auto delivery = std::make_shared<ScanDelivery>();
        const quint64 run = service.newRun();
        service.beginSession();
        int released = 0;
        int rating = 0;
        const auto rateSome = [&] {
            if (const std::optional<WalHeader> header = walHeader(path)) {
                result.mostFrames = std::max(result.mostFrames, header->frames);
            }
            for (int k = 0; k < 10; ++k, ++rating) {
                if (!window.setUserTrackRating(trackPath(dir.path(), rating * 7), 20 + (rating % 5) * 20)) {
                    result.failures.append(window.lastError());
                }
            }
        };
        for (int chunk = 0; chunk < kChunks && result.failures.isEmpty(); ++chunk) {
            if (!acquire(*delivery)) break;
            service.submitPlaceholders(run, placeholders(dir.path(), chunk * kChunkRows, kChunkRows), delivery);
            rateSome();
            if (!releasedWithin(*delivery, ++released, 10000)) result.failures.append(QStringLiteral("placeholders held"));
        }
        for (int chunk = 0; chunk < kChunks && result.failures.isEmpty(); ++chunk) {
            if (!acquire(*delivery)) break;
            service.submitTracks(run, tagged(dir.path(), chunk * kChunkRows, kChunkRows), delivery);
            rateSome();
            if (!releasedWithin(*delivery, ++released, 10000)) result.failures.append(QStringLiteral("tags held"));
        }
        bool drained = false;
        service.whenCommitted([&] { drained = true; });
        service.endSession();
        QElapsedTimer waiting;
        waiting.start();
        while (!drained && waiting.elapsed() < 10000) QTest::qWait(5);
        if (!drained) result.failures.append(QStringLiteral("the service never drained"));
        service.shutdown();
        if (!QTest::qWaitFor([&service] { return service.isStopped(); }, 10000))
            result.failures.append(QStringLiteral("the scan writer never stopped"));
    }
    if (walCheckpointer) {
        bool stopped = false;
        walCheckpointer->shutdown(this, [&stopped] { stopped = true; });
        if (!QTest::qWaitFor([&stopped] { return stopped; }, 10000))
            result.failures.append(QStringLiteral("the checkpointer never stopped"));
    }
    walCheckpointer.reset();
    result.rows = libraryRows(path, dir.path());
    return result;
}

// Claim: a scan whose writer commits and checkpoints on its own connection,
// while the window writes ratings between its chunks and the WalCheckpointer
// checkpoints and restarts the WAL from its thread, commits every chunk and
// batch and leaves the same rows as the same scan and ratings with the window
// checkpointing its own commits. Rejects a checkpointer whose restart write or
// checkpoint keeps a lock or a snapshot the scan writer needs, which fails a
// chunk with "database is locked" or holds its brake.
void LibraryWalTest::scanWithWindowWritesAndTheCheckpointerKeepsEveryRow()
{
    const ScanResult reference = scanWithWindowRatings(false);
    QVERIFY2(reference.failures.isEmpty(), qPrintable(reference.failures.join(QLatin1Char('\n'))));
    const ScanResult handedOff = scanWithWindowRatings(true);
    QVERIFY2(handedOff.failures.isEmpty(), qPrintable(handedOff.failures.join(QLatin1Char('\n'))));

    QCOMPARE(handedOff.placeholderCommits, 40);
    QCOMPARE(handedOff.tagCommits, 40);
    QCOMPARE(reference.placeholderCommits, 40);
    QCOMPARE(reference.tagCommits, 40);
    QVERIFY2(handedOff.mostFrames >= WalCheckpointer::kIdleCheckpointFrames, "the WAL must grow large enough to be checkpointed");
    QVERIFY(reference.rows.size() > 8000);
    QCOMPARE(handedOff.rows, reference.rows);
}

QTEST_MAIN(LibraryWalTest)
#include "test_library_wal.moc"
