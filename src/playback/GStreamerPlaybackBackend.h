#pragma once

#include "playback/HostStreamFetcher.h"
#include "playback/OpeningCache.h"
#include "playback/PlaybackBackend.h"
#include "core/ThreadGuard.h"
#include "features/AudioFingerprint.h"
#include "native/Deadline.h"
#include "native/EventLoop.h"
#include "native/Signal.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

class GstPlaybackTiming;
class OutputEndpointMonitor;
class PipeWireStreamWatch;

using GstBuffer = struct _GstBuffer;
using GstElement = struct _GstElement;
using GstEvent = struct _GstEvent;
using GstMessage = struct _GstMessage;
using GstPad = struct _GstPad;

class GStreamerPlaybackBackend final : public PlaybackBackend {
public:
    enum class InitPolicy {
        Eager,
        Lazy,
    };

    explicit GStreamerPlaybackBackend(InitPolicy initPolicy = InitPolicy::Eager,
                                      muzaiten::native::EventLoop *loop = nullptr);
    ~GStreamerPlaybackBackend() override;

    AudioAnalysis audioAnalysis() override;
    void setProfile(const PlaybackProfile &profile) override;
    void setTimingAttempt(std::uint64_t attempt) override { m_nextTimingAttempt = attempt; }
    void setStartPosition(std::int64_t positionMs) override { m_nextStartMs = positionMs; }
    void play(const std::string &url) override;
    void loadPaused(const std::string &url) override;
    bool canArmServiceHandoff() const override;
    bool armServiceHandoff(std::uint64_t generation, std::uint64_t attempt) override;
    void commitClaimedServiceHandoff() override;
    void withdrawServiceHandoff() override;
    void prepareNext(const std::string &url) override;
    void setSourceIdentity(const std::string &stableMediaUri, const std::string &resolvedUrl) override;
    void setServiceStreamInfo(const std::string &resolvedUrl, const ServiceStreamInfo &info) override;
    void prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info, bool wholeTrack) override;
    bool preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey = {}) const override;
    void discardPreparedServiceOpening() override;
    void fetchSpeculativeOpening(const std::string &url, const ServiceStreamInfo &info, SpeculativeDone done) override;
    void cancelSpeculativeOpening() override;
    void purgeServiceOpenings(const std::string &extensionId = {}, const std::string &connectionId = {},
                              const std::string &leaseId = {}) override;
    std::int64_t serviceOpeningCacheBytes() const override { return m_openings.usedBytes(); }
    std::int64_t serviceOpeningCacheBudgetBytes() const override { return m_openings.budgetBytes(); }
    void setPlaybackFingerprintTarget(const std::string &stableMediaUri) override;

    void setStreamFetcherModeOverride(std::optional<StreamFetcherMode> mode);
    void setStreamBufferCapacityOverride(std::int64_t capacityBytes);
    void setContinuationStallTimeoutMs(int timeoutMs);
    StreamFetcherMode effectiveStreamFetcherMode() const;
    std::optional<HostStreamStats> activeHostStreamStats() const;
    bool playbinSoftVolumeEnabled() const;
    bool playbinReplayGainActive() const;
    void setGaplessStopPending(bool pending) override;
    void pause() override;
    void resume() override;
    void stop() override;
    void seek(std::int64_t positionMs) override;
    void setVolume(double volume0To1) override;
    State state() const override;
    std::string lastErrorCode() const override;
    std::string lastErrorMessage() const override;
    bool hasSource() const override;
    bool sourceStartPending() const override;
    std::int64_t position() const override;
    std::int64_t resumePosition() const override;
    std::int64_t duration() const override;
    void stabilizeGaplessHandoff() override;
    void onGaplessTrackAdvanced() override;
    void setOutputMode(OutputMode mode, const std::string &dsdDevice = {}) override;
    bool isOutputInitialized() const override { assertRuntimeEntry(); return m_gstInitialized; }
    DsdSupport dsdSupport() const override;
    bool supportsSharedEndpoint() const override { assertRuntimeEntry(); return true; }
    // Before the first song the output is not chosen yet and may be PipeWire's.
    bool followsFormatChanges() const override { return !m_sinkFactory.empty() && m_sinkFactory != "pipewiresink"; }
    OutputStatus outputStatus() const override;
    std::vector<OutputEndpoint> sharedEndpoints(const std::string &sinkChoice) const override;
    void setDirectDeviceCheck(DirectDeviceCheck check) override { assertRuntimeEntry(); m_directCheck = std::move(check); }
    void retryDirectDevice() override;

    // The sink factory a shared transport choice ("auto", "pipewire",
    // "pulse", "alsa") resolves to with the installed plugins, or empty.
    static std::string sharedSinkFactory(std::string_view sinkChoice);
    // The property through which a shared sink factory names the endpoint
    // its stream asks for, or nullptr for sinks without one.
    static const char *streamTargetProperty(std::string_view factory);

