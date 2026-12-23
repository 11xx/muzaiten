#include "DomainStoreFixture.h"
#include "history_caller.h"

#include "domain/HistoryStore.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/Twin.h"

#include <QByteArray>
#include <sqlite3.h>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <unistd.h>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

namespace {

template<class T>
T take(CoreResult<T> result)
{
    if (!result) throw result.error();
    return std::move(*result);
}

void print(const HistoryInstallation &value)
{
    std::cout << value.localGeneration << ' ' << value.listener << ' ' << value.writerOrigin << ' '
              << value.coreWriterOrigin << ' ' << value.frontier << std::endl;
}

void print(const Holding &holding)
{
    std::cout << holding.kind << ' ' << *holding.id << ' ' << dumpTwinRecord(holding.body);
}

void print(const AssertionHeads &heads)
{
    for (const auto &id : heads.ids) std::cout << "head " << id << '\n';
    for (const auto &edge : heads.diagnostics) {
        std::cout << (edge.issue == ParentIssue::CrossKey ? "CLAIM-CROSS-KEY" : "CLAIM-CYCLE")
                  << ' ' << edge.child << ' ' << edge.parent << '\n';
    }
}

int failReceipt(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_set_authorizer(db, [](void *, int action, const char *table, const char *,
                                      const char *, const char *) {
        return action == SQLITE_INSERT && std::string_view(table) == "ops_command" ? SQLITE_DENY : SQLITE_OK;
    }, nullptr);
}

struct Measurement {
    int statements = 0, steps = 0, scans = 0, sorts = 0;
};

Measurement *measure = nullptr;

int instrument(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, [](unsigned, void *, void *statement, void *) {
        if (measure) {
            auto *stmt = static_cast<sqlite3_stmt *>(statement);
            ++measure->statements;
            measure->steps += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_VM_STEP, 1);
            measure->scans += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
            measure->sorts += sqlite3_stmt_status(stmt, SQLITE_STMTSTATUS_SORT, 1);
        }
        return 0;
    }, nullptr);
}

void put(HistoryStore &store, bool cancel)
{
    std::vector<RecordKind> kinds;
    std::vector<Bytes> bytes;
    for (std::string line; std::getline(std::cin, line);) {
        const auto named = decodeRecord(buildTwinRecord(line + '\n'));
        const auto &[kind, body] = std::get<Value::Map>(named.data).front();
        kinds.push_back(recordKind(asText(kind)));
        bytes.push_back(encodeRecord(body));
    }
    std::vector<HistoryRecord> records;
    for (std::size_t n = 0; n < bytes.size(); ++n) records.push_back({kinds[n], bytes[n]});
    std::size_t checks = 0;
    const auto commit = take(DomainStoreFixture::accept(store, {Carrier::Mhm, records}, [&] {
        return cancel && ++checks > records.size() * 2;
    }));
    std::cout << "committed " << commit.frontier << ' ' << commit.changed << '\n';
}

void append(HistoryStore &store, std::string_view operation, const char *id, const char *recording)
{
    std::string input;
    std::getline(std::cin, input);
    const auto command = decodeRecord(buildTwinRecord(input + '\n'));
    const auto at = encodeRecord(*member(command, "at"));
    const auto *source = member(command, "source");
    const auto sourceBody = source ? encodeRecord(*source) : Bytes{};
    unsigned checks = 0;
    const auto cancelled = [&] {
        if (++checks == 2) {
            if (operation == "history-append-exit-before") ::_exit(71);
            if (operation == "history-append-cancel") return true;
        }
        return false;
    };

    Measurement observed;
    const auto start = std::chrono::steady_clock::now();
    if (operation == "history-append-bench") measure = &observed;
    const auto outcome = DomainStoreFixture::append(store, {id, recording, at, sourceBody}, cancelled);
    measure = nullptr;
    const auto elapsed = std::chrono::steady_clock::now() - start;
    const auto value = take(outcome);
    if (operation == "history-append-exit-after") ::_exit(72);
    std::cout << value.id << ' ' << value.history << ' ' << value.acceptedFrontier << ' ' << value.replayed << '\n';
    if (operation == "history-append-bench") {
        std::cout << "act_us " << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
                  << " sql " << observed.statements << " steps " << observed.steps
                  << " scans " << observed.scans << " sorts " << observed.sorts << '\n';
    }
}

}

