#pragma once

#include "core/MediaRef.h"
#include "core/Track.h"

#include <QJsonObject>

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

inline QJsonObject portable(const Track &track)
{
    QJsonObject keys;
    const auto put = [&](const QString &key, const QString &value) {
        if (!value.isEmpty()) keys.insert(key, value);
    };
    put(QStringLiteral("occurrence_id"), track.queueOccurrenceId);
    if (track.localFile) put(QStringLiteral("file_id"), track.localFile->id);
    if (track.localCatalogue) {
        const auto &identity = *track.localCatalogue;
        put(QStringLiteral("recording_id"), identity.recording);
        put(QStringLiteral("canonical_recording_id"), identity.canonicalRecording);
        put(QStringLiteral("release_id"), identity.release);
        put(QStringLiteral("slot_id"), identity.slot);
    }
    return keys;
}

}
