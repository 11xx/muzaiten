#include "NativeTest.h"
#include "NativeTestSupport.h"
#include "core/Version.h"
#include "mpris/MprisService.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/ScopeGuard.h"

#include <systemd/sd-bus.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr auto kPath = "/org/mpris/MediaPlayer2";
constexpr auto kRootIface = "org.mpris.MediaPlayer2";
constexpr auto kPlayerIface = "org.mpris.MediaPlayer2.Player";
constexpr auto kMuzaitenIface = "org.muzaiten.Player";
constexpr auto kPropsIface = "org.freedesktop.DBus.Properties";

// Runs a blocking sd-bus client operation on a helper thread while pumping the
// native EventLoop on the main thread so MprisService's SdBusLoopDriver
// services the incoming D-Bus message cleanly.
template <class Fn>
auto callWhilePumping(Fn &&fn)
{
    auto &loop = muzaiten::native::EventLoop::requireCurrent();
    using Result = std::invoke_result_t<Fn>;
    std::atomic<bool> done{false};
    if constexpr (std::is_void_v<Result>) {
        std::thread worker([&] {
            fn();
            done.store(true, std::memory_order_release);
            loop.wakeup();
        });
        while (!done.load(std::memory_order_acquire)) {
            loop.runOnce(5);
        }
        worker.join();
    } else {
        Result result{};
        std::thread worker([&] {
            result = fn();
            done.store(true, std::memory_order_release);
            loop.wakeup();
        });
        while (!done.load(std::memory_order_acquire)) {
            loop.runOnce(5);
        }
        worker.join();
        return result;
    }
}

struct ScopedBus {
    sd_bus *bus = nullptr;
    ~ScopedBus()
    {
        if (bus != nullptr) {
            sd_bus_flush_close_unref(bus);
        }
    }
};

struct ScopedMessage {
    sd_bus_message *msg = nullptr;
    ~ScopedMessage()
    {
        if (msg != nullptr) {
            sd_bus_message_unref(msg);
        }
    }
};

struct ScopedError {
    sd_bus_error err = SD_BUS_ERROR_NULL;
    ~ScopedError() { sd_bus_error_free(&err); }
};

bool getBoolProp(sd_bus *bus, const char *service, const char *iface, const char *prop, bool &out)
{
    return callWhilePumping([&] {
        int val = 0;
        ScopedError err;
        const int r = sd_bus_get_property_trivial(bus, service, kPath, iface, prop, &err.err, 'b', &val);
        if (r < 0) return false;
        out = (val != 0);
        return true;
    });
}

bool getDoubleProp(sd_bus *bus, const char *service, const char *iface, const char *prop, double &out)
{
    return callWhilePumping([&] {
        double val = 0.0;
        ScopedError err;
        const int r = sd_bus_get_property_trivial(bus, service, kPath, iface, prop, &err.err, 'd', &val);
        if (r < 0) return false;
        out = val;
        return true;
    });
}

bool getInt64Prop(sd_bus *bus, const char *service, const char *iface, const char *prop, int64_t &out)
{
    return callWhilePumping([&] {
        int64_t val = 0;
        ScopedError err;
        const int r = sd_bus_get_property_trivial(bus, service, kPath, iface, prop, &err.err, 'x', &val);
        if (r < 0) return false;
        out = val;
        return true;
    });
}

bool getStringProp(sd_bus *bus, const char *service, const char *iface, const char *prop, std::string &out)
{
    return callWhilePumping([&] {
        char *val = nullptr;
        ScopedError err;
        const int r = sd_bus_get_property_string(bus, service, kPath, iface, prop, &err.err, &val);
        if (r < 0) return false;
        out = val != nullptr ? std::string(val) : std::string{};
        std::free(val);
        return true;
    });
}

bool getStrvProp(sd_bus *bus, const char *service, const char *iface, const char *prop,
    std::vector<std::string> &out)
{
    return callWhilePumping([&] {
        char **vals = nullptr;
        ScopedError err;
        const int r = sd_bus_get_property_strv(bus, service, kPath, iface, prop, &err.err, &vals);
        if (r < 0) return false;
        out.clear();
        if (vals != nullptr) {
            for (char **p = vals; *p != nullptr; ++p) {
                out.emplace_back(*p);
                std::free(*p);
            }
            std::free(vals);
        }
        return true;
    });
}

} // namespace

