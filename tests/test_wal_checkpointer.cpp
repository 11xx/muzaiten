#include "StoreFixtureFile.h"
#include "core/ThreadGuard.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "db/SettingsMirror.h"
#include "db/WalCheckpointer.h"
#include "scrobble/ListenHistoryStore.h"

#include <QElapsedTimer>
#include <QEventLoop>
#include <QScopeGuard>
#include <QSemaphore>
#include <QSqlDatabase>
#include <QSqlQuery>
#include <QTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QUuid>
#include <QtEndian>
#include <QtTest>

#include <atomic>
#include <thread>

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
    void burstCheckpointsPromptlyWithoutWaitingForPollTimer();
    void readerPinnedCheckpointReportsBlockedAndDrainsWhenReleased();
    void guiThreadNeverBlocksOnWalCommitHook();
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

// Claim: a tight burst of writes on a WalCheckpointer-managed database triggers
// prompt checkpointing via the SQLite WAL commit hook rather than waiting for
// the coarse poll timer, keeping live WAL frames below kMaxWalFrames while the
// checkpointer thread performs all WAL checkpoints and truncating restarts.
void TestWalCheckpointer::burstCheckpointsPromptlyWithoutWaitingForPollTimer()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("library.sqlite"));
    const QString connectionName = QStringLiteral("wal-burst-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    Database db(connectionName);
    QVERIFY2(db.open(path), qPrintable(db.lastError()));
    QVERIFY(db.writeWalFrame());

    // A 10-second poll timer cannot fire during the burst; checkpointing must
    // come from the commit hook waking the checkpointer immediately.
    WalCheckpointer checkpointer(10s);
    QVERIFY(checkpointer.watch(StoreFixtureFile::at(path)));
    QVERIFY(db.disableAutoCheckpoint());

    {
        QSqlQuery pragma(QSqlDatabase::database(connectionName, false));
        QVERIFY(pragma.exec(QStringLiteral("PRAGMA wal_autocheckpoint")) && pragma.next());
        QCOMPARE(pragma.value(0).toInt(), 0);
    }

    const std::optional<WalHeader> initial = walHeader(path);
    QVERIFY(initial.has_value());
    quint32 lastSequence = initial->checkpointSequence;
    int restarts = 0;
    qint64 mostFrames = initial->frames;

    QElapsedTimer burstTimer;
    burstTimer.start();
    constexpr int kBurstRatings = 1200;
    for (int i = 0; i < kBurstRatings; ++i) {
        QVERIFY2(db.setUserTrackRating(QStringLiteral("/music/burst/%1.flac").arg(i, 6, 10, QLatin1Char('0')),
                                       20 + (i % 5) * 20),
                 qPrintable(db.lastError()));
        const std::optional<WalHeader> current = walHeader(path);
        QVERIFY(current.has_value());
        mostFrames = std::max(mostFrames, current->frames);
        if (current->checkpointSequence != lastSequence) {
            ++restarts;
            lastSequence = current->checkpointSequence;
        }
    }
    const qint64 elapsedMs = burstTimer.elapsed();

    QVERIFY2(restarts >= 2, qPrintable(QStringLiteral("expected prompt restarts during burst, got %1").arg(restarts)));
    QVERIFY2(elapsedMs < 5000, qPrintable(QStringLiteral("burst took %1ms; must not wait for 10s poll timer").arg(elapsedMs)));
    QVERIFY2(mostFrames < WalCheckpointer::kMaxWalFrames,
             qPrintable(QStringLiteral("live WAL reached %1 frames (limit %2)")
                            .arg(mostFrames)
                            .arg(WalCheckpointer::kMaxWalFrames)));

    // A single transaction that dirties more than kMaxWalFrames distinct pages
    // must return with the WAL already checkpointed and truncated to one frame
    // by the checkpointer thread without waiting for the 10-second poll timer.
    const std::optional<WalHeader> beforeLarge = walHeader(path);
    QVERIFY(beforeLarge.has_value());
    QElapsedTimer largeTimer;
    largeTimer.start();
    QVERIFY2(db.beginImmediateTransaction(), qPrintable(db.lastError()));
    constexpr int kLargeBatchRatings = 1100;
    const QString widePrefix = QStringLiteral("/music/large/") + QString(3800, QLatin1Char('a')) + QLatin1Char('/');
    for (int i = 0; i < kLargeBatchRatings; ++i) {
        QVERIFY2(db.setUserTrackRating(widePrefix + QStringLiteral("%1.flac").arg(i, 6, 10, QLatin1Char('0')),
                                       20 + (i % 5) * 20),
                 qPrintable(db.lastError()));
    }
    QVERIFY2(db.commitTransaction(), qPrintable(db.lastError()));
    const std::optional<WalHeader> afterLarge = walHeader(path);
    QVERIFY(afterLarge.has_value());
    QVERIFY2(largeTimer.elapsed() < 5000,
             qPrintable(QStringLiteral("large commit took %1ms; must not wait for 10s poll").arg(largeTimer.elapsed())));
    QVERIFY2(afterLarge->checkpointSequence != beforeLarge->checkpointSequence,
             "a single commit crossing kMaxWalFrames must checkpoint before returning");
    QCOMPARE(afterLarge->frames, qint64(1));

    {
        QSqlQuery count(QSqlDatabase::database(connectionName, false));
        QVERIFY(count.exec(QStringLiteral("SELECT COUNT(*) FROM user_track_ratings")) && count.next());
        QCOMPARE(count.value(0).toInt(), kBurstRatings + kLargeBatchRatings);
    }

    // Also verify a SettingsStore burst (committing on SettingsMirror's worker
    // thread) triggers prompt checkpointing without waiting for the 10s poll.
    {
        const QString statePath = dir.filePath(QStringLiteral("state.sqlite"));
        SettingsStore state(statePath);
        QVERIFY(state.isOpen());
        QVERIFY(checkpointer.watch(StoreFixtureFile::at(statePath)));
        QVERIFY(state.disableAutoCheckpoint());
        QVERIFY(state.setSetting(QStringLiteral("burst"), QStringLiteral("0")));
        QVERIFY(flushSettings(state));
        const std::optional<WalHeader> stateBefore = walHeader(statePath);
        QVERIFY(stateBefore.has_value());

        quint32 stateSeq = stateBefore->checkpointSequence;
        int stateRestarts = 0;
        qint64 stateMostFrames = stateBefore->frames;
        QElapsedTimer stateTimer;
        stateTimer.start();
        for (int i = 1; i <= 1100 && stateRestarts == 0; ++i) {
            QVERIFY(state.setSetting(QStringLiteral("burst"), QString::number(i)));
            QVERIFY(flushSettings(state));
            const std::optional<WalHeader> cur = walHeader(statePath);
            QVERIFY(cur.has_value());
            stateMostFrames = std::max(stateMostFrames, cur->frames);
            if (cur->checkpointSequence != stateSeq) {
                ++stateRestarts;
                stateSeq = cur->checkpointSequence;
            }
        }
        QVERIFY2(stateRestarts >= 1, "SettingsStore burst must trigger prompt WAL checkpoint");
        QVERIFY2(stateTimer.elapsed() < 5000,
                 qPrintable(QStringLiteral("SettingsStore burst took %1ms; must not wait for 10s poll")
                                .arg(stateTimer.elapsed())));
        QVERIFY2(stateMostFrames < WalCheckpointer::kMaxWalFrames,
                 qPrintable(QStringLiteral("SettingsStore live WAL reached %1 frames").arg(stateMostFrames)));
        QVERIFY(stopSettings(state, &checkpointer));
    }
}

