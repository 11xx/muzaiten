#include "cli/LegacyBridgeCli.h"

#include "app/LegacySource.h"
#include "app/LegacyConversion.h"
#include "app/StoreGeneration.h"
#include "runtime/JsonQt.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/HistoryStore.h"
#include "native/Crypto.h"
#include "native/Json.h"

#include "core/ConsoleWriter.h"

#include <csignal>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace {

bool isLowerHex64(const QString &s)
{
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        const ushort u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) return false;
    }
    return true;
}

bool isValidOperationId(const QString &s)
{
    if (s.isEmpty() || s.size() > 128) return false;
    for (const QChar c : s) {
        const ushort u = c.unicode();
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
        out << muzaiten::jsonqt::toJsonBytes(result) << '\n';
    } else {
        muzaiten::core::ConsoleWriter err(stderr);
        err << report.summary() << '\n';
    }
    return cancelled ? 130 : 2;
}

int runRelink(const QString &verb, QStringList arguments, bool json, const std::function<bool()> &stopped)
{
    using muzaiten::native::Json;
    namespace jsonqt = muzaiten::jsonqt;
    const bool confirm = verb == QLatin1String("relink-confirm");
    const auto digest = confirm && !arguments.isEmpty() ? arguments.takeFirst() : QString();
    const bool includeDiffering = arguments == QStringList{QStringLiteral("--include-differing")};
    const bool compatibleOnly = arguments == QStringList{QStringLiteral("--compatible-only")};
    if ((!arguments.isEmpty() && !includeDiffering && !compatibleOnly) || (confirm && digest.isEmpty())) {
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
        const auto message = QString::fromStdString(error.detail);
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
            out << jsonqt::toJsonBytes(Json{
                {"schema", "muzaiten-legacy-relink/1"},
                {"code", code},
                {"error", error.detail},
            }) << '\n';
        } else {
            muzaiten::core::ConsoleWriter err(stderr);
            err << message << '\n';
        }
        return cancelled ? 130 : 2;
    }

    muzaiten::core::ConsoleWriter out(stdout);
    if (json) {
        out << jsonqt::toJsonBytes(*result) << '\n';
        return 0;
    }
    if (confirm) {
        out << "Confirmed relinks: " << jsonqt::int64Field(*result, "confirmed") << '\n';
        return 0;
    }
    const auto summary = jsonqt::fieldObject(*result, "summary");
    out << "Eligible pairs: " << jsonqt::int64Field(summary, "eligible")
        << ". Already linked: " << jsonqt::int64Field(summary, "already_linked")
        << ". Absent or unscanned: " << jsonqt::int64Field(summary, "absent_or_unscanned")
        << ". Changed on disk: " << jsonqt::int64Field(summary, "disk_changed")
        << ". Differing and excluded: " << jsonqt::int64Field(summary, "differing_excluded") << ".\n";
    for (const auto &row : jsonqt::fieldArray(*result, "candidates")) {
        const auto value = [&](const char *key) {
            const Json *field = jsonqt::findField(row, key);
            if (!field) return QStringLiteral("(unknown)");
            if (field->is_number()) return QString::number(jsonqt::int64Val(*field));
            if (field->is_string()) return jsonqt::qstrVal(*field);
            return QStringLiteral("(unknown)");
        };
        out << "\n" << value("classification") << "\t" << value("path") << '\n'
            << "  File " << value("file") << ", recording " << value("recording")
            << ", scanner file " << value("scanner_file") << '\n'
            << "  Occurrences: " << value("playlist_occurrences") << " playlist, " << value("queue_occurrences") << " queue\n"
            << "  Field\tLegacy\tCurrent\n";
        for (const auto field : {"bytes", "mtime", "duration_ms", "title", "artist", "album"}) {
            const auto legacy = QByteArray("legacy_") + field;
            const auto current = QByteArray("current_") + field;
            out << "  " << field << '\t' << value(legacy.constData()) << '\t' << value(current.constData()) << '\n';
        }
    }
    out << "\nReview digest: " << jsonqt::qstr(*result, "review_digest") << '\n';
    return 0;
}