int runHistoryFixture(const GenerationId &generation, int argc, char **argv)
{
    const std::string_view operation(argv[3]);
    const auto profile = AppPaths::resolveProfile();
    const char *explicitEnv = std::getenv("I55_EXPLICIT");
    const auto path = take(HistoryPath::checked(profile, generation, explicitEnv ? std::string_view(explicitEnv) : std::string_view{}));
    const bool writer = operation == "history-writer" || operation == "history-local-pin" || operation.starts_with("history-append")
        || operation.starts_with("history-put");
    const auto mode = operation == "history-init" ? HistoryOpen::InitializePair
        : writer ? HistoryOpen::WriteExisting : HistoryOpen::ReadSnapshot;
    if (operation.ends_with("-bench"))
        sqlite3_auto_extension(reinterpret_cast<void (*)()>(instrument));
    if (operation == "history-append-fault")
        sqlite3_auto_extension(reinterpret_cast<void (*)()>(failReceipt));
    auto store = take(DomainStoreFixture::open(path, mode));

    if (operation == "history-local-pin") {
        auto reader = take(HistoryStore::open(path));
        bool refused = false;
        std::thread wrongThread([&] {
            const auto result = reader.installation();
            refused = !result && result.error().code == CoreErrorCode::Rejected;
        });
        wrongThread.join();
        if (!refused) throw std::runtime_error("History connection accepted a foreign thread");
        const auto pinned = take(reader.installation());
        append(store, operation, argv[4], argv[5]);
        if (take(reader.find(argv[4])) || take(reader.installation()).frontier != pinned.frontier)
            throw std::runtime_error("Pinned History advanced with the owning connection");
    } else if (operation == "history-meta" || operation == "history-writer" || operation == "history-init") {
        print(take(store.installation()));
    } else if (operation == "history-get" || operation == "history-get-bench" || operation == "history-snapshot") {
        if (operation == "history-snapshot") {
            print(take(store.installation()));
            std::string signal;
            std::getline(std::cin, signal);
        }
        Measurement observed;
        const auto start = std::chrono::steady_clock::now();
        if (operation == "history-get-bench") measure = &observed;
        const auto holding = store.find(argv[4]);
        measure = nullptr;
        const auto elapsed = std::chrono::steady_clock::now() - start;
        const auto retained = take(holding);
        if (retained) print(*retained);
        else std::cout << "missing\n";
        if (operation == "history-snapshot") print(take(store.installation()));
        if (operation == "history-get-bench") {
            std::cout << "lookup_us " << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
                      << " sql " << observed.statements << " steps " << observed.steps
                      << " scans " << observed.scans << " sorts " << observed.sorts
                      << " rows " << bool(retained) << " body_bytes " << (retained ? retained->body.size() : 0) << '\n';
        }
    } else if (operation == "history-page") {
        const auto limit = static_cast<unsigned>(std::stoul(argv[5]));
        std::optional<ListenCursor> cursor;
        if (argc > 6) {
            std::string input;
            std::getline(std::cin, input);
            const auto marker = decodeRecord(buildTwinRecord(input + '\n'));
            const auto *utc = member(marker, "utc");
            cursor = ListenCursor{utc ? std::optional(ViewTime::read(utc)) : std::nullopt, argv[6]};
        }
        const auto page = take(store.listens(argv[4], limit, cursor));
        for (const auto &row : page.records) print(row);
        if (page.next) std::cout << "next " << page.next->id << '\n';
    } else if (operation == "history-evidence") {
        for (const auto &row : take(store.evidenceFor(argv[4], argv[5], 100))) print(row);
    } else if (operation == "history-citations") {
        for (const auto &id : take(store.citations(argv[4], 100))) std::cout << id << '\n';
    } else if (operation == "history-annotation-heads") {
        print(take(store.annotationHeads({argv[4], argv[5], argv[6]})));
    } else if (operation == "history-link-heads") {
        const auto view = take(store.linkHeads({argv[4], argv[5], EntityTarget{argv[6]}}));
        std::cout << static_cast<int>(view.state) << ' ' << view.negative << '\n';
        print(view.heads);
    } else if (operation.starts_with("history-put")) {
        put(store, operation == "history-put-cancel");
    } else if (operation.starts_with("history-append")) {
        append(store, operation, argv[4], argv[5]);
    } else {
        throw std::runtime_error("Unknown History test operation");
    }
    return 0;
}
