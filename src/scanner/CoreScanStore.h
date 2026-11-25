#pragma once

#include "domain/DomainCoordinator.h"
#include "scanner/ScanStore.h"

#include <QPointer>

#include <atomic>
#include <unordered_map>

class Database;

// ScanService owns this adapter on the runtime thread. Each producer gates its
// next delivery on a receipt from the selected generation's Core writer.
class CoreScanStore final : public ScanStore {
public:
    CoreScanStore(muzaiten::domain::CorePath path, Database &configuration);

    void bind(muzaiten::domain::DomainCoordinator &owner);
    void setRootAvailableCallback(std::function<void()> callback) { m_onRootAvailable = std::move(callback); }
    bool ownsFilePlacements() const override { return true; }
    qint64 committedCaptures(quint64 run) const override;
    qint64 deferredCaptures(quint64 run) const override;
    void cancelRun(quint64 run) override;
    QVector<ScanRoot> enabledRoots() const override;
    QStringList pendingPaths(const QString &, int) const override { return {}; }
    int pendingCount() const override { return 0; }
    std::expected<QHash<QString, TrackFingerprint>, QString> fingerprints(const QString &) const override;
    void beginSession() override { m_contentBudget = std::make_shared<std::atomic_uint64_t>(0); }
    void endSession() override { m_contentBudget.reset(); }
    void configurePipeline(ScanPipeline *pipeline, const Run &run,
        const std::shared_ptr<ScanDelivery> &delivery) override;
    void stampRoot(const Run &run, QString error, ScanRootAvailability availability) override;
    void settleBindings(quint64 run, bool completed, std::function<void()> done) override;
    void whenCommitted(std::function<void()> done) override;
    void shutdown() override;
    bool isStopped() const override { return m_stopped; }

    void submitPlaceholders(const Run &, QVector<Track>, std::shared_ptr<ScanDelivery>) override;
    void submitTracks(const Run &, QVector<Track>, std::shared_ptr<ScanDelivery>) override;
    void submitMissing(const Run &, QStringList, std::shared_ptr<ScanDelivery>) override;
    void submitPresent(const Run &, QStringList, std::shared_ptr<ScanDelivery>) override;

private:
    struct EnumeratedRoot;
    using Request = muzaiten::domain::DomainRequest;
    using Token = muzaiten::domain::FileScanToken;
    using Reply = muzaiten::domain::DomainCoordinator::CoreReply;

    void send(quint64 run, muzaiten::domain::CoreCommand command, Reply reply);
    void commitPlacements(quint64 run, const std::shared_ptr<std::optional<Token>> &token,
        const std::shared_ptr<EnumeratedRoot> &walkedRoot,
        std::string root, const std::shared_ptr<ScanDelivery> &delivery,
        ScanFileChanges changes, int remainingRetries);
    void admit(quint64 run, const std::shared_ptr<ScanDelivery> &delivery,
        muzaiten::domain::PendingFileRead file, std::optional<ScanReadWitness> witness,
        std::shared_ptr<const Track> track, std::shared_ptr<const muzaiten::domain::binding::FileContentProof> content,
        std::optional<muzaiten::domain::binding::RootIdentity> rootIdentity);
    void defer(quint64 run, const std::shared_ptr<ScanDelivery> &delivery,
        muzaiten::domain::FileCaptureTarget target);
    void reconcileEvidence();
    void settleBindingsAtCut(quint64 run, bool retry, std::function<void()> done);
    bool enabled(const QString &rule) const;
    void refuse(quint64 run, const std::shared_ptr<ScanDelivery> &delivery, QString error);

    const muzaiten::domain::CorePath m_path;
    Database &m_configuration;
    QPointer<muzaiten::domain::DomainCoordinator> m_owner;
    std::shared_ptr<std::optional<Token>> m_activeRoot;
    std::shared_ptr<EnumeratedRoot> m_enumeratedRoot;
    std::optional<muzaiten::domain::binding::PlacementWalk> m_walk;
    std::unordered_map<std::string, std::optional<ScanFileChange>> m_revalidatedChanges;
    bool m_rootChanged = false;
    bool m_rootChangeUnavailable = false;
    QHash<quint64, Request> m_inFlight;
    struct CaptureCounts { qint64 committed = 0, deferred = 0; };
    QHash<quint64, CaptureCounts> m_counts;
    quint64 m_previousScan = 0, m_previousFill = 0;
    std::shared_ptr<std::atomic_uint64_t> m_contentBudget;
    std::function<void()> m_onRootAvailable;
    bool m_reconcileQueued = false, m_evidenceChanged = false;
    bool m_stopped = false;
};
