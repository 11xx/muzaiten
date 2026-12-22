#include "playback/PlaybackProfileJson.h"

#include "native/Json.h"

#include <algorithm>
#include <string>

PlaybackProfile playbackProfileFromJson(const QString &json)
{
    PlaybackProfile profile;
    if (json.isEmpty()) {
        return profile;
    }

    const std::string utf8 = json.toStdString();
    const auto parsed = muzaiten::native::parseJson(utf8);
    if (!parsed || !parsed->is_object()) {
        return profile;
    }
    const auto &root = *parsed;

    const auto getStr = [&](std::string_view key, const QString &fallback) {
        if (const auto *f = muzaiten::native::findField(root, key); f != nullptr && f->is_string()) {
            return QString::fromStdString(f->get<std::string>());
        }
        return fallback;
    };
    const auto getInt = [&](std::string_view key, int fallback) {
        if (const auto *f = muzaiten::native::findField(root, key); f != nullptr) {
            if (const auto v = muzaiten::native::getDouble(*f); v.has_value()) {
                return static_cast<int>(*v);
            }
        }
        return fallback;
    };
    const auto getBoolVal = [&](std::string_view key, bool fallback) {
        return muzaiten::native::getBool(root, key, fallback);
    };

    profile.id = getStr("id", profile.id);
    profile.name = getStr("name", profile.name);
    profile.backend = getStr("backend", profile.backend);
    const QString mode = getStr("mode", profile.mode);
    profile.mode = mode == QStringLiteral("exclusive") ? QStringLiteral("bit-perfect") : mode;
    profile.sink = getStr("sink", profile.sink);
    profile.device = getStr("device", profile.device);
    profile.softwareVolume = getBoolVal("softwareVolume", profile.softwareVolume);
    profile.replayGain = getBoolVal("replayGain", profile.replayGain);
    profile.allowResample = getBoolVal("allowResample", profile.allowResample);
    profile.releaseSinkOnPause = getBoolVal("releaseSinkOnPause", profile.releaseSinkOnPause);
    if (muzaiten::native::findField(root, "readAheadMb") != nullptr) {
        profile.readAheadMb = std::clamp(getInt("readAheadMb", profile.readAheadMb), 0, 1024);
    } else {
        // Migrate the legacy "preload into RAM" percentage: any non-zero value
        // meant "whole file in RAM", which maps to read-ahead enabled.
        const int legacyPreload = getInt("preloadPercent", 0);
        profile.readAheadMb = legacyPreload > 0 ? 32 : 0;
    }
    const QString fetcher = getStr("streamFetcher", QString()).trimmed().toLower();
    if (fetcher == QLatin1String("host") || fetcher == QLatin1String("gstreamer") || fetcher == QLatin1String("auto")) {
        profile.streamFetcher = fetcher;
    }
    if (muzaiten::native::findField(root, "streamBufferMb") != nullptr) {
        profile.streamBufferMb = std::clamp(getInt("streamBufferMb", profile.streamBufferMb), 1, 256);
    }
    if (muzaiten::native::findField(root, "openingCacheMb") != nullptr) {
        profile.openingCacheMb = std::clamp(getInt("openingCacheMb", profile.openingCacheMb), 1, 256);
    }

    // Cross-mode memory. Fall back to the active fields so profiles saved before
    // these were introduced still seed sensible per-mode defaults.
    const bool sharedActive = profile.mode != QStringLiteral("bit-perfect");
    profile.sharedSink = getStr("sharedSink", sharedActive ? profile.sink : QString());
    profile.sharedSoftwareVolume = getBoolVal("sharedSoftwareVolume", sharedActive ? profile.softwareVolume : true);
    profile.sharedAllowResample = getBoolVal("sharedAllowResample", sharedActive ? profile.allowResample : false);
    profile.sharedReleaseSinkOnPause = getBoolVal("sharedReleaseSinkOnPause",
                                                  sharedActive ? profile.releaseSinkOnPause : true);
    profile.deviceId = getStr("deviceId", profile.deviceId);
    profile.deviceLabel = getStr("deviceLabel", QString());
    profile.sharedEndpoint = getStr("sharedEndpoint", QString());
    profile.sharedEndpointLabel = getStr("sharedEndpointLabel", QString());
    profile.sharedEndpointFallback = getBoolVal("sharedEndpointFallback", false);
    profile.autoReleaseExclusiveDevice = getBoolVal("autoReleaseExclusiveDevice", profile.autoReleaseExclusiveDevice);
    profile.autoReleaseTimeoutSec = std::clamp(
        getInt("autoReleaseTimeoutSec", profile.autoReleaseTimeoutSec), 1, 600);
    return profile;
}

QString playbackProfileToJson(const PlaybackProfile &profile)
{
    muzaiten::native::Json root = muzaiten::native::Json::object();
    root["id"] = profile.id.toStdString();
    root["name"] = profile.name.toStdString();
    root["backend"] = profile.backend.toStdString();
    root["mode"] = profile.mode.toStdString();
    root["sink"] = profile.sink.toStdString();
    root["device"] = profile.device.toStdString();
    root["softwareVolume"] = profile.softwareVolume;
    root["replayGain"] = profile.replayGain;
    root["allowResample"] = profile.allowResample;
    root["releaseSinkOnPause"] = profile.releaseSinkOnPause;
    root["readAheadMb"] = profile.readAheadMb;
    root["streamFetcher"] = profile.streamFetcher.toStdString();
    root["streamBufferMb"] = profile.streamBufferMb;
    root["openingCacheMb"] = profile.openingCacheMb;
    root["sharedSink"] = profile.sharedSink.toStdString();
    root["sharedSoftwareVolume"] = profile.sharedSoftwareVolume;
    root["sharedAllowResample"] = profile.sharedAllowResample;
    root["sharedReleaseSinkOnPause"] = profile.sharedReleaseSinkOnPause;
    root["deviceId"] = profile.deviceId.toStdString();
    root["deviceLabel"] = profile.deviceLabel.toStdString();
    root["sharedEndpoint"] = profile.sharedEndpoint.toStdString();
    root["sharedEndpointLabel"] = profile.sharedEndpointLabel.toStdString();
    root["sharedEndpointFallback"] = profile.sharedEndpointFallback;
    root["autoReleaseExclusiveDevice"] = profile.autoReleaseExclusiveDevice;
    root["autoReleaseTimeoutSec"] = profile.autoReleaseTimeoutSec;
    return QString::fromStdString(muzaiten::native::dumpJson(root));
}
