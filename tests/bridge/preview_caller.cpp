#include "preview_caller.h"

#include "domain/binding/RecordingBinding.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <sqlite3.h>
#include <sys/resource.h>

#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {

using namespace muzaiten::domain;
using namespace muzaiten::domain::binding;
using Clock = std::chrono::steady_clock;

template<class T>
T take(CoreResult<T> value)
{
    if (!value) throw std::runtime_error(value.error().detail);
    return std::move(*value);
}

QString qstr(std::string_view value)
{
    return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

QJsonArray array(const auto &values, auto project)
{
    QJsonArray result;
    for (const auto &value : values) result.append(project(value));
    return result;
}

QJsonObject duration(const Duration &value)
{
    return {{"ms", value.milliseconds ? QJsonValue(qstr(std::to_string(*value.milliseconds))) : QJsonValue{}},
        {"basis", qstr(value.basis)}, {"conflicts", array(value.conflicts, qstr)}};
}

QJsonArray link(const LinkKey &key)
{
    const auto target = std::visit([](const auto &to) {
        if constexpr (std::is_same_v<std::decay_t<decltype(to)>, EntityTarget>) return qstr(to.id);
        else return qstr(to.text);
    }, key.to);
    return {qstr(key.from), qstr(key.relation), target};
}

QJsonObject decision(const Decision &value)
{
    return {{"revision", qstr(value.revision)}, {"key", link(value.key)}};
}

QJsonObject encode(const RecordingPreview &outcome)
{
    return {
        {"frontier", static_cast<qint64>(outcome.frontier)},
        {"members", array(outcome.members, qstr)},
        {"copies", array(outcome.copies, [](const CopyRead &copy) {
            constexpr const char *states[]{"member", "other-key", "no-key", "malformed", "ambiguous", "unverified"};
            return QJsonObject{{"file", qstr(copy.witness.file)}, {"recording", qstr(copy.witness.recording)},
                {"evidence", qstr(copy.witness.evidence)}, {"state", states[static_cast<unsigned>(copy.state)]},
                {"duration", duration(copy.duration)}};
        })},
        {"destinations", array(outcome.destinations, [](const Destination &destination) {
            return QJsonObject{{"recording", qstr(destination.recording)},
                {"component", array(destination.component, qstr)}, {"duration", duration(destination.duration)},
                {"authority", array(destination.authority, decision)}, {"human", array(destination.human, decision)},
                {"authority_evidence", array(destination.authorityEvidence, qstr)}};
        })},
        {"owned", array(outcome.owned, decision)},
        {"independent", array(outcome.independent, decision)},
        {"objections", array(outcome.objections, decision)},
        {"objection_evidence", array(outcome.objectionEvidence, qstr)},
        {"reasons", array(outcome.reasons, [](Reason reason) { return qstr(reasonName(reason)); })},
        {"additions", array(outcome.additions, link)},
        {"retractions", array(outcome.retractions, decision)},
        {"deferred_withdrawals", array(outcome.deferredWithdrawals, [](const DeferredWithdrawal &deferred) {
            return QJsonObject{{"key", link(deferred.key)}, {"owned", array(deferred.owned, qstr)},
                {"other_acceptances", array(deferred.otherAcceptances, qstr)}};
        })},
        {"change_count", static_cast<qint64>(outcome.changeCount)}
    };
}

struct SqlCost {
    qint64 reads = 0, writes = 0, steps = 0, fullScanSteps = 0;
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

void print(const QJsonObject &object)
{
    std::cout << QJsonDocument(object).toJson(QJsonDocument::Compact).toStdString() << std::endl;
}

}

void recordingBindingPreview(const char *root, const char *generation)
{
    qputenv("MUZAITEN_STATE_ROOT", root);
    if (sqlite3_auto_extension(reinterpret_cast<void (*)()>(trace)) != SQLITE_OK)
        throw std::runtime_error("Cannot instrument the test connection");
    const auto path = take(CorePath::checked(AppPaths::resolveProfile(), take(GenerationId::parse(generation))));
    const auto store = take(CoreStore::open(path));

    for (std::string line; std::getline(std::cin, line);) {
        if (line == "pin") {
            print({{"frontier", static_cast<qint64>(take(store.installation()).frontier)}});
            continue;
        }
        const auto request = QJsonDocument::fromJson(QByteArray::fromStdString(line)).object();
        if (request.isEmpty()) throw std::runtime_error("Expected a recording binding fixture request");
        const auto key = request["key"].toString().toStdString();
        std::vector<CopyWitness> copies;
        for (const auto &entry : request["copies"].toArray()) {
            const auto row = entry.toObject();
            copies.push_back({row["file"].toString().toStdString(), row["recording"].toString().toStdString(),
                row["evidence"].toString().toStdString()});
        }
        std::vector<std::string> owned;
        for (const auto &entry : request["owned"].toArray()) owned.push_back(entry.toString().toStdString());
        std::vector<HumanDecision> human;
        for (const auto &entry : request["human"].toArray()) {
            const auto row = entry.toObject();
            human.push_back({row["revision"].toString().toStdString(), row["destination"].toString().toStdString()});
        }
        const RecordingBucket bucket{key, copies, owned, human, request["complete"].toBool(),
            request["enabled"].toBool(), request["approved"].toBool(),
            static_cast<std::size_t>(request["limit"].toInteger())};

        cost = {};
        const auto begin = Clock::now();
        const auto result = take(store.previewRecordingBinding(bucket, [&] { return request["cancel"].toBool(); }));
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin);
        auto object = encode(result);
        if (request["measure"].toBool()) {
            struct rusage usage {};
            if (getrusage(RUSAGE_SELF, &usage) != 0) throw std::runtime_error("Cannot measure preview memory");
            object["measurement"] = QJsonObject{{"us", static_cast<qint64>(elapsed.count())},
                {"peak_kib", static_cast<qint64>(usage.ru_maxrss)}, {"reads", cost.reads},
                {"writes", cost.writes}, {"steps", cost.steps},
                {"full_scan_steps", cost.fullScanSteps}};
        }
        if (cost.writes != 0) throw std::runtime_error("Preview executed a writable SQLite statement");
        print(object);
    }
}
