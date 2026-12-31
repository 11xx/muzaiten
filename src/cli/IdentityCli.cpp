#include "cli/IdentityCli.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "core/ScanReadWitness.h"
#include "domain/CoreSchema.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "domain/IdentityConversion.h"
#include "extensions/ExtensionManifest.h"
#include "features/AudioFingerprint.h"
#include "ipc/IpcSocket.h"
#include "musicdata/TypeId.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Sockets.h"

#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <linux/openat2.h>
#include <map>
#include <optional>
#include <set>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace {

std::int64_t nowEpochMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string absoluteNormalizedPath(const std::string &input)
{
    if (input.empty()) return {};
    std::error_code ec;
    auto abs = std::filesystem::absolute(std::filesystem::path(input), ec).lexically_normal();
    std::string out = abs.string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

using namespace muzaiten::domain;
using namespace muzaiten::features;
using namespace muzaiten::musicdata;
using muzaiten::native::Json;
namespace nj = muzaiten::native;

int printError(const std::string &message, bool json)
{
    if (json) {
        const Json payload{
            {"ok", false},
            {"error", message},
        };
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(payload).c_str());
    } else {
        std::fprintf(stderr, "muzaiten: %s\n", (message).c_str());
    }
    return 1;
}

std::optional<ScanReadWitness> readNoSymlinkWitness(const std::string &nativePath)
{
    const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
    const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, nativePath.c_str(), &how, sizeof how));
    if (fd < 0) {
        return std::nullopt;
    }
    struct stat info{};
    const auto witness = ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
    ::close(fd);
    return witness;
}

