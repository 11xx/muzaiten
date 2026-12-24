// The library's WAL with its writers: the window's connection, which hands its
// checkpoints to a WalCheckpointer, and the scan writer's connection, which
// checkpoints its own commits and brakes on a large WAL.
#include "NativeRuntimeFixture.h"
#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppCore.h"
#include "app/StoreFile.h"
#include "app/StoreGeneration.h"
#include "db/Database.h"
#include "db/WalCheckpointer.h"
#include "native/BinaryStream.h"
#include "native/Deadline.h"
#include "native/SqliteDb.h"
#include "playback/PlaybackBackend.h"
#include "scanner/ScanDelivery.h"
#include "scanner/ScanIngestService.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace std::chrono_literals;

namespace {

StoreFile makeStoreFile(std::string path)
{
    nt::TempDir root("muzaiten-store-gen-");
    nt::ScopedEnv env("MUZAITEN_STATE_ROOT", root.pathString());
    return StoreGeneration::select().inputFile(std::move(path));
}

class FakePlayback final : public PlaybackBackend {
public:
    void setProfile(const PlaybackProfile &) override {}
    void play(const std::string &url) override { m_source = url; m_state = State::Playing; }
    void prepareNext(const std::string &) override {}
    void pause() override { m_state = State::Paused; }
    void resume() override { m_state = State::Playing; }
    void stop() override { m_source.clear(); m_state = State::Stopped; }
    void seek(std::int64_t) override {}
    void setVolume(double) override {}
    State state() const override { return m_state; }
    bool hasSource() const override { return !m_source.empty(); }
    std::int64_t position() const override { return 0; }
    std::int64_t duration() const override { return 180000; }

private:
    std::string m_source;
    State m_state = State::Stopped;
};

// The WAL file header (sqlite.org/fileformat2.html#walformat) holds the page
// size at offset 8 and a checkpoint sequence number at offset 12 that each
// restart of the WAL increments.
struct WalHeader {
    std::uint32_t pageSize = 0;
    std::uint32_t checkpointSequence = 0;
    std::int64_t frames = 0;
};

std::optional<WalHeader> walHeader(const std::string &databasePath)
{
    const std::filesystem::path walPath = databasePath + "-wal";
    const auto bytes = nt::readFileBytes(walPath);
    if (!bytes || bytes->size() < 32) return std::nullopt;
    WalHeader header;
    header.pageSize = muzaiten::native::readBe32(bytes->data() + 8);
    header.checkpointSequence = muzaiten::native::readBe32(bytes->data() + 12);
    header.frames = static_cast<std::int64_t>(bytes->size() - 32)
        / static_cast<std::int64_t>(header.pageSize + 24);
    return header;
}

std::string trackPath(const std::string &root, int i)
{
    char num[16];
    std::snprintf(num, sizeof(num), "%06d", i);
    return root + "/music/Artist " + std::to_string(i / 100) + "/Album/" + num + ".flac";
}

std::vector<Track> placeholders(const std::string &root, int first, int count)
{
    std::vector<Track> tracks;
    for (int i = first; i < first + count; ++i) {
        Track track;
        track.path = trackPath(root, i);
        const std::filesystem::path fsPath(track.path);
        track.parentDir = fsPath.parent_path().string();
        track.filename = fsPath.filename().string();
        track.title = "Placeholder title for a reasonably long row " + std::to_string(i);
        track.fileSize = 1000 + i;
        track.fileMtime = 1700000000;
        tracks.push_back(std::move(track));
    }
    return tracks;
}

std::vector<Track> tagged(const std::string &root, int first, int count)
{
    std::vector<Track> tracks = placeholders(root, first, count);
    for (Track &track : tracks) {
        track.artistName = "Artist " + std::to_string(track.fileSize / 100);
        track.albumArtistName = track.artistName;
        track.albumTitle = "Album";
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
    muzaiten::native::ElapsedTimer timer;
    timer.start();
    while (timer.elapsedMs() < ms) {
        if (delivery.state().released >= released) return true;
        NT_WAIT(2);
    }
    return delivery.state().released >= released;
}

int ratingCount(const std::string &path)
{
    int count = -1;
    if (auto db = muzaiten::native::SqliteDb::open(path)) {
        if (auto query = db->prepare("SELECT COUNT(*) FROM user_track_ratings")) {
            if (auto row = query->step(); row && *row) {
                count = query->columnInt(0);
            }
        }
    }
    return count;
}

std::string replaceAll(std::string text, std::string_view from, std::string_view to)
{
    if (from.empty()) return text;
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

std::string columnTextForRow(const muzaiten::native::SqliteStmt &stmt, int column)
{
    if (stmt.columnIsNull(column)) return {};
    return stmt.columnText(column);
}

std::string joinStrings(const std::vector<std::string> &items, char sep)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.push_back(sep);
        out += items[i];
    }
    return out;
}

// Every row of the tables a scan and the window write, without the columns
// that hold the time of the write.
std::vector<std::string> libraryRows(const std::string &path, const std::string &root)
{
    std::vector<std::string> rows;
    if (auto db = muzaiten::native::SqliteDb::open(path)) {
        const std::array<const char *, 4> statements{
            "SELECT * FROM tracks ORDER BY path",
            "SELECT * FROM artists ORDER BY id",
            "SELECT * FROM albums ORDER BY id",
            "SELECT track_path, rating_0_100 FROM user_track_ratings ORDER BY track_path",
        };
        for (const char *statement : statements) {
            auto query = db->prepare(statement);
            if (!query) {
                rows.push_back(query.error());
                continue;
            }
            const int columnCount = query->columnCount();
            while (true) {
                auto stepRes = query->step();
                if (!stepRes) {
                    rows.push_back(stepRes.error());
                    break;
                }
                if (!*stepRes) break;
                std::vector<std::string> row;
                for (int column = 0; column < columnCount; ++column) {
                    const std::string_view field = query->columnName(column);
                    if (field == "scanned_at" || field == "updated_at") continue;
                    row.push_back(std::string(field) + '='
                        + replaceAll(columnTextForRow(*query, column), root, "<root>"));
                }
                rows.push_back(joinStrings(row, '|'));
            }
        }
    }
    return rows;
}

} // namespace

