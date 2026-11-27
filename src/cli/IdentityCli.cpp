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
#include <optional>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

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

} // namespace

int runIdentityCli(QStringList arguments, bool json)
{
    if (arguments.isEmpty()) {
        return printError(
            QStringLiteral("Usage: muzaitenctl [--json] identity fingerprint [--all | --file ID | --path PATH] [--features-db PATH] [--force]"),
            json);
    }
    const QString verb = arguments.takeFirst();
    if (verb == QLatin1String("fingerprint")) {
        return runFingerprint(std::move(arguments), json);
    }
    return printError(QStringLiteral("Unknown identity subcommand: %1").arg(verb), json);
}