int runFingerprint(std::vector<std::string> arguments, bool json)
{
    std::optional<std::string> fileFilter;
    std::optional<std::string> pathFilter;
    std::string featuresPath;
    bool all = false;
    bool force = false;

    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string &arg = arguments[i];
        if (arg == "--all") {
            all = true;
        } else if (arg == "--force") {
            force = true;
        } else if (arg == "--file") {
            if (i + 1 >= arguments.size()) {
                return printError("--file requires a file ID", json);
            }
            fileFilter = arguments[++i];
        } else if (arg == "--path") {
            if (i + 1 >= arguments.size()) {
                return printError("--path requires a filesystem path", json);
            }
            pathFilter = absoluteNormalizedPath(arguments[++i]);
        } else if (arg == "--features-db") {
            if (i + 1 >= arguments.size()) {
                return printError("--features-db requires a database path", json);
            }
            featuresPath = absoluteNormalizedPath(arguments[++i]);
        } else {
            return printError(std::format("Unknown identity fingerprint option: {}", arg), json);
        }
    }

    const int selectors = static_cast<int>(all) + static_cast<int>(fileFilter.has_value())
        + static_cast<int>(pathFilter.has_value());
    if (selectors == 0) {
        all = true;
    } else if (selectors > 1) {
        return printError("Specify only one of --all, --file, or --path", json);
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to fingerprint files", json);
    }
    if (featuresPath.empty()) {
        featuresPath = generation.features(false);
    }

    std::vector<CoreStore::LocalChromaprintCandidate> candidates;
    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printError(store.error().detail, json);
        }
        auto listed = store->localFilesForFingerprinting(
            fileFilter ? std::optional<std::string_view>(*fileFilter) : std::nullopt,
            pathFilter ? std::optional<std::string_view>(*pathFilter) : std::nullopt);
        if (!listed) {
            return printError(listed.error().detail, json);
        }
        candidates = std::move(*listed);
    }

    Json itemResults = Json::array();
    int processed = 0;
    int admitted = 0;
    int unchanged = 0;
    int importedFromFeatures = 0;
    int decoded = 0;
    int skipped = 0;
    int failed = 0;

    std::vector<CoreStore::LocalChromaprintCandidate> work;
    work.reserve(candidates.size());
    for (const auto &candidate : candidates) {
        if (candidate.hasChromaprint && !force) {
            ++skipped;
            itemResults.push_back(Json{
                {"file", candidate.fileId},
                {"path", candidate.nativePath},
                {"status", "skipped"},
            });
            continue;
        }
        work.push_back(candidate);
    }

    struct PendingSubmission {
        AdmitFileChromaprint command;
        bool fromFeatures = false;
    };
    const auto prepare = [&](const CoreStore::LocalChromaprintCandidate &candidate) -> std::optional<PendingSubmission> {
        ++processed;
        const auto witness = readNoSymlinkWitness(candidate.nativePath);
        if (!witness) {
            ++failed;
            itemResults.push_back(Json{
                {"file", candidate.fileId},
                {"path", candidate.nativePath},
                {"status", "failed"},
                {"error", "File is unavailable or uses a symbolic link"},
            });
            return std::nullopt;
        }

        std::optional<ChromaprintResult> fp = readFromFeaturesStore(
            featuresPath,
            candidate.nativePath,
            witness->signature.mtimeSeconds,
            witness->signature.size);
        if (!fp) {
            const std::optional<std::uint64_t> knownDuration = candidate.durationMs > 0
                ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(candidate.durationMs))
                : std::nullopt;
            auto computed = decodeAndFingerprintFile(candidate.nativePath, knownDuration);
            if (!computed) {
                ++failed;
                itemResults.push_back(Json{
                    {"file", candidate.fileId},
                    {"path", candidate.nativePath},
                    {"status", "failed"},
                    {"error", computed.error()},
                });
                return std::nullopt;
            }
            fp = std::move(*computed);
        }

        AdmitFileChromaprint cmd;
        cmd.file = candidate.fileId;
        cmd.witness = *witness;
        cmd.algorithm = fp->algorithm;
        cmd.durationMs = fp->durationMs;
        cmd.fingerprint = std::move(fp->rawFingerprint);
        cmd.at = std::max<std::int64_t>(0, nowEpochMs());
        return PendingSubmission{std::move(cmd), fp->fromFeaturesStore};
    };

    // Each fingerprint is saved before the next file is decoded, so an
    // interrupted run over a large library keeps what it finished.
    std::string coordinatorError;
    if (!work.empty()) {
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
                while (nextIndex < work.size()) {
                    const std::size_t current = nextIndex++;
                    auto entry = prepare(work[current]);
                    if (!entry) continue;
                    const std::string fileId = work[current].fileId;
                    const std::string nativePath = work[current].nativePath;
                    const bool fromFeatures = entry->fromFeatures;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(entry->command), std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, fileId, nativePath, fromFeatures, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res) {
                                ++failed;
                                itemResults.push_back(Json{
                                    {"file", fileId},
                                    {"path", nativePath},
                                    {"status", "failed"},
                                    {"error", res.error().detail},
                                });
                            } else {
                                if (res->changed) {
                                    ++admitted;
                                } else {
                                    ++unchanged;
                                }
                                if (fromFeatures) {
                                    ++importedFromFeatures;
                                } else {
                                    ++decoded;
                                }
                                itemResults.push_back(Json{
                                    {"file", fileId},
                                    {"path", nativePath},
                                    {"status", res->changed ? "admitted" : "unchanged"},
                                    {"source", fromFeatures ? "features_store" : "decoded"},
                                    {"evidence", res->evidenceId ? *res->evidenceId : std::string{}},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++failed;
                    itemResults.push_back(Json{
                        {"file", fileId},
                        {"path", nativePath},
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
        {"matched", static_cast<int64_t>(candidates.size())},
        {"processed", processed},
        {"admitted", admitted},
        {"unchanged", unchanged},
        {"imported_from_features", importedFromFeatures},
        {"decoded", decoded},
        {"skipped", skipped},
        {"failed", failed},
        {"results", std::move(itemResults)},
    };
    if (json) {
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(summary).c_str());
    } else {
        std::printf("identity fingerprint: matched=%zu admitted=%d unchanged=%d skipped=%d failed=%d (features=%d decoded=%d)\n",
            candidates.size(), admitted, unchanged, skipped, failed, importedFromFeatures, decoded);
    }
    return ok ? 0 : 1;
}

int runMatch(std::vector<std::string> arguments, bool json)
{
    std::optional<std::string> fileFilter;
    bool all = false;
    bool allowAutoLink = true;

    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string &arg = arguments[i];
        if (arg == "--all") {
            all = true;
        } else if (arg == "--no-auto-link") {
            allowAutoLink = false;
        } else if (arg == "--file") {
            if (i + 1 >= arguments.size()) {
                return printError("--file requires a file ID", json);
            }
            fileFilter = arguments[++i];
        } else {
            return printError(std::format("Unknown identity match option: {}", arg), json);
        }
    }
    if (all && fileFilter) {
        return printError("Specify only one of --all or --file", json);
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to match audio fingerprints", json);
    }

    struct MatchProposal {
        AdmitAudioMatch cmd;
        double ber = 1.0;
    };
    std::vector<MatchProposal> proposals;
    int pairsEvaluated = 0;

    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printError(store.error().detail, json);
        }
        auto indexed = store->indexedChromaprints(
            fileFilter ? std::optional<std::string_view>(*fileFilter) : std::nullopt);
        if (!indexed) {
            return printError(indexed.error().detail, json);
        }

        std::map<std::string, std::vector<std::uint32_t>> unpackedCache;
        const auto unpacked = [&](const CoreStore::IndexedChromaprint &entry) -> const std::vector<std::uint32_t> & {
            auto [it, inserted] = unpackedCache.try_emplace(entry.fileId);
            if (inserted) {
                it->second = unpackRawFingerprint(entry.fingerprint);
            }
            return it->second;
        };

        std::set<std::pair<std::string, std::string>> seenPairs;
        const auto nowMs = std::max<std::int64_t>(0, nowEpochMs());
        for (const auto &source : *indexed) {
            auto peers = store->chromaprintLshCandidates(source.fileId, 64);
            if (!peers) {
                return printError(peers.error().detail, json);
            }
            for (const auto &peer : *peers) {
                if (source.fileId == peer.fileId) continue;
                const auto ordered = source.fileId < peer.fileId
                    ? std::pair{source.fileId, peer.fileId}
                    : std::pair{peer.fileId, source.fileId};
                if (!seenPairs.insert(ordered).second) continue;
                ++pairsEvaluated;

                const auto &subject = source.fileId < peer.fileId ? source : peer;
                const auto &other = source.fileId < peer.fileId ? peer : source;
                const auto alignment = alignFingerprints(unpacked(subject), unpacked(other), 16);
                if (alignment.score < 8500 || alignment.overlapMs < 3000) continue;

                AdmitAudioMatch cmd;
                cmd.subjectFile = subject.fileId;
                cmd.otherFile = other.fileId;
                cmd.subjectFingerprintEvidence = subject.evidenceId;
                cmd.otherFingerprintEvidence = other.evidenceId;
                cmd.method = std::string(chromaprintBerMethod);
                cmd.score = alignment.score;
                cmd.overlapMs = alignment.overlapMs;
                cmd.offsetMs = alignment.offsetMs;
                cmd.allowAutoLink = allowAutoLink;
                cmd.at = nowMs;
                proposals.push_back(MatchProposal{std::move(cmd), alignment.bitErrorRate});
            }
        }
    }

    int autoAccepted = 0;
    int candidates = 0;
    int alreadyUnified = 0;
    int blocked = 0;
    int failed = 0;
    Json matchArray = Json::array();
    std::string coordinatorError;

    if (!proposals.empty()) {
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
                while (nextIndex < proposals.size()) {
                    const std::size_t current = nextIndex++;
                    const auto &entry = proposals[current];
                    const std::string subjFile = entry.cmd.subjectFile;
                    const std::string otherFile = entry.cmd.otherFile;
                    const auto score = entry.cmd.score;
                    const auto overlapMs = entry.cmd.overlapMs;
                    const auto offsetMs = entry.cmd.offsetMs;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), entry.cmd, std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, subjFile, otherFile, score, overlapMs, offsetMs, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res || !res->audioMatch) {
                                ++failed;
                                matchArray.push_back(Json{
                                    {"subject_file", subjFile},
                                    {"other_file", otherFile},
                                    {"status", "failed"},
                                    {"error", res ? std::string("Missing audio match receipt") : res.error().detail},
                                });
                            } else {
                                const auto &out = *res->audioMatch;
                                if (out.disposition == "auto-accepted") ++autoAccepted;
                                else if (out.disposition == "candidate") ++candidates;
                                else if (out.disposition == "already-unified") ++alreadyUnified;
                                else if (out.disposition == "blocked") ++blocked;
                                matchArray.push_back(Json{
                                    {"subject_file", subjFile},
                                    {"other_file", otherFile},
                                    {"recording_from", out.recordingFrom},
                                    {"recording_to", out.recordingTo},
                                    {"evidence", out.evidenceId},
                                    {"link", out.linkId ? *out.linkId : std::string{}},
                                    {"disposition", out.disposition},
                                    {"score", static_cast<int64_t>(score)},
                                    {"overlap_ms", static_cast<int64_t>(overlapMs)},
                                    {"offset_ms", static_cast<int64_t>(offsetMs)},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++failed;
                    matchArray.push_back(Json{
                        {"subject_file", subjFile},
                        {"other_file", otherFile},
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
        {"pairs_evaluated", pairsEvaluated},
        {"matched_pairs", static_cast<int64_t>(proposals.size())},
        {"auto_accepted", autoAccepted},
        {"candidates", candidates},
        {"already_unified", alreadyUnified},
        {"blocked", blocked},
        {"failed", failed},
        {"matches", std::move(matchArray)},
    };
    if (json) {
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(summary).c_str());
    } else {
        std::printf("identity match: evaluated=%d matched=%zu auto_accepted=%d candidates=%d already_unified=%d blocked=%d failed=%d\n",
            pairsEvaluated, proposals.size(), autoAccepted, candidates, alreadyUnified, blocked, failed);
    }
    return ok ? 0 : 1;
}

int runListMatches(std::vector<std::string> arguments, bool json)
{
    std::optional<std::string> stateFilter;
    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string &arg = arguments[i];
        if (arg == "--state") {
            static constexpr std::array<std::string_view, 5> states{
                "candidate", "accepted", "rejected", "retracted", "all"};
            if (i + 1 >= arguments.size() || !std::ranges::contains(states, arguments[i + 1])) {
                return printError("--state requires candidate, accepted, rejected, retracted, or all", json);
            }
            stateFilter = arguments[++i];
        } else {
            return printError(std::format("Unknown identity matches option: {}", arg), json);
        }
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to inspect audio matches", json);
    }
    const auto store = CoreStore::open(selected->corePath());
    if (!store) {
        return printError(store.error().detail, json);
    }
    const auto links = store->audioMatchLinks(
        stateFilter ? std::optional<std::string_view>(*stateFilter) : std::nullopt);
    if (!links) {
        return printError(links.error().detail, json);
    }
    Json array = Json::array();
    for (const auto &item : *links) {
        array.push_back(Json{
            {"recording_a", item.recordingA},
            {"recording_b", item.recordingB},
            {"file_a", item.fileA},
            {"file_b", item.fileB},
            {"link", item.linkId},
            {"evidence", item.evidenceId},
            {"state", item.state},
            {"rule", item.rule},
            {"score", static_cast<int64_t>(item.score)},
            {"overlap_ms", static_cast<int64_t>(item.overlapMs)},
            {"offset_ms", static_cast<int64_t>(item.offsetMs)},
        });
    }
    if (json) {
        const Json payload{{"ok", true}, {"matches", std::move(array)}};
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(payload).c_str());
    } else {
        for (const auto &item : *links) {
            std::printf("%s\t%s\t%s\tscore=%u\toverlap_ms=%llu\toffset_ms=%lld\t%s\n",
                item.state.c_str(), item.recordingA.c_str(), item.recordingB.c_str(),
                item.score, static_cast<unsigned long long>(item.overlapMs),
                static_cast<long long>(item.offsetMs), item.linkId.c_str());
        }
        if (links->empty()) {
            std::printf("No audio match links found\n");
        }
    }
    return 0;
}

int runResolve(ResolveAudioMatch::Decision decision, std::vector<std::string> arguments, bool json)
{
    if (arguments.size() != 2) {
        return printError("Usage: muzaiten [--json] identity accept|reject|retract <REC_A> <REC_B>", json);
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to update audio match links", json);
    }

    ResolveAudioMatch cmd;
    cmd.recordingA = arguments[0];
    cmd.recordingB = arguments[1];
    cmd.decision = decision;
    cmd.at = std::max<std::int64_t>(0, nowEpochMs());

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    std::string error;
    std::string linkId;
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        if (!opened) {
            error = opened.error().detail;
            owner.close([&] { loop.quit(); });
            return;
        }
        CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(cmd), std::nullopt};
        const auto req = owner.submit({}, std::move(coreCmd), [&](CoreResult<CoreCommandOutcome> res) {
            if (!res) {
                error = res.error().detail;
            } else if (!res->revisions.empty()) {
                linkId = res->revisions.front();
            }
            owner.close([&] { loop.quit(); });
        });
        if (!req) {
            error = req.error().detail;
            owner.close([&] { loop.quit(); });
        }
    });
    loop.run();

    if (!error.empty()) {
        return printError(error, json);
    }
    const char *stateName = decision == ResolveAudioMatch::Decision::Accept ? "accepted"
        : decision == ResolveAudioMatch::Decision::Reject ? "rejected" : "retracted";
    if (json) {
        const Json payload{
            {"ok", true},
            {"state", stateName},
            {"link", linkId},
        };
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(payload).c_str());
    } else {
        std::printf("identity %s: %s\n", stateName, linkId.c_str());
    }
    return 0;
}

