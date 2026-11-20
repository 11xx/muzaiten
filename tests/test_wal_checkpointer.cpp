#include "StoreFixtureFile.h"
#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "db/WalCheckpointer.h"
#include "scrobble/ListenHistoryStore.h"

#include <QElapsedTimer>
#include <QEventLoop>
#include <QTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QtEndian>
#include <QtTest>

using namespace std::chrono_literals;

// The WAL file header (sqlite.org/fileformat2.html#walformat) holds the page
// size at offset 8 and a checkpoint sequence number at offset 12 that each
// restart of the WAL increments; restarting follows only a checkpoint that
// copied every frame.
struct WalHeader {
    quint32 pageSize = 0;
    quint32 checkpointSequence = 0;
    qint64 frames = 0;
};

static std::optional<WalHeader> walHeader(const QString &databasePath)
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

static ListenHistoryStore::RadioPickEvent radioPick(int index)
{
    ListenHistoryStore::RadioPickEvent event;
    event.occurredAtSecs = 1760000000;
    event.track.path = QStringLiteral("/music/artist/album/%1.flac").arg(index, 6, 10, QLatin1Char('0'));
    event.sessionKind = QStringLiteral("seeded");
    event.exploration0To100 = 30;
    event.weightsJson = QByteArrayLiteral("{\"genre\":1.0}");
    event.components = {{QStringLiteral("genre"), 2.5}};
    event.score = 2.5;
    return event;
}

// Complete each intended transaction through the writer's asynchronous barrier.
// Merely accepting an edit does not establish any WAL frames on disk.
static bool flushSettings(SettingsStore &store)
{
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    deadline.setInterval(10000);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    bool finished = false;
    bool persisted = false;
    store.mirror()->flush(&loop, [&](bool ok) {
        finished = true;
        persisted = ok;
        loop.quit();
    });
    deadline.start();
    loop.exec();
    return finished && persisted;
}

static bool stopSettings(SettingsStore &store, WalCheckpointer *checkpointer = nullptr)
{
    QObject context;
    bool mirrorStopped = false;
    bool checkpointerStopped = checkpointer == nullptr;
    QObject::connect(store.mirror().get(), &SettingsMirror::stopped, &context, [&] { mirrorStopped = true; });
    store.mirror()->stop();
    if (checkpointer) checkpointer->shutdown(&context, [&] { checkpointerStopped = true; });
    return QTest::qWaitFor([&] { return mirrorStopped && checkpointerStopped; }, 10000);
}

class TestWalCheckpointer final : public QObject {
    Q_OBJECT

private slots:
    void historyRecordingNeverCheckpoints();
    void settingsWritesNeverCheckpoint();
    void checkpointerRestartsTheWalOnceWritesPause();
    void checkpointerLeavesASmallWalAlone();
    void checkpointerCheckpointsWritesThatNeverPause();
};

// Claim: once its checkpoints are handed off, the history connection records
// 2,000 radio picks without ever checkpointing or restarting the WAL. Rejects a
// connection that still checkpoints automatically: past about 1,000 WAL pages
// one pick's commit runs the checkpoint and the next restarts the WAL, both
// on the recording thread.
void TestWalCheckpointer::historyRecordingNeverCheckpoints()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    ListenHistoryStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(store.disableAutoCheckpoint());
    const std::optional<WalHeader> before = walHeader(path);
    QVERIFY(before.has_value());

    for (int i = 0; i < 2000; ++i) QVERIFY(store.recordRadioPick(radioPick(i)));

    const std::optional<WalHeader> after = walHeader(path);
    QVERIFY(after.has_value());
    QCOMPARE(after->checkpointSequence, before->checkpointSequence);
    QVERIFY2(after->frames > 1000, "the picks must outgrow the automatic checkpoint threshold");
    QCOMPARE(store.radioPickEvents().size(), 2000);
}

// Claim: the same holds for the settings connection, whose volume and queue
// writes append one or more frames each. Rejects automatic checkpoints left
// on, as above.
void TestWalCheckpointer::settingsWritesNeverCheckpoint()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("state.sqlite"));
    SettingsStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(store.disableAutoCheckpoint());
    QVERIFY(store.setSetting(QStringLiteral("volume"), QStringLiteral("0")));
    QVERIFY(flushSettings(store));
    const std::optional<WalHeader> before = walHeader(path);
    QVERIFY(before.has_value());

    for (int i = 1; i <= 2000; ++i) {
        QVERIFY(store.setSetting(QStringLiteral("volume"), QString::number(i % 100)));
        QVERIFY(flushSettings(store));
    }

    const std::optional<WalHeader> after = walHeader(path);
    QVERIFY(after.has_value());
    QCOMPARE(after->checkpointSequence, before->checkpointSequence);
    QVERIFY2(after->frames > 1000, "the writes must outgrow the automatic checkpoint threshold");
    QCOMPARE(store.setting(QStringLiteral("volume")), QStringLiteral("0"));
    QVERIFY(stopSettings(store));
}

