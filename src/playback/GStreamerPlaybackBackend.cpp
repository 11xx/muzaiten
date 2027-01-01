#include "playback/GStreamerPlaybackBackend.h"
#include "core/PlaybackTiming.h"
#include "core/StartupTiming.h"
#include "core/ThreadGuard.h"
#include "native/Fs.h"
#include "native/Log.h"
#include "native/NetAddr.h"
#include "native/Url.h"
#include "playback/AudioDeviceControl.h"
#include "playback/GStreamerInit.h"
#include "playback/GstPlaybackAnalysis.h"
#include "playback/GstPlaybackTiming.h"
#include "playback/OutputEndpointMonitor.h"
#include "playback/PipeWireSink.h"
#include "playback/PipeWireStreamWatch.h"
#include "playback/PlaybackRedaction.h"
#include "playback/StorageSource.h"
#include "playback/SilentOutput.h"

#include "native/Utf8.h"

#include <cstdint>
#include <string>
#include <string_view>

#include <gst/app/gstappsrc.h>
#include <gst/audio/audio.h>
#include <gst/gst.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <future>
#include <limits>
#include <shared_mutex>
#include <system_error>
#include <thread>
#include <utility>

#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

constexpr std::size_t kMaxClosingGraphs = 2;
// Counts closes that hang too, each of which holds a thread and its output.
constexpr int kMaxUnfinishedCloses = 8;
constexpr int kRetirementTimeoutMs = 5000;
constexpr int kTransitionTimeoutMs = 15000;
// A sleeping disk array starts its drives one by one.
constexpr std::chrono::milliseconds kStorageTimeout{30000};
// A wait this long is worth showing.
constexpr std::chrono::milliseconds kStorageNotice{300};

void initializeGStreamer()
{
    GStreamerInit::ensureInitialized();
}

void rejectNetworkElement(GstElement *element)
{
    gst_element_set_locked_state(element, TRUE);
    GST_ELEMENT_ERROR(element, RESOURCE, SETTINGS, ("Media source violates the delivery policy"), (nullptr));
}

void configureNetworkSource(GstElement *, GstElement *source, gpointer)
{
    if (!GST_IS_URI_HANDLER(source)) return;
    auto *raw = gst_uri_handler_get_uri(GST_URI_HANDLER(source));
    const std::string rawUri(raw ? raw : "");
    g_free(raw);
    const auto parsed = muzaiten::native::parseUrl(rawUri);
    if (!parsed) return;
    const bool http = parsed->scheme == "http";
    if (!http && parsed->scheme != "https") return;
    auto *factory = gst_element_get_factory(source);
    if (!factory || std::strcmp(GST_OBJECT_NAME(factory), "souphttpsrc") != 0
        || parsed->host.empty() || !parsed->userInfo.empty()
        || parsed->authority.find('@') != std::string::npos
        || (http && !muzaiten::native::isLoopbackIp(parsed->host))) {
        rejectNetworkElement(source);
        return;
    }
    g_object_set(source, "automatic-redirect", FALSE, "http-log-level", 0, nullptr);
    if (http) {
        // Pin the HTTP transport to the same literal endpoint even when the
        // desktop or environment configures a proxy.
        const std::string endpoint = muzaiten::native::formatHttpEndpoint(
            parsed->host, parsed->port >= 0 ? parsed->port : 80);
        g_object_set(source, "proxy", endpoint.c_str(), nullptr);
    }
}

bool startsWithIgnoreCase(std::string_view text, std::string_view prefix)
{
    if (text.size() < prefix.size()) return false;
    return muzaiten::native::toLowerAscii(text.substr(0, prefix.size())) == muzaiten::native::toLowerAscii(prefix);
}

bool containsIgnoreCase(std::string_view text, std::string_view needle)
{
    return muzaiten::native::toLowerAscii(text).find(muzaiten::native::toLowerAscii(needle)) != std::string::npos;
}

bool isHttpOrHttps(std::string_view uri)
{
    return startsWithIgnoreCase(uri, "http:") || startsWithIgnoreCase(uri, "https:");
}

std::atomic<std::uint64_t> g_hostAppsrcUriSeq{0};

std::string nextHostAppsrcUri()
{
    return "appsrc://host-"
        + std::to_string(g_hostAppsrcUriSeq.fetch_add(1, std::memory_order_relaxed) + 1);
}

bool factoryExists(const char *name)
{
    GstElementFactory *factory = gst_element_factory_find(name);
    if (factory == nullptr) {
        return false;
    }
    gst_object_unref(factory);
    return true;
}

// The node.name exposed by PipeWire is also exported as the PulseAudio sink
// name.  Targeting it bypasses WirePlumber's default-sink selection, which can
// briefly pick an unrelated loopback while a released card is being rebuilt.
std::string sharedSinkTarget(const PlaybackProfile &profile)
{
    if (profile.mode != std::string("shared") || profile.device.empty()) {
        return {};
    }
    return AudioDeviceControl::sinkNodeName(profile.device);
}

} // namespace

const char *GStreamerPlaybackBackend::streamTargetProperty(std::string_view factory)
{
    if (factory == std::string("pulsesink")) {
        return "device";
    }
    if (factory == std::string("pipewiresink")) {
        return "target-object";
    }
    return nullptr;
}

namespace {

std::string transportLabel(const std::string &factory)
{
    if (factory == std::string("pipewiresink")) {
        return std::string("PipeWire");
    }
    if (factory == std::string("pulsesink")) {
        return std::string("PulseAudio");
    }
    if (factory == std::string("alsasink")) {
        return std::string("ALSA");
    }
    if (factory == std::string("autoaudiosink")) {
        return std::string("automatic sink");
    }
    if (factory == std::string("fakesink")) {
        return std::string("silent");
    }
    return factory;
}

GstElement *makeSink(const PlaybackProfile &profile, std::string *factory)
{
    const auto make = [factory](const char *name) -> GstElement * {
        if (!factoryExists(name)) {
            return nullptr;
        }
        GstElement *sink = std::strcmp(name, "pipewiresink") == 0 ? makePipeWireSink()
                                                                  : gst_element_factory_make(name, nullptr);
        if (sink != nullptr) {
            *factory = std::string(name);
        }
        return sink;
    };

    if (clockedNullOutput()) {
        GstElement *sink = make("fakesink");
        if (sink != nullptr) {
            g_object_set(G_OBJECT(sink), "sync", TRUE, nullptr);
        }
        return sink;
    }

    // Bit-perfect always goes direct to ALSA hw: regardless of the sink field.
    if (profile.mode == std::string("bit-perfect")) {
        GstElement *sink = make("alsasink");
        if (sink != nullptr && !profile.device.empty()) {
            g_object_set(G_OBJECT(sink), "device", profile.device.c_str(), nullptr);
        }
        return sink;
    }

    // Shared sinks get their endpoint from applyStreamTarget() at each open.
    if (profile.sink == std::string("alsa")) {
        GstElement *sink = make("alsasink");
        if (sink != nullptr && !profile.device.empty()) {
            g_object_set(G_OBJECT(sink), "device", profile.device.c_str(), nullptr);
        }
        return sink;
    }
    if (profile.sink == std::string("pipewire")) {
        return make("pipewiresink");
    }
    if (profile.sink == std::string("pulse")) {
        return make("pulsesink");
    }
    // Auto takes the native transport only when this build can follow its
    // stream: otherwise a mixer move would be undone by the next stream.
    if (PipeWireStreamWatch::supported()) {
        if (GstElement *sink = make("pipewiresink")) {
            return sink;
        }
    }
    if (GstElement *sink = make("pulsesink")) {
        return sink;
    }
    return make("autoaudiosink");
}

PlaybackBackend::State stateFromGst(GstState state)
{
    switch (state) {
    case GST_STATE_VOID_PENDING:
    case GST_STATE_NULL:
    case GST_STATE_READY:
        return PlaybackBackend::State::Stopped;
    case GST_STATE_PAUSED:
        return PlaybackBackend::State::Paused;
    case GST_STATE_PLAYING:
        return PlaybackBackend::State::Playing;
    }
    return PlaybackBackend::State::Stopped;
}

std::int64_t clockTimeToMs(gint64 value)
{
    if (value < 0 || value == static_cast<gint64>(GST_CLOCK_TIME_NONE)) {
        return 0;
    }
    return static_cast<std::int64_t>(value / GST_MSECOND);
}

// ACCURATE, not KEY_UNIT: sample-accurate seeks land where the user dropped
// the needle, and — verified empirically — KEY_UNIT's frame-boundary estimate
// makes flacparse hit an "Internal data stream error" near the end of FLACs
// without a seektable (ffmpeg-muxed rips), where ACCURATE seeks stay clean.
// FLAC frames are all sync points, so the accuracy costs nothing there.
constexpr GstSeekFlags kSeekFlags
    = static_cast<GstSeekFlags>(GST_SEEK_FLAG_FLUSH | GST_SEEK_FLAG_ACCURATE);

bool seekPipeline(GstElement *pipeline, std::int64_t positionMs)
{
    return gst_element_seek_simple(pipeline, GST_FORMAT_TIME, kSeekFlags, positionMs * GST_MSECOND);
}

void resetPlaybinForReload(GstElement *playbin, bool waitForResume)
{
    // playbin can refuse to stop while it sets up the successor, and goes on
    // playing then. The way to NULL always completes.
    if (gst_element_set_state(playbin, GST_STATE_READY) != GST_STATE_CHANGE_SUCCESS) {
        gst_element_set_state(playbin, GST_STATE_NULL);
        if (gst_element_set_state(playbin, GST_STATE_READY) != GST_STATE_CHANGE_SUCCESS) return;
    }
    // A queued PLAYING or ASYNC_DONE from the old load can trigger the new
    // seek before preroll finishes. Unlinking a successor can also post a
    // stream error. Discard the old load's messages until the next open.
    if (GstBus *bus = gst_element_get_bus(playbin)) {
        gst_bus_set_flushing(bus, TRUE);
        if (!waitForResume) gst_bus_set_flushing(bus, FALSE);
        gst_object_unref(bus);
    }
}

PlaybackBackend::OutputFailure classifyOutputFailure(const GError *error, GstObject *source, GstElement *sink)
{
    using Failure = PlaybackBackend::OutputFailure;
    // Automatic sinks can report errors through a child element.
    if (!source || !sink || (source != GST_OBJECT(sink) && !gst_object_has_as_ancestor(source, GST_OBJECT(sink))))
        return Failure::None;
    if (error && error->domain == GST_RESOURCE_ERROR) {
        switch (error->code) {
        case GST_RESOURCE_ERROR_BUSY:
            return Failure::Busy;
        case GST_RESOURCE_ERROR_OPEN_WRITE:
        case GST_RESOURCE_ERROR_OPEN_READ_WRITE:
            return Failure::OpenFailed;
        }
    }
    return Failure::Other;
}

const char *classifyGstError(const GError *error, bool hostPolicyViolation,
                             const std::shared_ptr<HostStreamSession> &session,
                             const std::string &rawText)
{
    if (hostPolicyViolation
        || (error != nullptr && error->domain == GST_RESOURCE_ERROR
            && error->code == GST_RESOURCE_ERROR_SETTINGS)
        || containsIgnoreCase(rawText, "delivery policy")) {
        return "delivery_policy_violation";
    }
    if (session) {
        const std::string code = session->lastFailureCode();
        if (code == std::string_view("delivery_policy_violation")) return "delivery_policy_violation";
        if (code == std::string_view("continuation_rejected")) return "continuation_rejected";
        if (code == std::string_view("stream_truncated")) return "stream_truncated";
        if (code == std::string_view("source_open_failed")) return "source_open_failed";
    }
    if (error != nullptr) {
        if (error->domain == GST_RESOURCE_ERROR) {
            switch (error->code) {
            case GST_RESOURCE_ERROR_NOT_FOUND:
            case GST_RESOURCE_ERROR_OPEN_READ:
            case GST_RESOURCE_ERROR_READ:
            case GST_RESOURCE_ERROR_OPEN_READ_WRITE:
                return "source_open_failed";
            default:
                break;
            }
        }
        if (error->domain == GST_STREAM_ERROR) {
            return "decode_error";
        }
    }
    return "playback_error";
}

} // namespace

struct GStreamerPlaybackBackend::ServiceHandoff {
    const std::uint64_t generation;
    const std::uint64_t attempt;
    const std::string uri;
    const std::shared_ptr<HostStreamSession> session;
    std::atomic<bool> attached{false};
    std::atomic<bool> atSink{false};
    std::atomic<bool> rendered{false};
    GstClockTime previousEnd = GST_CLOCK_TIME_NONE; // Serialized sink pad only.
};

// GObject closures and Gst pad probes retain their data through in-flight calls.
// The last closure acknowledges retirement even if it was disconnected mid-call.
struct GStreamerPlaybackBackend::GraphCallbacks {
    using Ref = std::shared_ptr<GraphCallbacks>;
    explicit GraphCallbacks(GStreamerPlaybackBackend *backend)
        : owner(backend)
        , loop(backend->m_loop)
        , alive(backend->aliveToken())
    {
        gst_segment_init(&segment, GST_FORMAT_TIME);
    }
    static constexpr std::uint64_t closed = std::numeric_limits<std::uint64_t>::max();
    std::atomic<std::uint64_t> boundary{0};
    std::atomic<bool> localPrepared{false};
    std::atomic<bool> holdLocalPrepared{false};
    std::atomic<bool> deferredLocalAboutToFinish{false};
    std::atomic<bool> expectInitialStreamStart{false};
    std::atomic<std::shared_ptr<ServiceHandoff>> route;
    // Audio-pad skip fallback for unindexed or non-seekable streams: drops decoded
    // buffers before skipTargetNs and adjusts the sink segment so playback starts
    // accurately at the requested timestamp without requiring upstream byte seeks.
    std::atomic<std::int64_t> skipTargetNs{-1};
    std::atomic<bool> skipPrerollMode{false};
    std::atomic<bool> skipSendingSegment{false};
    std::atomic<bool> usedAudioSkip{false};
    std::atomic<std::uint64_t> skipDroppedBuffers{0};
    std::atomic<std::uint64_t> skipGeneration{0};
    // Only the serialized audio sink pad accesses the segment and its stream boundary.
    GstSegment segment;
    GstPlaybackAnalysis analysis;
    std::shared_ptr<ServiceHandoff> incoming;
    static void observeBuffer(const Ref &graph, GstPad *pad, GstBuffer *buffer);
    ~GraphCallbacks() { drained.set_value(); }
    GStreamerPlaybackBackend *owner;
    muzaiten::native::EventLoop *loop = nullptr;
    muzaiten::native::AliveToken alive;
    std::atomic<bool> active{true};
    std::promise<void> drained;
    std::vector<gulong> handlers;

    static bool isActive(gpointer data) { return (*static_cast<Ref *>(data))->active.load(); }
    // Keeps the backend in place for one short use on a GStreamer thread. Null
    // once the graph is retired. Retiring waits for it, so nothing that can
    // stall, such as a call into the sink, may happen while it is held.
    struct Owner {
        explicit Owner(GraphCallbacks &graph)
            : lock(graph.ownerMutex)
            , backend(graph.active.load() ? graph.owner : nullptr)
        {
        }
        explicit operator bool() const { return backend != nullptr; }
        GStreamerPlaybackBackend *operator->() const { return backend; }
        std::shared_lock<std::shared_mutex> lock;
        GStreamerPlaybackBackend *backend;
    };
    std::shared_mutex ownerMutex;
    void retire()
    {
        const std::unique_lock lock(ownerMutex);
        active.store(false);
    }
    // The event loop can be gone once the backend is, so it is held in place too.
    void post(muzaiten::native::EventLoop::Task task)
    {
        const Owner held(*this);
        if (held && loop != nullptr) muzaiten::native::postGuarded(*loop, alive, std::move(task));
    }
    static void drop(gpointer data) { delete static_cast<Ref *>(data); }
    static void dropClosure(gpointer data, GClosure *) { drop(data); }
};

void GStreamerPlaybackBackend::GraphCallbacks::observeBuffer(const Ref &graph, GstPad *pad, GstBuffer *buffer)
{
    const auto route = graph->route.load();
    if (!route || route->rendered.load() || !GST_BUFFER_PTS_IS_VALID(buffer)
        || graph->segment.format != GST_FORMAT_TIME) return;
    const auto pts = GST_BUFFER_PTS(buffer);
    if (graph->incoming != route) {
        if (GST_BUFFER_DURATION_IS_VALID(buffer)) {
            const auto end = gst_segment_to_running_time(&graph->segment, GST_FORMAT_TIME, pts + GST_BUFFER_DURATION(buffer));
            GstPlaybackTiming::afterRendered(pad, [route, end] { route->previousEnd = end; });
        }
        return;
    }
    const auto start = gst_segment_to_running_time(&graph->segment, GST_FORMAT_TIME, pts);
    std::optional<std::int64_t> gap;
    if (GST_CLOCK_TIME_IS_VALID(start) && GST_CLOCK_TIME_IS_VALID(route->previousEnd))
        gap = std::int64_t(start) - std::int64_t(route->previousEnd);
    GstPlaybackTiming::afterRendered(pad, [graph, route, gap] {
        if (!graph->active.load() || route->rendered.exchange(true)) return;
        PlaybackTiming::record(route->attempt, PlaybackTiming::attemptToken(route->attempt),
                               "gapless-handoff", gap.has_value(), nullptr, gap);
        PlaybackTiming::mark(route->attempt, "first-audio-rendered");
        graph->post([weak = std::weak_ptr(graph), route] {
            const auto live = weak.lock();
            if (live && live->active.load() && live->owner->m_hostSession == route->session)
                live->owner->firstAudioRendered(route->attempt);
        });
    });
}

// Outlives the backend while a hung graph still holds its thread.
struct GStreamerPlaybackBackend::Retirements {
    std::mutex mutex;
    std::condition_variable idle;
    int running = 0;
    // Cleared by the backend's destructor. The loop may be gone after it.
    muzaiten::native::EventLoop *loop = nullptr;
};

