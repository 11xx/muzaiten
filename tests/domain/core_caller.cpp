#include "DomainStoreFixture.h"
#include "domain/CoreStore.h"
#include "history_caller.h"
#include "view_caller.h"

#include "musicdata/Twin.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"

#include <sqlite3.h>

#include <chrono>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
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

void print(const std::optional<Holding> &holding)
{
    if (!holding) {
        std::cout << "missing\n";
        return;
    }
    std::cout << holding->kind << ' ' << holding->release.value_or("-") << ' '
              << dumpTwinRecord(holding->body);
}

void installation(const CoreInstallation &value)
{
    std::cout << value.localGeneration << ' ' << value.listener << ' ' << value.writerOrigin
              << ' ' << value.frontier << std::endl;
}

void print(const AssertionHeads &heads)
{
    for (const auto &id : heads.ids) std::cout << "head " << id << '\n';
    for (const auto &issue : heads.diagnostics) {
        std::cout << (issue.issue == ParentIssue::CrossKey ? "CLAIM-CROSS-KEY" : "CLAIM-CYCLE")
                  << ' ' << issue.child << ' ' << issue.parent << '\n';
    }
}

void print(const AliasGroup &group)
{
    std::cout << "canonical " << group.canonical << '\n';
    for (const auto &id : group.members) std::cout << "member " << id << '\n';
    constexpr const char *reasons[]{"negative", "conflicted", "contradicted", "no-canonical"};
    for (const auto &[key, reason] : group.inert) {
        std::cout << "inert " << key.from << ' ' << key.relation << ' ' << std::get<EntityTarget>(key.to).id
                  << ' ' << reasons[static_cast<unsigned>(reason)] << '\n';
    }
}

void print(const CatalogueCommit &commit, bool scope)
{
    std::cout << "committed " << commit.frontier << ' ' << commit.changed << '\n';
    if (!scope) return;
    std::cout << "keys " << commit.invalidation.links.size() << ' ' << commit.invalidation.annotations.size() << '\n';
    if (const auto &trust = commit.invalidation.trust)
        std::cout << "trust " << trust->origin << (trust->trusted ? " trusted" : " untrusted") << '\n';
    for (const auto &[relation, id] : commit.invalidation.aliases)
        std::cout << (relation == AliasRelation::SameAs ? "same-as" : "same-listener") << ' ' << id << '\n';
}

bool publishing = false;

int rejectMigration(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_set_authorizer(db, [](void *, int action, const char *pragma, const char *value,
                                      const char *, const char *) {
        if (action == SQLITE_PRAGMA && std::string_view(pragma) == "user_version" && value)
            return SQLITE_DENY;
        return SQLITE_OK;
    }, nullptr);
}

int watchPublication(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_STMT, [](unsigned, void *, void *statement, void *) {
        const std::string_view sql(sqlite3_sql(static_cast<sqlite3_stmt *>(statement)));
        if (sql.starts_with("UPDATE core_meta SET frontier")) publishing = true;
        return 0;
    }, nullptr);
}

AssertionTrust trustPolicy(int argc, char **argv, int policy, std::vector<std::string> &origins)
{
    if (argc == policy) return {};
    if (std::string_view(argv[policy]) == "all") return {AssertionTrust::Scope::All, {}};
    if (std::string_view(argv[policy]) != "selected") throw std::runtime_error("Unknown trust policy");
    for (int n = policy + 1; n < argc; ++n) origins.emplace_back(argv[n]);
    return {AssertionTrust::Scope::Selected, origins};
}

class BatchInput {
public:
    void add(std::string line)
    {
        line += '\n';
        auto decoded = decodeRecord(buildTwinRecord(line));
        const auto &named = std::get<Value::Map>(decoded.data);
        if (named.size() != 1) throw std::runtime_error("Expected one named record");
        const auto &[name, body] = named.front();
        kinds.push_back(recordKind(asText(name)));
        bodies.push_back(encodeRecord(body));
    }

    std::vector<CatalogueRecord> records() const
    {
        std::vector<CatalogueRecord> refs;
        for (std::size_t n = 0; n < bodies.size(); ++n)
            refs.push_back({kinds[n], bodies[n]});
        return refs;
    }

private:
    std::vector<RecordKind> kinds;
    std::vector<Bytes> bodies;
};