class LibraryWalTest final {
public:
    NT_SUITE(LibraryWalTest)
        NT_CASE(ratingsNeverCheckpointOnTheWindowConnection)
        NT_CASE(windowConnectionOpensWithAFrameAndHandsItsCheckpointsOff)
        NT_CASE(passiveCheckpointDuringAnotherCountsNothingCheckpointed)
        NT_CASE(scanWithWindowWritesAndTheCheckpointerKeepsEveryRow)
    NT_END_SUITE()

    void initTestCase();
    void ratingsNeverCheckpointOnTheWindowConnection();
    void windowConnectionOpensWithAFrameAndHandsItsCheckpointsOff();
    void passiveCheckpointDuringAnotherCountsNothingCheckpointed();
    void scanWithWindowWritesAndTheCheckpointerKeepsEveryRow();

private:
    struct ScanResult {
        std::vector<std::string> failures;
        std::vector<std::string> rows;
        int placeholderCommits = 0;
        int tagCommits = 0;
        std::int64_t mostFrames = 0;
    };
    ScanResult scanWithWindowRatings(bool checkpointer);
};

void LibraryWalTest::initTestCase()
{
    std::vector<std::string> toUnset;
    if (environ != nullptr) {
        for (char **env = environ; *env != nullptr; ++env) {
            const std::string_view entry(*env);
            const std::size_t eq = entry.find('=');
            const std::string_view key = eq == std::string_view::npos ? entry : entry.substr(0, eq);
            if (key.starts_with("MUZAITEN_")) {
                toUnset.emplace_back(key);
            }
        }
    }
    for (const std::string &key : toUnset) {
        ::unsetenv(key.c_str());
    }
}

// Claim: once its checkpoints are handed off, the window's library connection
// writes 2,000 ratings without ever checkpointing or restarting the WAL. Rejects
// a connection that still checkpoints automatically: about every 330 ratings
// one rating's commit runs the checkpoint and the next restarts the WAL, both on
// the GUI thread.
void LibraryWalTest::ratingsNeverCheckpointOnTheWindowConnection()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("library.sqlite");
    Database window("library-wal-window");
    NT_VERIFY2(window.open(path), window.lastError());
    NT_VERIFY(window.writeWalFrame());
    NT_VERIFY(window.disableAutoCheckpoint());
    const std::optional<WalHeader> before = walHeader(path);
    NT_VERIFY(before.has_value());

    for (int i = 0; i < 2000; ++i) {
        NT_VERIFY(window.setUserTrackRating(trackPath(dir.pathString(), i), 20 + (i % 5) * 20));
    }

    const std::optional<WalHeader> after = walHeader(path);
    NT_VERIFY(after.has_value());
    NT_COMPARE(after->checkpointSequence, before->checkpointSequence);
    NT_VERIFY2(after->frames > 1000, "the ratings must outgrow the automatic checkpoint threshold");
    NT_COMPARE(ratingCount(path), 2000);
}

