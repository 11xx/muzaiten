#include "reco/TrackScorer.h"

#include "core/FoldKey.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace {

constexpr double kTempoFalloffOctaves = 1.0;
constexpr double kEnergyFalloff = 1.0;

struct WeightEntry {
    const char *key;
    double TrackScorer::Weights::*member;
    double minimum;
    double maximum;
    const char *label;
    const char *description;
    bool fallbackOnly;
};

constexpr double kMaximumWeight = std::numeric_limits<double>::max();

constexpr std::array<WeightEntry, 18> kWeightEntries{{
    {"genreWeight", &TrackScorer::Weights::genreWeight, 0.0, kMaximumWeight,
     "Genre match", "Reward for matching the seed and rolling-context genres.", true},
    {"genreIdfSaturation", &TrackScorer::Weights::genreIdfSaturation, 0.001, kMaximumWeight,
     "Genre rarity saturation", "Shared genre rarity value that reaches the full genre reward.", true},
    {"genreCrowdingSoftLimit", &TrackScorer::Weights::genreCrowdingSoftLimit, 1.0, kMaximumWeight,
     "Genre crowding soft limit", "Genre counts above this are damped so tag soup does not dominate.", true},
    {"eraWeight", &TrackScorer::Weights::eraWeight, 0.0, kMaximumWeight,
     "Era proximity", "Reward for release years close to the current context.", false},
    {"eraSpanYears", &TrackScorer::Weights::eraSpanYears, 0.001, kMaximumWeight,
     "Era span", "Year distance where the era reward falls to zero.", false},
    {"tempoWeight", &TrackScorer::Weights::tempoWeight, 0.0, kMaximumWeight,
     "Tempo proximity", "Reward for tempo close to the current sonic context.", false},
    {"energyWeight", &TrackScorer::Weights::energyWeight, 0.0, kMaximumWeight,
     "Energy proximity", "Reward for DSP energy close to the current sonic context.", false},
    {"audioWeight", &TrackScorer::Weights::audioWeight, 0.0, kMaximumWeight,
     "Audio similarity", "Reward for CLAP embedding similarity to the session centroid.", false},
    {"ratingWeight", &TrackScorer::Weights::ratingWeight, 0.0, kMaximumWeight,
     "Rating", "Reward from effective library rating.", false},
    {"userRatingBoost", &TrackScorer::Weights::userRatingBoost, 0.0, kMaximumWeight,
     "User rating boost", "Multiplier for ratings explicitly set by the user.", false},
    {"historyWeight", &TrackScorer::Weights::historyWeight, 0.0, kMaximumWeight,
     "Listening history", "Reward from accumulated local and imported listens.", false},
    {"historySaturation", &TrackScorer::Weights::historySaturation, 0.001, kMaximumWeight,
     "History saturation", "Listen count where the history reward nears its full value.", false},
    {"noveltyWeight", &TrackScorer::Weights::noveltyWeight, 0.0, kMaximumWeight,
     "Novelty", "Reward for tracks with little or no listening history.", false},
    {"noveltyZeroAt", &TrackScorer::Weights::noveltyZeroAt, 0.001, kMaximumWeight,
     "Novelty zero point", "Listen count where the novelty reward falls to zero.", false},
    {"recencyPenalty", &TrackScorer::Weights::recencyPenalty, -100.0, 0.0,
     "Recency penalty", "Penalty for tracks played recently.", false},
    {"recencyHalfLifeDays", &TrackScorer::Weights::recencyHalfLifeDays, 0.001, kMaximumWeight,
     "Recency half-life", "Days for the recent-play penalty to halve.", false},
    {"skipPenalty", &TrackScorer::Weights::skipPenalty, -100.0, 0.0,
     "Skip penalty", "Penalty for tracks with a high skip rate.", false},
    {"sameArtistPenalty", &TrackScorer::Weights::sameArtistPenalty, -100.0, 0.0,
     "Same artist penalty", "Soft penalty for repeating recently heard artists.", false},
}};

auto findWeightEntry(std::string_view key)
{
    return std::find_if(kWeightEntries.cbegin(), kWeightEntries.cend(), [key](const WeightEntry &entry) {
        return key == entry.key;
    });
}

