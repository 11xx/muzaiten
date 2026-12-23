#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/StoreFile.h"
#include "db/Database.h"
#include "native/SqliteDb.h"
#include "scanner/LegacyScanStore.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

class StoreFixtureFile {
public:
    static StoreFile at(std::string path) { return StoreFile(std::move(path)); }
};

namespace {

// The producer's side of the gate: claims the slot as ScanPipeline does.
bool acquire(ScanDelivery &delivery)
{
    const std::atomic_bool cancel = false;
    return delivery.acquire(cancel);
}

bool releasedWithin(const ScanDelivery &delivery, int released, int ms)
{
    return nt::waitFor([&] { return delivery.state().released >= released; }, ms);
}

std::string joinLines(const std::vector<std::string> &lines)
{
    std::string out;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) out.push_back('\n');
        out += lines[i];
    }
    return out;
}

} // namespace

// The scan ingestion service against a real library file: its writes, their
// order and notifications, failure, a second writer on the file, the WAL brake
// and teardown. The test thread plays the window and the producer.
class ScanIngestServiceTest final {
public:
    NT_SUITE(ScanIngestServiceTest)
        NT_CASE(notificationsFollowTheirCommits)
        NT_CASE(rejectedWriteFailsOnceAndClosesTheGate)
        NT_CASE(secondWriterHoldingTheLockDelaysButDoesNotFailABatch)
        NT_CASE(walBrakeHoldsReleaseWhileAReaderPinsTheWal)
        NT_CASE(teardownSkipsQueuedWritesAndClosesTheirGates)
        NT_CASE(canceledWritesWaitingForLockRollBackWithoutPublishing)
    NT_END_SUITE()

    void init()
    {
        m_dir = std::make_unique<nt::TempDir>("scan-ingest-");
        NT_VERIFY(m_dir->isValid());
        m_fixtureName = "ingest-fixture-" + nt::randomUuid();
        m_fixture = std::make_unique<Database>(m_fixtureName);
        NT_VERIFY2(m_fixture->open(databasePath().string()), m_fixture->lastError());
    }

    void cleanup()
    {
        m_fixture.reset();
        m_dir.reset();
    }

    // Claim: placeholders, tag batches, missing marks and a scan root's stamp are
    // committed in submission order on the service's connection, each notification
    // arrives after its rows are visible to another connection, and whenCommitted
    // runs after every earlier write. Rejects a notification sent before its
    // commit, which would refresh views that cannot see the rows yet.
    void notificationsFollowTheirCommits()
    {
        ScanRoot root;
        const auto rootPath = m_dir->filePath("music");
        root.path = rootPath.string();
        NT_VERIFY(m_dir->mkpath("music"));
        NT_VERIFY(m_fixture->saveScanRoot(root));
        const auto roots = m_fixture->scanRoots();
        const int rootId = roots.empty() ? 0 : roots[0].id;
        NT_VERIFY(rootId > 0);

        ScanIngestService service(StoreFixtureFile::at(databasePath().string()));
        auto delivery = std::make_shared<ScanDelivery>();
        const std::uint64_t run = service.newRun();
        std::vector<std::string> events;
        auto c1 = service.placeholdersCommitted.connectScoped([&](std::uint64_t from, std::size_t rows) {
            NT_COMPARE(from, run);
            events.push_back("placeholders " + std::to_string(rows) + " visible " + std::to_string(count("metadata_scanned = 0")));
        });
        auto c2 = service.tracksCommitted.connectScoped([&](std::uint64_t, const std::vector<Track> &tracks) {
            events.push_back("tracks " + std::to_string(tracks.size()) + " visible " + std::to_string(count("metadata_scanned = 1")));
        });
        auto c3 = service.missingMarked.connectScoped([&](std::uint64_t, const std::vector<std::string> &paths) {
            events.push_back("missing " + std::to_string(paths.size()) + " visible " + std::to_string(count("missing = 1")));
        });
        auto c4 = service.failed.connectScoped([&](std::uint64_t, const std::string &error) {
            events.push_back(error);
        });

        service.beginSession();
        NT_VERIFY(acquire(*delivery));
        service.submitPlaceholders(run, placeholders(0, 300), delivery);
        NT_VERIFY(releasedWithin(*delivery, 1, 5000));
        NT_VERIFY(acquire(*delivery));
        service.submitTracks(run, tagged(0, 100), delivery);
        NT_VERIFY(releasedWithin(*delivery, 2, 5000));
        NT_VERIFY(acquire(*delivery));
        service.submitMissing(run, {placeholders(299, 1).front().path, root.path + "/unknown.flac"}, delivery);
        service.stampScanRoot(run, rootId, "Canceled");
        bool barrier = false;
        service.whenCommitted([&] {
            const auto curRoots = m_fixture->scanRoots();
            const std::string errStr = curRoots.empty() ? std::string() : curRoots[0].lastError;
            events.push_back("barrier stamp " + errStr);
            barrier = true;
        });
        service.endSession();
        NT_TRY_VERIFY_WITH_TIMEOUT(barrier, 5000);

        NT_COMPARE(events, (std::vector<std::string>{
            "placeholders 300 visible 300",
            "tracks 100 visible 100",
            "missing 1 visible 1",
            "barrier stamp Canceled",
        }));
        NT_COMPARE(delivery->state().released, 3);
        NT_VERIFY(!delivery->state().closed);
        NT_COMPARE(m_fixture->albumArtists().size(), std::size_t{1});
    }

