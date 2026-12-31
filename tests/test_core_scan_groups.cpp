// A scan on Core storage stores songs that were read while the writer was busy
// together. A group is stored as a whole or not at all, and a song that cannot
// be stored must not take the others with it.

#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/DomainCoordinator.h"
#include "runtime/ScanService.h"
#include "scanner/CoreScanStore.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace muzaiten::domain;

namespace {

void writeWav(const std::filesystem::path &path, std::uint32_t level)
{
    constexpr std::uint32_t audio = 4 * 2048;
    std::string bytes = "RIFF";
    const auto number = [&](std::uint32_t value, int width) {
        for (int i = 0; i < width; ++i) bytes.push_back(static_cast<char>(value >> (8 * i) & 0xffU));
    };
    number(36 + audio, 4);
    bytes += "WAVEfmt ";
    number(16, 4);
    number(1, 2);
    number(2, 2);
    number(44100, 4);
    number(176400, 4);
    number(4, 2);
    number(16, 2);
    bytes += "data";
    number(audio, 4);
    for (std::uint32_t i = 0; i < audio / 4; ++i) number(level, 4);
    NT_VERIFY(nt::writeFile(path, bytes));
}

struct Fixture {
    nt::TempDir area{"core-scan-group-"};
    std::optional<nt::ScopedEnv> profile;
    std::optional<HistoryPath> path;
    std::unique_ptr<DomainCoordinator> owner;
    std::unique_ptr<Database> configuration;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ScanService> service;
    std::vector<ScanOutcome> outcomes;
    muzaiten::native::AliveGuard alive;

    explicit Fixture(int songs)
    {
        NT_VERIFY(area.isValid());
        const auto root = area.filePath("profile");
        const auto music = area.filePath("music");
        for (const auto &directory : {root, root / "data", root / "state", root / "cache", root / "config"}) {
            std::filesystem::create_directories(directory);
            std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
        }
        std::filesystem::create_directories(music);
        for (int i = 0; i < songs; ++i)
            writeWav(music / ("song-" + std::to_string(i) + ".wav"), static_cast<std::uint32_t>(i + 1));

        profile.emplace("MUZAITEN_STATE_ROOT", root.string());
        const auto generation = GenerationId::mint();
        database = root / "data/generations" / generation.text() / "core.sqlite";
        auto checked = HistoryPath::checked(AppPaths::resolveProfile(), generation);
        NT_VERIFY(checked);
        path.emplace(std::move(*checked));
        std::optional<bool> opened;
        owner = std::make_unique<DomainCoordinator>(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { opened = result.has_value(); });
        NT_VERIFY(nt::waitFor([&] { return opened.has_value(); }, 10000));
        NT_VERIFY(*opened);

        configuration = std::make_unique<Database>("core-scan-group");
        NT_VERIFY(configuration->open(area.filePathString("library.sqlite")));
        ScanRoot source;
        source.name = "Music";
        source.path = music.string();
        source.scanEnabled = true;
        NT_VERIFY(configuration->saveScanRoot(source));
        settings = std::make_unique<SettingsStore>(area.filePathString("settings.sqlite"));

        auto store = std::make_unique<CoreScanStore>(path->corePath(), *configuration);
        store->bind(*owner);
        service = std::make_unique<ScanService>(std::move(store), *settings);
        service->setLocalSource(true);
        service->finished.connect(alive.token(), [this](const ScanOutcome &outcome) { outcomes.push_back(outcome); });
        // Choosing the local source starts a fill, which finds nothing yet.
        NT_VERIFY(nt::waitFor([&] { return !service->running(); }, 10000));
        outcomes.clear();
    }

    ~Fixture()
    {
        if (service) {
            service->shutdown();
            (void)nt::waitFor([&] { return service->idle(); }, 10000);
        }
        service.reset();
        owner.reset();
    }