void pushIfNonZero(TrackScorer::Scored &scored, std::string name, double value)
{
    if (value != 0.0) {
        scored.components.push_back({std::move(name), value});
        scored.score += value;
    }
}

double crowdingScale(std::size_t seedGenreCount, std::size_t candidateGenreCount, double softLimit)
{
    if (softLimit <= 0.0 || seedGenreCount == 0 || candidateGenreCount == 0) {
        return 1.0;
    }
    const double seedUsed = std::min(static_cast<double>(seedGenreCount), softLimit);
    const double candidateUsed = std::min(static_cast<double>(candidateGenreCount), softLimit);
    return std::sqrt((seedUsed * candidateUsed)
                     / (static_cast<double>(seedGenreCount) * static_cast<double>(candidateGenreCount)));
}

bool assignNumber(const muzaiten::native::Json &object, std::string_view key, double &target, double minimum,
                  double maximum = std::numeric_limits<double>::infinity(), std::string *error = nullptr)
{
    const muzaiten::native::Json *value = muzaiten::native::findField(object, key);
    if (value == nullptr) {
        return true;
    }
    if (!value->is_number()) {
        if (error != nullptr) {
            *error = std::string(key) + " must be a number";
        }
        return false;
    }
    const double number = value->get<double>();
    if (!std::isfinite(number) || number < minimum || number > maximum) {
        if (error != nullptr) {
            *error = std::string(key) + " is outside its allowed range";
        }
        return false;
    }
    target = number;
    return true;
}

double linearProximity(double left, double right, double span)
{
    if (span <= 0.0) {
        return 0.0;
    }
    return std::max(0.0, 1.0 - std::abs(left - right) / span);
}

double octaveTolerantTempoProximity(double candidateBpm, double contextBpm)
{
    constexpr std::array<double, 3> kOctaveMultipliers{0.5, 1.0, 2.0};
    double minimumDistance = std::numeric_limits<double>::infinity();
    for (const double multiplier : kOctaveMultipliers) {
        minimumDistance = std::min(minimumDistance,
                                   std::abs(std::log2(candidateBpm / (contextBpm * multiplier))));
    }
    return std::max(0.0, 1.0 - minimumDistance / kTempoFalloffOctaves);
}

double dotProduct(const std::vector<float> &left, const std::vector<float> &right)
{
    if (left.empty() || left.size() != right.size()) {
        return 0.0;
    }

    double sum = 0.0;
    for (std::size_t i = 0; i < left.size(); ++i) {
        sum += static_cast<double>(left[i]) * static_cast<double>(right[i]);
    }
    return std::isfinite(sum) ? sum : 0.0;
}

bool hasUsableVector(const std::vector<float> &vector)
{
    return !vector.empty() && std::all_of(vector.cbegin(), vector.cend(), [](float value) {
        return std::isfinite(value);
    });
}

bool hasInformativeGenre(const std::string &genre)
{
    const std::string normalized = muzaiten::native::trimUnicode(genre);
    return !normalized.empty()
        && !muzaiten::native::equalsIgnoreCaseAscii(normalized, "unknown")
        && !muzaiten::native::equalsIgnoreCaseAscii(normalized, "untagged");
}

bool hasCompleteDspClapPair(const TrackScorer::Candidate &candidate,
                            const TrackScorer::SeedContext &seed)
{
    if (!candidate.hasValidDspClap() || !seed.hasValidDspClap()) {
        return false;
    }

    const bool completeScalars = candidate.tempoBpm > 0.0 && std::isfinite(candidate.tempoBpm)
        && candidate.energy >= 0.0 && std::isfinite(candidate.energy)
        && seed.contextTempoBpm > 0.0 && std::isfinite(seed.contextTempoBpm)
        && seed.contextEnergy >= 0.0 && std::isfinite(seed.contextEnergy);
    if (completeScalars) {
        return true;
    }

    if (candidate.contentGroupId < 0 || seed.embeddingsByGroup == nullptr
        || !hasUsableVector(seed.audioCentroid)) {
        return false;
    }
    const auto it = seed.embeddingsByGroup->find(candidate.contentGroupId);
    return it != seed.embeddingsByGroup->end()
        && hasUsableVector(it->second)
        && it->second.size() == seed.audioCentroid.size();
}

