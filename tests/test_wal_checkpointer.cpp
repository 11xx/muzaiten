#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "app/StoreGeneration.h"
#include "core/ThreadGuard.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "db/SettingsStore.h"
#include "db/WalCheckpointer.h"
#include "native/BinaryStream.h"
#include "native/Deadline.h"
#include "native/SqliteDb.h"
#include "scrobble/ListenHistoryStore.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <semaphore>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

using namespace std::chrono_literals;

namespace {

StoreFile makeStoreFile(std::string path)
{
    nt::TempDir root("muzaiten-store-gen-");
    nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
    return StoreGeneration::select().inputFile(std::move(path));
}

struct Semaphore {
    std::counting_semaphore<> sem{0};

    void release(int n = 1) { sem.release(n); }
    bool tryAcquireFor(int ms) { return sem.try_acquire_for(std::chrono::milliseconds(ms)); }
};

std::string pad6(int index)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%06d", index);
    return buf;
}

std::string canonicalPath(const std::filesystem::path &path)
{
    std::error_code ec;
    const auto canon = std::filesystem::canonical(path, ec);
    return ec ? std::string{} : canon.string();
}

// The WAL file header (sqlite.org/fileformat2.html#walformat) holds the page
// size at offset 8 and a checkpoint sequence number at offset 12 that each
// restart of the WAL increments; restarting follows only a checkpoint that
// copied every frame.
struct WalHeader {
    std::uint32_t pageSize = 0;
    std::uint32_t checkpointSequence = 0;
    std::int64_t frames = 0;
};

std::optional<WalHeader> walHeader(const std::string &databasePath)
{
    const auto bytes = nt::readFileBytes(databasePath + "-wal");
    if (!bytes || bytes->size() < 32) return std::nullopt;
    WalHeader header;
    header.pageSize = muzaiten::native::readBe32(bytes->data() + 8);
    header.checkpointSequence = muzaiten::native::readBe32(bytes->data() + 12);
    header.frames = static_cast<std::int64_t>(bytes->size() - 32)
        / static_cast<std::int64_t>(header.pageSize + 24);
    return header;
}

ListenHistoryStore::RadioPickEvent radioPick(int index)
{
    ListenHistoryStore::RadioPickEvent event;
    event.occurredAtSecs = 1760000000;
    event.track.path = "/music/artist/album/" + pad6(index) + ".flac";
    event.sessionKind = "seeded";
    event.exploration0To100 = 30;
    event.weightsJson = R"({"genre":1.0})";
    event.components = {{"genre", 2.5}};
    event.score = 2.5;
    return event;
}

// Complete each intended transaction through the writer's asynchronous barrier.
// Merely accepting an edit does not establish any WAL frames on disk.
bool flushSettings(SettingsStore &store)
{
    bool finished = false;
    bool persisted = false;
    store.mirror()->flush({}, [&](bool ok) {
        finished = true;
        persisted = ok;
    });
    return nt::waitFor([&] { return finished; }, 10000) && persisted;
}

bool stopSettings(SettingsStore &store, WalCheckpointer *checkpointer = nullptr)
{
    bool mirrorStopped = false;
    bool checkpointerStopped = checkpointer == nullptr;
    auto stopConn = store.mirror()->stopped.connectScoped([&] { mirrorStopped = true; });
    store.mirror()->stop();
    if (checkpointer) checkpointer->shutdown({}, [&] { checkpointerStopped = true; });
    return nt::waitFor([&] { return mirrorStopped && checkpointerStopped; }, 10000);
}

} // namespace

class TestWalCheckpointer final {
public:
    NT_SUITE(TestWalCheckpointer)
        NT_CASE(historyRecordingNeverCheckpoints)
        NT_CASE(settingsWritesNeverCheckpoint)
        NT_CASE(checkpointerRestartsTheWalOnceWritesPause)
        NT_CASE(checkpointerLeavesASmallWalAlone)
        NT_CASE(checkpointerCheckpointsWritesThatNeverPause)
        NT_CASE(burstCheckpointsPromptlyWithoutWaitingForPollTimer)
        NT_CASE(readerPinnedCheckpointReportsBlockedAndDrainsWhenReleased)
        NT_CASE(guiThreadNeverBlocksOnWalCommitHook)
    NT_END_SUITE()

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
    nt::TempDir dir;
    const std::string path = dir.filePathString("history.sqlite");
    ListenHistoryStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.disableAutoCheckpoint());
    const std::optional<WalHeader> before = walHeader(path);
    NT_VERIFY(before.has_value());

    for (int i = 0; i < 2000; ++i) NT_VERIFY(store.recordRadioPick(radioPick(i)));

    const std::optional<WalHeader> after = walHeader(path);
    NT_VERIFY(after.has_value());
    NT_COMPARE(after->checkpointSequence, before->checkpointSequence);
    NT_VERIFY2(after->frames > 1000, "the picks must outgrow the automatic checkpoint threshold");
    NT_COMPARE(store.radioPickEvents().size(), std::size_t{2000});
}

// Claim: the same holds for the settings connection, whose volume and queue
// writes append one or more frames each. Rejects automatic checkpoints left
// on, as above.
void TestWalCheckpointer::settingsWritesNeverCheckpoint()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("state.sqlite");
    SettingsStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.disableAutoCheckpoint());
    NT_VERIFY(store.setSetting("volume", "0"));
    NT_VERIFY(flushSettings(store));
    const std::optional<WalHeader> before = walHeader(path);
    NT_VERIFY(before.has_value());

    for (int i = 1; i <= 2000; ++i) {
        NT_VERIFY(store.setSetting("volume", std::to_string(i % 100)));
        NT_VERIFY(flushSettings(store));
    }

    const std::optional<WalHeader> after = walHeader(path);
    NT_VERIFY(after.has_value());
    NT_COMPARE(after->checkpointSequence, before->checkpointSequence);
    NT_VERIFY2(after->frames > 1000, "the writes must outgrow the automatic checkpoint threshold");
    NT_COMPARE(store.setting("volume"), std::string("0"));
    NT_VERIFY(stopSettings(store));
}