    // Claim: a write the library rejects rolls back, is reported once, closes the
    // run's gate as failed, and later writes of that run are skipped and released;
    // the service's connection stays usable for the next run. Rejects a failure per
    // queued batch, a half-committed tag batch, and a connection left in a
    // transaction.
    void rejectedWriteFailsOnceAndClosesTheGate()
    {
        NT_VERIFY(fixture().exec(
            "CREATE TRIGGER fail_third BEFORE INSERT ON tracks WHEN NEW.path LIKE '%000002.flac' "
            "BEGIN SELECT RAISE(ABORT, 'injected ingest failure'); END").has_value());

        ScanIngestService service(StoreFixtureFile::at(databasePath().string()));
        std::vector<std::string> failures;
        std::vector<std::uint64_t> committed;
        auto c1 = service.failed.connectScoped([&](std::uint64_t, const std::string &error) {
            failures.push_back(error);
        });
        auto c2 = service.tracksCommitted.connectScoped([&](std::uint64_t run, const std::vector<Track> &) {
            committed.push_back(run);
        });

        auto delivery = std::make_shared<ScanDelivery>();
        const std::uint64_t run = service.newRun();
        NT_VERIFY(acquire(*delivery));
        service.submitTracks(run, tagged(0, 5), delivery);
        // Queued before the failure is known: skipped, released, not reported.
        service.submitTracks(run, tagged(10, 5), delivery);
        service.submitPlaceholders(run, placeholders(20, 5), delivery);
        NT_TRY_VERIFY_WITH_TIMEOUT(delivery->state().released >= 1, 5000);
        bool drained = false;
        service.whenCommitted([&] { drained = true; });
        NT_TRY_VERIFY_WITH_TIMEOUT(drained, 5000);

        NT_COMPARE(failures.size(), std::size_t{1});
        NT_VERIFY2(failures.front().find("injected ingest failure") != std::string::npos, failures.front());
        NT_VERIFY(delivery->state().closed);
        NT_VERIFY(delivery->state().failed);
        NT_VERIFY(committed.empty());
        NT_COMPARE(count("1"), 0);

        NT_VERIFY(fixture().exec("DROP TRIGGER fail_third").has_value());
        auto next = std::make_shared<ScanDelivery>();
        const std::uint64_t nextRun = service.newRun();
        NT_VERIFY(acquire(*next));
        service.submitTracks(nextRun, tagged(0, 5), next);
        NT_TRY_COMPARE_WITH_TIMEOUT(committed, (std::vector<std::uint64_t>{nextRun}), 5000);
        NT_COMPARE(failures.size(), std::size_t{1});
        NT_COMPARE(count("metadata_scanned = 1"), 5);
    }