// Shared genre rarity between a candidate and the context, 0 to 1.
double genreCloseness(const TrackScorer::Candidate &candidate, const TrackScorer::SeedContext &seed,
                      const TrackScorer::Weights &weights)
{
    double idfSum = 0.0;
    const auto idfFor = [&](const std::string &genre) -> double {
        const auto it = seed.genreIdf.find(genre);
        return it != seed.genreIdf.end() ? it->second : 0.0;
    };
    if (seed.weightedGenres.empty()) {
        for (const std::string &genre : candidate.genresFolded) {
            if (std::ranges::find(seed.genresFolded, genre) != seed.genresFolded.end()) {
                idfSum += idfFor(genre);
            }
        }
    } else {
        for (const std::string &genre : candidate.genresFolded) {
            const auto wit = seed.weightedGenres.find(genre);
            const double contextWeight = wit != seed.weightedGenres.end() ? wit->second : 0.0;
            if (contextWeight > 0.0 && std::isfinite(contextWeight)) {
                idfSum += contextWeight * idfFor(genre);
            }
        }
    }
    idfSum *= crowdingScale(seed.genresFolded.size(), candidate.genresFolded.size(),
                            weights.genreCrowdingSoftLimit);
    return std::min(1.0, idfSum / weights.genreIdfSaturation);
}

double genreExplorationScale(double exploration)
{
    return 1.25 - exploration / 200.0;
}

// The raw signals of one pair. An absent signal is empty.
struct SoundSignals {
    std::optional<double> tempo;
    std::optional<double> energy;
    std::optional<double> audio;
};

SoundSignals soundSignals(const TrackScorer::Candidate &candidate, const TrackScorer::SeedContext &seed)
{
    SoundSignals signals;
    if (candidate.tempoBpm > 0.0 && std::isfinite(candidate.tempoBpm)
        && seed.contextTempoBpm > 0.0 && std::isfinite(seed.contextTempoBpm)) {
        signals.tempo = octaveTolerantTempoProximity(candidate.tempoBpm, seed.contextTempoBpm);
    }
    if (candidate.energy >= 0.0 && std::isfinite(candidate.energy)
        && seed.contextEnergy >= 0.0 && std::isfinite(seed.contextEnergy)) {
        signals.energy = linearProximity(candidate.energy, seed.contextEnergy, kEnergyFalloff);
    }
    if (candidate.contentGroupId >= 0 && seed.embeddingsByGroup != nullptr
        && hasUsableVector(seed.audioCentroid)) {
        const auto it = seed.embeddingsByGroup->find(candidate.contentGroupId);
        if (it != seed.embeddingsByGroup->end() && it->second.size() == seed.audioCentroid.size()
            && hasUsableVector(it->second)) {
            signals.audio = std::max(0.0, dotProduct(it->second, seed.audioCentroid));
        }
    }
    return signals;
}

double standardized(double value, const TrackScorer::ClosenessScale::Spread &spread)
{
    return spread.deviation > 0.0 ? (value - spread.mean) / spread.deviation : 0.0;
}

double combinedSound(const SoundSignals &signals, const TrackScorer::ClosenessScale &scale,
                     const TrackScorer::Weights &weights)
{
    // The root of the squared weights keeps a song with every signal and a song
    // with one of them equally likely to stand out.
    double sum = 0.0;
    double squares = 0.0;
    const auto add = [&](const std::optional<double> &signal,
                         const TrackScorer::ClosenessScale::Spread &spread, double weight) {
        if (signal && weight > 0.0) {
            sum += weight * standardized(*signal, spread);
            squares += weight * weight;
        }
    };
    add(signals.tempo, scale.tempo, weights.tempoWeight);
    add(signals.energy, scale.energy, weights.energyWeight);
    add(signals.audio, scale.audio, weights.audioWeight);
    return squares > 0.0 ? sum / std::sqrt(squares) : 0.0;
}

