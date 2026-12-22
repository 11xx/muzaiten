#include "cli/StorageCheck.h"

#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"
#include "core/ConsoleWriter.h"
#include "core/StartupTiming.h"

#include <QJsonDocument>

int runStorageCheck()
{
    StartupStorage::Report report;
    try {
        const auto generation = StoreGeneration::process();
        StartupTiming::mark("generation_selected");
        report = StartupStorage::inspect(generation, !generation.selectedHistory());
    } catch (const StoreGeneration::Refusal &failure) {
        StartupTiming::mark("generation_selected", false);
        report.phase = QStringLiteral("selection");
        report.issues.append({QStringLiteral("generation"), failure.path, QString::fromUtf8(failure.what()), true});
    } catch (const StartupStorage::Failure &failure) {
        report = failure.report;
    }
    muzaiten::core::ConsoleWriter(stdout) << QJsonDocument(report.json()).toJson(QJsonDocument::Compact) << '\n';
    return report.ok() ? 0 : 2;
}
