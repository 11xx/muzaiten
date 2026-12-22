#include "cli/AuthorityCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "authority/AuthorityClient.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace {

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

using namespace muzaiten::authority;
using namespace muzaiten::domain;
using namespace muzaiten::musicdata;

int printError(const QString &message, bool json)
{
    if (json) {
        const QJsonObject payload{
            {QStringLiteral("ok"), false},
            {QStringLiteral("error"), message},
        };
        std::printf("%s\n", QJsonDocument(payload).toJson(QJsonDocument::Compact).constData());
    } else {
        std::fprintf(stderr, "muzaiten: %s\n", qPrintable(message));
    }
    return 1;
}

int runStatus(QStringList arguments, bool json)
{
    if (!arguments.isEmpty()) {
        return printError(QStringLiteral("authority status takes no arguments"), json);
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to inspect authority status"), json);
    }
    const auto store = CoreStore::open(selected->corePath());
    if (!store) {
        return printError(QString::fromStdString(store.error().detail), json);
    }
    const auto status = store->authorityStatus();
    if (!status) {
        return printError(QString::fromStdString(status.error().detail), json);
    }
    if (json) {
        const QJsonObject payload{
            {QStringLiteral("ok"), true},
            {QStringLiteral("pending_recording_mbids"), static_cast<qint64>(status->pendingRecordingMbids)},
            {QStringLiteral("resolved_same"), static_cast<qint64>(status->resolvedSame)},
            {QStringLiteral("resolved_redirect"), static_cast<qint64>(status->resolvedRedirect)},
            {QStringLiteral("resolved_not_found"), static_cast<qint64>(status->resolvedNotFound)},
            {QStringLiteral("resolved_unavailable"), static_cast<qint64>(status->resolvedUnavailable)},
            {QStringLiteral("fingerprinted_files"), static_cast<qint64>(status->fingerprintedFiles)},
            {QStringLiteral("candidate_acoustid_links"), static_cast<qint64>(status->candidateAcoustIdLinks)},
        };
        std::printf("%s\n", QJsonDocument(payload).toJson(QJsonDocument::Compact).constData());
    } else {
        std::printf(
            "authority status: pending_mbids=%zu resolved_same=%zu resolved_redirect=%zu "
            "resolved_not_found=%zu resolved_unavailable=%zu fingerprinted_files=%zu candidate_acoustid_links=%zu\n",
            status->pendingRecordingMbids, status->resolvedSame, status->resolvedRedirect,
            status->resolvedNotFound, status->resolvedUnavailable, status->fingerprintedFiles,
            status->candidateAcoustIdLinks);
    }
    return 0;
}

