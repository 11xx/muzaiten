#include "reco/ArtistRadio.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <utility>

namespace {

constexpr double kMinimumCentroidNorm = 1e-12;

std::int64_t trackAffinityScore(
    const Track &track,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities)
{
    const auto it = affinities.find(track.path);
    if (it == affinities.end()) {
        return 0;
    }
    const TrackScorer::Affinity &affinity = it->second;
    return std::int64_t{affinity.finished} + affinity.listenCount + affinity.playEvents
        + affinity.baselineMax - affinity.skipped;
}

bool morePreferredTrack(const Track &left, const Track &right,
                        const std::unordered_map<std::string, TrackScorer::Affinity> &affinities)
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

std::string deduplicationSongKey(const Track &track, const std::string &resolvedSongKey)
{
    if (resolvedSongKey.empty()) {
        return {};
    }
    const bool hasExplicitIdentity = !track.musicBrainz.recordingId.empty()
        || !muzaiten::native::trimUnicode(track.title).empty()
        || (track.localCatalogue && !track.localCatalogue->canonicalRecording.empty());
    return hasExplicitIdentity ? resolvedSongKey : std::string{};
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
    return static_cast<int>(m_contentGroupIds.size()) >= m_maxGroups;
}

bool AudioCentroidBuilder::addTrack(const Track &track,
                                    std::int64_t contentGroupId,
                                    const std::vector<float> &embedding,
                                    const std::string &resolvedSongKey)
{
    if (isFull() || contentGroupId < 0 || m_seenGroups.contains(contentGroupId) || embedding.empty()) {
        return false;
    }
    const std::string songKey = deduplicationSongKey(track, resolvedSongKey);
    if (!songKey.empty() && m_seenSongKeys.contains(songKey)) {
        return false;
    }
    if (m_targetDimension > 0 && static_cast<int>(embedding.size()) != m_targetDimension) {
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
    if (m_sum.empty()) {
        m_sum.resize(embedding.size(), 0.0);
    }
    for (std::size_t i = 0; i < embedding.size(); ++i) {
        m_sum[i] += static_cast<double>(embedding[i]) / norm;
    }

    m_seenGroups.insert(contentGroupId);
    if (!songKey.empty()) {
        m_seenSongKeys.insert(songKey);
    }
    m_contentGroupIds.push_back(contentGroupId);
    if (m_primaryPath.empty()) {
        m_primaryPath = track.path;
    }
    return true;
}

AudioCentroid AudioCentroidBuilder::finish() const
{
    if (m_sum.empty() || m_contentGroupIds.empty()) {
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

std::vector<std::string> aggregateSeedGenres(
    const std::vector<std::pair<std::string, int>> &genreCounts,
    const std::unordered_map<std::string, std::string> &aliases,
    const std::unordered_set<std::string> &ignored,
    int cap)
{
    std::unordered_map<std::string, int> canonicalCounts;
    for (const auto &[genre, count] : genreCounts) {
        const std::string canonical = GenreTags::canonical(genre, aliases);
        if (canonical.empty() || GenreTags::isNonGenre(canonical) || ignored.contains(canonical) || count <= 0) {
            continue;
        }
        canonicalCounts[canonical] += count;
    }

    std::vector<std::pair<std::string, int>> ordered;
    ordered.reserve(canonicalCounts.size());
    for (const auto &[genre, count] : canonicalCounts) {
        ordered.emplace_back(genre, count);
    }
    std::sort(ordered.begin(), ordered.end(), [](const auto &left, const auto &right) {
        if (left.second != right.second) {
            return left.second > right.second;
        }
        return left.first < right.first;
    });

    std::vector<std::string> genres;
    const std::size_t limit = std::min(static_cast<std::size_t>(std::max(0, cap)), ordered.size());
    genres.reserve(limit);
    for (std::size_t i = 0; i < limit; ++i) {
        genres.push_back(ordered[i].first);
    }
    return genres;
}

int trackYear(const Track &track)
{
    for (const std::string &date : {track.originalDate, track.date}) {
        const std::string trimmed = muzaiten::native::trimUnicode(date);
        if (trimmed.size() < 4) continue;
        int year = 0;
        const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + 4, year);
        if (ec == std::errc{} && ptr == trimmed.data() + 4 && year > 0) {
            return year;
        }
    }
    return 0;
}

int medianTrackYear(const std::vector<Track> &tracks)
{
    std::vector<int> years;
    years.reserve(tracks.size());
    for (const Track &track : tracks) {
        const int year = trackYear(track);
        if (year > 0) {
            years.push_back(year);
        }
    }
    if (years.empty()) {
        return 0;
    }
    std::sort(years.begin(), years.end());
    const std::size_t mid = years.size() / 2;
    if (years.size() % 2 == 1) {
        return years[mid];
    }
    return (years[mid - 1] + years[mid]) / 2;
}

Track representativeTrack(const std::vector<Track> &tracks,
                          const std::unordered_map<std::string, TrackScorer::Affinity> &affinities)
{
    if (tracks.empty()) {
        return {};
    }

    const auto lessPreferred = [&affinities](const Track &left, const Track &right) {
        return morePreferredTrack(right, left, affinities);
    };
    return *std::max_element(tracks.cbegin(), tracks.cend(), lessPreferred);
}

std::vector<Track> rankedEligibleTracks(
    const std::vector<Track> &tracks,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_set<std::string> &excludedPaths)
{
    std::vector<Track> eligible;
    eligible.reserve(tracks.size());
    for (const Track &track : tracks) {
        if (track.path.empty() || track.hasServiceSource() || excludedPaths.contains(track.path)) {
            continue;
        }
        eligible.push_back(track);
    }
    std::sort(eligible.begin(), eligible.end(), [&affinities](const Track &left, const Track &right) {
        return morePreferredTrack(left, right, affinities);
    });
    return eligible;
}

AudioCentroid aggregateAudioCentroid(
    const std::vector<Track> &tracks,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::unordered_map<std::string, std::int64_t> &contentGroupsByPath,
    const std::unordered_map<std::int64_t, std::vector<float>> &embeddingsByGroup,
    const std::unordered_set<std::string> &excludedPaths,
    const std::unordered_map<std::string, std::string> &resolvedSongKeys,
    int expectedDimension,
    int maxGroups)
{
    const std::vector<Track> ranked = rankedEligibleTracks(tracks, affinities, excludedPaths);
    AudioCentroidBuilder builder(expectedDimension, maxGroups);
    for (const Track &track : ranked) {
        if (builder.isFull()) {
            break;
        }
        const auto git = contentGroupsByPath.find(track.path);
        if (git == contentGroupsByPath.end() || git->second < 0) {
            continue;
        }
        const std::int64_t groupId = git->second;
        const auto embeddingIt = embeddingsByGroup.find(groupId);
        if (embeddingIt == embeddingsByGroup.end()) {
            continue;
        }
        const auto sit = resolvedSongKeys.find(track.path);
        const std::string songKey = sit != resolvedSongKeys.end() ? sit->second : std::string{};
        builder.addTrack(track, groupId, embeddingIt->second, songKey);
    }
    return builder.finish();
}

TrackScorer::Candidate syntheticSeedCandidate(const std::string &artistName,
                                              const std::vector<std::string> &genresFolded,
                                              int year,
                                              std::int64_t contentGroupId,
                                              std::vector<float> audioCentroid)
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
