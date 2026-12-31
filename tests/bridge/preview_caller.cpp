#include "preview_caller.h"
#include "domain/CoreStore.h"

#include "domain/binding/RecordingBinding.h"
#include "native/Json.h"

#include <sqlite3.h>
#include <sys/resource.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

using namespace muzaiten::domain;
using namespace muzaiten::domain::binding;
using Clock = std::chrono::steady_clock;
using muzaiten::native::Json;
namespace nj = muzaiten::native;

template<class T>
T take(CoreResult<T> value)
{
    if (!value) throw std::runtime_error(value.error().detail);
    return std::move(*value);
}

std::string str(std::string_view value)
{
    return std::string(value);
}

Json array(const auto &values, auto project)
{
    Json result = Json::array();
    for (const auto &value : values) result.push_back(project(value));
    return result;
}

Json duration(const Duration &value)
{
    return Json{
        {"ms", value.milliseconds ? Json(std::to_string(*value.milliseconds)) : Json(nullptr)},
        {"basis", value.basis},
        {"conflicts", array(value.conflicts, str)},
    };
}

Json link(const LinkKey &key)
{
    const auto target = std::visit([](const auto &to) {
        if constexpr (std::is_same_v<std::decay_t<decltype(to)>, EntityTarget>) return to.id;
        else return to.text;
    }, key.to);
    return Json::array({key.from, key.relation, target});
}

Json decision(const Decision &value)
{
    return Json{{"revision", value.revision}, {"key", link(value.key)}};
}

Json encode(const RecordingPreview &outcome)
{
    return Json{
        {"frontier", static_cast<std::int64_t>(outcome.frontier)},
        {"members", array(outcome.members, str)},
        {"copies", array(outcome.copies, [](const CopyRead &copy) {
            constexpr const char *states[]{"member", "other-key", "no-key", "malformed", "ambiguous", "unverified"};
            return Json{
                {"file", copy.witness.file},
                {"recording", copy.witness.recording},
                {"evidence", copy.witness.evidence},
                {"state", states[static_cast<unsigned>(copy.state)]},
                {"duration", duration(copy.duration)},
            };
        })},
        {"destinations", array(outcome.destinations, [](const Destination &destination) {
            return Json{
                {"recording", destination.recording},
                {"component", array(destination.component, str)},
                {"duration", duration(destination.duration)},
                {"authority", array(destination.authority, decision)},
                {"human", array(destination.human, decision)},
                {"authority_evidence", array(destination.authorityEvidence, str)},
            };
        })},
        {"owned", array(outcome.owned, decision)},
        {"independent", array(outcome.independent, decision)},
        {"objections", array(outcome.objections, decision)},
        {"objection_evidence", array(outcome.objectionEvidence, str)},
        {"reasons", array(outcome.reasons, [](Reason reason) { return std::string(reasonName(reason)); })},
        {"additions", array(outcome.additions, link)},
        {"retractions", array(outcome.retractions, decision)},
        {"deferred_withdrawals", array(outcome.deferredWithdrawals, [](const DeferredWithdrawal &deferred) {
            return Json{
                {"key", link(deferred.key)},
                {"owned", array(deferred.owned, str)},
                {"other_acceptances", array(deferred.otherAcceptances, str)},
            };
        })},
        {"change_count", static_cast<std::int64_t>(outcome.changeCount)},
    };
}

struct SqlCost {
    std::int64_t reads = 0, writes = 0, steps = 0, fullScanSteps = 0;
};

SqlCost cost;

int trace(sqlite3 *db, char **, const sqlite3_api_routines *)
{
    return sqlite3_trace_v2(db, SQLITE_TRACE_PROFILE, [](unsigned, void *, void *handle, void *) {
        auto *statement = static_cast<sqlite3_stmt *>(handle);
        if (sqlite3_stmt_readonly(statement)) ++cost.reads;
        else ++cost.writes;
        cost.steps += sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_VM_STEP, 1);
        cost.fullScanSteps += sqlite3_stmt_status(statement, SQLITE_STMTSTATUS_FULLSCAN_STEP, 1);
        return 0;
    }, nullptr);
}

void print(const Json &object)
{
    std::cout << nj::dumpJson(object) << std::endl;
}

}

void recordingBindingPreview(const char *root, const char *generation)
{
    ::setenv("MUZAITEN_STATE_ROOT", root ? root : "", 1);
    if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(trace)) != SQLITE_OK)
        throw std::runtime_error("Cannot instrument the test connection");
    const auto path = take(CorePath::checked(AppPaths::resolveProfile(), take(GenerationId::parse(generation))));
    const auto store = take(CoreStore::open(path));

    for (std::string line; std::getline(std::cin, line);) {
        if (line == "pin") {
            print(Json{{"frontier", static_cast<std::int64_t>(take(store.installation()).frontier)}});
            continue;
        }
        const auto parsed = nj::parseJson(line);
        if (!parsed || !parsed->is_object() || parsed->empty())
            throw std::runtime_error("Expected a recording binding fixture request");
        const Json &request = *parsed;
        const auto key = nj::getString(request, "key");
        std::vector<CopyWitness> copies;
        for (const auto &entry : nj::getArrayOrEmpty(request, "copies")) {
            copies.push_back({nj::getString(entry, "file"), nj::getString(entry, "recording"),
                nj::getString(entry, "evidence")});
        }
        std::vector<std::string> owned = nj::getStringList(request, "owned");
        std::vector<HumanDecision> human;
        for (const auto &entry : nj::getArrayOrEmpty(request, "human")) {
            human.push_back({nj::getString(entry, "revision"), nj::getString(entry, "destination")});
        }
        const RecordingBucket bucket{key, copies, owned, human, nj::getBool(request, "complete"),
            nj::getBool(request, "enabled"), nj::getBool(request, "approved"),
            static_cast<std::size_t>(nj::getInt64(request, "limit"))};

        cost = {};
        const auto begin = Clock::now();
        const auto result = take(store.previewRecordingBinding(bucket, [&] { return nj::getBool(request, "cancel"); }));
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin);
        auto object = encode(result);
        if (nj::getBool(request, "measure")) {
            struct rusage usage {};
            if (getrusage(RUSAGE_SELF, &usage) != 0) throw std::runtime_error("Cannot measure preview memory");
            object["measurement"] = Json{
                {"us", static_cast<std::int64_t>(elapsed.count())},
                {"peak_kib", static_cast<std::int64_t>(usage.ru_maxrss)},
                {"reads", cost.reads},
                {"writes", cost.writes},
                {"steps", cost.steps},
                {"full_scan_steps", cost.fullScanSteps},
            };
        }
        if (cost.writes != 0) throw std::runtime_error("Preview executed a writable SQLite statement");
        print(object);
    }
}