int runResolve(QStringList arguments, bool json)
{
    std::vector<std::string> explicitKeys;
    bool pending = false;
    bool applyBindings = true;
    unsigned limit = 100;
    MusicBrainzConfig config;

    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const QString &arg = arguments[i];
        if (arg == QLatin1String("--pending")) {
            pending = true;
        } else if (arg == QLatin1String("--no-apply-bindings")) {
            applyBindings = false;
        } else if (arg == QLatin1String("--mbid")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--mbid requires a recording UUID or musicbrainz-recording:<uuid>"), json);
            }
            const auto normalized = AuthorityClient::normalizeMusicBrainzRecordingKey(arguments[++i].toStdString());
            if (!normalized) {
                return printError(QStringLiteral("Invalid MusicBrainz recording identifier"), json);
            }
            explicitKeys.push_back(*normalized);
        } else if (arg == QLatin1String("--base-url")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--base-url requires a URL"), json);
            }
            config.baseUrl = arguments[++i].toStdString();
        } else if (arg == QLatin1String("--cache-dir")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--cache-dir requires a directory path"), json);
            }
            config.cacheDir = arguments[++i].toStdString();
        } else if (arg == QLatin1String("--min-interval-ms")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--min-interval-ms requires a non-negative integer"), json);
            }
            bool ok = false;
            const int value = arguments[++i].toInt(&ok);
            if (!ok || value < 0) {
                return printError(QStringLiteral("Invalid --min-interval-ms value"), json);
            }
            config.minIntervalMs = value;
        } else if (arg == QLatin1String("--limit")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--limit requires a positive integer"), json);
            }
            bool ok = false;
            const unsigned value = arguments[++i].toUInt(&ok);
            if (!ok || value == 0 || value > 10000) {
                return printError(QStringLiteral("Invalid --limit value"), json);
            }
            limit = value;
        } else {
            return printError(QStringLiteral("Unknown authority resolve option: %1").arg(arg), json);
        }
    }

    if (explicitKeys.empty() && !pending) {
        pending = true;
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to resolve authority records"), json);
    }

    if (config.cacheDir.empty()) {
        config.cacheDir = (std::filesystem::path(AppPaths::cacheDir(generation.profile(), true).toStdString()) / "authority").string();
    }

    std::vector<std::string> targets = explicitKeys;
    std::vector<std::string> enabledRoots;
    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printError(QString::fromStdString(store.error().detail), json);
        }
        if (pending) {
            const auto queued = store->pendingAuthorityRecordingKeys(limit);
            if (!queued) {
                return printError(QString::fromStdString(queued.error().detail), json);
            }
            for (const auto &key : *queued) {
                if (std::ranges::find(targets, key) == targets.end()) {
                    targets.push_back(key);
                }
            }
        }
        if (const auto status = store->authorityStatus()) {
            enabledRoots = status->enabledRoots;
            std::ranges::sort(enabledRoots);
            auto dup = std::ranges::unique(enabledRoots);
            enabledRoots.erase(dup.begin(), dup.end());
        }
    }

    AuthorityClient client;
    struct ResolvedItem {
        MusicBrainzResolution response;
        AdmitAuthorityResolution command;
    };
    std::vector<ResolvedItem> resolvedItems;
    resolvedItems.reserve(targets.size());
    for (const auto &key : targets) {
        MusicBrainzResolution response = client.resolveMusicBrainzRecording(key, config);
        AdmitAuthorityResolution cmd;
        cmd.requested = response.requested.empty() ? key : response.requested;
        cmd.outcome = response.outcome;
        cmd.resolved = response.resolved;
        cmd.metadata = response.metadata;
        cmd.at = std::max<std::int64_t>(0, nowEpochMs());
        resolvedItems.push_back(ResolvedItem{std::move(response), std::move(cmd)});
    }

    int countSame = 0;
    int countRedirect = 0;
    int countNotFound = 0;
    int countUnavailable = 0;
    int countFromCache = 0;
    int countFailed = 0;
    int bindingAdditions = 0;
    int bindingWithdrawals = 0;
    QJsonArray itemArray;
    QString coordinatorError;

    if (!resolvedItems.empty()) {
        muzaiten::native::EventLoop loop;
        muzaiten::native::EventLoopScope loopScope(&loop);
        std::size_t nextIndex = 0;
        bool shouldApplyBindings = false;
        int bindingPasses = 0;
        DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
            if (!opened) {
                coordinatorError = QString::fromStdString(opened.error().detail);
                owner.close([&] { loop.quit(); });
                return;
            }
            auto runBindingsStep = std::make_shared<std::function<void()>>();
            *runBindingsStep = [&, runBindingsStep]() {
                if (!applyBindings || !shouldApplyBindings || bindingPasses >= 16) {
                    *runBindingsStep = {};
                    owner.close([&] { loop.quit(); });
                    return;
                }
                ++bindingPasses;
                const auto store = CoreStore::open(selected->corePath());
                if (!store) {
                    *runBindingsStep = {};
                    owner.close([&] { loop.quit(); });
                    return;
                }
                const auto install = store->installation();
                const auto stamp = store->committedWriteStamp();
                if (!install || !stamp) {
                    *runBindingsStep = {};
                    owner.close([&] { loop.quit(); });
                    return;
                }
                ApplyFileBindings bindCmd;
                bindCmd.generation = install->localGeneration;
                bindCmd.stamp = *stamp;
                bindCmd.scanRun = 0;
                bindCmd.roots = enabledRoots;
                bindCmd.fileTags = true;
                bindCmd.recordingMbids = true;
                bindCmd.localMoves = true;
                bindCmd.restoredBindings = true;
                bindCmd.changeLimit = maxBindingRunChanges;
                bindCmd.localContentMatch = true;
                CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(bindCmd), std::nullopt};
                const auto req = owner.submit({}, std::move(coreCmd),
                    [&, runBindingsStep](CoreResult<CoreCommandOutcome> res) {
                        if (res && res->bindings) {
                            bindingAdditions += static_cast<int>(res->bindings->additions);
                            bindingWithdrawals += static_cast<int>(res->bindings->withdrawals);
                            if (res->bindings->moreWork) {
                                (*runBindingsStep)();
                                return;
                            }
                        }
                        *runBindingsStep = {};
                        owner.close([&] { loop.quit(); });
                    });
                if (!req) {
                    *runBindingsStep = {};
                    owner.close([&] { loop.quit(); });
                }
            };

            auto submitNext = std::make_shared<std::function<void()>>();
            *submitNext = [&, submitNext, runBindingsStep]() {
                while (nextIndex < resolvedItems.size()) {
                    const std::size_t current = nextIndex++;
                    const auto &item = resolvedItems[current];
                    const auto requested = QString::fromStdString(item.command.requested);
                    const bool fromCache = item.response.fromCache;
                    const int httpStatus = item.response.httpStatus;
                    const int retries = item.response.retries;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), item.command, std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, requested, fromCache, httpStatus, retries, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res || !res->authorityResolution) {
                                ++countFailed;
                                itemArray.append(QJsonObject{
                                    {QStringLiteral("requested"), requested},
                                    {QStringLiteral("status"), QStringLiteral("failed")},
                                    {QStringLiteral("error"), res ? QStringLiteral("Missing authority resolution receipt")
                                                                  : QString::fromStdString(res.error().detail)},
                                });
                            } else {
                                const auto &out = *res->authorityResolution;
                                if (out.outcome == "same") {
                                    ++countSame;
                                    shouldApplyBindings = true;
                                } else if (out.outcome == "redirect") {
                                    ++countRedirect;
                                    shouldApplyBindings = true;
                                } else if (out.outcome == "not-found") {
                                    ++countNotFound;
                                } else if (out.outcome == "unavailable") {
                                    ++countUnavailable;
                                }
                                if (fromCache) ++countFromCache;
                                itemArray.append(QJsonObject{
                                    {QStringLiteral("requested"), requested},
                                    {QStringLiteral("outcome"), QString::fromStdString(out.outcome)},
                                    {QStringLiteral("requested_entity"), QString::fromStdString(out.requestedEntity)},
                                    {QStringLiteral("resolved_entity"), out.resolvedEntity ? QString::fromStdString(*out.resolvedEntity) : QString()},
                                    {QStringLiteral("evidence"), QString::fromStdString(out.evidenceId)},
                                    {QStringLiteral("link"), out.linkId ? QString::fromStdString(*out.linkId) : QString()},
                                    {QStringLiteral("redirect_link"), out.redirectLinkId ? QString::fromStdString(*out.redirectLinkId) : QString()},
                                    {QStringLiteral("metadata_evidence"), out.metadataEvidenceId ? QString::fromStdString(*out.metadataEvidenceId) : QString()},
                                    {QStringLiteral("from_cache"), fromCache},
                                    {QStringLiteral("http_status"), httpStatus},
                                    {QStringLiteral("retries"), retries},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++countFailed;
                    itemArray.append(QJsonObject{
                        {QStringLiteral("requested"), requested},
                        {QStringLiteral("status"), QStringLiteral("failed")},
                        {QStringLiteral("error"), QString::fromStdString(req.error().detail)},
                    });
                }
                auto nextStep = runBindingsStep;
                *submitNext = {};
                (*nextStep)();
            };
            (*submitNext)();
        });
        loop.run();
    }

    if (!coordinatorError.isEmpty()) {
        return printError(coordinatorError, json);
    }

    const bool ok = countFailed == 0;
    const QJsonObject summary{
        {QStringLiteral("ok"), ok},
        {QStringLiteral("requested_count"), static_cast<qint64>(targets.size())},
        {QStringLiteral("same"), countSame},
        {QStringLiteral("redirect"), countRedirect},
        {QStringLiteral("not_found"), countNotFound},
        {QStringLiteral("unavailable"), countUnavailable},
        {QStringLiteral("from_cache"), countFromCache},
        {QStringLiteral("failed"), countFailed},
        {QStringLiteral("binding_additions"), bindingAdditions},
        {QStringLiteral("binding_withdrawals"), bindingWithdrawals},
        {QStringLiteral("results"), itemArray},
    };
    if (json) {
        std::printf("%s\n", QJsonDocument(summary).toJson(QJsonDocument::Compact).constData());
    } else {
        std::printf(
            "authority resolve: requested=%zu same=%d redirect=%d not_found=%d unavailable=%d "
            "cache_hits=%d failed=%d bindings_added=%d\n",
            targets.size(), countSame, countRedirect, countNotFound, countUnavailable,
            countFromCache, countFailed, bindingAdditions);
    }
    return ok ? 0 : 1;
}

