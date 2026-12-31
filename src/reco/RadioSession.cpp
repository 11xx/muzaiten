#include "reco/RadioSession.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <numeric>
#include <random>
#include <string>
#include <string_view>
#include <utility>

namespace {

using muzaiten::native::Json;

// Exploration smoothly scales both the candidate window width (3..25) and the
// Boltzmann softmax temperature (0.15..2.00).
int effectiveTopKForExploration(int exploration0To100)
{
    const double e = static_cast<double>(std::clamp(exploration0To100, 0, 100)) / 100.0;
    return std::clamp(static_cast<int>(std::lround(3.0 + e * 22.0)), 3, 25);
}

double softmaxTemperatureForExploration(int exploration0To100)
{
    const double e = static_cast<double>(std::clamp(exploration0To100, 0, 100)) / 100.0;
    return 0.15 + 1.85 * e * e;
}

std::unordered_set<std::string> recentArtistTokens(const std::vector<std::string> &recentArtists)
{
    std::unordered_set<std::string> tokens;
    for (const std::string &artist : recentArtists) {
        for (const std::string &token : FoldKey::artistTokens(artist)) {
            tokens.insert(token);
        }
    }
    return tokens;
}

// Hard sequencing throttles (enforced before scoring, not as score terms).
constexpr int kThrottleArtists = 3;   // no artist within the last 3 picks/plays
constexpr int kAlbumCap = 2;          // at most 2 tracks per album per session
// Caps failed resolver lookups per nextTracks() call so an unresolvable pool
// cannot stall the runtime thread with unbounded work.
constexpr int kMaxFailedResolutionsPerCall = 64;
// Mirrors ListenTracker::maxRequiredListenMs / the CASE in
// ListenHistoryStore::trackAffinities: the scrobble threshold is half a
// track's duration, capped at 4 minutes for very long tracks.
constexpr std::int64_t kMaxScrobbleThresholdMs = 4 * 60 * 1000;
// How many recent songs speak for and against a direction, how fast a skip fades
// with each later song, and what a full match with the skipped songs costs.
constexpr std::size_t kMaximumOutcomes = 24;
constexpr double kSkipFade = 0.9;
constexpr double kSkipDirectionPenalty = 1.0;
constexpr double kSkipGenrePenalty = 1.0;
constexpr double kSkipArtistPenalty = 0.5;
constexpr double kMaximumSkipPenalty = 2.0;
// Skips needed for half of the full trust in a direction.
constexpr double kSkipTrustHalf = 2.0;
constexpr std::string_view kSkipLeanComponent = "session skips";
constexpr double kAnchorContextHalfLifePicks = 8.0;
constexpr double kConfirmedContextDecayPicks = 3.0;
constexpr double kPendingContextWeight = 0.5;
// Entries below this weight cannot change a normalized context observably.
constexpr double kConfirmedContextMinimumWeight = 1e-6;
// 60 entries keep the oldest weight at 2^(-59/3), above the pruning threshold.
constexpr std::size_t kConfirmedContextMaximumEntries = 60;
constexpr int kMaximumCandidateYear = 9999;
constexpr double kMaximumCandidateTempoBpm = 1000.0;
constexpr double kMaximumCandidateEnergy = 1.0;
constexpr std::uint64_t kOwnedRngMultiplier = 2685821657736338717ULL;

std::mt19937_64 &threadLocalRng()
{
    thread_local std::mt19937_64 engine = [] {
        std::uint64_t seed = 0x9e3779b97f4a7c15ULL;
        const auto bytes = muzaiten::native::randomBytes(sizeof(seed));
        if (bytes.size() == sizeof(seed)) {
            std::memcpy(&seed, bytes.data(), sizeof(seed));
        }
        return std::mt19937_64(seed);
    }();
    return engine;
}

std::uint64_t drawExternalU64(std::mt19937_64 *rng)
{
    return (rng != nullptr ? *rng : threadLocalRng())();
}

double drawExternalDouble(std::mt19937_64 *rng)
{
    constexpr double kUnit = 1.0 / 9007199254740992.0;
    return static_cast<double>(drawExternalU64(rng) >> 11) * kUnit;
}

// Keep only the most recent `limit` entries of a consecutive-deduped artist list.
void pushRecentArtist(std::vector<std::string> &artists, const std::string &folded, int limit)
{
    if (folded.empty()) {
        return;
    }
    if (artists.empty() || artists.back() != folded) {
        artists.push_back(folded);
    }
    while (static_cast<int>(artists.size()) > limit) {
        artists.erase(artists.begin());
    }
}

bool parseInt64Base(std::string_view text, std::int64_t &out, int base = 10) noexcept
{
    if (text.empty()) return false;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out, base);
    return ec == std::errc{} && ptr == end;
}

bool parseUint64Base(std::string_view text, std::uint64_t &out, int base = 10) noexcept
{
    if (text.empty()) return false;
    const char *begin = text.data();
    const char *end = begin + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, out, base);
    return ec == std::errc{} && ptr == end;
}

Json stringListToJson(const std::vector<std::string> &strings)
{
    Json json = Json::array();
    for (const std::string &value : strings) {
        json.push_back(value);
    }
    return json;
}

std::vector<std::string> stringListFromJson(const Json *value);

std::vector<std::string> informativeGenres(const std::vector<std::string> &genres)
{
    return GenreTags::informative(genres);
}

Json candidateToJson(const TrackScorer::Candidate &candidate, const std::string &sourcePath)
{
    return Json{
        {"path", candidate.path},
        {"contentGroupId", std::to_string(candidate.contentGroupId)},
        {"songKey", candidate.songKey},
        {"artistFolded", candidate.artistFolded},
        {"albumKey", candidate.albumKey},
        {"genresFolded", stringListToJson(informativeGenres(candidate.genresFolded))},
        {"year", candidate.year},
        {"tempoBpm", candidate.tempoBpm},
        {"energy", candidate.energy},
        {"effectiveRating0To100", candidate.effectiveRating0To100},
        {"hasUserRating", candidate.hasUserRating},
        {"sourcePath", sourcePath},
    };
}

bool int64NumberFromJson(const Json &value, std::int64_t minimum, std::int64_t maximum,
                         std::int64_t *result)
{
    if (result == nullptr || !value.is_number()) {
        return false;
    }
    if (value.is_number_integer()) {
        const std::int64_t n = value.get<std::int64_t>();
        if (n < minimum || n > maximum) return false;
        *result = n;
        return true;
    }
    if (value.is_number_unsigned()) {
        const auto u = value.get<std::uint64_t>();
        if (maximum < 0 || u > static_cast<std::uint64_t>(maximum)) return false;
        const auto n = static_cast<std::int64_t>(u);
        if (n < minimum) return false;
        *result = n;
        return true;
    }
    const double number = value.get<double>();
    if (!std::isfinite(number) || std::trunc(number) != number) {
        return false;
    }
    const long double widened = static_cast<long double>(number);
    if (widened < static_cast<long double>(minimum)
        || (maximum == std::numeric_limits<std::int64_t>::max()
            ? number >= std::ldexp(1.0, 63)
            : widened > static_cast<long double>(maximum))) {
        return false;
    }
    *result = static_cast<std::int64_t>(number);
    return true;
}

bool candidateGroupFromJson(const Json &value, std::int64_t *group)
{
    if (value.is_string()) {
        std::int64_t parsed = 0;
        const std::string &s = value.get_ref<const std::string &>();
        if (!parseInt64Base(s, parsed, 10) || parsed < -1) {
            return false;
        }
        if (group != nullptr) {
            *group = parsed;
        }
        return true;
    }
    return int64NumberFromJson(value, -1, std::numeric_limits<std::int64_t>::max(), group);
}

bool candidateIdentityCompatible(const TrackScorer::Candidate &source,
                                 const TrackScorer::Candidate &alias)
{
    if (!source.songKey.empty() || !alias.songKey.empty()) {
        return !source.songKey.empty() && source.songKey == alias.songKey;
    }
    return !source.artistFolded.empty() && source.artistFolded == alias.artistFolded
        && !source.albumKey.empty() && source.albumKey == alias.albumKey;
}

bool candidateFromJson(const Json &object, TrackScorer::Candidate *candidate,
                       std::string *sourcePath)
{
    const Json *pathVal = muzaiten::native::findField(object, "path");
    if (candidate == nullptr || pathVal == nullptr || !pathVal->is_string()) {
        return false;
    }
    const std::string path = pathVal->get<std::string>();
    if (path.empty()) {
        return false;
    }

    TrackScorer::Candidate restored;
    restored.path = path;
    if (const Json *v = muzaiten::native::findField(object, "contentGroupId")) {
        if (!candidateGroupFromJson(*v, &restored.contentGroupId)) {
            return false;
        }
    }

    const auto readString = [&](std::string_view key, std::string *target) {
        const Json *value = muzaiten::native::findField(object, key);
        if (value == nullptr) {
            return true;
        }
        if (!value->is_string()) {
            return false;
        }
        *target = value->get<std::string>();
        return true;
    };
    if (!readString("songKey", &restored.songKey)
        || !readString("artistFolded", &restored.artistFolded)
        || !readString("albumKey", &restored.albumKey)) {
        return false;
    }

    if (const Json *value = muzaiten::native::findField(object, "genresFolded")) {
        if (!value->is_array()) {
            return false;
        }
        std::vector<std::string> genres;
        for (const Json &item : *value) {
            if (!item.is_string()) {
                return false;
            }
            genres.push_back(item.get<std::string>());
        }
        restored.genresFolded = informativeGenres(genres);
    }

    std::int64_t integer = 0;
    if (const Json *value = muzaiten::native::findField(object, "year")) {
        if (!int64NumberFromJson(*value, 0, kMaximumCandidateYear, &integer)) {
            return false;
        }
        restored.year = static_cast<int>(integer);
    }
    if (const Json *value = muzaiten::native::findField(object, "tempoBpm")) {
        if (!value->is_number()) {
            return false;
        }
        const double tempo = value->get<double>();
        if (!std::isfinite(tempo)
            || (tempo != -1.0 && (tempo <= 0.0 || tempo > kMaximumCandidateTempoBpm))) {
            return false;
        }
        restored.tempoBpm = tempo;
    }
    if (const Json *value = muzaiten::native::findField(object, "energy")) {
        if (!value->is_number()) {
            return false;
        }
        const double energy = value->get<double>();
        if (!std::isfinite(energy)
            || (energy != -1.0 && (energy < 0.0 || energy > kMaximumCandidateEnergy))) {
            return false;
        }
        restored.energy = energy;
    }
    if (const Json *value = muzaiten::native::findField(object, "effectiveRating0To100")) {
        if (!int64NumberFromJson(*value, -1, 100, &integer)) {
            return false;
        }
        restored.effectiveRating0To100 = static_cast<int>(integer);
    }
    if (const Json *value = muzaiten::native::findField(object, "hasUserRating")) {
        if (!value->is_boolean()) {
            return false;
        }
        restored.hasUserRating = value->get<bool>();
    }

    *candidate = std::move(restored);
    if (sourcePath != nullptr) {
        if (const Json *value = muzaiten::native::findField(object, "sourcePath")) {
            if (!value->is_string()) {
                return false;
            }
            *sourcePath = value->get<std::string>();
        }
        if (sourcePath->empty()) {
            *sourcePath = path;
        }
    }
    return true;
}

