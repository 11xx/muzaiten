#pragma once

#include "app/AppPaths.h"
#include "domain/Checkpoint.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>

// Runtime-thread owner for the explicitly selected installation's recovery job.
class RecoveryFolder final {
public:
    RecoveryFolder(muzaiten::domain::DomainCoordinator &owner, AppPaths::Profile profile);
    ~RecoveryFolder();

    muzaiten::native::Json status() const;
    std::string choose(const std::string &directory);
    // The archive that a chosen directory stands for: itself, or the one inside it.
    static std::filesystem::path archiveAt(const std::filesystem::path &directory);
    std::string decline();
    void retry();
    // A search of the folder that did not find the last point ends the claim that
    // the library is protected. It began when `last` was that point.
    void searched(const std::string &folder, const muzaiten::native::Json &last,
                  const muzaiten::domain::CoreResult<muzaiten::domain::CheckpointRecoveryScan> &found);
    std::string exportFile(const std::string &path);
    void cancel();
    void stop();
    void setBulkActivity(bool active);

    // Publishes a verified companion UI configuration snapshot under <recoveryFolder>/ui-config/.
    static bool snapshotUiConfig(const AppPaths::Profile &sourceProfile, const std::string &recoveryFolder,
                                 std::string *error = nullptr);
    // Verifies every entry in <recoveryFolder>/ui-config/manifest.json before atomically restoring it.
    static bool restoreUiConfigSnapshot(const std::string &recoveryFolder, const AppPaths::Profile &targetProfile,
                                        std::string *error = nullptr);

    muzaiten::native::Signal<> changed;
    // What the listener has to hear about failing copies, or nothing. It stays
    // until warningGiven() reports that a window received it.
    std::string pendingWarning() const;
    void warningGiven();

private:
    void prepareForSleep(bool sleeping);

    struct SleepMonitor;
    using Cut = muzaiten::domain::PairedCut;
    void observe(const Cut &cut);
    void ensureInotify();
    void closeInotify();
    void handleInotifyReadable();
    void watchDestination();
    void setMountWatchEnabled(bool enabled);
    bool refreshFileVersions();
    void destinationChanged(bool recheck = false);
    void markDirty(bool immediate = false);
    void resetFailureBackoff();
    // What the last copy held, to recognize a library and files without a change.
    std::optional<muzaiten::domain::CheckpointKnown> knownPoint() const;
    void restoreFailures(std::int64_t minimumWaitMs);
    void recordFailure(const muzaiten::domain::CoreError &error, bool temporary);
    std::string failureText() const;
    void schedule();
    void start();
    void finish(muzaiten::domain::CoreResult<muzaiten::domain::CheckpointOutcome> result);
    bool save(const muzaiten::native::Json &choice);
    muzaiten::domain::CoreResult<muzaiten::domain::CheckpointDirectoryIdentity> destination() const;
    bool current() const;

    muzaiten::domain::DomainCoordinator &m_owner;
    const AppPaths::Profile m_profile;
    const std::string m_choiceFile;
    muzaiten::native::Json m_choice = muzaiten::native::Json::object();
    muzaiten::native::Json m_lastPoint = muzaiten::native::Json::object();
    std::optional<Cut> m_live;
    std::optional<Cut> m_verified;
    std::optional<muzaiten::domain::DomainRequest> m_job;
    std::string m_error;
    std::string m_exportMessage;
    bool m_exporting = false;
    bool m_cancelled = false;
    bool m_cancelRequested = false;
    bool m_unavailable = false;
    bool m_readFilesAgain = false;
    bool m_bulkActive = false;
    bool m_stopped = false;
    int m_consecutiveFailures = 0;
    muzaiten::native::ElapsedTimer m_clock;
    std::optional<std::int64_t> m_firstDirty;
    std::int64_t m_latestDirty = 0;
    std::int64_t m_retryAfter = 0;
    // When a folder that did not answer is checked again.
    std::optional<std::int64_t> m_recheckAt;
    std::int64_t m_startedAt = 0;
    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::NativeTimer m_timer;
    int m_inotifyFd = -1;
    bool m_inotifyWatched = false;
    std::map<std::string, int> m_watchedFiles;
    std::map<std::string, int> m_watchedDirs;
    std::map<std::filesystem::path, std::optional<ScanReadWitness>> m_fileVersions;
    int m_mounts = -1;
    bool m_mountWatched = false;
    std::unique_ptr<SleepMonitor> m_sleepMonitor;
    muzaiten::native::AliveGuard m_alive;
};