    // Claim: while another connection holds the library's write lock (the window
    // writing a rating), a tag batch waits for it and commits afterwards, and both
    // writes are kept. Rejects a batch that reads before taking the lock and then
    // fails with SQLITE_BUSY when it tries to write, which would stop the scan.
    void secondWriterHoldingTheLockDelaysButDoesNotFailABatch()
    {
        ScanIngestService service(StoreFixtureFile::at(databasePath().string()));
        std::vector<std::string> failures;
        int committed = 0;
        auto c1 = service.failed.connectScoped([&](std::uint64_t, const std::string &error) {
            failures.push_back(error);
        });
        auto c2 = service.tracksCommitted.connectScoped([&](std::uint64_t, const std::vector<Track> &) { ++committed; });

        // Opens the service's connection and leaves a row the batch updates.
        auto delivery = std::make_shared<ScanDelivery>();
        const std::uint64_t run = service.newRun();
        NT_VERIFY(acquire(*delivery));
        service.submitPlaceholders(run, placeholders(0, 5), delivery);
        NT_VERIFY(releasedWithin(*delivery, 1, 5000));

        NT_VERIFY(m_fixture->beginImmediateTransaction());
        NT_VERIFY(acquire(*delivery));
        service.submitTracks(run, tagged(0, 5), delivery);
        NT_WAIT(300);
        NT_COMPARE(committed, 0);
        NT_VERIFY(failures.empty());
        NT_VERIFY(m_fixture->setUserTrackRating(placeholders(0, 1).front().path, 80));
        NT_VERIFY2(m_fixture->commitTransaction(), m_fixture->lastError());

        NT_TRY_COMPARE_WITH_TIMEOUT(committed, 1, 5000);
        NT_VERIFY2(failures.empty(), joinLines(failures));
        NT_COMPARE(count("metadata_scanned = 1"), 5);
        const Database::TrackRatingSnapshot rating = m_fixture->trackRatingSnapshot(placeholders(0, 1).front().path);
        NT_VERIFY(rating.hasUserRating);
        NT_COMPARE(rating.userRating0To100, 80);
    }

    // Claim: once the WAL holds more than the brake that a reader keeps from being
    // checkpointed, the service holds the release of each committed chunk, so the
    // producer stops adding to the file, and lets it go when the reader ends.
    // Rejects a WAL that keeps growing behind a long reader.
    void walBrakeHoldsReleaseWhileAReaderPinsTheWal()
    {
        ScanIngestService::Options options;
        options.walBrakeBytes = 256 * 1024;
        options.walBrakeRetry = std::chrono::milliseconds(20);
        ScanIngestService service(StoreFixtureFile::at(databasePath().string()), options);
        auto delivery = std::make_shared<ScanDelivery>();
        const std::uint64_t run = service.newRun();
        NT_VERIFY(acquire(*delivery));
        service.submitPlaceholders(run, placeholders(0, 100), delivery);
        NT_VERIFY(releasedWithin(*delivery, 1, 5000));

        {
            auto reader = muzaiten::native::SqliteDb::open(databasePath());
            NT_VERIFY(reader.has_value());
            NT_VERIFY(reader->exec("BEGIN").has_value());
            {
                auto pin = reader->prepare("SELECT COUNT(*) FROM tracks");
                NT_VERIFY(pin.has_value());
                auto r = pin->step();
                NT_VERIFY(r.has_value() && *r);
            }

            int released = 1;
            bool held = false;
            for (int chunk = 1; chunk < 200 && !held; ++chunk) {
                NT_VERIFY(acquire(*delivery));
                service.submitPlaceholders(run, placeholders(chunk * 100, 100), delivery);
                held = !releasedWithin(*delivery, released + 1, 1000);
                if (!held) ++released;
            }
            NT_VERIFY2(held, "the WAL grew without the release being held");
            NT_VERIFY(service.walBrakeHolds() > 0);
            const std::filesystem::path walPath = databasePath().string() + "-wal";
            const auto heldWal = nt::fileSize(walPath).value_or(0);
            NT_WAIT(200);
            NT_COMPARE(delivery->state().released, released);
            NT_COMPARE(nt::fileSize(walPath).value_or(0), heldWal);

            NT_VERIFY(reader->exec("COMMIT").has_value());
            NT_VERIFY(releasedWithin(*delivery, released + 1, 5000));
        }
    }