GStreamerPlaybackBackend::GStreamerPlaybackBackend(InitPolicy initPolicy, muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_ownerThreadId(std::this_thread::get_id())
    , m_openingTimer(*m_loop)
    , m_pollTimer(*m_loop)
    , m_routeCheckTimer(*m_loop)
    , m_externalMoveTimer(*m_loop)
    , m_transitionTimer(*m_loop)
    , m_retirementTimer(*m_loop)
    , m_seekWatchdog(*m_loop)
{
    assertRuntimeEntry();
    StartupTiming::mark("audio_backend_start");
    m_retirements = std::make_shared<Retirements>();
    m_retirements->loop = m_loop;
    m_profile.backend = std::string("gstreamer");
    m_profile.sink = std::string("auto");
    if (initPolicy == InitPolicy::Eager) {
        ensureGStreamerReady();
        rebuildPipeline();
    }

    const auto alive = aliveToken();
    // The poll timer only runs while the pipeline is live (see updateState);
    // an idle player should not wake the process at 10 Hz.
    m_pollTimer.setInterval(100);
    m_pollTimer.onTimeout([this, alive]() {
        if (alive) poll();
    });
    m_openingTimer.setInterval(100);
    m_openingTimer.onTimeout([this, alive]() {
        if (!alive) return;
        sampleOpening(m_hostSession, m_hostSessionInfo, OpeningCache::Priority::Current);
        sampleOpening(m_preparedSession, m_preparedSessionInfo, OpeningCache::Priority::Next);
        if (m_preparedSession && !m_preparedOpeningSignaled) {
            const auto stats = m_preparedSession->stats();
            if (stats.storedBytes > 0 && (stats.bufferedSeconds >= 9.5 || stats.eof)) {
                m_preparedOpeningSignaled = true;
                serviceOpeningReady(m_preparedSessionInfo.openingKey);
            }
        }
        if (m_specSession) {
            const auto stats = m_specSession->stats();
            const bool ready = stats.storedBytes > 0 && (stats.bufferedSeconds >= 9.5 || stats.eof);
            const bool failed = m_specSession->isCancelled()
                || stats.continuationState == StreamContinuationState::Failed
                || stats.continuationState == StreamContinuationState::Rejected
                || m_specElapsed.elapsedMs() > 8000;
            if (ready) {
                sampleOpening(m_specSession, m_specSessionInfo, OpeningCache::Priority::Speculative);
                auto done = std::exchange(m_specDone, {});
                cancelSpeculativeOpening();
                if (done) done(true);
            } else if (failed) {
                auto done = std::exchange(m_specDone, {});
                cancelSpeculativeOpening();
                if (done) done(false);
            }
        }
        if (!m_hostSession && !m_preparedSession && !m_specSession) m_openingTimer.stop();
    });
    m_retirementTimer.setSingleShot(true);
    m_retirementTimer.onTimeout([this, alive]() {
        if (alive) handleRetirementTimeout();
    });
    m_transitionTimer.setSingleShot(true);
    m_transitionTimer.onTimeout([this, alive]() {
        if (alive) handleTargetTransitionTimeout();
    });
    // Generous for local files, short enough that a wedged flushing seek
    // (possible around a gapless source switch) self-heals instead of leaving
    // the user staring at a frozen 0:00.
    m_seekWatchdog.setSingleShot(true);
    m_seekWatchdog.setInterval(4000);
    m_seekWatchdog.onTimeout([this, alive]() {
        if (alive) handleSeekWatchdogTimeout();
    });
    // A move produces a burst of stream notifications; read the route once
    // they settle.
    m_routeCheckTimer.setSingleShot(true);
    m_routeCheckTimer.setInterval(250);
    m_routeCheckTimer.onTimeout([this, alive]() {
        if (alive) checkCurrentRoute();
    });
    // Long enough for the endpoint monitor to report a removal that caused
    // the move, so an automatic fallback is never taken for a choice.
    m_externalMoveTimer.setSingleShot(true);
    m_externalMoveTimer.setInterval(1000);
    m_externalMoveTimer.onTimeout([this, alive]() {
        if (alive) confirmExternalMove();
    });
    StartupTiming::mark("audio_backend_constructed", initPolicy == InitPolicy::Lazy || m_playbin != nullptr);
}

GStreamerPlaybackBackend::~GStreamerPlaybackBackend()
{
    assertRuntimeEntry();
    invalidateAlive();
    if (m_waitingForInit) GStreamerInit::cancelWait(aliveToken());
    m_pollTimer.stop();
    m_openingTimer.stop();
    m_transitionTimer.stop();
    m_retirementTimer.stop();
    m_seekWatchdog.stop();
    m_routeCheckTimer.stop();
    m_externalMoveTimer.stop();
    m_endpointAddedConn.disconnect();
    m_endpointRemovedConn.disconnect();
    m_streamWatchConn.disconnect();
    if (m_endpoints) m_endpoints->stop();
    if (m_streamWatch) m_streamWatch->stop();
    stopHostFetch();
    discardPreparedServiceOpening();
    cancelSpeculativeOpening();
    m_timing.reset();
    removeAudioSinkProbe();
    retirePipeline();
    {
        std::unique_lock lock(m_retirements->mutex);
        m_retirements->idle.wait_for(lock, std::chrono::milliseconds(kRetirementTimeoutMs),
                                     [this] { return m_retirements->running == 0; });
        m_retirements->loop = nullptr;
    }
    stopReadAhead();
    m_hostFetcher.reset();
    m_endpoints.reset();
    m_streamWatch.reset();
}

void GStreamerPlaybackBackend::assertRuntimeEntry() const
{
    MUZAITEN_ASSERT_NOT_GUI("GStreamerPlaybackBackend");
    assert(m_ownerThreadId == std::this_thread::get_id());
}

void GStreamerPlaybackBackend::ensureGStreamerReady()
{
    if (m_gstInitialized) {
        return;
    }
    initializeGStreamer();
    m_gstInitialized = true;
}

bool GStreamerPlaybackBackend::acceptsSource(const std::string &url) const
{
    const auto parsed = muzaiten::native::parseUrl(url);
    if (!parsed) return false;
    return parsed->scheme == "file" || parsed->scheme == "http" || parsed->scheme == "https";
}

PlaybackBackend::AudioAnalysis GStreamerPlaybackBackend::audioAnalysis()
{
    assertRuntimeEntry();
    if (!m_callbacks || !m_audioSinkProbeId || m_dsdActive || m_state != State::Playing
        || m_targetState != State::Playing || m_waitingForTargetState || m_softPaused
        || m_nativePositionRestore || m_seekInFlight || m_pendingSeekMs >= 0 || m_drainingServiceFetcher) {
        return {};
    }
    const auto frame = m_callbacks->analysis.poll();
    if (!frame.available || (m_serviceHandoff && m_serviceHandoff->atSink.load())) return {};
    // The new sink stream can precede the runtime's preparedTrackStarted.
    const std::unique_lock lock(m_mutex, std::try_to_lock);
    return lock && !m_gaplessStartQueued ? frame : AudioAnalysis{};
}

void GStreamerPlaybackBackend::setProfile(const PlaybackProfile &profile)
{
    assertRuntimeEntry();
    // Only rebuild the pipeline when an output-affecting field actually changes;
    // read-ahead (and any other non-output tweak) must not tear down a playing
    // pipeline.  This keeps a settings change seamless for the user.
    const bool rebuild = (m_playbin == nullptr) || outputConfigDiffers(m_profile, profile);
    if (rebuild && !m_waitingForInit) {
        m_waitingStart.reset();
        noteTransportRequest();
        ++m_sourceRevision;
        observeRouteBeforeClose();
    }
    const bool preferenceChanged = m_profile.mode != profile.mode
        || m_profile.sharedEndpoint != profile.sharedEndpoint;
    const bool leavingExclusive = (m_profile.mode == std::string("bit-perfect") || m_dsdActive)
        && profile.mode == std::string("shared") && !profile.device.empty();
    const bool sharedDeviceChanged = profile.mode == std::string("shared")
        && !profile.device.empty() && m_profile.device != profile.device;
    if (leavingExclusive || sharedDeviceChanged) {
        m_needSharedHandoffTarget = true;
    }
    m_profile = profile;
    m_openings.setBudgetBytes(static_cast<std::int64_t>(std::clamp(profile.openingCacheMb, 1, 256)) * 1024 * 1024);
    if (preferenceChanged) {
        // A newer explicit choice replaces a mixer move not yet adopted.
        clearRouteOverride();
    }
    if (!m_gstInitialized) {
        m_softPaused = false;
        m_pendingSeekMs = -1;
        m_waitingForOutput = false;
        m_waitingForDirect = false;
        m_resumeOnOutput = false;
        finishTargetTransition();
        publishOutputStatus();
        return;
    }
    if (rebuild) {
        m_softPaused = false;
        m_pendingSeekMs = -1;
        m_waitingForOutput = false;
        m_waitingForDirect = false;
        m_resumeOnOutput = false;
        finishTargetTransition();
        rebuildPipeline();
        // OutputController owns transport restoration for output changes. It must
        // coordinate the rebuild with PipeWire ownership first; restoring here
        // as well races a second play/seek and can lose either position or
        // play/pause intent during shared ↔ bit-perfect transitions.
        return;
    }

    publishOutputStatus();

    // Apply the read-ahead change live against the current source.
    if (m_profile.readAheadMb <= 0) {
        stopReadAhead();
    } else if (m_readAheadFd < 0 && !m_serviceSource) {
        std::string uri;
        {
            std::scoped_lock locker(m_mutex);
            uri = m_currentUri;
        }
        if (!uri.empty()) {
            startReadAhead(uri);
        }
    }
}

bool GStreamerPlaybackBackend::outputConfigDiffers(const PlaybackProfile &a,
                                                   const PlaybackProfile &b)
{
    return a.backend != b.backend
        || a.mode != b.mode
        || a.sink != b.sink
        || a.device != b.device
        || a.softwareVolume != b.softwareVolume
        || a.replayGain != b.replayGain
        || (b.replayGain
            && (a.replayGainMode != b.replayGainMode || a.replayGainPreampDb != b.replayGainPreampDb))
        || a.allowResample != b.allowResample
        || a.releaseSinkOnPause != b.releaseSinkOnPause
        || (a.mode == std::string("shared")
            && (a.sharedEndpoint != b.sharedEndpoint
                || a.sharedEndpointFallback != b.sharedEndpointFallback));
}

void GStreamerPlaybackBackend::play(const std::string &url)
{
    startSource(url, State::Playing);
}

void GStreamerPlaybackBackend::loadPaused(const std::string &url)
{
    startSource(url, State::Paused);
}

void GStreamerPlaybackBackend::startSource(const std::string &url, State target)
{
    m_waitingStart.reset();
    assertRuntimeEntry();
    const auto startMs = std::exchange(m_nextStartMs, 0);
    clearFailureState();
    m_timing.reset();
    if (url.empty()) {
        failPendingTimingOpen();
        return;
    }
    if (!acceptsSource(url)) {
        failPendingTimingOpen();
        recordFailureState("playback_error", std::string("Unsupported media address"));
        updateState(State::Error);
        errorOccurred(m_lastErrorMessage, OutputFailure::None);
        return;
    }
    noteTransportRequest();
    ++m_sourceRevision;
    const std::string uri = uriForUrl(url);
    m_serviceSource = std::exchange(m_nextServiceUri, {}) == uri;
    m_activeServiceStreamInfo = (m_serviceSource && std::exchange(m_nextServiceStreamUri, {}) == uri)
        ? std::exchange(m_nextServiceStreamInfo, {})
        : ServiceStreamInfo{};
    if (!m_serviceSource || !m_activeServiceStreamInfo.restoringPosition) {
        m_pendingAudioSkipOnNextOpenMs = -1;
    }
    m_hostPolicyViolation = false;
    m_deferredDsdUri.clear();
    observeRouteBeforeClose();
    const bool native = m_pendingOutputMode == OutputMode::NativeDsd && !m_serviceSource;
    if (m_waitingForInit || !GStreamerInit::isReady()) {
        // A single continuation opens the latest request. Transport commands
        // edit or discard it just as they do while a device is closing.
        {
            std::scoped_lock lock(m_mutex);
            m_preparedUri.clear();
        }
        m_waitingStart = WaitingStart{url, target, native};
        const bool subscribe = !std::exchange(m_waitingForInit, true);
        updateState(target == State::Playing ? State::Buffering : State::Paused);
        if (subscribe) {
            GStreamerInit::whenReady(*m_loop, aliveToken(), [this] {
                m_waitingForInit = false;
                resumeWaitingStart();
            });
        }
        return;
    }
    if (native) {
        playDsd(url, target);
        return;
    }
    // Coming back from native DSD: rebuild the playbin the normal path expects.
    // Same after a pipeline error — GStreamer only guarantees recovery through
    // NULL, and a fresh playbin is the reliable way to leave the failed state
    // behind (READY alone can keep dead elements inside uridecodebin).
    if (m_dsdActive && m_profile.mode == std::string("shared") && !m_profile.device.empty()) {
        m_needSharedHandoffTarget = true;
    }
    if (m_dsdActive || m_state == State::Error || m_playbin == nullptr || hasSource()) {
        rebuildPipeline();
    }
    if (m_playbin == nullptr) {
        failPendingTimingOpen();
        return;
    }
    if (m_nextTimingAttempt) {
        PlaybackTiming::mark(m_nextTimingAttempt, "pipeline-ready");
    }

    if (!waitForRetirement(url, target, false)) openPlaybin(url, target, startMs);
}

void GStreamerPlaybackBackend::openPlaybin(const std::string &url, State target, std::int64_t positionMs,
                                           const std::string &preparedNextUri)
{
    m_softPaused = false;
    m_pendingSeekMs = -1;
    m_lastRecoveryUri.clear();
    m_lastRecoveryPositionMs = -1;
    m_graphActivated = true;
    gst_element_set_state(m_playbin, GST_STATE_READY);
    resetTimeline();
    if (!loadUri(uriForUrl(url), target, positionMs, preparedNextUri)) return;
    if (!m_softPaused) m_pollTimer.start();
    if (m_serviceSource) stopReadAhead();
    else startReadAhead(url);
}

bool GStreamerPlaybackBackend::waitForRetirement(const std::string &url, State target, bool native)
{
    if (canOpenAfterRetirement(native)) return false;
    m_waitingStart = WaitingStart{url, target, native};
    m_retirementTimer.start(kRetirementTimeoutMs);
    finishTargetTransition();
    updateState(target == State::Playing ? State::Buffering : State::Paused);
    return true;
}

bool GStreamerPlaybackBackend::tooManyUnfinishedCloses() const
{
    const std::scoped_lock lock(m_retirements->mutex);
    return m_retirements->running >= kMaxUnfinishedCloses;
}

bool GStreamerPlaybackBackend::canOpenAfterRetirement(bool native) const
{
    if (tooManyUnfinishedCloses()) return false;
    const bool closingExclusive = std::ranges::any_of(m_closingGraphs, &ClosingGraph::exclusive);
    if (closingExclusive || native || m_graphExclusive) return m_closingGraphs.empty();
    return m_closingGraphs.size() < kMaxClosingGraphs;
}

void GStreamerPlaybackBackend::retirementFinished(std::uint64_t id)
{
    std::erase_if(m_closingGraphs, [id](const ClosingGraph &graph) { return graph.id == id; });
    resumeWaitingStart();
}

void GStreamerPlaybackBackend::handleRetirementTimeout()
{
    if (!m_waitingStart || m_waitingForInit) return;
    // A shared output that hangs while closing holds nothing the next song
    // needs. An exclusive device must be free before it is opened again.
    const auto overdue = std::chrono::steady_clock::now() - std::chrono::milliseconds(kRetirementTimeoutMs);
    std::erase_if(m_closingGraphs, [overdue](const ClosingGraph &graph) {
        return !graph.exclusive && graph.since <= overdue;
    });
    if (canOpenAfterRetirement(m_waitingStart->native)) {
        resumeWaitingStart();
        return;
    }
    const bool full = tooManyUnfinishedCloses();
    if (!full && std::ranges::none_of(m_closingGraphs, [overdue](const ClosingGraph &graph) {
            return graph.exclusive && graph.since <= overdue;
        })) {
        m_retirementTimer.start(kRetirementTimeoutMs);
        return;
    }
    m_waitingStart.reset();
    failPendingTimingOpen();
    recordFailureState("playback_error", std::string(full ? "Too many earlier songs are still closing"
                                                          : "The audio device is still held by an earlier song"));
    m_targetState = State::Error;
    finishTargetTransition();
    updateState(State::Error);
    errorOccurred(m_lastErrorMessage, OutputFailure::None);
}

void GStreamerPlaybackBackend::resumeWaitingStart()
{
    if (!m_waitingStart || !canOpenAfterRetirement(m_waitingStart->native)) return;
    const auto start = *std::exchange(m_waitingStart, std::nullopt);
    if (!start.native) {
        std::string prepared;
        {
            std::scoped_lock lock(m_mutex);
            prepared = std::exchange(m_preparedUri, {});
        }
        if (!m_playbin) {
            rebuildPipeline();
            if (!m_playbin) {
                failPendingTimingOpen();
                return;
            }
            if (m_nextTimingAttempt) PlaybackTiming::mark(m_nextTimingAttempt, "pipeline-ready");
        }
        openPlaybin(start.url, start.target, std::max<std::int64_t>(0, start.seekMs), prepared);
        return;
    }
    const auto revision = m_sourceRevision;
    playDsd(start.url, start.target);
    if (start.seekMs >= 0 && revision == m_sourceRevision) seek(start.seekMs);
}

void GStreamerPlaybackBackend::setOutputMode(OutputMode mode, const std::string &dsdDevice)
{
    assertRuntimeEntry();
    m_pendingOutputMode = mode;
    m_dsdDevice = dsdDevice;
}

PlaybackBackend::DsdSupport GStreamerPlaybackBackend::dsdSupport() const
{
    assertRuntimeEntry();
    initializeGStreamer();
    DsdSupport support;
    // The .dsf/.dsdiff demuxer comes from gst-libav; the DSD→PCM decoders too.
    // dsdconvert (gst-plugins-base) plus alsasink's audio/x-dsd support give the
    // native passthrough leg.
    const bool demux = factoryExists("avdemux_dsf");
    const bool decoder = factoryExists("avdec_dsd_lsbf") || factoryExists("avdec_dsd_msbf")
                         || factoryExists("avdec_dsd_lsbf_planar") || factoryExists("avdec_dsd_msbf_planar");
    support.pcmDecode = demux && decoder;
    support.nativePassthrough = demux && factoryExists("dsdconvert");
    return support;
}

void GStreamerPlaybackBackend::dsdPadAddedCallback(GstElement *demux, GstPad *pad, void *userData)
{
    auto *convert = static_cast<GstElement *>(userData);
    GstPad *sinkPad = gst_element_get_static_pad(convert, "sink");
    if (sinkPad == nullptr) {
        return;
    }
    if (!gst_pad_is_linked(sinkPad)) {
        const GstPadLinkReturn linkRet = gst_pad_link(pad, sinkPad);
        if (linkRet != GST_PAD_LINK_OK && demux != nullptr) {
            GST_ELEMENT_ERROR(demux, CORE, NEGOTIATION,
                              ("Failed to link DSD demuxer pad (code %d)", static_cast<int>(linkRet)),
                              (nullptr));
        }
    }
    gst_object_unref(sinkPad);
}

bool GStreamerPlaybackBackend::buildDsdPipeline(const std::string &filePath, std::string *error)
{
    GstElement *src = gst_element_factory_make("filesrc", nullptr);
    GstElement *demux = gst_element_factory_make("avdemux_dsf", nullptr);
    GstElement *convert = gst_element_factory_make("dsdconvert", nullptr);
    const bool silent = clockedNullOutput();
    GstElement *sink = gst_element_factory_make(silent ? "fakesink" : "alsasink", nullptr);
    if (src == nullptr || demux == nullptr || convert == nullptr || sink == nullptr) {
        for (GstElement *e : {src, demux, convert, sink}) {
            if (e != nullptr) {
                gst_object_unref(e);
            }
        }
        if (error != nullptr) {
            *error = std::string("DSD playback needs the gst-plugins-bad and gst-libav plugins");
        }
        return false;
    }

    g_object_set(G_OBJECT(src), "location", filePath.c_str(), nullptr);
    // Native DSD must reach the DAC's raw hw device; the shared PipeWire/Pulse
    // path cannot carry audio/x-dsd. The orchestration supplies the device.
    const std::string device = !m_dsdDevice.empty() ? m_dsdDevice : m_profile.device;
    if (silent) g_object_set(sink, "sync", TRUE, nullptr);
    else if (!device.empty()) {
        g_object_set(G_OBJECT(sink), "device", device.c_str(), nullptr);
    }

    GstElement *pipeline = gst_pipeline_new("muzaiten-dsd");
    if (pipeline == nullptr) {
        for (GstElement *e : {src, demux, convert, sink}) {
            gst_object_unref(e);
        }
        if (error != nullptr) {
            *error = std::string("Failed to create the DSD pipeline");
        }
        return false;
    }

    // gst_bin_add_many takes ownership; unref(pipeline) below frees the children
    // if linking fails.
    gst_bin_add_many(GST_BIN(pipeline), src, demux, convert, sink, nullptr);
    if (!gst_element_link(src, demux) || !gst_element_link(convert, sink)) {
        gst_object_unref(pipeline);
        if (error != nullptr) {
            *error = std::string("Failed to link the DSD pipeline");
        }
        return false;
    }
    // avdemux_dsf exposes its DSD src pad only once it has parsed the header.
    g_signal_connect(demux, "pad-added", G_CALLBACK(dsdPadAddedCallback), convert);

    m_playbin = pipeline;
    m_audioSink = GST_ELEMENT(gst_object_ref(sink));
    if (m_nextTimingAttempt) observeOpen(sink, false);
    m_graphExclusive = true;
    m_graphActivated = true;
    m_dsdActive = true;
    return true;
}

void GStreamerPlaybackBackend::playDsd(const std::string &url, State targetState)
{
    ensureGStreamerReady();
    clearFailureState();
    m_timing.reset();
    const auto localPathOpt = muzaiten::native::localPathFromFileUrlFlexible(url);
    const std::string filePath = localPathOpt ? *localPathOpt : std::string();
    if (filePath.empty()) {
        failPendingTimingOpen();
        recordFailureState("playback_error", std::string("Native DSD playback requires a local file"));
        errorOccurred(m_lastErrorMessage, OutputFailure::None);
        return;
    }
    m_deferredDsdUri.clear();

    // Tear down whatever pipeline is live (playbin or an earlier DSD graph) and
    // build a fresh DSD passthrough graph for this file.
    m_nativePositionRestore = false;
    m_nativeRestoreRelease = false;
    m_softPaused = false;
    m_pendingSeekMs = -1;
    m_lastRecoveryUri.clear();
    m_lastRecoveryPositionMs = -1;
    finishTargetTransition();
    clearSeekInFlight();
    stopReadAhead();
    {
        std::scoped_lock locker(m_mutex);
        m_currentUri.clear();
        m_playingUri.clear();
        m_preparedUri.clear();
        invalidateGaplessAdvanceLocked();
    }
    removeAudioSinkProbe();
    retirePipeline();
    m_dsdActive = false;
    resetTimeline();

    if (waitForRetirement(url, targetState, true)) return;
    if (m_directCheck && !measurementNullOutput()) {
        const DirectDevice device = checkDirectDevice(!m_dsdDevice.empty() ? m_dsdDevice : m_profile.device);
        if (!device.available) {
            deferDsdStart(url, targetState, device.label);
            return;
        }
        m_dsdDevice = device.hwPath;
    }
    std::string error;
    if (!buildDsdPipeline(filePath, &error)) {
        failPendingTimingOpen();
        recordFailureState("playback_error", error);
        m_targetState = State::Error;
        finishTargetTransition();
        updateState(State::Error);
        errorOccurred(error, OutputFailure::None);
        return;
    }

    {
        std::scoped_lock locker(m_mutex);
        m_currentUri = uriForUrl(url);
        m_playingUri = m_currentUri;
        m_preparedUri.clear();
        invalidateGaplessAdvanceLocked();
    }
    publishOutputStatus();
    beginTargetTransition(targetState);
    gst_element_set_state(m_playbin, targetState == State::Playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
    // As with playbin, the real transition (and any preroll failure) arrives over
    // the bus; the poll timer must be running to drain it.
    m_pollTimer.start();
    startReadAhead(url);
}

bool GStreamerPlaybackBackend::authorizeSourceOpen(const std::string &uri, State targetState, std::int64_t positionMs)
{
    if (!m_serviceSource || serviceSourceMayOpen(uri)) return true;

    // Drop the URI and pending bus transitions before the player can resolve
    // again. A later start or stop supersedes this recovery request.
    const auto revision = m_sourceRevision + 1;
    stop();
    muzaiten::native::postGuarded(*m_loop, aliveToken(), [this, revision, targetState, positionMs] {
        if (revision == m_sourceRevision)
            serviceSourceOpenBlocked(std::max<std::int64_t>(0, positionMs), targetState == State::Playing);
    });
    return false;
}

bool GStreamerPlaybackBackend::loadUri(const std::string &uri, State targetState, std::int64_t positionMs,
                                       const std::string &preparedNextUri)
{
    if (m_outputFailureRevision) clearFailureState();
    m_prerollReported = false;
    m_serviceProgress.invalidate();
    clearNativePositionRestore();
    clearSeekInFlight();
    const bool direct = m_profile.mode == std::string("bit-perfect");
    const bool waiting = direct ? !prepareDirectOpen() : mustWaitForOutput();
    if (!authorizeSourceOpen(uri, targetState, positionMs)) {
        failPendingTimingOpen();
        return false;
    }
    const bool network = isHttpOrHttps(uri);
    observeOpen(m_audioSink, network);
    const bool useHost = useHostFetcherFor(uri);
    if (!waiting) {
        if (useHost) {
            startHostFetch(uri, positionMs > 0 || m_activeServiceStreamInfo.restoringPosition);
        } else {
            stopHostFetch();
        }
    } else {
        stopHostFetch();
    }
    {
        std::scoped_lock locker(m_mutex);
        m_currentUri = uri;
        m_playingUri = uri;
        m_preparedUri = preparedNextUri;
        if (m_callbacks) {
            m_callbacks->localPrepared.store(!preparedNextUri.empty(), std::memory_order_release);
            m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
            m_callbacks->deferredLocalAboutToFinish.store(false, std::memory_order_release);
        }
        invalidateGaplessAdvanceLocked();
    }
    const std::string gstUri = useHost ? nextHostAppsrcUri() : uri;
    g_object_set(G_OBJECT(m_playbin), "uri", gstUri.c_str(), nullptr);

    if (waiting) {
        // Hold the source in READY, exactly like a soft pause, so the
        // output's return (or a later resume) opens it at this position.
        m_softPaused = true;
        m_resumePositionMs = std::max<std::int64_t>(0, positionMs > 0 ? positionMs : m_pendingAudioSkipOnNextOpenMs);
        m_pendingSeekMs = -1;
        m_waitingForOutput = true;
        m_waitingForDirect = direct;
        m_resumeOnOutput = targetState == State::Playing;
        finishTargetTransition();
        if (m_positionMs != m_resumePositionMs) {
            m_positionMs = m_resumePositionMs;
            positionChanged(m_positionMs);
        }
        updateState(m_resumeOnOutput ? State::Buffering : State::Paused);
        publishOutputStatus();
        return true;
    }
    m_waitingForOutput = false;
    m_waitingForDirect = false;
    m_resumeOnOutput = false;
    const std::int64_t preArmedSkipMs = (m_serviceSource && m_activeServiceStreamInfo.restoringPosition)
        ? std::exchange(m_pendingAudioSkipOnNextOpenMs, -1)
        : -1;
    if (preArmedSkipMs > 0 && m_callbacks && m_audioSinkProbeId) {
        m_callbacks->skipGeneration.fetch_add(1, std::memory_order_acq_rel);
        m_callbacks->skipPrerollMode.store(true, std::memory_order_release);
        m_callbacks->skipTargetNs.store(preArmedSkipMs * GST_MSECOND, std::memory_order_release);
        m_callbacks->usedAudioSkip.store(true, std::memory_order_release);
        m_audioSkipInFlight = true;
        m_seekInFlight = true;
        m_lastSeekMs = preArmedSkipMs;
        {
            std::scoped_lock locker(m_mutex);
            if (m_hostSession) {
                m_hostSession->setAllowSequentialForwardSkip(false);
                m_hostSession->setSeekInFlight(true);
            }
        }
        if (m_positionMs != preArmedSkipMs) {
            m_positionMs = preArmedSkipMs;
            positionChanged(m_positionMs);
        }
        applyStreamTarget();
        beginTargetTransition(targetState);
        m_transitionTimer.stop();
        resetServiceProgress();
        if (m_callbacks) {
            m_callbacks->expectInitialStreamStart.store(true, std::memory_order_release);
            m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
        }
        gst_element_set_state(m_playbin, targetState == State::Playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
        m_pollTimer.start();
        return true;
    }
    applyStreamTarget();
    beginTargetTransition(targetState);
    if (positionMs > 0) {
        queuePositionRestore(positionMs);
    } else {
        if (m_callbacks) {
            m_callbacks->expectInitialStreamStart.store(true, std::memory_order_release);
            m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
        }
        gst_element_set_state(m_playbin, targetState == State::Playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
    }
    m_pollTimer.start();
    return true;
}

void GStreamerPlaybackBackend::failPendingTimingOpen()
{
    PlaybackTiming::mark(std::exchange(m_nextTimingAttempt, 0), "backend-open", false);
}

void GStreamerPlaybackBackend::observeOpen(GstElement *sink, bool network)
{
    const auto attempt = std::exchange(m_nextTimingAttempt, 0);
    m_currentTimingAttempt = attempt;
    PlaybackTiming::mark(attempt, "backend-open");
    const auto alive = aliveToken();
    auto *loop = m_loop;
    const std::uint64_t revision = m_sourceRevision;
    m_timing = std::make_unique<GstPlaybackTiming>(attempt, m_playbin, sink, network,
        [this, loop, alive, revision](std::uint64_t renderedAttempt) {
            if (!alive || loop == nullptr) return;
            muzaiten::native::postGuarded(*loop, alive, [this, alive, revision, renderedAttempt] {
                if (m_sourceRevision == revision) {
                    pollBus();
                    if (alive && m_sourceRevision == revision)
                        firstAudioRendered(renderedAttempt);
                }
            });
        });
}

void GStreamerPlaybackBackend::setSourceIdentity(const std::string &stableMediaUri, const std::string &resolvedUrl)
{
    assertRuntimeEntry();
    const std::string &uri = resolvedUrl;
    m_nextServiceUri = stableMediaUri.starts_with("muzaiten-ext:") ? uri : std::string();
    std::vector<std::string> liveUris;
    {
        const std::scoped_lock locker(m_mutex);
        liveUris = {m_currentUri, m_playingUri, m_preparedUri, m_deferredDsdUri};
    }
    liveUris.push_back(uri);
    std::erase_if(m_redactedSourceUris, [&liveUris](const std::string &registered) {
        return std::find(liveUris.begin(), liveUris.end(), registered) == liveUris.end();
    });
    if (stableMediaUri.starts_with("muzaiten-ext:") || PlaybackRedaction::isRemote(uri)) {
        std::erase(m_redactedSourceUris, uri);
        m_redactedSourceUris.push_back(uri);
    }
}

void GStreamerPlaybackBackend::setServiceStreamInfo(const std::string &resolvedUrl, const ServiceStreamInfo &info)
{
    assertRuntimeEntry();
    m_nextServiceStreamUri = uriForUrl(resolvedUrl);
    m_nextServiceStreamInfo = info;
}

void GStreamerPlaybackBackend::prepareServiceOpening(const std::string &url, const ServiceStreamInfo &info,
                                                      bool wholeTrack)
{
    assertRuntimeEntry();
    discardPreparedServiceOpening();
    if (effectiveStreamFetcherMode() != StreamFetcherMode::Host || info.openingKey.empty()) {
        if (info.readFinished) info.readFinished();
        return;
    }
    std::string checked = url;
    const auto clock = serviceClock();
    const std::int64_t nowMs = clock
        ? clock()
        : std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::system_clock::now().time_since_epoch())
              .count();
    if (!HostStreamSession::validateUrlPolicy(checked, info.deliveryKind)
        || (info.expiresAtMs > 0 && info.expiresAtMs <= nowMs + 30000)) {
        if (info.readFinished) info.readFinished();
        return;
    }
    auto continuationAllowed = std::make_shared<std::atomic<bool>>(true);
    NetworkStreamRequest request;
    request.url = checked;
    request.deliveryKind = info.deliveryKind;
    request.representation = info.representation;
    request.codec = info.codec;
    request.bitrateKbps = info.bitrateKbps;
    request.sampleRateHz = info.sampleRateHz;
    request.bitDepth = info.bitDepth;
    request.channels = info.channels;
    request.durationMs = info.durationMs;
    request.expiresAtMs = info.expiresAtMs;
    request.bufferCapacityBytes = m_openings.budgetBytes();
    request.prefetchWholeTrack = wholeTrack && info.representation.mode == StreamRepresentation::Mode::Ranged
        && info.representation.contentLength > 0
        && info.representation.contentLength <= request.bufferCapacityBytes * 9 / 10;
    request.clock = clock;
    request.mayContinue = [continuationAllowed]() {
        return continuationAllowed->load(std::memory_order_acquire);
    };
    request.readFinished = info.readFinished;
    m_preparedWholeTrack = request.prefetchWholeTrack;
    m_preparedContinuationAllowed = std::move(continuationAllowed);
    m_preparedFetcher = std::make_unique<HostStreamFetcher>();
    m_preparedSession = m_preparedFetcher->open(std::move(request));
    m_preparedSessionInfo = info;
    m_preparedSessionUrl = checked;
    m_preparedOpeningSignaled = false;
    m_openingTimer.start();
}

void GStreamerPlaybackBackend::fetchSpeculativeOpening(const std::string &url, const ServiceStreamInfo &info,
                                                        SpeculativeDone done)
{
    assertRuntimeEntry();
    cancelSpeculativeOpening();
    std::string checked = url;
    if (effectiveStreamFetcherMode() != StreamFetcherMode::Host || info.openingKey.empty()
        || !HostStreamSession::validateUrlPolicy(checked, info.deliveryKind)) {
        if (info.readFinished) info.readFinished();
        if (done) done(false);
        return;
    }
    auto continuationAllowed = std::make_shared<std::atomic<bool>>(true);
    NetworkStreamRequest request;
    request.url = checked;
    request.deliveryKind = info.deliveryKind;
    request.representation = info.representation;
    request.codec = info.codec;
    request.bitrateKbps = info.bitrateKbps;
    request.sampleRateHz = info.sampleRateHz;
    request.bitDepth = info.bitDepth;
    request.channels = info.channels;
    request.durationMs = info.durationMs;
    request.expiresAtMs = info.expiresAtMs;
    request.bufferCapacityBytes = m_openings.budgetBytes();
    request.clock = serviceClock();
    request.mayContinue = [continuationAllowed]() {
        return continuationAllowed->load(std::memory_order_acquire);
    };
    request.readFinished = info.readFinished;
    m_specContinuationAllowed = std::move(continuationAllowed);
    m_specFetcher = std::make_unique<HostStreamFetcher>();
    m_specSession = m_specFetcher->open(std::move(request));
    m_specSessionInfo = info;
    m_specDone = std::move(done);
    m_specElapsed.start();
    m_openingTimer.start();
}

void GStreamerPlaybackBackend::cancelSpeculativeOpening()
{
    assertRuntimeEntry();
    if (m_specContinuationAllowed) m_specContinuationAllowed->store(false, std::memory_order_release);
    m_specContinuationAllowed.reset();
    if (m_specSession) m_specSession->cancel();
    m_specSession.reset();
    retireFetcher(std::move(m_specFetcher));
    m_specSessionInfo = {};
    auto done = std::exchange(m_specDone, {});
    if (done) done(false);
}

void GStreamerPlaybackBackend::retireFetcher(std::unique_ptr<HostStreamFetcher> fetcher)
{
    if (!fetcher) return;
    m_retiredFetchers.push_back(std::move(fetcher));
    muzaiten::native::postGuarded(*m_loop, aliveToken(), [this] { m_retiredFetchers.clear(); });
}

bool GStreamerPlaybackBackend::preparedServiceOpeningUsable(const std::string &url, const std::string &openingKey) const
{
    assertRuntimeEntry();
    if (!m_preparedSession || m_preparedSession->isCancelled() || url != m_preparedSessionUrl
        || (!openingKey.empty() && openingKey != m_preparedSessionInfo.openingKey)) return false;
    const auto state = m_preparedSession->continuationState();
    return m_preparedSession->stats().storedBytes > 0
        && state != StreamContinuationState::Failed && state != StreamContinuationState::Rejected
        && (m_preparedSession->readerOpen() || m_preparedSession->restReceived()
            || (m_preparedSessionInfo.representation.mode == StreamRepresentation::Mode::Ranged
                && state == StreamContinuationState::Completed));
}

void GStreamerPlaybackBackend::discardPreparedServiceOpening()
{
    assertRuntimeEntry();
    sampleOpening(m_preparedSession, m_preparedSessionInfo, OpeningCache::Priority::Next);
    if (m_preparedContinuationAllowed) m_preparedContinuationAllowed->store(false, std::memory_order_release);
    m_preparedContinuationAllowed.reset();
    if (m_preparedSession) m_preparedSession->cancel();
    m_preparedSession.reset();
    retireFetcher(std::move(m_preparedFetcher));
    m_preparedSessionInfo = {};
    m_preparedSessionUrl.clear();
    m_preparedOpeningSignaled = false;
    m_preparedWholeTrack = false;
}

void GStreamerPlaybackBackend::purgeServiceOpenings(const std::string &extensionId,
                                                     const std::string &connectionId, const std::string &leaseId)
{
    assertRuntimeEntry();
    m_openings.purge(extensionId, connectionId, leaseId);
    if (m_hostSession && (extensionId.empty() || m_hostSessionInfo.extensionId == extensionId)
        && (connectionId.empty() || m_hostSessionInfo.connectionId == connectionId)
        && (leaseId.empty() || m_hostSessionInfo.leaseId == leaseId)) {
        m_hostSessionInfo.openingKey.clear();
        if (!extensionId.empty() && m_hostContinuationAllowed) {
            m_hostContinuationAllowed->store(false, std::memory_order_release);
        }
    }
    const auto &prepared = m_preparedSessionInfo;
    if (m_preparedSession && (extensionId.empty() || prepared.extensionId == extensionId)
        && (connectionId.empty() || prepared.connectionId == connectionId)
        && (leaseId.empty() || prepared.leaseId == leaseId)) {
        if (m_preparedContinuationAllowed) m_preparedContinuationAllowed->store(false, std::memory_order_release);
        m_preparedContinuationAllowed.reset();
        if (m_preparedSession) m_preparedSession->cancel();
        m_preparedSession.reset();
        retireFetcher(std::move(m_preparedFetcher));
        m_preparedSessionInfo = {};
        m_preparedSessionUrl.clear();
        m_preparedOpeningSignaled = false;
        m_preparedWholeTrack = false;
    }
    if (m_specSession && (extensionId.empty() || m_specSessionInfo.extensionId == extensionId)
        && (connectionId.empty() || m_specSessionInfo.connectionId == connectionId)
        && (leaseId.empty() || m_specSessionInfo.leaseId == leaseId)) {
        cancelSpeculativeOpening();
    }
}

void GStreamerPlaybackBackend::sampleOpening(const std::shared_ptr<HostStreamSession> &session,
                                              const ServiceStreamInfo &info, OpeningCache::Priority priority)
{
    if (!session || session->isCancelled() || info.openingKey.empty()) return;
    const auto stats = session->stats();
    if (stats.continuationState == StreamContinuationState::Rejected
        || stats.continuationState == StreamContinuationState::Failed) return;
    const std::int64_t desired = m_preparedWholeTrack && session == m_preparedSession
        ? info.representation.contentLength : static_cast<std::int64_t>(stats.bytesPerSecond * 10.0);
    const std::int64_t bytes = std::clamp<std::int64_t>(desired,
                                           16 * 1024, m_openings.budgetBytes());
    // This runs ten times a second for as long as a stream is open. Copy only
    // while the opening still grows.
    if (m_openings.holds(info.openingKey, std::min(bytes, stats.windowEnd), info.leaseId)) {
        m_openings.promote(info.openingKey, priority);
        return;
    }
    auto opening = session->snapshotOpening(bytes);
    if (!opening.empty()) {
        m_openings.put(info.openingKey, std::move(opening), info.extensionId,
                       info.connectionId, info.leaseId, priority);
    }
}

void GStreamerPlaybackBackend::setStreamFetcherModeOverride(std::optional<StreamFetcherMode> mode)
{
    assertRuntimeEntry();
    m_fetcherModeOverride = mode;
}

void GStreamerPlaybackBackend::setStreamBufferCapacityOverride(std::int64_t capacityBytes)
{
    assertRuntimeEntry();
    m_bufferCapacityOverride = std::max<std::int64_t>(0, capacityBytes);
}

void GStreamerPlaybackBackend::setContinuationStallTimeoutMs(int timeoutMs)
{
    assertRuntimeEntry();
    m_continuationStallTimeoutMs = std::max(100, timeoutMs);
}

StreamFetcherMode GStreamerPlaybackBackend::effectiveStreamFetcherMode() const
{
    if (m_fetcherModeOverride.has_value()) return *m_fetcherModeOverride;
    return resolveStreamFetcherMode(m_profile.streamFetcher);
}

std::optional<HostStreamStats> GStreamerPlaybackBackend::activeHostStreamStats() const
{
    assertRuntimeEntry();
    std::shared_ptr<HostStreamSession> session;
    {
        std::scoped_lock locker(m_mutex);
        session = m_hostSession;
    }
    if (!session) return std::nullopt;
    return session->stats();
}

bool GStreamerPlaybackBackend::playbinSoftVolumeEnabled() const
{
    assertRuntimeEntry();
    if (m_playbin == nullptr || m_dsdActive) return false;
    constexpr int kGstPlayFlagSoftVolume = (1 << 4);
    gint flags = 0;
    g_object_get(G_OBJECT(m_playbin), "flags", &flags, nullptr);
    return (flags & kGstPlayFlagSoftVolume) != 0;
}

bool GStreamerPlaybackBackend::playbinReplayGainActive() const
{
    assertRuntimeEntry();
    if (m_playbin == nullptr || m_dsdActive) return false;
    GstElement *filter = nullptr;
    g_object_get(G_OBJECT(m_playbin), "audio-filter", &filter, nullptr);
    if (filter == nullptr) return false;
    GstElementFactory *factory = gst_element_get_factory(filter);
    const bool isRg = factory != nullptr
        && g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "rgvolume") == 0;
    gst_object_unref(filter);
    return isRg;
}

void GStreamerPlaybackBackend::sourceSetupCallback(GstElement *playbin, GstElement *source, void *userData)
{
    const auto &graph = *static_cast<GraphCallbacks::Ref *>(userData);
    graph->boundary.store(0);
    auto *factory = gst_element_get_factory(source);
    if (factory != nullptr && std::strcmp(GST_OBJECT_NAME(factory), "appsrc") == 0 && graph->active.load()) {
        const auto route = graph->route.load();
        if (route) {
            gchar *uri = gst_uri_handler_get_uri(GST_URI_HANDLER(source));
            const bool matches = uri && route->uri == uri;
            g_free(uri);
            if (matches) {
                route->attached.store(true);
                route->session->attachAppsrc(source);
                return;
            }
        }
        std::shared_ptr<HostStreamSession> session;
        {
            const GraphCallbacks::Owner self(*graph);
            if (!self) return;
            std::scoped_lock locker(self->m_mutex);
            session = self->m_hostSession;
        }
        if (session) {
            session->attachAppsrc(source);
            return;
        }
    }
    configureNetworkSource(playbin, source, nullptr);
}

bool GStreamerPlaybackBackend::useHostFetcherFor(const std::string &uri) const
{
    if (!m_serviceSource) return false;
    if (!isHttpOrHttps(uri)) {
        return false;
    }
    return effectiveStreamFetcherMode() == StreamFetcherMode::Host;
}

void GStreamerPlaybackBackend::adoptPreparedFetcher()
{
    retireFetcher(std::move(m_hostFetcher));
    m_hostFetcher = std::move(m_preparedFetcher);
    m_hostSessionInfo = std::exchange(m_preparedSessionInfo, {});
    m_hostContinuationAllowed = std::exchange(m_preparedContinuationAllowed, nullptr);
    if (!m_hostContinuationAllowed) {
        m_hostContinuationAllowed = std::make_shared<std::atomic<bool>>(true);
    }
    {
        std::scoped_lock locker(m_mutex);
        m_hostSession = std::exchange(m_preparedSession, nullptr);
    }
    m_preparedSessionUrl.clear();
    m_preparedOpeningSignaled = false;
    m_preparedWholeTrack = false;
    m_openings.promote(m_hostSessionInfo.openingKey, OpeningCache::Priority::Current);
}

HostStreamSession::RuntimeHooks GStreamerPlaybackBackend::makeHostRuntimeHooks(
    std::uint64_t revision, std::uint64_t attempt, const std::string &openingKey,
    std::shared_ptr<std::atomic<bool>> continuationAllowed)
{
    const GstPlaybackTiming::Handle timingHandle = m_timing ? m_timing->handle() : GstPlaybackTiming::Handle{};
    const auto alive = aliveToken();
    auto *loop = m_loop;
    HostStreamSession::RuntimeHooks hooks;
    hooks.timingAttempt = attempt;
    hooks.continuationStallTimeoutMs = m_continuationStallTimeoutMs;
    if (continuationAllowed) {
        hooks.mayContinue = [allowed = std::move(continuationAllowed)]() {
            return allowed->load(std::memory_order_acquire);
        };
    }
    hooks.timingHook = [timingHandle, attempt](const char *stage, bool ok) {
        if (timingHandle) timingHandle.markStage(stage, ok);
        else PlaybackTiming::mark(attempt, stage, ok);
    };
    hooks.headersHook = [timingHandle, attempt](bool ok, const char *reason) {
        if (timingHandle) timingHandle.markSourceHeaders(ok, reason);
        else PlaybackTiming::mark(attempt, "source-headers", ok, reason);
    };
    hooks.firstBufferHook = [timingHandle, attempt]() {
        if (timingHandle) timingHandle.markSourceFirstBuffer(true);
        else PlaybackTiming::mark(attempt, "source-first-buffer", true);
    };
    hooks.continuationStalled = [this, loop, alive, revision](bool terminal) {
        if (!alive || loop == nullptr) return;
        muzaiten::native::postGuarded(*loop, alive, [this, revision, terminal]() {
            handleHostContinuationStalled(revision, terminal);
        });
    };
    hooks.continuationRejected = [this, loop, alive, revision, key = openingKey](const std::string &) {
        if (!alive || loop == nullptr) return;
        muzaiten::native::postGuarded(*loop, alive, [this, revision, key]() {
            m_openings.erase(key);
            handleHostContinuationRejected(revision);
        });
    };
    hooks.fatalError = [this, loop, alive, revision](const std::string &message) {
        if (!alive || loop == nullptr) return;
        if (containsIgnoreCase(message, "delivery policy")) {
            muzaiten::native::postGuarded(*loop, alive, [this, revision]() {
                if (revision == m_sourceRevision) m_hostPolicyViolation = true;
            });
        }
    };
    return hooks;
}

bool GStreamerPlaybackBackend::canArmServiceHandoff() const
{
    const std::uint64_t expected = m_serviceHandoff ? m_serviceHandoff->generation : 0;
    return m_callbacks && !m_callbacks->usedAudioSkip.load(std::memory_order_acquire)
        && m_callbacks->boundary.load() == expected
        && m_audioSinkProbeId && !m_graphExclusive && !m_dsdActive && !m_seekInFlight
        && m_state == State::Playing && m_targetState == State::Playing;
}

bool GStreamerPlaybackBackend::armServiceHandoff(std::uint64_t generation, std::uint64_t attempt)
{
    if (m_serviceHandoff || !canArmServiceHandoff() || !m_preparedSession) return false;
    auto handoff = std::make_shared<ServiceHandoff>(
        generation, attempt, "appsrc://prepared-" + std::to_string(generation), m_preparedSession);
    m_callbacks->route.store(handoff);
    std::uint64_t idle = 0;
    if (!m_callbacks->boundary.compare_exchange_strong(idle, generation)) {
        m_callbacks->route.store(nullptr);
        return false;
    }
    m_serviceHandoff = std::move(handoff);
    return true;
}

void GStreamerPlaybackBackend::commitClaimedServiceHandoff()
{
    assertRuntimeEntry();
    if (m_serviceHandoff && m_callbacks->boundary.load() != m_serviceHandoff->generation)
        commitServiceHandoff(m_serviceHandoff);
}

void GStreamerPlaybackBackend::withdrawServiceHandoff()
{
    const auto handoff = m_serviceHandoff;
    if (!handoff) return;
    std::uint64_t expected = handoff->generation;
    if (m_callbacks->boundary.compare_exchange_strong(expected, 0)) {
        m_callbacks->route.store(nullptr);
        m_serviceHandoff.reset();
    } else {
        commitServiceHandoff(handoff);
    }
}

void GStreamerPlaybackBackend::commitServiceHandoff(std::shared_ptr<ServiceHandoff> handoff)
{
    if (m_serviceHandoff != handoff) return;
    m_serviceHandoff.reset();
    const std::string uri = uriForUrl(m_preparedSessionUrl);
    if (handoff->atSink.load()) {
        stopHostFetch();
    } else {
        // A command can observe the claim while the sink is still draining the outgoing stream.
        sampleOpening(m_hostSession, m_hostSessionInfo, OpeningCache::Priority::Previous);
        m_drainingServiceFetcher = std::move(m_hostFetcher);
    }
    adoptPreparedFetcher();
    {
        std::scoped_lock lock(m_mutex);
        m_currentUri = m_playingUri = uri;
    }
    m_activeServiceStreamInfo = m_hostSessionInfo;
    m_serviceSource = true;
    m_hostPolicyViolation = false;
    m_currentTimingAttempt = handoff->attempt;
    const auto revision = ++m_sourceRevision;
    {
        std::shared_ptr<HostStreamSession> adopted;
        {
            std::scoped_lock locker(m_mutex);
            adopted = m_hostSession;
        }
        if (adopted) {
            adopted->rebindRuntimeHooks(
                makeHostRuntimeHooks(revision, m_currentTimingAttempt, m_hostSessionInfo.openingKey,
                                     m_hostContinuationAllowed));
        }
    }
    resetServiceProgress();
    const auto previousPosition = std::exchange(m_positionMs, 0);
    const auto previousDuration = std::exchange(m_durationMs, m_hostSessionInfo.durationMs);
    preparedTrackStarted();
    if (revision != m_sourceRevision) return;
    if (previousPosition != m_positionMs) positionChanged(m_positionMs);
    if (previousDuration != m_durationMs) durationChanged(m_durationMs);
}

void GStreamerPlaybackBackend::startHostFetch(const std::string &uri, bool restoringPosition)
{
    stopHostFetch();
    const std::string &url = uri;
    if (m_preparedSession && m_preparedSessionUrl == url
        && m_preparedSessionInfo.openingKey == m_activeServiceStreamInfo.openingKey
        && preparedServiceOpeningUsable(url, m_activeServiceStreamInfo.openingKey)) {
        adoptPreparedFetcher();
        std::shared_ptr<HostStreamSession> adopted;
        {
            std::scoped_lock locker(m_mutex);
            adopted = m_hostSession;
        }
        if (adopted) {
            adopted->setAllowSequentialForwardSkip(restoringPosition);
            adopted->rebindRuntimeHooks(
                makeHostRuntimeHooks(m_sourceRevision, m_currentTimingAttempt, m_hostSessionInfo.openingKey,
                                     m_hostContinuationAllowed));
        }
        if (m_timing) {
            const auto timing = m_timing->handle();
            timing.markSourceHeaders();
            timing.markSourceFirstBuffer();
        }
        PlaybackTiming::mark(m_currentTimingAttempt, "prepared-hit");
        m_openingTimer.start();
        return;
    }
    if (!m_hostFetcher) {
        m_hostFetcher = std::make_unique<HostStreamFetcher>();
    }
    const auto reservationToken = beginServiceRead(url);

    NetworkStreamRequest req;
    req.url = url;
    req.deliveryKind = m_activeServiceStreamInfo.deliveryKind;
    req.representation = m_activeServiceStreamInfo.representation;
    req.codec = m_activeServiceStreamInfo.codec;
    req.bitrateKbps = m_activeServiceStreamInfo.bitrateKbps;
    req.sampleRateHz = m_activeServiceStreamInfo.sampleRateHz;
    req.bitDepth = m_activeServiceStreamInfo.bitDepth;
    req.channels = m_activeServiceStreamInfo.channels;
    req.durationMs = m_activeServiceStreamInfo.durationMs;
    req.expiresAtMs = m_activeServiceStreamInfo.expiresAtMs;
    req.timingAttempt = m_currentTimingAttempt;
    req.bufferCapacityBytes = m_bufferCapacityOverride > 0
        ? m_bufferCapacityOverride
        : resolveStreamBufferBytes(m_profile.streamBufferMb);
    req.continuationStallTimeoutMs = m_continuationStallTimeoutMs;
    req.allowSequentialForwardSkip = restoringPosition;
    req.clock = serviceClock();
    if (m_activeServiceStreamInfo.representation.mode == StreamRepresentation::Mode::Ranged) {
        if (const auto cached = m_openings.get(m_activeServiceStreamInfo.openingKey)) {
            req.initialOpeningBytes = *cached;
            m_openings.put(m_activeServiceStreamInfo.openingKey, *cached,
                           m_activeServiceStreamInfo.extensionId, m_activeServiceStreamInfo.connectionId,
                           m_activeServiceStreamInfo.leaseId, OpeningCache::Priority::Current);
            PlaybackTiming::mark(m_currentTimingAttempt, "opening-cache-hit");
        }
    }

    m_hostContinuationAllowed = std::make_shared<std::atomic<bool>>(true);
    auto hooks = makeHostRuntimeHooks(m_sourceRevision, m_currentTimingAttempt,
                                      m_activeServiceStreamInfo.openingKey, m_hostContinuationAllowed);
    req.mayContinue = std::move(hooks.mayContinue);
    req.timingHook = std::move(hooks.timingHook);
    req.headersHook = std::move(hooks.headersHook);
    req.firstBufferHook = std::move(hooks.firstBufferHook);
    req.continuationStalled = std::move(hooks.continuationStalled);
    req.continuationRejected = std::move(hooks.continuationRejected);
    req.fatalError = std::move(hooks.fatalError);
    const auto alive = aliveToken();
    auto *loop = m_loop;
    req.readFinished = [this, loop, alive, reservationToken]() {
        if (!alive || loop == nullptr || !reservationToken.has_value()) return;
        muzaiten::native::postGuarded(*loop, alive, [this, reservationToken]() {
            endServiceRead(*reservationToken);
        });
    };

    auto session = m_hostFetcher->open(std::move(req));
    {
        std::scoped_lock locker(m_mutex);
        m_hostSession = std::move(session);
    }
    m_hostSessionInfo = m_activeServiceStreamInfo;
    m_openingTimer.start();
}

void GStreamerPlaybackBackend::stopHostFetch()
{
    if (m_hostContinuationAllowed) {
        m_hostContinuationAllowed->store(false, std::memory_order_release);
    }
    m_hostContinuationAllowed.reset();
    std::shared_ptr<HostStreamSession> previous;
    {
        std::scoped_lock locker(m_mutex);
        previous = std::exchange(m_hostSession, nullptr);
    }
    sampleOpening(previous, m_hostSessionInfo, OpeningCache::Priority::Previous);
    m_hostSessionInfo = {};
    if (previous) {
        previous->cancel();
    }
}

void GStreamerPlaybackBackend::handleHostContinuationStalled(std::uint64_t revision, bool terminal)
{
    if (revision != m_sourceRevision) return;
    if (terminal) {
        recordFailureState("stream_truncated", std::string("Stream connection closed unexpectedly"));
    }
    serviceContinuationStalled(terminal);
    if (terminal && revision == m_sourceRevision) {
        stopHostFetch();
        m_targetState = State::Error;
        finishTargetTransition();
        updateState(State::Error);
        errorOccurred(m_lastErrorMessage, OutputFailure::None);
    }
}

void GStreamerPlaybackBackend::handleHostContinuationRejected(std::uint64_t revision)
{
    if (revision != m_sourceRevision) return;
    const std::int64_t pos = std::max<std::int64_t>(0, resumePosition());
    const bool playing = m_targetState == State::Playing || m_state == State::Playing;
    if (m_serviceSource && !serviceSourceOpenBlocked.empty()) {
        recordTimingFailure("continuation_rejected");
        requestServiceReResolve(pos, playing);
        return;
    }
    recordFailureState("continuation_rejected", std::string("Stream playback failed"));
    stopHostFetch();
    m_targetState = State::Error;
    finishTargetTransition();
    updateState(State::Error);
    errorOccurred(m_lastErrorMessage, OutputFailure::None);
}

void GStreamerPlaybackBackend::requestServiceReResolve(std::int64_t positionMs, bool playing, bool useAudioSkip)
{
    const auto revision = m_sourceRevision + 1;
    stop();
    if (useAudioSkip && positionMs > 0) {
        m_pendingAudioSkipOnNextOpenMs = positionMs;
    }
    muzaiten::native::postGuarded(*m_loop, aliveToken(), [this, revision, positionMs, playing]() {
        if (revision == m_sourceRevision) {
            serviceSourceOpenBlocked(std::max<std::int64_t>(0, positionMs), playing);
        }
    });
}

void GStreamerPlaybackBackend::recordTimingFailure(const char *code)
{
    if (m_timing) {
        m_timing->close(code);
    } else if (m_currentTimingAttempt && code != nullptr && code[0] != '\0') {
        PlaybackTiming::mark(m_currentTimingAttempt, "playback-error", false, code);
    }
}

void GStreamerPlaybackBackend::recordFailureState(const char *code, const std::string &message)
{
    m_lastErrorCode = (code != nullptr && code[0] != '\0')
        ? std::string(code)
        : std::string("playback_error");
    m_lastErrorMessage = message;
    recordTimingFailure(code);
}

void GStreamerPlaybackBackend::clearFailureState()
{
    m_outputFailureRevision.reset();
    m_lastErrorCode.clear();
    m_lastErrorMessage.clear();
}

void GStreamerPlaybackBackend::cancelAudioSkip()
{
    m_audioSkipInFlight = false;
    if (m_callbacks) {
        m_callbacks->skipGeneration.fetch_add(1, std::memory_order_acq_rel);
        m_callbacks->skipTargetNs.store(-1, std::memory_order_release);
        m_callbacks->skipPrerollMode.store(false, std::memory_order_release);
    }
}

bool GStreamerPlaybackBackend::startAudioSkip(std::int64_t positionMs, bool allowLiveInPlace, bool playing)
{
    if (m_playbin == nullptr || !m_callbacks || m_audioSinkProbeId == 0 || m_dsdActive) {
        return false;
    }
    const std::int64_t targetMs = std::max<std::int64_t>(0, positionMs);
    std::shared_ptr<HostStreamSession> session;
    std::string uri;
    {
        std::scoped_lock locker(m_mutex);
        session = m_hostSession;
        uri = m_playingUri.empty() ? m_currentUri : m_playingUri;
    }

    if (allowLiveInPlace && targetMs > 0 && m_state == State::Playing
        && m_targetState == State::Playing && !m_waitingForTargetState && !m_nativePositionRestore) {
        gint64 curNs = GST_CLOCK_TIME_NONE;
        const std::int64_t currentMs = gst_element_query_position(m_playbin, GST_FORMAT_TIME, &curNs)
            ? clockTimeToMs(curNs)
            : std::max<std::int64_t>(0, m_positionMs);
        if (targetMs > currentMs + 50) {
            m_callbacks->skipGeneration.fetch_add(1, std::memory_order_acq_rel);
            m_callbacks->skipPrerollMode.store(false, std::memory_order_release);
            m_callbacks->skipTargetNs.store(targetMs * GST_MSECOND, std::memory_order_release);
            m_callbacks->usedAudioSkip.store(true, std::memory_order_release);
            m_audioSkipInFlight = true;
            m_seekInFlight = true;
            m_lastSeekMs = targetMs;
            if (session) session->setSeekInFlight(true);
            if (m_serviceSource) {
                m_transitionTimer.stop();
                resetServiceProgress();
            } else {
                m_seekWatchdog.start();
            }
            m_pollTimer.start();
            if (m_positionMs != targetMs) {
                m_positionMs = targetMs;
                positionChanged(m_positionMs);
            }
            return true;
        }
    }

    if (session) {
        if (!session->canRewindToStart()) {
            return false;
        }
        std::string cachedOpening;
        if (!session->hasOpeningBuffered()
            && session->representationMode() == StreamRepresentation::Mode::Ranged
            && !m_hostSessionInfo.openingKey.empty()) {
            if (const auto cached = m_openings.get(m_hostSessionInfo.openingKey)) {
                cachedOpening = *cached;
            }
        }
        session->detachAppsrc();
        // Going through NULL ensures uridecodebin drops the previous appsrc so
        // source-setup fires again when reattaching the rewound session.
        gst_element_set_state(m_playbin, GST_STATE_NULL);
        if (GstBus *bus = gst_element_get_bus(m_playbin)) {
            gst_bus_set_flushing(bus, TRUE);
            gst_bus_set_flushing(bus, FALSE);
            gst_object_unref(bus);
        }
        if (!session->rewindToStartForReattach(cachedOpening)) {
            return false;
        }
        session->setAllowSequentialForwardSkip(false);
        session->setSeekInFlight(true);
        m_callbacks->skipGeneration.fetch_add(1, std::memory_order_acq_rel);
        if (targetMs > 0) {
            m_callbacks->skipPrerollMode.store(true, std::memory_order_release);
            m_callbacks->skipTargetNs.store(targetMs * GST_MSECOND, std::memory_order_release);
            m_callbacks->usedAudioSkip.store(true, std::memory_order_release);
        } else {
            m_callbacks->skipPrerollMode.store(false, std::memory_order_release);
            m_callbacks->skipTargetNs.store(-1, std::memory_order_release);
        }
        m_audioSkipInFlight = targetMs > 0;
        m_seekInFlight = true;
        m_lastSeekMs = targetMs;
        m_pendingSeekMs = -1;
        const std::string hostUri = nextHostAppsrcUri();
        g_object_set(G_OBJECT(m_playbin), "uri", hostUri.c_str(), nullptr);
    } else {
        if (uri.empty()) return false;
        if (m_serviceSource && !serviceSourceMayOpen(uri)) {
            return false;
        }
        gst_element_set_state(m_playbin, GST_STATE_READY);
        if (GstBus *bus = gst_element_get_bus(m_playbin)) {
            gst_bus_set_flushing(bus, TRUE);
            gst_bus_set_flushing(bus, FALSE);
            gst_object_unref(bus);
        }
        m_callbacks->skipGeneration.fetch_add(1, std::memory_order_acq_rel);
        if (targetMs > 0) {
            m_callbacks->skipPrerollMode.store(true, std::memory_order_release);
            m_callbacks->skipTargetNs.store(targetMs * GST_MSECOND, std::memory_order_release);
            m_callbacks->usedAudioSkip.store(true, std::memory_order_release);
        } else {
            m_callbacks->skipPrerollMode.store(false, std::memory_order_release);
            m_callbacks->skipTargetNs.store(-1, std::memory_order_release);
        }
        m_audioSkipInFlight = targetMs > 0;
        m_seekInFlight = true;
        m_lastSeekMs = targetMs;
        m_pendingSeekMs = -1;
        g_object_set(G_OBJECT(m_playbin), "uri", uri.c_str(), nullptr);
    }

    applyStreamTarget();
    const State targetState = playing ? State::Playing : State::Paused;
    beginTargetTransition(targetState);
    if (m_serviceSource) {
        m_transitionTimer.stop();
        resetServiceProgress();
    } else {
        m_seekWatchdog.start();
    }
    gst_element_set_state(m_playbin, targetState == State::Playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
    m_pollTimer.start();
    if (m_positionMs != targetMs) {
        m_positionMs = targetMs;
        positionChanged(m_positionMs);
    }
    return true;
}

void GStreamerPlaybackBackend::completeAudioSkip(std::uint64_t generation, std::int64_t ptsMs)
{
    if (!m_audioSkipInFlight || !m_callbacks
        || generation != m_callbacks->skipGeneration.load(std::memory_order_acquire)) {
        return;
    }
    m_audioSkipInFlight = false;
    m_seekWatchdog.stop();
    m_seekInFlight = false;
    {
        std::scoped_lock locker(m_mutex);
        if (m_hostSession) {
            m_hostSession->setAllowSequentialForwardSkip(false);
            m_hostSession->setSeekInFlight(false);
        }
    }
    if (ptsMs >= 0 && m_positionMs != ptsMs) {
        m_positionMs = ptsMs;
        positionChanged(m_positionMs);
    }
    if (m_queuedSeekMs >= 0) {
        const std::int64_t next = std::exchange(m_queuedSeekMs, -1);
        const std::uint64_t rev = m_sourceRevision;
        const bool sought = issueSeek(next);
        if (rev != m_sourceRevision) return;
        if (!sought && (m_nativePositionRestore || m_serviceSource)) {
            failPositionRestore(std::string("Could not seek to requested position"),
                                m_nativePositionRestore ? "position_restore_failed" : "seek_failed");
        }
        return;
    }
    if (!m_waitingForTargetState && !m_softPaused && !m_nativePositionRestore) {
        pollPosition();
    }
}

void GStreamerPlaybackBackend::prepareNext(const std::string &url)
{
    assertRuntimeEntry();
    std::string uri;
    if (!url.empty() && acceptsSource(url) && uriForUrl(url) != m_nextServiceUri) {
        uri = uriForUrl(url);
        // Pull the next track's head into the page cache now so the gapless
        // hand-off doesn't stall on a cold read; the persistent sliding window
        // is set up later in onGaplessTrackAdvanced().
        warmFileHead(url);
    }
    std::scoped_lock locker(m_mutex);
    m_preparedUri = uri;
    if (m_callbacks) m_callbacks->localPrepared.store(!uri.empty());
}

void GStreamerPlaybackBackend::setGaplessStopPending(bool pending)
{
    assertRuntimeEntry();
    std::scoped_lock locker(m_mutex);
    m_gaplessStopPending = pending;
    if (pending) {
        m_preparedUri.clear();
    }
}

void GStreamerPlaybackBackend::pause()
{
    serviceHandoffInterrupted("pause");
    assertRuntimeEntry();
    if (m_waitingStart) {
        m_waitingStart->target = State::Paused;
        updateState(State::Paused);
        return;
    }
    if (!hasSource()) return;
    if (m_waitingForOutput) {
        // Nothing is open; only the intent for the endpoint's return changes.
        m_resumeOnOutput = false;
        updateState(State::Paused);
        publishOutputStatus();
        return;
    }
    // Native DSD holds the ALSA device exclusively, so pausing must release it
    // (READY) just like bit-perfect — otherwise the card stays locked while idle.
    const bool release = m_profile.mode == std::string("bit-perfect")
        || m_profile.releaseSinkOnPause || m_dsdActive;
    if (m_nativePositionRestore) {
        m_nativeRestoreRelease = release;
        if (!m_serviceSource || m_targetState != State::Paused) beginTargetTransition(State::Paused);
        return;
    }
    pauseInternal(release);
}

void GStreamerPlaybackBackend::pauseInternal(bool release)
{
    if (m_timing) m_timing->setPlayingRequested(false);
    if (m_playbin == nullptr) {
        return;
    }

    if (m_nativePositionRestore && release && (m_pendingSeekMs >= 0 || m_seekInFlight)) {
        m_nativeRestoreRelease = true;
        return;
    }

    // If the sink already accepted the successor, make it current before this
    // user action observes or mutates transport state. Otherwise a pause that
    // wins the Qt event race could reload the outgoing URI at the successor's
    // position.
    commitSinkStartedGaplessAdvanceIfNeeded();

    std::int64_t handoffPositionMs = -1;
    bool handoffPending = false;
    {
        std::scoped_lock locker(m_mutex);
        handoffPending = m_gaplessAdvancePending;
    }
    if (handoffPending && !m_dsdActive) {
        gint64 pos = GST_CLOCK_TIME_NONE;
        GstElement *const posTarget = m_audioSink != nullptr ? m_audioSink : m_playbin;
        handoffPositionMs = gst_element_query_position(posTarget, GST_FORMAT_TIME, &pos)
            ? clockTimeToMs(pos)
            : std::max<std::int64_t>(0, m_positionMs);
        if (release) {
            std::string audibleUri;
            std::string nextUri;
            {
                std::scoped_lock locker(m_mutex);
                audibleUri = m_playingUri.empty() ? m_currentUri : m_playingUri;
                nextUri = m_currentUri;
                m_currentUri = audibleUri;
                m_preparedUri.clear();
                if (m_callbacks) {
                    m_callbacks->localPrepared.store(false, std::memory_order_release);
                    m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
                }
                invalidateGaplessAdvanceLocked();
            }
            if (audibleUri.empty()) return;
            m_resumePositionMs = handoffPositionMs;
            observeRouteBeforeClose();
            stopHostFetch();
            m_softPaused = true;
            m_serviceProgress.invalidate();
            resetPlaybinForReload(m_playbin, /*waitForResume=*/true);
            g_object_set(G_OBJECT(m_playbin), "uri", audibleUri.c_str(), nullptr);
            {
                std::scoped_lock locker(m_mutex);
                m_preparedUri = nextUri;
                if (m_callbacks) m_callbacks->localPrepared.store(!nextUri.empty(), std::memory_order_release);
            }
            m_pendingSeekMs = -1;
            clearSeekInFlight();
            clearNativePositionRestore();
            finishTargetTransition();
            updateState(m_waitingForOutput && m_resumeOnOutput ? State::Buffering : State::Paused);
            return;
        }
        // about-to-finish has already handed playbin the successor URI. Restore
        // the still-audible source before pausing and keep that successor armed.
        if (!reloadCurrentAtPosition(handoffPositionMs, State::Paused)) return;
    }

    if (release) {
        // Capture position before tearing down the pipeline. The query can fail
        // transiently (e.g. mid-flush); the polled position is then the best
        // truth we have — don't let a failed query reset the resume point to 0.
        gint64 pos = GST_CLOCK_TIME_NONE;
        if (m_nativePositionRestore) {
            m_resumePositionMs = m_pendingSeekMs >= 0 ? m_pendingSeekMs : m_lastSeekMs;
        } else if (m_pendingSeekMs >= 0 || m_seekInFlight) {
            m_resumePositionMs = resumePosition();
        } else if (handoffPositionMs >= 0) {
            m_resumePositionMs = handoffPositionMs;
        } else if (gst_element_query_position(m_playbin, GST_FORMAT_TIME, &pos)) {
            m_resumePositionMs = clockTimeToMs(pos);
        } else {
            m_resumePositionMs = std::max<std::int64_t>(0, m_positionMs);
        }
        observeRouteBeforeClose();
        stopHostFetch();
        m_softPaused = true;
        m_serviceProgress.invalidate();
        // READY releases the audio device but keeps the element graph intact
        // so re-preroll on resume is fast. playbin closes its sink on the way,
        // while alsasink in the native DSD graph stays open until NULL. State
        // messages from the way down are suppressed in handleMessage while
        // m_softPaused is true.
        gst_element_set_state(m_playbin, m_dsdActive ? GST_STATE_NULL : GST_STATE_READY);
        if (m_callbacks) m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
        m_pendingSeekMs = -1;
        clearSeekInFlight();
        clearNativePositionRestore();
        finishTargetTransition();
        updateState(m_waitingForOutput && m_resumeOnOutput ? State::Buffering : State::Paused);
    } else if (handoffPositionMs < 0) {
        requestTransportState(State::Paused);
    }
}

void GStreamerPlaybackBackend::resume()
{
    assertRuntimeEntry();
    if (state() == State::Paused) PlaybackTiming::mark(m_currentTimingAttempt, "resume-request");
    if (m_waitingStart) {
        m_waitingStart->target = State::Playing;
        updateState(State::Buffering);
        return;
    }
    if (!m_deferredDsdUri.empty()) {
        // playDsd() checks the device again and defers once more if absent.
        const std::string uri = std::exchange(m_deferredDsdUri, std::string());
        const std::int64_t resumeAt = m_positionMs;
        playDsd(uri, State::Playing);
        if (resumeAt <= 0) return;
        if (m_waitingStart) m_waitingStart->seekMs = resumeAt;
        else if (!m_deferredDsdUri.empty()) resetTimeline(resumeAt);
        else if (m_dsdActive) queuePositionRestore(resumeAt);
        return;
    }
    if (m_playbin == nullptr || !hasSource()) {
        return;
    }

    if (m_nativePositionRestore) {
        if (m_waitingForOutput) {
            m_resumeOnOutput = true;
            updateState(State::Buffering);
            publishOutputStatus();
        } else {
            m_nativeRestoreRelease = false;
            if (!m_serviceSource || m_targetState != State::Playing) beginTargetTransition(State::Playing);
        }
        return;
    }
    if (m_softPaused) {
        const bool direct = m_profile.mode == std::string("bit-perfect") || m_dsdActive;
        bool present = true;
        if (m_dsdActive && m_directCheck && !measurementNullOutput()) {
            const DirectDevice device = checkDirectDevice(m_dsdDevice);
            present = device.available;
            m_directLabel = device.label;
            if (present && device.hwPath != m_dsdDevice) {
                // The card is back under another number: rebuild the DSD
                // graph on it and resume at the held position.
                std::string uri;
                {
                    std::scoped_lock locker(m_mutex);
                    uri = m_currentUri;
                }
                const std::int64_t resumeAt = m_resumePositionMs;
                playDsd(uri, State::Paused);
                if (m_waitingStart) {
                    m_waitingStart->seekMs = resumeAt;
                    m_waitingStart->target = State::Playing;
                } else {
                    m_pendingSeekMs = resumeAt;
                    beginTargetTransition(State::Playing);
                }
                return;
            }
        } else if (direct) {
            present = prepareDirectOpen();
        } else {
            present = !mustWaitForOutput();
        }
        if (!present) {
            m_waitingForOutput = true;
            m_waitingForDirect = direct;
            m_resumeOnOutput = true;
            updateState(State::Buffering);
            publishOutputStatus();
            return;
        }
        if (!authorizeSourceOpen(m_playingUri, State::Playing, m_resumePositionMs)) return;
        m_waitingForOutput = false;
        m_waitingForDirect = false;
        m_resumeOnOutput = false;
        m_softPaused = false;
        clearFailureState();
        m_pendingAudioSkipOnNextOpenMs = -1;
        if (useHostFetcherFor(m_playingUri)) {
            gst_element_set_state(m_playbin, GST_STATE_NULL);
            startHostFetch(m_playingUri, m_resumePositionMs > 0);
            const std::string hostUri = nextHostAppsrcUri();
            g_object_set(G_OBJECT(m_playbin), "uri", hostUri.c_str(), nullptr);
        }
        if (GstBus *bus = gst_element_get_bus(m_playbin)) {
            // A cancelled handoff keeps the bus flushing throughout pause.
            // Other releases can leave a stale ASYNC_DONE that would fire
            // the restore seek before decodebin links the demuxer.
            gst_bus_set_flushing(bus, TRUE);
            gst_bus_set_flushing(bus, FALSE);
            gst_object_unref(bus);
        }
        beginTargetTransition(State::Playing);
        // Preroll asynchronously; bus messages drive the held-position seek.
        m_prerollReported = false;
        applyStreamTarget();
        queuePositionRestore(m_resumePositionMs);
        return;
    }
    if (m_outputFailureRevision) clearFailureState();
    requestTransportState(State::Playing);
}

void GStreamerPlaybackBackend::setPlaybackFingerprintTarget(const std::string &stableMediaUri)
{
    assertRuntimeEntry();
    const std::scoped_lock locker(m_fpMutex);
    ++m_fpGeneration;
    m_fp.reset();
    m_fpFormat = PcmSampleFormat::Unsupported;
    m_fpSampleRate = 0;
    m_fpChannels = 0;
    m_fpTargetUri = stableMediaUri;
    m_fpArmed.store(!stableMediaUri.empty(), std::memory_order_release);
}

void GStreamerPlaybackBackend::disarmFingerprintCapture()
{
    if (!m_fpArmed.load(std::memory_order_acquire)) return;
    const std::scoped_lock locker(m_fpMutex);
    ++m_fpGeneration;
    m_fpArmed.store(false, std::memory_order_release);
    m_fpTargetUri.clear();
    m_fp.reset();
    m_fpFormat = PcmSampleFormat::Unsupported;
    m_fpSampleRate = 0;
    m_fpChannels = 0;
}

bool GStreamerPlaybackBackend::fingerprintHasAudio()
{
    if (!m_fpArmed.load(std::memory_order_acquire)) return false;
    const std::scoped_lock locker(m_fpMutex);
    return m_fp.active() && m_fp.capturedSeconds() > 0.0;
}

void GStreamerPlaybackBackend::handleSinkCapsForFingerprint(GstEvent *capsEvent)
{
    if (!m_fpArmed.load(std::memory_order_acquire) || capsEvent == nullptr) return;
    GstCaps *caps = nullptr;
    gst_event_parse_caps(capsEvent, &caps);
    if (caps == nullptr || gst_caps_get_size(caps) == 0) return;
    const GstStructure *st = gst_caps_get_structure(caps, 0);
    if (st == nullptr || !gst_structure_has_name(st, "audio/x-raw")) return;
    int rate = 0;
    int channels = 0;
    const gchar *fmt = gst_structure_get_string(st, "format");
    const gchar *layout = gst_structure_get_string(st, "layout");
    if (!gst_structure_get_int(st, "rate", &rate) || !gst_structure_get_int(st, "channels", &channels) || fmt == nullptr)
        return;
    if (layout != nullptr && std::strcmp(layout, "interleaved") != 0) return;

    PcmSampleFormat parsed = PcmSampleFormat::Unsupported;
    if (std::strcmp(fmt, "S16LE") == 0) parsed = PcmSampleFormat::S16LE;
    else if (std::strcmp(fmt, "S24LE") == 0) parsed = PcmSampleFormat::S24LE;
    else if (std::strcmp(fmt, "S24_32LE") == 0) parsed = PcmSampleFormat::S24_32LE;
    else if (std::strcmp(fmt, "S32LE") == 0) parsed = PcmSampleFormat::S32LE;
    else if (std::strcmp(fmt, "F32LE") == 0) parsed = PcmSampleFormat::F32LE;
    else if (std::strcmp(fmt, "F64LE") == 0) parsed = PcmSampleFormat::F64LE;
    if (parsed == PcmSampleFormat::Unsupported || rate <= 0 || channels <= 0 || channels > 8) return;

    const std::scoped_lock locker(m_fpMutex);
    if (!m_fpArmed.load(std::memory_order_relaxed)) return;
    m_fpFormat = parsed;
    m_fpSampleRate = rate;
    m_fpChannels = channels;
    if (!m_fp.active()) {
        m_fp.start(rate, muzaiten::features::kDefaultMaxFingerprintSeconds);
    }
}

void GStreamerPlaybackBackend::handleSinkBufferForFingerprint(GstBuffer *buffer)
{
    if (!m_fpArmed.load(std::memory_order_acquire) || buffer == nullptr) return;
    const std::scoped_lock locker(m_fpMutex);
    if (!m_fpArmed.load(std::memory_order_relaxed) || !m_fp.active()
        || m_fpFormat == PcmSampleFormat::Unsupported || m_fpChannels <= 0) {
        return;
    }
    GstMapInfo map{};
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) return;
    const int ch = m_fpChannels;
    std::size_t bytesPerSample = 0;
    switch (m_fpFormat) {
    case PcmSampleFormat::S16LE: bytesPerSample = 2; break;
    case PcmSampleFormat::S24LE: bytesPerSample = 3; break;
    case PcmSampleFormat::S24_32LE:
    case PcmSampleFormat::S32LE:
    case PcmSampleFormat::F32LE: bytesPerSample = 4; break;
    case PcmSampleFormat::F64LE: bytesPerSample = 8; break;
    case PcmSampleFormat::Unsupported: break;
    }
    const std::size_t frameBytes = bytesPerSample * static_cast<std::size_t>(ch);
    const std::size_t frames = frameBytes > 0 ? map.size / frameBytes : 0;
    if (frames > 0) {
        m_fpScratch.resize(frames);
        const std::uint8_t *src = map.data;
        const auto readSample = [&](const std::uint8_t *p) -> double {
            switch (m_fpFormat) {
            case PcmSampleFormat::S16LE: {
                std::int16_t v = 0;
                std::memcpy(&v, p, 2);
                return static_cast<double>(v);
            }
            case PcmSampleFormat::S24LE: {
                std::int32_t v = static_cast<std::int32_t>(p[0])
                    | (static_cast<std::int32_t>(p[1]) << 8)
                    | (static_cast<std::int32_t>(static_cast<std::int8_t>(p[2])) << 16);
                return static_cast<double>(v >> 8);
            }
            case PcmSampleFormat::S24_32LE: {
                std::int32_t v = 0;
                std::memcpy(&v, p, 4);
                return static_cast<double>((v << 8) >> 16);
            }
            case PcmSampleFormat::S32LE: {
                std::int32_t v = 0;
                std::memcpy(&v, p, 4);
                return static_cast<double>(v >> 16);
            }
            case PcmSampleFormat::F32LE: {
                float v = 0.0f;
                std::memcpy(&v, p, 4);
                return std::clamp(static_cast<double>(v), -1.0, 1.0) * 32767.0;
            }
            case PcmSampleFormat::F64LE: {
                double v = 0.0;
                std::memcpy(&v, p, 8);
                return std::clamp(v, -1.0, 1.0) * 32767.0;
            }
            case PcmSampleFormat::Unsupported:
                return 0.0;
            }
            return 0.0;
        };
        for (std::size_t f = 0; f < frames; ++f) {
            double sum = 0.0;
            const std::uint8_t *framePtr = src + f * frameBytes;
            for (int c = 0; c < ch; ++c) {
                sum += readSample(framePtr + static_cast<std::size_t>(c) * bytesPerSample);
            }
            const double avg = std::clamp(sum / static_cast<double>(ch), -32768.0, 32767.0);
            m_fpScratch[f] = static_cast<std::int16_t>(std::llround(avg));
        }
        m_fp.feedMonoInt16(m_fpScratch);
    }
    gst_buffer_unmap(buffer, &map);

    if (m_fp.exhausted()) {
        const std::string targetUri = m_fpTargetUri;
        const std::uint64_t fpGen = m_fpGeneration;
        m_fpArmed.store(false, std::memory_order_release);
        m_fpTargetUri.clear();
        auto fpResult = m_fp.finish(0);
        if (fpResult && !targetUri.empty()) {
            const std::uint32_t alg = fpResult->algorithm;
            const std::uint64_t dur = fpResult->durationMs;
            const std::string bytes(reinterpret_cast<const char *>(fpResult->rawFingerprint.data()),
                                   static_cast<std::size_t>(fpResult->rawFingerprint.size()));
            muzaiten::native::postGuarded(*m_loop, aliveToken(), [this, targetUri, fpGen, alg, dur, bytes]() {
                bool sameTrack = false;
                {
                    const std::scoped_lock fpLock(m_fpMutex);
                    sameTrack = (m_fpGeneration == fpGen);
                }
                const std::int64_t knownDur = sameTrack ? duration() : 0;
                playbackFingerprintReady(targetUri, alg,
                                         knownDur > 0 ? static_cast<std::uint64_t>(knownDur) : dur, bytes);
            });
        }
    }
}

void GStreamerPlaybackBackend::handleSinkEosForFingerprint()
{
    if (!m_fpArmed.load(std::memory_order_acquire)) return;
    const std::scoped_lock locker(m_fpMutex);
    if (!m_fpArmed.load(std::memory_order_relaxed)) return;
    const std::string targetUri = m_fpTargetUri;
    const std::uint64_t fpGen = m_fpGeneration;
    m_fpArmed.store(false, std::memory_order_release);
    m_fpTargetUri.clear();
    if (!m_fp.active() || m_fp.capturedSeconds() < 15.0) {
        m_fp.reset();
        return;
    }
    auto fpResult = m_fp.finish(0);
    if (fpResult && !targetUri.empty()) {
        const std::uint32_t alg = fpResult->algorithm;
        const std::uint64_t dur = fpResult->durationMs;
        const std::string bytes(reinterpret_cast<const char *>(fpResult->rawFingerprint.data()),
                               static_cast<std::size_t>(fpResult->rawFingerprint.size()));
        muzaiten::native::postGuarded(*m_loop, aliveToken(), [this, targetUri, fpGen, alg, dur, bytes]() {
            bool sameTrack = false;
            {
                const std::scoped_lock fpLock(m_fpMutex);
                sameTrack = (m_fpGeneration == fpGen);
            }
            const std::int64_t knownDur = sameTrack ? duration() : 0;
            playbackFingerprintReady(targetUri, alg,
                                     knownDur > 0 ? static_cast<std::uint64_t>(knownDur) : dur, bytes);
        });
    }
}

void GStreamerPlaybackBackend::stop()
{
    assertRuntimeEntry();
    clearSource(State::Stopped);
}

void GStreamerPlaybackBackend::clearSource(State finalState)
{
    serviceHandoffInterrupted("stop");
    retireFetcher(std::move(m_drainingServiceFetcher));
    m_waitingStart.reset();
    const bool hadSource = hasSource();
    stopHostFetch();
    failPendingTimingOpen();
    m_timing.reset();
    m_serviceProgress.invalidate();
    disarmFingerprintCapture();
    noteTransportRequest();
    ++m_sourceRevision;
    m_serviceSource = false;
    m_hostPolicyViolation = false;
    m_nextServiceUri.clear();
    m_nextServiceStreamUri.clear();
    m_nextServiceStreamInfo = {};
    m_activeServiceStreamInfo = {};
    observeRouteBeforeClose();
    m_deferredDsdUri.clear();
    m_softPaused = false;
    m_waitingForOutput = false;
    m_waitingForDirect = false;
    m_resumeOnOutput = false;
    m_pendingSeekMs = -1;
    m_pendingAudioSkipOnNextOpenMs = -1;
    m_zeroPrerollAbandoned = false;
    m_lastRecoveryUri.clear();
    m_lastRecoveryPositionMs = -1;
    clearSeekInFlight();
    if (finalState == State::Stopped) {
        clearFailureState();
    }
    m_targetState = State::Stopped;
    finishTargetTransition();
    clearNativePositionRestore();
    if (m_playbin != nullptr) {
        if (hadSource) rebuildPipeline(finalState == State::Stopped);
        else gst_element_set_state(m_playbin, GST_STATE_NULL);
    }
    stopReadAhead();
    // Clear all source state so hasSource() is honest after stop/end-of-queue.
    {
        std::scoped_lock locker(m_mutex);
        m_currentUri.clear();
        m_playingUri.clear();
        m_preparedUri.clear();
        invalidateGaplessAdvanceLocked();
    }
    if (finalState == State::Stopped) resetTimeline();
    m_pollTimer.stop();
    updateState(finalState);
    publishOutputStatus();
}

bool GStreamerPlaybackBackend::sourceStartPending() const
{
    return m_waitingStart.has_value() || PlaybackBackend::sourceStartPending() || m_waitingForOutput
        || (m_waitingForTargetState && m_targetState == State::Playing);
}

void GStreamerPlaybackBackend::seek(std::int64_t positionMs)
{
    serviceHandoffInterrupted("seek");
    assertRuntimeEntry();
    if (m_callbacks) m_callbacks->analysis.suspend();
    if (positionMs > 0 || fingerprintHasAudio()) disarmFingerprintCapture();
    noteTransportRequest();
    if (m_waitingStart) {
        m_waitingStart->seekMs = std::max<std::int64_t>(0, positionMs);
        return;
    }
    if (!m_deferredDsdUri.empty()) {
        // Nothing is open while the device is missing. resume() starts here.
        resetTimeline(positionMs, m_durationMs);
        return;
    }
    if (m_playbin == nullptr) {
        return;
    }
    positionMs = std::max<std::int64_t>(0, positionMs);
    commitSinkStartedGaplessAdvanceIfNeeded();

    const std::int64_t serviceDuration = m_serviceSource
        ? std::max(m_activeServiceStreamInfo.durationMs, m_hostSessionInfo.durationMs)
        : 0;
    const std::int64_t knownDuration = m_serviceSource
        ? (serviceDuration > 0 ? std::max(m_durationMs, serviceDuration) : 0)
        : m_durationMs;
    if (knownDuration > 0 && positionMs >= knownDuration) {
        if (!m_softPaused && m_pendingSeekMs < 0 && !m_nativePositionRestore
            && (m_state == State::Playing || m_targetState == State::Playing)) {
            if (m_serviceHandoff) {
                std::uint64_t armed = m_serviceHandoff->generation;
                if (!m_callbacks->boundary.compare_exchange_strong(armed, 0))
                    discardPreparedServiceOpening();
                m_callbacks->route.store(nullptr);
                m_serviceHandoff.reset();
            }
            serviceHandoffInterrupted("end-of-stream");
            m_pendingSeekMs = -1;
            m_targetState = State::Stopped;
            finishTargetTransition();
            clearSeekInFlight();
            clearNativePositionRestore();
            stopHostFetch();
            observeRouteBeforeClose();
            gst_element_set_state(m_playbin, GST_STATE_READY);
            {
                std::scoped_lock locker(m_mutex);
                invalidateGaplessAdvanceLocked();
            }
            updateState(State::Stopped);
            finished();
            return;
        }
        positionMs = std::max<std::int64_t>(0, knownDuration - 250);
    }

    // A soft-paused pipeline sits in READY, which cannot execute a seek (the
    // request would be silently dropped and the resume would snap back to the
    // old position). Retarget the resume point instead.
    if (m_softPaused) {
        m_resumePositionMs = positionMs;
        if (m_positionMs != positionMs) {
            m_positionMs = positionMs;
            positionChanged(m_positionMs);
        }
        return;
    }

    // Native restore suppresses position polling until its seek completes.
    // An explicit retarget is the position the controls should show meanwhile.
    if (m_nativePositionRestore && m_positionMs != positionMs) {
        m_positionMs = positionMs;
        positionChanged(m_positionMs);
    }

    // A resume/load preroll is still in flight; its ASYNC_DONE handler will
    // apply m_pendingSeekMs, so just retarget it.
    if (m_pendingSeekMs >= 0) {
        m_pendingSeekMs = positionMs;
        if (m_callbacks && positionMs > 0) {
            m_callbacks->holdLocalPrepared.store(true, std::memory_order_release);
        }
        if (m_positionMs != positionMs) {
            m_positionMs = positionMs;
            positionChanged(m_positionMs);
        }
        return;
    }

    // Between about-to-finish and the next stream's start, playbin has already
    // consumed the queued uri; a flushing seek in that window is undefined and
    // can wedge the pipeline. Cancel the handoff and reload the audible track
    // at the target position (the queued next track is re-armed afterwards).
    bool handoffPending = false;
    {
        std::scoped_lock locker(m_mutex);
        handoffPending = m_gaplessAdvancePending;
    }
    if (handoffPending && !m_dsdActive) {
        reloadCurrentAtPosition(positionMs,
                                m_state == State::Paused ? State::Paused : State::Playing);
        return;
    }

    // A newly authorized service source must preroll before it can seek. Once
    // that is reported nothing would come to run a held seek.
    if (m_serviceSource && m_waitingForTargetState && !m_prerollReported && !m_serviceProgress.isValid()
        && positionMs > 0) {
        std::shared_ptr<HostStreamSession> session;
        {
            std::scoped_lock locker(m_mutex);
            session = m_hostSession;
        }
        if (session && m_activeServiceStreamInfo.restoringPosition) {
            session->setAllowSequentialForwardSkip(true);
        }
        queuePositionRestore(positionMs);
        return;
    }

    // A pipeline that has not prerolled refuses a seek outright, and the song
    // would play from its beginning. Hold the position like a resumed one.
    if (!m_serviceSource && m_waitingForTargetState && !m_seekInFlight && positionMs > 0) {
        GstState current = GST_STATE_NULL;
        gst_element_get_state(m_playbin, &current, nullptr, 0);
        if (current < GST_STATE_PAUSED) {
            queuePositionRestore(positionMs);
            if (m_positionMs != positionMs) {
                m_positionMs = positionMs;
                positionChanged(m_positionMs);
            }
            return;
        }
    }

    // A pre-armed preroll audio skip already targets this position on the open stream.
    if (m_audioSkipInFlight && m_callbacks && m_callbacks->skipPrerollMode.load(std::memory_order_acquire)) {
        if (positionMs == m_lastSeekMs) {
            return;
        }
        if (positionMs > m_lastSeekMs && m_callbacks->skipTargetNs.load(std::memory_order_acquire) > 0) {
            m_callbacks->skipTargetNs.store(positionMs * GST_MSECOND, std::memory_order_release);
            m_lastSeekMs = positionMs;
            if (m_positionMs != positionMs) {
                m_positionMs = positionMs;
                positionChanged(m_positionMs);
            }
            if (m_serviceSource) resetServiceProgress();
            return;
        }
    }

    // Never stack flushing seeks (a slider scrub emits one per mouse move):
    // coalesce onto the in-flight one; ASYNC_DONE issues the latest target.
    if (m_seekInFlight) {
        m_queuedSeekMs = positionMs;
        if (m_serviceSource) resetServiceProgress();
        return;
    }
    const std::uint64_t rev = m_sourceRevision;
    if (!issueSeek(positionMs) && rev == m_sourceRevision && m_serviceSource) {
        failPositionRestore(std::string("Could not seek to requested position"), "seek_failed");
    }
}

void GStreamerPlaybackBackend::queuePositionRestore(std::int64_t positionMs)
{
    m_pendingSeekMs = std::max<std::int64_t>(0, positionMs);
    m_nativeRestoreRelease = false;
    m_nativePositionRestore = !m_dsdActive
        && m_sinkFactory == std::string("pipewiresink") && m_pendingSeekMs > 0;
    if (m_callbacks) {
        // Hold back local gapless handoff while a flushing restore seek is
        // still pending so an early about-to-finish on short files cannot
        // consume the prepared successor before the seek runs.
        m_callbacks->holdLocalPrepared.store(m_pendingSeekMs > 0, std::memory_order_release);
        m_callbacks->deferredLocalAboutToFinish.store(false, std::memory_order_release);
        m_callbacks->expectInitialStreamStart.store(true, std::memory_order_release);
    }
    if (m_nativePositionRestore) {
        g_object_set(G_OBJECT(m_playbin), "mute", TRUE, nullptr);
        if (m_positionMs != m_pendingSeekMs) {
            m_positionMs = m_pendingSeekMs;
            positionChanged(m_positionMs);
        }
    }
    gst_element_set_state(m_playbin, GST_STATE_PAUSED);
}

void GStreamerPlaybackBackend::clearNativePositionRestore()
{
    m_nativeRestoreRelease = false;
    if (m_callbacks) {
        m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
        m_callbacks->deferredLocalAboutToFinish.store(false, std::memory_order_release);
    }
    if (std::exchange(m_nativePositionRestore, false) && m_playbin != nullptr && !m_dsdActive) {
        g_object_set(G_OBJECT(m_playbin), "mute", FALSE, nullptr);
    }
}

void GStreamerPlaybackBackend::failPositionRestore(const std::string &message, const char *code,
                                                    OutputFailure output)
{
    // The newest requested position is the one the stream still owes; a
    // queued or pending seek supersedes the last one actually issued.
    std::int64_t owed = m_lastSeekMs;
    if (m_pendingSeekMs >= 0) {
        owed = m_pendingSeekMs;
    }
    if (m_queuedSeekMs >= 0) {
        owed = m_queuedSeekMs;
    }
    m_resumePositionMs = std::max<std::int64_t>(0, owed);
    m_pendingSeekMs = -1;
    m_pendingAudioSkipOnNextOpenMs = -1;
    clearSeekInFlight();
    stopHostFetch();
    m_softPaused = true;
    // An output wait armed before the failure must not resume the stream later.
    m_waitingForOutput = false;
    m_waitingForDirect = false;
    m_resumeOnOutput = false;
    // READY comes before the mute is lifted: an unrestored preroll must never
    // become audible. Otherwise the release matches a soft pause.
    observeRouteBeforeClose();
    gst_element_set_state(m_playbin, GST_STATE_READY);
    clearNativePositionRestore();
    const std::string redacted = PlaybackRedaction::text(message);
    recordFailureState(code, redacted);
    m_targetState = State::Error;
    finishTargetTransition();
    updateState(State::Error);
    errorOccurred(redacted, output);
}

bool GStreamerPlaybackBackend::issueSeek(std::int64_t positionMs)
{
    m_lastSeekMs = positionMs;
    std::shared_ptr<HostStreamSession> session;
    {
        std::scoped_lock locker(m_mutex);
        session = m_hostSession;
    }
    const bool playing = m_targetState == State::Playing || m_state == State::Playing;
    if (m_serviceSource && m_pendingSeekMs < 0
        && !serviceSourceOpenBlocked.empty()) {
        if (session && session->isSequential() && !session->isTimeBuffered(positionMs, m_positionMs)) {
            gboolean pipelineSeekable = TRUE;
            if (GstQuery *seekQuery = gst_query_new_seeking(GST_FORMAT_TIME)) {
                if (gst_element_query(m_playbin, seekQuery)) {
                    gst_query_parse_seeking(seekQuery, nullptr, &pipelineSeekable, nullptr, nullptr);
                }
                gst_query_unref(seekQuery);
            }
            clearSeekInFlight();
            requestServiceReResolve(positionMs, playing, /*useAudioSkip=*/!pipelineSeekable);
            return false;
        }
    }
    if (session) session->setSeekInFlight(true);
    const bool ok = seekPipeline(m_playbin, positionMs);
    if (ok) {
        m_seekInFlight = true;
        if (m_serviceSource) {
            m_transitionTimer.stop();
            resetServiceProgress();
        } else {
            m_seekWatchdog.start();
        }
        m_pollTimer.start();
        // Rebase the published position to the target now: the UI tracks the
        // seek instantly instead of snapping back until the flush completes,
        // and a backward jump can never masquerade as the position reset the
        // gapless handoff commit watches for.
        if (m_positionMs != positionMs) {
            m_positionMs = positionMs;
            positionChanged(m_positionMs);
        }
        return true;
    }

    clearSeekInFlight();
    const bool seqRejected = session && session->consumeSequentialSeekRejected();
    bool busHasError = false;
    if (!session && m_serviceSource && m_playbin != nullptr) {
        if (GstBus *bus = gst_element_get_bus(m_playbin)) {
            if (GstMessage *errMsg = gst_bus_pop_filtered(bus, GST_MESSAGE_ERROR)) {
                busHasError = true;
                gst_message_unref(errMsg);
            }
            gst_object_unref(bus);
        }
    }
    if (m_serviceSource && !m_hostPolicyViolation) {
        const bool allowLive = m_pendingSeekMs < 0 && !m_nativePositionRestore && !busHasError;
        const bool targetPlaying = m_pendingSeekMs >= 0
            ? (m_targetState == State::Playing)
            : playing;
        if (startAudioSkip(positionMs, allowLive, targetPlaying)) {
            return true;
        }
        if (!serviceSourceOpenBlocked.empty()) {
            requestServiceReResolve(positionMs, targetPlaying, /*useAudioSkip=*/true);
            return true;
        }
    }
    (void)(seqRejected);
    return false;
}

void GStreamerPlaybackBackend::clearSeekInFlight()
{
    cancelAudioSkip();
    m_seekInFlight = false;
    m_queuedSeekMs = -1;
    m_seekWatchdog.stop();
    std::shared_ptr<HostStreamSession> session;
    {
        std::scoped_lock locker(m_mutex);
        session = m_hostSession;
    }
    if (session) session->setSeekInFlight(false);
}

bool GStreamerPlaybackBackend::tryRecoverFromStreamError()
{
    // A failing service seek or policy refusal must report its delivery error without reopening the lease.
    if (m_playbin == nullptr || m_dsdActive || m_hostPolicyViolation || (m_serviceSource && m_seekInFlight)) {
        return false;
    }
    std::string uri;
    bool handoffPending = false;
    {
        std::scoped_lock locker(m_mutex);
        uri = m_playingUri.empty() ? m_currentUri : m_playingUri;
        handoffPending = m_gaplessAdvancePending;
    }
    if (uri.empty()) {
        return false;
    }
    const std::int64_t positionMs = resumePosition();
    const State target = m_targetState == State::Paused || m_state == State::Paused
        ? State::Paused
        : State::Playing;
    if (uri == m_lastRecoveryUri && std::abs(positionMs - m_lastRecoveryPositionMs) < 3000) {
        return !authorizeSourceOpen(uri, target, positionMs);
    }
    m_lastRecoveryUri = uri;
    m_lastRecoveryPositionMs = positionMs;
    // A successor that failed to open still has a thread that reports the end of
    // its stream. Only NULL waits for that thread, and its late error would
    // otherwise count against the audible song.
    if (handoffPending) gst_element_set_state(m_playbin, GST_STATE_NULL);
    // While a handoff is pending the failure is most likely the successor's.
    // Let the audible song end by itself without preloading the same successor
    // again: opening it afterwards then fails under its own name.
    reloadCurrentAtPosition(positionMs, target, /*preservePreparedNext=*/!handoffPending);
    return true;
}

void GStreamerPlaybackBackend::handleSeekWatchdogTimeout()
{
    if (!m_seekInFlight || m_playbin == nullptr) {
        return;
    }
    // A native PipeWire restore owns its transition deadline and mute state;
    // reloading every watchdog tick would reset the deadline and discard pause
    // or play intent. Fail closed so the stream releases muted-free at the
    // newest owed position.
    if (m_nativePositionRestore) {
        failPositionRestore(std::string("Could not restore playback position"));
        return;
    }
    // ASYNC_DONE never arrived: the flushing seek wedged the pipeline (seen
    // around gapless source switches). The DSD graph never hits that race, so
    // just drop the bookkeeping there; for playbin, rebuild deterministically.
    if (m_dsdActive) {
        clearSeekInFlight();
        return;
    }
    const State effectiveState = m_waitingForTargetState ? m_targetState : m_state;
    reloadCurrentAtPosition(resumePosition(),
                            effectiveState == State::Paused ? State::Paused : State::Playing);
}

bool GStreamerPlaybackBackend::reloadCurrentAtPosition(std::int64_t positionMs, State targetState,
                                                       bool preservePreparedNext)
{
    std::string uri;
    std::string nextUri;
    bool handoffPending;
    {
        std::scoped_lock locker(m_mutex);
        uri = m_playingUri.empty() ? m_currentUri : m_playingUri;
        handoffPending = m_gaplessAdvancePending;
        // Mid-handoff, the queued next track lives in m_currentUri (about-to-
        // finish already swapped it); otherwise the prepared uri still holds it.
        if (preservePreparedNext) {
            nextUri = handoffPending ? m_currentUri : m_preparedUri;
        }
        invalidateGaplessAdvanceLocked();
    }
    if (uri.empty()) {
        return false;
    }
    clearSeekInFlight();
    observeRouteBeforeClose();
    // playbin picks up a fresh URI from READY, while host appsrc sessions go
    // through NULL so uridecodebin creates a new appsrc and emits source-setup.
    if (useHostFetcherFor(uri)) {
        gst_element_set_state(m_playbin, GST_STATE_NULL);
    } else {
        resetPlaybinForReload(m_playbin, /*waitForResume=*/false);
    }
    return loadUri(uri, targetState, positionMs, nextUri);
}

void GStreamerPlaybackBackend::setVolume(double volume0To1)
{
    assertRuntimeEntry();
    m_volume = std::clamp(volume0To1, 0.0, 1.0);
    // The native DSD and bit-perfect pipelines have no software volume stage;
    // level is controlled by the DAC or hardware mixer.
    if (m_playbin != nullptr && !m_dsdActive && m_profile.softwareVolume
        && m_profile.mode != std::string("bit-perfect")) {
        g_object_set(G_OBJECT(m_playbin), "volume", m_volume, nullptr);
    }
}

PlaybackBackend::State GStreamerPlaybackBackend::state() const
{
    assertRuntimeEntry();
    // Status can be requested between preroll/start and the runtime's next bus drain.
    if (m_state == State::Stopped && m_waitingForTargetState
        && (m_targetState == State::Paused || m_targetState == State::Playing)
        && m_playbin && pipelineSettledAt(m_targetState)) return m_targetState;
    // A seek can start after the pipeline reaches PLAYING but before its
    // bus message arrives. Keep the play intent visible to Play/Pause.
    if (m_state == State::Stopped && m_waitingForTargetState && m_targetState == State::Playing
        && (m_pendingSeekMs >= 0 || m_seekInFlight)) return State::Buffering;
    return m_state;
}

std::string GStreamerPlaybackBackend::lastErrorCode() const
{
    assertRuntimeEntry();
    return m_lastErrorCode;
}

std::string GStreamerPlaybackBackend::lastErrorMessage() const
{
    assertRuntimeEntry();
    return m_lastErrorMessage;
}

bool GStreamerPlaybackBackend::hasSource() const
{
    assertRuntimeEntry();
    std::scoped_lock locker(m_mutex);
    return m_waitingStart.has_value() || !m_currentUri.empty();
}

std::int64_t GStreamerPlaybackBackend::position() const
{
    assertRuntimeEntry();
    return m_positionMs;
}

std::int64_t GStreamerPlaybackBackend::resumePosition() const
{
    assertRuntimeEntry();
    if (m_waitingStart && m_waitingStart->seekMs >= 0) return m_waitingStart->seekMs;
    if (m_softPaused) return m_resumePositionMs;
    if (m_queuedSeekMs >= 0) return m_queuedSeekMs;
    if (m_pendingSeekMs >= 0) return m_pendingSeekMs;
    if (m_seekInFlight) return m_lastSeekMs;
    return m_positionMs;
}

std::int64_t GStreamerPlaybackBackend::duration() const
{
    assertRuntimeEntry();
    return m_durationMs;
}

void GStreamerPlaybackBackend::stabilizeGaplessHandoff()
{
    serviceHandoffInterrupted("queue");
    assertRuntimeEntry();
    // Once the sink has accepted the successor it is the audible truth, so
    // commit it before the owner mutates queue indices. An armed-only handoff
    // can still be canceled safely by reloading the outgoing source at its
    // current position; the owner will prepare the post-mutation successor.
    commitSinkStartedGaplessAdvanceIfNeeded();
    bool pending = false;
    {
        std::scoped_lock locker(m_mutex);
        pending = m_gaplessAdvancePending;
    }
    if (!pending || m_dsdActive || m_playbin == nullptr) {
        return;
    }
    gint64 position = GST_CLOCK_TIME_NONE;
    const std::int64_t positionMs = gst_element_query_position(m_playbin, GST_FORMAT_TIME, &position)
        ? clockTimeToMs(position)
        : std::max<std::int64_t>(0, m_positionMs);
    reloadCurrentAtPosition(positionMs,
                            m_state == State::Paused ? State::Paused : State::Playing,
                            /*preservePreparedNext=*/false);
}

void GStreamerPlaybackBackend::aboutToFinishCallback(GstElement *playbin, void *userData)
{
    if (!GraphCallbacks::isActive(userData)) return;
    const auto &graph = *static_cast<GraphCallbacks::Ref *>(userData);
    // playbin never ends the outgoing song once it holds a successor whose
    // source cannot start. Without one the song drains to an ordinary EOS.
    if (const auto prepared = graph->route.load();
        prepared && graph->boundary.load() == prepared->generation) {
        const auto state = prepared->session->continuationState();
        if (state == StreamContinuationState::Failed || state == StreamContinuationState::Rejected) return;
    }
    const auto generation = graph->boundary.exchange(GraphCallbacks::closed);
    if (generation != 0 && generation != GraphCallbacks::closed) {
        const auto handoff = graph->route.load();
        if (handoff && handoff->generation == generation)
            g_object_set(playbin, "uri", handoff->uri.c_str(), nullptr);
        return;
    }
    if (graph->holdLocalPrepared.load(std::memory_order_acquire)) {
        graph->deferredLocalAboutToFinish.store(true, std::memory_order_release);
        return;
    }
    std::string preparedUri;
    bool setNextUri = false;
    if (graph->localPrepared.exchange(false)) {
        const GraphCallbacks::Owner self(*graph);
        if (!self) return;
        std::scoped_lock locker(self->m_mutex);
        if (!self->m_gaplessStopPending) {
            preparedUri = self->m_preparedUri;
        }
        self->m_preparedUri.clear();
        if (!preparedUri.empty() && !self->m_gaplessAdvancePending) {
            ++self->m_gaplessGeneration;
            self->m_gaplessStartQueued = false;
            self->m_gaplessAdvancePending = true;
            self->m_currentUri = preparedUri;
            setNextUri = true;
        } else if (!preparedUri.empty()) {
            // A short or fully cached successor can trigger its own
            // about-to-finish before it reaches the sink. There is only one
            // prepared row at the PlayerCore boundary, so keep this URI for a
            // later explicit load instead of replacing the handoff that is
            // still waiting to become audible. An empty nested callback must
            // likewise leave that first handoff armed.
            self->m_preparedUri = preparedUri;
            graph->localPrepared.store(true);
        }
    }
    if (setNextUri && graph->active.load()) {
        g_object_set(G_OBJECT(playbin), "uri", preparedUri.c_str(), nullptr);
    }

    graph->post([weak = std::weak_ptr(graph)]() {
        if (auto live = weak.lock(); live && live->active.load()) live->owner->aboutToNeedNext();
    });
}

void GStreamerPlaybackBackend::retirePipeline()
{
    retireFetcher(std::move(m_drainingServiceFetcher));
    stopHostFetch();
    GstElement *previous = std::exchange(m_playbin, nullptr);
    if (previous == nullptr) {
        releaseAudioSink();
        return;
    }
    std::future<void> callbacksDrained;
    if (m_callbacks) {
        m_callbacks->retire();
        callbacksDrained = m_callbacks->drained.get_future();
        for (const auto handler : m_callbacks->handlers) g_signal_handler_disconnect(previous, handler);
        m_callbacks.reset();
    }
    const std::uint64_t attempt = std::exchange(m_currentTimingAttempt, 0);
    const bool activated = std::exchange(m_graphActivated, false);
    const bool exclusive = std::exchange(m_graphExclusive, false);
    const std::uint64_t id = ++m_nextRetirement;
    if (activated) m_closingGraphs.push_back({id, exclusive, std::chrono::steady_clock::now()});
    releaseAudioSink();
    m_nativeNodeName.clear();
    if (!activated) {
        // Nothing has started in this graph, so closing it cannot hang.
        gst_element_set_state(previous, GST_STATE_NULL);
        gst_object_unref(previous);
        return;
    }
    const auto alive = aliveToken();
    {
        std::scoped_lock lock(m_retirements->mutex);
        ++m_retirements->running;
    }
    auto close = [this, alive, previous, attempt, id, shared = m_retirements,
                  drained = std::move(callbacksDrained)] {
        ::pthread_setname_np(::pthread_self(), "mzt-gst-retire");
        const auto started = std::chrono::steady_clock::now();
        gst_element_set_state(previous, GST_STATE_NULL);
        gst_object_unref(previous);
        if (drained.valid()) drained.wait();
        if (std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(100))
            PlaybackTiming::mark(attempt, "previous-source-retired");
        std::scoped_lock lock(shared->mutex);
        --shared->running;
        if (shared->loop != nullptr) {
            muzaiten::native::postGuarded(*shared->loop, alive, [this, id] { retirementFinished(id); });
        }
        shared->idle.notify_all();
    };
    try {
        std::thread(std::move(close)).detach();
    } catch (const std::system_error &) {
        // The system has no thread left. Closing here can wait for a stuck output,
        // but the sound ends and the device is freed.
        muzaiten::native::logWarn("muzaiten.playback", "No thread is left to close a song, so the player waits for it");
        gst_element_set_state(previous, GST_STATE_NULL);
        gst_object_unref(previous);
        m_closingGraphs.pop_back();
        std::scoped_lock lock(m_retirements->mutex);
        --m_retirements->running;
    }
}

void GStreamerPlaybackBackend::rebuildPipeline(bool resetPosition)
{
    serviceHandoffInterrupted("output");
    m_timing.reset();
    m_serviceProgress.invalidate();
    clearSeekInFlight();
    stopReadAhead();
    {
        std::scoped_lock locker(m_mutex);
        m_currentUri.clear();
        m_playingUri.clear();
        m_preparedUri.clear();
        invalidateGaplessAdvanceLocked();
    }
    if (resetPosition) resetTimeline();
    removeAudioSinkProbe();
    retirePipeline();
    m_nativePositionRestore = false;
    m_nativeRestoreRelease = false;
    // Whatever we just tore down, we are about to build a playbin, so the active
    // pipeline is no longer the native-DSD graph.
    m_dsdActive = false;

    ensureGStreamerReady();

    // Prefer playbin for single-stream audio playback: decodebin3 and
    // uridecodebin3 in playbin3 can deadlock on internal lock inversions when
    // state transitions to READY or NULL race with async preroll or gapless
    // successor typefinding.
    m_playbin = gst_element_factory_make("playbin", "muzaiten-playbin");
    const std::string playbinName = m_playbin != nullptr ? std::string("playbin") : std::string("playbin3");
    if (m_playbin == nullptr) {
        m_playbin = gst_element_factory_make("playbin3", "muzaiten-playbin");
    }
    if (m_playbin == nullptr) {
        recordFailureState("playback_error", std::string("GStreamer playbin is not available"));
        m_targetState = State::Error;
        finishTargetTransition();
        updateState(State::Error);
        errorOccurred(m_lastErrorMessage, OutputFailure::None);
        return;
    }

    // We are an audio player: never let playbin render video or subtitles.
    // Cover art is sourced separately (TagLib/ArtworkCache), so clear the
    // VIDEO and TEXT bits of GstPlayFlags. Clear SOFT_VOLUME as well whenever
    // software volume is disabled or bit-perfect mode is active so playbin
    // does not insert a software volume element.
    {
        constexpr int kGstPlayFlagVideo = (1 << 0);
        constexpr int kGstPlayFlagText = (1 << 2);
        constexpr int kGstPlayFlagSoftVolume = (1 << 4);
        gint flags = 0;
        g_object_get(G_OBJECT(m_playbin), "flags", &flags, nullptr);
        flags &= ~(kGstPlayFlagVideo | kGstPlayFlagText);
        const bool useSoftwareVolume = m_profile.softwareVolume
            && m_profile.mode != std::string("bit-perfect");
        if (useSoftwareVolume) {
            flags |= kGstPlayFlagSoftVolume;
        } else {
            flags &= ~kGstPlayFlagSoftVolume;
        }
        g_object_set(G_OBJECT(m_playbin), "flags", flags, nullptr);
    }

    if (m_profile.replayGain && m_profile.mode != std::string("bit-perfect")
        && factoryExists("rgvolume")) {
        if (GstElement *rg = gst_element_factory_make("rgvolume", "muzaiten-rgvolume")) {
            gst_object_ref_sink(rg);
            g_object_set(G_OBJECT(rg), "album-mode", m_profile.replayGainMode != "track" ? TRUE : FALSE,
                         "pre-amp", m_profile.replayGainPreampDb, nullptr);
            g_object_set(G_OBJECT(m_playbin), "audio-filter", rg, nullptr);
            gst_object_unref(rg);
        }
    }

    m_callbacks = std::make_shared<GraphCallbacks>(this);
    if (!configureSink()) {
        // configureSink already reported the error and set State::Error; don't
        // advertise the pipeline as healthy or wire up gapless signalling.
        return;
    }
    setVolume(m_volume);
    const auto connectGraph = [this](const char *signal, GCallback callback) {
        m_callbacks->handlers.push_back(g_signal_connect_data(m_playbin, signal, callback,
            new GraphCallbacks::Ref(m_callbacks), GraphCallbacks::dropClosure, GConnectFlags(0)));
    };
    connectGraph("about-to-finish", G_CALLBACK(aboutToFinishCallback));
    connectGraph("source-setup", G_CALLBACK(sourceSetupCallback));
    connectGraph("element-setup", G_CALLBACK(+[](GstElement *, GstElement *element, gpointer data) {
        auto *factory = gst_element_get_factory(element);
        const auto *kind = factory ? gst_element_factory_get_metadata(factory, GST_ELEMENT_METADATA_KLASS) : nullptr;
        if (!kind || std::string_view(kind).find("/Adaptive") == std::string_view::npos) return;
        bool isHttp = false;
        {
            const GraphCallbacks::Owner self(**static_cast<GraphCallbacks::Ref *>(data));
            if (!self) return;
            std::scoped_lock locker(self->m_mutex);
            isHttp = isHttpOrHttps(self->m_currentUri);
        }
        if (isHttp) rejectNetworkElement(element);
    }));
    updateEndpointMonitor();
    publishOutputStatus();
    technicalInfoChanged("GStreamer backend using " + std::string(playbinName) + " with " + transportLabel(m_sinkFactory));
}

bool GStreamerPlaybackBackend::configureSink()
{
    std::string factory;
    GstElement *sink = makeSink(m_profile, &factory);
    if (sink == nullptr) {
        // Drive into Error (matching the playbin-missing and bus-error paths)
        // rather than letting playbin silently auto-plug its default sink — a
        // bit-perfect/explicit-device profile must not fall through to shared
        // output without the user knowing. The unconfigured playbin goes first,
        // since a later start opens whatever pipeline it finds.
        m_callbacks.reset();
        gst_object_unref(std::exchange(m_playbin, nullptr));
        recordFailureState("playback_error", std::string("No usable GStreamer audio sink is available"));
        m_targetState = State::Error;
        finishTargetTransition();
        updateState(State::Error);
        errorOccurred(m_lastErrorMessage, OutputFailure::None);
        return false;
    }
    // STREAM_START is serialized with the audio and reaches this pad directly
    // before the first buffer of each source. It is therefore the authoritative
    // gapless boundary; position queries can fail or return no samples for an
    // arbitrary interval around a source switch.
    m_audioSink = GST_ELEMENT(gst_object_ref_sink(sink));
    m_sinkFactory = factory;
    m_graphExclusive = m_profile.mode == std::string("bit-perfect") || factory == std::string("alsasink");
    ++m_sinkRun;
    // Only resolve the PipeWire handoff sink when returning a card from
    // exclusive use onto a shared sink without a pinned endpoint.
    if (std::exchange(m_needSharedHandoffTarget, false)
        && streamTargetProperty(m_sinkFactory) != nullptr
        && !preferredEndpointRoutable()) {
        m_handoffTarget = sharedSinkTarget(m_profile);
    } else {
        m_handoffTarget.clear();
    }
    if (m_sinkFactory == std::string("pipewiresink")) {
        // Name the stream's node so its links can be followed.
        if (m_nativeNodeName.empty()) {
            static int instances = 0;
            m_nativeNodeName = "muzaiten-output-" + std::to_string(static_cast<std::int64_t>(::getpid())) + "-" + std::to_string(++instances);
        }
        GstStructure *props = gst_structure_new("props", "node.name", G_TYPE_STRING,
                                                m_nativeNodeName.c_str(), nullptr);
        g_object_set(G_OBJECT(m_audioSink), "stream-properties", props, nullptr);
        gst_structure_free(props);
        if (m_profile.mode == std::string("shared")) {
            if (!m_streamWatch) {
                m_streamWatch = std::make_unique<PipeWireStreamWatch>(m_loop);
                m_streamWatchConn = m_streamWatch->linkedSinkChanged.connectScoped(
                    aliveToken(), [this](const std::string &linkedSink) { noteObservedRoute(linkedSink); });
            }
            m_streamWatch->start(m_nativeNodeName);
        }
    }
    if (m_sinkFactory == std::string("pulsesink")) {
        // pulsesink announces every change to its stream (moves included) as
        // a current-device notification from the streaming thread.
        const auto notify = +[](GObject *, GParamSpec *, gpointer userData) {
            const auto &graph = *static_cast<GraphCallbacks::Ref *>(userData);
            graph->post([weak = std::weak_ptr(graph)]() {
                if (auto live = weak.lock(); live && live->active.load()) {
                    live->owner->m_routeCheckTimer.start();
                }
            });
        };
        m_currentDeviceHandler = g_signal_connect_data(m_audioSink, "notify::current-device", G_CALLBACK(notify),
            new GraphCallbacks::Ref(m_callbacks), GraphCallbacks::dropClosure, GConnectFlags(0));
    }
    m_audioSinkPad = gst_element_get_static_pad(sink, "sink");
    if (m_audioSinkPad != nullptr) {
        const auto probe = +[](GstPad *pad, GstPadProbeInfo *info, gpointer userData) -> GstPadProbeReturn {
            if (!GraphCallbacks::isActive(userData)) return GST_PAD_PROBE_OK;
            const auto &graph = *static_cast<GraphCallbacks::Ref *>(userData);
            if ((GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER) != 0) {
                GstBuffer *buffer = gst_pad_probe_info_get_buffer(info);
                const std::int64_t skipTargetNs = graph->skipTargetNs.load(std::memory_order_acquire);
                if (skipTargetNs > 0 && buffer != nullptr) {
                    if (!GST_BUFFER_PTS_IS_VALID(buffer)) {
                        graph->skipDroppedBuffers.fetch_add(1, std::memory_order_relaxed);
                        return GST_PAD_PROBE_DROP;
                    }
                    const guint64 pts = GST_BUFFER_PTS(buffer);
                    const guint64 dur = GST_BUFFER_DURATION_IS_VALID(buffer) ? GST_BUFFER_DURATION(buffer) : 0;
                    if (pts + dur <= static_cast<guint64>(skipTargetNs)) {
                        graph->skipDroppedBuffers.fetch_add(1, std::memory_order_relaxed);
                        return GST_PAD_PROBE_DROP;
                    }
                    const bool prerollMode = graph->skipPrerollMode.exchange(false, std::memory_order_acq_rel);
                    graph->skipTargetNs.store(-1, std::memory_order_release);
                    const std::uint64_t gen = graph->skipGeneration.load(std::memory_order_acquire);
                    if (!prerollMode) {
                        if (GstElement *sinkElem = gst_pad_get_parent_element(pad)) {
                            GstClock *clock = gst_element_get_clock(sinkElem);
                            const GstClockTime baseTime = gst_element_get_base_time(sinkElem);
                            GstClockTime rt = 0;
                            if (clock != nullptr && GST_CLOCK_TIME_IS_VALID(baseTime)) {
                                const GstClockTime now = gst_clock_get_time(clock);
                                if (GST_CLOCK_TIME_IS_VALID(now) && now > baseTime) {
                                    rt = now - baseTime;
                                }
                            }
                            if (clock != nullptr) gst_object_unref(clock);
                            gst_object_unref(sinkElem);
                            GstSegment seg = graph->segment;
                            if (seg.format != GST_FORMAT_TIME) {
                                gst_segment_init(&seg, GST_FORMAT_TIME);
                            }
                            seg.start = pts;
                            seg.time = pts;
                            seg.position = pts;
                            seg.base = rt;
                            if (GST_CLOCK_TIME_IS_VALID(seg.stop) && seg.stop < pts) {
                                seg.stop = GST_CLOCK_TIME_NONE;
                            }
                            graph->segment = seg;
                            graph->usedAudioSkip.store(true, std::memory_order_release);
                            GstEvent *mod = gst_event_new_segment(&seg);
                            graph->skipSendingSegment.store(true, std::memory_order_release);
                            gst_pad_send_event(pad, mod);
                            graph->skipSendingSegment.store(false, std::memory_order_release);
                        }
                    }
                    const std::int64_t ptsMs = clockTimeToMs(static_cast<gint64>(pts));
                    graph->post([weak = std::weak_ptr(graph), gen, ptsMs] {
                        const auto live = weak.lock();
                        if (live && live->active.load()) {
                            live->owner->completeAudioSkip(gen, ptsMs);
                        }
                    });
                }
                GraphCallbacks::observeBuffer(graph, pad, buffer);
                graph->analysis.observe(pad, graph->segment, buffer);
                const GraphCallbacks::Owner self(*graph);
                if (!self) return GST_PAD_PROBE_OK;
                self->m_sinkBuffers.fetch_add(1, std::memory_order_relaxed);
                if (self->m_fpArmed.load(std::memory_order_acquire) && buffer != nullptr) {
                    self->handleSinkBufferForFingerprint(buffer);
                }
                return GST_PAD_PROBE_OK;
            }
            if ((GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM) == 0) {
                return GST_PAD_PROBE_OK;
            }
            GstEvent *event = gst_pad_probe_info_get_event(info);
            if (event == nullptr) {
                return GST_PAD_PROBE_OK;
            }
            graph->analysis.event(event);
            if (GST_EVENT_TYPE(event) == GST_EVENT_SEGMENT) {
                if (!graph->skipSendingSegment.load(std::memory_order_acquire)) {
                    const std::int64_t skipTargetNs = graph->skipTargetNs.load(std::memory_order_acquire);
                    if (skipTargetNs > 0 && graph->skipPrerollMode.load(std::memory_order_acquire)) {
                        GstSegment seg;
                        gst_event_copy_segment(event, &seg);
                        if (seg.format == GST_FORMAT_TIME) {
                            guint64 target = static_cast<guint64>(skipTargetNs);
                            if (GST_CLOCK_TIME_IS_VALID(seg.stop) && target > seg.stop) {
                                target = seg.stop;
                            }
                            seg.start = target;
                            seg.time = target;
                            seg.position = target;
                            seg.base = 0;
                            GstEvent *mod = gst_event_new_segment(&seg);
                            gst_event_set_seqnum(mod, gst_event_get_seqnum(event));
                            gst_event_unref(event);
                            GST_PAD_PROBE_INFO_DATA(info) = mod;
                            graph->segment = seg;
                            graph->usedAudioSkip.store(true, std::memory_order_release);
                            return GST_PAD_PROBE_OK;
                        }
                    }
                }
                gst_event_copy_segment(event, &graph->segment);
            } else if (GST_EVENT_TYPE(event) == GST_EVENT_STREAM_START) {
                const auto route = graph->route.load();
                graph->incoming = route && route->attached.load() ? route : nullptr;
                if (graph->incoming && !route->atSink.exchange(true)) {
                    graph->post([weak = std::weak_ptr(graph), route] {
                        const auto live = weak.lock();
                        if (!live || !live->active.load()) return;
                        live->owner->commitServiceHandoff(route);
                        live->owner->retireFetcher(std::move(live->owner->m_drainingServiceFetcher));
                    });
                }
                if (!graph->expectInitialStreamStart.exchange(false, std::memory_order_acq_rel)) {
                    if (const GraphCallbacks::Owner self(*graph); self) self->queueGaplessAdvanceFromSink();
                }
            } else if (GST_EVENT_TYPE(event) == GST_EVENT_CAPS) {
                if (const GraphCallbacks::Owner self(*graph); self) self->handleSinkCapsForFingerprint(event);
                if (GstElement *element = gst_pad_get_parent_element(pad)) {
                    retargetBeforeFormatChange(graph, element, event);
                    gst_object_unref(element);
                }
            } else if (GST_EVENT_TYPE(event) == GST_EVENT_EOS) {
                graph->skipTargetNs.store(-1, std::memory_order_release);
                graph->skipPrerollMode.store(false, std::memory_order_release);
                if (const GraphCallbacks::Owner self(*graph); self) self->handleSinkEosForFingerprint();
            }
            return GST_PAD_PROBE_OK;
        };
        m_audioSinkProbeId = gst_pad_add_probe(m_audioSinkPad,
                                               static_cast<GstPadProbeType>(GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM
                                                                            | GST_PAD_PROBE_TYPE_BUFFER),
                                               probe,
                                               new GraphCallbacks::Ref(m_callbacks),
                                               GraphCallbacks::drop);
    }
    g_object_set(G_OBJECT(m_playbin), "audio-sink", sink, nullptr);
    return true;
}

void GStreamerPlaybackBackend::removeAudioSinkProbe()
{
    if (m_audioSinkPad == nullptr) {
        m_audioSinkProbeId = 0;
        return;
    }
    if (m_audioSinkProbeId != 0) {
        gst_pad_remove_probe(m_audioSinkPad, m_audioSinkProbeId);
    }
    gst_object_unref(m_audioSinkPad);
    m_audioSinkPad = nullptr;
    m_audioSinkProbeId = 0;
}

void GStreamerPlaybackBackend::releaseAudioSink()
{
    ++m_sinkRun;
    if (m_audioSink != nullptr) {
        if (m_currentDeviceHandler != 0) {
            g_signal_handler_disconnect(m_audioSink, m_currentDeviceHandler);
        }
        gst_object_unref(m_audioSink);
        m_audioSink = nullptr;
    }
    m_currentDeviceHandler = 0;
    if (m_streamWatch != nullptr) {
        m_streamWatch->stop();
    }
    m_sinkFactory.clear();
    m_handoffTarget.clear();
    m_currentEndpoint.clear();
    m_lastRoute.clear();
    m_routeCheckTimer.stop();
}

std::string GStreamerPlaybackBackend::streamTarget() const
{
    if (m_profile.mode != std::string("shared")) {
        return {};
    }
    if (preferredEndpointRoutable()) {
        if (!m_routeOverride.empty() && endpointAvailable(m_routeOverride)) {
            return m_routeOverride;
        }
        // A missing preferred endpoint is never requested: the stream either
        // waits for it or, by choice, takes the session manager's route.
        return endpointAvailable(m_profile.sharedEndpoint) ? m_profile.sharedEndpoint : std::string();
    }
    return m_handoffTarget;
}

void GStreamerPlaybackBackend::applyStreamTarget()
{
    const std::string target = streamTarget();
    m_handoffTarget.clear();
    m_lastRoute.clear();
    {
        // Reopens inside a running stream follow the lasting choice; the
        // one-shot hand-off target ends with the stream it opens.
        std::scoped_lock locker(m_mutex);
        m_streamTargetUtf8 = streamTarget();
    }
    // pulsesink records the sink each stream ended up on, fallbacks included,
    // and would request it again on the next open. Overwrite that memory with
    // the intended target (none: the session manager decides) every time.
    setSinkTarget(target);
}

void GStreamerPlaybackBackend::setSinkTarget(std::string_view target)
{
    const char *property = streamTargetProperty(m_sinkFactory);
    if (m_audioSink == nullptr || property == nullptr) {
        return;
    }
    std::scoped_lock locker(*m_sinkTargetMutex);
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(m_audioSink), property) == nullptr) {
        return;
    }
    const std::string targetStr(target);
    g_object_set(G_OBJECT(m_audioSink), property, targetStr.empty() ? nullptr : targetStr.c_str(), nullptr);
}