// Claim: the app opens its library connection with a WAL frame already
// written, so the session's first rating appends to a live WAL instead of
// syncing a fresh one's header, and the WalCheckpointer, not that connection,
// checkpoints and restarts the WAL its ratings grow. Rejects an open that
// leaves the WAL empty, and a window connection that checkpoints its own
// ratings.
void LibraryWalTest::windowConnectionOpensWithAFrameAndHandsItsCheckpointsOff()
{
    nt::TempDir root("library-wal-");
    NT_VERIFY(root.isValid());
    nt::ScopedEnv stateRoot("MUZAITEN_STATE_ROOT", root.pathString());
    std::string path;
    {
        nt::RuntimeFixture runtime([] { return new FakePlayback; });
        NT_VERIFY2(runtime.start(), runtime.startupError());
        AppCore &core = runtime.core();
        path = core.databasePath();
    }
    NT_VERIFY2(!nt::fileExists(path + "-wal"), "closing the last connection removes the WAL");

    nt::RuntimeFixture runtime([] { return new FakePlayback; });
    NT_VERIFY2(runtime.start(), runtime.startupError());
    AppCore &core = runtime.core();
    const std::optional<WalHeader> opened = walHeader(path);
    NT_VERIFY2(opened.has_value() && opened->frames >= 1, "the open must leave a WAL frame behind");

    NT_VERIFY(core.database()->sqliteDb().isOpen());
    {
        auto pragma = core.database()->sqliteDb().prepare("PRAGMA wal_autocheckpoint");
        NT_VERIFY(pragma.has_value());
        auto row = pragma->step();
        NT_VERIFY(row.has_value() && *row);
        NT_COMPARE(pragma->columnInt(0), 0);
    }

    for (int i = 0; i < 600; ++i) {
        NT_VERIFY(core.database()->setUserTrackRating(trackPath(root.pathString(), i), 60));
    }
    // Restarted by the checkpointer, which truncates the file at its restart; a
    // restart by the window would leave the file at its full size.
    NT_TRY_VERIFY_WITH_TIMEOUT(walHeader(path).has_value()
            && walHeader(path)->checkpointSequence != opened->checkpointSequence
            && walHeader(path)->frames < WalCheckpointer::kIdleCheckpointFrames,
        10000);
    NT_COMPARE(ratingCount(path), 600);
}

// Claim: a PASSIVE checkpoint that finds another connection's checkpoint
// running reports the WAL as not checkpointed, so the scan writer's WAL brake
// keeps holding its producer until a checkpoint of its own succeeds. Rejects
// passing on SQLite's counts for that case (-1 and -1), which read as a fully
// checkpointed WAL and release the brake while the WAL keeps growing.
void LibraryWalTest::passiveCheckpointDuringAnotherCountsNothingCheckpointed()
{
    nt::TempDir dir;
    const std::string path = dir.filePathString("library.sqlite");
    Database writer("library-wal-writer");
    NT_VERIFY2(writer.open(path), writer.lastError());
    for (int i = 0; i < 100; ++i) {
        NT_VERIFY(writer.setUserTrackRating(trackPath(dir.pathString(), i), 40));
    }

    // A FULL checkpoint holds the checkpoint lock while it waits for a reader
    // that still reads an older snapshot.
    std::optional<WalHeader> written;
    Database::WalCheckpoint probe;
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
        for (int i = 100; i < 200; ++i) {
            NT_VERIFY(writer.setUserTrackRating(trackPath(dir.pathString(), i), 40));
        }
        written = walHeader(path);
        NT_VERIFY(written.has_value() && written->frames > 0);

        std::atomic_bool checkpointing = false;
        std::thread full([&path, &checkpointing] {
            muzaiten::native::SqliteOpenOptions opts;
            opts.busyTimeoutMs = 1500;
            if (auto db = muzaiten::native::SqliteDb::open(path, opts)) {
                checkpointing = true;
                (void)db->exec("PRAGMA wal_checkpoint(FULL)");
            }
        });
        muzaiten::native::ElapsedTimer started;
        started.start();
        while (!checkpointing && started.elapsedMs() < 1000) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        probe = writer.checkpointWalPassive();
        full.join();
        NT_VERIFY(reader->exec("COMMIT").has_value());
    }

    NT_VERIFY(probe.ok);
    NT_VERIFY(probe.busy);
    NT_COMPARE(probe.logFrames, written->frames);
    NT_COMPARE(probe.checkpointedFrames, 0);
}

