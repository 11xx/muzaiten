#pragma once

#include "core/StreamRepresentation.h"
#include "native/EventLoop.h"
#include "native/Signal.h"
#include "playback/PlaybackTypes.h"

#include <QMetaType>
#include <QVector>

#include <array>
#include <functional>
#include <optional>

// A shared playback endpoint as the sound server names it: `name` is the stable
// identity (PipeWire node.name / PulseAudio sink name), `label` its description.
struct OutputEndpoint {
    QString name;
    QString label;
};

// Where output is going, for display. `currentEndpoint` is where the stream
// is linked right now, when the transport can tell; it may differ from the
// preference while a fallback is active.
struct OutputStatus {
    enum class Route {
        System,      // the session manager chooses
        Preferred,   // the preferred endpoint is present and requested
        Waiting,     // the preferred output is missing; playback waits for it
        Fallback,    // the preferred endpoint is missing; the system route plays
        Direct,      // exclusive ALSA output
        Unsupported  // a destination is configured that this transport cannot honor
    };
    Route route = Route::System;
    QString transport;      // what renders shared audio, e.g. "PulseAudio"
    QString transportNote;  // why that transport, when it is not the one asked for
    QString preferredEndpoint;
    QString preferredLabel;
    bool preferredAvailable = false;
    QString currentEndpoint;
    QString currentLabel;

    bool operator==(const OutputStatus &) const = default;
};

class PlaybackBackend {
public:
    enum class State {
        Stopped,
        Playing,
        Paused,
        Buffering,
        Error
    };

    // How the next play()/loadPaused() renders audio. NativeDsd builds a
    // dedicated DSD-passthrough pipeline straight to the DAC (bit-perfect);
    // Normal uses the ordinary decode path (incl. live DSD->PCM). Sticky until
    // changed via setOutputMode().
    enum class OutputMode { Normal, NativeDsd };

    // What DSD playback the backend can actually do given the installed plugins.
    // Independent flags: a system may decode DSD->PCM, pass DSD through natively,
    // both, or neither. Lets the orchestration warn precisely about what's
    // missing instead of silently failing on a DSD track.
    struct DsdSupport {
        bool nativePassthrough = false;
        bool pcmDecode = false;
    };

    PlaybackBackend() = default;
    virtual ~PlaybackBackend() = default;

    PlaybackBackend(const PlaybackBackend &) = delete;
    PlaybackBackend &operator=(const PlaybackBackend &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }

    // Polling requests a short period of analysis of the playing output.
    // A silent frame is available with zero levels. An unavailable frame
    // carries no samples or measurements from an earlier playback interval.
    struct AudioAnalysis {
        std::array<float, 32> bands{}; // Normalized magnitudes, low to high.
        float level = 0;               // Linear RMS and absolute peak, [0, 1].
        float peak = 0;
        quint64 sequence = 0;          // Positive within a playing graph.
        bool available = false;
    };
    virtual AudioAnalysis audioAnalysis() { return {}; }

