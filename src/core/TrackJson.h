#pragma once

#include "core/JsonQt.h"
#include "core/MediaRef.h"
#include "core/Track.h"

namespace TrackJson {

inline bool hasUriScheme(QStringView path) noexcept
{
    if (path.isEmpty()) {
        return false;
    }
    const auto isAlpha = [](char16_t u) noexcept {
        return (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z');
    };
    const auto isSchemeCont = [&](char16_t u) noexcept {
        return isAlpha(u) || (u >= u'0' && u <= u'9') || u == u'+' || u == u'-' || u == u'.';
    };
    if (!isAlpha(path[0].unicode())) {
        return false;
    }
    for (qsizetype i = 1; i < path.size(); ++i) {
        const char16_t u = path[i].unicode();
        if (u == u':') {
            return true;
        }
        if (!isSchemeCont(u)) {
            return false;
        }
    }
    return false;
}

inline QString publicPath(const QString &path)
{
    if (const auto media = MediaRef::fromUri(path)) {
        if (media->item.contains(QStringLiteral("://")) || media->item.startsWith(QStringLiteral("//"))) return {};
        return path;
    }
    if (path.startsWith(QStringLiteral("//")) || hasUriScheme(path)) return {};
    return path;
}

inline muzaiten::native::Json portable(const Track &track)
{
    muzaiten::native::Json keys = muzaiten::native::Json::object();
    const auto put = [&](std::string_view key, const QString &value) {
        if (!value.isEmpty()) keys[std::string(key)] = muzaiten::jsonqt::jstr(value);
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
