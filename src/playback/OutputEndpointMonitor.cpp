#include "playback/OutputEndpointMonitor.h"

#include "core/ThreadGuard.h"
#include "native/EventLoop.h"
#include "native/Utf8.h"
#include "playback/AudioDeviceControl.h"
#include "playback/GStreamerInit.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include <gst/gst.h>

namespace {

// The stable name a sink element accepts as its target: PulseAudio devices
// carry it as "internal-name", PipeWire devices as their node.name.
std::string endpointName(GstDevice *device)
{
    if (g_object_class_find_property(G_OBJECT_GET_CLASS(device), "internal-name") != nullptr) {
        gchar *name = nullptr;
        g_object_get(G_OBJECT(device), "internal-name", &name, nullptr);
        const std::string result = name != nullptr ? std::string(name) : std::string{};
        g_free(name);
        if (!result.empty()) {
            return result;
        }
    }
    std::string result;
    if (GstStructure *props = gst_device_get_properties(device)) {
        const char *node = gst_structure_get_string(props, "node.name");
        if (node != nullptr) {
            result = node;
        }
        gst_structure_free(props);
    }
    return result;
}

std::string endpointLabel(GstDevice *device)
{
    gchar *display = gst_device_get_display_name(device);
    const std::string label = display != nullptr ? std::string(display) : std::string{};
    g_free(display);
    return label;
}

// What a provider's bus handler needs: the monitor and the run it serves.
struct ProviderRun {
    OutputEndpointMonitor *monitor = nullptr;
    muzaiten::native::EventLoop *loop = nullptr;
    muzaiten::native::AliveToken alive;
    std::uint64_t run = 0;
};

GstDeviceProvider *makeProvider(std::string_view sinkFactory)
{
    const std::string provider = OutputEndpointMonitor::providerFor(sinkFactory);
    if (provider.empty()) {
        return nullptr;
    }
    GStreamerInit::ensureInitialized();
    return gst_device_provider_factory_get_by_name(provider.c_str());
}

} // namespace

OutputEndpointMonitor::OutputEndpointMonitor(muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
{
}

OutputEndpointMonitor::~OutputEndpointMonitor()
{
    m_alive.invalidate();
    stop();
}

std::string OutputEndpointMonitor::providerFor(std::string_view sinkFactory)
{
    if (sinkFactory == "pulsesink") {
        return "pulsedeviceprovider";
    }
    if (sinkFactory == "pipewiresink") {
        return "pipewiredeviceprovider";
    }
    return {};
}

std::vector<OutputEndpoint> OutputEndpointMonitor::probe(std::string_view sinkFactory)
{
    MUZAITEN_ASSERT_NOT_GUI("OutputEndpointMonitor::probe");
    std::vector<OutputEndpoint> result;
    GstDeviceProvider *provider = makeProvider(sinkFactory);
    if (provider == nullptr) {
        return result;
    }
    GList *devices = gst_device_provider_get_devices(provider);
    for (GList *item = devices; item != nullptr; item = item->next) {
        auto *device = GST_DEVICE(item->data);
        if (gst_device_has_classes(device, "Audio/Sink")) {
            const std::string name = endpointName(device);
            if (!name.empty()) {
                result.push_back({name, endpointLabel(device)});
            }
        }
    }
    g_list_free_full(devices, gst_object_unref);
    gst_object_unref(provider);
    return result;
}

bool OutputEndpointMonitor::start(std::string_view sinkFactory)
{
    stop();
    m_provider = makeProvider(sinkFactory);
    if (m_provider == nullptr) {
        return false;
    }

    // Device messages are posted from the provider's own thread; copy what is
    // needed there and apply it on this object's thread.
    GstBus *bus = gst_device_provider_get_bus(m_provider);
    const auto handler = +[](GstBus *, GstMessage *message, gpointer userData) -> GstBusSyncReply {
        const bool added = GST_MESSAGE_TYPE(message) == GST_MESSAGE_DEVICE_ADDED;
        const bool removed = GST_MESSAGE_TYPE(message) == GST_MESSAGE_DEVICE_REMOVED;
        if (added || removed) {
            GstDevice *device = nullptr;
            if (added) {
                gst_message_parse_device_added(message, &device);
            } else {
                gst_message_parse_device_removed(message, &device);
            }
            if (device != nullptr && gst_device_has_classes(device, "Audio/Sink")) {
                const std::string name = endpointName(device);
                const std::string label = endpointLabel(device);
                const auto *source = static_cast<const ProviderRun *>(userData);
                OutputEndpointMonitor *monitor = source->monitor;
                // Dropped if the monitor is gone or this run ended meanwhile.
                if (source->loop != nullptr) {
                    muzaiten::native::postGuarded(
                        *source->loop, source->alive,
                        [monitor, run = source->run, added, name, label]() {
                            if (run != monitor->m_run) {
                                return;
                            }
                            if (added) {
                                monitor->add(name, label);
                            } else {
                                monitor->remove(name);
                            }
                        });
                }
            }
            if (device != nullptr) {
                gst_object_unref(device);
            }
        }
        return GST_BUS_DROP;
    };
    gst_bus_set_sync_handler(bus, handler, new ProviderRun{this, m_loop, m_alive.token(), ++m_run},
                             [](gpointer data) { delete static_cast<ProviderRun *>(data); });
    gst_object_unref(bus);

    if (!gst_device_provider_start(m_provider)) {
        stop();
        return false;
    }
    GList *devices = gst_device_provider_get_devices(m_provider);
    for (GList *item = devices; item != nullptr; item = item->next) {
        auto *device = GST_DEVICE(item->data);
        if (gst_device_has_classes(device, "Audio/Sink")) {
            const std::string name = endpointName(device);
            if (!name.empty()) {
                m_endpoints[name] = endpointLabel(device);
            }
        }
    }
    g_list_free_full(devices, gst_object_unref);
    return true;
}

void OutputEndpointMonitor::stop()
{
    ++m_run;
    if (m_provider == nullptr) {
        return;
    }
    gst_device_provider_stop(m_provider);
    GstBus *bus = gst_device_provider_get_bus(m_provider);
    gst_bus_set_sync_handler(bus, nullptr, nullptr, nullptr);
    gst_object_unref(bus);
    gst_object_unref(m_provider);
    m_provider = nullptr;
    m_endpoints.clear();
}

std::vector<OutputEndpoint> OutputEndpointMonitor::endpoints() const
{
    std::vector<OutputEndpoint> result;
    result.reserve(m_endpoints.size());
    for (const auto &[k, v] : m_endpoints) {
        result.push_back({k, v});
    }
    std::sort(result.begin(), result.end(), [](const OutputEndpoint &a, const OutputEndpoint &b) {
        return muzaiten::native::caseFold(a.label) < muzaiten::native::caseFold(b.label);
    });
    return result;
}

void OutputEndpointMonitor::add(const std::string &name, const std::string &label)
{
    if (name.empty()) {
        return;
    }
    AudioDeviceControl::invalidateSnapshot();
    const bool known = m_endpoints.contains(name);
    m_endpoints[name] = label;
    if (!known) {
        endpointAdded(name);
    }
}

void OutputEndpointMonitor::remove(const std::string &name)
{
    if (m_endpoints.erase(name) > 0) {
        AudioDeviceControl::invalidateSnapshot();
        endpointRemoved(name);
    }
}
