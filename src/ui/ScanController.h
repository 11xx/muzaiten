#pragma once

#include <QObject>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>

#include "core/ScanRoot.h"
#include "core/Track.h"

class MainWindow;
class ScanDelivery;

class ScanController final : public QObject {
public:
    explicit ScanController(MainWindow &window);
    void startScan(const QString &rootPath);
    void startScan(const QString &rootPath, int scanRootId);
    void scanEnabledSourceDirectories();
    void forceRescanEnabledSourceDirectories();
    void scanSourceRoots(const QVector<ScanRoot> &roots);
    void startNextQueuedSourceScan();
    void cancelScan();
    // Commits one tag batch; returns the database error, empty on success.
    QString ingestScanBatch(const QVector<Track> &tracks);
    void ingestEnumeratedPlaceholders(const QVector<Track> &tracks);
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
    void markScannedTracksMissing(const QStringList &paths);
private:
    void finishScanWithoutFingerprints();
    // Stores one tag batch and releases its delivery slot. Returns false when
    // the batch failed: `error` holds the failure and the delivery is closed.
    bool receiveTagBatch(const QVector<Track> &tracks, ScanDelivery &delivery, QString &error);
    MainWindow &m_window;
    bool m_enumerationIncomplete = false;
    // First database error of the running scan or fill; it stops that producer
    // and is reported once when the run finishes.
    QString m_scanError;
    QString m_fillError;
    // The scan could not read its known tracks and ended before enumeration.
    QString m_fingerprintError;
    std::shared_ptr<ScanDelivery> m_scanDelivery;
};
