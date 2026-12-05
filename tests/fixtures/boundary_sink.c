#define _GNU_SOURCE
#include <dlfcn.h>
#include <gst/base/gstbasesink.h>
#include <gst/gst.h>
#include <stdio.h>

/* Capture only buffers fakesink renders, after clock synchronization. */
static void rendered(GstElement *sink, GstBuffer *buffer, GstPad *pad, gpointer prefix)
{
    (void)pad;
    GstMapInfo map;
    if (!gst_buffer_map(buffer, &map, GST_MAP_READ)) return;
    gchar *path = g_strdup_printf("%s.times", (char *)prefix);
    FILE *times = fopen(path, "a");
    if (times) {
        const GstSegment *segment = &GST_BASE_SINK(sink)->segment;
        const GstClockTime pts = GST_BUFFER_PTS(buffer);
        fprintf(times, "%" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %zu\n",
                gst_segment_to_running_time(segment, GST_FORMAT_TIME, pts),
                gst_segment_to_running_time(segment, GST_FORMAT_TIME, pts + GST_BUFFER_DURATION(buffer)),
                map.size);
        fclose(times);
    }
    g_free(path);
    path = g_strdup_printf("%s.pcm", (char *)prefix);
    FILE *pcm = fopen(path, "ab");
    if (pcm) {
        fwrite(map.data, 1, map.size, pcm);
        fclose(pcm);
    }
    g_free(path);
    gst_buffer_unmap(buffer, &map);
}

/* Hold source construction after playbin accepts the successor, before its first buffer. */
static void hold_claim(GstElement *playbin, GstElement *source, gpointer directory)
{
    (void)playbin;
    if (!GST_IS_URI_HANDLER(source)) return;
    gchar *uri = gst_uri_handler_get_uri(GST_URI_HANDLER(source));
    const gboolean successor = uri && g_str_has_prefix(uri, "appsrc://prepared-");
    g_free(uri);
    if (!successor) return;
    gchar *claimed = g_build_filename(directory, "claimed", NULL);
    gchar *release = g_build_filename(directory, "release", NULL);
    g_file_set_contents(claimed, "", 0, NULL);
    gint64 deadline = g_get_monotonic_time() + 6 * G_TIME_SPAN_SECOND;
    while (!g_file_test(release, G_FILE_TEST_EXISTS) && g_get_monotonic_time() < deadline)
        g_usleep(1000);
    g_free(claimed);
    g_free(release);
}

GstElement *gst_element_factory_make(const gchar *factory, const gchar *name)
{
    static gint sequence;
    GstElement *(*real)(const gchar *, const gchar *) = dlsym(RTLD_NEXT, "gst_element_factory_make");
    GstElement *element = real(factory, name);
    const char *dir = g_getenv("BOUNDARY_CAPTURE");
    if (dir && element && g_getenv("BOUNDARY_HOLD_CLAIM")
        && (g_str_equal(factory, "playbin3") || g_str_equal(factory, "playbin")))
        g_signal_connect(element, "source-setup", G_CALLBACK(hold_claim), (gpointer)dir);
    if (dir && element && g_str_equal(factory, "fakesink")) {
        gchar *prefix = g_strdup_printf("%s/sink-%d", dir, g_atomic_int_add(&sequence, 1));
        g_object_set_data_full(G_OBJECT(element), "boundary-capture", prefix, g_free);
        g_object_set(element, "signal-handoffs", TRUE, NULL);
        g_signal_connect(element, "handoff", G_CALLBACK(rendered), prefix);
    }
    return element;
}