int runReconcileIdentities(const QStringList &arguments, bool json, const std::function<bool()> &stopped)
{
    using muzaiten::native::Json;
    namespace jsonqt = muzaiten::jsonqt;
    if (!arguments.isEmpty()) {
        muzaiten::core::ConsoleWriter err(stderr);
        err << "Usage: muzaiten [--json] legacy-bridge reconcile-identities\n";
        return 1;
    }
    const auto generation = StoreGeneration::process({}, StoreGeneration::DomainSelection::Enabled);
    const auto result = LegacySource::reconcileLegacyIdentities(generation, stopped);
    if (!result) {
        const auto &error = result.error();
        const auto message = QString::fromStdString(error.detail);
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
            out << jsonqt::toJsonBytes(Json{
                {"schema", "muzaiten-legacy-identity-reconcile/1"},
                {"code", code},
                {"error", error.detail},
            }) << '\n';
        } else {
            muzaiten::core::ConsoleWriter err(stderr);
            err << message << '\n';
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
        out << jsonqt::toJsonBytes(payload) << '\n';
        return 0;
    }
    out << "Reconciled legacy identities: checked " << result->checked
        << ", matched " << result->matched
        << ", already linked " << result->alreadyLinked
        << ", linked " << result->linked
        << ", skipped " << result->skipped << ".\n";
    return 0;
}

} // namespace

