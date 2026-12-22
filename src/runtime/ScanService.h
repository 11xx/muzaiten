#pragma once

#include "scanner/ScanStore.h"

#include "core/ScanRoot.h"
#include "core/Track.h"
#include "native/EventLoop.h"
#include <QJsonArray>
#include <QObject>
#include <QStringList>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class Database;
class SettingsStore;
class QThread;
class ScanPipeline;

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
    qint64 deferred = 0;
    QString priorityRequest = {};
};
Q_DECLARE_METATYPE(ScanProgress)
Q_DECLARE_METATYPE(ScanOutcome)

class ScanService final : public QObject {
    Q_OBJECT
public:
    ScanService(std::unique_ptr<ScanStore> store, SettingsStore &settings, QObject *parent = nullptr);
    ~ScanService() override;
    bool running() const;
    bool scanning() const;
    bool idle() const;
    int pendingFillCount() const;
    bool fillPaused() const;
    bool settling() const;
    void startScan(const QString &root, int rootId = 0);
    void scanEnabledSourceDirectories(bool force = false);
    void scanSourceRoots(QVector<ScanRoot> roots, bool force = false);
    void startMetadataFill(const QStringList &paths);
    void requestPriorityMetadata(const QString &path, const QString &request);
    void ensureDirectoryScanned(const QString &directory);
    void setLocalSource(bool local);
    void pumpMetadataFill();
    void resumeFill();
    void discardPendingFill(std::function<void(bool ok, QString error)> done = {});
    void cancel();
    void shutdown();

    static std::vector<std::string> excludedDirectories(const SettingsStore &settings);
    static QJsonArray excludedDirectoriesJson(const SettingsStore &settings);
    static void saveExcludedDirectories(SettingsStore &settings, const std::vector<std::string> &patterns,
                                        Database *library = nullptr);
    static void resetExcludedDirectories(SettingsStore &settings, Database *library = nullptr);
signals:
    void progress(ScanProgress value);
    void finished(ScanOutcome value);
    void tracksCommitted(QVector<Track> tracks);
    void tracksMarkedMissing(QStringList paths);
    void tracksMarkedPresent(QStringList paths);
    void libraryChanged();
    void playlistsChanged();
    void busyChanged(bool busy);
    void fillStateChanged();
    void stopped();
    void notice(QString message, int timeoutMs);
private:
    void cancelInternal(bool userInitiated);
    void setFillPausedPersisted(bool paused);
    void setSettling(bool settling);
    void beginSession();
    void endSessionIfIdle();
    void startNext();
    void startFill(const QStringList &paths, const QString &priorityDirectory, const QString &request = {});
    void cancelQueuedPriority();
    void scanDirectory(const QString &root, int rootId);
    QString scanError() const;
    void finishScan(const ScanStore::Run &run, qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled);
    void finishFill(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled, const QString &request);
    int profile() const;
    std::unique_ptr<ScanStore> m_store;
    SettingsStore &m_settings;
    std::jthread m_scanThread;
    std::jthread m_fillThread;
    std::shared_ptr<ScanPipeline> m_scanOwned;
    std::shared_ptr<ScanPipeline> m_fillOwned;
    ScanPipeline *m_scan = nullptr;
    ScanPipeline *m_fill = nullptr;
    bool m_scanActive = false;
    bool m_fillActive = false;
    muzaiten::native::AliveGuard m_alive;
    QVector<ScanRoot> m_pendingRoots;
    QString m_priorityDirectory;
    QString m_priorityFile;
    QString m_priorityRequest;
    QString m_scanError;
    QString m_fillError;
    QString m_fingerprintError;
    QString m_incomplete;
    quint64 m_scanRun = 0;
    quint64 m_fillRun = 0;
    bool m_rootUnavailable = false;
    bool m_force = false;
    bool m_local = true;
    bool m_session = false;
    // A scan with unobserved paths cannot hand them to an automatic fill.
    bool m_pauseFill = false;
    bool m_persistedFillPaused = false;
    bool m_settling = false;
    bool m_continueFill = false;
    qint64 m_deferredInSession = 0;
    bool m_stopping = false;
};