std::string anchorIdentity(const TrackScorer::Candidate &anchor)
{
    if (!anchor.path.empty()) {
        return "path:" + anchor.path;
    }
    if (!anchor.songKey.empty()) {
        return "song:" + anchor.songKey;
    }

    std::vector<std::string> genres = informativeGenres(anchor.genresFolded);
    std::sort(genres.begin(), genres.end());
    std::string joinedGenres;
    for (std::size_t i = 0; i < genres.size(); ++i) {
        if (i > 0) joinedGenres.push_back('\x1e');
        joinedGenres.append(genres[i]);
    }
    char tempoBuf[64]{};
    char energyBuf[64]{};
    std::snprintf(tempoBuf, sizeof(tempoBuf), "%.17g", anchor.tempoBpm);
    std::snprintf(energyBuf, sizeof(energyBuf), "%.17g", anchor.energy);
    return "value:" + std::to_string(anchor.contentGroupId)
        + "\x1f" + anchor.artistFolded
        + "\x1f" + anchor.albumKey
        + "\x1f" + joinedGenres
        + "\x1f" + std::to_string(anchor.year)
        + "\x1f" + tempoBuf
        + "\x1f" + energyBuf
        + "\x1f" + std::to_string(anchor.effectiveRating0To100)
        + "\x1f" + (anchor.hasUserRating ? "1" : "0");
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

TrackScorer::Candidate candidateFromTrack(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    TrackScorer::Candidate candidate;
    candidate.path = track.path;
    candidate.songKey = FoldKey::songKey(track.musicBrainz.recordingId,
                                         display.artistName, display.title);
    candidate.artistFolded = FoldKey::fold(display.artistName);
    candidate.albumKey = FoldKey::albumGroupKey(track.musicBrainz.releaseGroupId,
                                                display.albumArtistName, display.albumTitle);
    candidate.year = trackYear(track);
    candidate.effectiveRating0To100 = track.effectiveRating0To100;
    candidate.hasUserRating = track.hasUserRating;
    return candidate;
}

Json stringSetToJson(const std::unordered_set<std::string> &strings)
{
    std::vector<std::string> sorted(strings.begin(), strings.end());
    std::sort(sorted.begin(), sorted.end());
    return stringListToJson(sorted);
}

std::vector<std::string> stringListFromJson(const Json *value)
{
    std::vector<std::string> strings;
    if (value == nullptr || !value->is_array()) {
        return strings;
    }
    strings.reserve(value->size());
    for (const Json &item : *value) {
        if (!item.is_string()) continue;
        const std::string &text = item.get_ref<const std::string &>();
        if (!text.empty()) {
            strings.push_back(text);
        }
    }
    return strings;
}

std::unordered_set<std::string> stringSetFromJson(const Json *value)
{
    const std::vector<std::string> strings = stringListFromJson(value);
    return std::unordered_set<std::string>(strings.begin(), strings.end());
}

Json groupListToJson(const std::vector<std::int64_t> &groups)
{
    Json json = Json::array();
    for (std::int64_t group : groups) {
        json.push_back(std::to_string(group));
    }
    return json;
}

std::vector<std::int64_t> groupListFromJson(const Json *value)
{
    std::vector<std::int64_t> groups;
    if (value == nullptr || !value->is_array()) {
        return groups;
    }
    groups.reserve(value->size());
    for (const Json &item : *value) {
        std::int64_t group = -1;
        if (item.is_string()) {
            if (!parseInt64Base(item.get_ref<const std::string &>(), group, 10)) {
                group = -1;
            }
        }
        groups.push_back(group);
    }
    return groups;
}

constexpr double kMinimumAudioCentroidNorm = 1e-12;

double along(const std::vector<float> &embedding, const std::vector<float> &direction)
{
    double sum = 0.0;
    for (std::size_t i = 0; i < embedding.size(); ++i) {
        sum += static_cast<double>(embedding[i]) * static_cast<double>(direction[i]);
    }
    return sum;
}

const std::vector<float> *candidateEmbedding(
    const TrackScorer::Candidate &candidate,
    const std::unordered_map<std::int64_t, std::vector<float>> &embeddingsByGroup)
{
    if (!candidate.audioCentroid.empty()) {
        return &candidate.audioCentroid;
    }
    if (candidate.contentGroupId >= 0) {
        const auto it = embeddingsByGroup.find(candidate.contentGroupId);
        if (it != embeddingsByGroup.end() && !it->second.empty()) {
            return &it->second;
        }
    }
    return nullptr;
}

double validEmbeddingNorm(const std::vector<float> &embedding)
{
    if (embedding.empty()) {
        return 0.0;
    }
    double normSq = 0.0;
    for (float value : embedding) {
        if (!std::isfinite(value)) {
            return 0.0;
        }
        const double component = static_cast<double>(value);
        normSq += component * component;
    }
    if (!(normSq > 0.0) || !std::isfinite(normSq)) {
        return 0.0;
    }
    const double norm = std::sqrt(normSq);
    return (norm > 0.0 && std::isfinite(norm)) ? norm : 0.0;
}

bool addEmbedding(std::vector<double> &sum, int &count, const std::vector<float> &embedding)
{
    if (embedding.empty() || (!sum.empty() && sum.size() != embedding.size())) {
        return false;
    }
    const double norm = validEmbeddingNorm(embedding);
    if (!(norm > 0.0)) {
        return false;
    }
    if (sum.empty()) {
        sum.resize(embedding.size(), 0.0);
    }
    for (std::size_t i = 0; i < embedding.size(); ++i) {
        sum[i] += static_cast<double>(embedding[i]) / norm;
    }
    ++count;
    return true;
}

std::vector<float> normalizedMean(const std::vector<double> &sum, int count)
{
    if (sum.empty() || count <= 0) {
        return {};
    }
    double norm = 0.0;
    for (double value : sum) {
        const double mean = value / static_cast<double>(count);
        norm += mean * mean;
    }
    norm = std::sqrt(norm);
    if (!(norm > kMinimumAudioCentroidNorm) || !std::isfinite(norm)) {
        return {};
    }

    std::vector<float> centroid;
    centroid.reserve(sum.size());
    for (double value : sum) {
        const float component = static_cast<float>((value / static_cast<double>(count)) / norm);
        if (!std::isfinite(component)) {
            return {};
        }
        centroid.push_back(component);
    }
    return centroid;
}

bool addWeightedEmbedding(std::vector<double> &sum, double &weightSum,
                          const std::vector<float> &embedding, double weight)
{
    if (embedding.empty() || weight <= 0.0 || !std::isfinite(weight)
        || (!sum.empty() && sum.size() != embedding.size())) {
        return false;
    }
    const double norm = validEmbeddingNorm(embedding);
    if (!(norm > 0.0)) {
        return false;
    }
    if (sum.empty()) {
        sum.resize(embedding.size(), 0.0);
    }
    for (std::size_t i = 0; i < embedding.size(); ++i) {
        sum[i] += (static_cast<double>(embedding[i]) / norm) * weight;
    }
    weightSum += weight;
    return true;
}

std::vector<float> normalizedWeightedMean(const std::vector<double> &sum, double weightSum)
{
    if (sum.empty() || weightSum <= 0.0 || !std::isfinite(weightSum)) {
        return {};
    }
    double norm = 0.0;
    for (double value : sum) {
        const double mean = value / weightSum;
        norm += mean * mean;
    }
    norm = std::sqrt(norm);
    if (!(norm > kMinimumAudioCentroidNorm) || !std::isfinite(norm)) {
        return {};
    }

    std::vector<float> centroid;
    centroid.reserve(sum.size());
    for (double value : sum) {
        const float component = static_cast<float>((value / weightSum) / norm);
        if (!std::isfinite(component)) {
            return {};
        }
        centroid.push_back(component);
    }
    return centroid;
}

std::string lookupOrDefault(const std::unordered_map<std::string, std::string> &map,
                            const std::string &key, const std::string &fallback)
{
    const auto it = map.find(key);
    return it != map.end() ? it->second : fallback;
}

int lookupCount(const std::unordered_map<std::string, int> &map, const std::string &key)
{
    const auto it = map.find(key);
    return it != map.end() ? it->second : 0;
}

TrackScorer::Affinity lookupAffinity(
    const std::unordered_map<std::string, TrackScorer::Affinity> &map,
    const std::string &key)
{
    const auto it = map.find(key);
    return it != map.end() ? it->second : TrackScorer::Affinity{};
}

} // namespace

RadioSession::RadioSession(std::vector<TrackScorer::Candidate> pool,
                           std::unordered_map<std::string, TrackScorer::Affinity> affinities,
                           std::unordered_map<std::string, double> genreIdf,
                           TrackScorer::Candidate seed,
                           int exploration0To100,
                           std::int64_t nowSecs,
                           std::mt19937_64 *rng,
                           TrackScorer::Weights weights,
                           std::unordered_map<std::int64_t, std::vector<float>> embeddingsByGroup,
                           TrackScorer::RadioSessionDecay sessionDecay)
    : m_pool(std::move(pool))
    , m_affinities(std::move(affinities))
    , m_genreIdf(std::move(genreIdf))
    , m_embeddingsByGroup(std::move(embeddingsByGroup))
    , m_seed(std::move(seed))
    , m_weights(std::move(weights))
    , m_sessionDecay(std::move(sessionDecay))
    , m_exploration(std::clamp(exploration0To100, 0, 100))
    , m_nowSecs(nowSecs)
    , m_rng(rng)
{
    // Stoplisted placeholder genres ("Other", "Unknown", ...) must never anchor
    // the rolling mood window: filter at the chokepoint where the seed's
    // genres enter it (notePlayed() filters the other entry point).
    m_seed.genresFolded = informativeGenres(m_seed.genresFolded);

    m_byPath.reserve(m_pool.size() + 1);
    for (const TrackScorer::Candidate &candidate : m_pool) {
        m_byPath[candidate.path] = candidate;
    }
    if (!m_seed.path.empty()) {
        m_byPath[m_seed.path] = m_seed;
    }
    if (!m_seed.songKey.empty()) {
        m_usedSongKeys.insert(m_seed.songKey);
    }
    pushRecentArtist(m_recentArtists, m_seed.artistFolded, kThrottleArtists);
}

