#pragma once

#include "core/MediaRef.h"
#include "core/Track.h"
#include "native/Json.h"

#include <string>
#include <string_view>

namespace TrackJson {

inline bool hasUriScheme(std::string_view path) noexcept
{
    if (path.empty()) {
        return false;
    }
    const auto isAlpha = [](char c) noexcept {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    const auto isSchemeCont = [&](char c) noexcept {
        return isAlpha(c) || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.';
    };
    if (!isAlpha(path[0])) {
        return false;
    }
    for (std::size_t i = 1; i < path.size(); ++i) {
        const char c = path[i];
        if (c == ':') {
            return true;
        }
        if (!isSchemeCont(c)) {
            return false;
        }
    }
    return false;
}

inline std::string publicPath(std::string_view path)
{
    if (const auto media = MediaRef::fromUri(path)) {
        if (media->item.find("://") != std::string::npos || media->item.starts_with("//")) return {};
        return std::string(path);
    }
    if (path.starts_with("//") || hasUriScheme(path)) return {};
    return std::string(path);
}

inline muzaiten::native::Json portable(const Track &track)
{
    muzaiten::native::Json keys = muzaiten::native::Json::object();
    const auto put = [&](std::string_view key, const std::string &value) {
        if (!value.empty()) keys[std::string(key)] = value;
    };
    put("occurrence_id", track.queueOccurrenceId);
    if (track.localFile) put("file_id", track.localFile->id);
    if (track.localCatalogue) {
        const auto &identity = *track.localCatalogue;
        put("recording_id", identity.recording);
        put("canonical_recording_id", identity.canonicalRecording);
        put("release_id", identity.release);
        put("slot_id", identity.slot);
    }
    return keys;
}

}