std::string envString(const char *name)
{
    const char *v = std::getenv(name);
    return v != nullptr ? std::string(v) : std::string{};
}

bool envIsSet(const char *name) noexcept
{
    return std::getenv(name) != nullptr;
}

CatalogueSource fixtureSource(const std::string &origin, const std::string &generation, const std::string &playlist)
{
    return {envIsSet("I47_MZT") ? Carrier::Mzt : Carrier::Mlb,
        origin, generation, playlist,
        envIsSet("I47_CORE_PROFILE") ? ValueProfile::Core : ValueProfile::Muzaiten};
}

std::string benchmarkId(std::int64_t n)
{
    return TypeId::mint("recording", n, {}).format();
}

void benchmarkSeed(CoreStore &store, int count)
{
    const auto start = std::chrono::steady_clock::now();
    for (int begin = 1; begin <= count; begin += 2000) {
        BatchInput batch;
        for (int n = begin; n <= count && n < begin + 2000; ++n) {
            batch.add("{\"recording\":{\"id\":\"" + benchmarkId(n) + "\",\"title\":\"Synthetic edition\","
                "\"extensions\":{\"example.benchmark\":{\"$tag\":[60000,\"" + std::string(512, 'a') + "\"]}}}}");
        }
        const auto records = batch.records();
        take(DomainStoreFixture::accept(store, {{Carrier::Mlb, {}, {}, {}}, records}));
    }
    std::cout << "import_us " << std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - start).count() << '\n';
}

