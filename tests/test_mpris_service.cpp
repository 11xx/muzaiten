#include "mpris/MprisService.h"

#include "core/Version.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include "NativeSignalSpy.h"
#include <QSignalSpy>
#include <QTest>
#include <QUrl>

#include <systemd/sd-bus.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <thread>
#include <vector>

using namespace Qt::StringLiterals;

namespace {

constexpr auto kPath = "/org/mpris/MediaPlayer2";
constexpr auto kRootIface = "org.mpris.MediaPlayer2";
constexpr auto kPlayerIface = "org.mpris.MediaPlayer2.Player";
constexpr auto kMuzaitenIface = "org.muzaiten.Player";
constexpr auto kPropsIface = "org.freedesktop.DBus.Properties";

// Runs a blocking sd-bus client operation on a helper thread while pumping the
// Qt event loop on the main thread so MprisService's SdBusQtDriver services the
// incoming D-Bus message cleanly.
template <class Fn>
auto callWhilePumping(Fn &&fn)
{
    using Result = std::invoke_result_t<Fn>;
    std::atomic<bool> done{false};
    if constexpr (std::is_void_v<Result>) {
        std::thread worker([&] {
            fn();
            done.store(true, std::memory_order_release);
        });
        while (!done.load(std::memory_order_acquire)) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
        worker.join();
    } else {
        Result result{};
        std::thread worker([&] {
            result = fn();
            done.store(true, std::memory_order_release);
        });
        while (!done.load(std::memory_order_acquire)) {
            QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        }
        worker.join();
        return result;
    }
}

struct ScopedBus {
    sd_bus *bus = nullptr;
    ~ScopedBus()
    {
        if (bus) {
            sd_bus_flush_close_unref(bus);
        }
    }
};

struct ScopedMessage {
    sd_bus_message *msg = nullptr;
    ~ScopedMessage()
    {
        if (msg) {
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

bool getStringProp(sd_bus *bus, const char *service, const char *iface, const char *prop, QString &out)
{
    return callWhilePumping([&] {
        char *val = nullptr;
        ScopedError err;
        const int r = sd_bus_get_property_string(bus, service, kPath, iface, prop, &err.err, &val);
        if (r < 0) return false;
        out = QString::fromUtf8(val ? val : "");
        std::free(val);
        return true;
    });
}

bool getStrvProp(sd_bus *bus, const char *service, const char *iface, const char *prop, QStringList &out)
{
    return callWhilePumping([&] {
        char **vals = nullptr;
        ScopedError err;
        const int r = sd_bus_get_property_strv(bus, service, kPath, iface, prop, &err.err, &vals);
        if (r < 0) return false;
        out.clear();
        if (vals) {
            for (char **p = vals; *p != nullptr; ++p) {
                out.append(QString::fromUtf8(*p));
                std::free(*p);
            }
            std::free(vals);
        }
        return true;
    });
}

} // namespace

class MprisServiceTest final : public QObject {
    Q_OBJECT

private slots:
    void missingSessionBusFailsGracefully()
    {
        const QByteArray saved = qgetenv("DBUS_SESSION_BUS_ADDRESS");
        qputenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/muzaiten-mpris-test-bus");
        const auto restore = qScopeGuard([&] {
            if (saved.isEmpty()) qunsetenv("DBUS_SESSION_BUS_ADDRESS");
            else qputenv("DBUS_SESSION_BUS_ADDRESS", saved);
        });

        MprisService service(true);
        QVERIFY(!service.isRegistered());
        service.setPlaybackState(PlaybackBackend::State::Playing);
        service.unregisterService();
        QVERIFY(!service.isRegistered());
    }

    void fullMpris2ContractOverSdBus()
    {
        MprisService service(true);
        QVERIFY2(service.isRegistered(), "Requires a running session bus (dbus-run-session)");
        QCOMPARE(service.serviceName(), u"org.mpris.MediaPlayer2.muzaiten"_s);

        // Second instance falls back to .instance<pid>.
        {
            MprisService second(true);
            QVERIFY(second.isRegistered());
            QCOMPARE(QString::fromStdString(second.serviceName()),
                     u"org.mpris.MediaPlayer2.muzaiten.instance%1"_s.arg(QCoreApplication::applicationPid()));
        }

        ScopedBus client;
        QCOMPARE(sd_bus_open_user(&client.bus), 0);
        const QByteArray svcName = QByteArray::fromStdString(service.serviceName());

        // Watch PropertiesChanged and Seeked signals on the client bus.
        struct SignalCapture {
            std::vector<std::string> changedInterfaces;
            std::vector<std::string> changedProps;
            std::vector<int64_t> seekedPositions;
        } capture;

        sd_bus_slot *propsSlot = nullptr;
        sd_bus_slot *seekedSlot = nullptr;
        const auto releaseSlots = qScopeGuard([&] {
            sd_bus_slot_unref(propsSlot);
            sd_bus_slot_unref(seekedSlot);
        });
        QVERIFY(sd_bus_match_signal(
                    client.bus, &propsSlot, svcName.constData(), kPath, kPropsIface, "PropertiesChanged",
                    [](sd_bus_message *m, void *userdata, sd_bus_error *) -> int {
                        auto *cap = static_cast<SignalCapture *>(userdata);
                        const char *iface = nullptr;
                        if (sd_bus_message_read(m, "s", &iface) < 0) return 0;
                        cap->changedInterfaces.emplace_back(iface ? iface : "");
                        if (sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
                            while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
                                const char *key = nullptr;
                                if (sd_bus_message_read(m, "s", &key) >= 0 && key) {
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
        QVERIFY(sd_bus_match_signal(
                    client.bus, &seekedSlot, svcName.constData(), kPath, kPlayerIface, "Seeked",
                    [](sd_bus_message *m, void *userdata, sd_bus_error *) -> int {
                        auto *cap = static_cast<SignalCapture *>(userdata);
                        int64_t pos = 0;
                        if (sd_bus_message_read(m, "x", &pos) >= 0) {
                            cap->seekedPositions.push_back(pos);
                        }
                        return 0;
                    },
                    &capture) >= 0);

        auto drainClientSignals = [&] {
            for (int i = 0; i < 20; ++i) {
                QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
                while (sd_bus_process(client.bus, nullptr) > 0) {}
            }
        };

        // 1. org.mpris.MediaPlayer2 properties & methods.
        bool bval = false;
        QString sval;
        QStringList slval;
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kRootIface, "CanQuit", bval));
        QCOMPARE(bval, false);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kRootIface, "CanRaise", bval));
        QCOMPARE(bval, true);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kRootIface, "HasTrackList", bval));
        QCOMPARE(bval, false);
        QVERIFY(getStringProp(client.bus, svcName.constData(), kRootIface, "Identity", sval));
        QCOMPARE(sval, QStringLiteral(MUZAITEN_APP_NAME));
        QVERIFY(getStringProp(client.bus, svcName.constData(), kRootIface, "DesktopEntry", sval));
        QCOMPARE(sval, QStringLiteral(MUZAITEN_APP_ID));
        QVERIFY(getStrvProp(client.bus, svcName.constData(), kRootIface, "SupportedUriSchemes", slval));
        QCOMPARE(slval, QStringList{u"file"_s});
        QVERIFY(getStrvProp(client.bus, svcName.constData(), kRootIface, "SupportedMimeTypes", slval));
        QVERIFY(slval.isEmpty());

        muzaiten::test::NativeSignalSpy raiseSpy(service.raiseRequested);
        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.constData(), kPath, kRootIface, "Raise", &err.err, nullptr, "") >= 0;
        }));
        QCOMPARE(raiseSpy.count(), 1);
        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.constData(), kPath, kRootIface, "Quit", &err.err, nullptr, "") >= 0;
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

        QVERIFY(!capture.changedInterfaces.empty());
        QVERIFY(std::ranges::find(capture.changedProps, std::string_view("Metadata")) != capture.changedProps.end());
        QVERIFY(std::ranges::find(capture.changedProps, std::string_view("PlaybackStatus")) != capture.changedProps.end());
        QVERIFY(std::ranges::find(capture.changedProps, std::string_view("Volume")) != capture.changedProps.end());
        QVERIFY(std::ranges::find(capture.changedProps, std::string_view("LoopStatus")) != capture.changedProps.end());
        QVERIFY(std::ranges::find(capture.changedProps, std::string_view("Shuffle")) != capture.changedProps.end());
        QVERIFY(std::ranges::find(capture.changedProps, std::string_view("CurrentTrackJson")) != capture.changedProps.end());

        // Verify Player properties over D-Bus.
        double dval = 0.0;
        int64_t xval = 0;
        QVERIFY(getStringProp(client.bus, svcName.constData(), kPlayerIface, "PlaybackStatus", sval));
        QCOMPARE(sval, u"Playing"_s);
        QVERIFY(getStringProp(client.bus, svcName.constData(), kPlayerIface, "LoopStatus", sval));
        QCOMPARE(sval, u"Playlist"_s);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kPlayerIface, "Shuffle", bval));
        QCOMPARE(bval, true);
        QVERIFY(getDoubleProp(client.bus, svcName.constData(), kPlayerIface, "Volume", dval));
        QVERIFY(qFuzzyCompare(dval, 0.75));
        QVERIFY(getInt64Prop(client.bus, svcName.constData(), kPlayerIface, "Position", xval));
        QCOMPARE(xval, int64_t{10000000});
        QVERIFY(getDoubleProp(client.bus, svcName.constData(), kPlayerIface, "Rate", dval));
        QCOMPARE(dval, 1.0);
        QVERIFY(getDoubleProp(client.bus, svcName.constData(), kPlayerIface, "MinimumRate", dval));
        QCOMPARE(dval, 1.0);
        QVERIFY(getDoubleProp(client.bus, svcName.constData(), kPlayerIface, "MaximumRate", dval));
        QCOMPARE(dval, 1.0);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kPlayerIface, "CanGoNext", bval));
        QCOMPARE(bval, true);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kPlayerIface, "CanGoPrevious", bval));
        QCOMPARE(bval, true);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kPlayerIface, "CanPlay", bval));
        QCOMPARE(bval, true);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kPlayerIface, "CanPause", bval));
        QCOMPARE(bval, true);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kPlayerIface, "CanSeek", bval));
        QCOMPARE(bval, true);
        QVERIFY(getBoolProp(client.bus, svcName.constData(), kPlayerIface, "CanControl", bval));
        QCOMPARE(bval, true);

        // 3. Verify Metadata D-Bus wire types (especially mpris:trackid == 'o').
        bool sawTrackIdObjPath = false;
        int64_t metaLength = 0;
        QString metaTitle;
        QString metaArtUrl;
        QStringList metaArtists;
        int32_t metaTrackNumber = 0;
        double metaRating = -1.0;
        QVERIFY(callWhilePumping([&] {
            ScopedMessage reply;
            ScopedError err;
            if (sd_bus_get_property(client.bus, svcName.constData(), kPath, kPlayerIface, "Metadata",
                                    &err.err, &reply.msg, "a{sv}") < 0) {
                return false;
            }
            if (sd_bus_message_enter_container(reply.msg, 'a', "{sv}") < 0) return false;
            while (sd_bus_message_enter_container(reply.msg, 'e', "sv") > 0) {
                const char *key = nullptr;
                if (sd_bus_message_read(reply.msg, "s", &key) < 0 || !key) return false;
                const std::string k(key);
                if (k == "mpris:trackid") {
                    const char *objPath = nullptr;
                    if (sd_bus_message_read(reply.msg, "v", "o", &objPath) < 0) return false;
                    sawTrackIdObjPath = (QString::fromUtf8(objPath) == service.currentTrackObjectPath());
                } else if (k == "mpris:length") {
                    if (sd_bus_message_read(reply.msg, "v", "x", &metaLength) < 0) return false;
                } else if (k == "xesam:title") {
                    const char *s = nullptr;
                    if (sd_bus_message_read(reply.msg, "v", "s", &s) < 0) return false;
                    metaTitle = QString::fromUtf8(s);
                } else if (k == "mpris:artUrl") {
                    const char *s = nullptr;
                    if (sd_bus_message_read(reply.msg, "v", "s", &s) < 0) return false;
                    metaArtUrl = QString::fromUtf8(s);
                } else if (k == "xesam:artist") {
                    if (sd_bus_message_enter_container(reply.msg, 'v', "as") < 0) return false;
                    if (sd_bus_message_enter_container(reply.msg, 'a', "s") < 0) return false;
                    const char *a = nullptr;
                    while (sd_bus_message_read_basic(reply.msg, 's', &a) > 0) {
                        metaArtists.append(QString::fromUtf8(a));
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
        QVERIFY(sawTrackIdObjPath);
        QCOMPARE(metaLength, int64_t{120000000});
        QCOMPARE(metaTitle, u"Test Song"_s);
        QCOMPARE(metaArtUrl, u"file:///tmp/cover.jpg"_s);
        QCOMPARE(metaArtists, QStringList{u"Test Artist"_s});
        QCOMPARE(metaTrackNumber, 3);
        QVERIFY(qFuzzyCompare(metaRating, 0.8));

        // 4. Writable properties.
        muzaiten::test::NativeSignalSpy repeatSpy(service.repeatModeRequested);
        muzaiten::test::NativeSignalSpy shuffleSpy(service.shuffleModeRequested);
        muzaiten::test::NativeSignalSpy volumeSpy(service.volumeRequested);

        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_set_property(client.bus, svcName.constData(), kPath, kPlayerIface, "LoopStatus",
                                       &err.err, "s", "Track") >= 0;
        }));
        QCOMPARE(repeatSpy.count(), 1);
        QCOMPARE(repeatSpy.at(0).at(0).value<RepeatMode>(), RepeatMode::One);

        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_set_property(client.bus, svcName.constData(), kPath, kPlayerIface, "Shuffle",
                                       &err.err, "b", 0) >= 0;
        }));
        QCOMPARE(shuffleSpy.count(), 1);
        QCOMPARE(shuffleSpy.at(0).at(0).value<ShuffleMode>(), ShuffleMode::Off);

        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_set_property(client.bus, svcName.constData(), kPath, kPlayerIface, "Volume",
                                       &err.err, "d", 1.5) >= 0;
        }));
        QCOMPARE(volumeSpy.count(), 1);
        QCOMPARE(volumeSpy.at(0).at(0).toDouble(), 1.0);

        // 5. Transport methods, Seek, SetPosition, and Seeked signal.
        muzaiten::test::NativeSignalSpy nextSpy(service.nextRequested);
        muzaiten::test::NativeSignalSpy prevSpy(service.previousRequested);
        muzaiten::test::NativeSignalSpy pauseSpy(service.pauseRequested);
        muzaiten::test::NativeSignalSpy playPauseSpy(service.playPauseRequested);
        muzaiten::test::NativeSignalSpy stopSpy(service.stopRequested);
        muzaiten::test::NativeSignalSpy playSpy(service.playRequested);
        muzaiten::test::NativeSignalSpy relSeekSpy(service.relativeSeekRequested);
        muzaiten::test::NativeSignalSpy seekSpy(service.seekRequested);

        for (const char *method : {"Next", "Previous", "Pause", "PlayPause", "Stop", "Play"}) {
            QVERIFY(callWhilePumping([&] {
                ScopedError err;
                return sd_bus_call_method(client.bus, svcName.constData(), kPath, kPlayerIface, method,
                                          &err.err, nullptr, "") >= 0;
            }));
        }
        QCOMPARE(nextSpy.count(), 1);
        QCOMPARE(prevSpy.count(), 1);
        QCOMPARE(pauseSpy.count(), 1);
        QCOMPARE(playPauseSpy.count(), 1);
        QCOMPARE(stopSpy.count(), 1);
        QCOMPARE(playSpy.count(), 1);

        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.constData(), kPath, kPlayerIface, "OpenUri",
                                      &err.err, nullptr, "s", "file:///tmp/ignored.flac") >= 0;
        }));

        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.constData(), kPath, kPlayerIface, "Seek",
                                      &err.err, nullptr, "x", int64_t{5000000}) >= 0;
        }));
        QCOMPARE(relSeekSpy.count(), 1);
        QCOMPARE(relSeekSpy.at(0).at(0).toLongLong(), qint64{5000});

        const QByteArray trackObjPath = QByteArray::fromStdString(service.currentTrackObjectPath());
        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.constData(), kPath, kPlayerIface, "SetPosition",
                                      &err.err, nullptr, "ox", trackObjPath.constData(), int64_t{25000000}) >= 0;
        }));
        QCOMPARE(seekSpy.count(), 1);
        QCOMPARE(seekSpy.at(0).at(0).toLongLong(), qint64{25000});

        // Wrong track object path must be ignored.
        QVERIFY(callWhilePumping([&] {
            ScopedError err;
            return sd_bus_call_method(client.bus, svcName.constData(), kPath, kPlayerIface, "SetPosition",
                                      &err.err, nullptr, "ox", "/org/mpris/MediaPlayer2/TrackList/Wrong",
                                      int64_t{30000000}) >= 0;
        }));
        QCOMPARE(seekSpy.count(), 1);

        drainClientSignals();
        QCOMPARE(capture.seekedPositions.size(), size_t{2});
        QCOMPARE(capture.seekedPositions[0], int64_t{15000000});
        QCOMPARE(capture.seekedPositions[1], int64_t{25000000});

        // 6. Custom org.muzaiten.Player interface (property + method).
        QString jsonProp;
        QVERIFY(getStringProp(client.bus, svcName.constData(), kMuzaitenIface, "CurrentTrackJson", jsonProp));
        QCOMPARE(jsonProp, service.currentTrackJson());

        QString jsonMethod;
        QVERIFY(callWhilePumping([&] {
            ScopedMessage reply;
            ScopedError err;
            if (sd_bus_call_method(client.bus, svcName.constData(), kPath, kMuzaitenIface,
                                   "GetCurrentTrackJson", &err.err, &reply.msg, "") < 0) {
                return false;
            }
            const char *s = nullptr;
            if (sd_bus_message_read(reply.msg, "s", &s) < 0) return false;
            jsonMethod = QString::fromUtf8(s ? s : "");
            return true;
        }));
        QCOMPARE(jsonMethod, service.currentTrackJson());
        const QJsonObject parsed = QJsonDocument::fromJson(jsonMethod.toUtf8()).object();
        QCOMPARE(parsed.value(u"track"_s).toObject().value(u"title"_s).toString(), u"Test Song"_s);

        service.unregisterService();
        QVERIFY(!service.isRegistered());
    }
};

QTEST_MAIN(MprisServiceTest)
#include "test_mpris_service.moc"
