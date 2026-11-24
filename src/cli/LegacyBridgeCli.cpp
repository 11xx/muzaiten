#include "cli/LegacyBridgeCli.h"

#include "app/LegacySource.h"
#include "app/StoreGeneration.h"

#include <QDir>
#include <QJsonDocument>
#include <QTextStream>

#include <csignal>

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
    if (arguments != QStringList{QStringLiteral("inspect")}) {
        QTextStream(stderr) << "Usage: muzaitenctl [--json] legacy-bridge inspect [--scratch DIRECTORY]\n";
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