int run(int argc, char **argv)
{
    if (argc == 2 && std::string_view(argv[1]) == "mint") {
        std::cout << GenerationId::mint().text() << '\n';
        return 0;
    }
    if (argc < 4) throw std::runtime_error("Expected root, generation and test operation");
    ::setenv("MUZAITEN_STATE_ROOT", argv[1], 1);
    const auto localGeneration = take(GenerationId::parse(argv[2]));
    const std::string_view operation(argv[3]);
    if (operation.starts_with("history-")) return runHistoryFixture(localGeneration, argc, argv);
    const auto path = take(CorePath::checked(AppPaths::resolveProfile(), localGeneration,
        envString("I47_EXPLICIT")));
    if (operation == "check") return 0;
    if (operation == "view-bench") installViewBenchmark();
    if (operation == "writer-upgrade-reject")
        sqlite3_auto_extension(reinterpret_cast<void (*)()>(rejectMigration));
    if (operation.starts_with("put-publish-"))
        sqlite3_auto_extension(reinterpret_cast<void (*)()>(watchPublication));
    const auto start = std::chrono::steady_clock::now();
    const auto mode = operation == "init" || operation == "bench-seed" ? CoreOpen::Initialize
        : operation.starts_with("put") || operation.starts_with("writer") || operation == "trust-user"
            ? CoreOpen::WriteExisting : CoreOpen::ReadSnapshot;
    auto store = take(DomainStoreFixture::open(path, mode));
    if (operation == "init" || operation == "meta" || operation == "writer") {
        installation(take(store.installation()));
    } else if (operation == "unopened") {
        auto moved = std::move(store);
        take(store.installation());
    } else if (operation == "readonly-put") {
        take(DomainStoreFixture::accept(store, {{Carrier::Mlb, {}, {}, {}}, {}}));
    } else if (operation == "get") {
        print(take(store.find(argv[4])));
    } else if (operation == "snapshot") {
        installation(take(store.installation()));
        std::string command;
        std::getline(std::cin, command);
        print(take(store.find(argv[4])));
        installation(take(store.installation()));
    } else if (operation == "trust") {
        std::cout << (take(store.hasOwnOriginTrust(argv[4])) ? "own" : "none") << '\n';
    } else if (operation == "trust-user") {
        const auto decision = std::string_view(argv[4]) == "grant" ? UserTrust::Grant : UserTrust::Revoke;
        print(take(DomainStoreFixture::trust(store, argv[5], decision)), true);
    } else if (operation == "heads-link") {
        std::variant<EntityTarget, LiteralTarget> target = LiteralTarget{argv[7]};
        if (std::string_view(argv[6]) == "entity") target = EntityTarget{argv[7]};
        std::vector<std::string> origins;
        const auto view = take(store.linkHeads({argv[4], argv[5], std::move(target)}, trustPolicy(argc, argv, 8, origins)));
        constexpr const char *states[]{"inactive", "candidate", "rejected", "accepted", "conflicted"};
        std::cout << states[static_cast<unsigned>(view.state)] << ' ' << view.negative << '\n';
        print(view.heads);
    } else if (operation == "heads-annotation") {
        std::vector<std::string> origins;
        print(take(store.annotationHeads({argv[4], argv[5], argv[6]}, trustPolicy(argc, argv, 7, origins))));
    } else if (operation == "canonical" || operation == "graph-snapshot") {
        const auto relation = std::string_view(argv[4]) == "same-listener" ? AliasRelation::SameListener
                                                                         : AliasRelation::SameAs;
        std::vector<std::string> origins;
        const auto policy = trustPolicy(argc, argv, 6, origins);
        if (operation == "graph-snapshot") {
            installation(take(store.installation()));
            std::string command;
            std::getline(std::cin, command);
        }
        print(take(store.canonical(relation, argv[5], policy)));
    } else if (operation.starts_with("view") || operation.starts_with("writer-view")) {
        runViewFixture(store, operation);
    } else if (operation == "evidence") {
        for (const auto &value : take(store.evidenceFor(argv[4], argv[5], 1000))) print(value);
    } else if (operation == "ext") {
        for (const auto &value : take(store.extensionsAbout(argv[4], 1000))) print(value);
    } else if (operation == "bench-seed") {
        benchmarkSeed(store, std::stoi(argv[4]));
    } else if (operation == "bench-read") {
        const auto opened = std::chrono::steady_clock::now();
        const auto target = benchmarkId(std::stoll(argv[4]));
        const auto holding = take(store.find(target));
        const auto done = std::chrono::steady_clock::now();
        if (!holding || holding->id != target) throw std::runtime_error("Indexed holding missing");
        const auto micros = [](auto interval) {
            return std::chrono::duration_cast<std::chrono::microseconds>(interval).count();
        };
        std::cout << "reopen_us " << micros(opened - start) << " lookup_us " << micros(done - opened)
                  << " rows 1 body_bytes " << holding->body.size() << '\n';
    } else if (operation.starts_with("put")) {
        const auto origin = envString("I47_ORIGIN");
        const auto generation = envString("I47_GENERATION");
        const auto playlist = envString("I47_PLAYLIST");
        BatchInput input;
        for (std::string line; std::getline(std::cin, line);) input.add(std::move(line));
        const auto records = input.records();
        std::size_t checkpoints = 0;
        const auto cancelled = [&] {
            ++checkpoints;
            if ((operation == "put-stall" && checkpoints > records.size())
                || (operation == "put-publish-stall" && publishing)) {
                std::cout << "uncommitted" << std::endl;
                for (;;) ::pause();
            }
            return (operation == "put-cancel" && checkpoints > records.size())
                || (operation == "put-publish-cancel" && publishing);
        };
        const auto committed = take(DomainStoreFixture::accept(store, {fixtureSource(origin, generation, playlist), records}, cancelled));
        print(committed, operation == "put-graph");
    } else {
        throw std::runtime_error("Unknown test operation");
    }
    return 0;
}

}

int main(int argc, char **argv)
{
    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    try {
        return run(argc, argv);
    } catch (const CoreError &error) {
        constexpr const char *names[]{"unopened", "unsafe", "busy", "wrong-application", "unknown-schema",
            "rejected", "cancelled", "storage", "migration-required", "stale-revision", "wrong-owner",
            "unheld", "resource-refused", "unrouted", "recovery-required"};
        std::cerr << names[static_cast<unsigned>(error.code)] << ' ' << error.detail << '\n';
    } catch (const std::exception &error) {
        std::cerr << "fixture " << error.what() << '\n';
    }
    return 1;
}