// Claim: when an active reader snapshot blocks PASSIVE checkpoint progress,
// WalCheckpointer distinguishes the failed/blocked attempt from durability
// progress without deadlocking a reader-dependent caller, reports
// CommitOutcome::BlockedByReader via notifyWalCommit() and slotStatus(), and
// promptly drains and restarts the WAL once the reader closes without waiting
// for the coarse poll timer. A transient reader that releases within the retry
// budget allows the waiting non-GUI writer to observe CommitOutcome::Checkpointed.
void TestWalCheckpointer::readerPinnedCheckpointReportsBlockedAndDrainsWhenReleased()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("pinned.sqlite"));
    const QString writerName = QStringLiteral("wal-pinned-writer-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    const QString readerName = QStringLiteral("wal-pinned-reader-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));

    Database db(writerName);
    QVERIFY2(db.open(path), qPrintable(db.lastError()));
    QVERIFY(db.writeWalFrame());

    // 60-second poll timer ensures any post-unblock drain comes from the
    // checkpointer's blocked-retry timer, not the coarse poll interval.
    WalCheckpointer checkpointer(60s);
    const StoreFile storeFile = StoreFixtureFile::at(path);
    QVERIFY(checkpointer.watch(storeFile));
    QVERIFY(db.disableAutoCheckpoint());

    const std::optional<WalHeader> initial = walHeader(path);
    QVERIFY(initial.has_value());

    // 1. Hold a reader snapshot on the calling thread while 1,100 non-GUI
    //    commits cross kMaxWalFrames: must NOT deadlock, must NOT advance
    //    checkpointedEpoch, and must report BlockedByReader.
    {
        QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerName);
        reader.setDatabaseName(path);
        QVERIFY(reader.open());
        QSqlQuery pin(reader);
        QVERIFY(pin.exec(QStringLiteral("BEGIN")));
        QVERIFY(pin.exec(QStringLiteral("SELECT COUNT(*) FROM user_track_ratings")) && pin.next());

        QElapsedTimer writeTimer;
        writeTimer.start();
        for (int i = 0; i < 1100; ++i) {
            QVERIFY2(db.setUserTrackRating(QStringLiteral("/music/pinned/%1.flac").arg(i, 6, 10, QLatin1Char('0')),
                                           20 + (i % 5) * 20),
                     qPrintable(db.lastError()));
        }
        QVERIFY2(writeTimer.elapsed() < 5000,
                 qPrintable(QStringLiteral("pinned burst stalled for %1ms").arg(writeTimer.elapsed())));

        const WalCheckpointer::SlotStatus blocked = WalCheckpointer::slotStatus(storeFile);
        QVERIFY(blocked.watched);
        QVERIFY(blocked.attemptEpoch > 0);
        QCOMPARE(blocked.checkpointedEpoch, quint64(0));
        QCOMPARE(blocked.lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
        QVERIFY2(blocked.lastLogFrames >= WalCheckpointer::kMaxWalFrames,
                 qPrintable(QStringLiteral("expected >= %1 log frames, got %2")
                                .arg(WalCheckpointer::kMaxWalFrames)
                                .arg(blocked.lastLogFrames)));
        QVERIFY2(blocked.lastCheckpointedFrames < blocked.lastLogFrames,
                 qPrintable(QStringLiteral("expected partial checkpoint while pinned, got %1/%2")
                                .arg(blocked.lastCheckpointedFrames)
                                .arg(blocked.lastLogFrames)));

        const WalCheckpointer::CommitOutcome directBlocked =
            WalCheckpointer::notifyWalCommit(path, blocked.lastLogFrames);
        QCOMPARE(directBlocked, WalCheckpointer::CommitOutcome::BlockedByReader);

        // Release the reader snapshot: the checkpointer must drain and restart
        // the WAL promptly via its retry timer without waiting 60 seconds.
        pin.finish();
        QVERIFY(pin.exec(QStringLiteral("COMMIT")));
        reader.close();
    }
    QSqlDatabase::removeDatabase(readerName);

    QTRY_VERIFY_WITH_TIMEOUT([&] {
        const auto st = WalCheckpointer::slotStatus(storeFile);
        const auto hdr = walHeader(path);
        return st.lastOutcome == WalCheckpointer::CommitOutcome::Checkpointed
            && st.checkpointedEpoch >= st.attemptEpoch
            && hdr.has_value()
            && hdr->checkpointSequence != initial->checkpointSequence
            && hdr->frames == 1;
    }(), 5000);

    // 2. Two consecutive short transient reader blocks (separated by a successful
    //    checkpoint and well inside the 250 ms cooldown) must BOTH wait within
    //    the retry budget and observe CommitOutcome::Checkpointed.
    for (int round = 0; round < 2; ++round) {
        const std::optional<WalHeader> beforeTransient = walHeader(path);
        QVERIFY(beforeTransient.has_value());
        QSemaphore readerPinned;
        QSemaphore releaseTransient;
        std::thread transientReader([&] {
            const QString name = QStringLiteral("wal-transient-reader-%1-%2")
                                     .arg(round)
                                     .arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                reader.setDatabaseName(path);
                if (reader.open()) {
                    QSqlQuery pin(reader);
                    pin.exec(QStringLiteral("BEGIN"));
                    pin.exec(QStringLiteral("SELECT COUNT(*) FROM user_track_ratings"));
                    pin.next();
                    readerPinned.release();
                    (void)releaseTransient.tryAcquire(1, 5000);
                    QThread::msleep(20);
                    pin.finish();
                    pin.exec(QStringLiteral("COMMIT"));
                    reader.close();
                }
            }
            QSqlDatabase::removeDatabase(name);
        });
        QVERIFY(readerPinned.tryAcquire(1, 5000));

        QVERIFY2(db.beginImmediateTransaction(), qPrintable(db.lastError()));
        const QString widePrefix = QStringLiteral("/music/transient-%1/").arg(round)
            + QString(3800, QLatin1Char('b')) + QLatin1Char('/');
        for (int i = 0; i < 1050; ++i) {
            QVERIFY2(db.setUserTrackRating(widePrefix + QStringLiteral("%1.flac").arg(i, 6, 10, QLatin1Char('0')),
                                           40),
                     qPrintable(db.lastError()));
        }
        releaseTransient.release();
        QVERIFY2(db.commitTransaction(), qPrintable(db.lastError()));
        transientReader.join();

        const WalCheckpointer::SlotStatus afterTransient = WalCheckpointer::slotStatus(storeFile);
        QCOMPARE(afterTransient.lastOutcome, WalCheckpointer::CommitOutcome::Checkpointed);
        QVERIFY(afterTransient.checkpointedEpoch >= afterTransient.attemptEpoch);
        const std::optional<WalHeader> afterTransientHeader = walHeader(path);
        QVERIFY(afterTransientHeader.has_value());
        QVERIFY(afterTransientHeader->checkpointSequence != beforeTransient->checkpointSequence);
        QCOMPARE(afterTransientHeader->frames, qint64(1));
    }

    auto stopped = std::make_shared<bool>(false);
    checkpointer.shutdown(this, [stopped] { *stopped = true; });
    QVERIFY(QTest::qWaitFor([stopped] { return *stopped; }, 5000));

    // 3. Deterministic stale-PASSIVE and superseded-blocked-epoch interleavings:
    //    (a) Pause the periodic poll worker immediately after PASSIVE returns
    //        on an older WAL snapshot and before publishing; pin a reader, commit
    //        > 1,000 frames, queue a commit notification, then release the poll.
    //        The notification must observe BlockedByReader (never Checkpointed).
    //    (b) From a verified Checkpointed state with polling disabled (10s poll
    //        interval), pin a reader, start Writer A (epoch N) and pause after
    //        its blocked PASSIVE returns; queue Writer B (epoch N+1) before
    //        epoch N publishes. Both writers must observe BlockedByReader (never
    //        a stale Checkpointed).
    const QScopeGuard clearHook([] { WalCheckpointer::setAfterCheckpointHookForTest({}); });
    {
        const QString pollPath = dir.filePath(QStringLiteral("poll-race.sqlite"));
        const QString pollInitName = QStringLiteral("wal-poll-init-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        const QString pollReaderName = QStringLiteral("wal-poll-reader-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        Database pollInitDb(pollInitName);
        QVERIFY2(pollInitDb.open(pollPath), qPrintable(pollInitDb.lastError()));
        QVERIFY(pollInitDb.writeWalFrame());
        QVERIFY(pollInitDb.disableAutoCheckpoint());
        const QString canonicalPollPath = QFileInfo(pollPath).canonicalFilePath();
        QVERIFY(!canonicalPollPath.isEmpty());

        // Seed between kIdleCheckpointFrames and kForcedCheckpointFrames on a
        // hook-free connection so only periodic poll() checkpoints this snapshot.
        {
            const QString seedConnName = QStringLiteral("wal-poll-seed-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                QSqlDatabase seedDb = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), seedConnName);
                seedDb.setDatabaseName(pollPath);
                QVERIFY(seedDb.open());
                QSqlQuery q(seedDb);
                QVERIFY(q.exec(QStringLiteral("PRAGMA wal_autocheckpoint=0")));
                const QString seedPrefix = QStringLiteral("/music/poll-seed/") + QString(3800, QLatin1Char('c')) + QLatin1Char('/');
                int row = 0;
                while (true) {
                    const auto hdr = walHeader(pollPath);
                    if (hdr.has_value() && hdr->frames >= WalCheckpointer::kIdleCheckpointFrames + 50) break;
                    QVERIFY(seedDb.transaction());
                    q.prepare(QStringLiteral("INSERT OR REPLACE INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, '2026-01-01T00:00:00Z')"));
                    for (int batch = 0; batch < 25; ++batch, ++row) {
                        q.addBindValue(seedPrefix + QStringLiteral("%1.flac").arg(row, 6, 10, QLatin1Char('0')));
                        q.addBindValue(60);
                        QVERIFY(q.exec());
                    }
                    QVERIFY(seedDb.commit());
                }
                q.finish();
                seedDb.close();
            }
            QSqlDatabase::removeDatabase(seedConnName);
        }
        const auto seedHdr = walHeader(pollPath);
        QVERIFY(seedHdr.has_value());
        QVERIFY(seedHdr->frames >= WalCheckpointer::kIdleCheckpointFrames);
        QVERIFY(seedHdr->frames < WalCheckpointer::kForcedCheckpointFrames);

        // (a) Force a periodic poll PASSIVE to pause right before publication.
        struct PollHookState {
            QString canonicalPath;
            QSemaphore pollPaused;
            QSemaphore pollResume;
            std::atomic<bool> interceptPoll{true};
            std::atomic<bool> timedOut{false};
        };
        auto hookState = std::make_shared<PollHookState>();
        hookState->canonicalPath = canonicalPollPath;
        WalCheckpointer::setAfterCheckpointHookForTest([hookState](const QString &dbPath, bool fromPoll) {
            if (fromPoll && dbPath == hookState->canonicalPath && hookState->interceptPoll.exchange(false)) {
                hookState->pollPaused.release();
                if (!hookState->pollResume.tryAcquire(1, 5000)) {
                    hookState->timedOut.store(true);
                }
            }
        });

        WalCheckpointer fastPollCheckpointer(15ms);
        const auto shutdownFastPoll = qScopeGuard([this, &fastPollCheckpointer, hookState] {
            WalCheckpointer::setAfterCheckpointHookForTest({});
            hookState->pollResume.release(4);
            if (!fastPollCheckpointer.isStopped()) {
                auto stopped = std::make_shared<bool>(false);
                fastPollCheckpointer.shutdown(this, [stopped] { *stopped = true; });
                (void)QTest::qWaitFor([stopped] { return *stopped; }, 5000);
            }
        });
        const StoreFile pollStoreFile = StoreFixtureFile::at(pollPath);
        QVERIFY(fastPollCheckpointer.watch(pollStoreFile));
        QVERIFY2(hookState->pollPaused.tryAcquire(1, 5000), "periodic poll did not hit after-checkpoint pause");

        // While periodic poll is paused after PASSIVE succeeded on the seeded
        // WAL and before publishing, pin a reader snapshot, commit > 1,000 frames
        // on a hook-free connection, then post notifyWalCommit and wait until
        // requestedEpoch advances BEFORE releasing poll().
        WalCheckpointer::CommitOutcome pinnedPollOutcome = WalCheckpointer::CommitOutcome::BelowThreshold;
        {
            const auto removeReader = qScopeGuard([&pollReaderName] { QSqlDatabase::removeDatabase(pollReaderName); });
            QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), pollReaderName);
            reader.setDatabaseName(pollPath);
            QVERIFY(reader.open());
            QSqlQuery pin(reader);
            const auto closeReader = qScopeGuard([&pin, &reader] {
                pin.finish();
                if (reader.isOpen()) {
                    QSqlQuery(reader).exec(QStringLiteral("COMMIT"));
                    reader.close();
                }
            });
            QVERIFY(pin.exec(QStringLiteral("BEGIN")));
            QVERIFY(pin.exec(QStringLiteral("SELECT COUNT(*) FROM user_track_ratings")) && pin.next());

            const QString rawPollWriterName = QStringLiteral("wal-poll-raw-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                const auto removeRaw = qScopeGuard([&rawPollWriterName] { QSqlDatabase::removeDatabase(rawPollWriterName); });
                QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), rawPollWriterName);
                raw.setDatabaseName(pollPath);
                QVERIFY(raw.open());
                QSqlQuery q(raw);
                QVERIFY(q.exec(QStringLiteral("PRAGMA wal_autocheckpoint=0")));
                QVERIFY(raw.transaction());
                q.prepare(QStringLiteral("INSERT OR REPLACE INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, '2026-01-01T00:00:00Z')"));
                const QString pinnedPrefix = QStringLiteral("/music/poll-pinned/") + QString(3800, QLatin1Char('d')) + QLatin1Char('/');
                for (int i = 0; i < 600; ++i) {
                    q.addBindValue(pinnedPrefix + QStringLiteral("%1.flac").arg(i, 6, 10, QLatin1Char('0')));
                    q.addBindValue(80);
                    QVERIFY(q.exec());
                }
                QVERIFY(raw.commit());
                q.finish();
                raw.close();
            }
            const auto pinnedHdr = walHeader(pollPath);
            QVERIFY(pinnedHdr.has_value() && pinnedHdr->frames >= WalCheckpointer::kMaxWalFrames);

            const quint64 epochBeforeNotify = WalCheckpointer::slotStatus(pollStoreFile).requestedEpoch;
            const int pinnedFrames = static_cast<int>(pinnedHdr->frames);
            std::thread notifyThread;
            const auto joinNotify = qScopeGuard([&notifyThread, hookState] {
                hookState->pollResume.release(4);
                if (notifyThread.joinable()) notifyThread.join();
            });
            notifyThread = std::thread([&] {
                pinnedPollOutcome = WalCheckpointer::notifyWalCommit(pollPath, pinnedFrames);
            });
            QTRY_VERIFY_WITH_TIMEOUT(
                WalCheckpointer::slotStatus(pollStoreFile).requestedEpoch > epochBeforeNotify, 5000);
            hookState->pollResume.release();
            notifyThread.join();

            QVERIFY2(!hookState->timedOut.load(), "periodic poll pause timed out before test release");
            QCOMPARE(pinnedPollOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
            const WalCheckpointer::SlotStatus st = WalCheckpointer::slotStatus(pollStoreFile);
            QCOMPARE(st.lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
            QVERIFY(st.attemptEpoch > st.checkpointedEpoch);
            QVERIFY(st.lastLogFrames >= WalCheckpointer::kMaxWalFrames);
            QVERIFY(st.lastCheckpointedFrames < st.lastLogFrames);
        }

        QTRY_VERIFY_WITH_TIMEOUT([&] {
            const auto st = WalCheckpointer::slotStatus(pollStoreFile);
            const auto hdr = walHeader(pollPath);
            return st.lastOutcome == WalCheckpointer::CommitOutcome::Checkpointed
                && st.checkpointedEpoch >= st.attemptEpoch
                && hdr.has_value()
                && hdr->frames == 1;
        }(), 5000);

        WalCheckpointer::setAfterCheckpointHookForTest({});
        auto pollStopped = std::make_shared<bool>(false);
        fastPollCheckpointer.shutdown(this, [pollStopped] { *pollStopped = true; });
        QVERIFY(QTest::qWaitFor([pollStopped] { return *pollStopped; }, 5000));
    }

    // (b) Superseded blocked epoch: start from a verified Checkpointed state
    //     on a slow-poll checkpointer (10s), pin a reader, pause Writer A's
    //     blocked PASSIVE right before publish, queue Writer B (epoch N+1),
    //     then hold Writer B's PASSIVE before publish until Writer A has
    //     returned so Writer B cannot mask a stale Checkpointed status; both
    //     writers must observe BlockedByReader.
    {
        const QString supPath = dir.filePath(QStringLiteral("superseded-race.sqlite"));
        const QString supWriterName = QStringLiteral("wal-sup-writer-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        Database supDb(supWriterName);
        QVERIFY2(supDb.open(supPath), qPrintable(supDb.lastError()));
        QVERIFY(supDb.writeWalFrame());
        const QString canonicalSupPath = QFileInfo(supPath).canonicalFilePath();
        QVERIFY(!canonicalSupPath.isEmpty());

        struct SupersededHookState {
            QString canonicalPath;
            QSemaphore firstPaused;
            QSemaphore firstResume;
            QSemaphore secondPaused;
            QSemaphore secondResume;
            std::atomic<int> callCount{0};
            std::atomic<bool> timedOut{false};
        };
        auto hookState = std::make_shared<SupersededHookState>();
        hookState->canonicalPath = canonicalSupPath;

        WalCheckpointer slowCheckpointer(10s);
        const auto shutdownSlow = qScopeGuard([this, &slowCheckpointer, hookState] {
            WalCheckpointer::setAfterCheckpointHookForTest({});
            hookState->firstResume.release(4);
            hookState->secondResume.release(4);
            if (!slowCheckpointer.isStopped()) {
                auto stopped = std::make_shared<bool>(false);
                slowCheckpointer.shutdown(this, [stopped] { *stopped = true; });
                (void)QTest::qWaitFor([stopped] { return *stopped; }, 5000);
            }
        });
        const StoreFile supStoreFile = StoreFixtureFile::at(supPath);
        QVERIFY(slowCheckpointer.watch(supStoreFile));
        QVERIFY(supDb.disableAutoCheckpoint());

        // Establish a clean Checkpointed state first.
        QVERIFY2(supDb.beginImmediateTransaction(), qPrintable(supDb.lastError()));
        const QString cleanPrefix = QStringLiteral("/music/sup-clean/") + QString(3800, QLatin1Char('f')) + QLatin1Char('/');
        for (int i = 0; i < 600; ++i) {
            QVERIFY2(supDb.setUserTrackRating(cleanPrefix + QStringLiteral("%1.flac").arg(i, 6, 10, QLatin1Char('0')), 70),
                     qPrintable(supDb.lastError()));
        }
        QVERIFY2(supDb.commitTransaction(), qPrintable(supDb.lastError()));
        const WalCheckpointer::SlotStatus cleanStatus = WalCheckpointer::slotStatus(supStoreFile);
        QCOMPARE(cleanStatus.lastOutcome, WalCheckpointer::CommitOutcome::Checkpointed);
        QVERIFY(cleanStatus.checkpointedEpoch >= 1);

        const QString readerBName = QStringLiteral("wal-superseded-reader-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
        {
            const auto removeReader = qScopeGuard([&readerBName] { QSqlDatabase::removeDatabase(readerBName); });
            QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerBName);
            reader.setDatabaseName(supPath);
            QVERIFY(reader.open());
            QSqlQuery pin(reader);
            const auto closeReader = qScopeGuard([&pin, &reader] {
                pin.finish();
                if (reader.isOpen()) {
                    QSqlQuery(reader).exec(QStringLiteral("COMMIT"));
                    reader.close();
                }
            });
            QVERIFY(pin.exec(QStringLiteral("BEGIN")));
            QVERIFY(pin.exec(QStringLiteral("SELECT COUNT(*) FROM user_track_ratings")) && pin.next());

            const QString rawWriterName = QStringLiteral("wal-superseded-raw-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                const auto removeRaw = qScopeGuard([&rawWriterName] { QSqlDatabase::removeDatabase(rawWriterName); });
                QSqlDatabase raw = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), rawWriterName);
                raw.setDatabaseName(supPath);
                QVERIFY(raw.open());
                QSqlQuery q(raw);
                QVERIFY(q.exec(QStringLiteral("PRAGMA wal_autocheckpoint=0")));
                QVERIFY(raw.transaction());
                q.prepare(QStringLiteral("INSERT OR REPLACE INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, '2026-01-01T00:00:00Z')"));
                const QString supPrefix = QStringLiteral("/music/superseded/") + QString(3800, QLatin1Char('e')) + QLatin1Char('/');
                for (int i = 0; i < 600; ++i) {
                    q.addBindValue(supPrefix + QStringLiteral("%1.flac").arg(i, 6, 10, QLatin1Char('0')));
                    q.addBindValue(100);
                    QVERIFY(q.exec());
                }
                QVERIFY(raw.commit());
                q.finish();
                raw.close();
            }
            const auto supHdr = walHeader(supPath);
            QVERIFY(supHdr.has_value() && supHdr->frames >= WalCheckpointer::kMaxWalFrames);
            // Confirm lastOutcome is still Checkpointed before Writer A begins.
            QCOMPARE(WalCheckpointer::slotStatus(supStoreFile).lastOutcome, WalCheckpointer::CommitOutcome::Checkpointed);

            WalCheckpointer::setAfterCheckpointHookForTest([hookState](const QString &dbPath, bool fromPoll) {
                if (fromPoll || dbPath != hookState->canonicalPath) return;
                const int call = hookState->callCount.fetch_add(1);
                if (call == 0) {
                    hookState->firstPaused.release();
                    if (!hookState->firstResume.tryAcquire(1, 5000)) {
                        hookState->timedOut.store(true);
                    }
                } else if (call == 1) {
                    hookState->secondPaused.release();
                    if (!hookState->secondResume.tryAcquire(1, 5000)) {
                        hookState->timedOut.store(true);
                    }
                }
            });

            WalCheckpointer::CommitOutcome outcomeA = WalCheckpointer::CommitOutcome::BelowThreshold;
            WalCheckpointer::CommitOutcome outcomeB = WalCheckpointer::CommitOutcome::BelowThreshold;
            const int supFrames = static_cast<int>(supHdr->frames);
            std::thread writerA;
            std::thread writerB;
            const auto joinWriters = qScopeGuard([&writerA, &writerB, hookState] {
                hookState->firstResume.release(4);
                hookState->secondResume.release(4);
                if (writerA.joinable()) writerA.join();
                if (writerB.joinable()) writerB.join();
            });
            writerA = std::thread([&] {
                outcomeA = WalCheckpointer::notifyWalCommit(supPath, supFrames);
            });
            QVERIFY2(hookState->firstPaused.tryAcquire(1, 5000), "Writer A did not hit blocked PASSIVE pause");

            const quint64 epochAfterA = WalCheckpointer::slotStatus(supStoreFile).requestedEpoch;
            writerB = std::thread([&] {
                outcomeB = WalCheckpointer::notifyWalCommit(supPath, supFrames);
            });
            QTRY_VERIFY_WITH_TIMEOUT(
                WalCheckpointer::slotStatus(supStoreFile).requestedEpoch > epochAfterA, 5000);

            // Release epoch N and hold epoch N+1 before publication until Writer A
            // finishes and captures its outcome.
            hookState->firstResume.release();
            QVERIFY2(hookState->secondPaused.tryAcquire(1, 5000), "Writer B did not hit second blocked PASSIVE pause");
            writerA.join();
            QCOMPARE(outcomeA, WalCheckpointer::CommitOutcome::BlockedByReader);
            QCOMPARE(WalCheckpointer::slotStatus(supStoreFile).lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);

            // Now release epoch N+1 while the reader is still pinned and capture Writer B.
            hookState->secondResume.release();
            writerB.join();
            WalCheckpointer::setAfterCheckpointHookForTest({});

            QVERIFY2(!hookState->timedOut.load(), "superseded PASSIVE pause timed out before test release");
            QCOMPARE(outcomeB, WalCheckpointer::CommitOutcome::BlockedByReader);
            const WalCheckpointer::SlotStatus afterSup = WalCheckpointer::slotStatus(supStoreFile);
            QCOMPARE(afterSup.lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
            QVERIFY(afterSup.attemptEpoch > afterSup.checkpointedEpoch);
        }

        QTRY_VERIFY_WITH_TIMEOUT([&] {
            const auto st = WalCheckpointer::slotStatus(supStoreFile);
            const auto hdr = walHeader(supPath);
            return st.lastOutcome == WalCheckpointer::CommitOutcome::Checkpointed
                && st.checkpointedEpoch >= st.attemptEpoch
                && hdr.has_value()
                && hdr->frames == 1;
        }(), 5000);

        auto slowStopped = std::make_shared<bool>(false);
        slowCheckpointer.shutdown(this, [slowStopped] { *slowStopped = true; });
        QVERIFY(QTest::qWaitFor([slowStopped] { return *slowStopped; }, 5000));
    }
}

