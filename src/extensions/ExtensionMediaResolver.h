#pragma once

#include "extensions/ExtensionTypes.h"
#include "native/Json.h"
#include "player/MediaResolver.h"

#include <functional>
#include <optional>

struct ExtensionMediaHooks {
    using Request = std::function<Async::RequestId(QString, QString, muzaiten::native::Json,
                                                   std::function<void(Async::Result<muzaiten::native::Json>)>, quint64)>;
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
    std::function<quint64(const QString &extensionId)> processGeneration;
    std::function<MediaResolver::PrefetchLimits(const QString &extensionId)> prefetchLimits;
    std::function<bool(const QString &extensionId, QString *errorOut)> canAdmitPlayback;
    std::function<bool(const Track &)> requiresPlaybackAdmission;
    std::function<void(const PlaybackSessionEvent &, MediaResolver::AdmissionDone)> admitPlayback;
    std::function<bool(const PlayableSource &)> sourceIsCurrent;
    std::function<bool(const MediaLease &lease)> registerLease;
    std::function<bool(const PlayableSource &source)> promoteSource;
    std::function<void(const MediaLease &lease)> releaseLease;
    std::function<Async::RequestId(const MediaLease &lease, MediaResolver::CheckDone done)> checkLease;
    std::function<std::optional<quint64>(const PlayableSource &, bool)> beginRead;
    std::function<void(const QString &, quint64)> endRead;
    std::function<QStringList(const QString &extensionId)> allowedLocalRoots;
};

class ExtensionMediaResolver final : public MediaResolver {
public:
    explicit ExtensionMediaResolver(ExtensionMediaHooks hooks);
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) override;
    Async::RequestId resolve(const Track &track, ResolvePurpose purpose,
                             const QualityPolicy &policy, Done done, quint64 timingAttempt = 0) override;
    Async::RequestId prefetch(const Track &track, int depth, const QualityPolicy &policy, Done done) override;
    PrefetchLimits prefetchLimits(const Track &track) const override;
    void cancel(Async::RequestId request) override;
    std::shared_ptr<const ServiceRoutingTable> serviceRouting() const override;
    std::optional<ServiceRouteResult> trackRoute(const Track &track,
        ServiceRoutingTable::TrackUse use = ServiceRoutingTable::TrackUse::Playback) const override;
    QString playbackWaitReason(const Track &track, const ServiceRouteResult &route) const override;
    QString routedConnection(const ServiceRouteResult &route) const override;
    std::optional<Track::PersistedDisplayFields> sharedExtensionDisplay(const Track &track) const override;
    bool requiresPlaybackAdmission(const Track &track) const override;
    void admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done) override;
    bool sourceIsCurrent(const PlayableSource &source) const override;
    Async::RequestId checkLease(const MediaLease &lease, CheckDone done) override;
    bool promoteSource(PlayableSource &source) override;
    void releaseLease(const MediaLease &lease) override;
    std::optional<quint64> beginRead(const PlayableSource &source, bool speculative) override;
    void endRead(const QString &extensionId, quint64 reservation) override;
    void setLeaseInvalidatedCallback(LeaseInvalidated callback) override;
    void notifyLeaseInvalidated(const QString &extensionId, const QString &connectionId,
                                const QString &leaseId, const QString &reason);
    void setSourceReadinessChangedCallback(SourceReadinessChanged callback) override;
    void notifySourceReadinessChanged(const QString &extensionId, const QString &connectionId,
                                      bool ready, const QString &code = {}, const QString &reason = {});
private:
    Async::RequestId resolveWithDepth(const Track &track, ResolvePurpose purpose, int depth,
                                      const QualityPolicy &policy, Done done, quint64 timingAttempt);
    ExtensionMediaHooks m_hooks;
    LeaseInvalidated m_invalidated;
    SourceReadinessChanged m_sourceReadinessChanged;
};
