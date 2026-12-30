#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "domain/PortableCommands.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <sqlite3.h>

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

struct Reader {
    explicit Reader(const std::string &file)
    {
        sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr);
        pinned = sqlite3_exec(db, "BEGIN; SELECT count(*) FROM sqlite_master", nullptr, nullptr, nullptr) == SQLITE_OK;
    }
    ~Reader() { sqlite3_close(db); }
    sqlite3 *db = nullptr;
    bool pinned = false;
};

// Opened by the first import that has committed but not yet restored WAL.
std::string readerTarget;
std::unique_ptr<Reader> lateReader;

int installTrace(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, [](unsigned, void *, void *statement, void *) {
        const auto *sql = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        if (sql && std::string_view(sql).starts_with("DETACH DATABASE imported_history") && !readerTarget.empty() && !lateReader)
            lateReader = std::make_unique<Reader>(readerTarget);
        return 0;
    }, nullptr);
}

std::string journalMode(const std::string &file)
{
    Reader reader(file);
    std::string mode;
    sqlite3_exec(reader.db, "PRAGMA journal_mode", [](void *out, int, char **values, char **) {
        *static_cast<std::string *>(out) = values[0];
        return 0;
    }, &mode, nullptr);
    return mode;
}

struct Library {
    explicit Library(const std::string &name)
    {
        AppPaths::Profile profile;
        profile.root = directory.filePathString(name);
        profile.data = profile.root + "/data";
        profile.state = profile.root + "/state";
        profile.cache = profile.root + "/cache";
        profile.config = profile.root + "/config";
        for (const auto &path : {profile.data, profile.state, profile.cache, profile.config})
            std::filesystem::create_directories(path);
        path.emplace(*HistoryPath::checked(profile, GenerationId::mint()));
        std::optional<CoreResult<void>> ready;
        owner = std::make_unique<DomainCoordinator>(*path, DomainOpen::InitializePair,
            [&](CoreResult<void> result) { ready.emplace(std::move(result)); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->error().detail);
    }

    ~Library()
    {
        bool closed = false;
        owner->close([&] { closed = true; });
        (void)nt::waitFor([&] { return closed; }, 10000);
    }

    template<class T>
    CoreResult<T> run(auto command)
    {
        std::optional<CoreResult<T>> reply;
        const auto sent = owner->submit({}, std::move(command), [&](CoreResult<T> result) { reply.emplace(std::move(result)); });
        if (!sent) return std::unexpected(sent.error());
        NT_VERIFY(nt::waitFor([&] { return reply.has_value(); }, 30000));
        return std::move(*reply);
    }

    CoreResult<CoreCommandOutcome> addRecording(const std::string &command, const std::string &id)
    {
        auto body = object();
        setMember(body, "id", stringValue(id));
        setMember(body, "title", stringValue("Synthetic"));
        AdmitCatalogue batch;
        batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
        return run<CoreCommandOutcome>(CoreCommand{command, std::move(batch), {}});
    }

    nt::TempDir directory;
    std::optional<HistoryPath> path;
    std::unique_ptr<DomainCoordinator> owner;
};

}

class ImportJournalModeTest final {
public:
    NT_SUITE(ImportJournalModeTest)
        NT_CASE(aReaderDuringAnImportDoesNotLockTheLibrary)
    NT_END_SUITE()

    // An import joins both stores in rollback mode. A read that starts before
    // WAL returns must neither fail the import nor leave that mode behind.
    void aReaderDuringAnImportDoesNotLockTheLibrary()
    {
        NT_VERIFY(sqlite3_auto_extension(reinterpret_cast<void (*)()>(installTrace)) == SQLITE_OK);
        const auto bundle = [&](Library &source) {
            const auto recording = TypeId::mint("recording").format();
            const auto added = source.addRecording("seed", recording);
            NT_VERIFY2(added.has_value(), added ? "" : added.error().detail);
            auto at = object();
            setMember(at, "utc", Value{std::uint64_t{1700000123000}});
            setMember(at, "precision", stringValue("second"));
            setMember(at, "anchor", stringValue("start"));
            ListenCommand listen;
            listen.id = TypeId::mint("listen").format();
            listen.recording = recording;
            listen.at = encodeRecord(at);
            const auto played = source.run<NativeListenOutcome>(std::move(listen));
            NT_VERIFY2(played.has_value(), played ? "" : played.error().detail);
            ExportPortable output{Carrier::Mlb, source.directory.filePath("library.mlb"), {}};
            output.includePersonal = output.includeUnclassified = true;
            const auto written = source.run<PairedCut>(output);
            NT_VERIFY2(written.has_value(), written ? "" : written.error().detail);
            return output.file;
        };
        Library source("source"), target("target");
        const auto file = bundle(source);

        const auto core = target.path->corePath().filePath();
        readerTarget = core;
        const auto imported = target.run<PortableImportOutcome>(ImportPortable{file, {}});
        NT_VERIFY2(lateReader && lateReader->pinned, "The reader did not start during the import");
        NT_VERIFY2(imported.has_value(), imported ? "" : imported.error().detail);
        NT_COMPARE(imported->listens, std::size_t{1});

        lateReader.reset();
        readerTarget.clear();
        const auto read = target.run<PairedCut>(ExportPortable{Carrier::Mlb, target.directory.filePath("copy.mlb"), {}});
        NT_VERIFY2(read.has_value(), read ? "" : read.error().detail);
        NT_COMPARE(journalMode(core), std::string("wal"));
        NT_COMPARE(journalMode(target.path->filePath()), std::string("wal"));

        const Reader reader(core);
        NT_VERIFY(reader.pinned);
        const auto beside = target.addRecording("beside-reader", TypeId::mint("recording").format());
        NT_VERIFY2(beside.has_value(), beside ? "" : beside.error().detail);
    }
};

NT_MAIN(ImportJournalModeTest)
