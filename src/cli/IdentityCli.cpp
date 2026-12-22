#include "cli/IdentityCli.h"

#include "app/AppPaths.h"
#include "app/StoreGeneration.h"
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
#include "native/Sockets.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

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

std::string absoluteNormalizedPath(const QString &input)
{
    if (input.isEmpty()) return {};
    std::error_code ec;
    auto abs = std::filesystem::absolute(std::filesystem::path(input.toStdString()), ec).lexically_normal();
    std::string out = abs.string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

using namespace muzaiten::domain;
using namespace muzaiten::features;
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

int runFingerprint(QStringList arguments, bool json)
{
    std::optional<std::string> fileFilter;
    std::optional<std::string> pathFilter;
    QString featuresPath;
    bool all = false;
    bool force = false;

    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const QString &arg = arguments[i];
        if (arg == QLatin1String("--all")) {
            all = true;
        } else if (arg == QLatin1String("--force")) {
            force = true;
        } else if (arg == QLatin1String("--file")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--file requires a file ID"), json);
            }
            fileFilter = arguments[++i].toStdString();
        } else if (arg == QLatin1String("--path")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--path requires a filesystem path"), json);
            }
            pathFilter = absoluteNormalizedPath(arguments[++i]);
        } else if (arg == QLatin1String("--features-db")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--features-db requires a database path"), json);
            }
            featuresPath = QString::fromStdString(absoluteNormalizedPath(arguments[++i]));
        } else {
            return printError(QStringLiteral("Unknown identity fingerprint option: %1").arg(arg), json);
        }
    }

    const int selectors = static_cast<int>(all) + static_cast<int>(fileFilter.has_value())
        + static_cast<int>(pathFilter.has_value());
    if (selectors == 0) {
        all = true;
    } else if (selectors > 1) {
        return printError(QStringLiteral("Specify only one of --all, --file, or --path"), json);
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to fingerprint files"), json);
    }
    if (featuresPath.isEmpty()) {
        featuresPath = generation.features(false);
    }

    std::vector<CoreStore::LocalChromaprintCandidate> candidates;
    {
        const auto store = CoreStore::open(selected->corePath());
        if (!store) {
            return printError(QString::fromStdString(store.error().detail), json);
        }
        auto listed = store->localFilesForFingerprinting(
            fileFilter ? std::optional<std::string_view>(*fileFilter) : std::nullopt,
            pathFilter ? std::optional<std::string_view>(*pathFilter) : std::nullopt);
        if (!listed) {
            return printError(QString::fromStdString(listed.error().detail), json);
        }
        candidates = std::move(*listed);
    }

    QJsonArray itemResults;
    int processed = 0;
    int admitted = 0;
    int unchanged = 0;
    int importedFromFeatures = 0;
    int decoded = 0;
    int skipped = 0;
    int failed = 0;

    struct PendingSubmission {
        CoreStore::LocalChromaprintCandidate candidate;
        AdmitFileChromaprint command;
        bool fromFeatures = false;
    };
    std::vector<PendingSubmission> work;
    work.reserve(candidates.size());

    for (const auto &candidate : candidates) {
        if (candidate.hasChromaprint && !force) {
            ++skipped;
            itemResults.append(QJsonObject{
                {QStringLiteral("file"), QString::fromStdString(candidate.fileId)},
                {QStringLiteral("path"), QString::fromStdString(candidate.nativePath)},
                {QStringLiteral("status"), QStringLiteral("skipped")},
            });
            continue;
        }
        ++processed;
        const auto witness = readNoSymlinkWitness(candidate.nativePath);
        if (!witness) {
            ++failed;
            itemResults.append(QJsonObject{
                {QStringLiteral("file"), QString::fromStdString(candidate.fileId)},
                {QStringLiteral("path"), QString::fromStdString(candidate.nativePath)},
                {QStringLiteral("status"), QStringLiteral("failed")},
                {QStringLiteral("error"), QStringLiteral("File is unavailable or uses a symbolic link")},
            });
            continue;
        }

        const QString qtPath = QString::fromStdString(candidate.nativePath);
        std::optional<ChromaprintResult> fp = readFromFeaturesStore(
            featuresPath.toStdString(),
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
                itemResults.append(QJsonObject{
                    {QStringLiteral("file"), QString::fromStdString(candidate.fileId)},
                    {QStringLiteral("path"), qtPath},
                    {QStringLiteral("status"), QStringLiteral("failed")},
                    {QStringLiteral("error"), QString::fromStdString(computed.error())},
                });
                continue;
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
        work.push_back(PendingSubmission{candidate, std::move(cmd), fp->fromFeaturesStore});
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
                    auto &entry = work[current];
                    const auto fileId = QString::fromStdString(entry.candidate.fileId);
                    const auto qtPath = QString::fromStdString(entry.candidate.nativePath);
                    const bool fromFeatures = entry.fromFeatures;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(entry.command), std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, fileId, qtPath, fromFeatures, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res) {
                                ++failed;
                                itemResults.append(QJsonObject{
                                    {QStringLiteral("file"), fileId},
                                    {QStringLiteral("path"), qtPath},
                                    {QStringLiteral("status"), QStringLiteral("failed")},
                                    {QStringLiteral("error"), QString::fromStdString(res.error().detail)},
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
                                itemResults.append(QJsonObject{
                                    {QStringLiteral("file"), fileId},
                                    {QStringLiteral("path"), qtPath},
                                    {QStringLiteral("status"), res->changed ? QStringLiteral("admitted") : QStringLiteral("unchanged")},
                                    {QStringLiteral("source"), fromFeatures ? QStringLiteral("features_store") : QStringLiteral("decoded")},
                                    {QStringLiteral("evidence"), res->evidenceId ? QString::fromStdString(*res->evidenceId) : QString()},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++failed;
                    itemResults.append(QJsonObject{
                        {QStringLiteral("file"), fileId},
                        {QStringLiteral("path"), qtPath},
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
        {QStringLiteral("matched"), static_cast<qint64>(candidates.size())},
        {QStringLiteral("processed"), processed},
        {QStringLiteral("admitted"), admitted},
        {QStringLiteral("unchanged"), unchanged},
        {QStringLiteral("imported_from_features"), importedFromFeatures},
        {QStringLiteral("decoded"), decoded},
        {QStringLiteral("skipped"), skipped},
        {QStringLiteral("failed"), failed},
        {QStringLiteral("results"), itemResults},
    };
    if (json) {
        std::printf("%s\n", QJsonDocument(summary).toJson(QJsonDocument::Compact).constData());
    } else {
        std::printf("identity fingerprint: matched=%zu admitted=%d unchanged=%d skipped=%d failed=%d (features=%d decoded=%d)\n",
            candidates.size(), admitted, unchanged, skipped, failed, importedFromFeatures, decoded);
    }
    return ok ? 0 : 1;
}

int runMatch(QStringList arguments, bool json)
{
    std::optional<std::string> fileFilter;
    bool all = false;
    bool allowAutoLink = true;

    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const QString &arg = arguments[i];
        if (arg == QLatin1String("--all")) {
            all = true;
        } else if (arg == QLatin1String("--no-auto-link")) {
            allowAutoLink = false;
        } else if (arg == QLatin1String("--file")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--file requires a file ID"), json);
            }
            fileFilter = arguments[++i].toStdString();
        } else {
            return printError(QStringLiteral("Unknown identity match option: %1").arg(arg), json);
        }
    }
    if (all && fileFilter) {
        return printError(QStringLiteral("Specify only one of --all or --file"), json);
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to match audio fingerprints"), json);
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
            return printError(QString::fromStdString(store.error().detail), json);
        }
        auto indexed = store->indexedChromaprints(
            fileFilter ? std::optional<std::string_view>(*fileFilter) : std::nullopt);
        if (!indexed) {
            return printError(QString::fromStdString(indexed.error().detail), json);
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
                return printError(QString::fromStdString(peers.error().detail), json);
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
    QJsonArray matchArray;
    QString coordinatorError;

    if (!proposals.empty()) {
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
                while (nextIndex < proposals.size()) {
                    const std::size_t current = nextIndex++;
                    const auto &entry = proposals[current];
                    const auto subjFile = QString::fromStdString(entry.cmd.subjectFile);
                    const auto otherFile = QString::fromStdString(entry.cmd.otherFile);
                    const auto score = entry.cmd.score;
                    const auto overlapMs = entry.cmd.overlapMs;
                    const auto offsetMs = entry.cmd.offsetMs;
                    CoreCommand coreCmd{TypeId::mint("cmd").format(), entry.cmd, std::nullopt};
                    const auto req = owner.submit({}, std::move(coreCmd),
                        [&, subjFile, otherFile, score, overlapMs, offsetMs, submitNext](CoreResult<CoreCommandOutcome> res) {
                            if (!res || !res->audioMatch) {
                                ++failed;
                                matchArray.append(QJsonObject{
                                    {QStringLiteral("subject_file"), subjFile},
                                    {QStringLiteral("other_file"), otherFile},
                                    {QStringLiteral("status"), QStringLiteral("failed")},
                                    {QStringLiteral("error"), res ? QStringLiteral("Missing audio match receipt")
                                                                  : QString::fromStdString(res.error().detail)},
                                });
                            } else {
                                const auto &out = *res->audioMatch;
                                if (out.disposition == "auto-accepted") ++autoAccepted;
                                else if (out.disposition == "candidate") ++candidates;
                                else if (out.disposition == "already-unified") ++alreadyUnified;
                                else if (out.disposition == "blocked") ++blocked;
                                matchArray.append(QJsonObject{
                                    {QStringLiteral("subject_file"), subjFile},
                                    {QStringLiteral("other_file"), otherFile},
                                    {QStringLiteral("recording_from"), QString::fromStdString(out.recordingFrom)},
                                    {QStringLiteral("recording_to"), QString::fromStdString(out.recordingTo)},
                                    {QStringLiteral("evidence"), QString::fromStdString(out.evidenceId)},
                                    {QStringLiteral("link"), out.linkId ? QString::fromStdString(*out.linkId) : QString()},
                                    {QStringLiteral("disposition"), QString::fromStdString(out.disposition)},
                                    {QStringLiteral("score"), static_cast<qint64>(score)},
                                    {QStringLiteral("overlap_ms"), static_cast<qint64>(overlapMs)},
                                    {QStringLiteral("offset_ms"), static_cast<qint64>(offsetMs)},
                                });
                            }
                            (*submitNext)();
                        });
                    if (req) {
                        return;
                    }
                    ++failed;
                    matchArray.append(QJsonObject{
                        {QStringLiteral("subject_file"), subjFile},
                        {QStringLiteral("other_file"), otherFile},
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
        {QStringLiteral("pairs_evaluated"), pairsEvaluated},
        {QStringLiteral("matched_pairs"), static_cast<qint64>(proposals.size())},
        {QStringLiteral("auto_accepted"), autoAccepted},
        {QStringLiteral("candidates"), candidates},
        {QStringLiteral("already_unified"), alreadyUnified},
        {QStringLiteral("blocked"), blocked},
        {QStringLiteral("failed"), failed},
        {QStringLiteral("matches"), matchArray},
    };
    if (json) {
        std::printf("%s\n", QJsonDocument(summary).toJson(QJsonDocument::Compact).constData());
    } else {
        std::printf("identity match: evaluated=%d matched=%zu auto_accepted=%d candidates=%d already_unified=%d blocked=%d failed=%d\n",
            pairsEvaluated, proposals.size(), autoAccepted, candidates, alreadyUnified, blocked, failed);
    }
    return ok ? 0 : 1;
}

int runListMatches(QStringList arguments, bool json)
{
    std::optional<std::string> stateFilter;
    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const QString &arg = arguments[i];
        if (arg == QLatin1String("--state")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--state requires candidate, accepted, rejected, retracted, or all"), json);
            }
            stateFilter = arguments[++i].toStdString();
        } else {
            return printError(QStringLiteral("Unknown identity matches option: %1").arg(arg), json);
        }
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to inspect audio matches"), json);
    }
    const auto store = CoreStore::open(selected->corePath());
    if (!store) {
        return printError(QString::fromStdString(store.error().detail), json);
    }
    const auto links = store->audioMatchLinks(
        stateFilter ? std::optional<std::string_view>(*stateFilter) : std::nullopt);
    if (!links) {
        return printError(QString::fromStdString(links.error().detail), json);
    }
    QJsonArray array;
    for (const auto &item : *links) {
        array.append(QJsonObject{
            {QStringLiteral("recording_a"), QString::fromStdString(item.recordingA)},
            {QStringLiteral("recording_b"), QString::fromStdString(item.recordingB)},
            {QStringLiteral("file_a"), QString::fromStdString(item.fileA)},
            {QStringLiteral("file_b"), QString::fromStdString(item.fileB)},
            {QStringLiteral("link"), QString::fromStdString(item.linkId)},
            {QStringLiteral("evidence"), QString::fromStdString(item.evidenceId)},
            {QStringLiteral("state"), QString::fromStdString(item.state)},
            {QStringLiteral("rule"), QString::fromStdString(item.rule)},
            {QStringLiteral("score"), static_cast<qint64>(item.score)},
            {QStringLiteral("overlap_ms"), static_cast<qint64>(item.overlapMs)},
            {QStringLiteral("offset_ms"), static_cast<qint64>(item.offsetMs)},
        });
    }
    if (json) {
        const QJsonObject payload{{QStringLiteral("ok"), true}, {QStringLiteral("matches"), array}};
        std::printf("%s\n", QJsonDocument(payload).toJson(QJsonDocument::Compact).constData());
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

int runResolve(ResolveAudioMatch::Decision decision, QStringList arguments, bool json)
{
    if (arguments.size() != 2) {
        return printError(QStringLiteral("Usage: muzaiten [--json] identity accept|reject|retract <REC_A> <REC_B>"), json);
    }
    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to update audio match links"), json);
    }

    ResolveAudioMatch cmd;
    cmd.recordingA = arguments[0].toStdString();
    cmd.recordingB = arguments[1].toStdString();
    cmd.decision = decision;
    cmd.at = std::max<std::int64_t>(0, nowEpochMs());

    muzaiten::native::EventLoop loop;
    muzaiten::native::EventLoopScope loopScope(&loop);
    QString error;
    std::string linkId;
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        if (!opened) {
            error = QString::fromStdString(opened.error().detail);
            owner.close([&] { loop.quit(); });
            return;
        }
        CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(cmd), std::nullopt};
        const auto req = owner.submit({}, std::move(coreCmd), [&](CoreResult<CoreCommandOutcome> res) {
            if (!res) {
                error = QString::fromStdString(res.error().detail);
            } else if (!res->revisions.empty()) {
                linkId = res->revisions.front();
            }
            owner.close([&] { loop.quit(); });
        });
        if (!req) {
            error = QString::fromStdString(req.error().detail);
            owner.close([&] { loop.quit(); });
        }
    });
    loop.run();

    if (!error.isEmpty()) {
        return printError(error, json);
    }
    const char *stateName = decision == ResolveAudioMatch::Decision::Accept ? "accepted"
        : decision == ResolveAudioMatch::Decision::Reject ? "rejected" : "retracted";
    if (json) {
        const QJsonObject payload{
            {QStringLiteral("ok"), true},
            {QStringLiteral("state"), QString::fromLatin1(stateName)},
            {QStringLiteral("link"), QString::fromStdString(linkId)},
        };
        std::printf("%s\n", QJsonDocument(payload).toJson(QJsonDocument::Compact).constData());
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
    const QString message = QString::fromStdString(error.detail);
    if (json) {
        const QJsonObject payload{
            {QStringLiteral("ok"), false},
            {QStringLiteral("code"), QString::fromLatin1(coreErrorCodeName(error.code))},
            {QStringLiteral("error"), message},
        };
        std::printf("%s\n", QJsonDocument(payload).toJson(QJsonDocument::Compact).constData());
    } else {
        std::fprintf(stderr, "muzaiten: %s (%s)\n", qPrintable(message), coreErrorCodeName(error.code));
    }
    return exitCodeForCoreError(error.code);
}

std::vector<ExtensionConversionManifest> discoverConversionManifests(
    const AppPaths::Profile &profile, const QStringList &explicitPaths)
{
    QStringList dirs;
    if (!explicitPaths.isEmpty()) {
        for (const QString &entry : explicitPaths) {
            for (const QString &part : entry.split(QLatin1Char(':'), Qt::SkipEmptyParts)) {
                dirs.append(part);
            }
        }
    } else {
        const QString &root = profile.root;
        dirs.append(root.isEmpty()
            ? QString::fromStdString((std::filesystem::path(AppPaths::dataDir(profile, false).toStdString()) / "extensions").string())
            : QString::fromStdString((std::filesystem::path(root.toStdString()) / "data/extensions").string()));
        if (root.isEmpty()) {
            const QString system = qEnvironmentVariable("XDG_DATA_DIRS", QStringLiteral("/usr/local/share:/usr/share"));
            for (const auto &dir : system.split(QLatin1Char(':'), Qt::SkipEmptyParts)) {
                dirs.append(QString::fromStdString((std::filesystem::path(dir.toStdString()) / "muzaiten/extensions").string()));
            }
        }
        dirs.append(qEnvironmentVariable("MUZAITEN_EXTENSIONS_PATH").split(QLatin1Char(':'), Qt::SkipEmptyParts));
    }

    std::vector<ExtensionConversionManifest> result;
    const auto discovered = ExtensionManifestReader::discover(dirs);
    result.reserve(static_cast<std::size_t>(discovered.size()));
    for (const auto &manifest : discovered) {
        if (!manifest.valid) continue;
        ExtensionConversionManifest entry;
        entry.id = manifest.status.id.toStdString();
        for (const QString &svc : manifest.status.services) {
            entry.services.push_back(svc.toStdString());
        }
        for (const auto &si : manifest.status.serviceItems) {
            entry.serviceItems.push_back(ExtensionConversionServiceItem{
                si.subjectKind.toStdString(),
                si.service.toStdString(),
                si.item.toStdString(),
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
    const QString stateDir = AppPaths::stateDir(profile, false);
    if (stateDir.isEmpty()) return false;
    const QString sockPath = IpcSocket::serverPath(stateDir);
    std::error_code ec;
    const std::string encoded = sockPath.toStdString();
    if (encoded.empty() || !std::filesystem::exists(std::filesystem::path(encoded), ec)) return false;
    muzaiten::native::UnixClientSocket probe;
    if (probe.connect(encoded, 50)) {
        probe.close();
        return true;
    }
    return false;
}

int runConvertExtensionObservations(QStringList arguments, bool json)
{
    bool dryRunFlag = false;
    bool applyFlag = false;
    std::optional<std::string> confirmDigest;
    QStringList extensionsPaths;

    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const QString &arg = arguments[i];
        if (arg == QLatin1String("--dry-run")) {
            dryRunFlag = true;
        } else if (arg == QLatin1String("--apply")) {
            applyFlag = true;
        } else if (arg == QLatin1String("--confirm-digest")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--confirm-digest requires a 64-character lowercase SHA-256 hex digest"), json);
            }
            confirmDigest = arguments[++i].toStdString();
        } else if (arg == QLatin1String("--extensions-path")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--extensions-path requires a directory path"), json);
            }
            extensionsPaths.append(arguments[++i]);
        } else {
            return printError(QStringLiteral("Unknown convert-extension-observations option: %1").arg(arg), json);
        }
    }

    if (dryRunFlag && applyFlag) {
        return printError(QStringLiteral("Specify either --dry-run or --apply, not both"), json);
    }
    if (confirmDigest && !applyFlag) {
        return printError(QStringLiteral("--confirm-digest requires --apply"), json);
    }
    if (applyFlag) {
        if (!confirmDigest) {
            return printError(QStringLiteral("--apply requires --confirm-digest <sha256>"), json);
        }
        if (!isValidConversionDigest(*confirmDigest)) {
            return printError(QStringLiteral("--confirm-digest must be 64 lowercase hexadecimal characters"), json);
        }
    }

    const auto generation = StoreGeneration::process();
    const auto selected = generation.selectedHistory();
    if (!selected) {
        return printError(QStringLiteral("Select an isolated Core library to convert extension observations"), json);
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
            std::printf("%s\n", QJsonDocument(payload).toJson(QJsonDocument::Compact).constData());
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

    QJsonParseError parseError{};
    const auto parsed = QJsonDocument::fromJson(
        QByteArray::fromStdString(outcome->conversion->reportJson), &parseError);
    QJsonObject reportObj = (parseError.error == QJsonParseError::NoError && parsed.isObject())
        ? parsed.object()
        : QJsonObject{};
    const bool replayed = outcome->replayed;
    const bool changed = outcome->changed && !replayed;
    reportObj.insert(QStringLiteral("ok"), true);
    reportObj.insert(QStringLiteral("mode"), QStringLiteral("apply"));
    reportObj.insert(QStringLiteral("replayed"), replayed);
    reportObj.insert(QStringLiteral("changed"), changed);
    reportObj.insert(QStringLiteral("plan_digest"), QString::fromStdString(outcome->conversion->planDigest));
    reportObj.insert(QStringLiteral("frontier_before"), static_cast<qint64>(outcome->conversion->frontierBefore));
    reportObj.insert(QStringLiteral("frontier_after"), static_cast<qint64>(outcome->conversion->frontierAfter));
    reportObj.insert(QStringLiteral("planned_actions"), static_cast<qint64>(outcome->conversion->plannedActions));
    if (!reportObj.contains(QStringLiteral("report_truncated"))) {
        reportObj.insert(QStringLiteral("report_truncated"), false);
    }

    if (json) {
        std::printf("%s\n", QJsonDocument(reportObj).toJson(QJsonDocument::Compact).constData());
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

int runIdentityCli(QStringList arguments, bool json)
{
    if (arguments.isEmpty()) {
        return printError(
            QStringLiteral("Usage: muzaiten [--json] identity fingerprint|match|matches|accept|reject|retract|convert-extension-observations ..."),
            json);
    }
    const QString verb = arguments.takeFirst();
    if (verb == QLatin1String("fingerprint")) {
        return runFingerprint(std::move(arguments), json);
    }
    if (verb == QLatin1String("match")) {
        return runMatch(std::move(arguments), json);
    }
    if (verb == QLatin1String("matches")) {
        return runListMatches(std::move(arguments), json);
    }
    if (verb == QLatin1String("accept")) {
        return runResolve(ResolveAudioMatch::Decision::Accept, std::move(arguments), json);
    }
    if (verb == QLatin1String("reject")) {
        return runResolve(ResolveAudioMatch::Decision::Reject, std::move(arguments), json);
    }
    if (verb == QLatin1String("retract")) {
        return runResolve(ResolveAudioMatch::Decision::Retract, std::move(arguments), json);
    }
    if (verb == QLatin1String("convert-extension-observations")) {
        return runConvertExtensionObservations(std::move(arguments), json);
    }
    return printError(QStringLiteral("Unknown identity subcommand: %1").arg(verb), json);
}
