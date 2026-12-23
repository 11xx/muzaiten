#include "scanner/ScanStore.h"

#include "scanner/ScanPipeline.h"

ScanStore::Run ScanStore::attach(ScanPipeline *pipeline, Kind kind, const std::string &rootPath, int rootId,
                                const std::shared_ptr<ScanDelivery> &delivery, const std::string &priorityDirectory)
{
    const Run run{++m_lastRun, kind, rootPath, rootId, priorityDirectory};
    configurePipeline(pipeline, run, delivery);
    const auto guard = aliveToken();
    pipeline->enumeratedReady.connect(guard, [this, run, delivery](std::vector<Track> tracks) {
        submitPlaceholders(run, std::move(tracks), delivery);
    });
    pipeline->batchReady.connect(guard, [this, run, delivery](std::vector<Track> tracks) {
        submitTracks(run, std::move(tracks), delivery);
    });
    pipeline->missingReady.connect(guard, [this, run, delivery](std::vector<std::string> paths) {
        submitMissing(run, std::move(paths), delivery);
    });
    pipeline->presentReady.connect(guard, [this, run, delivery](std::vector<std::string> paths) {
        submitPresent(run, std::move(paths), delivery);
    });
    return run;
}
