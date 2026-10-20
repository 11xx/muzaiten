#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>

#include "core/ScanRoot.h"
#include "core/Track.h"

class MainWindow;
class ScanIngestService;

// The window's side of scans and the background metadata fill: starts the
// pipelines, routes their writes to a ScanIngestService, and turns the
// service's commit notifications into status text and view refreshes. It
// commits nothing on the window's thread.
class ScanController final : public QObject {
public:
    explicit ScanController(MainWindow &window);
    ~ScanController() override;
    void startScan(const QString &rootPath);
    void startScan(const QString &rootPath, int scanRootId);
    void scanEnabledSourceDirectories();
    void forceRescanEnabledSourceDirectories();
    void scanSourceRoots(const QVector<ScanRoot> &roots);
    void startNextQueuedSourceScan();
    void cancelScan();
    void scheduleIncrementalRefresh();
    void flushIncrementalRefresh();
    int scanProfileSetting() const;
    int analysisPowerSetting() const;
    bool guessedPlaceholdersEnabled() const;
    void ensureIngestSession();
    void endIngestSessionIfIdle();
    QStringList nextFillChunk();
    void pumpMetadataFill();
    void startMetadataFill(const QStringList &paths);
    void finishMetadataFill(qint64, qint64, qint64, bool);
    void ensureDirectoryScanned(const QString &directory);
    void finishScan(qint64, qint64, qint64, bool);
private:
    ScanIngestService &ingest();
    void finishScanWithoutFingerprints();
    void tracksMarkedMissing(const QStringList &paths, int marked);
    void ingestFailed(quint64 run, const QString &error);
    MainWindow &m_window;
    std::unique_ptr<ScanIngestService> m_ingest;
    // Runs of the service whose failure stops the scan or the fill.
    quint64 m_scanRun = 0;
    quint64 m_fillRun = 0;
    bool m_enumerationIncomplete = false;
    // First database error of the running scan or fill; it stops that producer
    // and is reported once when the run finishes.
    QString m_scanError;
    QString m_fillError;
    // The scan could not read its known tracks and ended before enumeration.
    QString m_fingerprintError;
};