    virtual void setProfile(const PlaybackProfile &profile) = 0;
    virtual void setTimingAttempt(quint64) {}
    virtual void play(const QString &url) = 0;
    // Load the source into a prerolled-but-paused state without ever producing
    // audio output. Default falls back to play()+pause() for backends that
    // cannot distinguish the two; backends that can should override.
    virtual void loadPaused(const QString &url) { play(url); pause(); }
    virtual void prepareNext(const QString &url) = 0;
    // Registers an ephemeral resolved address for diagnostic redaction and
    // identifies service sources whose opens require the owner's authority.
    virtual void setSourceIdentity(const QString &stableMediaUri, const QString &resolvedUrl)
    {
        Q_UNUSED(stableMediaUri);
        Q_UNUSED(resolvedUrl);
    }
    struct ServiceStreamInfo {
        StreamRepresentation representation;
        QString deliveryKind;
        QString codec;
        int bitrateKbps = 0;
        int sampleRateHz = 0;
        int bitDepth = 0;
        int channels = 0;
        qint64 durationMs = 0;
        qint64 expiresAtMs = 0;
        bool restoringPosition = false;
        QString openingKey;
        QString extensionId;
        QString connectionId;
        QString leaseId;
        std::function<void()> readFinished;
    };
    virtual void setServiceStreamInfo(const QString &resolvedUrl, const ServiceStreamInfo &info)
    {
        Q_UNUSED(resolvedUrl);
        Q_UNUSED(info);
    }
    virtual bool canArmServiceHandoff() const { return false; }
    virtual bool armServiceHandoff(quint64, quint64) { return false; }
    // Publish an already claimed successor while retaining any unclaimed arm.
    virtual void commitClaimedServiceHandoff() {}
    // A claimed handoff publishes preparedTrackStarted synchronously before a mutation.
    virtual void withdrawServiceHandoff() {}
    virtual void prepareServiceOpening(const QString &, const ServiceStreamInfo &info, bool)
    {
        if (info.readFinished) info.readFinished();
    }
    virtual bool preparedServiceOpeningUsable(const QString &, const QString & = {}) const { return false; }
    virtual void discardPreparedServiceOpening() {}
    using SpeculativeDone = std::function<void(bool)>;
    virtual void fetchSpeculativeOpening(const QString &, const ServiceStreamInfo &info, SpeculativeDone done)
    {
        if (info.readFinished) info.readFinished();
        if (done) done(false);
    }
    virtual void cancelSpeculativeOpening() {}
    virtual void purgeServiceOpenings(const QString & = {}, const QString & = {}, const QString & = {}) {}
    virtual qint64 serviceOpeningCacheBytes() const { return 0; }
    virtual qint64 serviceOpeningCacheBudgetBytes() const { return 0; }
    // Arms in-RAM audio fingerprinting for a contiguous playback pass starting
    // from 0:00 of stableMediaUri, or disarms when empty. Never writes to disk.
    virtual void setPlaybackFingerprintTarget(const QString &stableMediaUri)
    {
        Q_UNUSED(stableMediaUri);
    }
    using ServiceSourceCheck = std::function<bool(const QString &)>;
    void setServiceSourceCheck(ServiceSourceCheck check) { m_serviceSourceCheck = std::move(check); }
    using ServiceReadBegin = std::function<std::optional<quint64>(const QString &)>;
    using ServiceReadEnd = std::function<void(quint64)>;
    void setServiceReadHooks(ServiceReadBegin begin, ServiceReadEnd end)
    {
        m_serviceReadBegin = std::move(begin);
        m_serviceReadEnd = std::move(end);
    }
    using ServiceClock = std::function<qint64()>;
    void setServiceClock(ServiceClock clock) { m_serviceClock = std::move(clock); }
    virtual void setGaplessStopPending(bool pending)
    {
        Q_UNUSED(pending);
    }
    virtual void pause() = 0;
    virtual void resume() = 0;
    virtual void stop() = 0;
    virtual void seek(qint64 positionMs) = 0;
    virtual void setVolume(double volume0To1) = 0;
    virtual State state() const = 0;
    virtual QString lastErrorCode() const { return {}; }
    virtual QString lastErrorMessage() const { return {}; }
    virtual bool hasSource() const = 0;
    // A held or starting transport can still open before it reports Playing.
    virtual bool sourceStartPending() const
    {
        return hasSource() && (state() == State::Buffering || state() == State::Stopped);
    }
    virtual qint64 position() const = 0;
    // Position a replacement source should assume, including an outstanding seek.
    virtual qint64 resumePosition() const { return position(); }
    virtual qint64 duration() const = 0;
    // Resolve the boundary before a queue/policy mutation changes the identity
    // of the prepared row. Backends without gapless preloading have nothing to
    // stabilize.
    virtual void stabilizeGaplessHandoff() {}
    // Called after a gapless track advance so the backend can re-point any
    // per-track resources (e.g. read-ahead) at the newly-current track.
    virtual void onGaplessTrackAdvanced() {}

    // Select how the next play()/loadPaused() renders. For NativeDsd, dsdDevice
    // is the ALSA "hw:N" to open exclusively (empty → use the profile device).
    // No-op default keeps backends that don't support DSD passthrough working.
    virtual void setOutputMode(OutputMode mode, const QString &dsdDevice = QString())
    {
        Q_UNUSED(mode);
        Q_UNUSED(dsdDevice);
    }
    // Whether the underlying audio engine has been initialized. Backends using
    // lazy initialization return false until first playback or device query.
    virtual bool isOutputInitialized() const { return true; }

