#pragma once

#include "mpd/MpdTrack.h"

#include <QString>
#include <QVector>

#include <tuple>
#include <variant>

namespace MpdCatalogue {

inline constexpr qsizetype batchRows = 512;
inline constexpr qsizetype batchBytes = 1024 * 1024;

struct Stage {
    QString batch;
    QVector<MpdTrack> tracks;
};

struct Publish {
    QString batch;
    QString source;
    QString musicDirectory;
    QString configPath;
};

struct Prune {};

using Step = std::variant<Stage, Publish, Prune>;

inline auto fields(const MpdTrack &track)
{
    return std::tie(track.uri, track.title, track.artistName, track.albumArtistName, track.albumTitle,
        track.trackNumber, track.discNumber, track.durationMs, track.date, track.musicBrainz.artistId,
        track.musicBrainz.albumArtistId, track.musicBrainz.releaseId, track.musicBrainz.recordingId,
        track.musicBrainz.trackId);
}

// A UTF-16 code unit needs at most three bytes when stored as UTF-8.
inline qsizetype fieldBytes(const QString &value) { return value.size() * 3; }
inline qsizetype fieldBytes(qint64) { return sizeof(qint64); }

inline qsizetype bytes(const MpdTrack &track)
{
    return std::apply([](const auto &...field) { return (fieldBytes(field) + ...); }, fields(track));
}

}