RadioSession::RadioSession(std::vector<TrackScorer::Candidate> pool,
                           std::unordered_map<std::string, TrackScorer::Affinity> affinities,
                           std::unordered_map<std::string, double> genreIdf,
                           int exploration0To100,
                           std::int64_t nowSecs,
                           std::mt19937_64 *rng,
                           TrackScorer::Weights weights,
                           std::unordered_map<std::int64_t, std::vector<float>> embeddingsByGroup,
                           TrackScorer::RadioSessionDecay sessionDecay)
    : RadioSession(std::move(pool), std::move(affinities), std::move(genreIdf),
                   TrackScorer::Candidate{}, exploration0To100, nowSecs, rng, std::move(weights),
                   std::move(embeddingsByGroup), std::move(sessionDecay))
{
}

RadioSession::RadioSession(std::vector<TrackScorer::Candidate> pool,
                           std::unordered_map<std::string, TrackScorer::Affinity> affinities,
                           std::unordered_map<std::string, double> genreIdf,
                           std::vector<TrackScorer::Candidate> anchors,
                           ContextMode contextMode,
                           int exploration0To100,
                           std::int64_t nowSecs,
                           std::mt19937_64 *rng,
                           TrackScorer::Weights weights,
                           std::unordered_map<std::int64_t, std::vector<float>> embeddingsByGroup,
                           TrackScorer::RadioSessionDecay sessionDecay)
    : m_contextMode(contextMode)
    , m_vectorAnchorSession(true)
    , m_anchors(std::move(anchors))
    , m_pool(std::move(pool))
    , m_affinities(std::move(affinities))
    , m_genreIdf(std::move(genreIdf))
    , m_embeddingsByGroup(std::move(embeddingsByGroup))
    , m_weights(std::move(weights))
    , m_sessionDecay(std::move(sessionDecay))
    , m_exploration(std::clamp(exploration0To100, 0, 100))
    , m_nowSecs(nowSecs)
    , m_rng(rng)
{
    for (TrackScorer::Candidate &anchor : m_anchors) {
        anchor.genresFolded = informativeGenres(anchor.genresFolded);
        if (!anchor.path.empty()) {
            m_anchorPaths.insert(anchor.path);
        }
        if (!anchor.songKey.empty()) {
            m_anchorSongKeys.insert(anchor.songKey);
        }
    }
    if (!m_anchors.empty()) {
        m_seed = m_anchors.front();
    }

    m_usesOwnedRng = m_contextMode == ContextMode::MovingContext || m_anchors.size() > 1;
    if (m_usesOwnedRng) {
        m_ownedRngState = drawExternalU64(m_rng);
        if (m_ownedRngState == 0) {
            m_ownedRngState = 1;
        }
    }

    m_byPath.reserve(m_pool.size() + m_anchors.size());
    for (const TrackScorer::Candidate &candidate : m_pool) {
        m_byPath[candidate.path] = candidate;
    }
    for (const TrackScorer::Candidate &anchor : m_anchors) {
        if (!anchor.path.empty()) {
            m_byPath[anchor.path] = anchor;
        }
    }
    if (m_contextMode == ContextMode::PermanentAnchor) {
        if (!m_seed.songKey.empty()) {
            m_usedSongKeys.insert(m_seed.songKey);
        }
        pushRecentArtist(m_recentArtists, m_seed.artistFolded, kThrottleArtists);
    }
}

std::vector<std::string> RadioSession::rollingGenres() const
{
    // The seed always anchors the mood; the last few played tracks let it drift.
    std::vector<std::string> genres = m_seed.genresFolded;
    std::unordered_set<std::string> seen(genres.begin(), genres.end());
    for (const std::vector<std::string> &played : m_playedGenres) {
        for (const std::string &genre : played) {
            if (!seen.contains(genre)) {
                seen.insert(genre);
                genres.push_back(genre);
            }
        }
    }
    return genres;
}

double RadioSession::rollingTempoBpm() const
{
    double sum = 0.0;
    int count = 0;
    for (const PlayedScalars &scalars : m_playedScalars) {
        if (scalars.tempoBpm > 0.0) {
            sum += scalars.tempoBpm;
            ++count;
        }
    }
    return count > 0 ? sum / count : m_seed.tempoBpm;
}

double RadioSession::rollingEnergy() const
{
    double sum = 0.0;
    int count = 0;
    for (const PlayedScalars &scalars : m_playedScalars) {
        if (scalars.energy >= 0.0) {
            sum += scalars.energy;
            ++count;
        }
    }
    return count > 0 ? sum / count : m_seed.energy;
}

std::vector<float> RadioSession::rollingAudioCentroid() const
{
    std::vector<double> sum;
    int count = 0;
    if (const std::vector<float> *seedEmbedding = candidateEmbedding(m_seed, m_embeddingsByGroup)) {
        addEmbedding(sum, count, *seedEmbedding);
    }
    for (std::int64_t groupId : m_playedContentGroups) {
        if (const auto it = m_embeddingsByGroup.find(groupId); it != m_embeddingsByGroup.end()) {
            addEmbedding(sum, count, it->second);
        }
    }
    return normalizedMean(sum, count);
}

std::vector<std::string> RadioSession::pendingArtists() const
{
    std::vector<std::string> artists = m_recentArtists;
    for (const std::string &path : m_pendingPaths) {
        const auto it = m_byPath.find(path);
        if (it != m_byPath.end()) {
            pushRecentArtist(artists, it->second.artistFolded, kThrottleArtists);
        }
    }
    return artists;
}

bool RadioSession::anchorExcluded(const TrackScorer::Candidate &candidate) const
{
    if (!m_vectorAnchorSession) {
        return false;
    }
    return (!candidate.path.empty() && m_anchorPaths.contains(candidate.path))
        || (!candidate.songKey.empty() && m_anchorSongKeys.contains(candidate.songKey));
}

std::uint64_t RadioSession::nextOwnedRandom()
{
    ++m_mutationGeneration;
    if (m_ownedRngState == 0) {
        m_ownedRngState = 1;
    }
    std::uint64_t state = m_ownedRngState;
    state ^= state >> 12;
    state ^= state << 25;
    state ^= state >> 27;
    m_ownedRngState = state;
    return state * kOwnedRngMultiplier;
}

std::uint64_t RadioSession::ownedBounded(std::uint64_t bound)
{
    if (bound <= 1) {
        return 0;
    }
    const std::uint64_t threshold = -bound % bound;
    std::uint64_t value = 0;
    do {
        value = nextOwnedRandom();
    } while (value < threshold);
    return value % bound;
}

double RadioSession::drawRandomDouble()
{
    if (!m_usesOwnedRng) {
        return drawExternalDouble(m_rng);
    }
    constexpr double kUnit = 1.0 / 9007199254740992.0;
    return static_cast<double>(nextOwnedRandom() >> 11) * kUnit;
}

const TrackScorer::Candidate *RadioSession::nextAnchor()
{
    if (m_anchors.empty()) {
        return nullptr;
    }
    if (m_anchors.size() == 1) {
        return &m_anchors.front();
    }
    if (m_anchorRoundOrder.empty() || m_anchorCursor >= static_cast<int>(m_anchorRoundOrder.size())) {
        m_anchorRoundOrder.clear();
        m_anchorRoundOrder.reserve(m_anchors.size());
        for (int i = 0; i < static_cast<int>(m_anchors.size()); ++i) {
            m_anchorRoundOrder.push_back(i);
        }
        std::sort(m_anchorRoundOrder.begin(), m_anchorRoundOrder.end(), [&](int left, int right) {
            const std::string leftIdentity = anchorIdentity(m_anchors[static_cast<std::size_t>(left)]);
            const std::string rightIdentity = anchorIdentity(m_anchors[static_cast<std::size_t>(right)]);
            return leftIdentity == rightIdentity ? left < right : leftIdentity < rightIdentity;
        });
        const int orderSize = static_cast<int>(m_anchorRoundOrder.size());
        for (int i = orderSize - 1; i > 0; --i) {
            const int swapIndex = static_cast<int>(ownedBounded(static_cast<std::uint64_t>(i + 1)));
            std::swap(m_anchorRoundOrder[static_cast<std::size_t>(i)],
                      m_anchorRoundOrder[static_cast<std::size_t>(swapIndex)]);
        }
        m_anchorCursor = 0;
    }
    return &m_anchors[static_cast<std::size_t>(m_anchorRoundOrder[static_cast<std::size_t>(m_anchorCursor)])];
}

void RadioSession::consumeAnchor()
{
    if (m_anchors.size() > 1 && m_anchorCursor < static_cast<int>(m_anchorRoundOrder.size())) {
        ++m_anchorCursor;
        ++m_mutationGeneration;
    }
}