// Claim: once a watched store's WAL holds kIdleCheckpointFrames frames and its
// writes pause, the checkpointer copies the WAL and restarts it itself, so the
// store's next write appends to a live WAL instead of restarting it (which
// syncs the WAL header on the writer's thread). Rejects a checkpointer that
// leaves the WAL alone, and one that checkpoints without restarting the WAL.
void TestWalCheckpointer::checkpointerRestartsTheWalOnceWritesPause()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("state.sqlite");
    SettingsStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.disableAutoCheckpoint());
    WalCheckpointer checkpointer(20ms);
    for (int i = 0; i < WalCheckpointer::kIdleCheckpointFrames + 100; ++i) {
        NT_VERIFY(store.setSetting("key." + std::to_string(i), std::to_string(i)));
    }
    NT_VERIFY(flushSettings(store));
    // A committed WAL below the forced threshold isolates the idle condition.
    // The checkpointer starts observing after seeding, so only this pause can
    // authorize its first checkpoint.
    int value = 0;
    while (walHeader(path)->frames < WalCheckpointer::kIdleCheckpointFrames + 100) {
        NT_VERIFY(store.setSetting("wal.threshold", std::to_string(++value)));
        NT_VERIFY(flushSettings(store));
    }
    const std::optional<WalHeader> written = walHeader(path);
    NT_VERIFY(written.has_value());
    NT_VERIFY(written->frames >= WalCheckpointer::kIdleCheckpointFrames);
    NT_VERIFY(written->frames < WalCheckpointer::kForcedCheckpointFrames);
    NT_VERIFY(checkpointer.watch(makeStoreFile(path)));

    // Restarted, and truncated to the restarting write's one frame.
    NT_TRY_VERIFY_WITH_TIMEOUT(walHeader(path).has_value()
            && walHeader(path)->checkpointSequence != written->checkpointSequence
            && walHeader(path)->frames == 1,
        5000);
    const std::optional<WalHeader> restarted = walHeader(path);
    NT_VERIFY(store.setSetting("after", "restart"));
    NT_VERIFY(flushSettings(store));
    const std::optional<WalHeader> afterRestart = walHeader(path);
    NT_VERIFY(afterRestart.has_value());
    NT_COMPARE(afterRestart->checkpointSequence, restarted->checkpointSequence);
    NT_COMPARE(store.setting("key." + std::to_string(WalCheckpointer::kIdleCheckpointFrames + 99)),
        std::to_string(WalCheckpointer::kIdleCheckpointFrames + 99));
    NT_COMPARE(store.setting("after"), std::string("restart"));
    NT_VERIFY(stopSettings(store, &checkpointer));
}

// Claim: a WAL below kIdleCheckpointFrames is left alone however long its
// writes pause, so a store written a little at a time (a playback position
// every few seconds) is not checkpointed and synced after every write. Rejects
// a checkpointer that checkpoints whenever writes pause.
void TestWalCheckpointer::checkpointerLeavesASmallWalAlone()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("state.sqlite");
    SettingsStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.disableAutoCheckpoint());
    WalCheckpointer checkpointer(10ms);
    NT_VERIFY(checkpointer.watch(makeStoreFile(path)));

    for (int i = 0; i < 50; ++i) {
        NT_VERIFY(store.setSetting("key." + std::to_string(i), std::to_string(i)));
    }
    NT_VERIFY(flushSettings(store));
    const std::optional<WalHeader> written = walHeader(path);
    NT_VERIFY(written.has_value());
    NT_WAIT(300);
    const std::optional<WalHeader> after = walHeader(path);
    NT_VERIFY(after.has_value());
    NT_COMPARE(after->checkpointSequence, written->checkpointSequence);
    NT_COMPARE(after->frames, written->frames);
    NT_VERIFY(stopSettings(store, &checkpointer));
}

// Claim: writes that never pause are checkpointed once the WAL reaches
// kForcedCheckpointFrames, before SQLite's own threshold, so the WAL is synced
// at least as often as automatic checkpoints would sync it. Rejects a
// checkpointer that waits for a pause that never comes.
void TestWalCheckpointer::checkpointerCheckpointsWritesThatNeverPause()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("state.sqlite");
    SettingsStore store(path);
    NT_VERIFY(store.isOpen());
    NT_VERIFY(store.disableAutoCheckpoint());
    WalCheckpointer checkpointer(10ms);
    NT_VERIFY(checkpointer.watch(makeStoreFile(path)));
    NT_VERIFY(store.setSetting("volume", "0"));
    NT_VERIFY(flushSettings(store));
    const std::optional<WalHeader> before = walHeader(path);
    NT_VERIFY(before.has_value());

    muzaiten::native::ElapsedTimer writing;
    writing.start();
    int value = 0;
    std::int64_t mostFrames = 0;
    while (walHeader(path)->checkpointSequence == before->checkpointSequence && writing.elapsedMs() < 10000) {
        NT_VERIFY(store.setSetting("volume", std::to_string(++value % 100)));
        NT_VERIFY(flushSettings(store));
        mostFrames = std::max(mostFrames, walHeader(path)->frames);
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    NT_VERIFY2(walHeader(path)->checkpointSequence != before->checkpointSequence,
        "continuous writes must be checkpointed without a pause");
    NT_VERIFY2(mostFrames < 1000, "the checkpoint must come before SQLite's automatic threshold");
    NT_VERIFY(stopSettings(store, &checkpointer));
}

