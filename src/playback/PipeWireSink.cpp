#include "playback/PipeWireSink.h"

#include <gst/audio/audio.h>
#include <gst/base/gstbasesink.h>
#include <gst/gst.h>

namespace {

GstElementClass *g_elementParent = nullptr;
GstBaseSinkClass *g_baseParent = nullptr;

// The sink offers its pool in answer to an allocation query until it gets
// audio caps, and keeps the same pool for life.
GQuark poolQuark()
{
    static const GQuark quark = g_quark_from_static_string("muzaiten-stream-pool");
    return quark;
}

GstBufferPool *streamPool(gpointer sink)
{
    return static_cast<GstBufferPool *>(g_object_get_qdata(G_OBJECT(sink), poolQuark()));
}

void rememberPool(GstElement *sink)
{
    GstPad *pad = gst_element_get_static_pad(sink, "sink");
    GstCaps *caps = gst_caps_new_empty_simple("audio/x-raw");
    GstQuery *query = gst_query_new_allocation(caps, TRUE);
    GstBufferPool *pool = nullptr;
    if (gst_pad_query(pad, query) && gst_query_get_n_allocation_pools(query) > 0) {
        gst_query_parse_nth_allocation_pool(query, 0, &pool, nullptr, nullptr, nullptr);
    }
    if (pool != nullptr) g_object_set_qdata_full(G_OBJECT(sink), poolQuark(), pool, gst_object_unref);
    gst_query_unref(query);
    gst_caps_unref(caps);
    gst_object_unref(pad);
}

GQuark staleQuark()
{
    static const GQuark quark = g_quark_from_static_string("muzaiten-stream-pool-stale");
    return quark;
}

// Large enough for the longest block that decoders hand on at once. The sink
// splits what is longer.
guint blockSize(GstCaps *caps)
{
    constexpr guint frames = 8192;
    GstAudioInfo info;
    if (!gst_audio_info_from_caps(&info, caps) || GST_AUDIO_INFO_BPF(&info) <= 0) return frames * 8;
    return frames * static_cast<guint>(GST_AUDIO_INFO_BPF(&info));
}

// PipeWire's thread asks for the pool as soon as the stream has a format. It
// waits while the pool is inactive, and it holds the lock that connecting,
// pausing and closing the stream need. The sink itself activates the pool only
// when it renders, so the pool has to be ready before the stream connects.
void preparePool(GstElement *sink, GstCaps *caps)
{
    auto *pool = streamPool(sink);
    if (pool == nullptr) return;
    const bool stale = g_object_steal_qdata(G_OBJECT(sink), staleQuark()) != nullptr;
    if (!stale && gst_buffer_pool_is_active(pool)) return;
    // An active pool refuses another configuration.
    gst_buffer_pool_set_active(pool, FALSE);
    auto *config = gst_buffer_pool_get_config(pool);
    guint minimum = 0, maximum = 0;
    gst_buffer_pool_config_get_params(config, nullptr, nullptr, &minimum, &maximum);
    gst_buffer_pool_config_set_params(config, caps, blockSize(caps), minimum, maximum);
    gst_buffer_pool_set_config(pool, config);
    gst_buffer_pool_set_active(pool, TRUE);
    // A pool announces its activation a moment before it counts as active, so a
    // thread that waits can miss it. The end of a flush does not wake it, the
    // start does.
    gst_buffer_pool_set_flushing(pool, TRUE);
    gst_buffer_pool_set_flushing(pool, FALSE);
}

GQuark formatQuark()
{
    static const GQuark quark = g_quark_from_static_string("muzaiten-stream-format");
    return quark;
}

void rememberFormat(gpointer sink, GstCaps *caps)
{
    // Unreferenced outside the lock.
    GST_OBJECT_LOCK(sink);
    auto *before = static_cast<GstCaps *>(g_object_steal_qdata(G_OBJECT(sink), formatQuark()));
    if (caps != nullptr) {
        g_object_set_qdata_full(G_OBJECT(sink), formatQuark(), gst_caps_ref(caps),
                                [](gpointer value) { gst_caps_unref(GST_CAPS(value)); });
    }
    GST_OBJECT_UNLOCK(sink);
    if (before != nullptr) gst_caps_unref(before);
}

gboolean setCaps(GstBaseSink *sink, GstCaps *caps)
{
    preparePool(GST_ELEMENT(sink), caps);
    const gboolean set = g_baseParent->set_caps(sink, caps);
    if (set) rememberFormat(sink, caps);
    return set;
}

// The plain sink tells PipeWire the format only when its stream connects, and
// plays samples of any later format as if they had the first one. So an open
// stream takes its own format only, and the elements before it convert.
GstCaps *getCaps(GstBaseSink *sink, GstCaps *filter)
{
    GST_OBJECT_LOCK(sink);
    auto *open = static_cast<GstCaps *>(g_object_get_qdata(G_OBJECT(sink), formatQuark()));
    if (open != nullptr) gst_caps_ref(open);
    GST_OBJECT_UNLOCK(sink);
    if (open == nullptr) return g_baseParent->get_caps != nullptr ? g_baseParent->get_caps(sink, filter) : nullptr;
    if (filter == nullptr) return open;
    GstCaps *common = gst_caps_intersect_full(filter, open, GST_CAPS_INTERSECT_FIRST);
    gst_caps_unref(open);
    return common;
}

GstStateChangeReturn changeState(GstElement *sink, GstStateChange transition)
{
    auto *pool = streamPool(sink);
    // The pool still has the format of the song before. It stays active until the
    // next format, as the stream can be connected from before.
    if (pool != nullptr && transition == GST_STATE_CHANGE_READY_TO_PAUSED)
        g_object_set_qdata(G_OBJECT(sink), staleQuark(), GINT_TO_POINTER(1));
    const auto result = g_elementParent->change_state(sink, transition);
    if (transition == GST_STATE_CHANGE_READY_TO_NULL) rememberFormat(sink, nullptr);
    if (pool != nullptr) {
        // The stream stays connected until NULL and can still be linked here.
        // Flushing marks the end as wanted: without it the sink reports the
        // removal of its buffers as an error.
        if (transition == GST_STATE_CHANGE_PAUSED_TO_READY && gst_buffer_pool_set_active(pool, TRUE)) {
            gst_buffer_pool_set_flushing(pool, TRUE);
        }
        if (transition == GST_STATE_CHANGE_READY_TO_NULL) gst_buffer_pool_set_active(pool, FALSE);
    }
    return result;
}

void initClass(gpointer klass, gpointer)
{
    g_elementParent = GST_ELEMENT_CLASS(g_type_class_peek_parent(klass));
    g_baseParent = GST_BASE_SINK_CLASS(g_type_class_peek_parent(klass));
    GST_ELEMENT_CLASS(klass)->change_state = changeState;
    GST_BASE_SINK_CLASS(klass)->set_caps = setCaps;
    GST_BASE_SINK_CLASS(klass)->get_caps = getCaps;
}

GType derivedType(GType parent)
{
    static const GType type = [parent] {
        GTypeQuery size;
        g_type_query(parent, &size);
        return g_type_register_static_simple(parent, "MuzaitenPipeWireSink", size.class_size, initClass,
                                             size.instance_size, nullptr, static_cast<GTypeFlags>(0));
    }();
    return type;
}

} // namespace

GstElement *makePipeWireSink()
{
    // A plain sink loads the plugin and ties the type to its factory.
    GstElement *plain = gst_element_factory_make("pipewiresink", nullptr);
    if (plain == nullptr || !GST_IS_BASE_SINK(plain)) return plain;
    const GType parent = G_OBJECT_TYPE(plain);
    gst_object_unref(gst_object_ref_sink(plain));
    auto *sink = GST_ELEMENT(g_object_new(derivedType(parent), nullptr));
    rememberPool(sink);
    return sink;
}
