#include "cli/StorageCheck.h"

#include "app/StartupStorage.h"
#include "app/StoreGeneration.h"
#include "core/ConsoleWriter.h"
#include "core/StartupTiming.h"
#include "native/Json.h"

int runStorageCheck()
{
    StartupStorage::Report report;
    try {
        const auto generation = StoreGeneration::process();
        StartupTiming::mark("generation_selected");
        report = StartupStorage::inspect(generation, !generation.selectedHistory());
    } catch (const StoreGeneration::Refusal &failure) {
        StartupTiming::mark("generation_selected", false);
        report.phase = "selection";
        report.issues.push_back({"generation", failure.path, std::string(failure.what()), true});
    } catch (const StartupStorage::Failure &failure) {
        report = failure.report;
    }
    muzaiten::core::ConsoleWriter out(stdout);
    out << muzaiten::native::dumpJson(report.json()) << '\n';
    return report.ok() ? 0 : 2;
}
