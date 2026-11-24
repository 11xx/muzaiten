#include "scrobble/BackfillParse.h"

#include <QCryptographicHash>

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include <limits>

namespace BackfillParse {

namespace {

// Last.fm serializes every number as a JSON string ("123"); ListenBrainz uses
// real JSON numbers. Accept both shapes for any numeric field.
qint64 toLongLong(const QJsonValue &value)
{
    if (value.isDouble()) {
        return value.toInteger();
    }
    if (value.isString()) {
        return value.toString().toLongLong();
    }
    return 0;
}

int toInt(const QJsonValue &value)
{
    return static_cast<int>(toLongLong(value));
}

} // namespace

ListenBrainzPage parseListenBrainzPage(const QByteArray &json)
{
    ListenBrainzPage page;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isObject()) {
        return page;
    }
    const QJsonValue payloadValue = doc.object().value(QStringLiteral("payload"));
    if (!payloadValue.isObject()) {
        return page;
    }
    const auto entries = payloadValue.toObject().value(QStringLiteral("listens"));
    if (!entries.isArray()) return page;
    page.ok = true;
    const QJsonArray listens = entries.toArray();
    page.received = listens.size();
    for (const QJsonValue &entry : listens) {
        const QJsonObject listen = entry.toObject();
        const qint64 listenedAt = toLongLong(listen.value(QStringLiteral("listened_at")));
        const QJsonObject metadata = listen.value(QStringLiteral("track_metadata")).toObject();

        ListenBrainzListen row;
        row.listenedAtSecs = listenedAt;
        row.artist = metadata.value(QStringLiteral("artist_name")).toString().trimmed();
        row.title = metadata.value(QStringLiteral("track_name")).toString().trimmed();
        row.album = metadata.value(QStringLiteral("release_name")).toString().trimmed();
        const QJsonObject mapping = metadata.value(QStringLiteral("mbid_mapping")).toObject();
        row.mbRecordingId = mapping.value(QStringLiteral("recording_mbid")).toString().trimmed();
        if (listenedAt <= 0 || listenedAt > std::numeric_limits<qint64>::max() / 1000) {
            continue;
        }
        if (page.oldestListenedAt == 0 || listenedAt < page.oldestListenedAt) {
            page.oldestListenedAt = listenedAt;
        }
        if (row.artist.isEmpty() || row.title.isEmpty()) {
            continue;
        }

        const auto providerId = listen.value(QStringLiteral("listen_id"));
        if (providerId.isString()) {
            row.providerId = providerId.toString();
        } else if (const auto number = providerId.toInteger(-1); number >= 0) {
            row.providerId = QString::number(number);
        }
        const auto insertedAt = listen.value(QStringLiteral("inserted_at"));
        const auto msid = listen.value(QStringLiteral("recording_msid"));
        // Keep the coordinate stable across retries with new MBID mapping.
        const QJsonObject coordinate{
            {QStringLiteral("at"), listenedAt},
            {QStringLiteral("inserted_at"), insertedAt},
            {QStringLiteral("recording_msid"), msid},
            {QStringLiteral("artist"), row.artist}, {QStringLiteral("title"), row.title},
            {QStringLiteral("album"), row.album}
        };
        row.fingerprint = QCryptographicHash::hash(QJsonDocument(coordinate).toJson(QJsonDocument::Compact),
            QCryptographicHash::Sha256);

        QJsonObject evidence{{QStringLiteral("listened_at"), listenedAt}};
        const auto copyScalar = [&evidence](const QString &key, const QJsonValue &value) {
            if (value.isString() || value.isDouble() || value.isNull()) evidence.insert(key, value);
        };
        copyScalar(QStringLiteral("listen_id"), providerId);
        copyScalar(QStringLiteral("inserted_at"), insertedAt);
        copyScalar(QStringLiteral("recording_msid"), msid);
        copyScalar(QStringLiteral("artist_name"), metadata.value(QStringLiteral("artist_name")));
        copyScalar(QStringLiteral("track_name"), metadata.value(QStringLiteral("track_name")));
        copyScalar(QStringLiteral("release_name"), metadata.value(QStringLiteral("release_name")));
        copyScalar(QStringLiteral("recording_mbid"), mapping.value(QStringLiteral("recording_mbid")));
        row.evidence = QJsonDocument(evidence).toJson(QJsonDocument::Compact);

        page.listens.push_back(row);
    }
    return page;
}

TokenValidation parseTokenValidation(const QByteArray &json)
{
    TokenValidation result;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isObject()) {
        return result;
    }
    const QJsonObject object = doc.object();
    result.valid = object.value(QStringLiteral("valid")).toBool();
    result.username = object.value(QStringLiteral("user_name")).toString().trimmed();
    return result;
}

ListenCount parseListenCount(const QByteArray &json)
{
    ListenCount result;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isObject()) {
        return result;
    }
    const QJsonValue payloadValue = doc.object().value(QStringLiteral("payload"));
    if (!payloadValue.isObject()) {
        return result;
    }
    const QJsonObject payload = payloadValue.toObject();
    if (!payload.contains(QStringLiteral("count"))) {
        return result;
    }
    result.ok = true;
    result.count = toLongLong(payload.value(QStringLiteral("count")));
    return result;
}

LastFmTopTracksPage parseLastFmTopTracks(const QByteArray &json)
{
    LastFmTopTracksPage page;
    const QJsonDocument doc = QJsonDocument::fromJson(json);
    if (!doc.isObject()) {
        return page;
    }
    const QJsonObject root = doc.object();

    // Error envelope: {"error": <code>, "message": "..."}.
    if (root.contains(QStringLiteral("error"))) {
        page.errorCode = toInt(root.value(QStringLiteral("error")));
        page.errorMessage = root.value(QStringLiteral("message")).toString();
        return page;
    }

    const QJsonValue topTracksValue = root.value(QStringLiteral("toptracks"));
    if (!topTracksValue.isObject()) {
        return page;
    }
    const QJsonObject topTracks = topTracksValue.toObject();
    page.ok = true;

    const QJsonObject attr = topTracks.value(QStringLiteral("@attr")).toObject();
    page.page = toInt(attr.value(QStringLiteral("page")));
    page.totalPages = toInt(attr.value(QStringLiteral("totalPages")));

    // A single-track page delivers `track` as an object, not an array.
    const QJsonValue trackValue = topTracks.value(QStringLiteral("track"));
    QJsonArray tracks;
    if (trackValue.isArray()) {
        tracks = trackValue.toArray();
    } else if (trackValue.isObject()) {
        tracks.append(trackValue);
    }

    for (const QJsonValue &entry : tracks) {
        const QJsonObject track = entry.toObject();
        LastFmTrack row;
        row.title = track.value(QStringLiteral("name")).toString().trimmed();
        row.count = toLongLong(track.value(QStringLiteral("playcount")));
        row.mbRecordingId = track.value(QStringLiteral("mbid")).toString().trimmed();
        row.artist = track.value(QStringLiteral("artist")).toObject()
                         .value(QStringLiteral("name")).toString().trimmed();
        if (row.artist.isEmpty() || row.title.isEmpty()) {
            continue;
        }
        page.tracks.push_back(row);
    }
    return page;
}

} // namespace BackfillParse
