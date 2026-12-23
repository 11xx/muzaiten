#include "reco/ArtistRadio.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

constexpr double kMinimumCentroidNorm = 1e-12;

int trackYear(const Track &track)
{
    const QString date = !track.originalDate.isEmpty() ? track.originalDate : track.date;
    if (date.size() < 4) {
        return 0;
    }
    bool ok = false;
    const int year = QStringView(date).left(4).toInt(&ok);
    return ok ? year : 0;
}

qint64 trackAffinityScore(const Track &track, const QHash<QString, TrackScorer::Affinity> &affinities)
{
    const TrackScorer::Affinity affinity = affinities.value(track.path);
    return qint64{affinity.finished} + affinity.listenCount + affinity.playEvents
        + affinity.baselineMax - affinity.skipped;
}

bool morePreferredTrack(const Track &left, const Track &right,
                        const QHash<QString, TrackScorer::Affinity> &affinities)
{
    if (left.effectiveRating0To100 != right.effectiveRating0To100) {
        return left.effectiveRating0To100 > right.effectiveRating0To100;
    }
    if (left.effectiveRating0To100 >= 0 && left.hasUserRating != right.hasUserRating) {
        return left.hasUserRating;
    }
    const auto leftAffinity = trackAffinityScore(left, affinities);
    const auto rightAffinity = trackAffinityScore(right, affinities);
    if (leftAffinity != rightAffinity) {
        return leftAffinity > rightAffinity;
    }
    return left.path < right.path;
}

QString deduplicationSongKey(const Track &track, const QString &resolvedSongKey)
{
    if (resolvedSongKey.isEmpty()) {
        return {};
    }
    const bool hasExplicitIdentity = !track.musicBrainz.recordingId.isEmpty()
        || !track.title.trimmed().isEmpty()
        || (track.localCatalogue && !track.localCatalogue->canonicalRecording.isEmpty());
    return hasExplicitIdentity ? resolvedSongKey : QString{};
}

} // namespace

namespace ArtistRadio {

AudioCentroidBuilder::AudioCentroidBuilder(int expectedDimension, int maxGroups)
    : m_targetDimension(std::max(0, expectedDimension))
    , m_maxGroups(std::max(0, maxGroups))
{
}

bool AudioCentroidBuilder::isFull() const
{
    return m_contentGroupIds.size() >= m_maxGroups;
}

bool AudioCentroidBuilder::addTrack(const Track &track,
                                    qint64 contentGroupId,
                                    const QVector<float> &embedding,
                                    const QString &resolvedSongKey)
{
    if (isFull() || contentGroupId < 0 || m_seenGroups.contains(contentGroupId) || embedding.isEmpty()) {
        return false;
    }
    const QString songKey = deduplicationSongKey(track, resolvedSongKey);
    if (!songKey.isEmpty() && m_seenSongKeys.contains(songKey)) {
        return false;
    }
    if (m_targetDimension > 0 && embedding.size() != m_targetDimension) {
        return false;
    }

    double normSq = 0.0;
    for (float value : embedding) {
        if (!std::isfinite(value)) {
            return false;
        }
        const double component = static_cast<double>(value);
        normSq += component * component;
    }
    if (!(normSq > 0.0) || !std::isfinite(normSq)) {
        return false;
    }
    const double norm = std::sqrt(normSq);
    if (!(norm > 0.0) || !std::isfinite(norm)) {
        return false;
    }

    if (m_targetDimension <= 0) {
        m_targetDimension = static_cast<int>(embedding.size());
    }
    if (m_sum.isEmpty()) {
        m_sum.resize(embedding.size(), 0.0);
    }
    for (qsizetype i = 0; i < embedding.size(); ++i) {
        m_sum[i] += static_cast<double>(embedding.at(i)) / norm;
    }

    m_seenGroups.insert(contentGroupId);
    if (!songKey.isEmpty()) {
        m_seenSongKeys.insert(songKey);
    }
    m_contentGroupIds.push_back(contentGroupId);
    if (m_primaryPath.isEmpty()) {
        m_primaryPath = track.path;
    }
    return true;
}

AudioCentroid AudioCentroidBuilder::finish() const
{
    if (m_sum.isEmpty() || m_contentGroupIds.isEmpty()) {
        return {};
    }

    const double count = static_cast<double>(m_contentGroupIds.size());
    double normSq = 0.0;
    for (double value : m_sum) {
        const double mean = value / count;
        normSq += mean * mean;
    }
    const double norm = std::sqrt(normSq);
    if (!(norm > kMinimumCentroidNorm) || !std::isfinite(norm)) {
        return {};
    }

    AudioCentroid centroid;
    centroid.vector.reserve(m_sum.size());
    for (double value : m_sum) {
        const float component = static_cast<float>((value / count) / norm);
        if (!std::isfinite(component)) {
            return {};
        }
        centroid.vector.push_back(component);
    }
    centroid.contentGroupIds = m_contentGroupIds;
    centroid.primaryPath = m_primaryPath;
    return centroid;
}

QStringList aggregateSeedGenres(const QVector<QPair<QString, int>> &genreCounts,
                                const QHash<QString, QString> &aliases,
                                const QSet<QString> &ignored,
                                int cap)
{
    std::unordered_map<std::string, std::string> nativeAliases;
    nativeAliases.reserve(static_cast<std::size_t>(aliases.size()));
    for (auto it = aliases.cbegin(); it != aliases.cend(); ++it) {
        nativeAliases.emplace(it.key().toStdString(), it.value().toStdString());
    }
    QHash<QString, int> canonicalCounts;
    for (const auto &[genre, count] : genreCounts) {
        const std::string canonicalStd = GenreTags::canonical(genre.toStdString(), nativeAliases);
        const QString canonical = QString::fromStdString(canonicalStd);
        if (canonical.isEmpty() || GenreTags::isNonGenre(canonicalStd) || ignored.contains(canonical) || count <= 0) {
            continue;
        }
        canonicalCounts[canonical] += count;
    }

    QVector<QPair<QString, int>> ordered;
    ordered.reserve(canonicalCounts.size());
    for (auto it = canonicalCounts.cbegin(); it != canonicalCounts.cend(); ++it) {
        ordered.push_back({it.key(), it.value()});
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto &left, const auto &right) {
        if (left.second != right.second) {
            return left.second > right.second;
        }
        return left.first < right.first;
    });