    // DSD capability of this backend with the currently-installed plugins.
    virtual DsdSupport dsdSupport() const { return {}; }

    // Whether this backend can route shared output to a chosen endpoint.
    // Backends that cannot report the configured destination as Unsupported
    // instead of silently ignoring it.
    virtual bool supportsSharedEndpoint() const { return false; }
    virtual OutputStatus outputStatus() const { return {}; }
    // Counts requests that set what plays and from where: starts, seeks, stops
    // and output changes. A step delayed on behalf of one of them compares it
    // to learn whether something newer was asked for since. Pausing and
    // resuming leave what plays alone and are not counted.
    quint64 transportRequests() const { return m_transportRequests; }

    // The direct (exclusive ALSA) device as resolved at the moment of opening
    // it, from the profile's stable id and last known device string.
    // Unavailable means the selected card is not present: the backend then
    // waits rather than opening whatever holds its old number.
    struct DirectDevice {
        bool available = false;
        QString hwPath;
        QString label;
    };
    using DirectDeviceCheck = std::function<DirectDevice(const QString &stableId, const QString &savedDevice)>;
    // Consulted before every direct open, retry and native DSD start.
    virtual void setDirectDeviceCheck(DirectDeviceCheck check) { Q_UNUSED(check); }
    // The cards may have changed: an open waiting for the direct device
    // checks again.
    virtual void retryDirectDevice() {}

    // The endpoints a shared transport choice ("auto", "pipewire", ...) can
    // reach right now, for choosing one.
    virtual QVector<OutputEndpoint> sharedEndpoints(const QString &sinkChoice) const
    {
        Q_UNUSED(sinkChoice);
        return {};
    }

protected:
    void invalidateAlive() noexcept { m_alive.invalidate(); }
    void noteTransportRequest() { ++m_transportRequests; }
    bool serviceSourceMayOpen(const QString &url) const { return m_serviceSourceCheck && m_serviceSourceCheck(url); }
    std::optional<quint64> beginServiceRead(const QString &url) const
    {
        return m_serviceReadBegin ? m_serviceReadBegin(url) : std::nullopt;
    }
    void endServiceRead(quint64 reservation) const
    {
        if (m_serviceReadEnd) m_serviceReadEnd(reservation);
    }
    ServiceClock serviceClock() const { return m_serviceClock; }

public:
    muzaiten::native::Signal<quint64> firstAudioRendered;
    muzaiten::native::Signal<const QString &> serviceOpeningReady;
    muzaiten::native::Signal<State> stateChanged;
    muzaiten::native::Signal<qint64> positionChanged;
    muzaiten::native::Signal<qint64> durationChanged;
    muzaiten::native::Signal<> aboutToNeedNext;
    muzaiten::native::Signal<> preparedTrackStarted;
    muzaiten::native::Signal<const char *> serviceHandoffInterrupted;
    muzaiten::native::Signal<> finished;
    muzaiten::native::Signal<QString> errorOccurred;
    muzaiten::native::Signal<bool> serviceDeliveryStalled;
    muzaiten::native::Signal<bool> serviceContinuationStalled;
    muzaiten::native::Signal<qint64, bool> serviceSourceOpenBlocked;
    muzaiten::native::Signal<QString> technicalInfoChanged;
    muzaiten::native::Signal<> outputStatusChanged;
    // A mixer moved playback off the preferred endpoint while that endpoint
    // stayed available: a deliberate choice made outside the app, which the
    // backend now requests in its place.
    muzaiten::native::Signal<QString, QString> sharedEndpointChosenExternally;
    muzaiten::native::Signal<QString, quint32, quint64, QByteArray> playbackFingerprintReady;

private:
    muzaiten::native::AliveGuard m_alive;
    quint64 m_transportRequests = 0;
    ServiceSourceCheck m_serviceSourceCheck;
    ServiceReadBegin m_serviceReadBegin;
    ServiceReadEnd m_serviceReadEnd;
    ServiceClock m_serviceClock;
};

Q_DECLARE_METATYPE(OutputEndpoint)
Q_DECLARE_METATYPE(QVector<OutputEndpoint>)
Q_DECLARE_METATYPE(OutputStatus)