TrackScorer::SeedContext RadioSession::movingContext(const TrackScorer::Candidate *anchor) const
{
    std::unordered_map<std::string, double> weightedGenres;
    double genreWeightSum = 0.0;
    double yearSum = 0.0;
    double yearWeightSum = 0.0;
    double tempoSum = 0.0;
    double tempoWeightSum = 0.0;
    double energySum = 0.0;
    double energyWeightSum = 0.0;
    std::vector<double> audioSum;
    double audioWeightSum = 0.0;

    const auto addCandidate = [&](const TrackScorer::Candidate &candidate, double weight) {
        if (weight <= 0.0 || !std::isfinite(weight)) {
            return;
        }
        const std::vector<std::string> genres = informativeGenres(candidate.genresFolded);
        if (!genres.empty()) {
            const double genreWeight = weight / static_cast<double>(genres.size());
            for (const std::string &genre : genres) {
                weightedGenres[genre] += genreWeight;
            }
            genreWeightSum += weight;
        }
        if (candidate.year > 0) {
            yearSum += weight * static_cast<double>(candidate.year);
            yearWeightSum += weight;
        }
        if (candidate.tempoBpm > 0.0 && std::isfinite(candidate.tempoBpm)) {
            tempoSum += weight * candidate.tempoBpm;
            tempoWeightSum += weight;
        }
        if (candidate.energy >= 0.0 && std::isfinite(candidate.energy)) {
            energySum += weight * candidate.energy;
            energyWeightSum += weight;
        }
        if (const std::vector<float> *embedding = candidateEmbedding(candidate, m_embeddingsByGroup)) {
            addWeightedEmbedding(audioSum, audioWeightSum, *embedding, weight);
        }
    };

    if (anchor != nullptr) {
        addCandidate(*anchor, std::exp2(-static_cast<double>(m_generatedPickCount)
                                        / kAnchorContextHalfLifePicks));
    }
    for (const ConfirmedContextEntry &entry : m_confirmedContext) {
        const auto it = m_byPath.find(entry.path);
        if (it != m_byPath.end()) {
            addCandidate(it->second, entry.weight);
        }
    }
    for (const std::string &path : m_pendingPaths) {
        const auto it = m_byPath.find(path);
        if (it != m_byPath.end()) {
            addCandidate(it->second, kPendingContextWeight);
        }
    }

    if (genreWeightSum > 0.0 && std::isfinite(genreWeightSum)) {
        for (auto &[g, w] : weightedGenres) {
            w /= genreWeightSum;
        }
    }

    std::vector<std::string> genres;
    genres.reserve(weightedGenres.size());
    for (const auto &[g, w] : weightedGenres) {
        genres.push_back(g);
    }
    std::sort(genres.begin(), genres.end());

    TrackScorer::SeedContext context;
    context.genresFolded = std::move(genres);
    context.weightedGenres = std::move(weightedGenres);
    context.genreIdf = m_genreIdf;
    const std::vector<std::string> artists = pendingArtists();
    context.recentArtistsFolded = recentArtistTokens(artists);
    context.contextYear = yearWeightSum > 0.0 ? yearSum / yearWeightSum : 0.0;
    context.contextTempoBpm = tempoWeightSum > 0.0 ? tempoSum / tempoWeightSum : -1.0;
    context.contextEnergy = energyWeightSum > 0.0 ? energySum / energyWeightSum : -1.0;
    context.audioCentroid = normalizedWeightedMean(audioSum, audioWeightSum);
    context.embeddingsByGroup = &m_embeddingsByGroup;
    context.nowSecs = m_nowSecs;
    context.exploration0To100 = m_exploration;
    context.sessionTrackNumber = m_generatedPickCount + 1;
    context.sessionDecay = m_sessionDecay;
    return context;
}

TrackScorer::SeedContext RadioSession::permanentMultiContext(
    const TrackScorer::Candidate *anchor,
    const std::vector<std::string> &recentArtists) const
{
    const TrackScorer::Candidate &base = anchor != nullptr ? *anchor : m_seed;
    std::vector<std::string> genres = base.genresFolded;
    std::unordered_set<std::string> seen(genres.begin(), genres.end());
    for (const std::vector<std::string> &played : m_playedGenres) {
        for (const std::string &genre : played) {
            if (!seen.contains(genre)) {
                seen.insert(genre);
                genres.push_back(genre);
            }
        }
    }

    double tempo = 0.0;
    int tempoCount = 0;
    double energy = 0.0;
    int energyCount = 0;
    for (const PlayedScalars &scalars : m_playedScalars) {
        if (scalars.tempoBpm > 0.0) {
            tempo += scalars.tempoBpm;
            ++tempoCount;
        }
        if (scalars.energy >= 0.0) {
            energy += scalars.energy;
            ++energyCount;
        }
    }

    std::vector<double> audioSum;
    int audioCount = 0;
    if (const std::vector<float> *baseEmbedding = candidateEmbedding(base, m_embeddingsByGroup)) {
        addEmbedding(audioSum, audioCount, *baseEmbedding);
    }
    for (std::int64_t groupId : m_playedContentGroups) {
        if (const auto it = m_embeddingsByGroup.find(groupId); it != m_embeddingsByGroup.end()) {
            addEmbedding(audioSum, audioCount, it->second);
        }
    }

    TrackScorer::SeedContext context;
    context.genresFolded = std::move(genres);
    context.genreIdf = m_genreIdf;
    context.recentArtistsFolded = recentArtistTokens(recentArtists);
    context.year = base.year;
    context.contextTempoBpm = tempoCount > 0 ? tempo / tempoCount : base.tempoBpm;
    context.contextEnergy = energyCount > 0 ? energy / energyCount : base.energy;
    context.audioCentroid = normalizedMean(audioSum, audioCount);
    context.embeddingsByGroup = &m_embeddingsByGroup;
    context.nowSecs = m_nowSecs;
    context.exploration0To100 = m_exploration;
    context.sessionTrackNumber = m_generatedPickCount + 1;
    context.sessionDecay = m_sessionDecay;
    return context;
}

void RadioSession::recordPick(const TrackScorer::Candidate &candidate, const TrackScorer::Scored &scored,
                              const std::string &resolvedPath)
{
    ++m_mutationGeneration;
    m_usedPaths.insert(candidate.path);
    const std::string &reasonPath = resolvedPath.empty() ? candidate.path : resolvedPath;
    if (!reasonPath.empty()) {
        m_usedPaths.insert(reasonPath);
    }
    if (!candidate.songKey.empty()) {
        m_usedSongKeys.insert(candidate.songKey);
    }
    m_albumCounts[candidate.albumKey] += 1;
    m_pickReasons[candidate.path] = scored.components;
    if (reasonPath != candidate.path) {
        m_pickReasons[reasonPath] = scored.components;
        // A substituted best copy is not necessarily a pool row, but it carries
        // the same content as the scored candidate. Alias the row so notePlayed
        // and exclusion lookups resolve the played path to the candidate's
        // genres, scalars, and content group instead of silently missing.
        if (!m_byPath.contains(reasonPath)) {
            TrackScorer::Candidate alias = candidate;
            alias.path = reasonPath;
            m_byPath.emplace(reasonPath, std::move(alias));
        }
    }
    if (m_contextMode == ContextMode::MovingContext) {
        m_contextSourcePaths[reasonPath] = lookupOrDefault(m_contextSourcePaths, candidate.path, candidate.path);
        m_pendingPaths.push_back(reasonPath);
    }
    m_pickReasonOrder.push_back(reasonPath);
    ++m_generatedPickCount;
}

