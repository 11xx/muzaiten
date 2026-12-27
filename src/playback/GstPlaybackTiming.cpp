#include "playback/GstPlaybackTiming.h"
#include "core/PlaybackTiming.h"

#include <gst/base/gstbasesink.h>
#include <gst/gst.h>

#include <array>
#include <mutex>

struct GstPlaybackTiming::Observation {
    enum Stage { Headers, FirstBuffer, Preroll, Rendered };
    static constexpr std::array names{"source-headers", "source-first-buffer", "preroll", "first-audio-rendered"};

    const std::uint64_t attempt;
    GstElement *const pipeline;
    std::mutex mutex;
    std::array<bool, 4> finished{};
    bool closed = false;
    std::atomic<bool> watchSink{true};
    bool playingRequested = false;
    std::function<void(std::uint64_t)> rendered;

    Observation(std::uint64_t id, GstElement *graph, bool network, std::function<void(std::uint64_t)> onRendered)
        : attempt(id), pipeline(graph), finished{!network, !network, false, false}, rendered(std::move(onRendered)) {}

    void mark(Stage stage, bool ok = true, const char *reason = nullptr)
    {
        std::function<void(std::uint64_t)> onRendered;
        {
            const std::lock_guard lock(mutex);
            if (closed || finished[stage] || (stage == Rendered && !playingRequested)) return;
            finished[stage] = true;
            if (stage == Rendered) watchSink.store(false, std::memory_order_relaxed);
            PlaybackTiming::mark(attempt, names[stage], ok, reason);
            if (stage == Rendered && ok && rendered) onRendered = rendered;
        }
        if (onRendered) onRendered(attempt);
    }

    void close(const char *reason = nullptr)
    {
        const std::lock_guard lock(mutex);
        if (closed) return;
        closed = true;
        watchSink.store(false, std::memory_order_relaxed);
        bool marked = false;
        for (size_t i = 0; i < finished.size(); ++i) {
            if (!finished[i] && (i != Rendered || playingRequested)) {
                PlaybackTiming::mark(attempt, names[i], false, reason);
                marked = true;
                break;
            }
        }
        if (!marked && reason != nullptr && reason[0] != '\0') {
            PlaybackTiming::mark(attempt, "playback-error", false, reason);
        }
    }

    void customStage(const char *stage, bool ok, const char *reason = nullptr)
    {
        const std::lock_guard lock(mutex);
        if (closed) return;
        PlaybackTiming::mark(attempt, stage, ok, reason);
    }

    static constexpr auto buffers = GstPadProbeType(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST);

    static bool hasBytes(GstPadProbeInfo *info)
    {
        if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST)
            return gst_buffer_list_calculate_size(gst_pad_probe_info_get_buffer_list(info)) > 0;
        return gst_buffer_get_size(gst_pad_probe_info_get_buffer(info)) > 0;
    }

    using Ref = std::shared_ptr<Observation>;
    static void dropRef(gpointer data) { delete static_cast<Ref *>(data); }
    static void dropClosure(gpointer data, GClosure *) { dropRef(data); }

    static void message(GstBus *, GstMessage *msg, gpointer data)
    {
        const auto &obs = *static_cast<Ref *>(data);
        switch (GST_MESSAGE_TYPE(msg)) {
        case GST_MESSAGE_ELEMENT: {
            const auto *s = gst_message_get_structure(msg);
            if (s && gst_structure_has_name(s, "http-headers")) {
                guint status = 0;
                gst_structure_get_uint(s, "http-status-code", &status);
                const bool ok = status >= 200 && status < 300;
                obs->mark(Headers, ok, ok ? nullptr : "source_open_failed");
            }
            break;
        }
        case GST_MESSAGE_STATE_CHANGED:
            if (GST_MESSAGE_SRC(msg) == GST_OBJECT(obs->pipeline)) {
                GstState before, after;
                gst_message_parse_state_changed(msg, &before, &after, nullptr);
                if (before == GST_STATE_READY && after == GST_STATE_PAUSED) obs->mark(Preroll);
            }
            break;
        default:
            break;
        }
    }

    static void sourceSetup(GstElement *, GstElement *source, gpointer data)
    {
        auto *factory = gst_element_get_factory(source);
        if (!factory || g_strcmp0(GST_OBJECT_NAME(factory), "souphttpsrc") != 0) return;
        if (auto *pad = gst_element_get_static_pad(source, "src")) {
            gst_pad_add_probe(pad, buffers,
                +[](GstPad *, GstPadProbeInfo *info, gpointer ref) {
                    if (!hasBytes(info)) return GST_PAD_PROBE_OK;
                    const auto &obs = *static_cast<Ref *>(ref);
                    obs->mark(FirstBuffer);
                    return GST_PAD_PROBE_REMOVE;
                }, new Ref(*static_cast<Ref *>(data)), dropRef);
            gst_object_unref(pad);
        }
    }

    static GstPadProbeReturn sinkBuffer(GstPad *pad, GstPadProbeInfo *info, gpointer data)
    {
        const auto &obs = *static_cast<Ref *>(data);
        if (obs->watchSink.load(std::memory_order_relaxed) && hasBytes(info))
            afterRendered(pad, [obs] { obs->mark(Rendered); });
        return GST_PAD_PROBE_OK;
    }
};