// The closeness, 0 to 1, that a song earns for its place among the songs
// compared by sound: the genre closeness found at the same place among the
// others. The more of the pool is compared by sound, the less its tags say
// about a typical match, so the plain place takes over by the share of the pool.
double soundCloseness(double combined, const TrackScorer::ClosenessScale &scale)
{
    const auto &sound = scale.bySound;
    if (sound.empty()) {
        return 0.0;
    }
    const auto [first, last] = std::ranges::equal_range(sound, combined);
    const double place = static_cast<double>((first - sound.begin()) + (last - sound.begin()))
        / (2.0 * static_cast<double>(sound.size()));
    const double plain = place * place;
    if (scale.byTags.empty() || scale.byTags.back() <= 0.0) {
        return plain;
    }
    const std::size_t index = std::min(scale.byTags.size() - 1,
                                       static_cast<std::size_t>(place * static_cast<double>(scale.byTags.size())));
    const double share = static_cast<double>(sound.size())
        / static_cast<double>(sound.size() + scale.byTags.size());
    return (1.0 - share) * scale.byTags[index] + share * plain;
}

// Adds the sound components of one pair, on the scale of the pool.
void scoreSound(TrackScorer::Scored &scored, const SoundSignals &signals,
                const TrackScorer::ClosenessScale &scale, const TrackScorer::Weights &weights,
                double genreScale)
{
    if (!signals.audio) {
        // The tags carry the pair. Tempo and energy count from the middle of the
        // pool, so having been measured is worth nothing by itself.
        if (signals.tempo) {
            pushIfNonZero(scored, "tempo", weights.tempoWeight * (*signals.tempo - scale.tempo.mean));
        }
        if (signals.energy) {
            pushIfNonZero(scored, "energy", weights.energyWeight * (*signals.energy - scale.energy.mean));
        }
        return;
    }

    const double soundWeight = weights.tempoWeight + weights.energyWeight + weights.audioWeight;
    if (!(soundWeight > 0.0)) {
        return;
    }
    // The genre weight says what a perfect match is worth. A profile without a
    // genre weight keeps the full reward of its own sound weights.
    const double reward = std::max(weights.genreWeight * genreScale, soundWeight)
        * soundCloseness(combinedSound(signals, scale, weights), scale);

    // One reward, split by what each signal added, keeps the explanation and
    // the learner on the signals they already know.
    const auto part = [](const std::optional<double> &signal,
                         const TrackScorer::ClosenessScale::Spread &spread, double weight) {
        return signal ? weight * std::clamp(0.5 + standardized(*signal, spread) / 6.0, 0.0, 1.0) : 0.0;
    };
    const double tempo = part(signals.tempo, scale.tempo, weights.tempoWeight);
    const double energy = part(signals.energy, scale.energy, weights.energyWeight);
    const double audio = part(signals.audio, scale.audio, weights.audioWeight);
    const double total = tempo + energy + audio;
    if (!(total > 0.0)) {
        return;
    }
    pushIfNonZero(scored, "tempo", reward * tempo / total);
    pushIfNonZero(scored, "energy", reward * energy / total);
    pushIfNonZero(scored, "audio", reward * audio / total);
}

double applyDecayToWeight(double baseWeight, int trackNumber, const TrackScorer::RadioSessionDecay &decay,
                          double floor)
{
    // A zero scoring-weight is an intentional user setting, not an invitation
    // for the session floor to silently turn that signal back on.
    return baseWeight > 0.0
        ? std::max(floor, baseWeight * TrackScorer::computeDecayFactor(trackNumber, decay))
        : baseWeight;
}

} // namespace

