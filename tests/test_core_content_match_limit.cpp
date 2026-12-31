#include "app/StoreGeneration.h"
#include "core/ScanRoot.h"
#include "db/Database.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/HistoryStore.h"
#include "musicdata/TypeId.h"

#define private public
#include "app/AppCore.h"
#undef private

#include "native_test/NativeRuntimeFixture.h"
#include "native_test/NativeTest.h"
#include "native_test/NativeTestSupport.h"
#include "runtime/CoreClient.h"
#include "runtime/ScanService.h"

#include <taglib/fileref.h>
#include <taglib/tpropertymap.h>

#include <array>
#include <filesystem>
#include <optional>
#include <sqlite3.h>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace domain = muzaiten::domain;
namespace fs = std::filesystem;

namespace {

fs::path song(const fs::path &folder, int number)
{
    return folder / (std::to_string(number) + ".flac");
}

// Every song has its own audio, so each pair of copies has its own content.
bool writeSongs(const fs::path &folder, int count)
{
    fs::create_directories(folder);
    for (int number = 1; number <= count; ++number) {
        const auto path = song(folder, number);
        if (!nt::runProcess("ffmpeg", {"-v", "error", "-f", "lavfi",
                "-i", "sine=frequency=" + std::to_string(200 + 10 * number) + ":sample_rate=8000:duration=0.4",
                "-ac", "2", "-c:a", "flac", path.string()}, 15000).ok())
            return false;
        TagLib::FileRef file(path.c_str(), false);
        TagLib::PropertyMap tags;
        for (const auto &[key, value] : {std::pair{"TITLE", "Song " + std::to_string(number)},
                 {"ARTIST", std::string("Invented Band")}, {"ALBUMARTIST", std::string("Invented Band")},
                 {"ALBUM", std::string("Invented Album")}, {"DATE", std::string("2024")},
                 {"DISCNUMBER", std::string("1")}, {"TRACKNUMBER", std::to_string(number)}})
            tags.insert(key, TagLib::String(value, TagLib::String::UTF8));
        if (file.isNull() || !file.file()->setProperties(tags).isEmpty() || !file.file()->save()) return false;
    }
    return true;
}

bool initializePair(const AppPaths::Profile &profile, const domain::GenerationId &generation)
{
    for (const auto &path : {profile.data, profile.state, profile.cache, profile.config}) {
        fs::create_directories(path);
        ::chmod(path.c_str(), 0700);
    }
    const auto path = domain::HistoryPath::checked(profile, generation);
    if (!path) return false;
    std::optional<domain::CoreResult<void>> ready;
    domain::DomainCoordinator owner(*path, domain::DomainOpen::InitializePair, [&](auto value) { ready = std::move(value); });
    if (!nt::waitFor([&] { return ready.has_value(); }, 10000) || !ready->has_value()) return false;
    bool stopped = false;
    owner.close([&] { stopped = true; });
    return nt::waitFor([&] { return stopped; }, 10000);
}

class Library {
public:
    Library() : stateEnv("MUZAITEN_STATE_ROOT", state.pathString()), generation(domain::GenerationId::mint())
    {
        const auto profile = StoreGeneration::select().profile();
        ready = initializePair(profile, generation);
        database = profile.data + "/generations/" + generation.text() + "/core.sqlite";
        const auto pair = domain::HistoryPath::checked(profile, generation);
        if (pair) corePath = pair->corePath();
        root = media.filePath("Music");
        fs::create_directories(root);
    }

    bool start()
    {
        if (!ready || !fixture.start({}, 10000, &generation)) return false;
        ScanRoot source;
        source.path = root.string();
        source.name = "Music";
        source.scanEnabled = source.libraryEnabled = true;
        return fixture.core().database()->saveScanRoot(source);
    }

    bool scan()
    {
        bool finished = false, succeeded = false;
        auto connection = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
            if (outcome.background) return;
            finished = true;
            succeeded = outcome.error.empty() && !outcome.canceled;
        });
        fixture.core().scanService()->startScan(root.string());
        return nt::waitFor([&] { return finished; }, 60000) && succeeded
            && nt::waitFor([&] { return fixture.core().scanService()->idle(); }, 60000);
    }

    std::string text(const char *sql, const std::string &argument = {}) const
    {
        sqlite3 *db = nullptr;
        sqlite3_stmt *row = nullptr;
        std::string result;
        if (sqlite3_open_v2(database.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
            && sqlite3_prepare_v2(db, sql, -1, &row, nullptr) == SQLITE_OK) {
            if (!argument.empty())
                sqlite3_bind_text(row, 1, argument.data(), static_cast<int>(argument.size()), SQLITE_TRANSIENT);
            if (sqlite3_step(row) == SQLITE_ROW && sqlite3_column_type(row, 0) != SQLITE_NULL)
                result = reinterpret_cast<const char *>(sqlite3_column_text(row, 0));
        }
        sqlite3_finalize(row);
        sqlite3_close(db);
        return result;
    }

    nt::TempDir state, media;
    nt::ScopedEnv stateEnv;
    domain::GenerationId generation;
    bool ready = false;
    std::string database;
    std::optional<domain::CorePath> corePath;
    fs::path root;
    nt::RuntimeFixture fixture;
};

}

class CoreContentMatchLimitTest final {
public:
    NT_SUITE(CoreContentMatchLimitTest)
        NT_CASE(morePairsThanOneCommit)
        NT_CASE(raisedLimitReachesWaitingCopies)
    NT_END_SUITE()

    void morePairsThanOneCommit();
    void raisedLimitReachesWaitingCopies();
};

constexpr auto connectedPairs = "SELECT count(*) FROM ops_binding_revision WHERE rule='org.muzaiten.local-content-match/1'";

void CoreContentMatchLimitTest::morePairsThanOneCommit()
{
    Library library;
    NT_VERIFY(writeSongs(library.root / "Album", 70));
    NT_VERIFY(library.start());
    NT_VERIFY(library.scan());
    fs::copy(library.root / "Album", library.root / "Copy");
    // The first scan records more than 64 changes, so the second one certifies the folder.
    NT_VERIFY(library.scan());
    NT_VERIFY(library.scan());

    NT_COMPARE(library.text(connectedPairs), std::string("70"));
    NT_COMPARE(library.text("SELECT count(*) FROM ops_binding_content_work WHERE pending<>0"), std::string("0"));
    NT_VERIFY(library.fixture.shutdown());
}

void CoreContentMatchLimitTest::raisedLimitReachesWaitingCopies()
{
    Library library;
    NT_VERIFY(writeSongs(library.root, 1));
    // Four copies of one song need three links in one decision.
    for (const auto *name : {"a.flac", "b.flac", "c.flac"})
        NT_VERIFY(nt::copyFile(song(library.root, 1), library.root / name));
    NT_VERIFY(library.start());
    auto &settings = library.fixture.core();
    NT_VERIFY(settings.database()->setSetting("core.binding.changeLimit", "2"));
    NT_VERIFY(library.scan());
    NT_COMPARE(library.text(connectedPairs), std::string("0"));
    NT_COMPARE(library.text("SELECT reason FROM ops_binding_content_work"), std::string("change-limit"));

    NT_VERIFY(settings.database()->setSetting("core.binding.changeLimit", "3"));
    NT_VERIFY(library.scan());
    NT_COMPARE(library.text(connectedPairs), std::string("3"));
    NT_VERIFY(library.fixture.shutdown());
}

NT_MAIN(CoreContentMatchLimitTest)
