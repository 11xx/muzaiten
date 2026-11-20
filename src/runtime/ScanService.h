#pragma once

#include "app/StoreFile.h"

#include "core/ScanRoot.h"
#include "core/Track.h"
#include <QObject>
#include <QStringList>
#include <memory>

class Database;
class PlaylistDatabase;
class SettingsStore;
class QThread;
class ScanPipeline;
class ScanIngestService;

struct ScanProgress {
    qint64 enumerated = 0;
    qint64 total = 0;
    qint64 processed = 0;
    qint64 remaining = 0;
    QString phase;
    bool background = false;
};
struct ScanOutcome {
    qint64 enumerated = 0;
    qint64 indexed = 0;
    qint64 skipped = 0;
    bool canceled = false;
    bool background = false;
    bool enumerationIncomplete = false;
    QString error;
    bool drained = false;
};
Q_DECLARE_METATYPE(ScanProgress)
Q_DECLARE_METATYPE(ScanOutcome)

class ScanService final : public QObject {
    Q_OBJECT
public:
    ScanService(StoreFile databasePath, Database &database, PlaylistDatabase &playlists,
                SettingsStore &settings, QObject *parent = nullptr);
    ~ScanService() override;
    bool running() const;
    bool scanning() const;
    bool idle() const;
    void startScan(const QString &root, int rootId = 0);
    void scanEnabledSourceDirectories(bool force = false);
    void scanSourceRoots(QVector<ScanRoot> roots, bool force = false);
    void startMetadataFill(const QStringList &paths);
    void ensureDirectoryScanned(const QString &directory);
    void setLocalSource(bool local);
    void pumpMetadataFill();
    void cancel();
    void shutdown();
signals:
    void progress(ScanProgress value);
    void finished(ScanOutcome value);
    void tracksCommitted(QVector<Track> tracks);
    void tracksMarkedMissing(QStringList paths);
    void libraryChanged();
    void playlistsChanged();
    void busyChanged(bool busy);
    void stopped();
    void notice(QString message, int timeoutMs);
private:
    ScanIngestService &ingest();
    void beginSession();
    void endSessionIfIdle();
    void startNext();
    void finishScan(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled);
    void finishFill(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled);
    int profile() const;
    StoreFile m_databasePath;
    Database &m_database;
    PlaylistDatabase &m_playlists;
    SettingsStore &m_settings;
    std::unique_ptr<ScanIngestService> m_ingest;
    QThread *m_scanThread = nullptr;
    QThread *m_fillThread = nullptr;
    ScanPipeline *m_scan = nullptr;
    ScanPipeline *m_fill = nullptr;
    QVector<ScanRoot> m_pendingRoots;
    QString m_priorityDirectory;
    QString m_scanError;
    QString m_fillError;
    QString m_fingerprintError;
    QString m_root;
    int m_rootId = 0;
    quint64 m_scanRun = 0;
    quint64 m_fillRun = 0;
    bool m_force = false;
    bool m_local = true;
    bool m_session = false;
    bool m_incomplete = false;
    bool m_stopping = false;
};
