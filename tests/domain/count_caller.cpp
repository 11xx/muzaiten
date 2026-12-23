#include "count_caller.h"

#include "native/Json.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace muzaiten::domain;
using muzaiten::native::Json;

namespace {

template<class T>
T result(CoreResult<T> answer)
{
    if (!answer) throw answer.error();
    return std::move(*answer);
}

Json ids(const std::vector<std::string> &values)
{
    return muzaiten::native::toJsonStringArray(values);
}

Json binding(const RecordingBinding &entry)
{
    constexpr const char *states[]{"unbound", "bound", "ambiguous"};
    return Json::object({
        {"state", states[static_cast<int>(entry.state)]},
        {"recording", entry.recording ? Json(*entry.recording) : Json(nullptr)},
        {"targets", ids(entry.targets)},
    });
}

Json output(const ListenBinding &view)
{
    constexpr const char *basis[]{"witness", "link"};
    constexpr const char *reason[]{"no-claim", "witness-withheld", "witness-rejected", "conflicted-link"};
    Json entry = binding(view.entry);
    entry["basis"] = view.basis ? Json(basis[static_cast<int>(*view.basis)]) : Json(nullptr);
    entry["reason"] = view.reason ? Json(reason[static_cast<int>(*view.reason)]) : Json(nullptr);
    Json component = binding(view.component);
    component["members"] = ids(view.members);
    return Json::object({{"entry", std::move(entry)}, {"component", std::move(component)}});
}

Json buckets(const RecordingBuckets &bucket)
{
    return Json::object({
        {"counted", static_cast<std::int64_t>(bucket.counted)},
        {"merged", static_cast<std::int64_t>(bucket.merged)},
        {"ambiguous_binding", static_cast<std::int64_t>(bucket.ambiguousBinding)},
        {"unqualified", static_cast<std::int64_t>(bucket.unqualified)},
        {"unknown_qualification", static_cast<std::int64_t>(bucket.unknownQualification)},
    });
}

Json output(const ListenCount &view)
{
    Json values = buckets(view.buckets);
    values["out_of_scope"] = static_cast<std::int64_t>(view.buckets.outOfScope);
    values["exclusion_conflict"] = static_cast<std::int64_t>(view.buckets.exclusionConflict);
    values["excluded"] = static_cast<std::int64_t>(view.buckets.excluded);
    values["bound_elsewhere"] = static_cast<std::int64_t>(view.buckets.boundElsewhere);
    values["unbound"] = static_cast<std::int64_t>(view.buckets.unbound);
    Json rules = Json::object();
    for (const auto &[rule, size] : view.mergedByRule) {
        rules[rule] = static_cast<std::int64_t>(size);
    }
    Json inert = Json::array();
    constexpr const char *reasons[]{"negative", "conflicted", "unknown-scope", "cross-listener", "contradicted"};
    for (const auto &[key, reason] : view.inertLinks) {
        inert.push_back(Json::object({
            {"key", Json::array({key.from, key.relation, std::get<EntityTarget>(key.to).id})},
            {"reason", reasons[static_cast<int>(reason)]},
        }));
    }
    return Json::object({
        {"universe", static_cast<std::int64_t>(view.universe)},
        {"buckets", std::move(values)},
        {"merged_by_rule", std::move(rules)},
        {"candidate_edges", static_cast<std::int64_t>(view.candidateEdges)},
        {"candidate_components", static_cast<std::int64_t>(view.candidateComponents)},
        {"inert_links", std::move(inert)},
        {"ignored_histories", ids(view.ignoredHistories)},
    });
}

Json output(const RecordingCounts &view)
{
    Json recordings = Json::array();
    for (const auto &row : view.recordings) {
        Json values = buckets(row.buckets);
        values["recording"] = row.recording;
        recordings.push_back(std::move(values));
    }
    return Json::object({
        {"universe", static_cast<std::int64_t>(view.universe)},
        {"recordings", std::move(recordings)},
    });
}

Json execute(const PairedRead &pair, const Json &query, const std::function<bool()> &stop)
{
    AssertionTrust trust;
    const Json inputTrust = muzaiten::native::getObjectOrEmpty(query, "trust");
    const auto origins = muzaiten::native::getStringList(inputTrust, "origins");
    if (muzaiten::native::getBool(inputTrust, "all")) trust.scope = AssertionTrust::Scope::All;
    if (inputTrust.contains("origins")) trust = {AssertionTrust::Scope::Selected, origins};
    const std::string name = muzaiten::native::getString(query, "view");
    if (name == "binding")
        return output(result(pair.binding(muzaiten::native::getString(query, "listen"), {trust, stop})));

    const std::string listener = muzaiten::native::getString(query, "listener");
    const auto histories = muzaiten::native::getStringList(query, "histories");
    const std::string policy = muzaiten::native::getString(query, "policy");
    CountSelection selection{listener, std::nullopt, policy, trust};
    if (muzaiten::native::getArray(query, "histories") != nullptr) selection.histories = histories;
    if (name == "count")
        return output(result(pair.count(selection, muzaiten::native::getString(query, "recording"), stop)));
    if (name == "recording-counts")
        return output(result(pair.recordingCounts(selection, stop)));
    throw std::runtime_error("Invalid count caller view");
}

} // namespace

void countViews(const PairedRead &pair, const std::function<bool()> &stop)
{
    for (std::string line; std::getline(std::cin, line);) {
        const auto request = muzaiten::native::parseJsonObject(line);
        if (!request.has_value()) throw std::runtime_error("Count caller expects a JSON object");
        const auto start = std::chrono::steady_clock::now();
        const auto answer = execute(pair, *request, stop);
        if (std::getenv("MZT_COUNT_COST") != nullptr)
            std::cerr << "view-us " << std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count() << '\n';
        std::cout << answer.dump() << '\n';
    }
}
