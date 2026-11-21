#pragma once

#include "core/MediaRef.h"
#include "core/Track.h"

#include <QJsonObject>
#include <QUrl>

namespace TrackJson {

inline QString publicPath(const QString &path)
{
    if (const auto media = MediaRef::fromUri(path)) {
        if (media->item.contains(QStringLiteral("://")) || media->item.startsWith(QStringLiteral("//"))) return {};
        return path;
    }
    if (path.startsWith(QStringLiteral("//")) || !QUrl(path).scheme().isEmpty()) return {};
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
