#pragma once

#include "reco/TasteProfile.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Pure, explainable per-track scoring for the rule-based radio engine.
// Callers build the plain data structs from whatever store they like. Every
// score is the sum of named, signed components, all retained on the result so
// explanations need no recomputation.
namespace TrackScorer {

// One library track under consideration, reduced to the fields scoring needs.
struct Candidate {
    std::string path;
    std::int64_t contentGroupId = -1; // -1 = no features.sqlite content group
    std::string songKey;
    std::string artistFolded;
    std::string albumKey;             // folded "albumartist\nalbum"
    std::vector<std::string> genresFolded;
    int year = 0;                     // 0 = unknown
    double tempoBpm = -1.0;           // -1 = unknown
    double energy = -1.0;             // -1 = unknown, expected unit-ish extractor scale
    int effectiveRating0To100 = -1;   // -1 = unrated
    bool hasUserRating = false;
    // Optional precomputed L2-normalized audio centroid for synthetic seeds
    // (such as multi-recording Artist Radio). Empty for ordinary tracks.
    std::vector<float> audioCentroid;

    // A candidate-side DSP or CLAP input. Its matching context data is
    // checked when scoring.
    bool hasValidDspClap() const;
    bool hasValidGenre() const;
};

// Aggregated listening history for one track (see ListenHistoryStore).
struct Affinity {
    int playEvents = 0;
    int finished = 0;
    int skipped = 0;
    std::int64_t lastPlayedAtSecs = 0;
    int listenCount = 0;           // local listens + imported listens
    int baselineMax = 0;           // max playcount baseline across services
};

// Session-depth decay keeps novelty and rating influential at the start of
// radio, then lets the rolling sonic context take priority. `decayCurve` below
// 0.5 selects linear decay; 0.5 and above selects exponential decay.
struct RadioSessionDecay {
    int decayStartTrack = 5;
    double decayCurve = 0.0;
    double noveltyDecayFloor = 0.1;
    double ratingDecayFloor = 0.2;
};

// How close the songs of one pool are to the current context. Tags and sound
// measure closeness in units of their own: a shared genre can reach the full
// reward, while the sound of two unrelated songs is already half alike. The
// scale lets a song that is among the closest by sound earn what a song that is
// among the closest by tags earns, so neither kind of evidence crowds the other
// out of a partly analyzed library.
struct ClosenessScale {
    struct Spread {
        double mean = 0.0;
        double deviation = 0.0; // 0 = the pool does not tell songs apart by this signal
    };
    Spread tempo;
    Spread energy;
    Spread audio;
    std::vector<double> bySound; // ascending combined closeness of songs compared by sound
    std::vector<double> byTags;  // ascending genre closeness, 0 to 1, of all other songs
};

// The rolling mood context a candidate is scored against.
struct SeedContext {
    std::vector<std::string> genresFolded;          // seed + last few played tracks (folded)
    // Normalized folded genre weights for moving-context sessions.
    std::unordered_map<std::string, double> weightedGenres;
    // Folded genre -> IDF weight (log(taggedLibraryTracks / trackCount(genre))),
    // covering the full library vocabulary so rolling-context genres picked up
    // from played tracks (not just the seed's) resolve too. A genre absent from
    // this map (including an empty map altogether) scores as IDF 0: it
    // contributes nothing to the genre component.
    std::unordered_map<std::string, double> genreIdf;
    std::unordered_set<std::string> recentArtistsFolded; // for the soft same-artist term (not the hard constraint)
    int year = 0;
    double contextYear = 0.0;
    double contextTempoBpm = -1.0;
    double contextEnergy = -1.0;
    std::vector<float> audioCentroid;       // L2-normalized; empty = unknown
    const std::unordered_map<std::int64_t, std::vector<float>> *embeddingsByGroup = nullptr;
    // Null scores every pair by itself, without knowing the rest of the pool.
    const ClosenessScale *closenessScale = nullptr;
    std::int64_t nowSecs = 0;
    int exploration0To100 = 30;        // conservative .. exploratory
    // One-based radio pick number. RadioSession advances it for every queued
    // radio pick, including picks later skipped by the listener.
    int sessionTrackNumber = 1;
    RadioSessionDecay sessionDecay;
    const TasteProfile *tasteProfile = nullptr;
    std::string tasteProfileName;

    // A rolling DSP or CLAP context. The candidate's embedding is checked
    // against embeddingsByGroup when scoring.
    bool hasValidDspClap() const;
    bool hasValidGenre() const;
};

struct Component {
    std::string name;
    double value = 0.0;
};

struct Scored {
    std::string path;
    double score = 0.0;
    std::vector<Component> components;    // retained for explainability
};

// Runtime-tunable scorer weights. AppCore reads a JSON object from the
// library-DB setting `radio.scoringWeights`; omitted fields keep these defaults.
struct Weights {
    double genreWeight = 3.0;
    double genreIdfSaturation = 4.0;
    double genreCrowdingSoftLimit = 3.0;
    double eraWeight = 1.0;
    double eraSpanYears = 30.0;
    double tempoWeight = 0.4;
    double energyWeight = 0.6;
    double audioWeight = 1.2;
    double ratingWeight = 1.5;
    double userRatingBoost = 1.25;
    double historyWeight = 1.0;
    double historySaturation = 50.0;
    double noveltyWeight = 0.8;
    double noveltyZeroAt = 10.0;
    double recencyPenalty = -2.0;
    double recencyHalfLifeDays = 14.0;
    double skipPenalty = -2.5;
    double sameArtistPenalty = -0.6;
};

struct WeightSpec {
    std::string key;
    std::string label;
    std::string tooltip;
    double minimum = 0.0;
    double maximum = 0.0;
    double defaultValue = 0.0;
    // Applies only when DSP/CLAP features are unavailable for a pair; getWeights() zeroes it otherwise.
    bool fallbackOnly = false;
};

Weights defaultWeights();
RadioSessionDecay defaultSessionDecay();
// `trackNumber` is one-based. The configured threshold itself retains full
// weight; later picks decay. Disabled base weights remain disabled.
double computeDecayFactor(int trackNumber, const RadioSessionDecay &decay);
double applyDecayToNoveltyWeight(double baseWeight, int trackNumber,
                                 const RadioSessionDecay &decay);
double applyDecayToRatingWeight(double baseWeight, int trackNumber,
                                const RadioSessionDecay &decay);
// Effective per-pair weights. Complete DSP/CLAP pairs suppress genre; incomplete
// pairs suppress DSP/CLAP and use genre as the metadata fallback.
Weights getWeights(bool dspAvailable);
Weights getWeights(const Weights &weights, bool dspAvailable);
std::vector<WeightSpec> weightSpecs();
bool weightValue(const Weights &weights, std::string_view key, double *value);
bool setWeightValue(Weights &weights, std::string_view key, double value);
Weights weightsFromJson(std::string_view json, std::string *error = nullptr);
std::string weightsToJson(const Weights &weights);

// Measures `pool` against the context. Its own closenessScale is ignored.
ClosenessScale closenessScale(const std::vector<Candidate> &pool, const SeedContext &seed,
                              const Weights &weights);

Scored score(const Candidate &candidate, const Affinity &affinity, const SeedContext &seed);
Scored score(const Candidate &candidate, const Affinity &affinity, const SeedContext &seed,
             const Weights &weights);

} // namespace TrackScorer
