#include "cli/IdentityCli.h"

#include "app/StoreGeneration.h"
#include "core/ScanReadWitness.h"
#include "domain/CoreStore.h"
#include "domain/DomainCommands.h"
#include "domain/DomainCoordinator.h"
#include "features/AudioFingerprint.h"
#include "musicdata/TypeId.h"

#include <QDateTime>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <cstdio>
#include <fcntl.h>
#include <linux/openat2.h>
#include <map>
#include <optional>
#include <set>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace {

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
        std::fprintf(stderr, "muzaitenctl: %s\n", qPrintable(message));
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
            const QString abs = QFileInfo(arguments[++i]).absoluteFilePath();
            pathFilter = QFile::encodeName(abs).toStdString();
        } else if (arg == QLatin1String("--features-db")) {
            if (i + 1 >= arguments.size()) {
                return printError(QStringLiteral("--features-db requires a database path"), json);
            }
            featuresPath = QFileInfo(arguments[++i]).absoluteFilePath();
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
                {QStringLiteral("path"), QFile::decodeName(candidate.nativePath.c_str())},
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
                {QStringLiteral("path"), QFile::decodeName(candidate.nativePath.c_str())},
                {QStringLiteral("status"), QStringLiteral("failed")},
                {QStringLiteral("error"), QStringLiteral("File is unavailable or uses a symbolic link")},
            });
            continue;
        }

        const QString qtPath = QFile::decodeName(candidate.nativePath.c_str());
        std::optional<ChromaprintResult> fp = readFromFeaturesStore(
            featuresPath, qtPath, witness->signature.mtimeSeconds, witness->signature.size);
        if (!fp) {
            const std::optional<std::uint64_t> knownDuration = candidate.durationMs > 0
                ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(candidate.durationMs))
                : std::nullopt;
            auto computed = decodeAndFingerprintFile(qtPath, knownDuration);
            if (!computed) {
                ++failed;
                itemResults.append(QJsonObject{
                    {QStringLiteral("file"), QString::fromStdString(candidate.fileId)},
                    {QStringLiteral("path"), qtPath},
                    {QStringLiteral("status"), QStringLiteral("failed")},
                    {QStringLiteral("error"), computed.error()},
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
        cmd.at = std::max<std::int64_t>(0, QDateTime::currentMSecsSinceEpoch());
        work.push_back(PendingSubmission{candidate, std::move(cmd), fp->fromFeaturesStore});
    }

    QString coordinatorError;
    if (!work.empty()) {
        QEventLoop loop;
        std::size_t nextIndex = 0;
        DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
            if (!opened) {
                coordinatorError = QString::fromStdString(opened.error().detail);
                owner.close([&] { loop.quit(); });
                return;
            }
            auto submitNext = std::make_shared<std::function<void()>>();
            *submitNext = [&, submitNext]() {
                if (nextIndex >= work.size()) {
                    owner.close([&] { loop.quit(); });
                    return;
                }
                const std::size_t current = nextIndex++;
                auto &entry = work[current];
                const auto fileId = QString::fromStdString(entry.candidate.fileId);
                const auto qtPath = QFile::decodeName(entry.candidate.nativePath.c_str());
                const bool fromFeatures = entry.fromFeatures;
                CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(entry.command), std::nullopt};
                const auto req = owner.submit(&loop, std::move(coreCmd),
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
                if (!req) {
                    ++failed;
                    itemResults.append(QJsonObject{
                        {QStringLiteral("file"), fileId},
                        {QStringLiteral("path"), qtPath},
                        {QStringLiteral("status"), QStringLiteral("failed")},
                        {QStringLiteral("error"), QString::fromStdString(req.error().detail)},
                    });
                    (*submitNext)();
                }
            };
            (*submitNext)();
        });
        loop.exec();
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
        const auto nowMs = std::max<std::int64_t>(0, QDateTime::currentMSecsSinceEpoch());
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
        QEventLoop loop;
        std::size_t nextIndex = 0;
        DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
            if (!opened) {
                coordinatorError = QString::fromStdString(opened.error().detail);
                owner.close([&] { loop.quit(); });
                return;
            }
            auto submitNext = std::make_shared<std::function<void()>>();
            *submitNext = [&, submitNext]() {
                if (nextIndex >= proposals.size()) {
                    owner.close([&] { loop.quit(); });
                    return;
                }
                const std::size_t current = nextIndex++;
                const auto &entry = proposals[current];
                const auto subjFile = QString::fromStdString(entry.cmd.subjectFile);
                const auto otherFile = QString::fromStdString(entry.cmd.otherFile);
                const auto score = entry.cmd.score;
                const auto overlapMs = entry.cmd.overlapMs;
                const auto offsetMs = entry.cmd.offsetMs;
                CoreCommand coreCmd{TypeId::mint("cmd").format(), entry.cmd, std::nullopt};
                const auto req = owner.submit(&loop, std::move(coreCmd),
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
                if (!req) {
                    ++failed;
                    matchArray.append(QJsonObject{
                        {QStringLiteral("subject_file"), subjFile},
                        {QStringLiteral("other_file"), otherFile},
                        {QStringLiteral("status"), QStringLiteral("failed")},
                        {QStringLiteral("error"), QString::fromStdString(req.error().detail)},
                    });
                    (*submitNext)();
                }
            };
            (*submitNext)();
        });
        loop.exec();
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
        return printError(QStringLiteral("Usage: muzaitenctl [--json] identity accept|reject|retract <REC_A> <REC_B>"), json);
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
    cmd.at = std::max<std::int64_t>(0, QDateTime::currentMSecsSinceEpoch());

    QEventLoop loop;
    QString error;
    std::string linkId;
    DomainCoordinator owner(*selected, DomainOpen::ExistingPair, [&](CoreResult<void> opened) {
        if (!opened) {
            error = QString::fromStdString(opened.error().detail);
            owner.close([&] { loop.quit(); });
            return;
        }
        CoreCommand coreCmd{TypeId::mint("cmd").format(), std::move(cmd), std::nullopt};
        const auto req = owner.submit(&loop, std::move(coreCmd), [&](CoreResult<CoreCommandOutcome> res) {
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
    loop.exec();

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

} // namespace

int runIdentityCli(QStringList arguments, bool json)
{
    if (arguments.isEmpty()) {
        return printError(
            QStringLiteral("Usage: muzaitenctl [--json] identity fingerprint|match|matches|accept|reject|retract ..."),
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
    return printError(QStringLiteral("Unknown identity subcommand: %1").arg(verb), json);
}