// Claim: a tight burst of writes on a WalCheckpointer-managed database triggers
// prompt checkpointing via the SQLite WAL commit hook rather than waiting for
// the coarse poll timer, keeping live WAL frames below kMaxWalFrames while the
// checkpointer thread performs all WAL checkpoints and truncating restarts.
void TestWalCheckpointer::burstCheckpointsPromptlyWithoutWaitingForPollTimer()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("library.sqlite");
    const std::string connectionName = "wal-burst-" + nt::randomUuid();
    Database db(connectionName);
    NT_VERIFY2(db.open(path), db.lastError());
    NT_VERIFY(db.writeWalFrame());

    // A 10-second poll timer cannot fire during the burst; checkpointing must
    // come from the commit hook waking the checkpointer immediately.
    WalCheckpointer checkpointer(10s);
    NT_VERIFY(checkpointer.watch(makeStoreFile(path)));
    NT_VERIFY(db.disableAutoCheckpoint());

    {
        auto pragma = db.sqliteDb().prepare("PRAGMA wal_autocheckpoint");
        NT_VERIFY(pragma.has_value());
        auto row = pragma->step();
        NT_VERIFY(row.has_value() && *row);
        NT_COMPARE(pragma->columnInt(0), 0);
    }

    const std::optional<WalHeader> initial = walHeader(path);
    NT_VERIFY(initial.has_value());
    std::uint32_t lastSequence = initial->checkpointSequence;
    int restarts = 0;
    std::int64_t mostFrames = initial->frames;

    muzaiten::native::ElapsedTimer burstTimer;
    burstTimer.start();
    constexpr int kBurstRatings = 1200;
    for (int i = 0; i < kBurstRatings; ++i) {
        NT_VERIFY2(db.setUserTrackRating("/music/burst/" + pad6(i) + ".flac", 20 + (i % 5) * 20),
            db.lastError());
        const std::optional<WalHeader> current = walHeader(path);
        NT_VERIFY(current.has_value());
        mostFrames = std::max(mostFrames, current->frames);
        if (current->checkpointSequence != lastSequence) {
            ++restarts;
            lastSequence = current->checkpointSequence;
        }
    }
    const std::int64_t elapsedMs = burstTimer.elapsedMs();

    NT_VERIFY2(restarts >= 2, "expected prompt restarts during burst, got " + std::to_string(restarts));
    NT_VERIFY2(elapsedMs < 5000, "burst took " + std::to_string(elapsedMs) + "ms; must not wait for 10s poll timer");
    NT_VERIFY2(mostFrames < WalCheckpointer::kMaxWalFrames,
        "live WAL reached " + std::to_string(mostFrames) + " frames (limit "
            + std::to_string(WalCheckpointer::kMaxWalFrames) + ")");

    // A single transaction that dirties more than kMaxWalFrames distinct pages
    // must return with the WAL already checkpointed and truncated to one frame
    // by the checkpointer thread without waiting for the 10-second poll timer.
    const std::optional<WalHeader> beforeLarge = walHeader(path);
    NT_VERIFY(beforeLarge.has_value());
    muzaiten::native::ElapsedTimer largeTimer;
    largeTimer.start();
    NT_VERIFY2(db.beginImmediateTransaction(), db.lastError());
    constexpr int kLargeBatchRatings = 1100;
    const std::string widePrefix = "/music/large/" + std::string(3800, 'a') + "/";
    for (int i = 0; i < kLargeBatchRatings; ++i) {
        NT_VERIFY2(db.setUserTrackRating(widePrefix + pad6(i) + ".flac", 20 + (i % 5) * 20),
            db.lastError());
    }
    NT_VERIFY2(db.commitTransaction(), db.lastError());
    const std::optional<WalHeader> afterLarge = walHeader(path);
    NT_VERIFY(afterLarge.has_value());
    NT_VERIFY2(largeTimer.elapsedMs() < 5000,
        "large commit took " + std::to_string(largeTimer.elapsedMs()) + "ms; must not wait for 10s poll");
    NT_VERIFY2(afterLarge->checkpointSequence != beforeLarge->checkpointSequence,
        "a single commit crossing kMaxWalFrames must checkpoint before returning");
    NT_COMPARE(afterLarge->frames, std::int64_t{1});

    {
        auto count = db.sqliteDb().prepare("SELECT COUNT(*) FROM user_track_ratings");
        NT_VERIFY(count.has_value());
        auto row = count->step();
        NT_VERIFY(row.has_value() && *row);
        NT_COMPARE(count->columnInt(0), kBurstRatings + kLargeBatchRatings);
    }

    // Also verify a SettingsStore burst (committing on SettingsMirror's worker
    // thread) triggers prompt checkpointing without waiting for the 10s poll.
    {
        const std::string statePath = dir.filePathString("state.sqlite");
        SettingsStore state(statePath);
        NT_VERIFY(state.isOpen());
        NT_VERIFY(checkpointer.watch(makeStoreFile(statePath)));
        NT_VERIFY(state.disableAutoCheckpoint());
        NT_VERIFY(state.setSetting("burst", "0"));
        NT_VERIFY(flushSettings(state));
        const std::optional<WalHeader> stateBefore = walHeader(statePath);
        NT_VERIFY(stateBefore.has_value());

        std::uint32_t stateSeq = stateBefore->checkpointSequence;
        int stateRestarts = 0;
        std::int64_t stateMostFrames = stateBefore->frames;
        muzaiten::native::ElapsedTimer stateTimer;
        stateTimer.start();
        for (int i = 1; i <= 1100 && stateRestarts == 0; ++i) {
            NT_VERIFY(state.setSetting("burst", std::to_string(i)));
            NT_VERIFY(flushSettings(state));
            const std::optional<WalHeader> cur = walHeader(statePath);
            NT_VERIFY(cur.has_value());
            stateMostFrames = std::max(stateMostFrames, cur->frames);
            if (cur->checkpointSequence != stateSeq) {
                ++stateRestarts;
                stateSeq = cur->checkpointSequence;
            }
        }
        NT_VERIFY2(stateRestarts >= 1, "SettingsStore burst must trigger prompt WAL checkpoint");
        NT_VERIFY2(stateTimer.elapsedMs() < 5000,
            "SettingsStore burst took " + std::to_string(stateTimer.elapsedMs()) + "ms; must not wait for 10s poll");
        NT_VERIFY2(stateMostFrames < WalCheckpointer::kMaxWalFrames,
            "SettingsStore live WAL reached " + std::to_string(stateMostFrames) + " frames");
        NT_VERIFY(stopSettings(state, &checkpointer));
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
    nt::TempDir dir;
    const std::string path = dir.filePathString("pinned.sqlite");
    const std::string writerName = "wal-pinned-writer-" + nt::randomUuid();

    Database db(writerName);
    NT_VERIFY2(db.open(path), db.lastError());
    NT_VERIFY(db.writeWalFrame());

    // 60-second poll timer ensures any post-unblock drain comes from the
    // checkpointer's blocked-retry timer, not the coarse poll interval.
    WalCheckpointer checkpointer(60s);
    const StoreFile storeFile = makeStoreFile(path);
    NT_VERIFY(checkpointer.watch(storeFile));
    NT_VERIFY(db.disableAutoCheckpoint());

    const std::optional<WalHeader> initial = walHeader(path);
    NT_VERIFY(initial.has_value());

    // 1. Hold a reader snapshot on the calling thread while 1,100 non-GUI
    //    commits cross kMaxWalFrames: must NOT deadlock, must NOT advance
    //    checkpointedEpoch, and must report BlockedByReader.
    {
        auto reader = muzaiten::native::SqliteDb::open(path);
        NT_VERIFY(reader.has_value());
        NT_VERIFY(reader->exec("BEGIN").has_value());
        {
            auto pin = reader->prepare("SELECT COUNT(*) FROM user_track_ratings");
            NT_VERIFY(pin.has_value());
            auto r = pin->step();
            NT_VERIFY(r.has_value() && *r);
        }

        muzaiten::native::ElapsedTimer writeTimer;
        writeTimer.start();
        for (int i = 0; i < 1100; ++i) {
            NT_VERIFY2(db.setUserTrackRating("/music/pinned/" + pad6(i) + ".flac", 20 + (i % 5) * 20),
                db.lastError());
        }
        NT_VERIFY2(writeTimer.elapsedMs() < 5000,
            "pinned burst stalled for " + std::to_string(writeTimer.elapsedMs()) + "ms");

        const WalCheckpointer::SlotStatus blocked = WalCheckpointer::slotStatus(storeFile);
        NT_VERIFY(blocked.watched);
        NT_VERIFY(blocked.attemptEpoch > 0);
        NT_COMPARE(blocked.checkpointedEpoch, std::uint64_t{0});
        NT_COMPARE(blocked.lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
        NT_VERIFY2(blocked.lastLogFrames >= WalCheckpointer::kMaxWalFrames,
            "expected >= " + std::to_string(WalCheckpointer::kMaxWalFrames)
                + " log frames, got " + std::to_string(blocked.lastLogFrames));
        NT_VERIFY2(blocked.lastCheckpointedFrames < blocked.lastLogFrames,
            "expected partial checkpoint while pinned, got "
                + std::to_string(blocked.lastCheckpointedFrames) + "/" + std::to_string(blocked.lastLogFrames));

        const WalCheckpointer::CommitOutcome directBlocked =
            WalCheckpointer::notifyWalCommit(path, blocked.lastLogFrames);
        NT_COMPARE(directBlocked, WalCheckpointer::CommitOutcome::BlockedByReader);

        // Release the reader snapshot: the checkpointer must drain and restart
        // the WAL promptly via its retry timer without waiting 60 seconds.
        NT_VERIFY(reader->exec("COMMIT").has_value());
    }

    NT_TRY_VERIFY_WITH_TIMEOUT([&] {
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
        NT_VERIFY(beforeTransient.has_value());
        Semaphore readerPinned;
        Semaphore releaseTransient;
        std::thread transientReader([&] {
            if (auto reader = muzaiten::native::SqliteDb::open(path)) {
                (void)reader->exec("BEGIN");
                if (auto pin = reader->prepare("SELECT COUNT(*) FROM user_track_ratings")) {
                    (void)pin->step();
                }
                readerPinned.release();
                (void)releaseTransient.tryAcquireFor(5000);
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                (void)reader->exec("COMMIT");
            }
        });
        NT_VERIFY(readerPinned.tryAcquireFor(5000));

        NT_VERIFY2(db.beginImmediateTransaction(), db.lastError());
        const std::string widePrefix = "/music/transient-" + std::to_string(round) + "/"
            + std::string(3800, 'b') + "/";
        for (int i = 0; i < 1050; ++i) {
            NT_VERIFY2(db.setUserTrackRating(widePrefix + pad6(i) + ".flac", 40), db.lastError());
        }
        releaseTransient.release();
        NT_VERIFY2(db.commitTransaction(), db.lastError());
        transientReader.join();

        const WalCheckpointer::SlotStatus afterTransient = WalCheckpointer::slotStatus(storeFile);
        NT_COMPARE(afterTransient.lastOutcome, WalCheckpointer::CommitOutcome::Checkpointed);
        NT_VERIFY(afterTransient.checkpointedEpoch >= afterTransient.attemptEpoch);
        const std::optional<WalHeader> afterTransientHeader = walHeader(path);
        NT_VERIFY(afterTransientHeader.has_value());
        NT_VERIFY(afterTransientHeader->checkpointSequence != beforeTransient->checkpointSequence);
        NT_COMPARE(afterTransientHeader->frames, std::int64_t{1});
    }

    auto stopped = std::make_shared<bool>(false);
    checkpointer.shutdown({}, [stopped] { *stopped = true; });
    NT_VERIFY(nt::waitFor([stopped] { return *stopped; }, 5000));

    // 3. Deterministic stale-PASSIVE and superseded-blocked-epoch interleavings:
    const auto clearHook = nt::makeScopeGuard([] { WalCheckpointer::setAfterCheckpointHookForTest({}); });
    {
        const std::string pollPath = dir.filePathString("poll-race.sqlite");
        const std::string pollInitName = "wal-poll-init-" + nt::randomUuid();
        Database pollInitDb(pollInitName);
        NT_VERIFY2(pollInitDb.open(pollPath), pollInitDb.lastError());
        NT_VERIFY(pollInitDb.writeWalFrame());
        NT_VERIFY(pollInitDb.disableAutoCheckpoint());
        const std::string canonicalPollPath = canonicalPath(pollPath);
        NT_VERIFY(!canonicalPollPath.empty());

        // Seed between kIdleCheckpointFrames and kForcedCheckpointFrames on a
        // hook-free connection so only periodic poll() checkpoints this snapshot.
        {
            auto seedDb = muzaiten::native::SqliteDb::open(pollPath);
            NT_VERIFY(seedDb.has_value());
            NT_VERIFY(seedDb->exec("PRAGMA wal_autocheckpoint=0").has_value());
            auto q = seedDb->prepare("INSERT OR REPLACE INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, '2026-01-01T00:00:00Z')");
            NT_VERIFY(q.has_value());
            const std::string seedPrefix = "/music/poll-seed/" + std::string(3800, 'c') + "/";
            int row = 0;
            while (true) {
                const auto hdr = walHeader(pollPath);
                if (hdr.has_value() && hdr->frames >= WalCheckpointer::kIdleCheckpointFrames + 50) break;
                NT_VERIFY(seedDb->exec("BEGIN").has_value());
                for (int batch = 0; batch < 25; ++batch, ++row) {
                    q->resetAndClear();
                    const std::string p = seedPrefix + pad6(row) + ".flac";
                    q->bind(1, std::string_view(p));
                    q->bind(2, 60);
                    NT_VERIFY(q->exec().has_value());
                }
                NT_VERIFY(seedDb->exec("COMMIT").has_value());
            }
        }
        const auto seedHdr = walHeader(pollPath);
        NT_VERIFY(seedHdr.has_value());
        NT_VERIFY(seedHdr->frames >= WalCheckpointer::kIdleCheckpointFrames);
        NT_VERIFY(seedHdr->frames < WalCheckpointer::kForcedCheckpointFrames);

        // (a) Force a periodic poll PASSIVE to pause right before publication.
        struct PollHookState {
            std::string canonicalPath;
            Semaphore pollPaused;
            Semaphore pollResume;
            std::atomic<bool> interceptPoll{true};
            std::atomic<bool> timedOut{false};
        };
        auto hookState = std::make_shared<PollHookState>();
        hookState->canonicalPath = canonicalPollPath;
        WalCheckpointer::setAfterCheckpointHookForTest([hookState](const std::string &dbPath, bool fromPoll) {
            if (fromPoll && dbPath == hookState->canonicalPath && hookState->interceptPoll.exchange(false)) {
                hookState->pollPaused.release();
                if (!hookState->pollResume.tryAcquireFor(5000)) {
                    hookState->timedOut.store(true);
                }
            }
        });

        WalCheckpointer fastPollCheckpointer(15ms);
        const auto shutdownFastPoll = nt::makeScopeGuard([&fastPollCheckpointer, hookState] {
            WalCheckpointer::setAfterCheckpointHookForTest({});
            hookState->pollResume.release(4);
            if (!fastPollCheckpointer.isStopped()) {
                auto isStopped = std::make_shared<bool>(false);
                fastPollCheckpointer.shutdown({}, [isStopped] { *isStopped = true; });
                (void)nt::waitFor([isStopped] { return *isStopped; }, 5000);
            }
        });
        const StoreFile pollStoreFile = makeStoreFile(pollPath);
        NT_VERIFY(fastPollCheckpointer.watch(pollStoreFile));
        NT_VERIFY2(hookState->pollPaused.tryAcquireFor(5000), "periodic poll did not hit after-checkpoint pause");

        // While periodic poll is paused after PASSIVE succeeded on the seeded
        // WAL and before publishing, pin a reader snapshot, commit > 1,000 frames
        // on a hook-free connection, then post notifyWalCommit and wait until
        // requestedEpoch advances BEFORE releasing poll().
        WalCheckpointer::CommitOutcome pinnedPollOutcome = WalCheckpointer::CommitOutcome::BelowThreshold;
        {
            auto reader = muzaiten::native::SqliteDb::open(pollPath);
            NT_VERIFY(reader.has_value());
            const auto closeReader = nt::makeScopeGuard([&reader] {
                if (reader->isOpen()) {
                    (void)reader->exec("COMMIT");
                    reader->close();
                }
            });
            NT_VERIFY(reader->exec("BEGIN").has_value());
            {
                auto pin = reader->prepare("SELECT COUNT(*) FROM user_track_ratings");
                NT_VERIFY(pin.has_value());
                auto r = pin->step();
                NT_VERIFY(r.has_value() && *r);
            }

            {
                auto raw = muzaiten::native::SqliteDb::open(pollPath);
                NT_VERIFY(raw.has_value());
                NT_VERIFY(raw->exec("PRAGMA wal_autocheckpoint=0").has_value());
                NT_VERIFY(raw->exec("BEGIN").has_value());
                auto q = raw->prepare("INSERT OR REPLACE INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, '2026-01-01T00:00:00Z')");
                NT_VERIFY(q.has_value());
                const std::string pinnedPrefix = "/music/poll-pinned/" + std::string(3800, 'd') + "/";
                for (int i = 0; i < 600; ++i) {
                    q->resetAndClear();
                    const std::string p = pinnedPrefix + pad6(i) + ".flac";
                    q->bind(1, std::string_view(p));
                    q->bind(2, 80);
                    NT_VERIFY(q->exec().has_value());
                }
                q->reset();
                NT_VERIFY(raw->exec("COMMIT").has_value());
            }
            const auto pinnedHdr = walHeader(pollPath);
            NT_VERIFY(pinnedHdr.has_value() && pinnedHdr->frames >= WalCheckpointer::kMaxWalFrames);

            const std::uint64_t epochBeforeNotify = WalCheckpointer::slotStatus(pollStoreFile).requestedEpoch;
            const int pinnedFrames = static_cast<int>(pinnedHdr->frames);
            std::thread notifyThread;
            const auto joinNotify = nt::makeScopeGuard([&notifyThread, hookState] {
                hookState->pollResume.release(4);
                if (notifyThread.joinable()) notifyThread.join();
            });
            notifyThread = std::thread([&] {
                pinnedPollOutcome = WalCheckpointer::notifyWalCommit(pollPath, pinnedFrames);
            });
            NT_TRY_VERIFY_WITH_TIMEOUT(
                WalCheckpointer::slotStatus(pollStoreFile).requestedEpoch > epochBeforeNotify, 5000);
            hookState->pollResume.release();
            notifyThread.join();

            NT_VERIFY2(!hookState->timedOut.load(), "periodic poll pause timed out before test release");
            NT_COMPARE(pinnedPollOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
            const WalCheckpointer::SlotStatus st = WalCheckpointer::slotStatus(pollStoreFile);
            NT_COMPARE(st.lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
            NT_VERIFY(st.attemptEpoch > st.checkpointedEpoch);
            NT_VERIFY(st.lastLogFrames >= WalCheckpointer::kMaxWalFrames);
            NT_VERIFY(st.lastCheckpointedFrames < st.lastLogFrames);
        }

        NT_TRY_VERIFY_WITH_TIMEOUT([&] {
            const auto st = WalCheckpointer::slotStatus(pollStoreFile);
            const auto hdr = walHeader(pollPath);
            return st.lastOutcome == WalCheckpointer::CommitOutcome::Checkpointed
                && st.checkpointedEpoch >= st.attemptEpoch
                && hdr.has_value()
                && hdr->frames == 1;
        }(), 5000);

        WalCheckpointer::setAfterCheckpointHookForTest({});
        auto pollStopped = std::make_shared<bool>(false);
        fastPollCheckpointer.shutdown({}, [pollStopped] { *pollStopped = true; });
        NT_VERIFY(nt::waitFor([pollStopped] { return *pollStopped; }, 5000));
    }

    // (b) Superseded blocked epoch: start from a verified Checkpointed state
    //     on a slow-poll checkpointer (10s), pin a reader, pause Writer A's
    //     blocked PASSIVE right before publish, queue Writer B (epoch N+1),
    //     then hold Writer B's PASSIVE before publish until Writer A has
    //     returned so Writer B cannot mask a stale Checkpointed status; both
    //     writers must observe BlockedByReader.
    {
        const std::string supPath = dir.filePathString("superseded-race.sqlite");
        const std::string supWriterName = "wal-sup-writer-" + nt::randomUuid();
        Database supDb(supWriterName);
        NT_VERIFY2(supDb.open(supPath), supDb.lastError());
        NT_VERIFY(supDb.writeWalFrame());
        const std::string canonicalSupPath = canonicalPath(supPath);
        NT_VERIFY(!canonicalSupPath.empty());

        struct SupersededHookState {
            std::string canonicalPath;
            Semaphore firstPaused;
            Semaphore firstResume;
            Semaphore secondPaused;
            Semaphore secondResume;
            std::atomic<int> callCount{0};
            std::atomic<bool> timedOut{false};
        };
        auto hookState = std::make_shared<SupersededHookState>();
        hookState->canonicalPath = canonicalSupPath;

        WalCheckpointer slowCheckpointer(10s);
        const auto shutdownSlow = nt::makeScopeGuard([&slowCheckpointer, hookState] {
            WalCheckpointer::setAfterCheckpointHookForTest({});
            hookState->firstResume.release(4);
            hookState->secondResume.release(4);
            if (!slowCheckpointer.isStopped()) {
                auto isStopped = std::make_shared<bool>(false);
                slowCheckpointer.shutdown({}, [isStopped] { *isStopped = true; });
                (void)nt::waitFor([isStopped] { return *isStopped; }, 5000);
            }
        });
        const StoreFile supStoreFile = makeStoreFile(supPath);
        NT_VERIFY(slowCheckpointer.watch(supStoreFile));
        NT_VERIFY(supDb.disableAutoCheckpoint());

        // Establish a clean Checkpointed state first.
        NT_VERIFY2(supDb.beginImmediateTransaction(), supDb.lastError());
        const std::string cleanPrefix = "/music/sup-clean/" + std::string(3800, 'f') + "/";
        for (int i = 0; i < 600; ++i) {
            NT_VERIFY2(supDb.setUserTrackRating(cleanPrefix + pad6(i) + ".flac", 70), supDb.lastError());
        }
        NT_VERIFY2(supDb.commitTransaction(), supDb.lastError());
        const WalCheckpointer::SlotStatus cleanStatus = WalCheckpointer::slotStatus(supStoreFile);
        NT_COMPARE(cleanStatus.lastOutcome, WalCheckpointer::CommitOutcome::Checkpointed);
        NT_VERIFY(cleanStatus.checkpointedEpoch >= 1);

        {
            auto reader = muzaiten::native::SqliteDb::open(supPath);
            NT_VERIFY(reader.has_value());
            const auto closeReader = nt::makeScopeGuard([&reader] {
                if (reader->isOpen()) {
                    (void)reader->exec("COMMIT");
                    reader->close();
                }
            });
            NT_VERIFY(reader->exec("BEGIN").has_value());
            {
                auto pin = reader->prepare("SELECT COUNT(*) FROM user_track_ratings");
                NT_VERIFY(pin.has_value());
                auto r = pin->step();
                NT_VERIFY(r.has_value() && *r);
            }

            {
                auto raw = muzaiten::native::SqliteDb::open(supPath);
                NT_VERIFY(raw.has_value());
                NT_VERIFY(raw->exec("PRAGMA wal_autocheckpoint=0").has_value());
                NT_VERIFY(raw->exec("BEGIN").has_value());
                auto q = raw->prepare("INSERT OR REPLACE INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, '2026-01-01T00:00:00Z')");
                NT_VERIFY(q.has_value());
                const std::string supPrefix = "/music/superseded/" + std::string(3800, 'e') + "/";
                for (int i = 0; i < 600; ++i) {
                    q->resetAndClear();
                    const std::string p = supPrefix + pad6(i) + ".flac";
                    q->bind(1, std::string_view(p));
                    q->bind(2, 100);
                    NT_VERIFY(q->exec().has_value());
                }
                q->reset();
                NT_VERIFY(raw->exec("COMMIT").has_value());
            }
            const auto supHdr = walHeader(supPath);
            NT_VERIFY(supHdr.has_value() && supHdr->frames >= WalCheckpointer::kMaxWalFrames);
            // Confirm lastOutcome is still Checkpointed before Writer A begins.
            NT_COMPARE(WalCheckpointer::slotStatus(supStoreFile).lastOutcome, WalCheckpointer::CommitOutcome::Checkpointed);

            WalCheckpointer::setAfterCheckpointHookForTest([hookState](const std::string &dbPath, bool fromPoll) {
                if (fromPoll || dbPath != hookState->canonicalPath) return;
                const int call = hookState->callCount.fetch_add(1);
                if (call == 0) {
                    hookState->firstPaused.release();
                    if (!hookState->firstResume.tryAcquireFor(5000)) {
                        hookState->timedOut.store(true);
                    }
                } else if (call == 1) {
                    hookState->secondPaused.release();
                    if (!hookState->secondResume.tryAcquireFor(5000)) {
                        hookState->timedOut.store(true);
                    }
                }
            });

            WalCheckpointer::CommitOutcome outcomeA = WalCheckpointer::CommitOutcome::BelowThreshold;
            WalCheckpointer::CommitOutcome outcomeB = WalCheckpointer::CommitOutcome::BelowThreshold;
            const int supFrames = static_cast<int>(supHdr->frames);
            std::thread writerA;
            std::thread writerB;
            const auto joinWriters = nt::makeScopeGuard([&writerA, &writerB, hookState] {
                hookState->firstResume.release(4);
                hookState->secondResume.release(4);
                if (writerA.joinable()) writerA.join();
                if (writerB.joinable()) writerB.join();
            });
            writerA = std::thread([&] {
                outcomeA = WalCheckpointer::notifyWalCommit(supPath, supFrames);
            });
            NT_VERIFY2(hookState->firstPaused.tryAcquireFor(5000), "Writer A did not hit blocked PASSIVE pause");

            const std::uint64_t epochAfterA = WalCheckpointer::slotStatus(supStoreFile).requestedEpoch;
            writerB = std::thread([&] {
                outcomeB = WalCheckpointer::notifyWalCommit(supPath, supFrames);
            });
            NT_TRY_VERIFY_WITH_TIMEOUT(
                WalCheckpointer::slotStatus(supStoreFile).requestedEpoch > epochAfterA, 5000);

            // Release epoch N and hold epoch N+1 before publication until Writer A
            // finishes and captures its outcome.
            hookState->firstResume.release();
            NT_VERIFY2(hookState->secondPaused.tryAcquireFor(5000), "Writer B did not hit second blocked PASSIVE pause");
            writerA.join();
            NT_COMPARE(outcomeA, WalCheckpointer::CommitOutcome::BlockedByReader);
            NT_COMPARE(WalCheckpointer::slotStatus(supStoreFile).lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);

            // Now release epoch N+1 while the reader is still pinned and capture Writer B.
            hookState->secondResume.release();
            writerB.join();
            WalCheckpointer::setAfterCheckpointHookForTest({});

            NT_VERIFY2(!hookState->timedOut.load(), "superseded PASSIVE pause timed out before test release");
            NT_COMPARE(outcomeB, WalCheckpointer::CommitOutcome::BlockedByReader);
            const WalCheckpointer::SlotStatus afterSup = WalCheckpointer::slotStatus(supStoreFile);
            NT_COMPARE(afterSup.lastOutcome, WalCheckpointer::CommitOutcome::BlockedByReader);
            NT_VERIFY(afterSup.attemptEpoch > afterSup.checkpointedEpoch);
        }

        NT_TRY_VERIFY_WITH_TIMEOUT([&] {
            const auto st = WalCheckpointer::slotStatus(supStoreFile);
            const auto hdr = walHeader(supPath);
            return st.lastOutcome == WalCheckpointer::CommitOutcome::Checkpointed
                && st.checkpointedEpoch >= st.attemptEpoch
                && hdr.has_value()
                && hdr->frames == 1;
        }(), 5000);

        auto slowStopped = std::make_shared<bool>(false);
        slowCheckpointer.shutdown({}, [slowStopped] { *slowStopped = true; });
        NT_VERIFY(nt::waitFor([slowStopped] { return *slowStopped; }, 5000));
    }
}

// Claim: the WAL commit hook never synchronously blocks the GUI thread, even
// when a commit crosses kMaxWalFrames while another connection holds the
// checkpoint lock; the checkpointer thread still completes the checkpoint
// asynchronously once unblocked.
void TestWalCheckpointer::guiThreadNeverBlocksOnWalCommitHook()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("history.sqlite");
    ListenHistoryStore store(path);
    NT_VERIFY(store.isOpen());
    WalCheckpointer checkpointer(10s);
    NT_VERIFY(checkpointer.watch(makeStoreFile(path)));
    NT_VERIFY(store.disableAutoCheckpoint());

    // Seed enough frames to verify a real checkpoint occurs once unblocked.
    for (int i = 0; i < 400; ++i) NT_VERIFY(store.recordRadioPick(radioPick(i)));
    const std::optional<WalHeader> before = walHeader(path);
    NT_VERIFY(before.has_value() && before->frames > 1);

    // Pin an older snapshot and hold the SQLite checkpoint lock via a FULL
    // checkpoint on another thread so any synchronous wait in the hook would stall.
    Semaphore fullStarted;
    std::thread fullHolder;
    {
        auto reader = muzaiten::native::SqliteDb::open(path);
        NT_VERIFY(reader.has_value());
        NT_VERIFY(reader->exec("BEGIN").has_value());
        {
            auto pin = reader->prepare("SELECT COUNT(*) FROM radio_picks");
            NT_VERIFY(pin.has_value());
            auto r = pin->step();
            NT_VERIFY(r.has_value() && *r);
        }
        for (int i = 400; i < 450; ++i) NT_VERIFY(store.recordRadioPick(radioPick(i)));

        fullHolder = std::thread([&] {
            muzaiten::native::SqliteOpenOptions opts;
            opts.busyTimeoutMs = 5000;
            if (auto db = muzaiten::native::SqliteDb::open(path, opts)) {
                fullStarted.release();
                (void)db->exec("PRAGMA wal_checkpoint(FULL)");
            }
        });
        NT_VERIFY(fullStarted.tryAcquireFor(5000));
        NT_WAIT(50);

        std::int64_t guiNotifyMs = -1;
        bool hookSawGuiThread = false;
        std::atomic<bool> fakeGuiDone{false};
        std::thread fakeGui([&] {
            ThreadGuard::markGuiThread();
            hookSawGuiThread = ThreadGuard::onGuiThread();
            muzaiten::native::ElapsedTimer timer;
            timer.start();
            WalCheckpointer::notifyWalCommit(path, WalCheckpointer::kMaxWalFrames);
            guiNotifyMs = timer.elapsedMs();
            fakeGuiDone.store(true);
        });
        NT_VERIFY(nt::waitFor([&] { return fakeGuiDone.load(); }, 5000));
        fakeGui.join();
        NT_VERIFY(hookSawGuiThread);
        NT_VERIFY2(guiNotifyMs >= 0 && guiNotifyMs < 200,
            "GUI-thread WAL hook notification blocked for " + std::to_string(guiNotifyMs) + "ms");

        NT_VERIFY(reader->exec("COMMIT").has_value());
    }
    fullHolder.join();

    // Triggering again after the reader releases restarts and truncates the WAL
    // on the checkpointer thread without waiting for the 10-second poll timer.
    WalCheckpointer::notifyWalCommit(path, WalCheckpointer::kForcedCheckpointFrames);
    NT_TRY_VERIFY_WITH_TIMEOUT(walHeader(path).has_value()
            && walHeader(path)->checkpointSequence != before->checkpointSequence
            && walHeader(path)->frames == 1,
        5000);

    auto stopped = std::make_shared<bool>(false);
    checkpointer.shutdown({}, [stopped] { *stopped = true; });
    NT_VERIFY(nt::waitFor([stopped] { return *stopped; }, 5000));
}

NT_MAIN(TestWalCheckpointer)
