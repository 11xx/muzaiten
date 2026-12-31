#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "app/AppPaths.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <sqlite3.h>

#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

constexpr int changes = 300;

std::atomic<int> settlementCommits = 0;

// Counts the Core transactions that settle pair events.
int installTrace(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, [](unsigned, void *, void *statement, void *) {
        thread_local bool settling = false;
        const auto *text = sqlite3_sql(static_cast<sqlite3_stmt *>(statement));
        if (!text) return 0;
        const std::string_view sql(text);
        if (sql.starts_with("UPDATE ops_pair_event SET state")) settling = true;
        else if (sql.starts_with("COMMIT") && std::exchange(settling, false)) ++settlementCommits;
        return 0;
    }, nullptr);
}

struct Store {
    explicit Store(const std::string &file)
    {
        NT_VERIFY(sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK);
        sqlite3_busy_timeout(db, 5000);
    }
    ~Store() { sqlite3_close(db); }

    void run(const char *sql)
    {
        const auto result = sqlite3_exec(db, sql, nullptr, nullptr, nullptr);
        NT_VERIFY2(result == SQLITE_OK, sqlite3_errmsg(db));
    }

    int number(const char *sql)
    {
        int value = -1;
        sqlite3_exec(db, sql, [](void *out, int, char **values, char **) {
            *static_cast<int *>(out) = values[0] ? std::atoi(values[0]) : 0;
            return 0;
        }, &value, nullptr);
        return value;
    }

    sqlite3 *db = nullptr;
};

}

class InvalidationSettlementTest final {
public:
    NT_SUITE(InvalidationSettlementTest)
        NT_CASE(aScanSettlesTogether)
        NT_CASE(aStopBetweenTheStoresResumes)
    NT_END_SUITE()

    void init()
    {
        static bool traced = false;
        if (!traced) NT_VERIFY(sqlite3_auto_extension(reinterpret_cast<void (*)()>(installTrace)) == SQLITE_OK);
        traced = true;
        directory = std::make_unique<nt::TempDir>();
        AppPaths::Profile profile;
        profile.root = directory->pathString();
        profile.data = profile.root + "/data";
        profile.state = profile.root + "/state";
        profile.cache = profile.root + "/cache";
        profile.config = profile.root + "/config";
        for (const auto &folder : {profile.data, profile.state, profile.cache, profile.config})
            std::filesystem::create_directories(folder);
        path.emplace(*HistoryPath::checked(profile, GenerationId::mint()));
        open(DomainOpen::InitializePair);
        settlementCommits = 0;
    }

    void cleanup()
    {
        close();
        path.reset();
        directory.reset();
    }

    // Every settlement holds both writers, so one flush per scanned song keeps
    // listens and queue saves waiting after a large scan.
    void aScanSettlesTogether()
    {
        scan();
        const auto cut = settled();
        NT_VERIFY2(cut.has_value(), cut ? "" : cut.error().detail);
        NT_COMPARE(cut->settled, std::uint64_t{changes});
        NT_VERIFY(cut->complete());
        NT_VERIFY2(settlementCommits <= 4, std::to_string(settlementCommits.load()) + " settlement commits");
    }

    // A stop after the History commit leaves its receipts ahead of Core.
    void aStopBetweenTheStoresResumes()
    {
        const auto core = path->corePath().filePath(), history = path->filePath();
        Store(core).run(R"(CREATE TRIGGER stopped BEFORE UPDATE OF settled ON ops_pair_progress
            BEGIN SELECT RAISE(ABORT,'stopped'); END)");
        scan();
        NT_VERIFY(!settled().has_value());
        close();
        NT_COMPARE(Store(core).number("SELECT settled FROM ops_pair_progress"), 0);
        const auto ahead = Store(history).number("SELECT max(seq) FROM ops_pair_receipt");
        NT_VERIFY2(ahead > 1 && ahead < changes, std::to_string(ahead) + " receipts");

        Store(core).run("DROP TRIGGER stopped");
        open(DomainOpen::ExistingPair);
        const auto cut = settled();
        NT_VERIFY2(cut.has_value(), cut ? "" : cut.error().detail);
        NT_COMPARE(cut->settled, std::uint64_t{changes});
        NT_VERIFY(cut->complete());
        NT_COMPARE(Store(history).number("SELECT count(*) FROM ops_pair_receipt"), changes);
    }

private:
    void open(DomainOpen mode)
    {
        std::optional<CoreResult<void>> ready;
        owner = std::make_unique<DomainCoordinator>(*path, mode,
            [&](CoreResult<void> result) { ready.emplace(std::move(result)); });
        NT_VERIFY(nt::waitFor([&] { return ready.has_value(); }, 10000));
        NT_VERIFY2(ready->has_value(), ready->error().detail);
    }

    void close()
    {
        if (!owner) return;
        bool closed = false;
        owner->close([&] { closed = true; });
        NT_VERIFY(nt::waitFor([&] { return closed; }, 30000));
        owner.reset();
    }

    // Two commands stay in flight, so nothing settles before the last one.
    void scan()
    {
        int sent = 0, done = 0;
        std::string error;
        std::function<void()> next = [&] {
            if (sent == changes) return;
            auto body = object();
            setMember(body, "id", stringValue(TypeId::mint("recording").format()));
            setMember(body, "title", stringValue("Synthetic"));
            AdmitCatalogue batch;
            batch.records.push_back({RecordKind::Recording, encodeRecord(body)});
            const auto request = owner->submit({}, CoreCommand{"scan-" + std::to_string(sent++), std::move(batch), {}},
                [&](CoreResult<CoreCommandOutcome> result) {
                    if (!result) error = result.error().detail;
                    ++done;
                    next();
                });
            if (!request) error = request.error().detail;
        };
        next();
        next();
        NT_VERIFY(nt::waitFor([&] { return done == changes || !error.empty(); }, 60000));
        NT_VERIFY2(error.empty(), error);
    }

    CoreResult<PairedCut> settled()
    {
        std::optional<CoreResult<PairedCut>> cut;
        const auto sent = owner->readPair({}, {}, [&](CoreResult<PairedCut> result) { cut.emplace(std::move(result)); });
        if (!sent) return std::unexpected(sent.error());
        NT_VERIFY(nt::waitFor([&] { return cut.has_value(); }, 60000));
        return std::move(*cut);
    }

    std::unique_ptr<nt::TempDir> directory;
    std::optional<HistoryPath> path;
    std::unique_ptr<DomainCoordinator> owner;
};

NT_MAIN(InvalidationSettlementTest)
