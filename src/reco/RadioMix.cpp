#include "reco/RadioMix.h"

#include "native/Utf8.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <unordered_set>

namespace {

// Rediscovery starts strict so the mode feels meaningfully dormant; relaxing to
// 90 days only prevents small libraries from ending up empty.
constexpr int kRediscoveryLovedRating = 70;
constexpr int kRediscoveryAffinitySignal = 5;
constexpr int kRediscoveryStrictDays = 180;
constexpr int kRediscoveryRelaxedDays = 90;
constexpr std::size_t kRediscoveryRelaxThreshold = 50;

// Deep cuts are rare tracks from artists with real listening evidence. Artist
// affinity intentionally ignores local finished events and uses listen-count
// style totals so imported history can establish artist preference.
constexpr int kDeepCutsLikedArtistRating = 80;
constexpr int kDeepCutsMaxOwnPlays = 2;
constexpr int kDeepCutsMaxSkips = 0;
constexpr int kDeepCutsRejectRatingBelow = 40;

int rediscoverySignal(const TrackScorer::Affinity &affinity)
{
    return affinity.listenCount + affinity.baselineMax + affinity.finished;
}

int artistAffinitySignal(const TrackScorer::Affinity &affinity)
{
    return affinity.listenCount + affinity.baselineMax;
}

int ownPlaySignal(const TrackScorer::Affinity &affinity)
{
    return affinity.listenCount + affinity.baselineMax + affinity.finished;
}

std::int64_t secondsForDays(int days)
{
    return static_cast<std::int64_t>(days) * 24 * 60 * 60;
}

TrackScorer::Affinity lookupAffinity(
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    const std::string &path)
{
    const auto it = affinities.find(path);
    return it != affinities.end() ? it->second : TrackScorer::Affinity{};
}

std::vector<TrackScorer::Candidate> filterRediscovery(
    const std::vector<TrackScorer::Candidate> &candidates,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    std::int64_t nowSecs,
    int minimumAgeDays)
{
    std::vector<TrackScorer::Candidate> filtered;
    filtered.reserve(candidates.size());
    for (const TrackScorer::Candidate &candidate : candidates) {
        const TrackScorer::Affinity affinity = lookupAffinity(affinities, candidate.path);
        if (RadioMix::isRediscoveryCandidate(candidate, affinity, nowSecs, minimumAgeDays)) {
            filtered.push_back(candidate);
        }
    }
    return filtered;
}

std::unordered_map<std::string, bool> likedArtistsForDeepCuts(
    const std::vector<TrackScorer::Candidate> &candidates,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities)
{
    std::unordered_map<std::string, int> artistScores;
    std::unordered_set<std::string> ratedLovedArtists;
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (candidate.artistFolded.empty()) {
            continue;
        }
        artistScores[candidate.artistFolded] += artistAffinitySignal(lookupAffinity(affinities, candidate.path));
        if (candidate.hasUserRating && candidate.effectiveRating0To100 >= kDeepCutsLikedArtistRating) {
            ratedLovedArtists.insert(candidate.artistFolded);
        }
    }

    std::vector<int> positiveScores;
    positiveScores.reserve(artistScores.size());
    for (const auto &[artist, score] : artistScores) {
        if (score > 0) {
            positiveScores.push_back(score);
        }
    }
    std::sort(positiveScores.begin(), positiveScores.end(), std::greater<>());

    int topDecileThreshold = std::numeric_limits<int>::max();
    if (!positiveScores.empty()) {
        const std::size_t topCount = std::max<std::size_t>(1, (positiveScores.size() + 9) / 10);
        topDecileThreshold = positiveScores[topCount - 1];
    }

    std::unordered_map<std::string, bool> likedArtists;
    likedArtists.reserve(artistScores.size() + ratedLovedArtists.size());
    for (const auto &[artist, score] : artistScores) {
        if (score > 0 && score >= topDecileThreshold) {
            likedArtists[artist] = true;
        }
    }
    for (const std::string &artist : ratedLovedArtists) {
        likedArtists[artist] = true;
    }
    return likedArtists;
}

std::vector<TrackScorer::Candidate> filterDeepCuts(
    const std::vector<TrackScorer::Candidate> &candidates,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities)
{
    const std::unordered_map<std::string, bool> likedArtists = likedArtistsForDeepCuts(candidates, affinities);

    std::vector<TrackScorer::Candidate> filtered;
    filtered.reserve(candidates.size());
    for (const TrackScorer::Candidate &candidate : candidates) {
        if (RadioMix::isDeepCutCandidate(candidate, likedArtists, affinities)) {
            filtered.push_back(candidate);
        }
    }
    return filtered;
}

} // namespace

namespace RadioMix {

std::optional<Mode> modeFromString(std::string_view mode)
{
    const std::string normalized = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(mode));
    if (normalized == "rediscovery") {
        return Mode::Rediscovery;
    }
    if (normalized == "deepcuts") {
        return Mode::DeepCuts;
    }
    return std::nullopt;
}

std::vector<TrackScorer::Candidate> filterCandidates(
    Mode mode,
    const std::vector<TrackScorer::Candidate> &candidates,
    const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
    std::int64_t nowSecs)
{
    switch (mode) {
    case Mode::Rediscovery: {
        const std::vector<TrackScorer::Candidate> strict =
            filterRediscovery(candidates, affinities, nowSecs, kRediscoveryStrictDays);
        if (strict.size() >= kRediscoveryRelaxThreshold) {
            return strict;
        }
        return filterRediscovery(candidates, affinities, nowSecs, kRediscoveryRelaxedDays);
    }
    case Mode::DeepCuts:
        return filterDeepCuts(candidates, affinities);
    }
    return {};
}

bool isRediscoveryCandidate(const TrackScorer::Candidate &candidate,
                            const TrackScorer::Affinity &affinity,
                            std::int64_t nowSecs,
                            int minimumAgeDays)
{
    const bool lovedByRating =
        candidate.hasUserRating && candidate.effectiveRating0To100 >= kRediscoveryLovedRating;
    const bool lovedByAffinity = rediscoverySignal(affinity) >= kRediscoveryAffinitySignal;
    if (!lovedByRating && !lovedByAffinity) {
        return false;
    }
    if (affinity.lastPlayedAtSecs <= 0) {
        return false;
    }
    return nowSecs - affinity.lastPlayedAtSecs >= secondsForDays(minimumAgeDays);
}

bool isDeepCutCandidate(const TrackScorer::Candidate &candidate,
                        const std::unordered_map<std::string, bool> &likedArtists,
                        const std::unordered_map<std::string, TrackScorer::Affinity> &affinities)
{
    if (candidate.artistFolded.empty()) {
        return false;
    }
    const auto lit = likedArtists.find(candidate.artistFolded);
    if (lit == likedArtists.end() || !lit->second) {
        return false;
    }
    const TrackScorer::Affinity affinity = lookupAffinity(affinities, candidate.path);
    if (ownPlaySignal(affinity) > kDeepCutsMaxOwnPlays) {
        return false;
    }
    if (affinity.skipped > kDeepCutsMaxSkips) {
        return false;
    }
    return candidate.effectiveRating0To100 < 0
        || candidate.effectiveRating0To100 >= kDeepCutsRejectRatingBelow;
}

} // namespace RadioMix
