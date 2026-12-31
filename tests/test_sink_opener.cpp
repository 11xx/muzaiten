#include "NativeTest.h"
#include "native/EventLoop.h"
#include "playback/GStreamerInit.h"
#include "playback/SinkOpener.h"

#include <gst/gst.h>

#include <condition_variable>
#include <mutex>

namespace {

// An audio device whose opening waits, or fails, as told.
struct Device {
    std::mutex mutex;
    std::condition_variable changed;
    bool awake = true;
    bool broken = false;
    int opened = 0;
    int closed = 0;
};
Device device;

struct SlowSink {
    GstElement parent;
};
struct SlowSinkClass {
    GstElementClass parent;
};
G_DEFINE_TYPE(SlowSink, slow_sink, GST_TYPE_ELEMENT)

GstStateChangeReturn changeState(GstElement *element, GstStateChange change)
{
    if (change == GST_STATE_CHANGE_NULL_TO_READY) {
        std::unique_lock lock(device.mutex);
        device.changed.wait(lock, [] { return device.awake; });
        if (device.broken) return GST_STATE_CHANGE_FAILURE;
        ++device.opened;
    }
    const auto result = GST_ELEMENT_CLASS(slow_sink_parent_class)->change_state(element, change);
    if (change == GST_STATE_CHANGE_READY_TO_NULL) {
        std::scoped_lock lock(device.mutex);
        ++device.closed;
        device.changed.notify_all();
    }
    return result;
}

void slow_sink_class_init(SlowSinkClass *type) { GST_ELEMENT_CLASS(type)->change_state = changeState; }
void slow_sink_init(SlowSink *) {}

GstElement *makeSink()
{
    GStreamerInit::ensureInitialized();
    return GST_ELEMENT(gst_object_ref_sink(g_object_new(slow_sink_get_type(), nullptr)));
}

void set(bool awake, bool broken = false)
{
    std::scoped_lock lock(device.mutex);
    device.awake = awake;
    device.broken = broken;
    device.changed.notify_all();
}

void drop(GstElement *sink)
{
    gst_element_set_state(sink, GST_STATE_NULL);
    gst_object_unref(sink);
}

} // namespace

class SinkOpenerTest final {
public:
    NT_SUITE(SinkOpenerTest)
        NT_CASE(slowDeviceReportsLater)
        NT_CASE(forgottenDeviceIsClosed)
        NT_CASE(brokenDeviceIsLeftToThePipeline)
    NT_END_SUITE()

private:
    void slowDeviceReportsLater()
    {
        muzaiten::native::EventLoop loop;
        GstElement *sink = makeSink();
        int ready = 0;
        bool goOn = false;
        SinkOpener *asked = nullptr;
        SinkOpener opener(loop, [&] {
            ++ready;
            goOn = asked->open(sink);
        });
        asked = &opener;
        const int before = device.opened;
        set(false);
        const bool first = opener.open(sink);
        const bool second = opener.open(sink);
        const bool pending = opener.pending();
        set(true);
        NT_VERIFY(!first);
        NT_VERIFY(!second);
        NT_VERIFY(pending);
        for (int i = 0; i < 100 && ready == 0; ++i) loop.runOnce(20);
        NT_COMPARE(ready, 1);
        NT_VERIFY(goOn);
        NT_VERIFY(!opener.pending());
        NT_COMPARE(device.opened, before + 1);
        // An open device needs nothing more.
        NT_VERIFY(opener.open(sink));
        NT_COMPARE(device.opened, before + 1);
        drop(sink);
    }

    void forgottenDeviceIsClosed()
    {
        muzaiten::native::EventLoop loop;
        GstElement *sink = makeSink();
        int ready = 0;
        SinkOpener opener(loop, [&] { ++ready; });
        const int before = device.closed;
        set(false);
        const bool now = opener.open(sink);
        opener.cancel();
        const bool pending = opener.pending();
        set(true);
        NT_VERIFY(!now);
        NT_VERIFY(!pending);
        {
            std::unique_lock lock(device.mutex);
            NT_VERIFY(device.changed.wait_for(lock, std::chrono::seconds(5), [&] { return device.closed > before; }));
        }
        for (int i = 0; i < 5; ++i) loop.runOnce(10);
        NT_COMPARE(ready, 0);
        drop(sink);
    }

    void brokenDeviceIsLeftToThePipeline()
    {
        muzaiten::native::EventLoop loop;
        GstElement *sink = makeSink();
        int ready = 0;
        bool goOn = false;
        SinkOpener *asked = nullptr;
        SinkOpener opener(loop, [&] {
            ++ready;
            goOn = asked->open(sink);
        });
        asked = &opener;
        set(false, true);
        const bool now = opener.open(sink);
        set(true, true);
        NT_VERIFY(!now);
        for (int i = 0; i < 100 && ready == 0; ++i) loop.runOnce(20);
        set(true);
        NT_COMPARE(ready, 1);
        // Not asked again, or a broken device would be tried for ever.
        NT_VERIFY(goOn);
        NT_COMPARE(GST_STATE(sink), GST_STATE_NULL);
        drop(sink);
    }
};

NT_MAIN(SinkOpenerTest)