const char *coreErrorCodeName(CoreErrorCode code)
{
    switch (code) {
    case CoreErrorCode::Unopened: return "Unopened";
    case CoreErrorCode::UnsafePath: return "UnsafePath";
    case CoreErrorCode::Busy: return "Busy";
    case CoreErrorCode::WrongApplication: return "WrongApplication";
    case CoreErrorCode::UnknownSchema: return "UnknownSchema";
    case CoreErrorCode::Rejected: return "Rejected";
    case CoreErrorCode::Cancelled: return "Cancelled";
    case CoreErrorCode::Storage: return "Storage";
    case CoreErrorCode::MigrationRequired: return "MigrationRequired";
    case CoreErrorCode::StaleRevision: return "StaleRevision";
    case CoreErrorCode::WrongOwner: return "WrongOwner";
    case CoreErrorCode::Unheld: return "Unheld";
    case CoreErrorCode::ResourceRefused: return "ResourceRefused";
    case CoreErrorCode::Unrouted: return "Unrouted";
    case CoreErrorCode::RecoveryRequired: return "RecoveryRequired";
    case CoreErrorCode::InvalidAncestry: return "InvalidAncestry";
    }
    return "Storage";
}

int exitCodeForCoreError(CoreErrorCode code)
{
    switch (code) {
    case CoreErrorCode::Busy:
    case CoreErrorCode::StaleRevision:
    case CoreErrorCode::MigrationRequired:
        return 2;
    default:
        return 1;
    }
}

