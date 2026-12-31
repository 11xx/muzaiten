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

// Every song has its own audio, so each move has one possible destination.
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

    // The recording that the file at a path was first captured as.
    std::string recording(const fs::path &path) const
    {
        return text("SELECT c.recording FROM ops_file_capture c JOIN ops_file_placement p USING(file_rid)"
                    " WHERE p.relative_path=?1", fs::relative(path, root).string());
    }

    // The files that are on disk and belong to the recording.
    std::string presentFile(const std::string &recording) const
    {
        return text("SELECT group_concat(p.relative_path) FROM link_key k JOIN ops_file_placement p ON p.file_rid=k.from_rid"
                    " WHERE k.relation='file-of' AND k.state=3 AND p.present=1 AND k.to_term=?1", recording);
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

class CoreMoveBatchesTest final {
public:
    NT_SUITE(CoreMoveBatchesTest)
        NT_CASE(albumLargerThanOneCommit)
        NT_CASE(folderLargerThanOnePage)
        NT_CASE(contestedDestinationStaysUnclaimed)
    NT_END_SUITE()

    void albumLargerThanOneCommit() { moveFolder(20, 1); }
    // A walk with more than 64 changes settles its moves after the next scan.
    void folderLargerThanOnePage() { moveFolder(70, 2); }
    void contestedDestinationStaysUnclaimed();

private:
    void moveFolder(int count, int scans);
};

void CoreMoveBatchesTest::moveFolder(int count, int scans)
{
    Library library;
    const auto before = library.root / "Before", after = library.root / "After";
    NT_VERIFY(writeSongs(before, count));
    NT_VERIFY(library.start());
    NT_VERIFY(library.scan());
    std::vector<std::string> recordings;
    for (int number = 1; number <= count; ++number) {
        recordings.push_back(library.recording(song(before, number)));
        NT_VERIFY(!recordings.back().empty());
    }

    fs::rename(before, after);
    for (int scan = 0; scan < scans; ++scan) NT_VERIFY(library.scan());

    NT_COMPARE(library.text("SELECT group_concat(DISTINCT reason) FROM ops_binding_loss"), std::string("qualified"));
    for (int number = 1; number <= count; ++number)
        NT_COMPARE(library.presentFile(recordings[static_cast<std::size_t>(number - 1)]),
            fs::relative(song(after, number), library.root).string());
    NT_VERIFY(library.fixture.shutdown());
}

void CoreMoveBatchesTest::contestedDestinationStaysUnclaimed()
{
    Library library;
    const auto album = library.root / "Album", copies = library.root / "Copies";
    NT_VERIFY(writeSongs(album, 20));
    fs::create_directories(copies);
    // The two identical copies sit at both ends of the pending moves.
    NT_VERIFY(nt::copyFile(song(album, 1), copies / "first.flac"));
    NT_VERIFY(library.start());
    NT_VERIFY(library.scan());
    fs::copy_file(copies / "first.flac", library.root / "zz-last.flac");
    NT_VERIFY(library.scan());
    fs::remove(song(album, 1));
    const auto first = library.recording(copies / "first.flac");
    const auto last = library.recording(library.root / "zz-last.flac");
    NT_VERIFY(!first.empty() && !last.empty() && first != last);

    const auto moved = library.root / "Moved";
    fs::rename(album, moved);
    fs::rename(copies / "first.flac", moved / "single.flac");
    fs::remove(library.root / "zz-last.flac");
    NT_VERIFY(library.scan());

    NT_COMPARE(library.presentFile(first), std::string());
    NT_COMPARE(library.presentFile(last), std::string());
    NT_COMPARE(library.text("SELECT count(*) FROM ops_binding_loss WHERE reason='qualified'"), std::string("19"));
    NT_COMPARE(library.text("SELECT group_concat(DISTINCT reason) FROM ops_binding_loss WHERE reason<>'qualified'"),
        std::string("ambiguous-former"));
    NT_VERIFY(library.fixture.shutdown());
}

NT_MAIN(CoreMoveBatchesTest)