// Claim: once a watched store's WAL holds kIdleCheckpointFrames frames and its
// writes pause, the checkpointer copies the WAL and restarts it itself, so the
// store's next write appends to a live WAL instead of restarting it (which
// syncs the WAL header on the writer's thread). Rejects a checkpointer that
// leaves the WAL alone, and one that checkpoints without restarting the WAL.
void TestWalCheckpointer::checkpointerRestartsTheWalOnceWritesPause()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("state.sqlite"));
    SettingsStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(store.disableAutoCheckpoint());
    WalCheckpointer checkpointer(20ms);
    for (int i = 0; i < WalCheckpointer::kIdleCheckpointFrames + 100; ++i) {
        QVERIFY(store.setSetting(QStringLiteral("key.%1").arg(i), QString::number(i)));
    }
    QVERIFY(flushSettings(store));
    // A committed WAL below the forced threshold isolates the idle condition.
    // The checkpointer starts observing after seeding, so only this pause can
    // authorize its first checkpoint.
    int value = 0;
    while (walHeader(path)->frames < WalCheckpointer::kIdleCheckpointFrames + 100) {
        QVERIFY(store.setSetting(QStringLiteral("wal.threshold"), QString::number(++value)));
        QVERIFY(flushSettings(store));
    }
    const std::optional<WalHeader> written = walHeader(path);
    QVERIFY(written.has_value());
    QVERIFY(written->frames >= WalCheckpointer::kIdleCheckpointFrames);
    QVERIFY(written->frames < WalCheckpointer::kForcedCheckpointFrames);
    QVERIFY(checkpointer.watch(StoreFixtureFile::at(path)));

    // Restarted, and truncated to the restarting write's one frame.
    QTRY_VERIFY_WITH_TIMEOUT(walHeader(path)->checkpointSequence != written->checkpointSequence
                                 && walHeader(path)->frames == 1, 5000);
    const std::optional<WalHeader> restarted = walHeader(path);
    QVERIFY(store.setSetting(QStringLiteral("after"), QStringLiteral("restart")));
    QVERIFY(flushSettings(store));
    QCOMPARE(walHeader(path)->checkpointSequence, restarted->checkpointSequence);
    QCOMPARE(store.setting(QStringLiteral("key.%1").arg(WalCheckpointer::kIdleCheckpointFrames + 99)),
             QString::number(WalCheckpointer::kIdleCheckpointFrames + 99));
    QCOMPARE(store.setting(QStringLiteral("after")), QStringLiteral("restart"));
    QVERIFY(stopSettings(store, &checkpointer));
}

// Claim: a WAL below kIdleCheckpointFrames is left alone however long its
// writes pause, so a store written a little at a time (a playback position
// every few seconds) is not checkpointed and synced after every write. Rejects
// a checkpointer that checkpoints whenever writes pause.
void TestWalCheckpointer::checkpointerLeavesASmallWalAlone()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("state.sqlite"));
    SettingsStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(store.disableAutoCheckpoint());
    WalCheckpointer checkpointer(10ms);
    QVERIFY(checkpointer.watch(StoreFixtureFile::at(path)));

    for (int i = 0; i < 50; ++i) QVERIFY(store.setSetting(QStringLiteral("key.%1").arg(i), QString::number(i)));
    QVERIFY(flushSettings(store));
    const std::optional<WalHeader> written = walHeader(path);
    QVERIFY(written.has_value());
    QTest::qWait(300);
    QCOMPARE(walHeader(path)->checkpointSequence, written->checkpointSequence);
    QCOMPARE(walHeader(path)->frames, written->frames);
    QVERIFY(stopSettings(store, &checkpointer));
}

// Claim: writes that never pause are checkpointed once the WAL reaches
// kForcedCheckpointFrames, before SQLite's own threshold, so the WAL is synced
// at least as often as automatic checkpoints would sync it. Rejects a
// checkpointer that waits for a pause that never comes.
void TestWalCheckpointer::checkpointerCheckpointsWritesThatNeverPause()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("state.sqlite"));
    SettingsStore store(path);
    QVERIFY(store.isOpen());
    QVERIFY(store.disableAutoCheckpoint());
    WalCheckpointer checkpointer(10ms);
    QVERIFY(checkpointer.watch(StoreFixtureFile::at(path)));
    QVERIFY(store.setSetting(QStringLiteral("volume"), QStringLiteral("0")));
    QVERIFY(flushSettings(store));
    const std::optional<WalHeader> before = walHeader(path);
    QVERIFY(before.has_value());

    QElapsedTimer writing;
    writing.start();
    int value = 0;
    qint64 mostFrames = 0;
    while (walHeader(path)->checkpointSequence == before->checkpointSequence && writing.elapsed() < 10000) {
        QVERIFY(store.setSetting(QStringLiteral("volume"), QString::number(++value % 100)));
        QVERIFY(flushSettings(store));
        mostFrames = std::max(mostFrames, walHeader(path)->frames);
        QThread::usleep(500);
    }
    QVERIFY2(walHeader(path)->checkpointSequence != before->checkpointSequence,
             "continuous writes must be checkpointed without a pause");
    QVERIFY2(mostFrames < 1000, "the checkpoint must come before SQLite's automatic threshold");
    QVERIFY(stopSettings(store, &checkpointer));
}

QTEST_MAIN(TestWalCheckpointer)
#include "test_wal_checkpointer.moc"