class MprisServiceTest final {
public:
    NT_SUITE(MprisServiceTest)
        NT_CASE(fileNameInAnotherEncodingIsShown)
        NT_CASE(missingSessionBusFailsGracefully)
        NT_CASE(shuffleOnKeepsTheChosenKind)
        NT_CASE(fullMpris2ContractOverSdBus)
        NT_CASE(seekedFollowsEveryJump)
    NT_END_SUITE()

    void fileNameInAnotherEncodingIsShown()
    {
        // An untagged file with a Latin-1 name shows its file name as the title.
        MprisService service(true);
        NT_VERIFY(service.isRegistered());
        Track song;
        song.path = "/music/caf\xe9.flac";
        song.filename = "caf\xe9.flac";
        song.durationMs = 1000;
        ScopedBus client;
        NT_COMPARE(sd_bus_open_user(&client.bus), 0);
        const std::string name = service.serviceName();
        int changed = 0;
        sd_bus_slot *slot = nullptr;
        const auto release = muzaiten::native::makeScopeGuard([&] { sd_bus_slot_unref(slot); });
        NT_VERIFY(sd_bus_match_signal(
                      client.bus, &slot, name.c_str(), kPath, kPropsIface, "PropertiesChanged",
                      [](sd_bus_message *m, void *userdata, sd_bus_error *) -> int {
                          const char *iface = nullptr;
                          if (sd_bus_message_read(m, "s", &iface) >= 0 && std::string_view(iface) == kPlayerIface)
                              ++*static_cast<int *>(userdata);
                          return 0;
                      },
                      &changed) >= 0);
        service.setTrack(song);
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        for (int i = 0; i < 20; ++i) {
            loop.runOnce(5);
            while (sd_bus_process(client.bus, nullptr) > 0) {}
        }
        NT_COMPARE(changed, 1);

        std::string title;
        NT_VERIFY(callWhilePumping([&] {
            ScopedMessage reply;
            ScopedError err;
            if (sd_bus_get_property(client.bus, name.c_str(), kPath, kPlayerIface, "Metadata",
                                    &err.err, &reply.msg, "a{sv}") < 0) return false;
            if (sd_bus_message_enter_container(reply.msg, 'a', "{sv}") < 0) return false;
            while (sd_bus_message_enter_container(reply.msg, 'e', "sv") > 0) {
                const char *key = nullptr;
                if (sd_bus_message_read(reply.msg, "s", &key) < 0) return false;
                const char *value = nullptr;
                if (std::string_view(key) == "xesam:title") {
                    if (sd_bus_message_read(reply.msg, "v", "s", &value) < 0) return false;
                    title = value;
                } else {
                    sd_bus_message_skip(reply.msg, "v");
                }
                sd_bus_message_exit_container(reply.msg);
            }
            return true;
        }));
        NT_COMPARE(title, std::string("caf\xef\xbf\xbd.flac"));

        std::string json;
        NT_VERIFY(getStringProp(client.bus, name.c_str(), kMuzaitenIface, "CurrentTrackJson", json));
        NT_VERIFY(muzaiten::native::parseJson(json).has_value());
    }

    void missingSessionBusFailsGracefully()
    {
        nt::ScopedEnv busEnv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/muzaiten-mpris-test-bus");

        MprisService service(true);
        NT_VERIFY(!service.isRegistered());
        service.setPlaybackState(PlaybackBackend::State::Playing);
        service.unregisterService();
        NT_VERIFY(!service.isRegistered());
    }