    QStringList genres;
    const int limit = std::min(std::max(0, cap), static_cast<int>(ordered.size()));
    genres.reserve(limit);
    for (int i = 0; i < limit; ++i) {
        genres.push_back(ordered.at(i).first);
    }
    return genres;
}

int medianTrackYear(const QVector<Track> &tracks)
{
    QVector<int> years;
    years.reserve(tracks.size());
    for (const Track &track : tracks) {
        const int year = trackYear(track);
        if (year > 0) {
            years.push_back(year);
        }
    }
    if (years.isEmpty()) {
        return 0;
    }
    std::sort(years.begin(), years.end());
    const int mid = static_cast<int>(years.size() / 2);
    if (years.size() % 2 == 1) {
        return years.at(mid);
    }
    return (years.at(mid - 1) + years.at(mid)) / 2;
}

Track representativeTrack(const QVector<Track> &tracks,
                          const QHash<QString, TrackScorer::Affinity> &affinities)
{
    if (tracks.isEmpty()) {
        return {};
    }

    const auto lessPreferred = [&affinities](const Track &left, const Track &right) {
        return morePreferredTrack(right, left, affinities);
    };
    return *std::max_element(tracks.cbegin(), tracks.cend(), lessPreferred);
}

QVector<Track> rankedEligibleTracks(const QVector<Track> &tracks,
                                    const QHash<QString, TrackScorer::Affinity> &affinities,
                                    const QSet<QString> &excludedPaths)
{
    QVector<Track> eligible;
    eligible.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (track.path.isEmpty() || track.hasServiceSource() || excludedPaths.contains(track.path)) {
            continue;
        }
        eligible.push_back(track);
    }
    std::sort(eligible.begin(), eligible.end(), [&affinities](const Track &left, const Track &right) {
        return morePreferredTrack(left, right, affinities);
    });
    return eligible;
}

AudioCentroid aggregateAudioCentroid(const QVector<Track> &tracks,
                                     const QHash<QString, TrackScorer::Affinity> &affinities,
                                     const QHash<QString, qint64> &contentGroupsByPath,
                                     const QHash<qint64, QVector<float>> &embeddingsByGroup,
                                     const QSet<QString> &excludedPaths,
                                     const QHash<QString, QString> &resolvedSongKeys,
                                     int expectedDimension,
                                     int maxGroups)
{
    const QVector<Track> ranked = rankedEligibleTracks(tracks, affinities, excludedPaths);
    AudioCentroidBuilder builder(expectedDimension, maxGroups);
    for (const Track &track : ranked) {
        if (builder.isFull()) {
            break;
        }
        const qint64 groupId = contentGroupsByPath.value(track.path, -1);
        if (groupId < 0) {
            continue;
        }
        const auto embeddingIt = embeddingsByGroup.constFind(groupId);
        if (embeddingIt == embeddingsByGroup.cend()) {
            continue;
        }
        builder.addTrack(track, groupId, embeddingIt.value(), resolvedSongKeys.value(track.path));
    }
    return builder.finish();
}

TrackScorer::Candidate syntheticSeedCandidate(const QString &artistName,
                                              const QStringList &genresFolded,
                                              int year,
                                              qint64 contentGroupId,
                                              QVector<float> audioCentroid)
{
    TrackScorer::Candidate seed;
    seed.artistFolded = FoldKey::fold(artistName);
    seed.genresFolded = genresFolded;
    seed.year = year;
    seed.contentGroupId = contentGroupId;
    seed.audioCentroid = std::move(audioCentroid);
    return seed;
}

} // namespace ArtistRadio