std::vector<Track> RadioSession::nextTracks(int count, const std::unordered_set<std::string> &excludePaths,
                                            const std::function<Track(const std::string &path)> &resolveTrack)
{
    std::vector<Track> result;
    if (count <= 0) {
        return result;
    }

    using ScoredEntry = std::pair<TrackScorer::Scored, const TrackScorer::Candidate *>;
    const auto worseCandidate = [](const ScoredEntry &left, const ScoredEntry &right) {
        return left.first.score != right.first.score ? left.first.score < right.first.score
                                                     : left.second->path > right.second->path;
    };
    const int effectiveTopK = effectiveTopKForExploration(m_exploration);
    const double temperature = softmaxTemperatureForExploration(m_exploration);
    const auto chooseFromWindow = [temperature](const std::vector<ScoredEntry> &window, double unitRoll) {
        double maxScore = window.front().first.score;
        for (const ScoredEntry &entry : window) {
            maxScore = std::max(maxScore, entry.first.score);
        }
        std::vector<double> weights;
        weights.reserve(window.size());
        double total = 0.0;
        for (const ScoredEntry &entry : window) {
            const double w = std::exp((entry.first.score - maxScore) / temperature);
            weights.push_back(w);
            total += w;
        }
        if (!(total > 0.0) || !std::isfinite(total)) {
            return std::size_t{0};
        }
        double roll = unitRoll * total;
        std::size_t chosenIndex = window.size() - 1;
        for (std::size_t i = 0; i < window.size(); ++i) {
            roll -= weights[i];
            if (roll <= 0.0) {
                chosenIndex = i;
                break;
            }
        }
        return chosenIndex;
    };

    std::unordered_set<std::string> excludedSongKeys;
    for (const std::string &path : excludePaths) {
        const auto it = m_byPath.find(path);
        if (it != m_byPath.end() && !it->second.songKey.empty()) {
            excludedSongKeys.insert(it->second.songKey);
        }
    }

    std::unordered_set<std::string> failedPaths;
    int failedResolutions = 0;
    const SkipLean lean = skipLean();

    if (m_contextMode == ContextMode::PermanentAnchor && m_anchors.size() <= 1) {
        // A batch-local recent-artist list so a multi-pick call throttles within
        // itself the same way successive single picks (fed back via notePlayed) do.
        std::vector<std::string> batchArtists = m_recentArtists;

        // In PermanentAnchor single-anchor mode, every context feature except
        // sessionTrackNumber (which decays only "rating" and "novelty") stays
        // constant across picks within one nextTracks() call. Hard-throttled
        // artists are excluded before selection, so eligible candidates never
        // receive a same-artist penalty. Score the eligible pool once, rank by
        // index, and update only rating/novelty in place if session decay steps.
        TrackScorer::SeedContext baseContext;
        baseContext.genresFolded = rollingGenres();
        baseContext.genreIdf = m_genreIdf;
        baseContext.year = m_seed.year;
        baseContext.contextTempoBpm = rollingTempoBpm();
        baseContext.contextEnergy = rollingEnergy();
        baseContext.audioCentroid = rollingAudioCentroid();
        baseContext.embeddingsByGroup = &m_embeddingsByGroup;
        baseContext.nowSecs = m_nowSecs;
        baseContext.exploration0To100 = m_exploration;
        baseContext.sessionTrackNumber = m_generatedPickCount + 1;
        baseContext.sessionDecay = m_sessionDecay;
        baseContext.tasteProfile = m_tasteProfileName.empty() ? nullptr : &m_tasteProfile;
        baseContext.tasteProfileName = m_tasteProfileName;

        std::vector<ScoredEntry> batchScored;
        batchScored.reserve(m_pool.size());
        for (const TrackScorer::Candidate &candidate : std::as_const(m_pool)) {
            if (candidate.path.empty() || m_usedPaths.contains(candidate.path)
                || excludePaths.contains(candidate.path) || anchorExcluded(candidate)) {
                continue;
            }
            if (!candidate.songKey.empty()
                && (m_usedSongKeys.contains(candidate.songKey) || excludedSongKeys.contains(candidate.songKey))) {
                continue;
            }
            if (lookupCount(m_albumCounts, candidate.albumKey) >= kAlbumCap) {
                continue;
            }
            batchScored.emplace_back(scoreCandidate(candidate, baseContext, lean), &candidate);
        }
        if (batchScored.empty()) {
            return result;
        }

        std::vector<std::size_t> order(batchScored.size());
        std::iota(order.begin(), order.end(), std::size_t{0});
        const auto betterIndex = [&batchScored](std::size_t left, std::size_t right) {
            const auto &l = batchScored[left];
            const auto &r = batchScored[right];
            return l.first.score != r.first.score ? l.first.score > r.first.score
                                                  : l.second->path < r.second->path;
        };
        std::sort(order.begin(), order.end(), betterIndex);

        double cachedRatingWeight = TrackScorer::applyDecayToRatingWeight(
            m_weights.ratingWeight, baseContext.sessionTrackNumber, m_sessionDecay);
        double cachedNoveltyWeight = TrackScorer::applyDecayToNoveltyWeight(
            m_weights.noveltyWeight, baseContext.sessionTrackNumber, m_sessionDecay);

        const auto updateDecayedComponents = [&](double newRatingWeight, double newNoveltyWeight) {
            const double explorationScale = 0.5 + static_cast<double>(m_exploration) / 100.0;
            for (ScoredEntry &entry : batchScored) {
                const TrackScorer::Candidate &candidate = *entry.second;
                if (m_usedPaths.contains(candidate.path) || failedPaths.contains(candidate.path)) {
                    continue;
                }
                double newRating = 0.0;
                if (candidate.effectiveRating0To100 >= 0) {
                    const double base = newRatingWeight * (candidate.effectiveRating0To100 / 100.0);
                    newRating = candidate.hasUserRating ? base * m_weights.userRatingBoost : base;
                }
                const TrackScorer::Affinity affinity = lookupAffinity(m_affinities, candidate.path);
                const int totalPlays = affinity.playEvents + affinity.listenCount + affinity.baselineMax;
                const double noveltyRatio = std::max(0.0, 1.0 - totalPlays / m_weights.noveltyZeroAt);
                const double newNovelty = noveltyRatio > 0.0
                    ? newNoveltyWeight * noveltyRatio * explorationScale : 0.0;

                auto &components = entry.first.components;
                double totalScore = 0.0;
                for (std::size_t ci = 0; ci < components.size();) {
                    if (components[ci].name == "rating") {
                        if (newRating != 0.0) {
                            components[ci].value = newRating;
                            totalScore += newRating;
                            ++ci;
                        } else {
                            components.erase(components.begin() + static_cast<std::ptrdiff_t>(ci));
                        }
                    } else if (components[ci].name == "novelty") {
                        if (newNovelty != 0.0) {
                            components[ci].value = newNovelty;
                            totalScore += newNovelty;
                            ++ci;
                        } else {
                            components.erase(components.begin() + static_cast<std::ptrdiff_t>(ci));
                        }
                    } else {
                        totalScore += components[ci].value;
                        ++ci;
                    }
                }
                entry.first.score = totalScore;
            }
            std::sort(order.begin(), order.end(), betterIndex);
            cachedRatingWeight = newRatingWeight;
            cachedNoveltyWeight = newNoveltyWeight;
        };

        for (int picked = 0; picked < count && failedResolutions < kMaxFailedResolutionsPerCall; ++picked) {
            const int currentTrackNumber = m_generatedPickCount + 1;
            const double currentRatingWeight = TrackScorer::applyDecayToRatingWeight(
                m_weights.ratingWeight, currentTrackNumber, m_sessionDecay);
            const double currentNoveltyWeight = TrackScorer::applyDecayToNoveltyWeight(
                m_weights.noveltyWeight, currentTrackNumber, m_sessionDecay);
            if (currentRatingWeight != cachedRatingWeight || currentNoveltyWeight != cachedNoveltyWeight) {
                updateDecayedComponents(currentRatingWeight, currentNoveltyWeight);
            }

            const std::unordered_set<std::string> throttled = recentArtistTokens(batchArtists);
            std::vector<ScoredEntry> topWindow;
            topWindow.reserve(static_cast<std::size_t>(effectiveTopK));
            std::size_t scanPos = 0;
            const auto refillWindow = [&]() {
                while (static_cast<int>(topWindow.size()) < effectiveTopK && scanPos < order.size()) {
                    const ScoredEntry &entry = batchScored[order[scanPos++]];
                    const TrackScorer::Candidate &candidate = *entry.second;
                    if (m_usedPaths.contains(candidate.path) || failedPaths.contains(candidate.path)) {
                        continue;
                    }
                    if (!candidate.songKey.empty() && m_usedSongKeys.contains(candidate.songKey)) {
                        continue;
                    }
                    if (!candidate.artistFolded.empty()
                        && FoldKey::artistsOverlap(candidate.artistFolded, throttled)) {
                        continue;
                    }
                    if (lookupCount(m_albumCounts, candidate.albumKey) >= kAlbumCap) {
                        continue;
                    }
                    topWindow.push_back(entry);
                }
            };
            refillWindow();
            if (topWindow.empty()) {
                break;
            }

            bool producedPick = false;
            while (!topWindow.empty() && failedResolutions < kMaxFailedResolutionsPerCall) {
                const std::size_t chosenIndex = chooseFromWindow(topWindow, drawExternalDouble(m_rng));
                const ScoredEntry chosenEntry = topWindow[chosenIndex];
                topWindow.erase(topWindow.begin() + static_cast<std::ptrdiff_t>(chosenIndex));
                const TrackScorer::Candidate &chosen = *chosenEntry.second;
                const Track resolved = resolveTrack(chosen.path);
                if (resolved.path.empty()) {
                    failedPaths.insert(chosen.path);
                    ++failedResolutions;
                    if (failedResolutions < kMaxFailedResolutionsPerCall) {
                        refillWindow();
                    }
                    continue;
                }

                recordPick(chosen, chosenEntry.first, resolved.path);
                pushRecentArtist(batchArtists, chosen.artistFolded, kThrottleArtists);
                result.push_back(resolved);
                producedPick = true;
                break;
            }

            if (!producedPick) {
                break;
            }
        }
        return result;
    }

    std::vector<std::string> batchArtists = m_contextMode == ContextMode::MovingContext ? pendingArtists() : m_recentArtists;
    std::unordered_set<std::string> failedSongKeys;
    for (int picked = 0; picked < count && failedResolutions < kMaxFailedResolutionsPerCall; ++picked) {
        const TrackScorer::Candidate *assignedAnchor = nextAnchor();
        const std::unordered_set<std::string> throttled = recentArtistTokens(batchArtists);
        TrackScorer::SeedContext context = m_contextMode == ContextMode::MovingContext
            ? movingContext(assignedAnchor)
            : permanentMultiContext(assignedAnchor, batchArtists);
        context.recentArtistsFolded = throttled;
        context.tasteProfile = m_tasteProfileName.empty() ? nullptr : &m_tasteProfile;
        context.tasteProfileName = m_tasteProfileName;

        std::vector<ScoredEntry> scored;
        scored.reserve(m_pool.size());
        for (const TrackScorer::Candidate &candidate : std::as_const(m_pool)) {
            if (candidate.path.empty() || m_usedPaths.contains(candidate.path)
                || excludePaths.contains(candidate.path) || anchorExcluded(candidate)
                || failedPaths.contains(candidate.path)) {
                continue;
            }
            if (!candidate.songKey.empty()
                && (m_usedSongKeys.contains(candidate.songKey)
                    || excludedSongKeys.contains(candidate.songKey)
                    || failedSongKeys.contains(candidate.songKey))) {
                continue;
            }
            if (!candidate.artistFolded.empty() && FoldKey::artistsOverlap(candidate.artistFolded, throttled)) {
                continue;
            }
            if (lookupCount(m_albumCounts, candidate.albumKey) >= kAlbumCap) {
                continue;
            }
            scored.emplace_back(scoreCandidate(candidate, context, lean), &candidate);
        }
        if (scored.empty()) {
            break;
        }

        std::make_heap(scored.begin(), scored.end(), worseCandidate);
        std::vector<ScoredEntry> topWindow;
        topWindow.reserve(static_cast<std::size_t>(effectiveTopK));
        const auto refillWindow = [&]() {
            while (static_cast<int>(topWindow.size()) < effectiveTopK && !scored.empty()) {
                std::pop_heap(scored.begin(), scored.end(), worseCandidate);
                ScoredEntry next = std::move(scored.back());
                scored.pop_back();
                if (!next.second->songKey.empty() && failedSongKeys.contains(next.second->songKey)) {
                    continue;
                }
                topWindow.push_back(std::move(next));
            }
        };
        refillWindow();

        bool producedPick = false;
        while (!topWindow.empty() && failedResolutions < kMaxFailedResolutionsPerCall) {
            const std::size_t chosenIndex = chooseFromWindow(topWindow, drawRandomDouble());
            const ScoredEntry chosenEntry = topWindow[chosenIndex];
            topWindow.erase(topWindow.begin() + static_cast<std::ptrdiff_t>(chosenIndex));
            const TrackScorer::Candidate &chosen = *chosenEntry.second;
            const Track resolved = resolveTrack(chosen.path);
            if (resolved.path.empty()) {
                failedPaths.insert(chosen.path);
                ++failedResolutions;
                if (!chosen.songKey.empty()) {
                    failedSongKeys.insert(chosen.songKey);
                    topWindow.erase(std::remove_if(topWindow.begin(), topWindow.end(), [&](const ScoredEntry &entry) {
                                        return entry.second->songKey == chosen.songKey;
                                    }),
                                    topWindow.end());
                }
                if (failedResolutions < kMaxFailedResolutionsPerCall) {
                    refillWindow();
                }
                continue;
            }

            recordPick(chosen, chosenEntry.first, resolved.path);
            pushRecentArtist(batchArtists, chosen.artistFolded, kThrottleArtists);
            result.push_back(resolved);
            consumeAnchor();
            producedPick = true;
            break;
        }

        if (!producedPick) {
            break;
        }
    }
    return result;
}