    void seekedFollowsEveryJump()
    {
        MprisService service(true);
        NT_VERIFY(service.isRegistered());
        ScopedBus client;
        NT_COMPARE(sd_bus_open_user(&client.bus), 0);
        const std::string name = service.serviceName();
        std::vector<int64_t> seeked;
        sd_bus_slot *slot = nullptr;
        const auto release = muzaiten::native::makeScopeGuard([&] { sd_bus_slot_unref(slot); });
        NT_VERIFY(sd_bus_match_signal(
                      client.bus, &slot, name.c_str(), kPath, kPlayerIface, "Seeked",
                      [](sd_bus_message *m, void *userdata, sd_bus_error *) -> int {
                          int64_t position = 0;
                          if (sd_bus_message_read(m, "x", &position) >= 0)
                              static_cast<std::vector<int64_t> *>(userdata)->push_back(position);
                          return 0;
                      },
                      &seeked) >= 0);
        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        const auto take = [&] {
            for (int i = 0; i < 20; ++i) {
                loop.runOnce(5);
                while (sd_bus_process(client.bus, nullptr) > 0) {}
            }
            return std::exchange(seeked, {});
        };
        const std::vector<int64_t> none;
        const auto track = [](const std::string &occurrence) {
            Track song;
            song.path = "/music/song.flac";
            song.queueOccurrenceId = occurrence;
            song.durationMs = 200000;
            return song;
        };

        service.setTrack(track("first"));
        service.setPositionMs(0);
        service.setPlaybackState(PlaybackBackend::State::Playing);
        service.setPositionMs(100);
        service.setPositionMs(300);
        NT_COMPARE(take(), none);

        // A seek inside the application, forward, backward and while paused.
        service.setPositionMs(60000);
        NT_COMPARE(take(), std::vector<int64_t>{60000000});
        service.setPositionMs(60100);
        NT_COMPARE(take(), none);
        service.setPositionMs(20000);
        NT_COMPARE(take(), std::vector<int64_t>{20000000});
        service.setPlaybackState(PlaybackBackend::State::Paused);
        service.setPositionMs(30000);
        NT_COMPARE(take(), std::vector<int64_t>{30000000});

        // Repeat one starts the same track over. A new track needs no signal.
        service.setPlaybackState(PlaybackBackend::State::Playing);
        service.setTrack(track("first"));
        service.setPositionMs(0);
        NT_COMPARE(take(), std::vector<int64_t>{0});
        service.setPositionMs(50000);
        NT_COMPARE(take(), std::vector<int64_t>{50000000});
        service.setTrack(track("second"));
        service.setPositionMs(0);
        NT_COMPARE(take(), none);

        // The position stands still while the buffer fills.
        service.setPositionMs(10000);
        NT_COMPARE(take(), std::vector<int64_t>{10000000});
        service.setPlaybackState(PlaybackBackend::State::Buffering);
        NT_WAIT(1200);
        service.setPositionMs(10000);
        NT_COMPARE(take(), none);
        service.setPlaybackState(PlaybackBackend::State::Playing);
        service.setPositionMs(10000);
        NT_COMPARE(take(), std::vector<int64_t>{10000000});

        // A client seeks to the end, and the player moves on.
        const auto connection = service.seekRequested.connect([&](std::int64_t) {
            service.setTrack(track("third"));
            service.setPositionMs(0);
        });
        const std::string current = service.currentTrackObjectPath();
        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, name.c_str(), kPath, kPlayerIface, "SetPosition",
                                      &err.err, nullptr, "ox", current.c_str(), int64_t{200000000}) >= 0;
        }));
        NT_COMPARE(take(), none);
    }

    void fullMpris2ContractOverSdBus()
    {
        MprisService service(true);
        NT_VERIFY2(service.isRegistered(), "Requires a running session bus (dbus-run-session)");
        NT_COMPARE(service.serviceName(), std::string("org.mpris.MediaPlayer2.muzaiten"));

        // Second instance falls back to .instance<pid>.
        {
            MprisService second(true);
            NT_VERIFY(second.isRegistered());
            NT_COMPARE(second.serviceName(),
                "org.mpris.MediaPlayer2.muzaiten.instance" + std::to_string(static_cast<long long>(::getpid())));
        }

        ScopedBus client;
        NT_COMPARE(sd_bus_open_user(&client.bus), 0);
        const std::string svcName = service.serviceName();

        // Watch PropertiesChanged and Seeked signals on the client bus.
        struct SignalCapture {
            std::vector<std::string> changedInterfaces;
            std::vector<std::string> changedProps;
            std::vector<int64_t> seekedPositions;
        } capture;

        sd_bus_slot *propsSlot = nullptr;
        sd_bus_slot *seekedSlot = nullptr;
        const auto releaseSlots = muzaiten::native::makeScopeGuard([&] {
            sd_bus_slot_unref(propsSlot);
            sd_bus_slot_unref(seekedSlot);
        });
        NT_VERIFY(sd_bus_match_signal(
                      client.bus, &propsSlot, svcName.c_str(), kPath, kPropsIface, "PropertiesChanged",
                      [](sd_bus_message *m, void *userdata, sd_bus_error *) -> int {
                          auto *cap = static_cast<SignalCapture *>(userdata);
                          const char *iface = nullptr;
                          if (sd_bus_message_read(m, "s", &iface) < 0) return 0;
                          cap->changedInterfaces.emplace_back(iface != nullptr ? iface : "");
                          if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
                              while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                                  const char *key = nullptr;
                                  if (sd_bus_message_read(m, "s", &key) >= 0 && key != nullptr) {
                                      cap->changedProps.emplace_back(key);
                                  }
                                  sd_bus_message_skip(m, "v");
                                  sd_bus_message_exit_container(m);
                              }
                              sd_bus_message_exit_container(m);
                          }
                          return 0;
                      },
                      &capture) >= 0);
        NT_VERIFY(sd_bus_match_signal(
                      client.bus, &seekedSlot, svcName.c_str(), kPath, kPlayerIface, "Seeked",
                      [](sd_bus_message *m, void *userdata, sd_bus_error *) -> int {
                          auto *cap = static_cast<SignalCapture *>(userdata);
                          int64_t pos = 0;
                          if (sd_bus_message_read(m, "x", &pos) >= 0) {
                              cap->seekedPositions.push_back(pos);
                          }
                          return 0;
                      },
                      &capture) >= 0);

        auto &loop = muzaiten::native::EventLoop::requireCurrent();
        auto drainClientSignals = [&] {
            for (int i = 0; i < 20; ++i) {
                loop.runOnce(5);
                while (sd_bus_process(client.bus, nullptr) > 0) {}
            }
        };

        // 1. org.mpris.MediaPlayer2 properties & methods.
        bool bval = false;
        std::string sval;
        std::vector<std::string> slval;
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kRootIface, "CanQuit", bval));
        NT_COMPARE(bval, false);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kRootIface, "CanRaise", bval));
        NT_COMPARE(bval, true);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kRootIface, "HasTrackList", bval));
        NT_COMPARE(bval, false);
        NT_VERIFY(getStringProp(client.bus, svcName.c_str(), kRootIface, "Identity", sval));
        NT_COMPARE(sval, std::string(MUZAITEN_APP_NAME));
        NT_VERIFY(getStringProp(client.bus, svcName.c_str(), kRootIface, "DesktopEntry", sval));
        NT_COMPARE(sval, std::string(MUZAITEN_APP_ID));
        NT_VERIFY(getStrvProp(client.bus, svcName.c_str(), kRootIface, "SupportedUriSchemes", slval));
        NT_COMPARE(slval, (std::vector<std::string>{"file"}));
        NT_VERIFY(getStrvProp(client.bus, svcName.c_str(), kRootIface, "SupportedMimeTypes", slval));
        NT_VERIFY(slval.empty());

        nt::SignalSpy raiseSpy(service.raiseRequested);
        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.c_str(), kPath, kRootIface, "Raise", &err.err, nullptr, "") >= 0;
        }));
        NT_COMPARE(raiseSpy.count(), 1);
        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.c_str(), kPath, kRootIface, "Quit", &err.err, nullptr, "") >= 0;
        }));

        // 2. Populate track, playback state, capabilities, volume, repeat, shuffle, artwork.
        Track track;
        track.path = "/music/artist/album/03-song.flac";
        track.title = "Test Song";
        track.artistName = "Test Artist";
        track.albumArtistName = "Test Album Artist";
        track.albumTitle = "Test Album";
        track.trackNumber = 3;
        track.date = "2026";
        track.durationMs = 120000;
        track.effectiveRating0To100 = 80;
        service.setTrack(track);
        service.setPlaybackState(PlaybackBackend::State::Playing);
        service.setPositionMs(10000);
        service.setVolume(0.75);
        service.setQueueCapabilities(true, true, true);
        service.setRepeatMode(RepeatMode::All);
        service.setShuffleMode(ShuffleMode::Queue);
        service.setArtworkUrl("file:///tmp/cover.jpg");
        drainClientSignals();

        NT_VERIFY(!capture.changedInterfaces.empty());
        NT_VERIFY(std::ranges::find(capture.changedProps, std::string_view("Metadata")) != capture.changedProps.end());
        NT_VERIFY(std::ranges::find(capture.changedProps, std::string_view("PlaybackStatus")) != capture.changedProps.end());
        NT_VERIFY(std::ranges::find(capture.changedProps, std::string_view("Volume")) != capture.changedProps.end());
        NT_VERIFY(std::ranges::find(capture.changedProps, std::string_view("LoopStatus")) != capture.changedProps.end());
        NT_VERIFY(std::ranges::find(capture.changedProps, std::string_view("Shuffle")) != capture.changedProps.end());
        NT_VERIFY(std::ranges::find(capture.changedProps, std::string_view("CurrentTrackJson")) != capture.changedProps.end());

        // Verify Player properties over D-Bus.
        double dval = 0.0;
        int64_t xval = 0;
        NT_VERIFY(getStringProp(client.bus, svcName.c_str(), kPlayerIface, "PlaybackStatus", sval));
        NT_COMPARE(sval, std::string("Playing"));
        NT_VERIFY(getStringProp(client.bus, svcName.c_str(), kPlayerIface, "LoopStatus", sval));
        NT_COMPARE(sval, std::string("Playlist"));
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "Shuffle", bval));
        NT_COMPARE(bval, true);
        NT_VERIFY(getDoubleProp(client.bus, svcName.c_str(), kPlayerIface, "Volume", dval));
        NT_VERIFY(nt::fuzzyCompare(dval, 0.75));
        NT_VERIFY(getInt64Prop(client.bus, svcName.c_str(), kPlayerIface, "Position", xval));
        NT_COMPARE(xval, int64_t{10000000});
        NT_VERIFY(getDoubleProp(client.bus, svcName.c_str(), kPlayerIface, "Rate", dval));
        NT_COMPARE(dval, 1.0);
        NT_VERIFY(getDoubleProp(client.bus, svcName.c_str(), kPlayerIface, "MinimumRate", dval));
        NT_COMPARE(dval, 1.0);
        NT_VERIFY(getDoubleProp(client.bus, svcName.c_str(), kPlayerIface, "MaximumRate", dval));
        NT_COMPARE(dval, 1.0);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "CanGoNext", bval));
        NT_COMPARE(bval, true);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "CanGoPrevious", bval));
        NT_COMPARE(bval, true);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "CanPlay", bval));
        NT_COMPARE(bval, true);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "CanPause", bval));
        NT_COMPARE(bval, true);
        // The flag covers PlayPause, too, so it stays true while the song is paused.
        service.setPlaybackState(PlaybackBackend::State::Paused);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "CanPause", bval));
        NT_COMPARE(bval, true);
        service.setPlaybackState(PlaybackBackend::State::Playing);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "CanSeek", bval));
        NT_COMPARE(bval, true);
        NT_VERIFY(getBoolProp(client.bus, svcName.c_str(), kPlayerIface, "CanControl", bval));
        NT_COMPARE(bval, true);

        // 3. Verify Metadata D-Bus wire types (especially mpris:trackid == 'o').
        bool sawTrackIdObjPath = false;
        int64_t metaLength = 0;
        std::string metaTitle;
        std::string metaArtUrl;
        std::vector<std::string> metaArtists;
        int32_t metaTrackNumber = 0;
        double metaRating = -1.0;
        NT_VERIFY(callWhilePumping([&] {
            ScopedMessage reply;
            ScopedError err;
            if (sd_bus_get_property(client.bus, svcName.c_str(), kPath, kPlayerIface, "Metadata",
                                    &err.err, &reply.msg, "a{sv}") < 0) {
                return false;
            }
            if (sd_bus_message_enter_container(reply.msg, 'a', "{sv}") < 0) return false;
            while (sd_bus_message_enter_container(reply.msg, 'e', "sv") > 0) {
                const char *key = nullptr;
                if (sd_bus_message_read(reply.msg, "s", &key) < 0 || key == nullptr) return false;
                const std::string k(key);
                if (k == "mpris:trackid") {
                    const char *objPath = nullptr;
                    if (sd_bus_message_read(reply.msg, "v", "o", &objPath) < 0) return false;
                    sawTrackIdObjPath = (objPath != nullptr && std::string(objPath) == service.currentTrackObjectPath());
                } else if (k == "mpris:length") {
                    if (sd_bus_message_read(reply.msg, "v", "x", &metaLength) < 0) return false;
                } else if (k == "xesam:title") {
                    const char *s = nullptr;
                    if (sd_bus_message_read(reply.msg, "v", "s", &s) < 0) return false;
                    metaTitle = s != nullptr ? std::string(s) : std::string{};
                } else if (k == "mpris:artUrl") {
                    const char *s = nullptr;
                    if (sd_bus_message_read(reply.msg, "v", "s", &s) < 0) return false;
                    metaArtUrl = s != nullptr ? std::string(s) : std::string{};
                } else if (k == "xesam:artist") {
                    if (sd_bus_message_enter_container(reply.msg, 'v', "as") < 0) return false;
                    if (sd_bus_message_enter_container(reply.msg, 'a', "s") < 0) return false;
                    const char *a = nullptr;
                    while (sd_bus_message_read_basic(reply.msg, 's', &a) > 0) {
                        if (a != nullptr) {
                            metaArtists.emplace_back(a);
                        }
                    }
                    sd_bus_message_exit_container(reply.msg);
                    sd_bus_message_exit_container(reply.msg);
                } else if (k == "xesam:trackNumber") {
                    if (sd_bus_message_read(reply.msg, "v", "i", &metaTrackNumber) < 0) return false;
                } else if (k == "xesam:userRating") {
                    if (sd_bus_message_read(reply.msg, "v", "d", &metaRating) < 0) return false;
                } else {
                    sd_bus_message_skip(reply.msg, "v");
                }
                sd_bus_message_exit_container(reply.msg);
            }
            sd_bus_message_exit_container(reply.msg);
            return true;
        }));
        NT_VERIFY(sawTrackIdObjPath);
        NT_COMPARE(metaLength, int64_t{120000000});
        NT_COMPARE(metaTitle, std::string("Test Song"));
        NT_COMPARE(metaArtUrl, std::string("file:///tmp/cover.jpg"));
        NT_COMPARE(metaArtists, (std::vector<std::string>{"Test Artist"}));
        NT_COMPARE(metaTrackNumber, 3);
        NT_VERIFY(nt::fuzzyCompare(metaRating, 0.8));

        // 4. Writable properties.
        nt::SignalSpy repeatSpy(service.repeatModeRequested);
        nt::SignalSpy shuffleSpy(service.shuffleModeRequested);
        nt::SignalSpy volumeSpy(service.volumeRequested);

        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_set_property(client.bus, svcName.c_str(), kPath, kPlayerIface, "LoopStatus",
                                       &err.err, "s", "Track") >= 0;
        }));
        NT_COMPARE(repeatSpy.count(), 1);
        NT_COMPARE(repeatSpy.arg(0), RepeatMode::One);

        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_set_property(client.bus, svcName.c_str(), kPath, kPlayerIface, "Shuffle",
                                       &err.err, "b", 0) >= 0;
        }));
        NT_COMPARE(shuffleSpy.count(), 1);
        NT_COMPARE(shuffleSpy.arg(0), ShuffleMode::Off);

        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_set_property(client.bus, svcName.c_str(), kPath, kPlayerIface, "Volume",
                                       &err.err, "d", 1.5) >= 0;
        }));
        NT_COMPARE(volumeSpy.count(), 1);
        NT_COMPARE(volumeSpy.arg(0), 1.0);

        // 5. Transport methods, Seek, SetPosition, and Seeked signal.
        // The position set above was a jump of its own.
        drainClientSignals();
        capture.seekedPositions.clear();
        nt::SignalSpy nextSpy(service.nextRequested);
        nt::SignalSpy prevSpy(service.previousRequested);
        nt::SignalSpy pauseSpy(service.pauseRequested);
        nt::SignalSpy playPauseSpy(service.playPauseRequested);
        nt::SignalSpy stopSpy(service.stopRequested);
        nt::SignalSpy playSpy(service.playRequested);
        nt::SignalSpy relSeekSpy(service.relativeSeekRequested);
        nt::SignalSpy seekSpy(service.seekRequested);

        for (const char *method : {"Next", "Previous", "Pause", "PlayPause", "Stop", "Play"}) {
            NT_VERIFY(callWhilePumping([&] {
                ScopedError err;
                return sd_bus_call_method(client.bus, svcName.c_str(), kPath, kPlayerIface, method,
                                          &err.err, nullptr, "") >= 0;
            }));
        }
        NT_COMPARE(nextSpy.count(), 1);
        NT_COMPARE(prevSpy.count(), 1);
        NT_COMPARE(pauseSpy.count(), 1);
        NT_COMPARE(playPauseSpy.count(), 1);
        NT_COMPARE(stopSpy.count(), 1);
        NT_COMPARE(playSpy.count(), 1);

        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.c_str(), kPath, kPlayerIface, "OpenUri",
                                      &err.err, nullptr, "s", "file:///tmp/ignored.flac") >= 0;
        }));

        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.c_str(), kPath, kPlayerIface, "Seek",
                                      &err.err, nullptr, "x", int64_t{5000000}) >= 0;
        }));
        NT_COMPARE(relSeekSpy.count(), 1);
        NT_COMPARE(relSeekSpy.arg(0), int64_t{5000});

        const std::string trackObjPath = service.currentTrackObjectPath();
        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.c_str(), kPath, kPlayerIface, "SetPosition",
                                      &err.err, nullptr, "ox", trackObjPath.c_str(), int64_t{25000000}) >= 0;
        }));
        NT_COMPARE(seekSpy.count(), 1);
        NT_COMPARE(seekSpy.arg(0), int64_t{25000});

        // Wrong track object path must be ignored.
        NT_VERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.c_str(), kPath, kPlayerIface, "SetPosition",
                                      &err.err, nullptr, "ox", "/org/mpris/MediaPlayer2/TrackList/Wrong",
                                      int64_t{30000000}) >= 0;
        }));
        NT_COMPARE(seekSpy.count(), 1);

        drainClientSignals();
        NT_COMPARE(capture.seekedPositions.size(), std::size_t{2});
        NT_COMPARE(capture.seekedPositions[0], int64_t{15000000});
        NT_COMPARE(capture.seekedPositions[1], int64_t{25000000});

        // 6. Custom org.muzaiten.Player interface (property + method).
        std::string jsonProp;
        NT_VERIFY(getStringProp(client.bus, svcName.c_str(), kMuzaitenIface, "CurrentTrackJson", jsonProp));
        NT_COMPARE(jsonProp, service.currentTrackJson());

        std::string jsonMethod;
        NT_VERIFY(callWhilePumping([&] {
            ScopedMessage reply;
            ScopedError err;
            if (sd_bus_call_method(client.bus, svcName.c_str(), kPath, kMuzaitenIface,
                                   "GetCurrentTrackJson", &err.err, &reply.msg, "") < 0) {
                return false;
            }
            const char *s = nullptr;
            if (sd_bus_message_read(reply.msg, "s", &s) < 0) return false;
            jsonMethod = s != nullptr ? std::string(s) : std::string{};
            return true;
        }));
        NT_COMPARE(jsonMethod, service.currentTrackJson());
        const auto parsed = muzaiten::native::parseJson(jsonMethod);
        NT_VERIFY(parsed.has_value());
        NT_COMPARE(parsed->at("track").at("title").get<std::string>(), std::string("Test Song"));

        service.unregisterService();
        NT_VERIFY(!service.isRegistered());
    }

    void shuffleOnKeepsTheChosenKind()
    {
        MprisService service(true);
        NT_VERIFY(service.isRegistered());
        ScopedBus client;
        NT_COMPARE(sd_bus_open_user(&client.bus), 0);
        const std::string name = service.serviceName();
        nt::SignalSpy requested(service.shuffleModeRequested);
        const auto set = [&](int on) {
            return callWhilePumping([&] {
                ScopedError err;
                return sd_bus_set_property(client.bus, name.c_str(), kPath, kPlayerIface, "Shuffle",
                                           &err.err, "b", on) >= 0;
            });
        };
        for (const ShuffleMode mode : {ShuffleMode::Queue, ShuffleMode::Library, ShuffleMode::Radio}) {
            service.setShuffleMode(mode);
            NT_VERIFY(set(1));
            NT_COMPARE(requested.count(), 0);
        }
        NT_VERIFY(set(0));
        NT_COMPARE(requested.count(), 1);
        NT_COMPARE(requested.arg(0), ShuffleMode::Off);
        service.setShuffleMode(ShuffleMode::Off);
        NT_VERIFY(set(1));
        NT_COMPARE(requested.count(), 2);
        NT_COMPARE(requested.arg(1), ShuffleMode::Queue);
    }
};

NT_MAIN(MprisServiceTest)
