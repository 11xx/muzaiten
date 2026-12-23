#include "cli/StorageCheck.h"

#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"
#include "core/ConsoleWriter.h"
#include "runtime/JsonQt.h"
#include "core/StartupTiming.h"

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
        report.issues.append({QStringLiteral("generation"), QString::fromStdString(failure.path), QString::fromUtf8(failure.what()), true});
    } catch (const StartupStorage::Failure &failure) {
        report = failure.report;
    }
    muzaiten::core::ConsoleWriter out(stdout);
    out << muzaiten::jsonqt::toJsonBytes(report.json()) << '\n';
    return report.ok() ? 0 : 2;
}
