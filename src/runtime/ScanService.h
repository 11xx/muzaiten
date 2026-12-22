#pragma once

#include "scanner/ScanStore.h"

#include "core/ScanRoot.h"
#include "core/Track.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"
#include <QStringList>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class Database;
class SettingsStore;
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

class ScanService final {
public:
    ScanService(std::unique_ptr<ScanStore> store, SettingsStore &settings);
    ~ScanService();

    ScanService(const ScanService &) = delete;
    ScanService &operator=(const ScanService &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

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
    static muzaiten::native::Json excludedDirectoriesJson(const SettingsStore &settings);
    static void saveExcludedDirectories(SettingsStore &settings, const std::vector<std::string> &patterns,
                                        Database *library = nullptr);
    static void resetExcludedDirectories(SettingsStore &settings, Database *library = nullptr);

    muzaiten::native::Signal<ScanProgress> progress;
    muzaiten::native::Signal<ScanOutcome> finished;
    muzaiten::native::Signal<QVector<Track>> tracksCommitted;
    muzaiten::native::Signal<QStringList> tracksMarkedMissing;
    muzaiten::native::Signal<QStringList> tracksMarkedPresent;
    muzaiten::native::Signal<> libraryChanged;
    muzaiten::native::Signal<> playlistsChanged;
    muzaiten::native::Signal<bool> busyChanged;
    muzaiten::native::Signal<> fillStateChanged;
    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<QString, int> notice;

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
