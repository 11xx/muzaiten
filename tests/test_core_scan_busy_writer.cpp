// A scan on Core storage shares the writer's queue with playlist edits,
// extension catalogues and imports. The writer refuses a command while two of
// them wait, and the scan has to outlast that.

#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/DomainCoordinator.h"
#include "native/Crypto.h"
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
    nt::TempDir area{"core-scan-busy-"};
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

        configuration = std::make_unique<Database>("core-scan-busy");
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

    // Holds the database's write lock from a second connection, so that two
    // commands wait for certain, then lets the writer go on.
    void fillWriterQueue()
    {
        NT_COMPARE(sqlite3_open(database.c_str(), &blocker), SQLITE_OK);
        NT_COMPARE(sqlite3_exec(blocker, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        for (int i = 0; i < 2; ++i) {
            const auto sent = owner->submit(owner->aliveToken(),
                {muzaiten::native::randomUuidV4(), PlaylistCommand{CreatePlaylist{"Evening " + std::to_string(i), {}}}, {}},
                [this](CoreResult<CoreCommandOutcome> outcome) { playlists += outcome.has_value(); });
            NT_VERIFY(sent);
        }
        muzaiten::native::EventLoop::requireCurrent().scheduleAfter(std::chrono::milliseconds(300), [this] {
            sqlite3_exec(blocker, "ROLLBACK", nullptr, nullptr, nullptr);
            sqlite3_close(blocker);
            blocker = nullptr;
        });
    }

    bool settled() { return !blocker && !service->running() && !outcomes.empty(); }

    std::filesystem::path database;
    sqlite3 *blocker = nullptr;
    int playlists = 0;
};

} // namespace

class CoreScanBusyWriterTest final {
public:
    NT_SUITE(CoreScanBusyWriterTest)
        NT_DATA_CASE(playlistEditsDoNotStopTheScan)
        NT_CASE(cancelReleasesHeldCommands)
    NT_END_SUITE()

    void playlistEditsDoNotStopTheScan_data()
    {
        nt::addRow("while placements are written", std::string("enumerating"));
        nt::addRow("while metadata is written", std::string("filling"));
    }

    void playlistEditsDoNotStopTheScan()
    {
        const auto phase = nt::fetch<std::string>();
        constexpr int songs = 6;
        Fixture fixture(songs);
        bool filled = false;
        fixture.service->progress.connect(fixture.alive.token(), [&](const ScanProgress &progress) {
            if (filled || progress.phase != phase) return;
            filled = true;
            fixture.fillWriterQueue();
        });
        fixture.service->scanEnabledSourceDirectories(false);
        NT_VERIFY(nt::waitFor([&] { return filled && fixture.settled(); }, 20000));

        std::int64_t captured = 0;
        for (const auto &outcome : fixture.outcomes) {
            NT_COMPARE(outcome.error, std::string());
            NT_VERIFY(!outcome.canceled);
            if (outcome.background) captured += outcome.indexed;
        }
        NT_COMPARE(captured, std::int64_t{songs});
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
        NT_COMPARE(fixture.playlists, 2);
    }

    void cancelReleasesHeldCommands()
    {
        Fixture fixture(6);
        bool filled = false;
        fixture.service->progress.connect(fixture.alive.token(), [&](const ScanProgress &progress) {
            if (filled || progress.phase != "filling") return;
            filled = true;
            fixture.fillWriterQueue();
            // The first song is refused while the queue is full. Cancel then.
            muzaiten::native::EventLoop::requireCurrent().scheduleAfter(std::chrono::milliseconds(100),
                [&] { fixture.service->cancel(); });
        });
        fixture.service->scanEnabledSourceDirectories(false);
        NT_VERIFY(nt::waitFor([&] { return filled && fixture.settled(); }, 20000));
        NT_VERIFY(fixture.outcomes.back().canceled);
        NT_COMPARE(fixture.outcomes.back().error, std::string());
        NT_COMPARE(fixture.playlists, 2);
        NT_VERIFY(fixture.service->pendingFillCount() > 0);

        fixture.outcomes.clear();
        fixture.service->resumeFill();
        NT_VERIFY(nt::waitFor([&] { return fixture.settled(); }, 20000));
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
    }
};

NT_MAIN(CoreScanBusyWriterTest)
