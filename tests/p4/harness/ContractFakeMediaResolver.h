#pragma once

#include "player/MediaResolver.h"
#include "player/PlaybackSessionEvent.h"

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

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
        std::uint64_t timingAttempt = 0;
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
    PlayableSource makeSourceFor(const Track &track, std::int64_t expiresAtMs = 0,
                                 const std::string &extensionId = "example.provider",
                                 const std::string &connectionId = "conn-1");
    bool completeResolve(Async::RequestId id, std::optional<PlayableSource> source = std::nullopt,
                         std::int64_t expiresAtMs = 0);
    bool failResolve(Async::RequestId id, const Async::Error &error);
    bool completeAdmission(int index, bool ok, const std::string &error = {});
    bool completeLeaseCheck(Async::RequestId id, bool ok, std::int64_t expiresAtMs = 0);
    void fireLeaseInvalidated(const std::string &extensionId, const std::string &connectionId,
                              const std::string &leaseId, const std::string &reason);
    void setSourceCurrent(bool current) { m_sourceCurrent = current; }
    void setRouteResult(const std::string &path, ServiceRouteResult route);
    void clearRouteResult(const std::string &path);
    void setPlaybackWaitReason(const std::string &path, const std::string &reason);

    // Leak and call assertions
    int resolveCountByPurpose(ResolvePurpose purpose) const;
    bool hasLeakedLeases() const { return !activeLeases.empty(); }
    bool hasLeakedReadReservations() const { return !activeReadReservations.empty(); }

    // Modes
    bool autoResolve = false;
    bool requireAdmission = false;
    bool holdAdmissions = false;
    bool holdLeaseChecks = false;

    // Recorded history
    std::vector<ResolveRequest> resolveRequests;
    std::unordered_set<Async::RequestId> cancelledRequests;
    std::vector<AdmissionRequest> admissionRequests;
    std::vector<LeaseCheckRequest> leaseCheckRequests;
    std::unordered_map<std::string, MediaLease> activeLeases;
    std::vector<MediaLease> releasedLeases;
    std::unordered_set<std::uint64_t> activeReadReservations;

private:
    Async::RequestId m_nextRequestId = 0;
    std::uint64_t m_nextLeaseNumber = 0;
    std::uint64_t m_nextReservation = 0;
    bool m_sourceCurrent = true;
    std::unordered_map<std::string, ServiceRouteResult> m_routesByPath;
    std::unordered_map<std::string, std::string> m_waitReasonsByPath;
    LeaseInvalidated m_leaseInvalidated;
};

} // namespace muzaiten::p4