void GStreamerPlaybackBackend::retargetBeforeFormatChange(const GraphCallbacks::Ref &graph, GstElement *sink, GstEvent *capsEvent)
{
    GstElementFactory *factory = gst_element_get_factory(sink);
    if (factory == nullptr || !GST_IS_AUDIO_BASE_SINK(sink)
        || g_strcmp0(gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory)), "pulsesink") != 0) {
        return;
    }
    GstCaps *caps = nullptr;
    gst_event_parse_caps(capsEvent, &caps);
    if (caps == nullptr) {
        return;
    }
    GstAudioRingBuffer *ring = nullptr;
    GST_OBJECT_LOCK(sink);
    if (GST_AUDIO_BASE_SINK(sink)->ringbuffer != nullptr) {
        ring = GST_AUDIO_RING_BUFFER(gst_object_ref(GST_AUDIO_BASE_SINK(sink)->ringbuffer));
    }
    GST_OBJECT_UNLOCK(sink);
    if (ring == nullptr) {
        return;
    }
    const auto unrefRing = [ring]() { gst_object_unref(ring); };
    // The calls into the ring buffer below can stall until after the backend is
    // gone, so everything it contributes is taken here.
    std::string target;
    std::uint64_t run = 0;
    std::shared_ptr<std::mutex> targetMutex;
    if (const GraphCallbacks::Owner self(*graph); self) {
        std::scoped_lock locker(self->m_mutex);
        target = self->m_streamTargetUtf8;
        run = self->m_sinkRun.load();
        targetMutex = self->m_sinkTargetMutex;
    } else {
        unrefRing();
        return;
    }
    if (gst_audio_ring_buffer_is_acquired(ring)) {
        if (ring->spec.caps != nullptr && gst_caps_is_equal(ring->spec.caps, caps)) {
            unrefRing();
            return;  // same format: the stream stays open
        }
        if (!target.empty()) {
            // A pinned stream may have been moved since it opened: the
            // reopened one goes where it is now, and the owner thread
            // accounts for the move.
            gchar *device = nullptr;
            g_object_get(G_OBJECT(sink), "current-device", &device, nullptr);
            const std::string current(device != nullptr ? device : "");
            g_free(device);
            if (!current.empty() && current != target) {
                target = current;
                graph->post([weak = std::weak_ptr(graph), route = current, run]() {
                    const auto live = weak.lock();
                    if (live && live->active.load() && run == live->owner->m_sinkRun.load()) {
                        live->owner->noteObservedRoute(route);
                    }
                });
            }
        }
        // The same steps the sink's setcaps performs right after this probe,
        // taken early so no stream exists when the target is written below.
        gst_audio_ring_buffer_pause(ring);
        gst_audio_ring_buffer_activate(ring, FALSE);
        gst_audio_ring_buffer_release(ring);
    }
    unrefRing();
    std::scoped_lock locker(*targetMutex);
    g_object_set(G_OBJECT(sink), "device", target.empty() ? nullptr : std::string(target).c_str(), nullptr);
}

