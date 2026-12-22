#pragma once

#include "extensions/ServiceRouting.h"

#include "core/AsyncResult.h"
#include "core/JsonQt.h"
#include "core/StreamRepresentation.h"
#include "core/Track.h"

#include <functional>
#include <optional>

enum class ResolvePurpose { Play, PrepareNext, Revalidate, Prefetch };

struct MediaRendition {
    QString codec;
    int bitDepth = 0;
    int sampleRateHz = 0;
    int channels = 0;
    int bitrateKbps = 0;

    void setDisplayProperties(Track &track) const
    {
        track.codec = codec;
        track.bitDepth = bitDepth;
        track.sampleRateHz = sampleRateHz;
        track.channels = channels;
        track.bitrateKbps = bitrateKbps;
    }

    bool isEmpty() const
    {
        return codec.isEmpty() && bitDepth == 0 && sampleRateHz == 0 && channels == 0 && bitrateKbps == 0;
    }
    bool satisfiesStrict(const MediaRendition &required) const
    {
        if (!required.codec.isEmpty() && codec.compare(required.codec, Qt::CaseInsensitive) != 0) return false;
        if (required.bitDepth > 0 && bitDepth != required.bitDepth) return false;
        if (required.sampleRateHz > 0 && sampleRateHz != required.sampleRateHz) return false;
        if (required.channels > 0 && channels != required.channels) return false;
        if (required.bitrateKbps > 0 && bitrateKbps != required.bitrateKbps) return false;
        return true;
    }
    muzaiten::native::Json toJson() const
    {
        muzaiten::native::Json out = muzaiten::native::Json::object();
        if (!codec.isEmpty()) out["codec"] = muzaiten::jsonqt::jstr(codec);
        if (bitDepth > 0) out["bit_depth"] = bitDepth;
        if (sampleRateHz > 0) out["sample_rate_hz"] = sampleRateHz;
        if (channels > 0) out["channels"] = channels;
        if (bitrateKbps > 0) out["bitrate_kbps"] = bitrateKbps;
        return out;
    }
    static std::optional<MediaRendition> fromJson(const muzaiten::native::Json &obj)
    {
        if (!obj.is_object()) return {};
        MediaRendition out;
        if (const auto *v = muzaiten::native::findField(obj, "codec"); v != nullptr) {
            if (!v->is_string()) return {};
            const QString s = muzaiten::jsonqt::qstrVal(*v);
            if (s.isEmpty() || s.size() > 64 || s.contains(QChar::Null) || s.contains(QStringLiteral("://"))) return {};
            out.codec = s;
        }
        const auto posInt = [&](std::string_view key, int &target) {
            const auto *v = muzaiten::native::findField(obj, key);
            if (v == nullptr) return true;
            const auto n = muzaiten::native::getInt64(*v);
            if (!n.has_value() || *n <= 0 || *n > 100000000) return false;
            target = static_cast<int>(*n);
            return true;
        };
        if (!posInt("bit_depth", out.bitDepth)
            || !posInt("sample_rate_hz", out.sampleRateHz)
            || !posInt("channels", out.channels)
            || !posInt("bitrate_kbps", out.bitrateKbps))
            return {};
        return out;
    }
    bool operator==(const MediaRendition &) const = default;
};

struct QualityPolicy {
    enum class Mode { BestAvailable, Strict };
    Mode mode = Mode::BestAvailable;
    MediaRendition requested;

    muzaiten::native::Json toJson() const
    {
        muzaiten::native::Json out{{"mode", mode == Mode::Strict ? "strict" : "best"}};
        if (!requested.isEmpty()) out["rendition"] = requested.toJson();
        return out;
    }
    bool operator==(const QualityPolicy &) const = default;
};

struct MediaArtworkRef {
    QString ref;
    QString sha256;
    int width = 0;
    int height = 0;
    QString attribution;
    bool provisional = false;

    bool isEmpty() const { return ref.isEmpty() && attribution.isEmpty(); }
    bool operator==(const MediaArtworkRef &) const = default;
};

// Live-only process-scoped lease correlation. Never persisted to Core, History,
// settings, or queue snapshots.
struct MediaLease {
    QString extensionId;
    QString leaseId;
    QString occurrenceId;
    QString connectionId;
    qint64 connectionGeneration = 0;
    quint64 processGeneration = 0;
    qint64 expiresAtMs = 0;
    bool speculative = false;

    bool valid() const { return !extensionId.isEmpty() && !leaseId.isEmpty(); }
    bool operator==(const MediaLease &) const = default;
};

struct LeaseCheckResult {
    qint64 expiresAtMs = 0;
};

struct ResolvedTrackMetadata {
    QString title;
    QString artist;
    QString album;
    QString albumArtist;
    QString date;
    QString isrc;
    QString likeStatus;
    QString albumKey;
    QString artistKey;
    qint64 durationMs = 0;
    int trackNumber = 0;
    int discNumber = 0;

