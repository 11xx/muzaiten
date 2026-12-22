#pragma once

#include "app/AppPaths.h"
#include "domain/Checkpoint.h"
#include "native/Deadline.h"

#include <QJsonObject>
#include <QTimer>

#include <map>
#include <memory>
#include <string>

class QSocketNotifier;

// Runtime-thread owner for the explicitly selected installation's recovery job.
class RecoveryFolder final : public QObject {
    Q_OBJECT
public:
    RecoveryFolder(muzaiten::domain::DomainCoordinator &owner, AppPaths::Profile profile, QObject *parent);
    ~RecoveryFolder() override;

    QJsonObject status() const;
    QString choose(const QString &parent);
    QString decline();
    void retry();
    QString exportFile(const QString &path);
    void cancel();
    void stop();
    void setBulkActivity(bool active);

    // Publishes a verified companion UI configuration snapshot under <recoveryFolder>/ui-config/.
    static bool snapshotUiConfig(const AppPaths::Profile &sourceProfile, const QString &recoveryFolder,
                                 QString *error = nullptr);
    // Verifies every entry in <recoveryFolder>/ui-config/manifest.json before atomically restoring it.
    static bool restoreUiConfigSnapshot(const QString &recoveryFolder, const AppPaths::Profile &targetProfile,
                                        QString *error = nullptr);

signals:
    void changed();

private slots:
    void prepareForSleep(bool sleeping);

private:
    struct SleepMonitor;
    using Cut = muzaiten::domain::PairedCut;
    void observe(const Cut &cut);
    void ensureInotify();
    void closeInotify();
    void handleInotifyReadable();
    void watchDestination();
    bool refreshFileVersions();
    void destinationChanged();
    void markDirty(bool immediate = false);
    void resetFailureBackoff();
    void schedule();
    void start();
    void finish(muzaiten::domain::CoreResult<muzaiten::domain::CheckpointOutcome> result);
    bool save(const QJsonObject &choice);
    muzaiten::domain::CoreResult<muzaiten::domain::CheckpointDirectoryIdentity> destination() const;
    bool current() const;

    muzaiten::domain::DomainCoordinator &m_owner;
    const AppPaths::Profile m_profile;
    const QString m_choiceFile;
    QJsonObject m_choice;
    QJsonObject m_lastPoint;
    std::optional<Cut> m_live;
    std::optional<Cut> m_verified;
    std::optional<muzaiten::domain::DomainRequest> m_job;
    QString m_error;
    QString m_exportMessage;
    bool m_exporting = false;
    bool m_cancelled = false;
    bool m_unavailable = false;
    bool m_pausedOnFailure = false;
    bool m_bulkActive = false;
    bool m_stopped = false;
    int m_consecutiveFailures = 0;
    muzaiten::native::ElapsedTimer m_clock;
    std::optional<qint64> m_firstDirty;
    qint64 m_latestDirty = 0;
    qint64 m_retryAfter = 0;
    QTimer m_timer;
    int m_inotifyFd = -1;
    QSocketNotifier *m_inotifyNotifier = nullptr;
    std::map<std::string, int> m_watchedFiles;
    std::map<std::string, int> m_watchedDirs;
    std::map<std::filesystem::path, std::optional<ScanReadWitness>> m_fileVersions;
    int m_mounts = -1;
    QSocketNotifier *m_mountWatch = nullptr;
    std::unique_ptr<SleepMonitor> m_sleepMonitor;
    muzaiten::native::AliveGuard m_alive;
};
