#pragma once

#include "domain/DomainCoordinator.h"
#include "scanner/ScanStore.h"

#include <QPointer>

class Database;

// ScanService owns this adapter on the runtime thread. Each producer gates its
// next delivery on a receipt from the selected generation's Core writer.
class CoreScanStore final : public ScanStore {
public:
    CoreScanStore(muzaiten::domain::CorePath path, Database &configuration);

    void bind(muzaiten::domain::DomainCoordinator &owner);
    bool ownsFilePlacements() const override { return true; }
    qint64 committedCaptures(quint64 run) const override;
    qint64 deferredCaptures(quint64 run) const override;
    void cancelRun(quint64 run) override;
    QVector<ScanRoot> enabledRoots() const override;
    QStringList pendingPaths(const QString &, int) const override { return {}; }
    int pendingCount() const override { return 0; }
    std::expected<QHash<QString, TrackFingerprint>, QString> fingerprints(const QString &) const override;
    void beginSession() override {}
    void endSession() override {}
    void configurePipeline(ScanPipeline *pipeline, const Run &run,
        const std::shared_ptr<ScanDelivery> &delivery) override;
    void stampRoot(const Run &run, QString error, ScanRootAvailability availability) override;
    void whenCommitted(std::function<void()> done) override;
    void shutdown() override;
    bool isStopped() const override { return m_stopped; }

    void submitPlaceholders(const Run &, QVector<Track>, std::shared_ptr<ScanDelivery>) override;
    void submitTracks(const Run &, QVector<Track>, std::shared_ptr<ScanDelivery>) override;
    void submitMissing(const Run &, QStringList, std::shared_ptr<ScanDelivery>) override;
    void submitPresent(const Run &, QStringList, std::shared_ptr<ScanDelivery>) override;

private:
    using Request = muzaiten::domain::DomainRequest;
    using Token = muzaiten::domain::FileScanToken;
    using Reply = muzaiten::domain::DomainCoordinator::CoreReply;

    void send(quint64 run, muzaiten::domain::CoreCommand command, Reply reply);
    void admit(quint64 run, const std::shared_ptr<ScanDelivery> &delivery,
        muzaiten::domain::PendingFileRead file, std::optional<ScanReadWitness> witness,
        std::shared_ptr<const Track> track);
    void defer(quint64 run, const std::shared_ptr<ScanDelivery> &delivery,
        muzaiten::domain::FileCaptureTarget target);
    void refuse(quint64 run, const std::shared_ptr<ScanDelivery> &delivery, QString error);

    const muzaiten::domain::CorePath m_path;
    Database &m_configuration;
    QPointer<muzaiten::domain::DomainCoordinator> m_owner;
    std::shared_ptr<std::optional<Token>> m_activeRoot;
    QHash<quint64, Request> m_inFlight;
    struct CaptureCounts { qint64 committed = 0, deferred = 0; };
    QHash<quint64, CaptureCounts> m_counts;
    bool m_stopped = false;
};