    // Holds the database's write lock from a second connection for a moment.
    // The first song waits for it, and the others are read meanwhile.
    void holdWriter(std::function<void()> whileHeld = {})
    {
        NT_COMPARE(sqlite3_open(database.c_str(), &blocker), SQLITE_OK);
        NT_COMPARE(sqlite3_exec(blocker, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        if (whileHeld) loop.scheduleAfter(std::chrono::milliseconds(400), std::move(whileHeld));
        loop.scheduleAfter(std::chrono::milliseconds(600), [this] {
            sqlite3_exec(blocker, "ROLLBACK", nullptr, nullptr, nullptr);
            sqlite3_close(blocker);
            blocker = nullptr;
        });
    }

    int count(const char *sql) const
    {
        sqlite3 *db = nullptr;
        sqlite3_stmt *statement = nullptr;
        NT_COMPARE(sqlite3_open(database.c_str(), &db), SQLITE_OK);
        NT_COMPARE(sqlite3_prepare_v2(db, sql, -1, &statement, nullptr), SQLITE_OK);
        NT_COMPARE(sqlite3_step(statement), SQLITE_ROW);
        const int result = sqlite3_column_int(statement, 0);
        sqlite3_finalize(statement);
        sqlite3_close(db);
        return result;
    }

    // Scans the music and holds the writer once metadata is being stored.
    void scan(std::function<void()> whileHeld = {})
    {
        outcomes.clear();
        bool held = false;
        const auto progress = service->progress.connectScoped([&](const ScanProgress &now) {
            if (held || now.phase != "filling") return;
            held = true;
            holdWriter(whileHeld);
        });
        service->scanEnabledSourceDirectories(false);
        NT_VERIFY(nt::waitFor([&] { return held && settled(); }, 30000));
    }

    std::int64_t captured() const
    {
        std::int64_t songs = 0;
        for (const auto &outcome : outcomes) {
            NT_COMPARE(outcome.error, std::string());
            if (outcome.background) songs += outcome.indexed;
        }
        return songs;
    }

    bool settled() { return !blocker && !service->running() && !outcomes.empty(); }

    std::filesystem::path database;
    sqlite3 *blocker = nullptr;
};

} // namespace

class CoreScanGroupsTest final {
public:
    NT_SUITE(CoreScanGroupsTest)
        NT_CASE(songsReadMeanwhileShareACommit)
        NT_CASE(changedSongDoesNotTakeTheOthersWithIt)
        NT_CASE(cancelKeepsWaitingSongsForLater)
    NT_END_SUITE()

    static constexpr int songs = 40;

    void songsReadMeanwhileShareACommit()
    {
        Fixture fixture(songs);
        fixture.scan();
        NT_COMPARE(fixture.captured(), std::int64_t{songs});
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
        NT_COMPARE(fixture.count("SELECT count(*) FROM ops_file_capture"), songs);
        // Every commit that stores songs leaves one event for the history.
        NT_VERIFY(fixture.count("SELECT count(*) FROM ops_pair_event") < songs / 4);
    }

    void changedSongDoesNotTakeTheOthersWithIt()
    {
        Fixture fixture(songs);
        const auto changed = fixture.area.filePath("music") / "song-17.wav";
        fixture.scan([&] { NT_VERIFY(nt::writeFile(changed, std::string("no longer a song"))); });
        NT_COMPARE(fixture.captured(), std::int64_t{songs - 1});
        NT_COMPARE(fixture.count("SELECT count(*) FROM ops_file_capture"), songs - 1);

        writeWav(changed, 900);
        fixture.outcomes.clear();
        fixture.service->scanEnabledSourceDirectories(false);
        NT_VERIFY(nt::waitFor([&] { return fixture.settled(); }, 30000));
        NT_COMPARE(fixture.count("SELECT count(*) FROM ops_file_capture"), songs);
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
    }

    void cancelKeepsWaitingSongsForLater()
    {
        Fixture fixture(songs);
        fixture.scan([&] { fixture.service->cancel(); });
        NT_VERIFY(fixture.outcomes.back().canceled);
        const int stored = fixture.count("SELECT count(*) FROM ops_file_capture");
        NT_COMPARE(fixture.service->pendingFillCount(), songs - stored);
        NT_VERIFY(stored < songs);

        fixture.outcomes.clear();
        fixture.service->resumeFill();
        NT_VERIFY(nt::waitFor([&] { return fixture.settled(); }, 30000));
        NT_COMPARE(fixture.count("SELECT count(*) FROM ops_file_capture"), songs);
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
    }
};

NT_MAIN(CoreScanGroupsTest)