static guint64 renderCount(GstElement *sink)
{
    GstStructure *stats = gst_base_sink_get_stats(GST_BASE_SINK(sink));
    guint64 rendered = 0;
    gst_structure_get_uint64(stats, "rendered", &rendered);
    gst_structure_free(stats);
    return rendered;
}

// A sink-pad buffer probe runs before preroll and clock synchronization.
// Its peer becomes idle after the push returns from the sink's render method.
void GstPlaybackTiming::afterRendered(GstPad *pad, std::function<void()> rendered)
{
    auto *target = GST_PAD(gst_object_ref(pad));
    while (target && GST_IS_GHOST_PAD(target)) {
        auto *child = gst_ghost_pad_get_target(GST_GHOST_PAD(target));
        gst_object_unref(target);
        target = child;
    }
    if (!target) return;
    auto *sink = gst_pad_get_parent_element(target);
    gst_object_unref(target);
    if (!sink) return;
    auto *peer = gst_pad_get_peer(pad);
    if (!peer || !GST_IS_BASE_SINK(sink)) {
        if (peer) gst_object_unref(peer);
        gst_object_unref(sink);
        return;
    }
    struct Push {
        std::function<void()> rendered;
        GstElement *sink;
        guint64 before;
        ~Push() { gst_object_unref(sink); }
    };
    auto *pending = new Push{std::move(rendered), sink, renderCount(sink)};
    gst_pad_add_probe(peer, GST_PAD_PROBE_TYPE_IDLE,
        +[](GstPad *, GstPadProbeInfo *, gpointer context) {
            const auto &push = *static_cast<Push *>(context);
            GST_OBJECT_LOCK(push.sink);
            // The sink can finish rendering the first buffer before its
            // PAUSED to PLAYING transition commits on the control thread.
            const bool playing = GST_STATE(push.sink) == GST_STATE_PLAYING
                || (GST_STATE(push.sink) == GST_STATE_PAUSED && GST_STATE_PENDING(push.sink) == GST_STATE_PLAYING);
            GST_OBJECT_UNLOCK(push.sink);
            if (playing && renderCount(push.sink) > push.before) push.rendered();
            return GST_PAD_PROBE_REMOVE;
        }, pending, +[](gpointer context) { delete static_cast<Push *>(context); });
    gst_object_unref(peer);
}

GstPlaybackTiming::GstPlaybackTiming(std::uint64_t attempt, GstElement *pipeline, GstElement *sink, bool network,
                                     std::function<void(std::uint64_t)> rendered)
    : m_observation(std::make_shared<Observation>(attempt, pipeline, network, std::move(rendered))),
      m_bus(gst_element_get_bus(pipeline))
{
    using O = Observation;
    gst_bus_enable_sync_message_emission(m_bus);
    m_message = g_signal_connect_data(m_bus, "sync-message", G_CALLBACK(O::message),
                                      new O::Ref(m_observation), O::dropClosure, GConnectFlags(0));
    if (network) {
        m_sourceSetup = g_signal_connect_data(pipeline, "source-setup", G_CALLBACK(O::sourceSetup),
                                              new O::Ref(m_observation), O::dropClosure, GConnectFlags(0));
    }
    m_sinkPad = sink ? gst_element_get_static_pad(sink, "sink") : nullptr;
    if (m_sinkPad)
        m_sinkProbe = gst_pad_add_probe(m_sinkPad, O::buffers, O::sinkBuffer,
                                        new O::Ref(m_observation), O::dropRef);
}

GstPlaybackTiming::~GstPlaybackTiming()
{
    m_observation->close();
    if (m_sinkPad) {
        gst_pad_remove_probe(m_sinkPad, m_sinkProbe);
        gst_object_unref(m_sinkPad);
    }
    if (m_sourceSetup) g_signal_handler_disconnect(m_observation->pipeline, m_sourceSetup);
    g_signal_handler_disconnect(m_bus, m_message);
    gst_bus_disable_sync_message_emission(m_bus);
    gst_object_unref(m_bus);
}

void GstPlaybackTiming::Handle::markSourceHeaders(bool ok, const char *reason) const
{
    if (m_observation) m_observation->mark(Observation::Headers, ok, reason);
}

void GstPlaybackTiming::Handle::markSourceFirstBuffer(bool ok) const
{
    if (m_observation) m_observation->mark(Observation::FirstBuffer, ok);
}

void GstPlaybackTiming::Handle::markStage(const char *stage, bool ok, const char *reason) const
{
    if (m_observation) m_observation->customStage(stage, ok, reason);
}

void GstPlaybackTiming::markSourceHeaders(bool ok, const char *reason)
{
    m_observation->mark(Observation::Headers, ok, reason);
}

void GstPlaybackTiming::markSourceFirstBuffer(bool ok)
{
    m_observation->mark(Observation::FirstBuffer, ok);
}

void GstPlaybackTiming::setPlayingRequested(bool playing)
{
    const std::lock_guard lock(m_observation->mutex);
    m_observation->playingRequested = playing;
}

void GstPlaybackTiming::markStage(const char *stage, bool ok, const char *reason)
{
    m_observation->customStage(stage, ok, reason);
}

void GstPlaybackTiming::close(const char *reason)
{
    m_observation->close(reason);
}
