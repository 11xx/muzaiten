#include "cli/LegacyBridgeCli.h"

#include "app/LegacyConversion.h"
#include "app/LegacyReturn.h"
#include "app/LegacySource.h"
#include "app/LegacyUpgrade.h"
#include "app/StoreGeneration.h"
#include "core/ConsoleWriter.h"
#include "domain/HistoryStore.h"
#include "native/Crypto.h"
#include "native/Json.h"

#include <csignal>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using muzaiten::native::Json;
namespace nj = muzaiten::native;

std::string takeFirst(std::vector<std::string> &v)
{
    std::string out = std::move(v.front());
    v.erase(v.begin());
    return out;
}

bool isLowerHex64(std::string_view s)
{
    if (s.size() != 64) return false;
    for (const unsigned char u : s) {
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) return false;
    }
    return true;
}

bool isValidOperationId(std::string_view s)
{
    if (s.empty() || s.size() > 128) return false;
    for (const unsigned char u : s) {
        if (!((u >= 'A' && u <= 'Z') || (u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') || u == '_' || u == '-'))
            return false;
    }
    return true;
}

std::string normalizeCleanPath(const std::string &p)
{
    if (p.empty()) return {};
    std::string out = std::filesystem::path(p).lexically_normal().string();
    while (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

volatile std::sig_atomic_t cancelled = 0;

void interrupt(int)
{
    cancelled = 1;
}

int refuse(const StartupStorage::Report &report, bool json)
{
    if (json) {
        auto result = report.json();
        result["schema"] = "muzaiten-legacy-source/1";
        muzaiten::core::ConsoleWriter out(stdout);
        out << nj::dumpJson(result) << '\n';
    } else {
        muzaiten::core::ConsoleWriter err(stderr);
        err << report.summary() << '\n';
    }
    return cancelled ? 130 : 2;
}

int runRelink(const std::string &verb, std::vector<std::string> arguments, bool json, const std::function<bool()> &stopped)
{
    const bool confirm = verb == "relink-confirm";
    const auto digest = confirm && !arguments.empty() ? takeFirst(arguments) : std::string();
    const bool includeDiffering = arguments == std::vector<std::string>{"--include-differing"};
    const bool compatibleOnly = arguments == std::vector<std::string>{"--compatible-only"};
    if ((!arguments.empty() && !includeDiffering && !compatibleOnly) || (confirm && digest.empty())) {
        muzaiten::core::ConsoleWriter err(stderr);
        err << "Usage: muzaiten [--json] legacy-bridge relink-preview [--compatible-only|--include-differing]\n"
            << "       muzaiten [--json] legacy-bridge relink-confirm REVIEW_DIGEST [--include-differing]\n";
        return 1;
    }
    const auto generation = StoreGeneration::process({}, StoreGeneration::DomainSelection::Enabled);
    const auto result = confirm ? LegacySource::confirmLegacyRelink(generation, digest, includeDiffering, stopped)
                                : LegacySource::previewLegacyRelink(generation, includeDiffering, stopped);
    if (!result) {
        const auto &error = result.error();
        if (json) {
            using enum muzaiten::domain::CoreErrorCode;
            const char *code = "Refused";
            switch (error.code) {
            case StaleRevision: code = "StaleRevision"; break;
            case Busy: code = "Busy"; break;
            case Unopened: code = "Unopened"; break;
            default: break;
            }
            muzaiten::core::ConsoleWriter out(stdout);
            out << nj::dumpJson(Json{
                {"schema", "muzaiten-legacy-relink/1"},
                {"code", code},
                {"error", error.detail},
            }) << '\n';
        } else {
            muzaiten::core::ConsoleWriter err(stderr);
            err << error.detail << '\n';
        }
        return cancelled ? 130 : 2;
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << nj::dumpJson(*result) << '\n';
        return 0;
    }
    if (confirm) {
        out << "Confirmed relinks: " << nj::getInt64(*result, "confirmed") << '\n';
        return 0;
    }
    const auto summary = nj::getObjectOrEmpty(*result, "summary");
    out << "Eligible pairs: " << nj::getInt64(summary, "eligible")
        << ". Already linked: " << nj::getInt64(summary, "already_linked")
        << ". Absent or unscanned: " << nj::getInt64(summary, "absent_or_unscanned")
        << ". Changed on disk: " << nj::getInt64(summary, "disk_changed")
        << ". Differing and excluded: " << nj::getInt64(summary, "differing_excluded") << ".\n";
    for (const auto &row : nj::getArrayOrEmpty(*result, "candidates")) {
        const auto value = [&](std::string_view key) -> std::string {
            const Json *field = nj::findField(row, key);
            if (!field) return "(unknown)";
            if (field->is_number()) return std::to_string(nj::getInt64(*field).value_or(0));
            if (field->is_string()) return field->get<std::string>();
            return "(unknown)";
        };
        out << "\n" << value("classification") << "\t" << value("path") << '\n'
            << "  File " << value("file") << ", recording " << value("recording")
            << ", scanner file " << value("scanner_file") << '\n'
            << "  Occurrences: " << value("playlist_occurrences") << " playlist, " << value("queue_occurrences") << " queue\n"
            << "  Field\tLegacy\tCurrent\n";
        for (const auto *field : {"bytes", "mtime", "duration_ms", "title", "artist", "album"}) {
            const std::string legacy = std::string("legacy_") + field;
            const std::string current = std::string("current_") + field;
            out << "  " << field << '\t' << value(legacy) << '\t' << value(current) << '\n';
        }
    }
    out << "\nReview digest: " << nj::getString(*result, "review_digest") << '\n';
    return 0;
}

int runReconcileIdentities(const std::vector<std::string> &arguments, bool json, const std::function<bool()> &stopped)
{
    if (!arguments.empty()) {
        muzaiten::core::ConsoleWriter err(stderr);
        err << "Usage: muzaiten [--json] legacy-bridge reconcile-identities\n";
        return 1;
    }
    const auto generation = StoreGeneration::process({}, StoreGeneration::DomainSelection::Enabled);
    const auto result = LegacySource::reconcileLegacyIdentities(generation, stopped);
    if (!result) {
        const auto &error = result.error();
        if (json) {
            using enum muzaiten::domain::CoreErrorCode;
            const char *code = "Refused";
            switch (error.code) {
            case StaleRevision: code = "StaleRevision"; break;
            case Busy: code = "Busy"; break;
            case Unopened: code = "Unopened"; break;
            default: break;
            }
            muzaiten::core::ConsoleWriter out(stdout);
            out << nj::dumpJson(Json{
                {"schema", "muzaiten-legacy-identity-reconcile/1"},
                {"code", code},
                {"error", error.detail},
            }) << '\n';
        } else {
            muzaiten::core::ConsoleWriter err(stderr);
            err << error.detail << '\n';
        }
        return cancelled ? 130 : 2;
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        const Json payload{
            {"schema", "muzaiten-legacy-identity-reconcile/1"},
            {"checked", static_cast<int64_t>(result->checked)},
            {"matched", static_cast<int64_t>(result->matched)},
            {"already_linked", static_cast<int64_t>(result->alreadyLinked)},
            {"linked", static_cast<int64_t>(result->linked)},
            {"skipped", static_cast<int64_t>(result->skipped)},
        };
        out << nj::dumpJson(payload) << '\n';
        return 0;
    }
    out << "Reconciled legacy identities: checked " << result->checked
        << ", matched " << result->matched
        << ", already linked " << result->alreadyLinked
        << ", linked " << result->linked
        << ", skipped " << result->skipped << ".\n";
    return 0;
}

int runUpgrade(const std::vector<std::string> &arguments, bool json)
{
    LegacyUpgrade::Options options;
    options.profile = AppPaths::resolveProfile();
    options.checkOnly = !arguments.empty();
    options.requested = true;
    options.stopped = [] { return cancelled != 0; };
    const bool live = !json && !options.checkOnly && ::isatty(STDERR_FILENO);
    if (live) {
        options.progress = [last = std::string()](LegacyUpgrade::Phase phase, std::uint64_t done, std::uint64_t total) mutable {
            auto line = std::string(LegacyUpgrade::phaseName(phase));
            if (total) line += " " + std::to_string(done * 100 / total) + "%";
            if (line == last) return;
            last = line;
            muzaiten::core::ConsoleWriter err(stderr);
            err << "\r\033[K" << line;
        };
    }
    const auto outcome = LegacyUpgrade::run(options);
    if (live) {
        muzaiten::core::ConsoleWriter err(stderr);
        err << "\r\033[K";
    }
    using enum LegacyUpgrade::Status;
    const bool good = outcome.status == Upgraded || outcome.status == AlreadyOnCore
        || outcome.status == NothingToUpgrade || outcome.status == Ready;
    muzaiten::core::ConsoleWriter out(good || json ? stdout : stderr);
    if (json) {
        out << nj::dumpJson(outcome.json()) << '\n';
    } else {
        out << outcome.detail << '\n';
        if (const auto &root = options.profile.root; !root.empty() && (outcome.status == Upgraded || outcome.status == AlreadyOnCore)) {
            std::string quoted;
            for (const char c : root) quoted += c == '\'' ? std::string("'\\''") : std::string(1, c);
            out << "Open it with: MUZAITEN_STORE_GENERATION=selected muzaiten --state-root '" << quoted << "' gui\n";
        }
        if (outcome.spaceNeeded && options.checkOnly)
            out << "Free space: needs " << ((outcome.spaceNeeded + (1U << 20) - 1) >> 20) << " MB, finds "
                << (outcome.spaceAvailable >> 20) << " MB\n";
        for (const auto &store : outcome.stores)
            if (options.checkOnly && store.present && store.version < store.newest)
                out << "Older schema: " << store.name << ' ' << store.version << ", converted from a private copy\n";
        for (const auto &folder : outcome.absentFolders)
            out << "Folder not present, its rating tags are not read: " << folder << '\n';
        for (const auto &path : outcome.leftAlone)
            out << "Left alone in the upgrade area: " << path << '\n';
    }
    if (outcome.status == Stopped) return 130;
    return good ? 0 : 1;
}

} // namespace

int runLegacyBridge(std::vector<std::string> arguments, bool json)
{
    using namespace muzaiten::domain;
    LegacySource::CaptureOptions options;
    const auto verb = arguments.empty() ? std::string() : takeFirst(arguments);
    if (verb == "inspect" && arguments.size() == 2 &&
        arguments.front() == "--scratch" && !arguments.back().empty()) {
        std::error_code ec;
        auto abs = std::filesystem::absolute(std::filesystem::path(arguments.back()), ec).lexically_normal();
        std::string out = abs.string();
        while (out.size() > 1 && out.back() == '/') out.pop_back();
        options.scratchParent = std::move(out);
        arguments.clear();
    }
    const bool relinking = verb == "relink-preview" || verb == "relink-confirm";
    const bool reconciling = verb == "reconcile-identities";
    const bool readingFacts = verb == "facts" && arguments.size() <= 1;
    const bool preparing = verb == "prepare";
    const bool returning = verb == "go-back";
    std::optional<LegacyCutover> action;
    if (verb == "confirm") action = LegacyCutover::Confirm;
    if (verb == "recover-matches") action = LegacyCutover::RecoverMatches;
    if (verb == "rollback") action = LegacyCutover::Rollback;
    if (verb == "resume") action = LegacyCutover::Resume;
    const bool upgrading = verb == "upgrade" && (arguments.empty() || (arguments.size() == 1 && arguments[0] == "--check"));
    const std::size_t required = preparing ? 3 : 6;
    const bool inspecting = verb == "inspect" && arguments.empty();
    std::string media, resumedDigest;
    bool badOptions = false;
    for (std::size_t i = required; i < arguments.size(); i += 2) {
        if (i + 1 == arguments.size() || arguments[i + 1].empty()) { badOptions = true; break; }
        if (arguments[i] == "--media-root" && media.empty()) media = arguments[i + 1];
        else if (action == LegacyCutover::Resume && arguments[i] == "--current-source" && resumedDigest.empty())
            resumedDigest = arguments[i + 1];
        else { badOptions = true; break; }
    }
    if (!upgrading && !relinking && !reconciling && !readingFacts && !inspecting && !returning && ((!preparing && !action) || arguments.size() < required || badOptions ||
            (action && (arguments[4] != "--prior" || arguments[5] != "legacy")))) {
        muzaiten::core::ConsoleWriter err(stderr);
        err << "Usage: muzaiten [--json] legacy-bridge upgrade [--check]\n"
            << "       muzaiten [--json] legacy-bridge inspect [--scratch DIRECTORY]\n"
            << "       muzaiten [--json] legacy-bridge prepare WORKSPACE OPERATION SOURCE_DIGEST [--media-root DIRECTORY]\n"
            << "       muzaiten [--json] legacy-bridge confirm|rollback|resume|recover-matches WORKSPACE OPERATION SOURCE_DIGEST PREPARATION_DIGEST --prior legacy [--media-root DIRECTORY]\n"
            << "       resume also accepts --current-source INSPECTED_SHA256 after reviewing the current legacy library\n"
            << "       muzaiten [--json] legacy-bridge go-back [--preview]\n"
            << "       muzaiten [--json] legacy-bridge relink-preview [--include-differing]\n"
            << "       muzaiten [--json] legacy-bridge relink-confirm REVIEW_DIGEST [--include-differing]\n"
            << "       muzaiten [--json] legacy-bridge reconcile-identities\n"
            << "       muzaiten [--json] legacy-bridge facts [AFTER_EVIDENCE_ID]\n";
        return 1;
    }
    cancelled = 0;
    std::signal(SIGINT, interrupt);
    std::signal(SIGTERM, interrupt);
    options.stopped = [] { return cancelled != 0; };
    try {
        if (upgrading) return runUpgrade(arguments, json);
        if (relinking) return runRelink(verb, std::move(arguments), json, options.stopped);
        if (reconciling) return runReconcileIdentities(arguments, json, options.stopped);
        const auto generation = StoreGeneration::process({}, readingFacts ? StoreGeneration::DomainSelection::Enabled
            : StoreGeneration::DomainSelection::LegacyBridge);
        if (readingFacts) {
            const auto selected = generation.selectedHistory();
            if (!selected)
                return refuse({{{verb, {}, "Choose an explicit Core and History generation.", true}},
                    "legacy-source"}, json);
            const auto facts = readLegacyFacts(*selected, arguments.empty() ? std::string{} : arguments[0]);
            if (!facts)
                return refuse({{{verb, {}, facts.error().detail, true}},
                    "legacy-source"}, json);
            {
                muzaiten::core::ConsoleWriter out(stdout);
                out << nj::dumpJson(*facts, json ? -1 : 4) << '\n';
            }
            return 0;
        }
        if (generation.selectedHistory()) {
            return refuse({{{"profile", generation.profile().root,
                "Choose the legacy profile with MUZAITEN_STORE_GENERATION=legacy.", true}},
                "legacy-source"}, json);
        }
        if (returning) return LegacyReturn::runGoBack(arguments, json, generation, options.stopped);
        if (LegacyReturn::interrupted(generation.profile()))
            return refuse({{{verb, generation.profile().data,
                "A return to the older library was interrupted. Run legacy-bridge go-back again first.", true}},
                "legacy-source"}, json);
        if (!inspecting) {
            generation.checkAdoptionProfile();
            LegacyReturn::completeRecord(generation.profile());
            const auto &workspace = arguments[0];
            const auto &operation = arguments[1];
            const auto &digest = arguments[2];
            const auto reviewed = action ? arguments[3] : std::string();
            const auto abort = [&](const std::string &error) {
                return refuse({{{verb, workspace, error, true}}, "legacy-source"}, json);
            };
            const auto directDirectory = [](const std::string &directory) {
                if (directory.empty()) return false;
                std::error_code ec;
                const std::filesystem::path p(directory);
                if (!std::filesystem::is_directory(p, ec)) return false;
                const auto canon = std::filesystem::canonical(p, ec);
                return !ec && canon.string() == directory;
            };
            const bool mediaPath = action == LegacyCutover::Rollback || action == LegacyCutover::RecoverMatches
                ? (!media.empty() && media.front() == '/' && normalizeCleanPath(media) == media)
                : directDirectory(media);
            if (!directDirectory(workspace) || (!media.empty() && !mediaPath) ||
                !isLowerHex64(digest) || (action && !isLowerHex64(reviewed)) ||
                (!resumedDigest.empty() && !isLowerHex64(resumedDigest)) ||
                !isValidOperationId(operation))
                return abort("Prepare needs direct absolute directories, an operation ID and a source digest");
            const auto directory = StorePaths::absolute(workspace);
            struct stat workspaceInfo{};
            if (::lstat(directory.c_str(), &workspaceInfo) != 0 || !S_ISDIR(workspaceInfo.st_mode)
                || workspaceInfo.st_uid != ::geteuid() || (workspaceInfo.st_mode & 077))
                return abort("Prepare requires a private workspace owned by your user");
            const auto coexists = [&](const std::string &other) {
                const auto target = StorePaths::resolvedPath(other);
                return StorePaths::within(directory, target) || StorePaths::within(target, directory);
            };
            const auto &profile = generation.profile();
            for (const auto &dir : {profile.root, profile.data, profile.state, profile.cache, profile.config, media})
                if (!dir.empty() && coexists(dir))
                    return abort("Prepare workspace must be separate from the source profile and media");
            options.scratchParent = workspace;
            options.retainOwners = action.has_value();
            const auto source = LegacySource::capture(generation, options);
            if (action != LegacyCutover::Rollback &&
                nj::getString(source->preview(), "source_digest") != (resumedDigest.empty() ? digest : resumedDigest)) {
                const auto changed = LegacySource::changedSinceAdoption(generation, *source);
                return abort("Legacy source cut changed" + (changed.empty() ? "" : " in " + changed)
                    + ". Inspect it again and review the current source.");
            }
            const LegacyPreparation command{directory, operation,
                source->originIdentity(), digest, media, profile};
            const auto fence = LegacyUpgrade::pairFence(options);
            const auto recheck = [&](const std::string &mediaDigest) {
                source->recheck();
                if (!mediaDigest.empty()) LegacySource::verifyMedia(command, mediaDigest, options);
            };
            const auto initialize = [&](const AppPaths::Profile &runtime) {
                LegacyUpgrade::initializeRuntime(*source, command, runtime, profile.root.empty(), options);
            };
            const auto libParent = std::filesystem::absolute(
                std::filesystem::path(source->path(LegacySource::Store::Library))).parent_path();
            const auto prepared = preparing ? prepareLegacyPair(command,
                [&] { return LegacySource::convert(*source, command, options); }, fence, options.stopped)
                : selectLegacyPair(command, *action, reviewed,
                    StorePaths::absolute(libParent.string()),
                    fence, recheck, initialize,
                    [&](const AppPaths::Profile &runtime) {
                        LegacySource::retainPlaybackWitnesses(*source, command, runtime, options);
                        source->recheck();
                    }, [&](std::string_view origin, std::string_view sourceGeneration, const LegacyMatchVisitor &visit) {
                        LegacySource::visitPlaylistMatches(*source, command, options, origin, sourceGeneration, visit);
                    }, options.stopped);
            if (!prepared) return abort(prepared.error().detail);
            {
                muzaiten::core::ConsoleWriter out(stdout);
                out << nj::dumpJson(*prepared, json ? -1 : 4) << '\n';
            }
            return 0;
        }
        const auto source = LegacySource::capture(generation, options);
        const auto &preview = source->preview();
        muzaiten::core::ConsoleWriter out(stdout);
        if (json) {
            out << nj::dumpJson(preview) << '\n';
        } else {
            out << "Legacy source is eligible for inspection (" << nj::getInt64(preview, "copy_bytes")
                << " bytes copied).\n";
            const auto versions = nj::getObjectOrEmpty(preview, "stores");
            const auto counts = nj::getObjectOrEmpty(preview, "rows");
            for (auto it = versions.begin(); it != versions.end(); ++it) {
                out << it.key() << " schema " << nj::getInt(it.value()).value_or(0) << '\n';
                const auto rows = nj::getObjectOrEmpty(counts, it.key());
                for (auto row = rows.begin(); row != rows.end(); ++row)
                    out << "  " << row.key() << ": " << nj::getInt64(row.value()).value_or(0) << '\n';
            }
            out << nj::getString(preview, "mpd") << '\n';
        }
        return 0;
    } catch (const StartupStorage::Failure &failure) {
        return refuse(failure.report, json);
    } catch (const StoreGeneration::Refusal &failure) {
        return refuse({{{"profile", failure.path, std::string(failure.what()), true}},
            "legacy-source"}, json);
    }
}