std::string GStreamerPlaybackBackend::sharedSinkFactory(std::string_view sinkChoice)
{
    initializeGStreamer();
    const auto available = [](const char *name) {
        return factoryExists(name) ? std::string(name) : std::string();
    };
    if (sinkChoice == std::string("alsa")) {
        return available("alsasink");
    }
    if (sinkChoice == std::string("pipewire")) {
        return available("pipewiresink");
    }
    if (sinkChoice == std::string("pulse")) {
        return available("pulsesink");
    }
    if (PipeWireStreamWatch::supported() && factoryExists("pipewiresink")) {
        return std::string("pipewiresink");
    }
    for (const char *name : {"pulsesink", "autoaudiosink"}) {
        if (factoryExists(name)) {
            return std::string(name);
        }
    }
    return {};
}

bool GStreamerPlaybackBackend::prepareDirectOpen()
{
    if (!m_directCheck || measurementNullOutput()) {
        return true;
    }
    const DirectDevice device = checkDirectDevice(m_profile.device);
    m_directLabel = device.label;
    if (!device.available) {
        return false;
    }
    if (m_audioSink != nullptr && m_playbin != nullptr && m_sinkFactory == std::string("alsasink")) {
        gchar *current = nullptr;
        g_object_get(G_OBJECT(m_audioSink), "device", &current, nullptr);
        const bool moved = (current != nullptr ? std::string_view(current) : std::string_view{}) != device.hwPath;
        g_free(current);
        if (moved) {
            gst_element_set_state(m_playbin, GST_STATE_NULL);
            g_object_set(G_OBJECT(m_audioSink), "device", device.hwPath.c_str(), nullptr);
        }
    }
    m_profile.device = device.hwPath;
    return true;
}