TrackScorer::Scored RadioSession::scoreCandidate(const TrackScorer::Candidate &candidate,
                                                 const TrackScorer::SeedContext &context,
                                                 const SkipLean &lean) const
{
    TrackScorer::Scored scored =
        TrackScorer::score(candidate, lookupAffinity(m_affinities, candidate.path), context, m_weights);
    if (const double value = leanFor(candidate, lean); value != 0.0) {
        scored.score += value;
        scored.components.push_back({std::string(kSkipLeanComponent), value});
    }
    return scored;
}

RadioSession::SkipLean RadioSession::skipLean() const
{
    SkipLean lean;
    std::vector<double> heardSum;
    std::vector<double> skippedSum;
    int heardCount = 0;
    int skippedCount = 0;
    if (const std::vector<float> *embedding = candidateEmbedding(m_seed, m_embeddingsByGroup)) {
        addEmbedding(heardSum, heardCount, *embedding);
    }
    double weight = 1.0;
    for (auto outcome = m_outcomes.rbegin(); outcome != m_outcomes.rend(); ++outcome, weight *= kSkipFade) {
        const auto it = m_byPath.find(outcome->path);
        if (it == m_byPath.end()) {
            continue;
        }
        if (outcome->skipped) {
            lean.skipped.emplace_back(&it->second, weight);
        }
        if (const std::vector<float> *embedding = candidateEmbedding(it->second, m_embeddingsByGroup)) {
            if (outcome->skipped) {
                addEmbedding(skippedSum, skippedCount, *embedding);
            } else {
                addEmbedding(heardSum, heardCount, *embedding);
            }
        }
    }
    if (heardCount == 0 || skippedCount == 0 || heardSum.size() != skippedSum.size()) {
        return lean;
    }

    // Everything in a session is close to everything else, so closeness to a
    // skipped song alone would push the session away from its own seed. The
    // difference between the two groups keeps only what they do not share.
    lean.direction.reserve(heardSum.size());
    for (std::size_t i = 0; i < heardSum.size(); ++i) {
        lean.direction.push_back(static_cast<float>(skippedSum[i] / skippedCount - heardSum[i] / heardCount));
    }
    double count = 0.0;
    double squares = 0.0;
    for (const TrackScorer::Candidate &candidate : m_pool) {
        const std::vector<float> *embedding = candidateEmbedding(candidate, m_embeddingsByGroup);
        if (embedding == nullptr || embedding->size() != lean.direction.size()) {
            continue;
        }
        const double value = along(*embedding, lean.direction);
        if (!std::isfinite(value)) {
            continue;
        }
        count += 1.0;
        const double delta = value - lean.mean;
        lean.mean += delta / count;
        squares += delta * (value - lean.mean);
    }
    const double deviation = count > 1.0 ? std::sqrt(squares / count) : 0.0;
    lean.deviation = deviation > 1e-9 ? deviation : 0.0;
    lean.trust = static_cast<double>(skippedCount) / (static_cast<double>(skippedCount) + kSkipTrustHalf);
    return lean;
}

double RadioSession::leanFor(const TrackScorer::Candidate &candidate, const SkipLean &lean) const
{
    if (lean.skipped.empty()) {
        return 0.0;
    }
    double artist = 0.0;
    double genre = 0.0;
    const auto rarity = [&](const std::string &name) {
        const auto it = m_genreIdf.find(name);
        return it != m_genreIdf.end() ? it->second : 0.0;
    };
    for (const auto &[skipped, weight] : lean.skipped) {
        if (!candidate.artistFolded.empty() && candidate.artistFolded == skipped->artistFolded) {
            artist += weight;
            continue;
        }
        // A genre of the starting song is wanted, whoever else carries it.
        double shared = 0.0;
        double all = 0.0;
        for (const std::string &name : skipped->genresFolded) {
            const double value = rarity(name);
            all += value;
            if (std::ranges::contains(candidate.genresFolded, name)
                && !std::ranges::contains(m_seed.genresFolded, name)) {
                shared += value;
            }
        }
        genre += all > 0.0 ? weight * shared / all : 0.0;
    }

    double value = 0.0;
    const std::vector<float> *embedding = lean.deviation > 0.0
        ? candidateEmbedding(candidate, m_embeddingsByGroup) : nullptr;
    if (embedding != nullptr && embedding->size() == lean.direction.size()) {
        const double place = (along(*embedding, lean.direction) - lean.mean) / lean.deviation;
        value = std::isfinite(place)
            ? -kSkipDirectionPenalty * lean.trust * std::clamp(place / 3.0, -1.0, 1.0) : 0.0;
    } else {
        value = -kSkipGenrePenalty * genre;
    }
    return std::max(-kMaximumSkipPenalty, value - kSkipArtistPenalty * artist);
}

void RadioSession::noteSkipped(const Track &track)
{
    const auto outcome = std::find_if(m_outcomes.rbegin(), m_outcomes.rend(), [&](const Outcome &entry) {
        return entry.path == track.path && !entry.skipped;
    });
    if (outcome == m_outcomes.rend()) {
        return;
    }
    ++m_mutationGeneration;
    outcome->skipped = true;
    // notePlayed() ran when the song started, before anyone knew it would be
    // rejected. The artist stays among the recent ones: it was just heard.
    std::erase_if(m_confirmedContext, [&](const ConfirmedContextEntry &entry) { return entry.path == track.path; });
    if (outcome == m_outcomes.rbegin()) {
        if (!m_playedGenres.empty()) {
            m_playedGenres.pop_back();
        }
        if (!m_playedScalars.empty()) {
            m_playedScalars.pop_back();
        }
        if (!m_playedContentGroups.empty()) {
            m_playedContentGroups.pop_back();
        }
    }
}

void RadioSession::returnPicks(const std::vector<std::string> &paths)
{
    for (const std::string &path : paths) {
        const auto it = m_byPath.find(path);
        if (it == m_byPath.end() || !m_usedPaths.contains(path)
            || std::ranges::contains(m_outcomes, path, &Outcome::path)) {
            continue;
        }
        ++m_mutationGeneration;
        // A better copy may stand in the queue for the pool's own row, and both
        // were marked as used.
        const std::string songKey = it->second.songKey;
        std::erase_if(m_usedPaths, [&](const std::string &used) {
            const auto other = m_byPath.find(used);
            return used == path
                || (!songKey.empty() && other != m_byPath.end() && other->second.songKey == songKey);
        });
        if (!songKey.empty()) {
            m_usedSongKeys.erase(songKey);
        }
        if (const auto count = m_albumCounts.find(it->second.albumKey);
            count != m_albumCounts.end() && --count->second <= 0) {
            m_albumCounts.erase(count);
        }
        m_generatedPickCount = std::max(0, m_generatedPickCount - 1);
        std::erase(m_pendingPaths, path);
        std::erase(m_pickReasonOrder, path);
        m_pickReasons.erase(path);
    }
}

void RadioSession::aliasResolvedPath(const std::string &candidatePath, const std::string &resolvedPath)
{
    if (candidatePath.empty() || resolvedPath.empty() || candidatePath == resolvedPath) {
        return;
    }
    const auto candidate = m_byPath.find(candidatePath);
    if (candidate != m_byPath.end() && !m_byPath.contains(resolvedPath)) {
        ++m_mutationGeneration;
        TrackScorer::Candidate alias = candidate->second;
        alias.path = resolvedPath;
        m_byPath.emplace(resolvedPath, std::move(alias));
    }
    m_usedPaths.insert(resolvedPath);
    if (m_contextMode == ContextMode::MovingContext) {
        m_contextSourcePaths[resolvedPath] = lookupOrDefault(m_contextSourcePaths, candidatePath, candidatePath);
    }
    const auto reason = m_pickReasons.find(candidatePath);
    if (reason != m_pickReasons.end()) {
        m_pickReasons[resolvedPath] = reason->second;
    }
    for (std::string &path : m_pickReasonOrder) {
        if (path == candidatePath) {
            path = resolvedPath;
        }
    }
    for (std::string &path : m_pendingPaths) {
        if (path == candidatePath) {
            path = resolvedPath;
        }
    }
}

bool RadioSession::retainPendingPaths(const std::vector<std::string> &orderedPaths)
{
    if (m_contextMode != ContextMode::MovingContext) {
        return false;
    }
    std::vector<std::string> retained;
    std::unordered_set<std::string> seen;
    for (const std::string &path : orderedPaths) {
        if (!seen.contains(path)
            && std::ranges::find(m_pendingPaths, path) != m_pendingPaths.end()
            && m_byPath.contains(path)) {
            seen.insert(path);
            retained.push_back(path);
        }
    }
    if (retained == m_pendingPaths) {
        return false;
    }
    m_pendingPaths = std::move(retained);
    ++m_mutationGeneration;
    return true;
}

void RadioSession::setTasteProfile(const std::string &name, TasteProfile profile)
{
    m_tasteProfileName = name;
    m_tasteProfile = std::move(profile);
    ++m_mutationGeneration;
}

std::string RadioSession::tasteProfileName() const
{
    return m_tasteProfileName;
}

std::string RadioSession::tasteProfileBytes() const
{
    std::string bytes;
    std::string error;
    if (!m_tasteProfileName.empty()) {
        TasteProfiles::encode(m_tasteProfile, &bytes, &error);
    }
    return bytes;
}

void RadioSession::setExploration(int exploration0To100)
{
    m_exploration = std::clamp(exploration0To100, 0, 100);
    ++m_mutationGeneration;
}

void RadioSession::setWeights(TrackScorer::Weights weights)
{
    m_weights = std::move(weights);
    ++m_mutationGeneration;
}

void RadioSession::setSessionDecay(TrackScorer::RadioSessionDecay decay)
{
    m_sessionDecay = std::move(decay);
    ++m_mutationGeneration;
}

bool RadioSession::isEarlySkip(std::int64_t playedMs, std::int64_t durationMs)
{
    const std::int64_t threshold = durationMs > 0 ? std::min(durationMs / 2, kMaxScrobbleThresholdMs)
                                                  : kMaxScrobbleThresholdMs;
    return playedMs < threshold;
}

