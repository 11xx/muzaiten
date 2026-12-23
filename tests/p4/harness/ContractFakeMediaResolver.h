#pragma once

#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"

#include <QHash>
#include <QSet>
#include <QString>
#include <QVector>

namespace muzaiten::p4 {

// Deterministic MediaResolver fake with manual control over resolve(),
// admitPlayback(), checkLease(), lease invalidation, routing, and leak tracking.
class ContractFakeMediaResolver final : public MediaResolver {
public:
    struct ResolveRequest {
        Async::RequestId id = 0;
        Track track;
        ResolvePurpose purpose = ResolvePurpose::Play;
        QualityPolicy policy;
        quint64 timingAttempt = 0;
        Done done;
        bool completed = false;
    };

    struct AdmissionRequest {
        PlaybackSessionEvent event;
        AdmissionDone done;
        bool completed = false;
    };

    struct LeaseCheckRequest {
        Async::RequestId id = 0;
        MediaLease lease;
        CheckDone done;
        bool completed = false;
    };

    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override;
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose,
                             const QualityPolicy &policy, Done done, std::uint64_t timingAttempt = 0) override;
    void cancel(Async::RequestId request) override;

    bool requiresPlaybackAdmission(const Track &track) const override;
    void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override;
    bool sourceIsCurrent(const PlayableSource &source) const override;
    Async::RequestId checkLease(const MediaLease &lease, CheckDone done) override;
    void releaseLease(const MediaLease &lease) override;
    std::optional<std::uint64_t> beginRead(const PlayableSource &source, bool speculative) override;
    void endRead(const std::string &extensionId, std::uint64_t reservation) override;
    void setLeaseInvalidatedCallback(LeaseInvalidated callback) override;
    std::optional<ServiceRouteResult> trackRoute(
        const Track &track,
        ServiceRoutingTable::TrackUse use = ServiceRoutingTable::TrackUse::Playback) const override;
    std::string playbackWaitReason(const Track &track, const ServiceRouteResult &route) const override;

    // Test controls
    PlayableSource makeSourceFor(const Track &track, qint64 expiresAtMs = 0,
                                 const QString &extensionId = QStringLiteral("example.provider"),
                                 const QString &connectionId = QStringLiteral("conn-1"));
    bool completeResolve(Async::RequestId id, std::optional<PlayableSource> source = std::nullopt,
                         qint64 expiresAtMs = 0);
    bool failResolve(Async::RequestId id, const Async::Error &error);
    bool completeAdmission(int index, bool ok, const QString &error = {});
    bool completeLeaseCheck(Async::RequestId id, bool ok, qint64 expiresAtMs = 0);
    void fireLeaseInvalidated(const QString &extensionId, const QString &connectionId,
                              const QString &leaseId, const QString &reason);
    void setSourceCurrent(bool current) { m_sourceCurrent = current; }
    void setRouteResult(const QString &path, ServiceRouteResult route);
    void clearRouteResult(const QString &path);
    void setPlaybackWaitReason(const QString &path, const QString &reason);

    // Leak and call assertions
    int resolveCountByPurpose(ResolvePurpose purpose) const;
    bool hasLeakedLeases() const { return !activeLeases.isEmpty(); }
    bool hasLeakedReadReservations() const { return !activeReadReservations.isEmpty(); }

    // Modes
    bool autoResolve = false;
    bool requireAdmission = false;
    bool holdAdmissions = false;
    bool holdLeaseChecks = false;

    // Recorded history
    QVector<ResolveRequest> resolveRequests;
    QSet<Async::RequestId> cancelledRequests;
    QVector<AdmissionRequest> admissionRequests;
    QVector<LeaseCheckRequest> leaseCheckRequests;
    QHash<QString, MediaLease> activeLeases;
    QVector<MediaLease> releasedLeases;
    QSet<quint64> activeReadReservations;

private:
    Async::RequestId m_nextRequestId = 0;
    quint64 m_nextLeaseNumber = 0;
    quint64 m_nextReservation = 0;
    bool m_sourceCurrent = true;
    QHash<QString, ServiceRouteResult> m_routesByPath;
    QHash<QString, QString> m_waitReasonsByPath;
    LeaseInvalidated m_leaseInvalidated;
};

} // namespace muzaiten::p4