// Claim: the WAL commit hook never synchronously blocks the GUI thread, even
// when a commit crosses kMaxWalFrames while another connection holds the
// checkpoint lock; the checkpointer thread still completes the checkpoint
// asynchronously once unblocked.
void TestWalCheckpointer::guiThreadNeverBlocksOnWalCommitHook()
{
    QTemporaryDir dir;
    const QString path = dir.filePath(QStringLiteral("history.sqlite"));
    ListenHistoryStore store(path);
    QVERIFY(store.isOpen());
    WalCheckpointer checkpointer(10s);
    QVERIFY(checkpointer.watch(StoreFixtureFile::at(path)));
    QVERIFY(store.disableAutoCheckpoint());

    // Seed enough frames to verify a real checkpoint occurs once unblocked.
    for (int i = 0; i < 400; ++i) QVERIFY(store.recordRadioPick(radioPick(i)));
    const std::optional<WalHeader> before = walHeader(path);
    QVERIFY(before.has_value() && before->frames > 1);

    // Pin an older snapshot and hold the SQLite checkpoint lock via a FULL
    // checkpoint on another thread so any synchronous wait in the hook would stall.
    const QString readerName = QStringLiteral("wal-gui-reader-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
    QSemaphore fullStarted;
    QSemaphore releaseReader;
    std::thread fullHolder;
    {
        QSqlDatabase reader = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), readerName);
        reader.setDatabaseName(path);
        QVERIFY(reader.open());
        QSqlQuery pin(reader);
        QVERIFY(pin.exec(QStringLiteral("BEGIN")));
        QVERIFY(pin.exec(QStringLiteral("SELECT COUNT(*) FROM radio_picks")) && pin.next());
        for (int i = 400; i < 450; ++i) QVERIFY(store.recordRadioPick(radioPick(i)));

        fullHolder = std::thread([&] {
            const QString name = QStringLiteral("wal-gui-full-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces));
            {
                QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), name);
                db.setDatabaseName(path);
                db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
                if (db.open()) {
                    QSqlQuery query(db);
                    fullStarted.release();
                    query.exec(QStringLiteral("PRAGMA wal_checkpoint(FULL)"));
                    query.finish();
                }
                db.close();
            }
            QSqlDatabase::removeDatabase(name);
        });
        QVERIFY(fullStarted.tryAcquire(1, 5000));
        QTest::qWait(50);

        qint64 guiNotifyMs = -1;
        bool hookSawGuiThread = false;
        std::unique_ptr<QThread> fakeGui(QThread::create([&] {
            ThreadGuard::markGuiThread();
            hookSawGuiThread = ThreadGuard::onGuiThread();
            QElapsedTimer timer;
            timer.start();
            WalCheckpointer::notifyWalCommit(path, WalCheckpointer::kMaxWalFrames);
            guiNotifyMs = timer.elapsed();
        }));
        fakeGui->start();
        QVERIFY(fakeGui->wait(5000));
        QVERIFY(hookSawGuiThread);
        QVERIFY2(guiNotifyMs >= 0 && guiNotifyMs < 200,
                 qPrintable(QStringLiteral("GUI-thread WAL hook notification blocked for %1ms").arg(guiNotifyMs)));

        pin.finish();
        QVERIFY(pin.exec(QStringLiteral("COMMIT")));
        reader.close();
    }
    fullHolder.join();
    QSqlDatabase::removeDatabase(readerName);

    // Triggering again after the reader releases restarts and truncates the WAL
    // on the checkpointer thread without waiting for the 10-second poll timer.
    WalCheckpointer::notifyWalCommit(path, WalCheckpointer::kForcedCheckpointFrames);
    QTRY_VERIFY_WITH_TIMEOUT(walHeader(path)->checkpointSequence != before->checkpointSequence
                                 && walHeader(path)->frames == 1, 5000);

    auto stopped = std::make_shared<bool>(false);
    checkpointer.shutdown(this, [stopped] { *stopped = true; });
    QVERIFY(QTest::qWaitFor([stopped] { return *stopped; }, 5000));
}

QTEST_MAIN(TestWalCheckpointer)
#include "test_wal_checkpointer.moc"
