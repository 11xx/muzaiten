#include "playback/PipeWireSink.h"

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

GstFlowReturn preroll(GstBaseSink *sink, GstBuffer *buffer)
{
    if (auto *pool = streamPool(sink); pool != nullptr && !gst_buffer_pool_is_active(pool)) {
        // The sink completes the configuration in the same way before it renders.
        auto *config = gst_buffer_pool_get_config(pool);
        GstCaps *caps = nullptr;
        guint size = 0, minimum = 0, maximum = 0;
        gst_buffer_pool_config_get_params(config, &caps, &size, &minimum, &maximum);
        if (size == 0) size = static_cast<guint>(gst_buffer_get_size(buffer));
        gst_buffer_pool_config_set_params(config, caps, size, minimum, maximum);
        gst_buffer_pool_set_config(pool, config);
        gst_buffer_pool_set_active(pool, TRUE);
    }
    return g_baseParent->preroll != nullptr ? g_baseParent->preroll(sink, buffer) : GST_FLOW_OK;
}

GstStateChangeReturn changeState(GstElement *sink, GstStateChange transition)
{
    auto *pool = streamPool(sink);
    // The next caps configure the pool, which must be inactive for that.
    if (pool != nullptr && transition == GST_STATE_CHANGE_READY_TO_PAUSED) gst_buffer_pool_set_active(pool, FALSE);
    const auto result = g_elementParent->change_state(sink, transition);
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
    GST_BASE_SINK_CLASS(klass)->preroll = preroll;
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