namespace TrackScorer {

bool Candidate::hasValidDspClap() const
{
    const bool completeScalars = tempoBpm > 0.0 && std::isfinite(tempoBpm)
        && energy >= 0.0 && std::isfinite(energy);
    return completeScalars || contentGroupId >= 0;
}

bool Candidate::hasValidGenre() const
{
    return std::any_of(genresFolded.cbegin(), genresFolded.cend(), hasInformativeGenre);
}

bool SeedContext::hasValidDspClap() const
{
    const bool completeScalars = contextTempoBpm > 0.0 && std::isfinite(contextTempoBpm)
        && contextEnergy >= 0.0 && std::isfinite(contextEnergy);
    return completeScalars || (embeddingsByGroup != nullptr && hasUsableVector(audioCentroid));
}

bool SeedContext::hasValidGenre() const
{
    return std::any_of(genresFolded.cbegin(), genresFolded.cend(), hasInformativeGenre);
}

Weights defaultWeights()
{
    return {};
}

RadioSessionDecay defaultSessionDecay()
{
    return {};
}

double computeDecayFactor(int trackNumber, const RadioSessionDecay &decay)
{
    if (trackNumber < decay.decayStartTrack) {
        return 1.0;
    }

    const int depth = trackNumber - decay.decayStartTrack;
    if (decay.decayCurve < 0.5) {
        return std::max(0.0, 1.0 - static_cast<double>(depth) * 0.1);
    }
    return std::exp(-static_cast<double>(depth) * 0.15);
}

double applyDecayToNoveltyWeight(double baseWeight, int trackNumber, const RadioSessionDecay &decay)
{
    return applyDecayToWeight(baseWeight, trackNumber, decay, decay.noveltyDecayFloor);
}

double applyDecayToRatingWeight(double baseWeight, int trackNumber, const RadioSessionDecay &decay)
{
    return applyDecayToWeight(baseWeight, trackNumber, decay, decay.ratingDecayFloor);
}

Weights getWeights(bool dspAvailable)
{
    return getWeights(defaultWeights(), dspAvailable);
}

Weights getWeights(const Weights &weights, bool dspAvailable)
{
    Weights effective = weights;
    if (dspAvailable) {
        effective.genreWeight = 0.0;
    } else {
        effective.tempoWeight = 0.0;
        effective.energyWeight = 0.0;
        effective.audioWeight = 0.0;
    }
    return effective;
}

std::vector<WeightSpec> weightSpecs()
{
    const Weights defaults = defaultWeights();
    std::vector<WeightSpec> specs;
    specs.reserve(kWeightEntries.size());
    for (const WeightEntry &entry : kWeightEntries) {
        specs.push_back({entry.key, entry.label, entry.description, entry.minimum, entry.maximum,
                         defaults.*(entry.member), entry.fallbackOnly});
    }
    return specs;
}

bool weightValue(const Weights &weights, std::string_view key, double *value)
{
    const auto entry = findWeightEntry(key);
    if (entry == kWeightEntries.cend()) {
        return false;
    }
    if (value != nullptr) {
        *value = weights.*(entry->member);
    }
    return true;
}

bool setWeightValue(Weights &weights, std::string_view key, double value)
{
    const auto entry = findWeightEntry(key);
    if (entry == kWeightEntries.cend()) {
        return false;
    }
    weights.*(entry->member) = value;
    return true;
}

std::string weightsToJson(const Weights &weights)
{
    muzaiten::native::Json object = muzaiten::native::Json::object();
    for (const WeightEntry &entry : kWeightEntries) {
        object[entry.key] = weights.*(entry.member);
    }
    return muzaiten::native::dumpJson(object);
}

Weights weightsFromJson(std::string_view json, std::string *error)
{
    if (error != nullptr) {
        error->clear();
    }
    Weights weights = defaultWeights();
    if (muzaiten::native::trim(json).empty()) {
        return weights;
    }

    auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) {
        if (error != nullptr) {
            *error = !parsed ? parsed.error() : "radio scoring weights must be a JSON object";
        }
        return weights;
    }

    const muzaiten::native::Json &object = *parsed;
    for (auto it = object.begin(); it != object.end(); ++it) {
        if (findWeightEntry(it.key()) == kWeightEntries.cend()) {
            if (error != nullptr) {
                *error = "unknown radio scoring weight: " + it.key();
            }
            return weights;
        }
    }

    for (const WeightEntry &entry : kWeightEntries) {
        if (!assignNumber(object, entry.key, weights.*(entry.member),
                          entry.minimum, entry.maximum, error)) {
            // Invalid input rejects the whole object: keys assigned before the
            // failing one must not leak through, callers treat error as all-or-nothing.
            return defaultWeights();
        }
    }
    return weights;
}