void RadioSession::notePlayed(const Track &track)
{
    if (track.path.empty()) {
        return;
    }
    ++m_mutationGeneration;
    if (m_contextMode == ContextMode::MovingContext) {
        std::erase(m_pendingPaths, track.path);
    }
    m_outcomes.push_back({track.path});
    if (m_outcomes.size() > kMaximumOutcomes) {
        m_outcomes.erase(m_outcomes.begin());
    }
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    pushRecentArtist(m_recentArtists, FoldKey::fold(display.artistName), kThrottleArtists);

    std::vector<std::string> genres;
    PlayedScalars scalars;
    std::int64_t contentGroupId = -1;
    std::string albumKey = FoldKey::albumGroupKey(track.musicBrainz.releaseGroupId,
                                                  display.albumArtistName, display.albumTitle);
    std::string songKey = FoldKey::songKey(track.musicBrainz.recordingId, display.artistName, display.title);
    auto it = m_byPath.find(track.path);
    if (m_contextMode == ContextMode::MovingContext && it == m_byPath.end()) {
        const TrackScorer::Candidate candidate = candidateFromTrack(track);
        m_byPath[candidate.path] = candidate;
        m_contextSourcePaths[candidate.path] = candidate.path;
        it = m_byPath.find(track.path);
    }
    if (it != m_byPath.end()) {
        // Filter here too: pool candidates already carry canonical genre keys,
        // and this is the other chokepoint genres enter the rolling context
        // through.
        genres = informativeGenres(it->second.genresFolded);
        scalars.tempoBpm = it->second.tempoBpm;
        scalars.energy = it->second.energy;
        contentGroupId = it->second.contentGroupId;
        albumKey = it->second.albumKey;
        songKey = it->second.songKey;
    }
    if (m_contextMode == ContextMode::MovingContext) {
        const double decay = std::exp2(-1.0 / kConfirmedContextDecayPicks);
        for (auto entry = m_confirmedContext.begin(); entry != m_confirmedContext.end();) {
            entry->weight *= decay;
            if (entry->weight < kConfirmedContextMinimumWeight) {
                entry = m_confirmedContext.erase(entry);
            } else {
                ++entry;
            }
        }
        if (it != m_byPath.end()) {
            m_confirmedContext.push_back({track.path, 1.0});
            m_contextSourcePaths[track.path] = lookupOrDefault(m_contextSourcePaths, track.path, track.path);
        }
    }
    m_playedGenres.push_back(std::move(genres));
    while (static_cast<int>(m_playedGenres.size()) > kThrottleArtists) {
        m_playedGenres.erase(m_playedGenres.begin());
    }
    m_playedScalars.push_back(scalars);
    while (static_cast<int>(m_playedScalars.size()) > kThrottleArtists) {
        m_playedScalars.erase(m_playedScalars.begin());
    }
    m_playedContentGroups.push_back(contentGroupId);
    while (static_cast<int>(m_playedContentGroups.size()) > kThrottleArtists) {
        m_playedContentGroups.erase(m_playedContentGroups.begin());
    }

    // Count the album only once: a radio pick already tallied it at pick time;
    // the seed and user-queued interruptions get counted here (first sighting).
    if (!m_usedPaths.contains(track.path)) {
        m_usedPaths.insert(track.path);
        m_albumCounts[albumKey] += 1;
    }
    if (!songKey.empty()) {
        m_usedSongKeys.insert(songKey);
    }
}

std::string RadioSession::reasonFor(const std::string &path) const
{
    const auto it = m_pickReasons.find(path);
    if (it == m_pickReasons.end() || it->second.empty()) {
        return {};
    }
    // Terse and data-driven: strongest-contributing components first, each as
    // "name +/-value" rounded to one decimal.
    std::vector<TrackScorer::Component> components = it->second;
    std::sort(components.begin(), components.end(), [](const auto &left, const auto &right) {
        return std::abs(left.value) > std::abs(right.value);
    });
    std::string out;
    for (std::size_t i = 0; i < components.size(); ++i) {
        if (i > 0) out += "; ";
        const double rounded = std::round(components[i].value * 10.0) / 10.0;
        char buf[64]{};
        std::snprintf(buf, sizeof(buf), "%s%.1f", rounded >= 0.0 ? "+" : "-", std::abs(rounded));
        out += components[i].name + " " + buf;
    }
    return out;
}

std::vector<TrackScorer::Component> RadioSession::reasonComponentsFor(const std::string &path) const
{
    const auto it = m_pickReasons.find(path);
    return it != m_pickReasons.end() ? it->second : std::vector<TrackScorer::Component>{};
}

std::vector<RadioSession::PickReason> RadioSession::pickReasons() const
{
    std::vector<PickReason> reasons;
    reasons.reserve(m_pickReasonOrder.size());
    for (const std::string &path : m_pickReasonOrder) {
        const auto it = m_pickReasons.find(path);
        if (it != m_pickReasons.end()) {
            reasons.push_back(PickReason{path, it->second});
        }
    }
    return reasons;
}

Json RadioSession::constraintState() const
{
    Json albumCounts = Json::object();
    std::vector<std::string> albumKeys;
    albumKeys.reserve(m_albumCounts.size());
    for (const auto &[k, v] : m_albumCounts) albumKeys.push_back(k);
    std::sort(albumKeys.begin(), albumKeys.end());
    for (const std::string &albumKey : albumKeys) {
        albumCounts[albumKey] = lookupCount(m_albumCounts, albumKey);
    }

    Json playedGenres = Json::array();
    for (const std::vector<std::string> &genres : m_playedGenres) {
        playedGenres.push_back(stringListToJson(genres));
    }

    Json playedScalars = Json::array();
    for (const PlayedScalars &scalars : m_playedScalars) {
        Json object = Json::object();
        if (scalars.tempoBpm > 0.0) {
            object["tempoBpm"] = scalars.tempoBpm;
        }
        if (scalars.energy >= 0.0) {
            object["energy"] = scalars.energy;
        }
        playedScalars.push_back(std::move(object));
    }

    Json outcomes = Json::array();
    for (const Outcome &outcome : m_outcomes) {
        outcomes.push_back(Json{{"path", outcome.path}, {"skipped", outcome.skipped}});
    }

    Json state{
        {"outcomes", std::move(outcomes)},
        {"usedSongKeys", stringSetToJson(m_usedSongKeys)},
        {"usedPaths", stringSetToJson(m_usedPaths)},
        {"albumGroupCounts", std::move(albumCounts)},
        {"recentArtists", stringListToJson(m_recentArtists)},
        {"playedGenres", std::move(playedGenres)},
        {"playedScalars", std::move(playedScalars)},
        {"playedContentGroups", groupListToJson(m_playedContentGroups)},
    };
    if (m_contextMode == ContextMode::MovingContext) {
        Json confirmedContext = Json::array();
        std::unordered_set<std::string> contextPaths;
        for (const ConfirmedContextEntry &entry : m_confirmedContext) {
            confirmedContext.push_back(Json{
                {"path", entry.path},
                {"weight", entry.weight},
            });
            contextPaths.insert(entry.path);
        }
        for (const std::string &path : m_pendingPaths) {
            contextPaths.insert(path);
        }

        std::vector<std::string> sortedContextPaths(contextPaths.begin(), contextPaths.end());
        std::sort(sortedContextPaths.begin(), sortedContextPaths.end());
        Json contextCandidates = Json::array();
        for (const std::string &path : sortedContextPaths) {
            const auto candidate = m_byPath.find(path);
            if (candidate != m_byPath.end()) {
                contextCandidates.push_back(candidateToJson(
                    candidate->second, lookupOrDefault(m_contextSourcePaths, path, path)));
            }
        }

        state["generatedPickCount"] = m_generatedPickCount;
        state["confirmedContext"] = std::move(confirmedContext);
        state["pendingPaths"] = stringListToJson(m_pendingPaths);
        state["contextCandidates"] = std::move(contextCandidates);
    }
    if (m_contextMode == ContextMode::MovingContext || m_anchors.size() > 1) {
        Json anchorRoundOrder = Json::array();
        for (const int index : m_anchorRoundOrder) {
            anchorRoundOrder.push_back(anchorIdentity(m_anchors[static_cast<std::size_t>(index)]));
        }
        state["anchorRoundOrder"] = std::move(anchorRoundOrder);
        state["anchorCursor"] = m_anchorCursor;
    }
    if (m_anchors.size() > 1) {
        state["generatedPickCount"] = m_generatedPickCount;
    }
    if (m_usesOwnedRng) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%llx", static_cast<unsigned long long>(m_ownedRngState));
        state["rngState"] = std::string(buf);
    }
    if (!m_tasteProfileName.empty()) {
        const std::string tasteBytes = tasteProfileBytes();
        auto parsedTaste = muzaiten::native::parseJson(tasteBytes);
        state["tasteSeed"] = Json{
            {"name", m_tasteProfileName},
            {"profile", (parsedTaste && parsedTaste->is_object()) ? std::move(*parsedTaste) : Json::object()},
        };
    }
    return state;
}