PlaybackBackend::DirectDevice GStreamerPlaybackBackend::checkDirectDevice(const std::string &savedDevice) const
{
    DirectDevice device = m_directCheck(m_profile.deviceId, savedDevice);
    if (device.label.empty()) {
        device.label = !m_profile.deviceLabel.empty() ? m_profile.deviceLabel
            : (!m_profile.deviceId.empty() ? m_profile.deviceId : savedDevice);
    }
    return device;
}

void GStreamerPlaybackBackend::deferDsdStart(const std::string &url, State targetState, const std::string &label)
{
    m_timing.reset();
    // Leave nothing open on the old number, as playDsd() would.
    finishTargetTransition();
    clearSeekInFlight();
    stopReadAhead();
    removeAudioSinkProbe();
    retirePipeline();
    m_dsdActive = false;
    m_nativePositionRestore = false;
    m_nativeRestoreRelease = false;
    m_softPaused = false;
    m_pendingSeekMs = -1;
    resetTimeline();
    {
        std::scoped_lock locker(m_mutex);
        m_currentUri = uriForUrl(url);
        m_playingUri = m_currentUri;
        m_preparedUri.clear();
        invalidateGaplessAdvanceLocked();
    }
    m_deferredDsdUri = uriForUrl(url);
    m_directLabel = label;
    m_waitingForOutput = true;
    m_waitingForDirect = true;
    m_resumeOnOutput = targetState == State::Playing;
    updateState(m_resumeOnOutput ? State::Buffering : State::Paused);
    publishOutputStatus();
}