    // Claim: destroying the service skips the writes still queued, closing their
    // gates, and a committed batch whose notification never reached the owner
    // closes its gate instead of leaving the producer waiting for a release.
    void teardownSkipsQueuedWritesAndClosesTheirGates()
    {
        auto first = std::make_shared<ScanDelivery>();
        auto second = std::make_shared<ScanDelivery>();
        std::atomic_bool locked = false;
        std::thread holder;
        const auto joinHolder = nt::makeScopeGuard([&holder] {
            if (holder.joinable()) holder.join();
        });
        {
            ScanIngestService service(StoreFixtureFile::at(databasePath().string()));
            // Keeps the first batch waiting on the write lock while the second
            // queues behind it, until after the service has begun stopping.
            holder = std::thread([path = databasePath(), &locked] {
                if (auto connection = muzaiten::native::SqliteDb::open(path)) {
                    (void)connection->exec("BEGIN IMMEDIATE");
                    locked = true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(400));
                    (void)connection->exec("COMMIT");
                }
            });
            NT_TRY_VERIFY(locked.load());
            NT_VERIFY(acquire(*first));
            service.submitTracks(service.newRun(), tagged(0, 5), first);
            NT_VERIFY(acquire(*second));
            service.submitTracks(service.newRun(), tagged(10, 5), second);
            NT_WAIT(50);
            NT_COMPARE(first->state().released, 0);
            // Destroyed before its event loop could deliver the first batch's
            // notification.
        }
        holder.join();
        NT_COMPARE(count("metadata_scanned = 1"), 5);
        NT_VERIFY(first->state().closed);
        NT_VERIFY(!first->state().failed);
        NT_COMPARE(first->state().released, 1);
        NT_VERIFY(second->state().closed);
        NT_COMPARE(second->state().released, 1);
        NT_COMPARE(count("path LIKE '%000010.flac'"), 0);
    }

    // Claim: a scan write that passes admission and blocks in BEGIN IMMEDIATE while
    // another SQLite writer holds the lock revalidates its delivery gate after
    // acquiring the lock. If the gate closed during the wait, the transaction rolls
    // back without writing rows or publishing committed signals; an uncanceled
    // control waiting on the same lock commits and publishes cleanly.
    void canceledWritesWaitingForLockRollBackWithoutPublishing()
    {
        LegacyScanStore store(StoreFixtureFile::at(databasePath().string()), *m_fixture, StoreFile{});
        std::vector<std::string> failures;
        std::vector<std::vector<std::string>> missingEvents;
        int placeholderEvents = 0;
        int tagEvents = 0;
        auto c1 = store.failed.connectScoped([&](std::uint64_t, const std::string &error) {
            failures.push_back(error);
        });
        auto c2 = store.missingCommitted.connectScoped([&](const std::vector<std::string> &paths) {
            missingEvents.push_back(paths);
        });
        auto c3 = store.placeholdersCommitted.connectScoped([&](std::uint64_t, std::size_t) { ++placeholderEvents; });
        auto c4 = store.tracksCommitted.connectScoped([&](std::uint64_t, const std::vector<Track> &) { ++tagEvents; });

        store.beginSession();

        const std::string musicDirStd = m_dir->filePathString("music");
        // Seed initial tracks through the store so the ingest connection is open.
        const std::vector<Track> initial = tagged(0, 3);
        const ScanStore::Run seedRun{1, ScanStore::Kind::Directory, musicDirStd, 0, {}};
        auto seedDelivery = std::make_shared<ScanDelivery>();
        store.configurePipeline(nullptr, seedRun, seedDelivery);
        NT_VERIFY(acquire(*seedDelivery));
        store.submitTracks(seedRun, initial, seedDelivery);
        NT_VERIFY(releasedWithin(*seedDelivery, 1, 5000));
        NT_COMPARE(count("metadata_scanned = 1"), 3);
        NT_COMPARE(count("missing = 1"), 0);
        tagEvents = 0;

        const std::vector<std::string> targetPaths{initial.at(0).path, initial.at(1).path};
        const auto drainStore = [&] {
            bool drained = false;
            store.whenCommitted([&] { drained = true; });
            NT_TRY_VERIFY_WITH_TIMEOUT(drained, 5000);
        };

        // 1. Missing-marking command canceled while waiting for the SQLite write lock.
        {
            const ScanStore::Run canceledRun{2, ScanStore::Kind::Directory, musicDirStd, 0, {}};
            auto delivery = std::make_shared<ScanDelivery>();
            store.configurePipeline(nullptr, canceledRun, delivery);
            NT_VERIFY(m_fixture->beginImmediateTransaction());
            NT_VERIFY(acquire(*delivery));
            store.submitMissing(canceledRun, targetPaths, delivery);
            NT_WAIT(200);
            NT_COMPARE(delivery->state().released, 0);
            NT_VERIFY(missingEvents.empty());

            store.cancelRun(canceledRun.id);
            NT_VERIFY(delivery->state().closed);
            NT_VERIFY2(m_fixture->commitTransaction(), m_fixture->lastError());
            NT_VERIFY(releasedWithin(*delivery, 1, 5000));
            drainStore();

            NT_VERIFY2(failures.empty(), joinLines(failures));
            NT_VERIFY(missingEvents.empty());
            NT_COMPARE(count("missing = 1"), 0);
        }

        // 2. Placeholder and tag batches canceled while waiting for the SQLite write lock.
        {
            const ScanStore::Run canceledPlaceholders{3, ScanStore::Kind::Directory, musicDirStd, 0, {}};
            auto delivery = std::make_shared<ScanDelivery>();
            store.configurePipeline(nullptr, canceledPlaceholders, delivery);
            NT_VERIFY(m_fixture->beginImmediateTransaction());
            NT_VERIFY(acquire(*delivery));
            store.submitPlaceholders(canceledPlaceholders, placeholders(10, 3), delivery);
            NT_WAIT(200);
            NT_COMPARE(delivery->state().released, 0);

            store.cancelRun(canceledPlaceholders.id);
            NT_VERIFY2(m_fixture->commitTransaction(), m_fixture->lastError());
            NT_VERIFY(releasedWithin(*delivery, 1, 5000));
            drainStore();

            NT_VERIFY2(failures.empty(), joinLines(failures));
            NT_COMPARE(placeholderEvents, 0);
            NT_COMPARE(count("path LIKE '%000010.flac'"), 0);
        }
        {
            const ScanStore::Run canceledTags{4, ScanStore::Kind::Directory, musicDirStd, 0, {}};
            auto delivery = std::make_shared<ScanDelivery>();
            store.configurePipeline(nullptr, canceledTags, delivery);
            NT_VERIFY(m_fixture->beginImmediateTransaction());
            NT_VERIFY(acquire(*delivery));
            store.submitTracks(canceledTags, tagged(20, 3), delivery);
            NT_WAIT(200);
            NT_COMPARE(delivery->state().released, 0);

            store.cancelRun(canceledTags.id);
            NT_VERIFY2(m_fixture->commitTransaction(), m_fixture->lastError());
            NT_VERIFY(releasedWithin(*delivery, 1, 5000));
            drainStore();

            NT_VERIFY2(failures.empty(), joinLines(failures));
            NT_COMPARE(tagEvents, 0);
            NT_COMPARE(count("path LIKE '%000020.flac'"), 0);
        }

        // 3. Uncanceled control waiting on the same write lock still marks missing cleanly.
        {
            const ScanStore::Run controlRun{5, ScanStore::Kind::Directory, musicDirStd, 0, {}};
            auto delivery = std::make_shared<ScanDelivery>();
            store.configurePipeline(nullptr, controlRun, delivery);
            NT_VERIFY(m_fixture->beginImmediateTransaction());
            NT_VERIFY(acquire(*delivery));
            store.submitMissing(controlRun, targetPaths, delivery);
            NT_WAIT(200);
            NT_COMPARE(delivery->state().released, 0);
            NT_VERIFY2(m_fixture->commitTransaction(), m_fixture->lastError());
            NT_VERIFY(releasedWithin(*delivery, 1, 5000));
            drainStore();

            NT_VERIFY2(failures.empty(), joinLines(failures));
            NT_COMPARE(missingEvents.size(), std::size_t{1});
            std::vector<std::string> published = missingEvents.front();
            std::sort(published.begin(), published.end());
            std::vector<std::string> expected = targetPaths;
            std::sort(expected.begin(), expected.end());
            NT_COMPARE(published, expected);
            NT_COMPARE(count("missing = 1"), 2);
        }

        store.endSession();
        store.shutdown();
        NT_TRY_VERIFY_WITH_TIMEOUT(store.isStopped(), 5000);
    }

