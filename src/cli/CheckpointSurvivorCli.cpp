#include "cli/CheckpointSurvivorCli.h"

#include "domain/CheckpointSurvivor.h"
#include "domain/CheckpointSurvivorJson.h"
#include "native/Crypto.h"
#include "native/Json.h"

#include <algorithm>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <format>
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

bool jsonErrors = false;

int cliFail(const std::string &message, int code = 1)
{
    if (jsonErrors) {
        const muzaiten::native::Json payload{{"ok", false}, {"error", message}};
        std::puts(muzaiten::native::dumpJsonSafe(payload).c_str());
        return code;
    }
    std::fprintf(stderr, "muzaiten: %s\n", message.c_str());
    return code;
}

int survivorError(const CoreError &error)
{
    if (error.code == CoreErrorCode::ResourceRefused)
        return cliFail(std::format("RESOURCE-REFUSED: {}", error.detail), 3);
    if (error.code == CoreErrorCode::Busy)
        return cliFail(error.detail, 4);
    if (error.code == CoreErrorCode::Cancelled)
        return cliFail(error.detail, 130);
    return cliFail(error.detail, 1);
}

std::optional<BundleRecoveryPoint> parseRecoveryChoice(const std::string &generation, const std::string &sha256)
{
    const auto digest = muzaiten::native::fromHex(sha256);
    BundleRecoveryPoint wanted{generation, {}};
    if (!digest || digest->size() != wanted.digest.size() || muzaiten::native::toHex(*digest) != sha256)
        return std::nullopt;
    std::ranges::copy(*digest, wanted.digest.begin());
    return wanted;
}

std::optional<std::size_t> parseNonNegativeCount(std::string_view text)
{
    if (text.empty()) return std::nullopt;
    std::size_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 10);
    if (ec != std::errc{} || ptr != text.data() + text.size()) return std::nullopt;
    return value;
}

} // namespace

int runCheckpointSurvivor(const std::vector<std::string> &args, const fs::path &checkpointDir, bool json)
{
    jsonErrors = json;
    if (args.size() < 8) {
        return cliFail(
            "Use checkpoint survivor with a checkpoint directory, lineage, exact tip choice and survivor database path");
    }
    const auto point = parseRecoveryChoice(args[5], args[6]);
    if (!point) return cliFail("Checkpoint SHA-256 must be 64 lowercase hexadecimal digits");

    InspectSurvivor request;
    request.checkpointDirectory = checkpointDir;
    request.lineage = {args[2], args[3], args[4]};
    request.point = *point;
    request.survivorFile = fs::path(args[7]);

    bool sawExpect = false;
    bool sawPrefix = false;
    bool sawMaxChanges = false;
    bool sawMaxPending = false;
    bool sawScratch = false;
    bool sawLease = false;

    for (std::size_t i = 8; i < args.size(); ++i) {
        const auto &option = args[i];
        if (option == "--accept-prefix") {
            if (sawPrefix) return cliFail("Duplicate --accept-prefix option");
            sawPrefix = true;
            request.acceptPrefix = true;
        } else if (option == "--expect") {
            if (sawExpect || i + 1 >= args.size())
                return cliFail("Use --expect core or --expect history once");
            sawExpect = true;
            const auto &store = args[++i];
            if (store == "core") request.expectedStore = SurvivorStoreKind::Core;
            else if (store == "history") request.expectedStore = SurvivorStoreKind::History;
            else return cliFail("Unknown --expect store; use core or history");
        } else if (option == "--max-changes") {
            if (sawMaxChanges || i + 1 >= args.size())
                return cliFail("Use --max-changes with a non-negative integer");
            sawMaxChanges = true;
            const auto parsed = parseNonNegativeCount(args[++i]);
            if (!parsed) return cliFail("Use --max-changes with a non-negative integer");
            request.maxReportedChanges = *parsed;
        } else if (option == "--max-pending") {
            if (sawMaxPending || i + 1 >= args.size())
                return cliFail("Use --max-pending with a non-negative integer");
            sawMaxPending = true;
            const auto parsed = parseNonNegativeCount(args[++i]);
            if (!parsed) return cliFail("Use --max-pending with a non-negative integer");
            request.maxPendingPairEvents = *parsed;
        } else if (option == "--scratch") {
            if (sawScratch || i + 1 >= args.size())
                return cliFail("Use --scratch with one private directory path");
            sawScratch = true;
            request.scratchDirectory = fs::path(args[++i]);
        } else if (option == "--lease") {
            if (sawLease || i + 1 >= args.size())
                return cliFail("Use --lease with one lock file path");
            sawLease = true;
            request.leaseFile = fs::path(args[++i]);
        } else {
            return cliFail("Invalid checkpoint survivor option");
        }
    }

    if (!installSurvivorCancellation())
        return cliFail("Cannot install checkpoint cancellation handler");

    const auto stopped = [] { return survivorInterrupted != 0; };
    const auto result = inspectSurvivor(request, {}, stopped);
    if (!result) return survivorError(result.error());
    if (stopped()) return survivorError({CoreErrorCode::Cancelled, "Survivor inspection cancelled"});

    const auto output = checkpointSurvivorReportJson(*result);
    std::printf("%s\n", muzaiten::native::dumpJsonSafe(output).c_str());
    return 0;
}