ClosenessScale closenessScale(const std::vector<Candidate> &pool, const SeedContext &seed,
                              const Weights &weights)
{
    struct Running {
        double count = 0.0;
        double mean = 0.0;
        double squares = 0.0;
        void add(double value)
        {
            count += 1.0;
            const double delta = value - mean;
            mean += delta / count;
            squares += delta * (value - mean);
        }
        ClosenessScale::Spread spread() const
        {
            // Rounding alone must not make equal songs look different.
            const double deviation = count > 1.0 ? std::sqrt(squares / count) : 0.0;
            return {mean, deviation > 1e-9 ? deviation : 0.0};
        }
    };

    ClosenessScale scale;
    Running tempo;
    Running energy;
    Running audio;
    std::vector<SoundSignals> compared;
    const bool seedHasGenre = seed.hasValidGenre();
    for (const Candidate &candidate : pool) {
        const SoundSignals signals = soundSignals(candidate, seed);
        if (signals.tempo) {
            tempo.add(*signals.tempo);
        }
        if (signals.energy) {
            energy.add(*signals.energy);
        }
        if (signals.audio) {
            audio.add(*signals.audio);
            compared.push_back(signals);
        } else {
            scale.byTags.push_back(seedHasGenre && candidate.hasValidGenre()
                                       ? genreCloseness(candidate, seed, weights) : 0.0);
        }
    }
    scale.tempo = tempo.spread();
    scale.energy = energy.spread();
    scale.audio = audio.spread();
    scale.bySound.reserve(compared.size());
    for (const SoundSignals &signals : compared) {
        scale.bySound.push_back(combinedSound(signals, scale, weights));
    }
    std::ranges::sort(scale.bySound);
    std::ranges::sort(scale.byTags);
    return scale;
}

Scored score(const Candidate &candidate, const Affinity &affinity, const SeedContext &seed)
{
    return score(candidate, affinity, seed, defaultWeights());
}