LibraryWalTest::ScanResult LibraryWalTest::scanWithWindowRatings(bool checkpointer)
{
    constexpr int kChunks = 40;
    constexpr int kChunkRows = 200;
    ScanResult result;
    nt::TempDir dir;
    const std::string path = dir.filePathString("library.sqlite");
    Database window("library-wal-scan-window-" + std::to_string(checkpointer ? 1 : 0));
    if (!window.open(path)) {
        result.failures.push_back(window.lastError());
        return result;
    }
    std::unique_ptr<WalCheckpointer> walCheckpointer;
    if (checkpointer) {
        window.writeWalFrame();
        walCheckpointer = std::make_unique<WalCheckpointer>(5ms);
        if (!walCheckpointer->watch(makeStoreFile(path)) || !window.disableAutoCheckpoint()) {
            result.failures.emplace_back("the checkpointer could not watch the library");
            return result;
        }
    }
    ScanIngestService::Options options;
    // Above the size at which the checkpointer starts, so both run.
    options.walBrakeBytes = 8 * 1024 * 1024;
    options.walBrakeRetry = 5ms;
    {
        ScanIngestService service(makeStoreFile(path), options);
        service.failed.connect([&](std::uint64_t, const std::string &error) { result.failures.push_back(error); });
        service.placeholdersCommitted.connect([&](std::uint64_t, std::size_t) { ++result.placeholderCommits; });
        service.tracksCommitted.connect([&](std::uint64_t, const std::vector<Track> &) { ++result.tagCommits; });
        auto delivery = std::make_shared<ScanDelivery>();
        const std::uint64_t run = service.newRun();
        service.beginSession();
        int released = 0;
        int rating = 0;
        const auto rateSome = [&] {
            if (const std::optional<WalHeader> header = walHeader(path)) {
                result.mostFrames = std::max(result.mostFrames, header->frames);
            }
            for (int k = 0; k < 10; ++k, ++rating) {
                if (!window.setUserTrackRating(trackPath(dir.pathString(), rating * 7), 20 + (rating % 5) * 20)) {
                    result.failures.push_back(window.lastError());
                }
            }
        };
        for (int chunk = 0; chunk < kChunks && result.failures.empty(); ++chunk) {
            if (!acquire(*delivery)) break;
            service.submitPlaceholders(run, placeholders(dir.pathString(), chunk * kChunkRows, kChunkRows), delivery);
            rateSome();
            if (!releasedWithin(*delivery, ++released, 10000)) result.failures.emplace_back("placeholders held");
        }
        for (int chunk = 0; chunk < kChunks && result.failures.empty(); ++chunk) {
            if (!acquire(*delivery)) break;
            service.submitTracks(run, tagged(dir.pathString(), chunk * kChunkRows, kChunkRows), delivery);
            rateSome();
            if (!releasedWithin(*delivery, ++released, 10000)) result.failures.emplace_back("tags held");
        }
        bool drained = false;
        service.whenCommitted([&] { drained = true; });
        service.endSession();
        muzaiten::native::ElapsedTimer waiting;
        waiting.start();
        while (!drained && waiting.elapsedMs() < 10000) NT_WAIT(5);
        if (!drained) result.failures.emplace_back("the service never drained");
        service.shutdown();
        if (!nt::waitFor([&service] { return service.isStopped(); }, 10000)) {
            result.failures.emplace_back("the scan writer never stopped");
        }
    }
    if (walCheckpointer) {
        bool stopped = false;
        walCheckpointer->shutdown({}, [&stopped] { stopped = true; });
        if (!nt::waitFor([&stopped] { return stopped; }, 10000)) {
            result.failures.emplace_back("the checkpointer never stopped");
        }
    }
    walCheckpointer.reset();
    result.rows = libraryRows(path, dir.pathString());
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
    NT_VERIFY2(reference.failures.empty(), joinStrings(reference.failures, '\n'));
    const ScanResult handedOff = scanWithWindowRatings(true);
    NT_VERIFY2(handedOff.failures.empty(), joinStrings(handedOff.failures, '\n'));

    NT_COMPARE(handedOff.placeholderCommits, 40);
    NT_COMPARE(handedOff.tagCommits, 40);
    NT_COMPARE(reference.placeholderCommits, 40);
    NT_COMPARE(reference.tagCommits, 40);
    NT_VERIFY2(handedOff.mostFrames >= WalCheckpointer::kIdleCheckpointFrames,
        "the WAL must grow large enough to be checkpointed");
    NT_VERIFY(reference.rows.size() > 8000);
    NT_COMPARE(handedOff.rows, reference.rows);
}

NT_MAIN(LibraryWalTest)
