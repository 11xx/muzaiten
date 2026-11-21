#include "scanner/ScanStore.h"

#include "scanner/ScanPipeline.h"

ScanStore::Run ScanStore::attach(ScanPipeline *pipeline, Kind kind, const QString &rootPath, int rootId,
                                const std::shared_ptr<ScanDelivery> &delivery, const QString &priorityDirectory)
{
    const Run run{++m_lastRun, kind, rootPath, rootId, priorityDirectory};
    configurePipeline(pipeline, run, delivery);
    connect(pipeline, &ScanPipeline::enumeratedReady, this, [this, run, delivery](QVector<Track> tracks) {
        submitPlaceholders(run, std::move(tracks), delivery);
    }, Qt::DirectConnection);
    connect(pipeline, &ScanPipeline::batchReady, this, [this, run, delivery](QVector<Track> tracks) {
        submitTracks(run, std::move(tracks), delivery);
    }, Qt::DirectConnection);
    connect(pipeline, &ScanPipeline::missingReady, this, [this, run, delivery](QStringList paths) {
        submitMissing(run, std::move(paths), delivery);
    }, Qt::DirectConnection);
    connect(pipeline, &ScanPipeline::presentReady, this, [this, run, delivery](QStringList paths) {
        submitPresent(run, std::move(paths), delivery);
    }, Qt::DirectConnection);
    return run;
}