private:
    std::filesystem::path databasePath() const { return m_dir->filePath("library.sqlite"); }
    muzaiten::native::SqliteDb &fixture() const { return m_fixture->sqliteDb(); }

    int count(std::string_view where) const
    {
        auto query = fixture().prepare("SELECT COUNT(*) FROM tracks WHERE " + std::string(where));
        if (!query) return -1;
        auto row = query->step();
        if (!row || !*row) return -1;
        return query->columnInt(0);
    }

    std::vector<Track> placeholders(int first, int countItems) const
    {
        const std::string album = m_dir->filePathString("music/Artist/Album");
        std::vector<Track> tracks;
        char buf[16];
        for (int i = first; i < first + countItems; ++i) {
            Track track;
            std::snprintf(buf, sizeof(buf), "%06d.flac", i);
            track.filename = buf;
            track.parentDir = album;
            track.path = album + "/" + track.filename;
            track.title = "Placeholder title for a reasonably long row " + std::to_string(i);
            track.fileSize = 1000 + i;
            track.fileMtime = 1700000000;
            tracks.push_back(std::move(track));
        }
        return tracks;
    }

    std::vector<Track> tagged(int first, int countItems) const
    {
        std::vector<Track> tracks = placeholders(first, countItems);
        for (Track &track : tracks) {
            track.artistName = "Artist";
            track.albumArtistName = "Artist";
            track.albumTitle = "Album";
        }
        return tracks;
    }

    std::unique_ptr<nt::TempDir> m_dir;
    std::string m_fixtureName;
    std::unique_ptr<Database> m_fixture;
};

NT_MAIN(ScanIngestServiceTest)