int runLegacyBridge(QStringList arguments, bool json)
{
    using namespace muzaiten::domain;
    LegacySource::CaptureOptions options;
    const auto verb = arguments.isEmpty() ? QString() : arguments.takeFirst();
    if (verb == QLatin1String("inspect") && arguments.size() == 2 &&
        arguments.first() == QLatin1String("--scratch") && !arguments.last().isEmpty()) {
        std::error_code ec;
        auto abs = std::filesystem::absolute(std::filesystem::path(arguments.takeLast().toStdString()), ec).lexically_normal();
        std::string out = abs.string();
        while (out.size() > 1 && out.back() == '/') out.pop_back();
        options.scratchParent = QString::fromStdString(out);
        arguments.removeLast();
    }
    const bool relinking = verb == QLatin1String("relink-preview") || verb == QLatin1String("relink-confirm");
    const bool reconciling = verb == QLatin1String("reconcile-identities");
    const bool readingFacts = verb == QLatin1String("facts") && arguments.size() <= 1;
    const bool preparing = verb == QLatin1String("prepare");
    std::optional<LegacyCutover> action;
    if (verb == QLatin1String("confirm")) action = LegacyCutover::Confirm;
    if (verb == QLatin1String("recover-matches")) action = LegacyCutover::RecoverMatches;
    if (verb == QLatin1String("rollback")) action = LegacyCutover::Rollback;
    if (verb == QLatin1String("resume")) action = LegacyCutover::Resume;
    const auto required = preparing ? 3 : 6;
    const bool inspecting = verb == QLatin1String("inspect") && arguments.isEmpty();
    QString media, resumedDigest;
    bool badOptions = false;
    for (auto i = required; i < arguments.size(); i += 2) {
        if (i + 1 == arguments.size() || arguments.at(i + 1).isEmpty()) { badOptions = true; break; }
        if (arguments.at(i) == QLatin1String("--media-root") && media.isEmpty()) media = arguments.at(i + 1);
        else if (action == LegacyCutover::Resume && arguments.at(i) == QLatin1String("--current-source") && resumedDigest.isEmpty())
            resumedDigest = arguments.at(i + 1);
        else { badOptions = true; break; }
    }
    if (!relinking && !reconciling && !readingFacts && !inspecting && ((!preparing && !action) || arguments.size() < required || badOptions ||
            (action && (arguments.at(4) != QLatin1String("--prior") || arguments.at(5) != QLatin1String("legacy"))))) {
        muzaiten::core::ConsoleWriter err(stderr);
        err << "Usage: muzaiten [--json] legacy-bridge inspect [--scratch DIRECTORY]\n"
            << "       muzaiten [--json] legacy-bridge prepare WORKSPACE OPERATION SOURCE_DIGEST [--media-root DIRECTORY]\n"
            << "       muzaiten [--json] legacy-bridge confirm|rollback|resume|recover-matches WORKSPACE OPERATION SOURCE_DIGEST PREPARATION_DIGEST --prior legacy [--media-root DIRECTORY]\n"
            << "       resume also accepts --current-source INSPECTED_SHA256 after reviewing the current legacy library\n"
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
        if (relinking) return runRelink(verb, arguments, json, options.stopped);
        if (reconciling) return runReconcileIdentities(arguments, json, options.stopped);
        const auto generation = StoreGeneration::process({}, readingFacts ? StoreGeneration::DomainSelection::Enabled
            : StoreGeneration::DomainSelection::LegacyBridge);
        if (readingFacts) {
            const auto selected = generation.selectedHistory();
            if (!selected)
                return refuse({{{verb, {}, QStringLiteral("Choose an explicit Core and History generation."), true}},
                    QStringLiteral("legacy-source")}, json);
            const auto facts = readLegacyFacts(*selected, arguments.value(0).toStdString());
            if (!facts)
                return refuse({{{verb, {}, QString::fromStdString(facts.error().detail), true}},
                    QStringLiteral("legacy-source")}, json);
            {
                muzaiten::core::ConsoleWriter out(stdout);
                out << muzaiten::jsonqt::toJsonBytes(*facts, json ? -1 : 4) << '\n';
            }
            return 0;
        }
        if (generation.selectedHistory()) {
            return refuse({{{QStringLiteral("profile"), QString::fromStdString(generation.profile().root),
                QStringLiteral("Choose the legacy profile with MUZAITEN_STORE_GENERATION=legacy."), true}},
                QStringLiteral("legacy-source")}, json);
        }
        if (!inspecting) {
            generation.checkAdoptionProfile();
            const auto workspace = arguments.at(0);
            const auto operation = arguments.at(1);
            const auto digest = arguments.at(2);
            const auto reviewed = action ? arguments.at(3) : QString();
            const auto abort = [&](const QString &error) {
                return refuse({{{verb, workspace, error, true}}, QStringLiteral("legacy-source")}, json);
            };
            const auto directDirectory = [](const QString &directory) {
                if (directory.isEmpty()) return false;
                std::error_code ec;
                const std::filesystem::path p(directory.toStdString());
                if (!std::filesystem::is_directory(p, ec)) return false;
                const auto canon = std::filesystem::canonical(p, ec);
                return !ec && canon.string() == directory.toStdString();
            };
            const std::string mediaStr = media.toStdString();
            const bool mediaPath = action == LegacyCutover::Rollback || action == LegacyCutover::RecoverMatches
                ? (!mediaStr.empty() && mediaStr.front() == '/' && normalizeCleanPath(mediaStr) == mediaStr)
                : directDirectory(media);
            if (!directDirectory(workspace) || (!media.isEmpty() && !mediaPath) ||
                !isLowerHex64(digest) || (action && !isLowerHex64(reviewed)) ||
                (!resumedDigest.isEmpty() && !isLowerHex64(resumedDigest)) ||
                !isValidOperationId(operation))
                return abort(QStringLiteral("Prepare needs direct absolute directories, an operation ID and a source digest"));
            const auto directory = StorePaths::absolute(workspace.toStdString());
            struct stat workspaceInfo{};
            if (::lstat(directory.c_str(), &workspaceInfo) != 0 || !S_ISDIR(workspaceInfo.st_mode)
                || workspaceInfo.st_uid != ::geteuid() || (workspaceInfo.st_mode & 077))
                return abort(QStringLiteral("Prepare requires a private workspace owned by your user"));
            const auto coexists = [&](const std::string &other) {
                const auto target = StorePaths::resolvedPath(other);
                return StorePaths::within(directory, target) || StorePaths::within(target, directory);
            };
            const auto &profile = generation.profile();
            for (const auto &dir : {profile.root, profile.data, profile.state, profile.cache, profile.config, mediaStr})
                if (!dir.empty() && coexists(dir))
                    return abort(QStringLiteral("Prepare workspace must be separate from the source profile and media"));
            options.scratchParent = workspace;
            options.retainOwners = action.has_value();
            const auto source = LegacySource::capture(generation, options);
            if (action != LegacyCutover::Rollback &&
                muzaiten::jsonqt::qstr(source->preview(), "source_digest") != (resumedDigest.isEmpty() ? digest : resumedDigest))
                return abort(QStringLiteral("Legacy source cut changed. Inspect it again and review the current source."));
            const LegacyPreparation command{directory, operation.toStdString(),
                source->originIdentity().toStdString(), digest.toStdString(), media.toStdString(), profile};
            const LegacyPairFence fence = [&](const HistoryPath &path, const auto &use) {
                const auto &core = path.corePath();
                const auto pairDir = std::filesystem::path(core.profilePaths().data)
                    / "generations" / core.generationId().text();
                LegacySource::withPairSeal(QString::fromStdString((pairDir / "core.sqlite").string()),
                    QString::fromStdString((pairDir / "history.sqlite").string()), options,
                    [&](const QString &seal) { use(seal.toStdString()); });
            };
            const auto recheck = [&](const std::string &mediaDigest) {
                source->recheck();
                if (!mediaDigest.empty()) LegacySource::verifyMedia(command, QString::fromStdString(mediaDigest), options);
            };
            const auto initialize = [&](const AppPaths::Profile &runtime) {
                const std::string libraryPathStd = (std::filesystem::path(runtime.data) / "library.sqlite").string();
                const std::string statePathStd = (std::filesystem::path(runtime.state) / "state.sqlite").string();
                const QString libraryPath = QString::fromStdString(libraryPathStd);
                const QString statePath = QString::fromStdString(statePathStd);
                const auto root = StorePaths::absolute(runtime.root);
                StorePaths::checkDatabase(libraryPathStd, root, true);
                StorePaths::checkDatabase(statePathStd, root, true);
                {
                    Database library("legacy-cutover-" + muzaiten::native::randomUuidV4());
                    if (!library.open(libraryPathStd))
                        StartupStorage::fail(QStringLiteral("bridge runtime"), libraryPath, QString::fromStdString(library.lastError()));
                }
                LegacySource::copyLibraryScope(*source, libraryPath, profile.root.empty(), options);
                const std::string deliveryStd = (std::filesystem::path(runtime.state) / "scrobble-delivery.sqlite").string();
                StorePaths::checkDatabase(deliveryStd, root, true);
                LegacySource::stageDeliveryContinuity(*source, command, libraryPath, generation.inputFile(deliveryStd), options);
                SettingsStore settings(statePathStd);
                if (!settings.isOpen()) StartupStorage::fail(QStringLiteral("bridge runtime"), statePath, QString::fromStdString(settings.lastError()));
                if (profile.root.empty()) LegacySource::copyInstallationSettings(*source, statePath, options);
            };
            const auto libParent = std::filesystem::absolute(
                std::filesystem::path(source->path(LegacySource::Store::Library).toStdString())).parent_path();
            const auto prepared = preparing ? prepareLegacyPair(command,
                [&] { return LegacySource::convert(*source, command, options); }, fence, options.stopped)
                : selectLegacyPair(command, *action, reviewed.toStdString(),
                    StorePaths::absolute(libParent.string()),
                    fence, recheck, initialize,
                    [&](const AppPaths::Profile &runtime) {
                        LegacySource::retainPlaybackWitnesses(*source, command, runtime, options);
                        source->recheck();
                    }, [&](std::string_view origin, std::string_view sourceGeneration, const LegacyMatchVisitor &visit) {
                        LegacySource::visitPlaylistMatches(*source, command, options, origin, sourceGeneration, visit);
                    }, options.stopped);
            if (!prepared) return abort(QString::fromStdString(prepared.error().detail));
            {
                muzaiten::core::ConsoleWriter out(stdout);
                out << muzaiten::jsonqt::toJsonBytes(*prepared, json ? -1 : 4) << '\n';
            }
            return 0;
        }
        const auto source = LegacySource::capture(generation, options);
        const auto &preview = source->preview();
        namespace jsonqt = muzaiten::jsonqt;
        muzaiten::core::ConsoleWriter out(stdout);
        if (json) {
            out << jsonqt::toJsonBytes(preview) << '\n';
        } else {
            out << "Legacy source is eligible for inspection (" << jsonqt::int64Field(preview, "copy_bytes")
                << " bytes copied).\n";
            const auto versions = jsonqt::fieldObject(preview, "stores");
            const auto counts = jsonqt::fieldObject(preview, "rows");
            for (auto it = versions.begin(); it != versions.end(); ++it) {
                const QString key = QString::fromStdString(it.key());
                out << key << " schema " << jsonqt::intVal(it.value()) << '\n';
                const auto rows = jsonqt::fieldObject(counts, it.key());
                for (auto row = rows.begin(); row != rows.end(); ++row)
                    out << "  " << QString::fromStdString(row.key()) << ": " << jsonqt::int64Val(row.value()) << '\n';
            }
            out << jsonqt::qstr(preview, "mpd") << '\n';
        }
        return 0;
    } catch (const StartupStorage::Failure &failure) {
        return refuse(failure.report, json);
    } catch (const StoreGeneration::Refusal &failure) {
        return refuse({{{QStringLiteral("profile"), QString::fromStdString(failure.path), QString::fromUtf8(failure.what()), true}},
            QStringLiteral("legacy-source")}, json);
    }
}