void GStreamerPlaybackBackend::retryDirectDevice()
{
    assertRuntimeEntry();
    if (m_waitingForOutput && m_waitingForDirect && m_resumeOnOutput) {
        resume();
    }
}

std::vector<OutputEndpoint> GStreamerPlaybackBackend::sharedEndpoints(const std::string &sinkChoice) const
{
    assertRuntimeEntry();
    const std::string factory = sharedSinkFactory(sinkChoice);
    if (m_endpoints != nullptr && m_endpoints->running() && m_monitoredFactory == factory) {
        return m_endpoints->endpoints();
    }
    std::vector<OutputEndpoint> endpoints = OutputEndpointMonitor::probe(factory);
    std::sort(endpoints.begin(), endpoints.end(), [](const OutputEndpoint &a, const OutputEndpoint &b) {
        return muzaiten::native::caseFold(a.label) < muzaiten::native::caseFold(b.label);
    });
    return endpoints;
}

bool GStreamerPlaybackBackend::preferredEndpointRoutable() const
{
    return m_profile.mode == std::string("shared") && !m_dsdActive
        && !m_profile.sharedEndpoint.empty()
        && streamTargetProperty(m_sinkFactory) != nullptr;
}

bool GStreamerPlaybackBackend::endpointAvailable(std::string_view name) const
{
    return m_endpoints == nullptr || !m_endpoints->running() || m_endpoints->contains(name);
}

