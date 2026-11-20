#include "count_caller.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <iostream>
#include <stdexcept>

using namespace muzaiten::domain;

namespace {

template<class T>
T result(CoreResult<T> answer)
{
    if (!answer) throw answer.error();
    return std::move(*answer);
}

QString q(std::string_view text)
{
    return QString::fromUtf8(text.data(), static_cast<qsizetype>(text.size()));
}

QJsonArray ids(const std::vector<std::string> &values)
{
    QJsonArray array;
    for (const auto &value : values) array.append(q(value));
    return array;
}

QJsonObject binding(const RecordingBinding &entry)
{
    constexpr const char *states[]{"unbound", "bound", "ambiguous"};
    return {{"state", states[static_cast<int>(entry.state)]},
        {"recording", entry.recording ? QJsonValue(q(*entry.recording)) : QJsonValue()},
        {"targets", ids(entry.targets)}};
}

QJsonObject output(const ListenBinding &view)
{
    constexpr const char *basis[]{"witness", "link"};
    constexpr const char *reason[]{"no-claim", "witness-withheld", "witness-rejected", "conflicted-link"};
    auto entry = binding(view.entry);
    entry.insert("basis", view.basis ? QJsonValue(basis[static_cast<int>(*view.basis)]) : QJsonValue());
    entry.insert("reason", view.reason ? QJsonValue(reason[static_cast<int>(*view.reason)]) : QJsonValue());
    auto component = binding(view.component);
    component.insert("members", ids(view.members));
    return {{"entry", entry}, {"component", component}};
}

QJsonObject buckets(const RecordingBuckets &bucket)
{
    return {{"counted", qint64(bucket.counted)}, {"merged", qint64(bucket.merged)},
        {"ambiguous_binding", qint64(bucket.ambiguousBinding)}, {"unqualified", qint64(bucket.unqualified)},
        {"unknown_qualification", qint64(bucket.unknownQualification)}};
}

QJsonObject output(const ListenCount &view)
{
    auto values = buckets(view.buckets);
    values.insert("out_of_scope", qint64(view.buckets.outOfScope));
    values.insert("exclusion_conflict", qint64(view.buckets.exclusionConflict));
    values.insert("excluded", qint64(view.buckets.excluded));
    values.insert("bound_elsewhere", qint64(view.buckets.boundElsewhere));
    values.insert("unbound", qint64(view.buckets.unbound));
    QJsonObject rules;
    for (const auto &[rule, size] : view.mergedByRule) rules.insert(q(rule), qint64(size));
    QJsonArray inert;
    constexpr const char *reasons[]{"negative", "conflicted", "unknown-scope", "cross-listener", "contradicted"};
    for (const auto &[key, reason] : view.inertLinks) {
        inert.append(QJsonObject{{"key", QJsonArray{q(key.from), q(key.relation), q(std::get<EntityTarget>(key.to).id)}},
            {"reason", reasons[static_cast<int>(reason)]}});
    }
    return {{"universe", qint64(view.universe)}, {"buckets", values}, {"merged_by_rule", rules},
        {"candidate_edges", qint64(view.candidateEdges)}, {"candidate_components", qint64(view.candidateComponents)},
        {"inert_links", inert}, {"ignored_histories", ids(view.ignoredHistories)}};
}

QJsonObject output(const RecordingCounts &view)
{
    QJsonArray recordings;
    for (const auto &row : view.recordings) {
        auto values = buckets(row.buckets);
        values.insert("recording", q(row.recording));
        recordings.append(values);
    }
    return {{"universe", qint64(view.universe)}, {"recordings", recordings}};
}

std::vector<std::string> strings(const QJsonArray &rows)
{
    std::vector<std::string> result;
    for (const auto &value : rows) result.push_back(value.toString().toStdString());
    return result;
}

QJsonObject execute(const PairedRead &pair, const QJsonObject &query, const std::function<bool()> &stop)
{
    AssertionTrust trust;
    const auto inputTrust = query.value("trust").toObject();
    const auto origins = strings(inputTrust.value("origins").toArray());
    if (inputTrust.value("all").toBool()) trust.scope = AssertionTrust::Scope::All;
    if (inputTrust.contains("origins")) trust = {AssertionTrust::Scope::Selected, origins};
    const auto name = query.value("view").toString();
    if (name == "binding")
        return output(result(pair.binding(query.value("listen").toString().toStdString(), {trust, stop})));

    const auto listener = query.value("listener").toString().toStdString();
    const auto histories = strings(query.value("histories").toArray());
    const auto policy = query.value("policy").toString().toStdString();
    CountSelection selection{listener, std::nullopt, policy, trust};
    if (query.value("histories").isArray()) selection.histories = histories;
    if (name == "count")
        return output(result(pair.count(selection, query.value("recording").toString().toStdString(), stop)));
    if (name == "recording-counts")
        return output(result(pair.recordingCounts(selection, stop)));
    throw std::runtime_error("Invalid count caller view");
}

}

void countViews(const PairedRead &pair, const std::function<bool()> &stop)
{
    for (std::string line; std::getline(std::cin, line);) {
        const auto request = QJsonDocument::fromJson(QByteArray::fromStdString(line));
        if (!request.isObject()) throw std::runtime_error("Count caller expects a JSON object");
        const auto start = std::chrono::steady_clock::now();
        const auto answer = execute(pair, request.object(), stop);
        if (qEnvironmentVariableIsSet("MZT_COUNT_COST"))
            std::cerr << "view-us " << std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - start).count() << '\n';
        std::cout << QJsonDocument(answer).toJson(QJsonDocument::Compact).constData() << '\n';
    }
}