Scored score(const Candidate &candidate, const Affinity &affinity, const SeedContext &seed,
             const Weights &weights)
{
    Scored scored;
    scored.path = candidate.path;

    const double exploration = std::clamp(seed.exploration0To100, 0, 100);
    const ClosenessScale *scale = seed.closenessScale;
    const SoundSignals signals = scale != nullptr ? soundSignals(candidate, seed) : SoundSignals{};
    // Songs of any kind can share a tempo and an energy, so with a scale only a
    // compared sound replaces the tags.
    const bool dspClapAvailable = scale != nullptr ? signals.audio.has_value()
                                                   : hasCompleteDspClapPair(candidate, seed);
    const Weights effectiveWeights = getWeights(weights, dspClapAvailable);

    // Genre is a metadata fallback only. A complete DSP/CLAP pair is richer
    // and more reliable than tags, so it suppresses this component entirely.
    if (effectiveWeights.genreWeight != 0.0 && seed.hasValidGenre() && candidate.hasValidGenre()) {
        const double genreScore = genreCloseness(candidate, seed, effectiveWeights);
        const double explorationScale = genreExplorationScale(exploration);
        pushIfNonZero(scored, "genre", effectiveWeights.genreWeight * genreScore * explorationScale);
    }

    // era: linear proximity in years, both years known.
    const double contextYear = seed.contextYear > 0.0 ? seed.contextYear : static_cast<double>(seed.year);
    if (candidate.year > 0 && contextYear > 0.0) {
        const double delta = std::min(std::abs(static_cast<double>(candidate.year) - contextYear),
                                      effectiveWeights.eraSpanYears);
        pushIfNonZero(scored, "era",
                      effectiveWeights.eraWeight * (1.0 - delta / effectiveWeights.eraSpanYears));
    }

    if (scale != nullptr) {
        scoreSound(scored, signals, *scale, weights, genreExplorationScale(exploration));
    }

    // tempo/energy: acoustic proximity to the current sonic context. Unknown
    // values stay silent so a closed or unfeatured FeatureStore preserves the
    // previous score exactly.
    if (scale == nullptr && candidate.tempoBpm > 0.0 && seed.contextTempoBpm > 0.0) {
        pushIfNonZero(scored, "tempo",
                      effectiveWeights.tempoWeight * octaveTolerantTempoProximity(candidate.tempoBpm,
                                                                                   seed.contextTempoBpm));
    }
    if (scale == nullptr && candidate.energy >= 0.0 && seed.contextEnergy >= 0.0) {
        pushIfNonZero(scored, "energy",
                      effectiveWeights.energyWeight * linearProximity(candidate.energy,
                                                                      seed.contextEnergy,
                                                                      kEnergyFalloff));
    }

    // audio: cosine proximity to the rolling CLAP embedding centroid. Vectors
    // are stored normalized in features.sqlite and the session normalizes the
    // centroid; negative cosine is dissimilarity, not a penalty.
    if (scale == nullptr && candidate.contentGroupId >= 0 && seed.embeddingsByGroup != nullptr
        && !seed.audioCentroid.empty()) {
        const auto it = seed.embeddingsByGroup->find(candidate.contentGroupId);
        if (it != seed.embeddingsByGroup->end()) {
            pushIfNonZero(scored, "audio",
                          effectiveWeights.audioWeight * std::max(0.0, dotProduct(it->second, seed.audioCentroid)));
        }
    }

    // Behavioral signals stay active regardless of metadata or DSP availability.
    // rating: effective rating, with a boost when it is the user's own rating.
    if (candidate.effectiveRating0To100 >= 0) {
        const double base = applyDecayToRatingWeight(effectiveWeights.ratingWeight,
                                                     seed.sessionTrackNumber, seed.sessionDecay)
            * (candidate.effectiveRating0To100 / 100.0);
        pushIfNonZero(scored, "rating",
                      candidate.hasUserRating ? base * effectiveWeights.userRatingBoost : base);
    }

    // history: how much this track has been heard, saturating.
    const int heard = affinity.listenCount + affinity.baselineMax + affinity.finished;
    if (heard > 0) {
        const double ratio = std::min(1.0, std::log1p(heard) / std::log1p(effectiveWeights.historySaturation));
        pushIfNonZero(scored, "history", effectiveWeights.historyWeight * ratio);
    }

    // novelty: reward the unheard, decaying to nothing by kNoveltyZeroAt total
    // plays, and scaled up with exploration.
    const int totalPlays = affinity.playEvents + affinity.listenCount + affinity.baselineMax;
    const double noveltyRatio = std::max(0.0, 1.0 - totalPlays / effectiveWeights.noveltyZeroAt);
    if (noveltyRatio > 0.0) {
        const double explorationScale = 0.5 + exploration / 100.0;
        const double noveltyWeight = applyDecayToNoveltyWeight(effectiveWeights.noveltyWeight,
                                                                seed.sessionTrackNumber, seed.sessionDecay);
        pushIfNonZero(scored, "novelty", noveltyWeight * noveltyRatio * explorationScale);
    }

    // recency: penalize a track played recently, exponentially fading with time.
    if (affinity.lastPlayedAtSecs > 0 && seed.nowSecs > 0) {
        const double days = static_cast<double>(seed.nowSecs - affinity.lastPlayedAtSecs) / 86400.0;
        if (days >= 0.0) {
            pushIfNonZero(scored, "recency",
                          effectiveWeights.recencyPenalty
                              * std::exp(-days / effectiveWeights.recencyHalfLifeDays));
        }
    }

    // skips: penalize a track the user tends to skip (early skips only; the
    // aggregation already excludes skips past the scrobble threshold). The +2
    // smoothing keeps a lone "not right now" skip from branding a low-evidence
    // track (one skip on one spin reads ~0.33, not 1.0); with more spins the
    // rate converges to the truth.
    if (affinity.playEvents > 0 && affinity.skipped > 0) {
        const double skipRate = static_cast<double>(affinity.skipped)
            / (static_cast<double>(affinity.playEvents) + 2.0);
        pushIfNonZero(scored, "skips", effectiveWeights.skipPenalty * skipRate);
    }

    // same-artist: a soft nudge away from an artist heard in the rolling window.
    // Tokenized so multi-artist credits ("A; B", "A feat. B") match component artists.
    // The hard "no same artist within k picks" throttle lives in RadioSession.
    if (FoldKey::artistsOverlap(candidate.artistFolded, seed.recentArtistsFolded)) {
        pushIfNonZero(scored, "same-artist", effectiveWeights.sameArtistPenalty);
    }

    if (seed.tasteProfile != nullptr) {
        const double contribution = TasteProfiles::similarity(*seed.tasteProfile, candidate);
        scored.score += contribution;
        scored.components.push_back({"taste seed: " + seed.tasteProfileName, contribution});
    }

    return scored;
}

} // namespace TrackScorer