bool GStreamerPlaybackBackend::mustWaitForOutput() const
{
    return preferredEndpointRoutable() && !m_profile.sharedEndpointFallback
        && !endpointAvailable(m_profile.sharedEndpoint);
}

void GStreamerPlaybackBackend::updateEndpointMonitor()
{
    // Only a preferred endpoint needs watching; the system route is the
    // session manager's to follow.
    const bool wanted = m_profile.mode == std::string("shared")
        && !m_profile.sharedEndpoint.empty()
        && !OutputEndpointMonitor::providerFor(m_sinkFactory).empty();
    if (!wanted) {
        if (m_endpoints != nullptr) {
            m_endpoints->stop();
        }
        m_monitoredFactory.clear();
        return;
    }
    if (!m_endpoints) {
        m_endpoints = std::make_unique<OutputEndpointMonitor>(m_loop);
        m_endpointAddedConn = m_endpoints->endpointAdded.connectScoped(
            aliveToken(), [this](const std::string &name) { handleEndpointAdded(name); });
        m_endpointRemovedConn = m_endpoints->endpointRemoved.connectScoped(
            aliveToken(), [this](const std::string &name) { handleEndpointRemoved(name); });
    }
    if (!m_endpoints->running() || m_monitoredFactory != m_sinkFactory) {
        m_monitoredFactory = m_endpoints->start(m_sinkFactory) ? m_sinkFactory : std::string();
    }
}

void GStreamerPlaybackBackend::handleEndpointAdded(const std::string &name)
{
    if (name != m_profile.sharedEndpoint || !preferredEndpointRoutable()) {
        publishOutputStatus();
        return;
    }
    {
        std::scoped_lock locker(m_mutex);
        m_streamTargetUtf8 = name;
    }
    if (m_waitingForOutput) {
        m_waitingForOutput = false;
        m_waitingForDirect = false;
        const bool resumePlaying = std::exchange(m_resumeOnOutput, false);
        if (!m_softPaused && m_playbin != nullptr) {
            // A stream paused in place may sit where the server parked it.
            moveOpenStreamTo(name);
        }
        if (resumePlaying) {
            resume();
        } else {
            updateState(State::Paused);
        }
        publishOutputStatus();
        return;
    }
    // A fallback stream may be playing elsewhere: bring it back. (pulsesink
    // only records a target while no stream is open.)
    if (m_sinkFactory == std::string("pulsesink")) {
        setSinkTarget(name);
    } else {
        returnToPreferred();
    }
    publishOutputStatus();
}

void GStreamerPlaybackBackend::moveOpenStreamTo(const std::string &sink)
{
    // pulsesink moves its live stream when given a target; a native stream
    // is moved through the PipeWire metadata, as a mixer would. Only a stream
    // that can be neither is reopened.
    if (m_sinkFactory == std::string("pulsesink")) {
        setSinkTarget(sink);
    } else if (m_streamWatch == nullptr || !m_streamWatch->moveTo(sink)) {
        if (m_state == State::Playing || m_state == State::Paused) {
            reloadCurrentAtPosition(m_positionMs, m_state);
        }
    }
}

void GStreamerPlaybackBackend::handleEndpointRemoved(const std::string &name)
{
    if (!m_routeOverride.empty()
        && (name == m_routeOverride || name == m_overrideFrom || name == m_profile.sharedEndpoint)) {
        // A sink vanished around a move: the move may have been forced.
        clearRouteOverride();
        if (name != m_profile.sharedEndpoint) {
            returnToPreferred();
        }
    }
    if (name != m_profile.sharedEndpoint || !preferredEndpointRoutable()) {
        publishOutputStatus();
        return;
    }
    {
        // Streams the sink reopens from now on take the system route.
        std::scoped_lock locker(m_mutex);
        m_streamTargetUtf8.clear();
    }
    if (!m_profile.sharedEndpointFallback) {
        waitForPreferredEndpoint();
    }
    publishOutputStatus();
}

void GStreamerPlaybackBackend::waitForPreferredEndpoint()
{
    if (m_waitingForOutput || m_playbin == nullptr || !hasSource()) {
        return;
    }
    if (m_state == State::Error) {
        // A failure waits for an explicit play or resume, not for the output.
        return;
    }
    if (m_softPaused) {
        // Paused and released already; a resume will wait for the endpoint.
        m_waitingForOutput = true;
        m_resumeOnOutput = false;
        return;
    }
    const bool wasPlaying = m_state == State::Playing
        || (m_waitingForTargetState && m_targetState == State::Playing);
    m_waitingForOutput = true;
    m_resumeOnOutput = wasPlaying;
    pauseInternal(/*release=*/true);
}

std::string GStreamerPlaybackBackend::currentRouteNow() const
{
    if (m_audioSink == nullptr || m_softPaused) {
        return {};
    }
    if (m_sinkFactory == std::string("pulsesink")) {
        GstState state = GST_STATE_NULL;
        gst_element_get_state(m_audioSink, &state, nullptr, 0);
        if (state < GST_STATE_PAUSED) {
            return {};
        }
        // Asks the server, so a move made a moment ago is already visible.
        gchar *device = nullptr;
        g_object_get(G_OBJECT(m_audioSink), "current-device", &device, nullptr);
        const std::string current = device != nullptr ? std::string(device) : std::string{};
        g_free(device);
        return current;
    }
    if (m_sinkFactory == std::string("pipewiresink") && m_streamWatch != nullptr) {
        return m_streamWatch->linkedSink();
    }
    return {};
}

void GStreamerPlaybackBackend::checkCurrentRoute()
{
    noteObservedRoute(currentRouteNow());
}

void GStreamerPlaybackBackend::observeRouteBeforeClose()
{
    const std::string current = currentRouteNow();
    if (!current.empty()) {
        noteObservedRoute(current);
    }
}

void GStreamerPlaybackBackend::noteObservedRoute(const std::string &current)
{
    m_currentEndpoint = current;
    std::string requested;
    {
        std::scoped_lock locker(m_mutex);
        requested = m_streamTargetUtf8;
    }
    // Only a pinned stream stays where it was put unless someone moves it or
    // its sink goes away; an unpinned one is the session manager's to route.
    if (current.empty() || requested.empty() || !preferredEndpointRoutable()) {
        publishOutputStatus();
        return;
    }
    const std::string &asked = requested;
    const std::string from = m_lastRoute.empty() ? asked : m_lastRoute;
    m_lastRoute = current;
    if (current == asked) {
        publishOutputStatus();
        return;
    }
    if (current == m_profile.sharedEndpoint) {
        // Moved back onto the preference: nothing left to adopt.
        clearRouteOverride();
    } else if (current != m_routeOverride) {
        m_routeOverride = current;
        m_overrideFrom = from;
        m_externalMoveTimer.start();
    }
    {
        std::scoped_lock locker(m_mutex);
        m_streamTargetUtf8 = current;
    }
    publishOutputStatus();
}

void GStreamerPlaybackBackend::clearRouteOverride()
{
    m_routeOverride.clear();
    m_overrideFrom.clear();
    m_externalMoveTimer.stop();
    std::scoped_lock locker(m_mutex);
    m_streamTargetUtf8 = streamTarget();
}

void GStreamerPlaybackBackend::returnToPreferred()
{
    const std::string preferred = m_profile.sharedEndpoint;
    if (!preferredEndpointRoutable() || !endpointAvailable(preferred) || m_currentEndpoint == preferred
        || m_playbin == nullptr || m_softPaused || !(m_state == State::Playing || m_state == State::Paused)) {
        return;
    }
    moveOpenStreamTo(preferred);
}

void GStreamerPlaybackBackend::confirmExternalMove()
{
    const std::string candidate = m_routeOverride;
    const std::string from = m_overrideFrom;
    if (candidate.empty()) {
        return;
    }
    if (m_endpoints == nullptr || !m_endpoints->running()) {
        // Without the list of present sinks a deliberate move cannot be told
        // from a forced one: keep following the stream where it went, but
        // never make that the preference.
        return;
    }
    // Deliberate only if the sink the stream left is still there (a sink
    // that vanished pushed the stream away) and the new one is too.
    const bool deliberate = preferredEndpointRoutable()
        && m_endpoints->contains(from) && m_endpoints->contains(candidate);
    m_routeOverride.clear();
    m_overrideFrom.clear();
    if (!deliberate) {
        {
            std::scoped_lock locker(m_mutex);
            m_streamTargetUtf8 = streamTarget();
        }
        returnToPreferred();
        publishOutputStatus();
        return;
    }
    // Someone chose the other output. Request it from now on.
    m_profile.sharedEndpoint = candidate;
    m_profile.sharedEndpointLabel = m_endpoints->label(candidate);
    {
        std::scoped_lock locker(m_mutex);
        m_streamTargetUtf8 = candidate;
    }
    sharedEndpointChosenExternally(candidate, m_profile.sharedEndpointLabel);
    publishOutputStatus();
}

OutputStatus GStreamerPlaybackBackend::outputStatus() const
{
    assertRuntimeEntry();
    OutputStatus status;
    if (m_dsdActive || m_waitingForDirect || m_profile.mode == std::string("bit-perfect")) {
        status.transport = std::string("ALSA");
        status.route = m_waitingForOutput && m_waitingForDirect ? OutputStatus::Route::Waiting
                                                               : OutputStatus::Route::Direct;
        if (status.route == OutputStatus::Route::Waiting) {
            status.preferredLabel = m_directLabel;
        }
        return status;
    }
    if (!m_gstInitialized && m_playbin == nullptr) {
        if (clockedNullOutput()) {
            status.transport = std::string("silent");
        } else if (m_profile.sink == std::string("alsa")) {
            status.transport = std::string("ALSA");
        } else if (m_profile.sink == std::string("pipewire")) {
            status.transport = std::string("PipeWire");
        } else if (m_profile.sink == std::string("pulse")) {
            status.transport = std::string("PulseAudio");
        } else {
            status.transport = PipeWireStreamWatch::supported()
                ? std::string("PipeWire") : std::string("PulseAudio");
        }
        if (m_profile.sharedEndpoint.empty()) {
            status.route = OutputStatus::Route::System;
            return status;
        }
        status.preferredEndpoint = m_profile.sharedEndpoint;
        status.preferredLabel = m_profile.sharedEndpointLabel;
        const bool routable = !clockedNullOutput() && m_profile.sink != std::string("alsa");
        if (!routable) {
            status.route = OutputStatus::Route::Unsupported;
            return status;
        }
        status.preferredAvailable = true;
        status.route = OutputStatus::Route::Preferred;
        return status;
    }
    status.transport = transportLabel(m_sinkFactory);
    if (m_profile.sink == std::string("auto") && m_sinkFactory == std::string("pulsesink")) {
        status.transportNote = factoryExists("pipewiresink")
            ? std::string("this build cannot follow PipeWire streams")
            : std::string("the GStreamer PipeWire plugin is not installed");
    } else if (m_profile.sink == std::string("auto") && m_sinkFactory == std::string("autoaudiosink")) {
        status.transportNote = std::string("no GStreamer PipeWire or PulseAudio plugin is installed");
    } else if (m_sinkFactory == std::string("pipewiresink")
               && (m_streamWatch == nullptr || !m_streamWatch->running())) {
        status.transportNote = std::string("mixer moves are not followed with this transport here");
    }
    // Only an open stream is linked anywhere.
    const bool streamOpen = !m_softPaused && (m_state == State::Playing || m_state == State::Paused);
    status.currentEndpoint = streamOpen ? m_currentEndpoint : std::string();
    if (m_endpoints != nullptr) {
        status.currentLabel = m_endpoints->label(status.currentEndpoint);
    }
    if (m_profile.sharedEndpoint.empty()) {
        status.route = OutputStatus::Route::System;
        return status;
    }
    status.preferredEndpoint = m_profile.sharedEndpoint;
    status.preferredLabel = m_profile.sharedEndpointLabel;
    if (m_endpoints != nullptr && m_endpoints->contains(m_profile.sharedEndpoint)) {
        status.preferredLabel = m_endpoints->label(m_profile.sharedEndpoint);
    }
    if (!preferredEndpointRoutable()) {
        status.route = OutputStatus::Route::Unsupported;
        return status;
    }
    status.preferredAvailable = endpointAvailable(m_profile.sharedEndpoint);
    if (m_waitingForOutput || (!status.preferredAvailable && !m_profile.sharedEndpointFallback)) {
        status.route = OutputStatus::Route::Waiting;
    } else if (!status.preferredAvailable) {
        status.route = OutputStatus::Route::Fallback;
    } else {
        status.route = OutputStatus::Route::Preferred;
    }
    return status;
}

void GStreamerPlaybackBackend::publishOutputStatus()
{
    const OutputStatus status = outputStatus();
    if (status == m_publishedStatus) {
        return;
    }
    m_publishedStatus = status;
    outputStatusChanged();
}

void GStreamerPlaybackBackend::queueGaplessAdvanceFromSink()
{
    std::uint64_t generation = 0;
    {
        std::scoped_lock locker(m_mutex);
        if (!m_gaplessAdvancePending || m_gaplessStartQueued) {
            return;
        }
        m_gaplessStartQueued = true;
        generation = m_gaplessGeneration;
    }
    // The pad probe runs on GStreamer's streaming thread. Commit on the
    // owner event loop thread, where PlayerCore and every observer expect transport events.
    muzaiten::native::postGuarded(*m_loop, aliveToken(), [this, generation]() {
        commitGaplessAdvance(generation);
    });
}

void GStreamerPlaybackBackend::commitGaplessAdvance(std::uint64_t generation, std::int64_t initialPositionMs)
{
    {
        std::scoped_lock locker(m_mutex);
        if (!m_gaplessAdvancePending || generation != m_gaplessGeneration) {
            return;
        }
        m_gaplessAdvancePending = false;
        m_gaplessStartQueued = false;
        m_playingUri = m_currentUri;
    }
    m_serviceSource = false;
    m_serviceProgress.invalidate();
    const std::uint64_t revision = ++m_sourceRevision;

    // Reset m_positionMs before announcing the successor so synchronous
    // observers of preparedTrackStarted() see position 0, then emit
    // positionChanged() afterwards so the outgoing session never observes the
    // successor's timeline as a backward seek.
    const std::int64_t previousPosition = std::exchange(m_positionMs, 0);
    preparedTrackStarted();
    if (revision != m_sourceRevision) {
        return;
    }
    if (initialPositionMs > 0 && m_positionMs == 0 && !m_seekInFlight && m_pendingSeekMs < 0 && !m_softPaused) {
        m_positionMs = initialPositionMs;
    }
    if (previousPosition != m_positionMs) {
        positionChanged(m_positionMs);
    }

    // Duration was held while the handoff was pending. Publish the successor's
    // length in the same event-loop turn as the queue advance. While nothing
    // knows it, the outgoing length must not stand in for it.
    gint64 duration = 0;
    if (m_playbin == nullptr || !gst_element_query_duration(m_playbin, GST_FORMAT_TIME, &duration)) duration = 0;
    const std::int64_t durationMs = clockTimeToMs(duration);
    if (durationMs != m_durationMs) {
        m_durationMs = durationMs;
        durationChanged(m_durationMs);
    }
}

bool GStreamerPlaybackBackend::commitSinkStartedGaplessAdvanceIfNeeded()
{
    std::uint64_t generation = 0;
    {
        std::scoped_lock locker(m_mutex);
        if (m_gaplessAdvancePending && m_gaplessStartQueued) {
            generation = m_gaplessGeneration;
        }
    }
    if (generation != 0) {
        commitGaplessAdvance(generation);
        return true;
    }
    return false;
}

void GStreamerPlaybackBackend::invalidateGaplessAdvanceLocked()
{
    ++m_gaplessGeneration;
    m_gaplessAdvancePending = false;
    m_gaplessStartQueued = false;
}

void GStreamerPlaybackBackend::poll()
{
    pollBus();
    if (m_waitingForTargetState && m_targetState == State::Playing && m_state != State::Buffering
        && storageWait() >= kStorageNotice) {
        updateState(State::Buffering);
    }
    // During a network open, preroll owns the stream. Timeline queries may
    // travel upstream and wait for the same bytes the deadline is watching.
    if (m_serviceSource && (m_waitingForTargetState || m_seekInFlight)) {
        checkServiceProgress();
        return;
    }
    const std::int64_t previousPosition = m_positionMs;
    pollPosition();
    if (m_audioSinkProbeId == 0 && m_positionMs > previousPosition && m_serviceProgress.isValid())
        m_serviceProgress.start();
    checkServiceProgress();
}

void GStreamerPlaybackBackend::pollBus()
{
    if (m_playbin == nullptr) {
        return;
    }

    GstElement *const polled = m_playbin;
    GstBus *bus = gst_element_get_bus(polled);
    while (m_playbin == polled) {
        GstMessage *message = gst_bus_pop(bus);
        if (message == nullptr) {
            break;
        }
        handleMessage(message);
        gst_message_unref(message);
    }
    gst_object_unref(bus);
}

void GStreamerPlaybackBackend::pollPosition()
{
    if (m_playbin == nullptr || m_softPaused || m_nativePositionRestore || m_pendingSeekMs > 0) {
        return;
    }

    if (m_callbacks) {
        const auto route = m_callbacks->route.load();
        // A queue edit can publish the claimed successor while the sink drains
        // the outgoing stream. Hold position until the successor reaches the sink.
        if (route && route->session == m_hostSession && !route->atSink.load()) return;
    }

    if (commitSinkStartedGaplessAdvanceIfNeeded()) {
        return;
    }

    // Between about-to-finish and the audible switch the pipeline can already
    // answer duration queries with the queued next track's length while
    // position still reads the outgoing track's tail — publishing that mix
    // makes the progress bar jump through bogus ratios (100% → ~20% → 0%).
    // Hold the outgoing duration until the handoff commits below.
    //
    // The sink-pad STREAM_START probe normally commits the handoff. Keep the
    // position reset below as a fallback for a third-party sink without a
    // readable static pad; app-issued seeks cannot fake it because seek()
    // reloads during a pending handoff and issueSeek() rebases m_positionMs.
    bool handoffPending = false;
    {
        std::scoped_lock locker(m_mutex);
        handoffPending = m_gaplessAdvancePending;
    }

    const bool serviceClaimed = (m_serviceHandoff && m_callbacks->boundary.load() != m_serviceHandoff->generation)
        || (m_callbacks && m_callbacks->boundary.load() == GraphCallbacks::closed);
    handoffPending |= serviceClaimed;

    gint64 position = GST_CLOCK_TIME_NONE;
    gint64 duration = GST_CLOCK_TIME_NONE;
    const std::int64_t previousPositionMs = m_positionMs;
    GstElement *const positionTarget = (handoffPending && m_audioSink != nullptr) ? m_audioSink : m_playbin;
    std::optional<std::int64_t> queriedPositionMs;
    if (gst_element_query_position(positionTarget, GST_FORMAT_TIME, &position)
        || (!serviceClaimed && positionTarget != m_playbin
            && gst_element_query_position(m_playbin, GST_FORMAT_TIME, &position))) {
        queriedPositionMs = clockTimeToMs(position);
    }

    std::uint64_t fallbackGeneration = 0;
    if (queriedPositionMs.has_value() && m_audioSinkProbeId == 0 && handoffPending && m_state == State::Playing) {
        const bool positionReset = (*queriedPositionMs + 1000 < previousPositionMs)
            || (*queriedPositionMs <= 2000 && previousPositionMs > *queriedPositionMs + 250);
        if (positionReset) {
            std::scoped_lock locker(m_mutex);
            if (m_gaplessAdvancePending) {
                fallbackGeneration = m_gaplessGeneration;
            }
        }
    }
    if (fallbackGeneration != 0) {
        commitGaplessAdvance(fallbackGeneration, *queriedPositionMs);
        pumpReadAhead(m_positionMs);
        return;
    }

    if (queriedPositionMs.has_value()
        && *queriedPositionMs != m_positionMs
        && (!handoffPending || *queriedPositionMs > m_positionMs)) {
        m_positionMs = *queriedPositionMs;
        positionChanged(m_positionMs);
    }
    // A short song is read to its end before it is heard, so the next handoff can
    // be pending through all of it. There is no length to hold until one is known.
    const bool lengthUnknown = m_durationMs <= 0 && !m_serviceSource;
    if ((!handoffPending || lengthUnknown) && gst_element_query_duration(m_playbin, GST_FORMAT_TIME, &duration)) {
        const std::int64_t durationMs = clockTimeToMs(duration);
        if (durationMs != m_durationMs) {
            m_durationMs = durationMs;
            durationChanged(m_durationMs);
        }
    }

    {
        std::shared_ptr<HostStreamSession> session;
        {
            std::scoped_lock locker(m_mutex);
            session = m_hostSession;
        }
        if (session) {
            const std::int64_t observedDuration = std::max(m_durationMs, m_hostSessionInfo.durationMs);
            if (observedDuration > 0) session->observeDurationMs(observedDuration);
            if (m_state == State::Playing && !m_seekInFlight) {
                session->observeDecoderProgress(m_positionMs);
            }
        }
    }

    // Slide the read-ahead window forward to track the playhead.
    pumpReadAhead(m_positionMs);
}

void GStreamerPlaybackBackend::resetServiceProgress()
{
    m_observedSinkBuffers = m_sinkBuffers.load(std::memory_order_relaxed);
    m_observedSkipDroppedBuffers = m_callbacks
        ? m_callbacks->skipDroppedBuffers.load(std::memory_order_relaxed)
        : 0;
    {
        std::scoped_lock locker(m_mutex);
        m_observedHostBytes = m_hostSession ? m_hostSession->totalBytesReceived() : 0;
    }
    m_serviceProgress.start();
}

