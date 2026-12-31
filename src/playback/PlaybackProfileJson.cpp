#include "playback/PlaybackProfileJson.h"

#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>

PlaybackProfile playbackProfileFromJson(std::string_view json)
{
    PlaybackProfile profile;
    if (json.empty()) {
        return profile;
    }

    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) {
        return profile;
    }
    const auto &root = *parsed;

    const auto getStr = [&](std::string_view key, const std::string &fallback) {
        if (const auto *f = muzaiten::native::findField(root, key); f != nullptr && f->is_string()) {
            return f->get<std::string>();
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
    const std::string mode = getStr("mode", profile.mode);
    profile.mode = mode == "exclusive" ? std::string("bit-perfect") : mode;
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
    const std::string fetcher = muzaiten::native::toLowerAscii(muzaiten::native::trim(getStr("streamFetcher", {})));
    if (fetcher == "host" || fetcher == "gstreamer" || fetcher == "auto") {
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
    const bool sharedActive = profile.mode != "bit-perfect";
    profile.sharedSink = getStr("sharedSink", sharedActive ? profile.sink : std::string{});
    profile.sharedSoftwareVolume = getBoolVal("sharedSoftwareVolume", sharedActive ? profile.softwareVolume : true);
    profile.sharedAllowResample = getBoolVal("sharedAllowResample", sharedActive ? profile.allowResample : false);
    profile.sharedReleaseSinkOnPause = getBoolVal("sharedReleaseSinkOnPause",
                                                  sharedActive ? profile.releaseSinkOnPause : true);
    profile.deviceId = getStr("deviceId", profile.deviceId);
    profile.deviceLabel = getStr("deviceLabel", {});
    profile.sharedEndpoint = getStr("sharedEndpoint", {});
    profile.sharedEndpointLabel = getStr("sharedEndpointLabel", {});
    profile.sharedEndpointFallback = getBoolVal("sharedEndpointFallback", false);
    profile.autoReleaseExclusiveDevice = getBoolVal("autoReleaseExclusiveDevice", profile.autoReleaseExclusiveDevice);
    profile.autoReleaseTimeoutSec = std::clamp(
        getInt("autoReleaseTimeoutSec", profile.autoReleaseTimeoutSec), 1, 600);
    return profile;
}

std::string playbackProfileToJson(const PlaybackProfile &profile)
{
    muzaiten::native::Json root = muzaiten::native::Json::object();
    root["id"] = profile.id;
    root["name"] = profile.name;
    root["backend"] = profile.backend;
    root["mode"] = profile.mode;
    root["sink"] = profile.sink;
    root["device"] = profile.device;
    root["softwareVolume"] = profile.softwareVolume;
    root["replayGain"] = profile.replayGain;
    root["allowResample"] = profile.allowResample;
    root["releaseSinkOnPause"] = profile.releaseSinkOnPause;
    root["readAheadMb"] = profile.readAheadMb;
    root["streamFetcher"] = profile.streamFetcher;
    root["streamBufferMb"] = profile.streamBufferMb;
    root["openingCacheMb"] = profile.openingCacheMb;
    root["sharedSink"] = profile.sharedSink;
    root["sharedSoftwareVolume"] = profile.sharedSoftwareVolume;
    root["sharedAllowResample"] = profile.sharedAllowResample;
    root["sharedReleaseSinkOnPause"] = profile.sharedReleaseSinkOnPause;
    root["deviceId"] = profile.deviceId;
    root["deviceLabel"] = profile.deviceLabel;
    root["sharedEndpoint"] = profile.sharedEndpoint;
    root["sharedEndpointLabel"] = profile.sharedEndpointLabel;
    root["sharedEndpointFallback"] = profile.sharedEndpointFallback;
    root["autoReleaseExclusiveDevice"] = profile.autoReleaseExclusiveDevice;
    root["autoReleaseTimeoutSec"] = profile.autoReleaseTimeoutSec;
    return muzaiten::native::dumpJson(root);
}

void applyReplayGainSettings(PlaybackProfile &profile, std::string_view mode, std::string_view preampDb)
{
    const std::string wanted = muzaiten::native::toLowerAscii(muzaiten::native::trim(mode));
    if (wanted == "track" || wanted == "album" || wanted == "auto") profile.replayGainMode = wanted;
    preampDb = muzaiten::native::trim(preampDb);
    double value = 0.0;
    const auto [end, error] = std::from_chars(preampDb.data(), preampDb.data() + preampDb.size(), value);
    if (!preampDb.empty() && error == std::errc{} && end == preampDb.data() + preampDb.size() && value >= -24.0
        && value <= 24.0) {
        profile.replayGainPreampDb = value;
    }
}
