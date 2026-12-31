#pragma once

#include "scanner/ScanStore.h"

#include "core/ScanRoot.h"
#include "core/Track.h"
#include "native/EventLoop.h"
#include "native/JsonFwd.h"
#include "native/Signal.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

class Database;
class SettingsStore;
class ScanPipeline;

struct ScanProgress {
    std::int64_t enumerated = 0;
    std::int64_t total = 0;
    std::int64_t processed = 0;
    std::int64_t remaining = 0;
    std::string phase;
    bool background = false;
};
struct ScanOutcome {
    std::int64_t enumerated = 0;
    std::int64_t indexed = 0;
    std::int64_t skipped = 0;
    bool canceled = false;
    bool background = false;
    bool enumerationIncomplete = false;
    std::string error;
    bool drained = false;
    std::int64_t deferred = 0;
    std::string priorityRequest = {};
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
    void startScan(const std::string &root, int rootId = 0);
    void scanEnabledSourceDirectories(bool force = false);
    void scanSourceRoots(std::vector<ScanRoot> roots, bool force = false);
    void startMetadataFill(const std::vector<std::string> &paths);
    void requestPriorityMetadata(const std::string &path, const std::string &request);
    void ensureDirectoryScanned(const std::string &directory);
    void setLocalSource(bool local);
    void pumpMetadataFill();
    void resumeFill();
    void discardPendingFill(std::function<void(bool ok, std::string error)> done = {});
    void cancel();
    void shutdown();

    static std::vector<std::string> excludedDirectories(const SettingsStore &settings);
    static muzaiten::native::Json excludedDirectoriesJson(const SettingsStore &settings);
    static void saveExcludedDirectories(SettingsStore &settings, const std::vector<std::string> &patterns,
                                        Database *library = nullptr);
    static void resetExcludedDirectories(SettingsStore &settings, Database *library = nullptr);

    muzaiten::native::Signal<ScanProgress> progress;
    muzaiten::native::Signal<ScanOutcome> finished;
    muzaiten::native::Signal<std::vector<Track>> tracksCommitted;
    muzaiten::native::Signal<std::vector<std::string>> tracksMarkedMissing;
    muzaiten::native::Signal<std::vector<std::string>> tracksMarkedPresent;
    muzaiten::native::Signal<> libraryChanged;
    muzaiten::native::Signal<> playlistsChanged;
    muzaiten::native::Signal<bool> busyChanged;
    muzaiten::native::Signal<> fillStateChanged;
    muzaiten::native::Signal<> stopped;
    muzaiten::native::Signal<std::string, int> notice;

private:
    void cancelInternal(bool userInitiated);
    void setFillPausedPersisted(bool paused);
    void setSettling(bool settling);
    void beginSession();
    void endSessionIfIdle();
    void startNext();
    void startFill(const std::vector<std::string> &paths, const std::string &priorityDirectory, const std::string &request = {});
    void cancelQueuedPriority();
    void scanDirectory(const std::string &root, int rootId);
    std::string scanError() const;
    struct ScanCounts {
        std::int64_t enumerated = 0, indexed = 0, skipped = 0;
    };
    void finishScan(const ScanStore::Run &run, std::int64_t enumerated, std::int64_t indexed, std::int64_t skipped, bool canceled);
    void finishFill(std::int64_t enumerated, std::int64_t indexed, std::int64_t skipped, bool canceled, const std::string &request);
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
    std::vector<ScanRoot> m_pendingRoots;
    std::string m_priorityDirectory;
    std::string m_priorityFile;
    std::string m_priorityRequest;
    std::string m_scanError;
    std::string m_fillError;
    std::string m_fingerprintError;
    std::string m_incomplete;
    std::uint64_t m_scanRun = 0;
    std::uint64_t m_fillRun = 0;
    bool m_rootUnavailable = false;
    bool m_force = false;
    // Counts of a walk that is repeated once to certify its directory.
    std::optional<ScanCounts> m_recheck;
    bool m_local = true;
    bool m_session = false;
    // A scan with unobserved paths cannot hand them to an automatic fill.
    bool m_pauseFill = false;
    bool m_completedRoot = false;
    std::vector<std::string> m_incompleteRoots;
    std::vector<std::string> m_recoveredFolders; // scanned since, inside an incomplete root
    bool m_persistedFillPaused = false;
    bool m_settling = false;
    bool m_continueFill = false;
    std::int64_t m_deferredInSession = 0;
    bool m_stopping = false;
};