void GStreamerPlaybackBackend::checkServiceProgress()
{
    if (!m_serviceSource || !m_serviceProgress.isValid()
        || m_targetState != State::Playing || m_softPaused || m_waitingForOutput) return;

    const auto buffers = m_sinkBuffers.load(std::memory_order_relaxed);
    const auto dropped = m_callbacks
        ? m_callbacks->skipDroppedBuffers.load(std::memory_order_relaxed)
        : 0;
    std::int64_t hostBytes = m_observedHostBytes;
    {
        std::scoped_lock locker(m_mutex);
        if (m_hostSession) hostBytes = m_hostSession->totalBytesReceived();
    }
    if (buffers != m_observedSinkBuffers
        || (m_seekInFlight && (dropped != m_observedSkipDroppedBuffers || hostBytes != m_observedHostBytes))) {
        m_observedSinkBuffers = buffers;
        m_observedSkipDroppedBuffers = dropped;
        m_observedHostBytes = hostBytes;
        m_serviceProgress.start();
    } else if (m_serviceProgress.elapsedMs() >= m_serviceProgressTimeoutMs) {
        failServiceDelivery(m_observedSinkBuffers > 0 || !m_waitingForTargetState);
    }
}

void GStreamerPlaybackBackend::failServiceDelivery(bool started)
{
    const char *code = started ? "stream_stalled" : "stream_start_timeout";
    const std::string message = started
        ? std::string("Playback timed out after audio stopped")
        : std::string("Playback timed out waiting for audio");
    recordFailureState(code, message);
    const auto revision = m_sourceRevision;
    // End the session at its last rendered position before clearing the timeline.
    serviceDeliveryStalled(started);
    if (revision == m_sourceRevision) clearSource(State::Paused);
}

bool GStreamerPlaybackBackend::pipelineSettledAt(State targetState) const
{
    GstState current = GST_STATE_NULL;
    GstState pending = GST_STATE_VOID_PENDING;
    const auto result = gst_element_get_state(m_playbin, &current, &pending, 0);
    return result != GST_STATE_CHANGE_FAILURE && pending == GST_STATE_VOID_PENDING
        && stateFromGst(current) == targetState;
}

void GStreamerPlaybackBackend::requestTransportState(State targetState)
{
    // A repeated command owns neither a fresh preroll nor a fresh seek.
    if (m_serviceSource && targetState == m_targetState
        && (m_waitingForTargetState || m_seekInFlight)) return;

    const bool settled = m_serviceSource && pipelineSettledAt(targetState);
    beginTargetTransition(targetState, settled);
    if (!settled)
        gst_element_set_state(m_playbin, targetState == State::Playing ? GST_STATE_PLAYING : GST_STATE_PAUSED);
}

void GStreamerPlaybackBackend::beginTargetTransition(State targetState, bool settled)
{
    if (m_timing) m_timing->setPlayingRequested(targetState == State::Playing);
    if (m_serviceSource && m_serviceProgress.isValid() && m_targetState != targetState)
        resetServiceProgress();
    if (m_callbacks && m_targetState != targetState) m_callbacks->analysis.suspend();
    m_zeroPrerollAbandoned = false;
    m_targetState = targetState;
    m_waitingForTargetState = targetState == State::Playing || targetState == State::Paused;
    if (settled) {
        publishObservedState(targetState);
        return;
    }
    if (m_waitingForTargetState) m_pollTimer.start();
    const bool needsPreroll = targetState == State::Playing && !m_serviceProgress.isValid();
    if (m_waitingForTargetState && (!m_serviceSource || needsPreroll))
        m_transitionTimer.start(m_serviceSource ? m_serviceOpenTimeoutMs : kTransitionTimeoutMs);
    else
        m_transitionTimer.stop();
}

void GStreamerPlaybackBackend::finishTargetTransition()
{
    m_waitingForTargetState = false;
    m_transitionTimer.stop();
}

void GStreamerPlaybackBackend::handleTargetTransitionTimeout()
{
    if (!m_waitingForTargetState || m_playbin == nullptr) {
        return;
    }
    if (m_serviceSource) {
        const auto revision = m_sourceRevision;
        pollBus();
        if (revision != m_sourceRevision || !m_waitingForTargetState || m_transitionTimer.isActive()
            || m_targetState != State::Playing || m_serviceProgress.isValid()) return;
        if (pipelineSettledAt(m_targetState) && m_pendingSeekMs < 0 && !m_nativePositionRestore)
            publishObservedState(m_targetState);
        else failServiceDelivery(false);
        return;
    }
    if (const auto waited = storageWait(); waited > std::chrono::milliseconds::zero()) {
        // The pipeline is in order. It has nothing to work on yet.
        if (waited < kStorageTimeout) m_transitionTimer.start(static_cast<int>((kStorageTimeout - waited).count()) + 1);
        else failStorage();
        return;
    }
    // A restore still owed its seek cannot be dropped here: its preroll may
    // complete later, and the stream would then play from zero without a report.
    if (m_nativePositionRestore || m_pendingSeekMs > 0) {
        failPositionRestore(std::string("Could not restore playback position"));
        return;
    }

    // A zero-position preroll holds no position to restore. Abandon it, so the
    // late preroll cannot request playback behind the observed state.
    m_pendingSeekMs = -1;
    GstState current = GST_STATE_NULL;
    GstState pending = GST_STATE_VOID_PENDING;
    gst_element_get_state(m_playbin, &current, &pending, 0);
    (void)pending;
    finishTargetTransition();
    publishObservedState(stateFromGst(current));
}

std::chrono::milliseconds GStreamerPlaybackBackend::storageWait() const
{
    if (m_playbin == nullptr || m_dsdActive || m_serviceSource || m_softPaused) return {};
    GstElement *source = nullptr;
    g_object_get(m_playbin, "source", &source, nullptr);
    if (!source) return {};
    const auto waited = muzaiten::StorageSource::waited(source);
    gst_object_unref(source);
    return waited;
}

void GStreamerPlaybackBackend::failStorage()
{
    const std::string text = "The disk or network share with this song is not responding";
    if (m_nativePositionRestore || m_pendingSeekMs > 0) {
        failPositionRestore(text, "source_open_failed");
        return;
    }
    m_pendingSeekMs = -1;
    clearSeekInFlight();
    // The storage may answer later. Nothing should start to play by itself then.
    gst_element_set_state(m_playbin, GST_STATE_READY);
    recordFailureState("source_open_failed", text);
    m_targetState = State::Error;
    finishTargetTransition();
    updateState(State::Error);
    errorOccurred(text, OutputFailure::None);
}

void GStreamerPlaybackBackend::publishObservedState(State observedState)
{
    // An abandoned zero-position preroll reports nothing; its Error stands.
    if (m_zeroPrerollAbandoned) {
        return;
    }
    if (m_waitingForTargetState) {
        if (observedState != m_targetState) {
            return;
        }
        finishTargetTransition();
    }
    // A flushing seek re-prerolls in PAUSED even when playback is requested.
    if (m_serviceSource && m_serviceProgress.isValid() && observedState != m_targetState) return;
    if (m_serviceSource && observedState == State::Playing && !m_serviceProgress.isValid())
        resetServiceProgress();
    updateState(observedState);
}

void GStreamerPlaybackBackend::handleMessage(GstMessage *message)
{
    switch (GST_MESSAGE_TYPE(message)) {
    case GST_MESSAGE_ERROR: {
        // The worker and need-data can both post the same failure. After
        // recovery or cancellation the old appsrc cannot fail the new load.
        if (GST_IS_APP_SRC(GST_MESSAGE_SRC(message))) {
            const auto *source = GST_ELEMENT(GST_MESSAGE_SRC(message));
            if ((!m_hostSession || !m_hostSession->attachedTo(source))
                && (!m_serviceHandoff || !m_serviceHandoff->session->attachedTo(source))) break;
        }
        // The sink may have seen the successor start while its queued Qt
        // callback waits behind this bus poll. Commit first so recovery reloads
        // the stream that actually failed, not the outgoing URI.
        commitSinkStartedGaplessAdvanceIfNeeded();
        GError *error = nullptr;
        gchar *debug = nullptr;
        gst_message_parse_error(message, &error, &debug);
        std::string rawText = (error != nullptr && error->message != nullptr) ? std::string(error->message) : std::string("Unknown GStreamer error");
        std::vector<std::string> sourceUris;
        std::shared_ptr<HostStreamSession> session;
        {
            const std::scoped_lock locker(m_mutex);
            sourceUris = {m_currentUri, m_playingUri, m_preparedUri, m_deferredDsdUri};
            session = m_hostSession;
        }
        const auto output = classifyOutputFailure(error, GST_MESSAGE_SRC(message), m_audioSink);
        const char *errorCode = classifyGstError(error, m_hostPolicyViolation, session, rawText);
        const bool gstSeekError = (error != nullptr && error->domain == GST_RESOURCE_ERROR
                                   && error->code == GST_RESOURCE_ERROR_SEEK);
        const bool privateSource = sourceUris.empty() ? !m_redactedSourceUris.empty()
            : std::any_of(sourceUris.cbegin(), sourceUris.cend(), [this](const std::string &uri) {
                return !uri.empty() && std::find(m_redactedSourceUris.begin(), m_redactedSourceUris.end(), uri) != m_redactedSourceUris.end();
            });
        const std::string text = PlaybackRedaction::error(rawText, sourceUris, privateSource, output);
        const bool fileMissing = g_error_matches(error, GST_RESOURCE_ERROR, GST_RESOURCE_ERROR_NOT_FOUND)
            && muzaiten::StorageSource::isSource(GST_MESSAGE_SRC(message));
        rawText.clear();
        if (error != nullptr) {
            g_error_free(error);
        }
        if (debug != nullptr) {
            g_free(debug);
        }
        // Upstream elements can report a stream failure after the sink fails.
        // Keep the output diagnosis and takeover offer for this load.
        if (output == OutputFailure::None && m_outputFailureRevision == m_sourceRevision) break;
        if (output == OutputFailure::None && m_fileFailureRevision == m_sourceRevision) break;
        if (softPausedInError()) {
            // A sink error can clarify a failed restore without reopening it.
            if (output != OutputFailure::None && m_outputFailureRevision != m_sourceRevision) {
                m_outputFailureRevision = m_sourceRevision;
                recordFailureState(errorCode, text);
                errorOccurred(text, output);
            }
            break;
        }
        // Several elements report the same broken file. The song has failed once.
        if (output == OutputFailure::None && m_state == State::Error && m_targetState == State::Error) break;
        // A sequential stream whose demuxer sought past the retained window (for
        // example, reading trailing WebM Cues on a file larger than the buffer),
        // or a GStreamer HTTP source whose server refused a Range seek, recovers
        // via linear audio-pad skip instead of failing the seek.
        const bool recoverableServiceSeek = m_serviceSource && m_seekInFlight && !m_hostPolicyViolation
            && m_lastSeekMs >= 0
            && ((session && session->isSequential() && session->consumeSequentialSeekRejected())
                || (!session && gstSeekError));
        if (recoverableServiceSeek) {
            const std::int64_t targetMs = m_queuedSeekMs >= 0 ? m_queuedSeekMs : m_lastSeekMs;
            const bool playing = m_targetState == State::Playing || m_state == State::Playing;
            clearSeekInFlight();
            if (startAudioSkip(targetMs, /*allowLiveInPlace=*/false, playing)) {
                break;
            }
            if (!serviceSourceOpenBlocked.empty()) {
                requestServiceReResolve(targetMs, playing, /*useAudioSkip=*/true);
                break;
            }
        }
        // Decode/parse errors (a bad frame after a seek, a transient stall) are
        // often survivable: reload the source in place before surfacing the
        // error and freezing the transport on the user.
        if (fileMissing) m_fileFailureRevision = m_sourceRevision;
        else if (tryRecoverFromStreamError()) {
            technicalInfoChanged("Recovered from pipeline error: " + text);
            break;
        }
        if (output != OutputFailure::None) m_outputFailureRevision = m_sourceRevision;
        // An unrecovered error must not leave a restore armed: its mute would
        // outlive the failed preroll. A zero-position preroll is no restore, so
        // its error is ordinary, but the preroll it armed is abandoned here.
        if (m_nativePositionRestore || m_pendingSeekMs > 0) {
            failPositionRestore(text, errorCode, output);
            break;
        }
        if (m_pendingSeekMs == 0) {
            m_pendingSeekMs = -1;
            m_zeroPrerollAbandoned = true;
        }
        clearSeekInFlight();
        stopHostFetch();
        recordFailureState(errorCode, text);
        m_targetState = State::Error;
        finishTargetTransition();
        updateState(State::Error);
        errorOccurred(text, output);
        break;
    }
    case GST_MESSAGE_EOS: {
        // A short successor may reach EOS while its sink-start callback waits
        // on the runtime thread. Advance before publishing finished(), so
        // PlayerCore finishes the row that was actually audible.
        if (m_serviceHandoff && m_serviceHandoff->atSink.load())
            commitServiceHandoff(m_serviceHandoff);
        else if (m_serviceHandoff) {
            std::uint64_t armed = m_serviceHandoff->generation;
            if (!m_callbacks->boundary.compare_exchange_strong(armed, 0))
                discardPreparedServiceOpening();
            m_callbacks->route.store(nullptr);
            m_serviceHandoff.reset();
        }
        serviceHandoffInterrupted("end-of-stream");
        commitSinkStartedGaplessAdvanceIfNeeded();
        m_pendingSeekMs = -1;
        m_targetState = State::Stopped;
        finishTargetTransition();
        clearSeekInFlight();
        clearNativePositionRestore();
        {
            // A handoff that never produced a stream (e.g. the queued uri failed)
            // must not leave the advance flag armed for the next load.
            std::scoped_lock locker(m_mutex);
            invalidateGaplessAdvanceLocked();
        }
        updateState(State::Stopped);
        finished();
        break;
    }
    case GST_MESSAGE_ASYNC_DONE:
        if (GST_MESSAGE_SRC(message) == GST_OBJECT(m_playbin)) m_prerollReported = true;
        // Native PipeWire needs its PLAYING buffer pool before FLUSH_START.
        // Other sinks restore position directly from the PAUSED preroll.
        if (m_pendingSeekMs >= 0 && GST_MESSAGE_SRC(message) == GST_OBJECT(m_playbin)) {
            if (m_nativePositionRestore) {
                gst_element_set_state(m_playbin, GST_STATE_PLAYING);
                break;
            }
            const std::int64_t seekTo = m_pendingSeekMs;
            const bool needDeferredZeroSeek = (seekTo == 0 && m_callbacks
                && m_callbacks->deferredLocalAboutToFinish.exchange(false, std::memory_order_acq_rel));
            if (seekTo > 0 || needDeferredZeroSeek) {
                bool handoffPending = false;
                {
                    std::scoped_lock locker(m_mutex);
                    handoffPending = m_gaplessAdvancePending;
                }
                if (handoffPending && !m_dsdActive) {
                    m_pendingSeekMs = -1;
                    reloadCurrentAtPosition(seekTo, m_targetState);
                    break;
                }
                if (m_callbacks) {
                    m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
                    m_callbacks->deferredLocalAboutToFinish.store(false, std::memory_order_release);
                }
                const std::uint64_t rev = m_sourceRevision;
                const bool sought = issueSeek(seekTo);
                if (rev != m_sourceRevision || m_audioSkipInFlight) {
                    if (rev == m_sourceRevision) m_pendingSeekMs = -1;
                    break;
                }
                if (!sought) {
                    // The position is still pending, so the failure keeps it as the owed resume point.
                    failPositionRestore(std::string("Could not restore playback position"));
                    break;
                }
            } else if (m_callbacks) {
                m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
            }
            m_pendingSeekMs = -1; // cleared once accepted so the seek's own ASYNC_DONE cannot reissue it
            if (m_targetState == State::Paused) {
                if (!m_seekInFlight) publishObservedState(State::Paused);
            } else {
                gst_element_set_state(m_playbin, GST_STATE_PLAYING);
            }
        } else if (GST_MESSAGE_SRC(message) == GST_OBJECT(m_playbin)) {
            // The in-flight flushing seek completed; release the coalescing
            // latch and fire the newest queued target, if any arrived while
            // the flush was running (slider scrubs produce these bursts).
            if (m_seekInFlight) {
                if (!m_audioSkipInFlight || !m_callbacks
                    || m_callbacks->skipTargetNs.load(std::memory_order_acquire) < 0) {
                    if (m_serviceSource && !m_audioSkipInFlight && m_lastSeekMs > 0) {
                        std::shared_ptr<HostStreamSession> session;
                        {
                            std::scoped_lock locker(m_mutex);
                            session = m_hostSession;
                        }
                        if (session && session->isSequential() && session->consumeSequentialSeekRejected()) {
                            const std::int64_t targetMs = m_queuedSeekMs >= 0 ? m_queuedSeekMs : m_lastSeekMs;
                            const bool playing = m_targetState == State::Playing || m_state == State::Playing;
                            clearSeekInFlight();
                            if (startAudioSkip(targetMs, /*allowLiveInPlace=*/false, playing)) {
                                break;
                            }
                            if (!serviceSourceOpenBlocked.empty()) {
                                requestServiceReResolve(targetMs, playing, /*useAudioSkip=*/true);
                                break;
                            }
                        }
                    }
                    m_seekWatchdog.stop();
                    m_seekInFlight = false;
                    m_audioSkipInFlight = false;
                    {
                        std::scoped_lock locker(m_mutex);
                        if (m_hostSession) {
                            m_hostSession->setAllowSequentialForwardSkip(false);
                            m_hostSession->setSeekInFlight(false);
                        }
                    }
                    if (m_queuedSeekMs >= 0) {
                        const std::int64_t next = m_queuedSeekMs;
                        m_queuedSeekMs = -1;
                        const std::uint64_t rev = m_sourceRevision;
                        const bool sought = issueSeek(next);
                        if (rev != m_sourceRevision) break;
                        if (!sought && (m_nativePositionRestore || m_serviceSource)) {
                            // A refused retarget is the newest owed position; issueSeek() recorded it as the last seek.
                            failPositionRestore(std::string("Could not restore playback position"),
                                                m_nativePositionRestore ? "position_restore_failed" : "seek_failed");
                            break;
                        }
                    }
                }
            }
            if (m_nativePositionRestore && !m_seekInFlight) {
                if (m_nativeRestoreRelease) {
                    pauseInternal(/*release=*/true);
                } else {
                    if (m_targetState == State::Paused) {
                        gst_element_set_state(m_playbin, GST_STATE_PAUSED);
                    }
                    clearNativePositionRestore();
                }
            }
            GstState current = GST_STATE_NULL;
            GstState pending = GST_STATE_VOID_PENDING;
            gst_element_get_state(m_playbin, &current, &pending, 0);
            (void)pending;
            if (!m_softPaused && !m_nativePositionRestore && !m_seekInFlight) {
                pollPosition();
            }
            if (!m_softPaused) {
                publishObservedState(stateFromGst(current));
            }
        }
        break;
    case GST_MESSAGE_STATE_CHANGED:
        if (GST_MESSAGE_SRC(message) == GST_OBJECT(m_playbin)) {
            GstState oldState = GST_STATE_NULL;
            GstState newState = GST_STATE_NULL;
            GstState pending = GST_STATE_NULL;
            gst_message_parse_state_changed(message, &oldState, &newState, &pending);
            (void)oldState;
            (void)pending;
            if (m_nativePositionRestore && m_pendingSeekMs >= 0 && newState == GST_STATE_PLAYING) {
                const std::int64_t seekTo = std::exchange(m_pendingSeekMs, -1);
                bool handoffPending = false;
                {
                    std::scoped_lock locker(m_mutex);
                    handoffPending = m_gaplessAdvancePending;
                }
                if (handoffPending && !m_dsdActive) {
                    clearNativePositionRestore();
                    reloadCurrentAtPosition(seekTo, m_targetState);
                    break;
                }
                if (m_callbacks) m_callbacks->holdLocalPrepared.store(false, std::memory_order_release);
                const std::uint64_t rev = m_sourceRevision;
                issueSeek(seekTo);
                if (rev != m_sourceRevision) break;
                if (!m_seekInFlight) {
                    failPositionRestore(std::string("Could not restore playback position"));
                    break;
                }
            }
            // Publish transport intent, not GStreamer's transient hops. Source
            // swaps and resume preroll move through READY/PAUSED on the way to
            // PLAYING; forwarding those as user-visible Stopped/Paused drifts
            // PlayerBar, IPC/MPRIS and scrobbling away from audible playback.
            if (!m_softPaused && m_pendingSeekMs < 0 && !m_nativePositionRestore) {
                publishObservedState(stateFromGst(newState));
            }
        }
        break;
    case GST_MESSAGE_TAG: {
        std::shared_ptr<HostStreamSession> session;
        {
            std::scoped_lock locker(m_mutex);
            session = m_hostSession;
        }
        if (session) {
            GstTagList *tags = nullptr;
            gst_message_parse_tag(message, &tags);
            if (tags != nullptr) {
                guint bitrate = 0;
                if ((gst_tag_list_get_uint(tags, GST_TAG_BITRATE, &bitrate)
                     || gst_tag_list_get_uint(tags, GST_TAG_NOMINAL_BITRATE, &bitrate))
                    && bitrate > 0) {
                    session->observeBitrateBps(static_cast<double>(bitrate) / 8.0);
                }
                gst_tag_list_unref(tags);
            }
        }
        break;
    }
    default:
        break;
    }
}

void GStreamerPlaybackBackend::updateState(State state)
{
    if (m_state == state) {
        return;
    }
    if (m_callbacks && state != State::Playing) m_callbacks->analysis.suspend();
    m_state = state;
    const bool watchingDelivery = m_serviceSource && m_serviceProgress.isValid() && m_targetState == State::Playing;
    // A released pipeline has no position and posts nothing worth reading. The
    // next start or resume begins polling again.
    if (m_state == State::Error || m_softPaused || (m_state == State::Paused && !hasSource())
        || (m_state == State::Stopped && !watchingDelivery)) {
        m_pollTimer.stop();
    } else {
        m_pollTimer.start();
    }
    stateChanged(m_state);
    publishOutputStatus();
}

void GStreamerPlaybackBackend::resetTimeline(std::int64_t positionMs, std::int64_t durationMs)
{
    const std::int64_t safePosition = std::max<std::int64_t>(0, positionMs);
    const std::int64_t safeDuration = std::max<std::int64_t>(0, durationMs);
    const bool positionUpdated = m_positionMs != safePosition;
    const bool durationUpdated = m_durationMs != safeDuration;
    m_positionMs = safePosition;
    m_durationMs = safeDuration;
    if (positionUpdated) {
        positionChanged(m_positionMs);
    }
    if (durationUpdated) {
        durationChanged(m_durationMs);
    }
}

std::string GStreamerPlaybackBackend::uriForUrl(const std::string &url) const
{
    return url;
}

void GStreamerPlaybackBackend::onGaplessTrackAdvanced()
{
    assertRuntimeEntry();
    // The prepared track has become the current one (no play() call fires for a
    // gapless advance), so re-point the read-ahead window at the new file.
    std::string uri;
    {
        std::scoped_lock locker(m_mutex);
        uri = m_currentUri;
    }
    if (!uri.empty()) {
        startReadAhead(uri);
    } else {
        stopReadAhead();
    }
}

namespace {
constexpr std::int64_t kMiB = 1024 * 1024;
} // namespace

void GStreamerPlaybackBackend::startReadAhead(const std::string &url)
{
    stopReadAhead();

    if (m_profile.readAheadMb <= 0) {
        return;
    }
    const auto pathOpt = muzaiten::native::localPathFromFileUrlFlexible(url);
    if (!pathOpt) {
        return;
    }

    const std::string &path = *pathOpt;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return; // best-effort: leave read-ahead off
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
        ::close(fd);
        return;
    }

    m_readAheadFd = fd;
    m_readAheadSize = static_cast<std::int64_t>(st.st_size);
    m_readAheadAdvised = 0;
    // Hint sequential access so the kernel widens its own read-ahead window;
    // then prime the head of the file immediately.
    ::posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    pumpReadAhead(0);
}

void GStreamerPlaybackBackend::pumpReadAhead(std::int64_t positionMs)
{
    if (m_readAheadFd < 0 || m_profile.readAheadMb <= 0 || m_readAheadSize <= 0) {
        return;
    }

    // Estimate the current byte offset from the playback ratio (approximate for
    // VBR, which is fine — this is only a cache hint).
    std::int64_t offset = 0;
    if (positionMs > 0 && m_durationMs > 0) {
        offset = m_readAheadSize * std::min<std::int64_t>(positionMs, m_durationMs) / m_durationMs;
    }

    const std::int64_t window = static_cast<std::int64_t>(m_profile.readAheadMb) * kMiB;
    // A large backward seek lands before the warmed region: rewind the watermark
    // so the new neighbourhood gets pulled in again.
    if (offset + window < m_readAheadAdvised) {
        m_readAheadAdvised = offset;
    }

    const std::int64_t desiredEnd = std::min(m_readAheadSize, offset + window);
    if (desiredEnd > m_readAheadAdvised) {
        ::posix_fadvise(m_readAheadFd, m_readAheadAdvised,
                        desiredEnd - m_readAheadAdvised, POSIX_FADV_WILLNEED);
        m_readAheadAdvised = desiredEnd;
    }
}

void GStreamerPlaybackBackend::stopReadAhead()
{
    if (m_readAheadFd >= 0) {
        ::close(m_readAheadFd);
        m_readAheadFd = -1;
    }
    m_readAheadSize = 0;
    m_readAheadAdvised = 0;
}

void GStreamerPlaybackBackend::warmFileHead(const std::string &url) const
{
    if (m_profile.readAheadMb <= 0) {
        return;
    }
    const auto pathOpt = muzaiten::native::localPathFromFileUrlFlexible(url);
    if (!pathOpt) {
        return;
    }
    const std::string &path = *pathOpt;
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return;
    }
    // Page cache is per-inode, so the warmed pages persist after we drop the fd.
    ::posix_fadvise(fd, 0, static_cast<std::int64_t>(m_profile.readAheadMb) * kMiB,
                    POSIX_FADV_WILLNEED);
    ::close(fd);
}
