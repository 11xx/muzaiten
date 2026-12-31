// A song that could not be opened during a scan on Core storage has not been
// examined. It has to wait for the next scan, which reads it.

#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/DomainCoordinator.h"
#include "runtime/ScanService.h"
#include "scanner/CoreScanStore.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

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
    nt::TempDir area{"core-scan-unread-"};
    std::optional<nt::ScopedEnv> profile;
    std::optional<HistoryPath> path;
    std::unique_ptr<DomainCoordinator> owner;
    std::unique_ptr<Database> configuration;
    std::unique_ptr<SettingsStore> settings;
    std::unique_ptr<ScanService> service;
    std::vector<ScanOutcome> outcomes;
    muzaiten::native::AliveGuard alive;

    std::uint32_t level = 0;

    std::filesystem::path removable() const { return area.filePath("a-drive"); }
    std::filesystem::path fixed() const { return area.filePath("b-disk"); }

    explicit Fixture(int songs)
    {
        NT_VERIFY(area.isValid());
        const auto root = area.filePath("profile");
        for (const auto &folder : {removable(), fixed()}) {
            std::filesystem::create_directories(folder);
            for (int i = 0; i < songs; ++i)
                writeWav(folder / ("song-" + std::to_string(i) + ".wav"), ++level);
        }
        for (const auto &directory : {root, root / "data", root / "state", root / "cache", root / "config"}) {
            std::filesystem::create_directories(directory);
            std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
        }

        profile.emplace("MUZAITEN_STATE_ROOT", root.string());
        auto checked = HistoryPath::checked(AppPaths::resolveProfile(), GenerationId::mint());
        NT_VERIFY(checked);
        path.emplace(std::move(*checked));
        std::optional<bool> opened;
        owner = std::make_unique<DomainCoordinator>(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { opened = result.has_value(); });
        NT_VERIFY(nt::waitFor([&] { return opened.has_value(); }, 10000));
        NT_VERIFY(*opened);

        configuration = std::make_unique<Database>("core-scan-unread");
        NT_VERIFY(configuration->open(area.filePathString("library.sqlite")));
        for (const auto &folder : {removable(), fixed()}) {
            ScanRoot source;
            source.name = folder.filename().string();
            source.path = folder.string();
            source.scanEnabled = true;
            NT_VERIFY(configuration->saveScanRoot(source));
        }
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

    // Scans to the end of the background fill. `during` runs as the fill starts.
    std::int64_t scan(std::function<void()> during = {})
    {
        outcomes.clear();
        const auto watch = service->progress.connectScoped(alive.token(), [&](const ScanProgress &progress) {
            if (during && progress.phase == "filling") std::exchange(during, {})();
        });
        service->scanEnabledSourceDirectories(false);
        NT_VERIFY(nt::waitFor([&] { return !service->running() && !outcomes.empty(); }, 20000));
        std::int64_t captured = 0;
        for (const auto &outcome : outcomes) {
            NT_COMPARE(outcome.error, std::string());
            captured += outcome.indexed;
        }
        return captured;
    }
};

} // namespace

class CoreScanUnreadTest final {
public:
    NT_SUITE(CoreScanUnreadTest)
        NT_DATA_CASE(returningDriveIsReadByTheNextScan)
        NT_CASE(repairedPermissionIsReadByTheNextScan)
        NT_CASE(examinedFileWithoutAudioIsNotReadAgain)
    NT_END_SUITE()

    void returningDriveIsReadByTheNextScan_data()
    {
        nt::addRow("the folder is gone", false);
        nt::addRow("an empty mount point stays", true);
    }

    void returningDriveIsReadByTheNextScan()
    {
        const bool mountPoint = nt::fetch<bool>();
        constexpr int songs = 40;
        Fixture fixture(songs);
        const auto away = fixture.area.filePath("unplugged");
        const auto before = fixture.scan([&] {
            std::filesystem::rename(fixture.removable(), away);
            if (mountPoint) std::filesystem::create_directory(fixture.removable());
        });
        // The other source is read in full although the drive's songs come first.
        NT_VERIFY(before >= songs);
        NT_VERIFY(before < 2 * songs);
        NT_COMPARE(fixture.service->pendingFillCount(), static_cast<int>(2 * songs - before));

        if (mountPoint) std::filesystem::remove(fixture.removable());
        std::filesystem::rename(away, fixture.removable());
        NT_COMPARE(fixture.scan() + before, std::int64_t{2 * songs});
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
        NT_COMPARE(fixture.scan(), std::int64_t{0});
    }

    void repairedPermissionIsReadByTheNextScan()
    {
        if (geteuid() == 0) NT_SKIP("root can open every file");
        // More unreadable songs than one page of the fill holds.
        constexpr int songs = 700;
        Fixture fixture(songs);
        const auto permit = [&](std::filesystem::perms permissions) {
            for (const auto &song : std::filesystem::directory_iterator(fixture.removable()))
                std::filesystem::permissions(song.path(), permissions);
        };
        permit(std::filesystem::perms::none);
        NT_COMPARE(fixture.scan(), std::int64_t{songs});
        NT_COMPARE(fixture.service->pendingFillCount(), songs);
        permit(std::filesystem::perms::owner_read);
        NT_COMPARE(fixture.scan(), std::int64_t{songs});
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
    }

    void examinedFileWithoutAudioIsNotReadAgain()
    {
        Fixture fixture(2);
        NT_VERIFY(nt::writeFile(fixture.fixed() / "notes.wav", std::string_view("No sound here.\n")));
        NT_COMPARE(fixture.scan(), std::int64_t{4});
        NT_COMPARE(fixture.service->pendingFillCount(), 0);
        NT_COMPARE(fixture.scan(), std::int64_t{0});
        for (const auto &outcome : fixture.outcomes) NT_COMPARE(outcome.deferred, std::int64_t{0});
    }
};

NT_MAIN(CoreScanUnreadTest)