int printCoreError(const CoreError &error, bool json)
{
    const std::string message = error.detail;
    if (json) {
        const Json payload{
            {"ok", false},
            {"code", coreErrorCodeName(error.code)},
            {"error", error.detail},
        };
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(payload).c_str());
    } else {
        std::fprintf(stderr, "muzaiten: %s (%s)\n", (message).c_str(), coreErrorCodeName(error.code));
    }
    return exitCodeForCoreError(error.code);
}

std::vector<ExtensionConversionManifest> discoverConversionManifests(
    const AppPaths::Profile &profile, const std::vector<std::string> &explicitPaths)
{
    std::vector<std::string> dirs;
    if (!explicitPaths.empty()) {
        for (const std::string &entry : explicitPaths) {
            for (const std::string_view part : muzaiten::native::split(entry, ':', false)) {
                dirs.emplace_back(part);
            }
        }
    } else {
        const std::string root = profile.root;
        dirs.push_back(root.empty()
            ? (std::filesystem::path(AppPaths::dataDir(profile, false)) / "extensions").string()
            : (std::filesystem::path(root) / "data/extensions").string());
        if (root.empty()) {
            const char *xdg = std::getenv("XDG_DATA_DIRS");
            const std::string system = (xdg != nullptr && xdg[0] != '\0') ? std::string(xdg) : std::string("/usr/local/share:/usr/share");
            for (const auto &dir : muzaiten::native::split(system, ':', false)) {
                dirs.push_back((std::filesystem::path(dir) / "muzaiten/extensions").string());
            }
        }
        if (const char *extPath = std::getenv("MUZAITEN_EXTENSIONS_PATH"); extPath != nullptr && extPath[0] != '\0') {
            for (const auto &dir : muzaiten::native::split(extPath, ':', false)) {
                dirs.emplace_back(dir);
            }
        }
    }

    std::vector<ExtensionConversionManifest> result;
    const auto discovered = ExtensionManifestReader::discover(dirs);
    result.reserve(static_cast<std::size_t>(discovered.size()));
    for (const auto &manifest : discovered) {
        if (!manifest.valid) continue;
        ExtensionConversionManifest entry;
        entry.id = manifest.status.id;
        for (const std::string &svc : manifest.status.services) {
            entry.services.push_back(svc);
        }
        for (const auto &si : manifest.status.serviceItems) {
            entry.serviceItems.push_back(ExtensionConversionServiceItem{
                si.subjectKind,
                si.service,
                si.item,
                si.playable,
            });
        }
        result.push_back(std::move(entry));
    }
    return result;
}

