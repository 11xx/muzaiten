#pragma once

#include "core/Track.h"
#include "reco/TrackScorer.h"

#include <QHash>
#include <QPair>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

namespace ArtistRadio {

constexpr int kArtistSeedGenreCap = 4;
constexpr int kArtistSeedAudioGroupCap = 8;

struct AudioCentroid {
    QVector<float> vector;              // L2-normalized mean of contributing unit vectors; empty on fallback
    QVector<qint64> contentGroupIds;    // Distinct contributing audio groups in preference order
    QString primaryPath;                // Highest-ranked contributing track path
};

// Incremental accumulator for an artist's multi-recording CLAP audio centroid.
// Accepts eligible tracks in deterministic preference order, deduplicating by
// audio content group (and song identity when present), unit-normalizing each
// valid compatible vector before averaging, and capping at `maxGroups`.
class AudioCentroidBuilder final {
public:
    explicit AudioCentroidBuilder(int expectedDimension = 0,
                                  int maxGroups = kArtistSeedAudioGroupCap);

    bool isFull() const;
    int groupCount() const { return static_cast<int>(m_contentGroupIds.size()); }
    bool addTrack(const Track &track,
                  qint64 contentGroupId,
                  const QVector<float> &embedding,
                  const QString &resolvedSongKey = {});
    AudioCentroid finish() const;

private:
    int m_targetDimension = 0;
    int m_maxGroups = kArtistSeedAudioGroupCap;
    QVector<double> m_sum;
    QVector<qint64> m_contentGroupIds;
    QSet<qint64> m_seenGroups;
    QSet<QString> m_seenSongKeys;
    QString m_primaryPath;
};

QStringList aggregateSeedGenres(const QVector<QPair<QString, int>> &genreCounts,
                                const QHash<QString, QString> &aliases,
                                const QSet<QString> &ignored,
                                int cap = kArtistSeedGenreCap);

int medianTrackYear(const QVector<Track> &tracks);

Track representativeTrack(const QVector<Track> &tracks,
                          const QHash<QString, TrackScorer::Affinity> &affinities);

// Returns eligible local tracks ordered deterministically by rating (explicit
// user ratings break ties among rated tracks), listening affinity, and path.
QVector<Track> rankedEligibleTracks(const QVector<Track> &tracks,
                                    const QHash<QString, TrackScorer::Affinity> &affinities,
                                    const QSet<QString> &excludedPaths = {});

// Builds an L2-normalized audio centroid from up to `maxGroups` distinct
// eligible analyzed artist audio groups. Invalid, zero-norm, or dimension-
// incompatible embeddings are skipped; an empty centroid signals fallback.
AudioCentroid aggregateAudioCentroid(const QVector<Track> &tracks,
                                     const QHash<QString, TrackScorer::Affinity> &affinities,
                                     const QHash<QString, qint64> &contentGroupsByPath,
                                     const QHash<qint64, QVector<float>> &embeddingsByGroup,
                                     const QSet<QString> &excludedPaths = {},
                                     const QHash<QString, QString> &resolvedSongKeys = {},
                                     int expectedDimension = 0,
                                     int maxGroups = kArtistSeedAudioGroupCap);

TrackScorer::Candidate syntheticSeedCandidate(const QString &artistName,
                                              const QStringList &genresFolded,
                                              int year,
                                              qint64 contentGroupId = -1,
                                              QVector<float> audioCentroid = {});

} // namespace ArtistRadio
