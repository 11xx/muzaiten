#include "cli/CheckpointSurvivorCli.h"

#include "domain/CheckpointSurvivor.h"
#include "domain/CheckpointSurvivorJson.h"

#include <QByteArray>
#include <QFile>
#include <QJsonDocument>
#include <QString>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>

namespace {

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
namespace fs = std::filesystem;

volatile std::sig_atomic_t survivorInterrupted = 0;

void interruptSurvivor(int)
{
    survivorInterrupted = 1;
}

bool installSurvivorCancellation()
{
    survivorInterrupted = 0;
    struct sigaction action {};
    action.sa_handler = interruptSurvivor;
    sigemptyset(&action.sa_mask);
    if (::sigaction(SIGINT, &action, nullptr) != 0 || ::sigaction(SIGTERM, &action, nullptr) != 0)
        return false;
    sigset_t unblock;
    sigemptyset(&unblock);
    sigaddset(&unblock, SIGINT);
    sigaddset(&unblock, SIGTERM);
    return ::sigprocmask(SIG_UNBLOCK, &unblock, nullptr) == 0;
}

int cliFail(const QString &message, int code = 1)
{
    std::fprintf(stderr, "muzaitenctl: %s\n", qPrintable(message));
    return code;
}

int survivorError(const CoreError &error)
{
    if (error.code == CoreErrorCode::ResourceRefused)
        return cliFail(QStringLiteral("RESOURCE-REFUSED: %1").arg(QString::fromStdString(error.detail)), 3);
    if (error.code == CoreErrorCode::Busy)
        return cliFail(QString::fromStdString(error.detail), 4);
    if (error.code == CoreErrorCode::Cancelled)
        return cliFail(QString::fromStdString(error.detail), 130);
    return cliFail(QString::fromStdString(error.detail), 1);
}

std::optional<BundleRecoveryPoint> parseRecoveryChoice(const QString &generation, const QString &sha256)
{
    const auto encoded = sha256.toLatin1();
    const auto digest = QByteArray::fromHex(encoded);
    BundleRecoveryPoint wanted{generation.toStdString(), {}};
    if (digest.size() != static_cast<qsizetype>(wanted.digest.size()) || digest.toHex() != encoded)
        return std::nullopt;
    std::ranges::copy(digest, wanted.digest.begin());
    return wanted;
}

std::optional<std::size_t> parseNonNegativeCount(const QString &text)
{
    bool ok = false;
    const qulonglong value = text.toULongLong(&ok, 10);
    if (!ok || value > static_cast<qulonglong>(std::numeric_limits<std::size_t>::max())) return std::nullopt;
    return static_cast<std::size_t>(value);
}

} // namespace

int runCheckpointSurvivor(const QStringList &args, const fs::path &checkpointDir)
{
    if (args.size() < 8) {
        return cliFail(QStringLiteral(
            "Use checkpoint survivor with a checkpoint directory, lineage, exact tip choice and survivor database path"));
    }
    const auto point = parseRecoveryChoice(args[5], args[6]);
    if (!point) return cliFail(QStringLiteral("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits"));

    InspectSurvivor request;
    request.checkpointDirectory = checkpointDir;
    request.lineage = {args[2].toStdString(), args[3].toStdString(), args[4].toStdString()};
    request.point = *point;
    request.survivorFile = fs::path(QFile::encodeName(args[7]).constData());

    bool sawExpect = false;
    bool sawPrefix = false;
    bool sawMaxChanges = false;
    bool sawMaxPending = false;
    bool sawScratch = false;
    bool sawLease = false;

    for (qsizetype i = 8; i < args.size(); ++i) {
        const auto &option = args[i];
        if (option == QLatin1String("--accept-prefix")) {
            if (sawPrefix) return cliFail(QStringLiteral("Duplicate --accept-prefix option"));
            sawPrefix = true;
            request.acceptPrefix = true;
        } else if (option == QLatin1String("--expect")) {
            if (sawExpect || i + 1 >= args.size())
                return cliFail(QStringLiteral("Use --expect core or --expect history once"));
            sawExpect = true;
            const auto &store = args[++i];
            if (store == QLatin1String("core")) request.expectedStore = SurvivorStoreKind::Core;
            else if (store == QLatin1String("history")) request.expectedStore = SurvivorStoreKind::History;
            else return cliFail(QStringLiteral("Unknown --expect store; use core or history"));
        } else if (option == QLatin1String("--max-changes")) {
            if (sawMaxChanges || i + 1 >= args.size())
                return cliFail(QStringLiteral("Use --max-changes with a non-negative integer"));
            sawMaxChanges = true;
            const auto parsed = parseNonNegativeCount(args[++i]);
            if (!parsed) return cliFail(QStringLiteral("Use --max-changes with a non-negative integer"));
            request.maxReportedChanges = *parsed;
        } else if (option == QLatin1String("--max-pending")) {
            if (sawMaxPending || i + 1 >= args.size())
                return cliFail(QStringLiteral("Use --max-pending with a non-negative integer"));
            sawMaxPending = true;
            const auto parsed = parseNonNegativeCount(args[++i]);
            if (!parsed) return cliFail(QStringLiteral("Use --max-pending with a non-negative integer"));
            request.maxPendingPairEvents = *parsed;
        } else if (option == QLatin1String("--scratch")) {
            if (sawScratch || i + 1 >= args.size())
                return cliFail(QStringLiteral("Use --scratch with one private directory path"));
            sawScratch = true;
            request.scratchDirectory = fs::path(QFile::encodeName(args[++i]).constData());
        } else if (option == QLatin1String("--lease")) {
            if (sawLease || i + 1 >= args.size())
                return cliFail(QStringLiteral("Use --lease with one lock file path"));
            sawLease = true;
            request.leaseFile = fs::path(QFile::encodeName(args[++i]).constData());
        } else {
            return cliFail(QStringLiteral("Invalid checkpoint survivor option"));
        }
    }

    if (!installSurvivorCancellation())
        return cliFail(QStringLiteral("Cannot install checkpoint cancellation handler"));

    const auto stopped = [] { return survivorInterrupted != 0; };
    const auto result = inspectSurvivor(request, {}, stopped);
    if (!result) return survivorError(result.error());
    if (stopped()) return survivorError({CoreErrorCode::Cancelled, "Survivor inspection cancelled"});

    const auto output = checkpointSurvivorReportJson(*result);
    std::printf("%s\n", QJsonDocument(output).toJson(QJsonDocument::Compact).constData());
    return 0;
}
