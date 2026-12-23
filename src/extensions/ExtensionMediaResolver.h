#pragma once

#include "extensions/ExtensionTypes.h"
#include "native/Json.h"
#include "player/MediaResolver.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

struct ExtensionMediaHooks {
    using Request = std::function<Async::RequestId(QString, QString, muzaiten::native::Json,
                                                   std::function<void(Async::Result<muzaiten::native::Json>)>, std::uint64_t)>;
    Request request;
    std::function<std::shared_ptr<const ServiceRoutingTable>()> serviceRouting;
    std::function<ServiceRouteResult(const Track &, ServiceRoutingTable::TrackUse)> routeTrack;
    std::function<QString(const Track &, const ServiceRouteResult &)> playbackWaitReason;
    std::function<QString(const ServiceRouteResult &)> routedConnection;
    std::function<Track::PersistedDisplayFields(const Track &)> sharedExtensionDisplay;
    std::function<void(Async::RequestId)> cancel;
    std::function<bool(const QString &extensionId)> hasLeaseGrant;
    std::function<bool(const QString &extensionId)> requiresConnection;
    std::function<bool(const QString &extensionId)> hasConnection;
    std::function<std::optional<ExtensionConnectionRef>(const QString &extensionId)> activeConnection;
    std::function<std::uint64_t(const QString &extensionId)> processGeneration;
    std::function<MediaResolver::PrefetchLimits(const QString &extensionId)> prefetchLimits;
    std::function<bool(const QString &extensionId, QString *errorOut)> canAdmitPlayback;
    std::function<bool(const Track &)> requiresPlaybackAdmission;
    std::function<void(const PlaybackSessionEvent &, MediaResolver::AdmissionDone)> admitPlayback;
    std::function<bool(const PlayableSource &)> sourceIsCurrent;
    std::function<bool(const MediaLease &lease)> registerLease;
    std::function<bool(const PlayableSource &source)> promoteSource;
    std::function<void(const MediaLease &lease)> releaseLease;
    std::function<Async::RequestId(const MediaLease &lease, MediaResolver::CheckDone done)> checkLease;
    std::function<std::optional<std::uint64_t>(const PlayableSource &, bool)> beginRead;
    std::function<void(const QString &, std::uint64_t)> endRead;
    std::function<QStringList(const QString &extensionId)> allowedLocalRoots;
};

class ExtensionMediaResolver final : public MediaResolver {
public:
    explicit ExtensionMediaResolver(ExtensionMediaHooks hooks);
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override;
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose,
                             const QualityPolicy &policy, Done done, std::uint64_t timingAttempt = 0) override;
    Async::RequestId prefetch(const Track &track, int depth, const QualityPolicy &policy, Done done) override;
    PrefetchLimits prefetchLimits(const Track &track) const override;
    void cancel(Async::RequestId request) override;
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const override;
    std::optional<ServiceRouteResult> trackRoute(const Track &track,
        ServiceRoutingTable::TrackUse use = ServiceRoutingTable::TrackUse::Playback) const override;
    std::string playbackWaitReason(const Track &track, const ServiceRouteResult &route) const override;
    std::string routedConnection(const ServiceRouteResult &route) const override;
    std::optional<Track::PersistedDisplayFields> sharedExtensionDisplay(const Track &track) const override;
    bool requiresPlaybackAdmission(const Track &track) const override;
    void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override;
    bool sourceIsCurrent(const PlayableSource &source) const override;
    Async::RequestId checkLease(const MediaLease &lease, CheckDone done) override;
    bool promoteSource(PlayableSource &source) override;
    void releaseLease(const MediaLease &lease) override;
    std::optional<std::uint64_t> beginRead(const PlayableSource &source, bool speculative) override;
    void endRead(const std::string &extensionId, std::uint64_t reservation) override;
    void setLeaseInvalidatedCallback(LeaseInvalidated callback) override;
    void notifyLeaseInvalidated(const QString &extensionId, const QString &connectionId,
                                const QString &leaseId, const QString &reason);
    void setSourceReadinessChangedCallback(SourceReadinessChanged callback) override;
    void notifySourceReadinessChanged(const QString &extensionId, const QString &connectionId,
                                      bool ready, const QString &code = {}, const QString &reason = {});
private:
    Async::RequestId resolveWithDepth(const Track &track, ResolvePurpose purpose, int depth,
                                      const QualityPolicy &policy, Done done, std::uint64_t timingAttempt);
    ExtensionMediaHooks m_hooks;
    LeaseInvalidated m_invalidated;
    SourceReadinessChanged m_sourceReadinessChanged;
};
