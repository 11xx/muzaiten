#include "cli/AuthorityCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "authority/AuthorityClient.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <format>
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
using muzaiten::native::Json;

std::string takeFirst(std::vector<std::string> &v)
{
    std::string out = std::move(v.front());
    v.erase(v.begin());
    return out;
}

int printError(const std::string &message, bool json)
{
    if (json) {
        const Json payload{
            {"ok", false},
            {"error", message},
        };
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(payload).c_str());
    } else {
        std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
    }
    return 1;
}

int runStatus(std::vector<std::string> arguments, bool json)
{
    if (!arguments.empty()) {
        return printError("authority status takes no arguments", json);
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to inspect authority status", json);
    }
    const auto store = CoreStore::open(selected->corePath());
    if (!store) {
        return printError(store.error().detail, json);
    }
    const auto status = store->authorityStatus();
    if (!status) {
        return printError(status.error().detail, json);
    }
    if (json) {
        const Json payload{
            {"ok", true},
            {"pending_recording_mbids", static_cast<int64_t>(status->pendingRecordingMbids)},
            {"resolved_same", static_cast<int64_t>(status->resolvedSame)},
            {"resolved_redirect", static_cast<int64_t>(status->resolvedRedirect)},
            {"resolved_not_found", static_cast<int64_t>(status->resolvedNotFound)},
            {"resolved_unavailable", static_cast<int64_t>(status->resolvedUnavailable)},
            {"fingerprinted_files", static_cast<int64_t>(status->fingerprintedFiles)},
            {"candidate_acoustid_links", static_cast<int64_t>(status->candidateAcoustIdLinks)},
        };
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(payload).c_str());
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

int runResolve(std::vector<std::string> arguments, bool json)
{
    std::vector<std::string> explicitKeys;
    bool pending = false;
    bool applyBindings = true;
    unsigned limit = 100;
    MusicBrainzConfig config;
    // A name that begins with a dash needs the joined form, --cache-dir=NAME.
    const auto hasValue = [&](std::size_t i) {
        return i + 1 < arguments.size() && !arguments[i + 1].empty() && !arguments[i + 1].starts_with('-');
    };

    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string &arg = arguments[i];
        if (arg == "--pending") {
            pending = true;
        } else if (arg == "--no-apply-bindings") {
            applyBindings = false;
        } else if (arg == "--mbid") {
            if (i + 1 >= arguments.size()) {
                return printError("--mbid requires a recording UUID or musicbrainz-recording:<uuid>", json);
            }
            const auto normalized = AuthorityClient::normalizeMusicBrainzRecordingKey(arguments[++i]);
            if (!normalized) {
                return printError("Invalid MusicBrainz recording identifier", json);
            }
            explicitKeys.push_back(*normalized);
        } else if (arg == "--base-url") {
            if (!hasValue(i)) {
                return printError("--base-url requires a URL", json);
            }
            config.baseUrl = arguments[++i];
        } else if (arg == "--cache-dir") {
            if (!hasValue(i)) {
                return printError("--cache-dir requires a directory path", json);
            }
            if (!config.cacheDir.empty()) {
                return printError("--cache-dir can be given only once", json);
            }
            config.cacheDir = arguments[++i];
        } else if (arg.starts_with("--cache-dir=")) {
            if (!config.cacheDir.empty()) {
                return printError("--cache-dir can be given only once", json);
            }
            config.cacheDir = arg.substr(std::string_view("--cache-dir=").size());
            if (config.cacheDir.empty()) {
                return printError("--cache-dir requires a directory path", json);
            }
        } else if (arg == "--min-interval-ms") {
            if (i + 1 >= arguments.size()) {
                return printError("--min-interval-ms requires a non-negative integer", json);
            }
            const auto &raw = arguments[++i];
            int value = -1;
            const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value, 10);
            if (ec != std::errc{} || ptr != raw.data() + raw.size() || value < 0) {
                return printError("Invalid --min-interval-ms value", json);
            }
            config.minIntervalMs = value;
        } else if (arg == "--limit") {
            if (i + 1 >= arguments.size()) {
                return printError("--limit requires a positive integer", json);
            }
            const auto &raw = arguments[++i];
            unsigned value = 0;
            const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value, 10);
            if (ec != std::errc{} || ptr != raw.data() + raw.size() || value == 0 || value > 10000) {
                return printError("Invalid --limit value", json);
            }
            limit = value;
        } else {
            return printError(std::format("Unknown authority resolve option: {}", arg), json);
        }
    }

    if (explicitKeys.empty() && !pending) {
        pending = true;
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to resolve authority records", json);
    }

    if (config.cacheDir.empty()) {
        config.cacheDir = (std::filesystem::path(AppPaths::cacheDir(generation.profile(), true)) / "authority").string();
    }

    std::vector<std::string> targets = explicitKeys;
    std::vector<std::string> enabledRoots;
    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printError(store.error().detail, json);
        }
        if (pending) {
            const auto queued = store->pendingAuthorityRecordingKeys(limit);
            if (!queued) {
                return printError(queued.error().detail, json);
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
    int countSame = 0;
    int countRedirect = 0;
    int countNotFound = 0;
    int countUnavailable = 0;
    int countFromCache = 0;
    int countFailed = 0;
    int bindingAdditions = 0;
    int bindingWithdrawals = 0;
    Json itemArray = Json::array();
    std::string coordinatorError;

    // Each reply is saved before the next request, so an interrupted run keeps
    // the records it has already looked up.
    // An interrupted run can leave a saved answer whose files are not linked
    // yet, so a pending run looks for such work even without a new answer.
    if (!targets.empty() || (pending && applyBindings)) {
        muzaiten::native::EventLoop loop;
        muzaiten::native::EventLoopScope loopScope(&loop);
        std::size_t nextIndex = 0;
        bool shouldApplyBindings = pending;
        int bindingPasses = 0;
        DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
            if (!opened) {
                // Without a lookup to save, linking waits for the next run.
                if (!targets.empty()) coordinatorError = opened.error().detail;
                owner.close([&] { loop.quit(); });
                return;
            }
            auto runBindingsStep = std::make_shared<std::function<void()>>();
            *runBindingsStep = [&, runBindingsStep]() {
                if (!applyBindings || !shouldApplyBindings || bindingPasses >= 16) {
                    const auto finished = std::move(*runBindingsStep);
                    owner.close([&] { loop.quit(); });
                    return;
                }
                ++bindingPasses;
                const auto store = CoreStore::open(selected->corePath());
                if (!store) {
                    const auto finished = std::move(*runBindingsStep);
                    owner.close([&] { loop.quit(); });
                    return;
                }
                const auto install = store->installation();
                const auto stamp = store->committedWriteStamp();
                if (!install || !stamp) {
                    const auto finished = std::move(*runBindingsStep);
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
                        const auto finished = std::move(*runBindingsStep);
                        owner.close([&] { loop.quit(); });
                    });
                if (!req) {
                    const auto finished = std::move(*runBindingsStep);
                    owner.close([&] { loop.quit(); });
                }
            };

            auto submitNext = std::make_shared<std::function<void()>>();
            *submitNext = [&, submitNext, runBindingsStep]() {
                while (nextIndex < targets.size()) {
                    const std::string &key = targets[nextIndex++];
                    const MusicBrainzResolution response = client.resolveMusicBrainzRecording(key, config);
                    AdmitAuthorityResolution cmd;
                    cmd.requested = response.requested.empty() ? key : response.requested;
                    cmd.outcome = response.outcome;
                    cmd.resolved = response.resolved;
                    cmd.metadata = response.metadata;
                    cmd.at = std::max<std::int64_t>(0, nowEpochMs());
                    const std::string requested = cmd.requested;
                    const bool fromCache = response.fromCache;
                    const int httpStatus = response.httpStatus;
                    const int retries = response.retries;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(cmd), std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, requested, fromCache, httpStatus, retries, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res || !res->authorityResolution) {
                                ++countFailed;
                                itemArray.push_back(Json{
                                    {"requested", requested},
                                    {"status", "failed"},
                                    {"error", res ? std::string("Missing authority resolution receipt") : res.error().detail},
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
                                itemArray.push_back(Json{
                                    {"requested", requested},
                                    {"outcome", out.outcome},
                                    {"requested_entity", out.requestedEntity},
                                    {"resolved_entity", out.resolvedEntity.value_or(std::string())},
                                    {"evidence", out.evidenceId},
                                    {"link", out.linkId.value_or(std::string())},
                                    {"redirect_link", out.redirectLinkId.value_or(std::string())},
                                    {"metadata_evidence", out.metadataEvidenceId.value_or(std::string())},
                                    {"from_cache", fromCache},
                                    {"http_status", httpStatus},
                                    {"retries", retries},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++countFailed;
                    itemArray.push_back(Json{
                        {"requested", requested},
                        {"status", "failed"},
                        {"error", req.error().detail},
                    });
                }
                auto nextStep = runBindingsStep;
                const auto finished = std::move(*submitNext);
                (*nextStep)();
            };
            (*submitNext)();
        });
        loop.run();
    }

    if (!coordinatorError.empty()) {
        return printError(coordinatorError, json);
    }

    const bool ok = countFailed == 0;
    const Json summary{
        {"ok", ok},
        {"requested_count", static_cast<int64_t>(targets.size())},
        {"same", countSame},
        {"redirect", countRedirect},
        {"not_found", countNotFound},
        {"unavailable", countUnavailable},
        {"from_cache", countFromCache},
        {"failed", countFailed},
        {"binding_additions", bindingAdditions},
        {"binding_withdrawals", bindingWithdrawals},
        {"results", std::move(itemArray)},
    };
    if (json) {
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(summary).c_str());
    } else {
        std::printf(
            "authority resolve: requested=%zu same=%d redirect=%d not_found=%d unavailable=%d "
            "cache_hits=%d failed=%d bindings_added=%d\n",
            targets.size(), countSame, countRedirect, countNotFound, countUnavailable,
            countFromCache, countFailed, bindingAdditions);
    }
    return ok ? 0 : 1;
}

int runLookupAcoustId(std::vector<std::string> arguments, bool json)
{
    std::optional<std::string> fileFilter;
    bool pending = false;
    unsigned limit = 100;
    AcoustIdConfig config;
    if (const char *envKey = std::getenv("MUZAITEN_ACOUSTID_API_KEY"); envKey != nullptr) {
        config.apiKey = muzaiten::native::trimUnicode(envKey);
    }

    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string &arg = arguments[i];
        if (arg == "--pending") {
            pending = true;
        } else if (arg == "--file") {
            if (i + 1 >= arguments.size()) {
                return printError("--file requires a file ID", json);
            }
            fileFilter = arguments[++i];
        } else if (arg == "--api-key") {
            if (i + 1 >= arguments.size()) {
                return printError("--api-key requires an AcoustID client key", json);
            }
            config.apiKey = muzaiten::native::trimUnicode(arguments[++i]);
        } else if (arg == "--base-url") {
            if (i + 1 >= arguments.size()) {
                return printError("--base-url requires a URL", json);
            }
            config.baseUrl = arguments[++i];
        } else if (arg == "--min-interval-ms") {
            if (i + 1 >= arguments.size()) {
                return printError("--min-interval-ms requires a non-negative integer", json);
            }
            const auto &raw = arguments[++i];
            int value = -1;
            const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value, 10);
            if (ec != std::errc{} || ptr != raw.data() + raw.size() || value < 0) {
                return printError("Invalid --min-interval-ms value", json);
            }
            config.minIntervalMs = value;
        } else if (arg == "--limit") {
            if (i + 1 >= arguments.size()) {
                return printError("--limit requires a positive integer", json);
            }
            const auto &raw = arguments[++i];
            unsigned value = 0;
            const auto [ptr, ec] = std::from_chars(raw.data(), raw.data() + raw.size(), value, 10);
            if (ec != std::errc{} || ptr != raw.data() + raw.size() || value == 0 || value > 1000) {
                return printError("Invalid --limit value", json);
            }
            limit = value;
        } else {
            return printError(std::format("Unknown authority lookup-acoustid option: {}", arg), json);
        }
    }

    if (config.apiKey.empty()) {
        return printError(
            "AcoustID lookup is opt-in and requires --api-key or MUZAITEN_ACOUSTID_API_KEY", json);
    }
    if (!fileFilter && !pending) {
        pending = true;
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to query AcoustID", json);
    }

    std::vector<CoreStore::IndexedChromaprint> entries;
    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printError(store.error().detail, json);
        }
        const auto listed = store->filesPendingAcoustIdLookup(
            fileFilter ? std::optional<std::string_view>(*fileFilter) : std::nullopt, limit);
        if (!listed) {
            return printError(listed.error().detail, json);
        }
        entries = std::move(*listed);
    }

    AuthorityClient client;
    Json itemArray = Json::array();
    int lookedUp = 0;
    int candidateLinksAdded = 0;
    int failed = 0;

    struct PendingCandidates {
        double bestScore = 0.0;
        AdmitAcoustIdCandidates command;
    };
    const auto lookUp = [&](const CoreStore::IndexedChromaprint &entry) -> std::optional<PendingCandidates> {
        ++lookedUp;
        const auto looked = client.lookupAcoustId(entry.fingerprint, entry.durationMs, entry.algorithm, config);
        if (!looked) {
            ++failed;
            itemArray.push_back(Json{
                {"file", entry.fileId},
                {"status", "failed"},
                {"error", looked.error()},
            });
            return std::nullopt;
        }
        if (looked->acoustIdTracks.empty() && looked->recordingMbids.empty()) {
            itemArray.push_back(Json{
                {"file", entry.fileId},
                {"status", "no-match"},
                {"best_score", looked->bestScore},
            });
            return std::nullopt;
        }
        AdmitAcoustIdCandidates cmd;
        cmd.file = entry.fileId;
        cmd.acoustIdTracks = looked->acoustIdTracks;
        cmd.recordingMbids = looked->recordingMbids;
        cmd.at = std::max<std::int64_t>(0, nowEpochMs());
        return PendingCandidates{looked->bestScore, std::move(cmd)};
    };

    // Each result is saved before the next lookup, as above.
    std::string coordinatorError;
    if (!entries.empty()) {
        muzaiten::native::EventLoop loop;
        muzaiten::native::EventLoopScope loopScope(&loop);
        std::size_t nextIndex = 0;
        DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
            if (!opened) {
                coordinatorError = opened.error().detail;
                owner.close([&] { loop.quit(); });
                return;
            }
            auto submitNext = std::make_shared<std::function<void()>>();
            *submitNext = [&, submitNext]() {
                while (nextIndex < entries.size()) {
                    const auto &entry = entries[nextIndex++];
                    auto item = lookUp(entry);
                    if (!item) continue;
                    const std::string fileId = entry.fileId;
                    const double bestScore = item->bestScore;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(item->command), std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, fileId, bestScore, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res) {
                                ++failed;
                                itemArray.push_back(Json{
                                    {"file", fileId},
                                    {"status", "failed"},
                                    {"error", res.error().detail},
                                });
                            } else {
                                candidateLinksAdded += static_cast<int>(res->revisions.size());
                                Json linkIds = Json::array();
                                for (const auto &id : res->revisions) {
                                    linkIds.push_back(id);
                                }
                                itemArray.push_back(Json{
                                    {"file", fileId},
                                    {"status", res->revisions.empty() ? "unchanged" : "candidates-added"},
                                    {"best_score", bestScore},
                                    {"candidate_links", std::move(linkIds)},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++failed;
                    itemArray.push_back(Json{
                        {"file", fileId},
                        {"status", "failed"},
                        {"error", req.error().detail},
                    });
                }
                const auto finished = std::move(*submitNext);
                owner.close([&] { loop.quit(); });
            };
            (*submitNext)();
        });
        loop.run();
    }

    if (!coordinatorError.empty()) {
        return printError(coordinatorError, json);
    }

    const bool ok = failed == 0;
    const Json summary{
        {"ok", ok},
        {"looked_up", lookedUp},
        {"candidate_links_added", candidateLinksAdded},
        {"failed", failed},
        {"results", std::move(itemArray)},
    };
    if (json) {
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(summary).c_str());
    } else {
        std::printf("authority lookup-acoustid: looked_up=%d candidate_links_added=%d failed=%d\n",
            lookedUp, candidateLinksAdded, failed);
    }
    return ok ? 0 : 1;
}

} // namespace

int runAuthorityCli(std::vector<std::string> arguments, bool json)
{
    if (arguments.empty()) {
        return printError(
            "Usage: muzaiten [--json] authority status|resolve|lookup-acoustid ...",
            json);
    }
    const std::string verb = takeFirst(arguments);
    if (verb == "status") {
        return runStatus(std::move(arguments), json);
    }
    if (verb == "resolve") {
        return runResolve(std::move(arguments), json);
    }
    if (verb == "lookup-acoustid") {
        return runLookupAcoustId(std::move(arguments), json);
    }
    return printError(std::format("Unknown authority subcommand: {}", verb), json);
}