private:
    void assertRuntimeEntry() const;
    void ensureGStreamerReady();
    bool acceptsSource(const std::string &url) const;
    static void aboutToFinishCallback(GstElement *playbin, void *userData);
    // Links avdemux_dsf's dynamically-added src pad to dsdconvert (userData).
    static void dsdPadAddedCallback(GstElement *demux, GstPad *pad, void *userData);
    // Builds (and makes m_playbin point at) a native DSD pipeline:
    //   filesrc ! avdemux_dsf ! dsdconvert ! alsasink device=<dsdDevice>
    // dsdconvert negotiates whatever DSD layout the DAC advertises (e.g. the
    // K5 Pro's DSDU32BE), so this is true bit-perfect passthrough. Returns false
    // (and reports via errorOccurred) if a required element is unavailable.
    bool buildDsdPipeline(const std::string &filePath, std::string *error);
    // Native-DSD analogue of play()/loadPaused(): tears down whatever pipeline is
    // live, builds the DSD passthrough graph for |url|, and drives it to target.
    void playDsd(const std::string &url, State targetState);

    static void sourceSetupCallback(GstElement *playbin, GstElement *source, void *userData);
    bool useHostFetcherFor(const std::string &uri) const;
    void startHostFetch(const std::string &uri, bool restoringPosition);
    void stopHostFetch();
    void sampleOpening(const std::shared_ptr<HostStreamSession> &session,
                       const ServiceStreamInfo &info, OpeningCache::Priority priority);
    void retireFetcher(std::unique_ptr<HostStreamFetcher> fetcher);
    void handleHostContinuationStalled(std::uint64_t revision, bool terminal);
    void handleHostContinuationRejected(std::uint64_t revision);
    void requestServiceReResolve(std::int64_t positionMs, bool playing, bool useAudioSkip = false);
    bool startAudioSkip(std::int64_t positionMs, bool allowLiveInPlace, bool playing);
    void completeAudioSkip(std::uint64_t generation, std::int64_t ptsMs);
    void cancelAudioSkip();
    void recordTimingFailure(const char *code);
    void recordFailureState(const char *code, const std::string &message);
    void clearFailureState();

    std::uint64_t m_nextTimingAttempt = 0;
    std::uint64_t m_currentTimingAttempt = 0;
    std::unique_ptr<GstPlaybackTiming> m_timing;
    void observeOpen(GstElement *sink, bool network);
    void failPendingTimingOpen();
    void rebuildPipeline(bool resetPosition = true);
    void retirePipeline();
    void startSource(const std::string &url, State target);
    void openPlaybin(const std::string &url, State target, std::int64_t positionMs = 0,
                     const std::string &preparedNextUri = {});
    void resumeWaitingStart();
    bool waitForRetirement(const std::string &url, State target, bool native);
    bool canOpenAfterRetirement(bool native) const;
    void retirementFinished(std::uint64_t id);
    void handleRetirementTimeout();
    struct WaitingStart {
        std::string url;
        State target;
        bool native;
        std::int64_t seekMs = -1;
    };
    std::optional<WaitingStart> m_waitingStart;
    // Old graphs close on threads of their own. GStreamer can hang there, so
    // neither the next song nor the end of the program waits without a limit.
    struct Retirements;
    std::shared_ptr<Retirements> m_retirements;
    bool tooManyUnfinishedCloses() const;
    struct ClosingGraph {
        std::uint64_t id;
        bool exclusive;
        std::chrono::steady_clock::time_point since;
    };
    std::vector<ClosingGraph> m_closingGraphs;
    std::uint64_t m_nextRetirement = 0;
    bool m_graphActivated = false;
    bool m_graphExclusive = false;
    struct ServiceHandoff;
    std::shared_ptr<ServiceHandoff> m_serviceHandoff;
    std::unique_ptr<HostStreamFetcher> m_drainingServiceFetcher;
    void commitServiceHandoff(std::shared_ptr<ServiceHandoff> handoff);
    void adoptPreparedFetcher();
    HostStreamSession::RuntimeHooks makeHostRuntimeHooks(std::uint64_t revision, std::uint64_t attempt,
                                                         const std::string &openingKey,
                                                         std::shared_ptr<std::atomic<bool>> continuationAllowed);
    struct GraphCallbacks;
    std::shared_ptr<GraphCallbacks> m_callbacks;
    bool configureSink();
    void releaseAudioSink();
    // The endpoint the next shared stream must request, or empty to leave the
    // choice to the session manager. Never derived from the sink element's own
    // memory of where its previous stream ended up.
    std::string streamTarget() const;
    // Write streamTarget() into the sink while it has no open stream: setting
    // the target on a live PulseAudio stream would move it instead.
    void applyStreamTarget();
    // Streaming-thread half of applyStreamTarget(): a format change reopens
    // the PulseAudio stream inside the sink, so release it one step early and
    // retarget before the sink reconnects.
    static void retargetBeforeFormatChange(const std::shared_ptr<GraphCallbacks> &graph, GstElement *sink,
                                           GstEvent *capsEvent);
    void poll();
    void pollBus();
    void pollPosition();
    void resetServiceProgress();
    void checkServiceProgress();
    void failServiceDelivery(bool started);
    void clearSource(State finalState);
    void handleMessage(GstMessage *message);
    // Queue/commit the prepared-track transition when the serialized
    // STREAM_START event reaches the actual audio sink. Unlike playbin's
    // upstream discovery messages, this event sits directly in front of the
    // first audible buffer.
    void queueGaplessAdvanceFromSink();
    void commitGaplessAdvance(std::uint64_t generation, std::int64_t initialPositionMs = 0);
    bool commitSinkStartedGaplessAdvanceIfNeeded();
    void invalidateGaplessAdvanceLocked();
    void removeAudioSinkProbe();
    bool loadUri(const std::string &uri, State targetState, std::int64_t positionMs = -1,
                 const std::string &preparedNextUri = {});
    bool authorizeSourceOpen(const std::string &uri, State targetState, std::int64_t positionMs);
    // Issue a flushing seek and arm the in-flight bookkeeping (watchdog +
    // coalescing). Callers must have ruled out the soft-pause/handoff cases.
    bool issueSeek(std::int64_t positionMs);
    void queuePositionRestore(std::int64_t positionMs);
    void clearNativePositionRestore();
    // Terminal failure of a held-position restore (the transition deadline
    // passed, the restore seek timed out or was refused, or the pipeline
    // errored). The stream is released like a soft pause at the latest
    // requested position and any output wait is dropped. A direct resume()
    // retries the restore there; the player's Play and Toggle in Error restart
    // the current track from its beginning instead (PlayerCore::playAt).
    // Publishes Error and returns; the caller must not publish the state it was
    // handling.
    void failPositionRestore(const std::string &message, const char *code = "position_restore_failed",
                             OutputFailure output = OutputFailure::None);
    // The state a terminal restore failure leaves: soft-paused in Error. Loads,
    // resumes, stops and profile rebuilds leave it.
    bool softPausedInError() const { return m_softPaused && m_state == State::Error; }
    // Deterministic recovery: drop the pipeline to READY and reload the audible
    // uri at |positionMs|, preserving the prepared gapless next. Used when a
    // seek lands in the undefined about-to-finish window or never completes.
    bool reloadCurrentAtPosition(std::int64_t positionMs, State targetState,
                                 bool preservePreparedNext = true);
    // One bounded attempt to survive a pipeline error (bad frame near EOS,
    // transient decode failure) by reloading the current source in place.
    // Returns true when a recovery was started and the error should not be
    // published; a repeat error in the same neighbourhood gives up.
    bool tryRecoverFromStreamError();
    void handleSeekWatchdogTimeout();
    void clearSeekInFlight();
    // --- Preferred shared endpoint -----------------------------------------
    // Whether the profile names an endpoint this transport can request.
    bool preferredEndpointRoutable() const;
    // Present per the endpoint monitor; assumed present when nothing watches.
    bool endpointAvailable(std::string_view name) const;
    // The preferred endpoint is missing and the profile waits for it.
    bool mustWaitForOutput() const;
    void updateEndpointMonitor();
    void handleEndpointAdded(const std::string &name);
    void handleEndpointRemoved(const std::string &name);
    // Hold the loaded source, released, until the preferred endpoint returns.
    void waitForPreferredEndpoint();
    // Where the open stream is linked right now, or empty when none is open
    // or the transport cannot tell.
    std::string currentRouteNow() const;
    // Re-read the route after the sink announced a change to its stream.
    void checkCurrentRoute();
    // Account for the route the stream was seen on. A pinned stream found
    // somewhere other than where it was asked to go was moved outside the
    // app: the following streams ask for that sink at once, and the move
    // becomes the preference once confirmExternalMove() finds it deliberate.
    void noteObservedRoute(const std::string &current);
    // Read the route of a stream about to close, so a move made just before
    // carries into the stream that replaces it.
    void observeRouteBeforeClose();
    void confirmExternalMove();
    void clearRouteOverride();
    // Put an open stream back on the available preferred endpoint.
    void returnToPreferred();
    // Move the open stream to |sink| without reopening it when the transport
    // allows; otherwise reopen it there at its position.
    void moveOpenStreamTo(const std::string &sink);
    void setSinkTarget(std::string_view target);
    // m_directCheck for the profile's card; |savedDevice| is its last known
    // number. Fills in the saved label for an absent card.
    DirectDevice checkDirectDevice(const std::string &savedDevice) const;
    // Re-resolve the direct card before opening it; false when it is absent.
    // A card found under another number is written into the sink, which is
    // reopened since alsasink holds its PCM from READY.
    bool prepareDirectOpen();
    // Hold a native DSD start until its device is present.
    void deferDsdStart(const std::string &url, State targetState, const std::string &label);
    void publishOutputStatus();
    void pauseInternal(bool release);
    void requestTransportState(State targetState);
    bool pipelineSettledAt(State targetState) const;
    void beginTargetTransition(State targetState, bool settled = false);
    void finishTargetTransition();
    void handleTargetTransitionTimeout();
    // How long the open source has waited for a disk or a share, or zero.
    std::chrono::milliseconds storageWait() const;
    void failStorage();
    void publishObservedState(State observedState);
    void updateState(State state);
    void resetTimeline(std::int64_t positionMs = 0, std::int64_t durationMs = 0);
    std::string uriForUrl(const std::string &url) const;
    // Whether two profiles differ in any field that requires tearing down and
    // rebuilding the pipeline (sink/device/mode/...).  Read-ahead is not such a
    // field: it can change live without interrupting playback.
    static bool outputConfigDiffers(const PlaybackProfile &a, const PlaybackProfile &b);

    // Read-ahead: warm the OS page cache ahead of the playhead via
    // posix_fadvise so reads from slow/network mounts don't stutter.  Driven by
    // the existing poll timer; holds a private O_RDONLY fd on the current file
    // purely to issue advice (the kernel caches per-inode, so this also benefits
    // playbin's own filesrc reads).  No file data is copied into app memory.
    void startReadAhead(const std::string &url);
    void pumpReadAhead(std::int64_t positionMs);
    void stopReadAhead();
    // Best-effort: pull the first read-ahead window of |url| into the page cache
    // now, then drop the fd.  Used to warm the gapless-next track's head.
    void warmFileHead(const std::string &url) const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    std::thread::id m_ownerThreadId;
    PlaybackProfile m_profile;
    std::vector<std::string> m_redactedSourceUris;
    std::string m_nextServiceUri;
    std::string m_nextServiceStreamUri;
    ServiceStreamInfo m_nextServiceStreamInfo;
    ServiceStreamInfo m_activeServiceStreamInfo;
    std::unique_ptr<HostStreamFetcher> m_hostFetcher;
    std::shared_ptr<HostStreamSession> m_hostSession;
    std::shared_ptr<std::atomic<bool>> m_hostContinuationAllowed;
    ServiceStreamInfo m_hostSessionInfo;
    std::unique_ptr<HostStreamFetcher> m_preparedFetcher;
    std::shared_ptr<HostStreamSession> m_preparedSession;
    std::shared_ptr<std::atomic<bool>> m_preparedContinuationAllowed;
    ServiceStreamInfo m_preparedSessionInfo;
    std::string m_preparedSessionUrl;
    bool m_preparedOpeningSignaled = false;
    bool m_preparedWholeTrack = false;
    std::unique_ptr<HostStreamFetcher> m_specFetcher;
    std::vector<std::unique_ptr<HostStreamFetcher>> m_retiredFetchers;
    std::shared_ptr<HostStreamSession> m_specSession;
    std::shared_ptr<std::atomic<bool>> m_specContinuationAllowed;
    ServiceStreamInfo m_specSessionInfo;
    SpeculativeDone m_specDone;
    muzaiten::native::ElapsedTimer m_specElapsed;
    OpeningCache m_openings;
    muzaiten::native::NativeTimer m_openingTimer;
    std::optional<StreamFetcherMode> m_fetcherModeOverride;
    std::int64_t m_bufferCapacityOverride = 0;
    int m_continuationStallTimeoutMs = 2500;
    int m_serviceOpenTimeoutMs = 8000;
    int m_serviceProgressTimeoutMs = 10000;
    bool m_hostPolicyViolation = false;
    bool m_serviceSource = false;
    std::uint64_t m_sourceRevision = 0;
    // True once GStreamer has been initialized for this backend instance.
    bool m_gstInitialized = false;
    bool m_waitingForInit = false;
    // The active top-level pipeline. Normally a playbin; in native-DSD mode it is
    // instead the hand-built DSD passthrough GstPipeline. Keeping the single
    // handle lets every generic operation (state, seek, bus, position) stay
    // mode-agnostic; only the few playbin-specific property pokes are guarded by
    // m_dsdActive.
    GstElement *m_playbin = nullptr;
    // True while m_playbin holds the native DSD pipeline rather than a playbin.
    bool m_dsdActive = false;
    // Output mode selected for the next play()/loadPaused(), and the ALSA device
    // to open for native DSD (empty -> fall back to the profile device).
    OutputMode m_pendingOutputMode = OutputMode::Normal;
    std::string m_dsdDevice;
    muzaiten::native::NativeTimer m_pollTimer;
    mutable std::mutex m_mutex;
    std::string m_currentUri;
    // The uri actually audible right now. Lags m_currentUri between
    // about-to-finish (which swaps m_currentUri to the queued next track) and
    // the audible switch committed in pollPosition; equal otherwise.
    std::string m_playingUri;
    std::string m_preparedUri;
    State m_state = State::Stopped;
    std::int64_t m_positionMs = 0;
    std::int64_t m_durationMs = 0;
    State m_targetState = State::Stopped;
    bool m_waitingForTargetState = false;
    bool m_gaplessAdvancePending = false;
    bool m_gaplessStartQueued = false;
    bool m_gaplessStopPending = false;
    std::uint64_t m_gaplessGeneration = 0;
    GstPad *m_audioSinkPad = nullptr;
    unsigned long m_audioSinkProbeId = 0;
    // The active audio sink (reference held) and the playbin sink factory.
    GstElement *m_audioSink = nullptr;
    std::string m_sinkFactory;
    // streamTarget() as the streaming thread reads it; guarded by m_mutex.
    std::string m_streamTargetUtf8;
    // Serializes this backend's writes of the sink's target, which happen on
    // the runtime thread and, for format reopens, on the streaming thread, which
    // can still be in there after a stalled output has outlived this object.
    std::shared_ptr<std::mutex> m_sinkTargetMutex = std::make_shared<std::mutex>();
    // A card returned from exclusive use is pinned for the first stream only:
    // it dodges a transient default while the card's sink is rebuilt, and must
    // not outlive that into a lasting choice.
    std::string m_handoffTarget;
    bool m_needSharedHandoffTarget = false;

    std::unique_ptr<OutputEndpointMonitor> m_endpoints;
    muzaiten::native::ScopedConnection m_endpointAddedConn;
    muzaiten::native::ScopedConnection m_endpointRemovedConn;
    std::string m_monitoredFactory;
    // Follows a native PipeWire stream's links; pulsesink reports its own.
    // The node name is this backend's, kept across reconnects.
    std::unique_ptr<PipeWireStreamWatch> m_streamWatch;
    muzaiten::native::ScopedConnection m_streamWatchConn;
    std::string m_nativeNodeName;
    // Playback is held until the preferred endpoint returns, resuming then
    // only when the last transport intent was to play.
    bool m_waitingForOutput = false;
    bool m_resumeOnOutput = false;
    // The wait is for the direct card rather than a shared endpoint.
    bool m_waitingForDirect = false;
    DirectDeviceCheck m_directCheck;
    std::string m_directLabel;
    std::string m_deferredDsdUri;
    // Where the open stream is linked, as last read.
    std::string m_currentEndpoint;
    unsigned long m_currentDeviceHandler = 0;
    muzaiten::native::NativeTimer m_routeCheckTimer;
    // The sink a mixer moved a pinned stream to, requested by every stream
    // until it is adopted as the preference or found to be a fallback; and
    // the sink the stream left. A move is deliberate only if that sink is
    // still present a second later: a sink that vanished forced the move.
    std::string m_routeOverride;
    std::string m_overrideFrom;
    muzaiten::native::NativeTimer m_externalMoveTimer;
    // The last route seen for the current pinned stream.
    std::string m_lastRoute;
    // Bumped whenever the sink is created or released. A route the streaming
    // thread queued for an older sink is dropped on delivery.
    std::atomic<std::uint64_t> m_sinkRun{0};
    OutputStatus m_publishedStatus;
    double m_volume = 1.0;
    muzaiten::native::NativeTimer m_transitionTimer;
    muzaiten::native::NativeTimer m_retirementTimer;
    muzaiten::native::ElapsedTimer m_serviceProgress;
    std::atomic<std::uint64_t> m_sinkBuffers{0};
    std::uint64_t m_observedSinkBuffers = 0;
    std::uint64_t m_observedSkipDroppedBuffers = 0;
    std::int64_t m_observedHostBytes = 0;

    // Soft-pause: the pipeline is driven to READY (releasing the audio device)
    // while we remember the position for a seamless seek on resume.
    bool m_softPaused = false;
    // The open pipeline has announced its first preroll.
    bool m_prerollReported = false;
    std::int64_t m_resumePositionMs = 0;
    // Pending seek to apply once the pipeline prerolls after a soft-pause resume.
    std::int64_t m_pendingSeekMs = -1;
    // An unrecovered error abandoned a zero-position preroll. Its late bus
    // messages must neither start playback nor publish state over the Error
    // until a transport request begins a new target.
    bool m_zeroPrerollAbandoned = false;
    // Native reconnects activate the buffer pool in PLAYING before seeking.
    // Keep that activation silent until the held position has prerolled.
    bool m_nativePositionRestore = false;
    bool m_nativeRestoreRelease = false;

    // Seek coalescing: flushing seeks must not stack; a burst (slider scrub)
    // issued into a pipeline that hasn't finished the previous flush can wedge
    // playbin around a source switch. Only one seek is in flight at a time; the
    // latest requested target waits in m_queuedSeekMs until ASYNC_DONE, and the
    // local seek watchdog can reload the source if ASYNC_DONE never arrives.
    bool m_seekInFlight = false;
    bool m_audioSkipInFlight = false;
    std::int64_t m_pendingAudioSkipOnNextOpenMs = -1;
    std::int64_t m_nextStartMs = 0;
    std::int64_t m_queuedSeekMs = -1;
    std::int64_t m_lastSeekMs = -1;
    muzaiten::native::NativeTimer m_seekWatchdog;
    // The load whose file could not be opened. Elements behind the source report
    // the same failure again in vaguer words.
    std::uint64_t m_fileFailureRevision = 0;
    std::optional<std::uint64_t> m_outputFailureRevision;
    std::string m_lastErrorCode;
    std::string m_lastErrorMessage;

    // Error-recovery budget: where the last in-place reload happened. A second
    // pipeline error near the same spot on the same uri means the file is
    // genuinely unplayable there; publish the error instead of looping.
    // Cleared on every explicit play()/loadPaused()/stop().
    std::string m_lastRecoveryUri;
    std::int64_t m_lastRecoveryPositionMs = -1;

    // Read-ahead state: a private fd on the current file plus the byte size and
    // the furthest offset we've already advised (the sliding watermark).
    int m_readAheadFd = -1;
    std::int64_t m_readAheadSize = 0;
    std::int64_t m_readAheadAdvised = 0;

    // Purely in-RAM streaming Chromaprint accumulator for live extension streams.
    enum class PcmSampleFormat { Unsupported, S16LE, S24LE, S24_32LE, S32LE, F32LE, F64LE };
    void disarmFingerprintCapture();
    // A start over would add the opening a second time to what was captured.
    bool fingerprintHasAudio();
    void handleSinkCapsForFingerprint(GstEvent *capsEvent);
    void handleSinkBufferForFingerprint(GstBuffer *buffer);
    void handleSinkEosForFingerprint();
    std::atomic<bool> m_fpArmed{false};
    std::mutex m_fpMutex;
    std::string m_fpTargetUri;
    std::uint64_t m_fpGeneration = 0;
    PcmSampleFormat m_fpFormat = PcmSampleFormat::Unsupported;
    int m_fpSampleRate = 0;
    int m_fpChannels = 0;
    muzaiten::features::StreamingChromaprint m_fp;
    std::vector<std::int16_t> m_fpScratch;
};
