#include "cli/LegacyBridgeCli.h"

#include "app/LegacySource.h"
#include "app/LegacyConversion.h"
#include "app/StoreGeneration.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QJsonDocument>
#include <QTextStream>

#include <csignal>
#include <sys/stat.h>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t cancelled = 0;

void interrupt(int)
{
    cancelled = 1;
}

int refuse(const StartupStorage::Report &report, bool json)
{
    if (json) {
        auto result = report.json();
        result.insert(QStringLiteral("schema"), QStringLiteral("muzaiten-legacy-source/1"));
        QTextStream(stdout) << QJsonDocument(result).toJson(QJsonDocument::Compact) << '\n';
    } else {
        QTextStream(stderr) << report.summary() << '\n';
    }
    return cancelled ? 130 : 2;
}

} // namespace

int runLegacyBridge(QStringList arguments, bool json)
{
    LegacySource::CaptureOptions options;
    if (arguments.size() == 3 && arguments.at(1) == QLatin1String("--scratch") && !arguments.last().isEmpty()) {
        options.scratchParent = QDir(arguments.takeLast()).absolutePath();
        arguments.removeLast();
    }
    const bool preparing = arguments.size() >= 4 && arguments.first() == QLatin1String("prepare");
    const bool hasMedia = arguments.size() == 6 && arguments.at(4) == QLatin1String("--media-root");
    if (arguments != QStringList{QStringLiteral("inspect")} &&
        (!preparing || (arguments.size() != 4 && !hasMedia))) {
        QTextStream(stderr) << "Usage: muzaitenctl [--json] legacy-bridge inspect [--scratch DIRECTORY]\n"
            << "       muzaitenctl [--json] legacy-bridge prepare WORKSPACE OPERATION SOURCE_DIGEST [--media-root DIRECTORY]\n";
        return 1;
    }
    cancelled = 0;
    std::signal(SIGINT, interrupt);
    std::signal(SIGTERM, interrupt);
    options.stopped = [] { return cancelled != 0; };
    try {
        const auto generation = StoreGeneration::process();
        if (generation.selectedHistory()) {
            return refuse({{{QStringLiteral("profile"), generation.profile().root,
                QStringLiteral("Choose the legacy profile with MUZAITEN_STORE_GENERATION=legacy."), true}},
                QStringLiteral("legacy-source")}, json);
        }
        if (preparing) {
            using namespace muzaiten::domain;
            const auto workspace = arguments.at(1);
            const auto operation = arguments.at(2);
            const auto digest = arguments.at(3);
            const auto media = hasMedia ? arguments.at(5) : QString();
            const auto abort = [&](const QString &error) {
                return refuse({{{QStringLiteral("prepare"), workspace, error, true}}, QStringLiteral("legacy-source")}, json);
            };
            const auto directDirectory = [](const QString &directory) {
                return QFileInfo(directory).isDir() && QFileInfo(directory).canonicalFilePath() == directory;
            };
            if (!directDirectory(workspace) || (hasMedia && !directDirectory(media)) ||
                !QRegularExpression(QStringLiteral("\\A[a-f0-9]{64}\\z")).match(digest).hasMatch() ||
                !QRegularExpression(QStringLiteral("\\A[A-Za-z0-9_-]{1,128}\\z")).match(operation).hasMatch())
                return abort(QStringLiteral("Prepare needs direct absolute directories, an operation ID and a source digest"));
            const auto directory = StorePaths::absolute(workspace);
            struct stat workspaceInfo{};
            if (::lstat(directory.c_str(), &workspaceInfo) != 0 || !S_ISDIR(workspaceInfo.st_mode)
                || workspaceInfo.st_uid != ::geteuid() || (workspaceInfo.st_mode & 077))
                return abort(QStringLiteral("Prepare requires a private workspace owned by your user"));
            const auto coexists = [&](const QString &other) {
                const auto target = StorePaths::resolvedPath(other);
                return StorePaths::within(directory, target) || StorePaths::within(target, directory);
            };
            const auto &profile = generation.profile();
            for (const auto &dir : {profile.root, profile.data, profile.state, profile.cache, profile.config, media})
                if (!dir.isEmpty() && coexists(dir))
                    return abort(QStringLiteral("Prepare workspace must be separate from the source profile and media"));
            options.scratchParent = workspace;
            const auto source = LegacySource::capture(generation, options);
            if (source->preview().value("source_digest").toString() != digest)
                return abort(QStringLiteral("Legacy source cut changed. Inspect it again before preparing."));
            const LegacyPreparation command{directory, operation.toStdString(),
                source->originIdentity().toStdString(), digest.toStdString(), QFile::encodeName(media).toStdString()};
            const auto prepared = prepareLegacyPair(command,
                [&] { return LegacySource::convert(*source, command, options); }, options.stopped);
            if (!prepared) return abort(QString::fromStdString(prepared.error().detail));
            QTextStream(stdout) << QJsonDocument(*prepared).toJson(json ? QJsonDocument::Compact : QJsonDocument::Indented)
                << '\n';
            return 0;
        }
        const auto source = LegacySource::capture(generation, options);
        const auto &preview = source->preview();
        QTextStream out(stdout);
        if (json) {
            out << QJsonDocument(preview).toJson(QJsonDocument::Compact) << '\n';
        } else {
            out << "Legacy source is eligible for inspection (" << preview.value(QStringLiteral("copy_bytes")).toInteger()
                << " bytes copied).\n";
            const auto versions = preview.value(QStringLiteral("stores")).toObject();
            const auto counts = preview.value(QStringLiteral("rows")).toObject();
            for (auto it = versions.constBegin(); it != versions.constEnd(); ++it) {
                out << it.key() << " schema " << it.value().toInt() << '\n';
                const auto rows = counts.value(it.key()).toObject();
                for (auto row = rows.constBegin(); row != rows.constEnd(); ++row)
                    out << "  " << row.key() << ": " << row.value().toInteger() << '\n';
            }
            out << preview.value(QStringLiteral("mpd")).toString() << '\n';
        }
        return 0;
    } catch (const StartupStorage::Failure &failure) {
        return refuse(failure.report, json);
    } catch (const StoreGeneration::Refusal &failure) {
        return refuse({{{QStringLiteral("profile"), failure.path, QString::fromUtf8(failure.what()), true}},
            QStringLiteral("legacy-source")}, json);
    }
}
