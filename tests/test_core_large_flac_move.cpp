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

// Noise barely compresses, so the file passes the 32 MiB that a scan hashes.
bool writeLargeSong(const fs::path &path)
{
    if (!nt::runProcess("ffmpeg", {"-v", "error", "-f", "lavfi", "-i", "anoisesrc=r=96000:d=130:seed=14",
            "-ac", "2", "-sample_fmt", "s32", "-bits_per_raw_sample", "24", "-c:a", "flac", path.string()}, 60000).ok())
        return false;
    TagLib::FileRef file(path.c_str(), false);
    TagLib::PropertyMap tags;
    for (const auto &[key, value] : {std::pair{"TITLE", "Invented Song"}, {"ARTIST", "Invented Band"},
             {"ALBUMARTIST", "Invented Band"}, {"ALBUM", "Invented Album"}, {"DATE", "2024"},
             {"DISCNUMBER", "1"}, {"TRACKNUMBER", "1"}})
        tags.insert(key, TagLib::String(value));
    return !file.isNull() && file.file()->setProperties(tags).isEmpty() && file.file()->save();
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

    // The recording that a rating of the file at a path belongs to.
    std::string rated(const fs::path &path) const
    {
        const auto store = domain::CoreStore::open(*corePath);
        if (!store) return {};
        const auto selection = store->ratingSelection(path.string());
        return selection && *selection ? (*selection)->recording : std::string();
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


class CoreLargeFlacMoveTest final {
public:
    NT_SUITE(CoreLargeFlacMoveTest)
        NT_CASE(movedFileKeepsItsRating)
    NT_END_SUITE()

    void movedFileKeepsItsRating();
};

void CoreLargeFlacMoveTest::movedFileKeepsItsRating()
{
    Library library;
    const auto before = library.root / "before.flac", after = library.root / "after.flac";
    NT_VERIFY(writeLargeSong(before));
    NT_VERIFY(fs::file_size(before) > 32u * 1024 * 1024);
    NT_VERIFY(library.start() && library.scan());
    NT_COMPARE(library.text("SELECT count(whole) FROM ops_binding_content"), std::string("0"));
    const auto recording = library.recording(before);
    NT_VERIFY(!recording.empty());

    fs::rename(before, after);
    NT_VERIFY(library.scan());
    NT_COMPARE(library.presentFile(recording), std::string("after.flac"));
    NT_COMPARE(library.rated(after), recording);
    NT_VERIFY(library.fixture.shutdown());
}

NT_MAIN(CoreLargeFlacMoveTest)
