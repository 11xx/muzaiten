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

    bool addRoot(const fs::path &path)
    {
        ScanRoot source;
        source.path = path.string();
        source.name = path.filename().string();
        source.scanEnabled = source.libraryEnabled = true;
        return fixture.core().database()->saveScanRoot(source);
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

    bool scan(fs::path where = {})
    {
        bool finished = false, succeeded = false;
        auto connection = fixture.client().scanFinished.connectScoped([&](const ScanOutcome &outcome) {
            if (outcome.background) return;
            finished = true;
            succeeded = outcome.error.empty() && !outcome.canceled;
        });
        fixture.core().scanService()->startScan(where.empty() ? root.string() : where.string());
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


class CoreCrossFolderMoveTest final {
public:
    NT_SUITE(CoreCrossFolderMoveTest)
        NT_CASE(newFolderScannedFirst)
        NT_CASE(copyInAnotherFolderIsNoMove)
        NT_CASE(comparedCopyKeepsItsOwnRecording)
        NT_CASE(disabledMatchingKeepsCopiesApart)
    NT_END_SUITE()

    void newFolderScannedFirst();
    void copyInAnotherFolderIsNoMove();
    void comparedCopyKeepsItsOwnRecording() { deleteOriginal(true); }
    void disabledMatchingKeepsCopiesApart() { deleteOriginal(false); }

private:
    void deleteOriginal(bool matching);
};

constexpr auto moveRevisions = "SELECT count(*) FROM ops_binding_revision WHERE rule='org.muzaiten.local-move/1'";

void CoreCrossFolderMoveTest::newFolderScannedFirst()
{
    Library library;
    const fs::path other = library.media.filePath("Other");
    fs::create_directories(other);
    NT_VERIFY(writeSongs(library.root, 3));
    NT_VERIFY(library.start() && library.addRoot(other));
    NT_VERIFY(library.scan());
    const auto recording = library.recording(song(library.root, 1));
    NT_VERIFY(!recording.empty());

    fs::rename(song(library.root, 1), other / "moved.flac");
    NT_VERIFY(library.scan(other));
    NT_COMPARE(library.presentFile(recording), std::string("1.flac"));
    NT_VERIFY(library.scan());

    NT_COMPARE(library.presentFile(recording), std::string("moved.flac"));
    NT_COMPARE(library.text("SELECT reason FROM ops_binding_loss"), std::string("qualified"));
    NT_VERIFY(library.fixture.shutdown());
}

// A copy is another file on the disk, so deleting the original later is not a move.
void CoreCrossFolderMoveTest::copyInAnotherFolderIsNoMove()
{
    Library library;
    const fs::path other = library.media.filePath("Other");
    fs::create_directories(other);
    NT_VERIFY(writeSongs(library.root, 3));
    NT_VERIFY(library.start() && library.addRoot(other));
    NT_VERIFY(library.scan());
    const auto recording = library.recording(song(library.root, 1));
    fs::copy_file(song(library.root, 1), other / "copy.flac");
    NT_VERIFY(library.scan(other));
    fs::remove(song(library.root, 1));
    NT_VERIFY(library.scan());

    NT_COMPARE(library.presentFile(recording), std::string());
    NT_COMPARE(library.text(moveRevisions), std::string("0"));
    NT_VERIFY(library.fixture.shutdown());
}

// Both copies were scanned together, so deleting one of them is not a move.
void CoreCrossFolderMoveTest::deleteOriginal(bool matching)
{
    Library library;
    NT_VERIFY(writeSongs(library.root, 2));
    fs::copy_file(song(library.root, 1), library.root / "copy.flac");
    NT_VERIFY(library.start());
    if (!matching)
        NT_VERIFY(library.fixture.core().database()->setSetting("core.binding.local-content-match/1", "false"));
    NT_VERIFY(library.scan());
    NT_COMPARE(library.text("SELECT count(*) FROM link_key WHERE relation='same-as' AND state=3"),
        std::string(matching ? "1" : "0"));
    const auto recording = library.recording(song(library.root, 1));
    fs::remove(song(library.root, 1));
    NT_VERIFY(library.scan());

    NT_COMPARE(library.presentFile(recording), std::string());
    NT_COMPARE(library.text(moveRevisions), std::string("0"));
    NT_VERIFY(library.fixture.shutdown());
}

NT_MAIN(CoreCrossFolderMoveTest)