bool detectLiveInstanceReadOnly(const AppPaths::Profile &profile, const CorePath &corePath)
{
    if (CoreStore::isGenerationLocked(corePath)) return true;
    const std::string stateDir = AppPaths::stateDir(profile, false);
    if (stateDir.empty()) return false;
    const std::string encoded = IpcSocket::serverPath(stateDir);
    std::error_code ec;
    if (encoded.empty() || !std::filesystem::exists(std::filesystem::path(encoded), ec)) return false;
    muzaiten::native::UnixClientSocket probe;
    if (probe.connect(encoded, 50)) {
        probe.close();
        return true;
    }
    return false;
}

int runConvertExtensionObservations(std::vector<std::string> arguments, bool json)
{
    bool dryRunFlag = false;
    bool applyFlag = false;
    std::optional<std::string> confirmDigest;
    std::vector<std::string> extensionsPaths;

    for (std::size_t i = 0; i < arguments.size(); ++i) {
        const std::string &arg = arguments[i];
        if (arg == "--dry-run") {
            dryRunFlag = true;
        } else if (arg == "--apply") {
            applyFlag = true;
        } else if (arg == "--confirm-digest") {
            if (i + 1 >= arguments.size()) {
                return printError("--confirm-digest requires a 64-character lowercase SHA-256 hex digest", json);
            }
            confirmDigest = arguments[++i];
        } else if (arg == "--extensions-path") {
            if (i + 1 >= arguments.size()) {
                return printError("--extensions-path requires a directory path", json);
            }
            extensionsPaths.push_back(arguments[++i]);
        } else {
            return printError(std::format("Unknown convert-extension-observations option: {}", arg), json);
        }
    }

    if (dryRunFlag && applyFlag) {
        return printError("Specify either --dry-run or --apply, not both", json);
    }
    if (confirmDigest && !applyFlag) {
        return printError("--confirm-digest requires --apply", json);
    }
    if (applyFlag) {
        if (!confirmDigest) {
            return printError("--apply requires --confirm-digest <sha256>", json);
        }
        if (!isValidConversionDigest(*confirmDigest)) {
            return printError("--confirm-digest must be 64 lowercase hexadecimal characters", json);
        }
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError("Select an isolated Core library to convert extension observations", json);
    }
    const auto manifests = discoverConversionManifests(selected->corePath().profilePaths(), extensionsPaths);

    if (!applyFlag) {
        const bool liveInstance = detectLiveInstanceReadOnly(
            selected->corePath().profilePaths(), selected->corePath());
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printCoreError(store.error(), json);
        }
        const auto report = store->planExtensionObservationConversion(manifests, liveInstance);
        if (!report) {
            return printCoreError(report.error(), json);
        }
        if (json) {
            const auto payload = extensionConversionReportJson(*report);
            std::printf("%s\n", muzaiten::native::dumpJsonSafe(payload).c_str());
        } else {
            const auto table = formatExtensionConversionTable(*report);
            std::fputs(table.c_str(), stdout);
        }
        return 0;
    }

    // Refuse immediately when a live writer holds the generation lease.
    if (CoreStore::isGenerationLocked(selected->corePath())) {
        return printCoreError(
            CoreError{CoreErrorCode::Busy, "Cannot convert while a live instance holds the generation lease"},
            json);
    }

    // Pre-flight schema check read-only so DomainCoordinator never auto-upgrades an older store.
    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printCoreError(store.error(), json);
        }
        const auto version = store->storeSchemaVersion();
        if (!version) {
            return printCoreError(version.error(), json);
        }
        if (*version < detail::observationRetirementSchemaVersion) {
            return printCoreError(
                CoreError{CoreErrorCode::MigrationRequired,
                    "Extension observation conversion requires Core schema v"
                    + std::to_string(detail::observationRetirementSchemaVersion)
                    + " (found v" + std::to_string(*version) + ")"},
                json);
        }
    }

    ConvertExtensionObservations cmd;
    cmd.confirmDigest = *confirmDigest;
    cmd.manifests = manifests;
    cmd.at = std::max<std::int64_t>(0, nowEpochMs());
    const std::string commandId = std::string(identityConversionSentinelPrefix) + *confirmDigest;

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    std::optional<CoreError> error;
    std::optional<CoreCommandOutcome> outcome;
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        if (!opened) {
            error = opened.error();
            owner.close([&] { loop.quit(); });
            return;
        }
        CoreCommand coreCmd{commandId, std::move(cmd), std::nullopt};
        const auto req = owner.submit({}, std::move(coreCmd), [&](CoreResult<CoreCommandOutcome> res) {
            if (!res) {
                error = res.error();
            } else {
                outcome = std::move(*res);
            }
            owner.close([&] { loop.quit(); });
        });
        if (!req) {
            error = req.error();
            owner.close([&] { loop.quit(); });
        }
    });
    loop.run();

    if (error) {
        return printCoreError(*error, json);
    }
    if (!outcome || !outcome->conversion) {
        return printCoreError(CoreError{CoreErrorCode::Storage, "Missing extension observation conversion receipt"}, json);
    }

    const auto parsed = muzaiten::native::parseJson(outcome->conversion->reportJson);
    Json reportObj = (parsed && parsed->is_object())
        ? *parsed
        : Json::object();
    const bool replayed = outcome->replayed;
    const bool changed = outcome->changed && !replayed;
    reportObj["ok"] = true;
    reportObj["mode"] = "apply";
    reportObj["replayed"] = replayed;
    reportObj["changed"] = changed;
    reportObj["plan_digest"] = outcome->conversion->planDigest;
    reportObj["frontier_before"] = static_cast<int64_t>(outcome->conversion->frontierBefore);
    reportObj["frontier_after"] = static_cast<int64_t>(outcome->conversion->frontierAfter);
    reportObj["planned_actions"] = static_cast<int64_t>(outcome->conversion->plannedActions);
    if (!reportObj.contains("report_truncated")) {
        reportObj["report_truncated"] = false;
    }

    if (json) {
        std::printf("%s\n", muzaiten::native::dumpJsonSafe(reportObj).c_str());
    } else {
        std::printf("identity convert-extension-observations (apply): changed=%s replayed=%s frontier=%llu->%llu planned_actions=%llu plan_digest=%s\n",
            changed ? "true" : "false",
            replayed ? "true" : "false",
            static_cast<unsigned long long>(outcome->conversion->frontierBefore),
            static_cast<unsigned long long>(outcome->conversion->frontierAfter),
            static_cast<unsigned long long>(outcome->conversion->plannedActions),
            outcome->conversion->planDigest.c_str());
    }
    return 0;
}

} // namespace

int runIdentityCli(std::vector<std::string> arguments, bool json)
{
    if (arguments.empty()) {
        return printError(
            "Usage: muzaiten [--json] identity fingerprint|match|matches|accept|reject|retract|convert-extension-observations ...",
            json);
    }
    const std::string verb = std::move(arguments.front());
    arguments.erase(arguments.begin());
    if (verb == "fingerprint") {
        return runFingerprint(std::move(arguments), json);
    }
    if (verb == "match") {
        return runMatch(std::move(arguments), json);
    }
    if (verb == "matches") {
        return runListMatches(std::move(arguments), json);
    }
    if (verb == "accept") {
        return runResolve(ResolveAudioMatch::Decision::Accept, std::move(arguments), json);
    }
    if (verb == "reject") {
        return runResolve(ResolveAudioMatch::Decision::Reject, std::move(arguments), json);
    }
    if (verb == "retract") {
        return runResolve(ResolveAudioMatch::Decision::Retract, std::move(arguments), json);
    }
    if (verb == "convert-extension-observations") {
        return runConvertExtensionObservations(std::move(arguments), json);
    }
    return printError(std::format("Unknown identity subcommand: {}", verb), json);
}