void RadioSession::restoreConstraintState(const Json &stateObj)
{
    const Json state = stateObj.is_object() ? stateObj : Json::object();

    if (const Json *taste = muzaiten::native::getObject(state, "tasteSeed")) {
        const std::string name = muzaiten::native::getString(*taste, "name");
        const Json *profileObj = muzaiten::native::getObject(*taste, "profile");
        TasteProfile profile;
        std::string error;
        if (TasteProfiles::validName(name) && profileObj != nullptr) {
            const std::string dumped = muzaiten::native::dumpJson(*profileObj);
            if (TasteProfiles::parse(dumped, &profile, &error)) {
                setTasteProfile(name, std::move(profile));
            }
        }
    }
    if (const Json *v = muzaiten::native::findField(state, "usedSongKeys")) {
        m_usedSongKeys = stringSetFromJson(v);
    }
    if (const Json *v = muzaiten::native::findField(state, "usedPaths")) {
        m_usedPaths = stringSetFromJson(v);
    }
    if (const Json *counts = muzaiten::native::findField(state, "albumGroupCounts")) {
        m_albumCounts.clear();
        if (counts->is_object()) {
            for (auto it = counts->begin(); it != counts->end(); ++it) {
                const auto parsedCount = muzaiten::native::getDouble(it.value());
                const int count = parsedCount ? static_cast<int>(*parsedCount) : 0;
                if (!it.key().empty() && count > 0) {
                    m_albumCounts[it.key()] = count;
                }
            }
        }
    }
    if (const Json *v = muzaiten::native::findField(state, "recentArtists")) {
        m_recentArtists = stringListFromJson(v);
        while (static_cast<int>(m_recentArtists.size()) > kThrottleArtists) {
            m_recentArtists.erase(m_recentArtists.begin());
        }
    }
    if (const Json *groups = muzaiten::native::findField(state, "playedGenres")) {
        m_playedGenres.clear();
        if (groups->is_array()) {
            for (const Json &group : *groups) {
                m_playedGenres.push_back(stringListFromJson(&group));
            }
        }
        while (static_cast<int>(m_playedGenres.size()) > kThrottleArtists) {
            m_playedGenres.erase(m_playedGenres.begin());
        }
    }
    if (const Json *rows = muzaiten::native::findField(state, "playedScalars")) {
        m_playedScalars.clear();
        if (rows->is_array()) {
            for (const Json &row : *rows) {
                PlayedScalars scalars;
                if (row.is_object()) {
                    scalars.tempoBpm = muzaiten::native::getDouble(row, "tempoBpm", -1.0);
                    scalars.energy = muzaiten::native::getDouble(row, "energy", -1.0);
                }
                m_playedScalars.push_back(scalars);
            }
        }
        while (static_cast<int>(m_playedScalars.size()) > kThrottleArtists) {
            m_playedScalars.erase(m_playedScalars.begin());
        }
    }
    if (const Json *rows = muzaiten::native::getArray(state, "outcomes")) {
        m_outcomes.clear();
        for (const Json &row : *rows) {
            if (!row.is_object()) {
                continue;
            }
            const std::string path = muzaiten::native::getString(row, "path");
            if (!path.empty()) {
                m_outcomes.push_back({path, muzaiten::native::getBool(row, "skipped", false)});
            }
        }
        if (m_outcomes.size() > kMaximumOutcomes) {
            m_outcomes.erase(m_outcomes.begin(),
                             m_outcomes.end() - static_cast<std::ptrdiff_t>(kMaximumOutcomes));
        }
    }
    if (const Json *v = muzaiten::native::findField(state, "playedContentGroups")) {
        m_playedContentGroups = groupListFromJson(v);
        while (static_cast<int>(m_playedContentGroups.size()) > kThrottleArtists) {
            m_playedContentGroups.erase(m_playedContentGroups.begin());
        }
    }
    if (m_usesOwnedRng && state.contains("rngState")) {
        const std::string text = muzaiten::native::getString(state, "rngState");
        std::uint64_t rngState = 0;
        bool ok = parseUint64Base(text, rngState, 16);
        if (!ok) {
            ok = parseUint64Base(text, rngState, 10);
        }
        if (ok && rngState != 0) {
            m_ownedRngState = rngState;
        }
    }

    if (m_contextMode == ContextMode::MovingContext || m_anchors.size() > 1) {
        if (const Json *v = muzaiten::native::findField(state, "generatedPickCount")) {
            if (const auto parsed = muzaiten::native::getInt64(*v); parsed && *parsed >= 0) {
                m_generatedPickCount = static_cast<int>(*parsed);
            }
        }
    }

    if (m_contextMode == ContextMode::MovingContext) {
        std::vector<ConfirmedContextEntry> restoredConfirmed;
        std::unordered_set<std::string> confirmedReferencePaths;
        std::unordered_set<std::string> pendingReferencePaths;
        if (const Json *value = muzaiten::native::getArray(state, "confirmedContext")) {
            for (const Json &row : *value) {
                if (!row.is_object()) {
                    continue;
                }
                const Json *pathValue = muzaiten::native::findField(row, "path");
                const Json *weightValue = muzaiten::native::findField(row, "weight");
                if (pathValue == nullptr || !pathValue->is_string() || pathValue->get_ref<const std::string &>().empty()
                    || weightValue == nullptr || !weightValue->is_number()) {
                    continue;
                }
                const double weight = weightValue->get<double>();
                if (!std::isfinite(weight) || weight < kConfirmedContextMinimumWeight || weight > 1.0) {
                    continue;
                }
                const std::string &path = pathValue->get_ref<const std::string &>();
                restoredConfirmed.push_back({path, weight});
                confirmedReferencePaths.insert(path);
            }
        }

        std::vector<std::string> restoredPending;
        if (const Json *value = muzaiten::native::getArray(state, "pendingPaths")) {
            std::unordered_set<std::string> seen;
            for (const Json &item : *value) {
                if (!item.is_string() || item.get_ref<const std::string &>().empty()) {
                    continue;
                }
                const std::string &path = item.get_ref<const std::string &>();
                if (seen.contains(path)) {
                    continue;
                }
                seen.insert(path);
                restoredPending.push_back(path);
                pendingReferencePaths.insert(path);
            }
        }
        std::unordered_set<std::string> referencedPaths = confirmedReferencePaths;
        referencedPaths.insert(pendingReferencePaths.begin(), pendingReferencePaths.end());

        struct ContextSnapshot {
            TrackScorer::Candidate candidate;
            std::string sourcePath;
        };
        std::vector<ContextSnapshot> snapshots;
        std::unordered_set<std::string> duplicateSnapshotPaths;
        std::unordered_map<std::string, int> snapshotCounts;
        if (const Json *value = muzaiten::native::findField(state, "contextCandidates")) {
            m_contextSourcePaths.clear();
            if (value->is_array()) {
                for (const Json &row : *value) {
                    if (!row.is_object()) {
                        continue;
                    }
                    const Json *pathValue = muzaiten::native::findField(row, "path");
                    if (pathValue == nullptr || !pathValue->is_string()) {
                        continue;
                    }
                    const std::string &path = pathValue->get_ref<const std::string &>();
                    if (!referencedPaths.contains(path)) {
                        continue;
                    }
                    if (++snapshotCounts[path] > 1) {
                        duplicateSnapshotPaths.insert(path);
                    }
                    ContextSnapshot snapshot;
                    if (candidateFromJson(row, &snapshot.candidate, &snapshot.sourcePath)) {
                        snapshots.push_back(std::move(snapshot));
                    }
                }
            }
        }

        std::unordered_set<std::string> rejectedContextPaths;
        for (const ContextSnapshot &snapshot : snapshots) {
            if (duplicateSnapshotPaths.contains(snapshot.candidate.path)
                || snapshot.sourcePath != snapshot.candidate.path
                || !confirmedReferencePaths.contains(snapshot.candidate.path)) {
                continue;
            }
            if (!m_byPath.contains(snapshot.candidate.path)) {
                m_byPath.emplace(snapshot.candidate.path, snapshot.candidate);
            }
            if (m_byPath.contains(snapshot.candidate.path)) {
                m_contextSourcePaths[snapshot.candidate.path] = snapshot.candidate.path;
            }
        }
        for (const ContextSnapshot &snapshot : snapshots) {
            if (duplicateSnapshotPaths.contains(snapshot.candidate.path)
                || snapshot.sourcePath == snapshot.candidate.path) {
                continue;
            }
            const auto source = m_byPath.find(snapshot.sourcePath);
            if (source == m_byPath.end()
                || !candidateIdentityCompatible(source->second, snapshot.candidate)) {
                continue;
            }
            const auto destination = m_byPath.find(snapshot.candidate.path);
            if (destination != m_byPath.end()) {
                if (!candidateIdentityCompatible(source->second, destination->second)) {
                    rejectedContextPaths.insert(snapshot.candidate.path);
                    continue;
                }
            } else {
                TrackScorer::Candidate alias = source->second;
                alias.path = snapshot.candidate.path;
                m_byPath.emplace(alias.path, std::move(alias));
            }
            m_contextSourcePaths[snapshot.candidate.path] = snapshot.sourcePath;
        }

        std::vector<ConfirmedContextEntry> validConfirmed;
        validConfirmed.reserve(restoredConfirmed.size());
        for (const ConfirmedContextEntry &entry : restoredConfirmed) {
            if (!rejectedContextPaths.contains(entry.path) && m_byPath.contains(entry.path)) {
                validConfirmed.push_back(entry);
            }
        }
        if (validConfirmed.size() > kConfirmedContextMaximumEntries) {
            validConfirmed.erase(
                validConfirmed.begin(),
                validConfirmed.begin() + static_cast<std::ptrdiff_t>(validConfirmed.size() - kConfirmedContextMaximumEntries));
        }
        m_confirmedContext = std::move(validConfirmed);
        m_pendingPaths.clear();
        for (const std::string &path : restoredPending) {
            if (!rejectedContextPaths.contains(path) && m_byPath.contains(path)) {
                m_pendingPaths.push_back(path);
            }
        }
    }

    if (m_anchors.size() > 1
        && (state.contains("anchorRoundOrder") || state.contains("anchorCursor"))) {
        std::unordered_map<std::string, int> indicesByIdentity;
        bool valid = true;
        for (int index = 0; index < static_cast<int>(m_anchors.size()); ++index) {
            const std::string identity = anchorIdentity(m_anchors[static_cast<std::size_t>(index)]);
            if (identity.empty() || indicesByIdentity.contains(identity)) {
                valid = false;
                break;
            }
            indicesByIdentity.emplace(identity, index);
        }

        std::vector<int> order;
        const Json *values = muzaiten::native::getArray(state, "anchorRoundOrder");
        std::unordered_set<std::string> seenIdentities;
        if (values != nullptr) {
            for (const Json &value : *values) {
                if (!value.is_string()) {
                    valid = false;
                    break;
                }
                const std::string &identity = value.get_ref<const std::string &>();
                const auto idxIt = indicesByIdentity.find(identity);
                if (identity.empty() || seenIdentities.contains(identity) || idxIt == indicesByIdentity.end()) {
                    valid = false;
                    break;
                }
                seenIdentities.insert(identity);
                order.push_back(idxIt->second);
            }
        }
        if (valid && order.size() == m_anchors.size()) {
            const auto cursor = muzaiten::native::getInt64(state, "anchorCursor", -1);
            if (cursor >= 0 && cursor <= static_cast<std::int64_t>(order.size())) {
                m_anchorRoundOrder = std::move(order);
                m_anchorCursor = static_cast<int>(cursor);
            } else {
                valid = false;
            }
        } else {
            valid = false;
        }
        if (!valid) {
            m_anchorRoundOrder.clear();
            m_anchorCursor = 0;
        }
    }
    m_pickReasons.clear();
    m_pickReasonOrder.clear();
    ++m_mutationGeneration;
}