    bool isEmpty() const
    {
        return title.isEmpty() && artist.isEmpty() && album.isEmpty() && albumArtist.isEmpty()
            && date.isEmpty() && isrc.isEmpty() && likeStatus.isEmpty()
            && albumKey.isEmpty() && artistKey.isEmpty()
            && durationMs <= 0 && trackNumber <= 0 && discNumber <= 0;
    }
    bool operator==(const ResolvedTrackMetadata &) const = default;
};

struct PlayableSource {
    QString url;
    qint64 expiresAtMs = 0;
    muzaiten::native::Json reportContext = muzaiten::native::Json::object();
    bool local = true;
    MediaLease lease;
    QString extensionId;
    quint64 processGeneration = 0;
    MediaRendition requestedRendition;
    MediaRendition actualRendition;
    std::optional<bool> renditionVerified;
    QString deliveryKind;
    StreamRepresentation representation;
    MediaArtworkRef artwork;
    QString sourceAttribution;
    ResolvedTrackMetadata metadata;
    QString listingId;
    QString connectionId;
    qint64 connectionGeneration = 0;
    // Live identity of the resolved queue source, including unleased media.
    QString mediaPath, queueOccurrenceId;
    quint64 timingAttempt = 0;

    std::optional<MediaRendition> unverifiedRenditionFor(const Track &track) const
    {
        if (renditionVerified == false && !queueOccurrenceId.isEmpty()
            && queueOccurrenceId == track.queueOccurrenceId && track.hasServiceSource())
            return actualRendition;
        return std::nullopt;
    }
};

struct PlaybackSessionEvent;

class MediaResolver {
public:
    struct PrefetchLimits {
        int maxDepth = 1;
        int intervalMs = 0;
    };
    using Done = std::function<void(Async::Result<PlayableSource>)>;
    using CheckDone = std::function<void(Async::Result<LeaseCheckResult>)>;
    using LeaseInvalidated = std::function<void(const QString &extensionId, const QString &connectionId,
                                                const QString &leaseId, const QString &reason)>;
    using SourceReadinessChanged = std::function<void(const QString &extensionId, const QString &connectionId,
                                                      bool ready, const QString &code, const QString &reason)>;

    virtual ~MediaResolver() = default;
    virtual Async::RequestId resolve(const Track &track, ResolvePurpose purpose, Done done) = 0;
    virtual Async::RequestId resolve(const Track &track, ResolvePurpose purpose,
                                     const QualityPolicy &policy, Done done, quint64 timingAttempt = 0)
    {
        Q_UNUSED(policy);
        Q_UNUSED(timingAttempt);
        return resolve(track, purpose, std::move(done));
    }
    virtual Async::RequestId prefetch(const Track &track, int depth, const QualityPolicy &policy, Done done)
    {
        Q_UNUSED(depth);
        return resolve(track, ResolvePurpose::Prefetch, policy, std::move(done));
    }
    virtual PrefetchLimits prefetchLimits(const Track &) const { return {}; }
    virtual std::shared_ptr<const ServiceRoutingTable> serviceRouting() const { return nullptr; }
    virtual std::optional<ServiceRouteResult> trackRoute(
        const Track &, ServiceRoutingTable::TrackUse = ServiceRoutingTable::TrackUse::Playback) const { return std::nullopt; }
    virtual QString playbackWaitReason(const Track &, const ServiceRouteResult &) const { return {}; }
    virtual QString routedConnection(const ServiceRouteResult &route) const { return route.connectionId; }
    virtual std::optional<Track::PersistedDisplayFields> sharedExtensionDisplay(const Track &) const { return std::nullopt; }
    using AdmissionDone = std::function<void(bool, QString)>;
    virtual void cancel(Async::RequestId request) = 0;
    virtual bool requiresPlaybackAdmission(const Track &) const { return false; }
    virtual void admitPlayback(const PlaybackSessionEvent &, AdmissionDone done) { done(true, {}); }
    virtual bool sourceIsCurrent(const PlayableSource &) const { return true; }
    virtual Async::RequestId checkLease(const MediaLease &lease, CheckDone done)
    {
        if (done) {
            Async::Result<LeaseCheckResult> result;
            result.status = Async::Status::Ok;
            result.value = LeaseCheckResult{lease.expiresAtMs};
            done(std::move(result));
        }
        return 0;
    }
    virtual bool promoteSource(PlayableSource &source) { source.lease.speculative = false; return true; }
    virtual void releaseLease(const MediaLease &lease) { Q_UNUSED(lease); }
    virtual std::optional<quint64> beginRead(const PlayableSource &source, bool speculative)
    {
        Q_UNUSED(source);
        Q_UNUSED(speculative);
        return std::nullopt;
    }
    virtual void endRead(const QString &extensionId, quint64 reservation)
    {
        Q_UNUSED(extensionId);
        Q_UNUSED(reservation);
    }
    virtual void setLeaseInvalidatedCallback(LeaseInvalidated callback) { Q_UNUSED(callback); }
    virtual void setSourceReadinessChangedCallback(SourceReadinessChanged callback) { Q_UNUSED(callback); }
};