int runLookupAcoustId(QStringList arguments, bool json)
{
    std::optional<std::string> fileFilter;
    bool pending = false;
    unsigned limit = 100;
    AcoustIdConfig config;
    config.apiKey = QString::fromUtf8(qgetenv("MUZAITEN_ACOUSTID_API_KEY")).trimmed().toStdString();

    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const QString &arg = arguments[i];
        if (arg == QLatin1String("--pending")) {
            pending = true;
        } else if (arg == QLatin1String("--file")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--file requires a file ID"), json);
            }
            fileFilter = arguments[++i].toStdString();
        } else if (arg == QLatin1String("--api-key")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--api-key requires an AcoustID client key"), json);
            }
            config.apiKey = arguments[++i].trimmed().toStdString();
        } else if (arg == QLatin1String("--base-url")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--base-url requires a URL"), json);
            }
            config.baseUrl = arguments[++i].toStdString();
        } else if (arg == QLatin1String("--min-interval-ms")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--min-interval-ms requires a non-negative integer"), json);
            }
            bool ok = false;
            const int value = arguments[++i].toInt(&ok);
            if (!ok || value < 0) {
                return printError(QStringLiteral("Invalid --min-interval-ms value"), json);
            }
            config.minIntervalMs = value;
        } else if (arg == QLatin1String("--limit")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--limit requires a positive integer"), json);
            }
            bool ok = false;
            const unsigned value = arguments[++i].toUInt(&ok);
            if (!ok || value == 0 || value > 1000) {
                return printError(QStringLiteral("Invalid --limit value"), json);
            }
            limit = value;
        } else {
            return printError(QStringLiteral("Unknown authority lookup-acoustid option: %1").arg(arg), json);
        }
    }

    if (config.apiKey.empty()) {
        return printError(
            QStringLiteral("AcoustID lookup is opt-in and requires --api-key or MUZAITEN_ACOUSTID_API_KEY"), json);
    }
    if (!fileFilter && !pending) {
        pending = true;
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to query AcoustID"), json);
    }

    std::vector<CoreStore::IndexedChromaprint> entries;
    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printError(QString::fromStdString(store.error().detail), json);
        }
        const auto listed = store->filesPendingAcoustIdLookup(
            fileFilter ? std::optional<std::string_view>(*fileFilter) : std::nullopt, limit);
        if (!listed) {
            return printError(QString::fromStdString(listed.error().detail), json);
        }
        entries = std::move(*listed);
    }

    AuthorityClient client;
    struct PendingCandidates {
        std::string fileId;
        double bestScore = 0.0;
        AdmitAcoustIdCandidates command;
    };
    std::vector<PendingCandidates> work;
    QJsonArray itemArray;
    int lookedUp = 0;
    int candidateLinksAdded = 0;
    int failed = 0;

    for (const auto &entry : entries) {
        ++lookedUp;
        const auto looked = client.lookupAcoustId(entry.fingerprint, entry.durationMs, entry.algorithm, config);
        if (!looked) {
            ++failed;
            itemArray.append(QJsonObject{
                {QStringLiteral("file"), QString::fromStdString(entry.fileId)},
                {QStringLiteral("status"), QStringLiteral("failed")},
                {QStringLiteral("error"), QString::fromStdString(looked.error())},
            });
            continue;
        }
        if (looked->acoustIdTracks.empty() && looked->recordingMbids.empty()) {
            itemArray.append(QJsonObject{
                {QStringLiteral("file"), QString::fromStdString(entry.fileId)},
                {QStringLiteral("status"), QStringLiteral("no-match")},
                {QStringLiteral("best_score"), looked->bestScore},
            });
            continue;
        }
        AdmitAcoustIdCandidates cmd;
        cmd.file = entry.fileId;
        cmd.acoustIdTracks = looked->acoustIdTracks;
        cmd.recordingMbids = looked->recordingMbids;
        cmd.at = std::max<std::int64_t>(0, nowEpochMs());
        work.push_back(PendingCandidates{entry.fileId, looked->bestScore, std::move(cmd)});
    }

    QString coordinatorError;
    if (!work.empty()) {
        muzaiten::native::EventLoop loop;
        muzaiten::native::EventLoopScope loopScope(&loop);
        std::size_t nextIndex = 0;
        DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
            if (!opened) {
                coordinatorError = QString::fromStdString(opened.error().detail);
                owner.close([&] { loop.quit(); });
                return;
            }
            auto submitNext = std::make_shared<std::function<void()>>();
            *submitNext = [&, submitNext]() {
                while (nextIndex < work.size()) {
                    const std::size_t current = nextIndex++;
                    const auto &item = work[current];
                    const auto fileId = QString::fromStdString(item.fileId);
                    const double bestScore = item.bestScore;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), item.command, std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, fileId, bestScore, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res) {
                                ++failed;
                                itemArray.append(QJsonObject{
                                    {QStringLiteral("file"), fileId},
                                    {QStringLiteral("status"), QStringLiteral("failed")},
                                    {QStringLiteral("error"), QString::fromStdString(res.error().detail)},
                                });
                            } else {
                                candidateLinksAdded += static_cast<int>(res->revisions.size());
                                QJsonArray linkIds;
                                for (const auto &id : res->revisions) {
                                    linkIds.append(QString::fromStdString(id));
                                }
                                itemArray.append(QJsonObject{
                                    {QStringLiteral("file"), fileId},
                                    {QStringLiteral("status"), res->revisions.empty() ? QStringLiteral("unchanged") : QStringLiteral("candidates-added")},
                                    {QStringLiteral("best_score"), bestScore},
                                    {QStringLiteral("candidate_links"), linkIds},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++failed;
                    itemArray.append(QJsonObject{
                        {QStringLiteral("file"), fileId},
                        {QStringLiteral("status"), QStringLiteral("failed")},
                        {QStringLiteral("error"), QString::fromStdString(req.error().detail)},
                    });
                }
                *submitNext = {};
                owner.close([&] { loop.quit(); });
            };
            (*submitNext)();
        });
        loop.run();
    }

    if (!coordinatorError.isEmpty()) {
        return printError(coordinatorError, json);
    }

    const bool ok = failed == 0;
    const QJsonObject summary{
        {QStringLiteral("ok"), ok},
        {QStringLiteral("looked_up"), lookedUp},
        {QStringLiteral("candidate_links_added"), candidateLinksAdded},
        {QStringLiteral("failed"), failed},
        {QStringLiteral("results"), itemArray},
    };
    if (json) {
        std::printf("%s\n", QJsonDocument(summary).toJson(QJsonDocument::Compact).constData());
    } else {
        std::printf("authority lookup-acoustid: looked_up=%d candidate_links_added=%d failed=%d\n",
            lookedUp, candidateLinksAdded, failed);
    }
    return ok ? 0 : 1;
}

} // namespace

int runAuthorityCli(QStringList arguments, bool json)
{
    if (arguments.isEmpty()) {
        return printError(
            QStringLiteral("Usage: muzaiten [--json] authority status|resolve|lookup-acoustid ..."),
            json);
    }
    const QString verb = arguments.takeFirst();
    if (verb == QLatin1String("status")) {
        return runStatus(std::move(arguments), json);
    }
    if (verb == QLatin1String("resolve")) {
        return runResolve(std::move(arguments), json);
    }
    if (verb == QLatin1String("lookup-acoustid")) {
        return runLookupAcoustId(std::move(arguments), json);
    }
    return printError(QStringLiteral("Unknown authority subcommand: %1").arg(verb), json);
}
