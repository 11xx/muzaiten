#pragma once

#include "reco/TasteProfile.h"

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

// Pure, explainable per-track scoring for the rule-based radio engine (Stage 1).
// No Qt-SQL dependency: callers build the plain data structs from whatever store
// they like. Every score is the sum of named, signed components, all retained on
// the result so Stage 3 can explain a pick without recomputing anything.
namespace TrackScorer {

// One library track under consideration, reduced to the fields scoring needs.
struct Candidate {
    QString path;
    qint64 contentGroupId = -1;     // -1 = no features.sqlite content group
    QString songKey;
    QString artistFolded;
    QString albumKey;              // folded "albumartist\nalbum"
    QStringList genresFolded;
    int year = 0;                  // 0 = unknown
    double tempoBpm = -1.0;         // -1 = unknown
    double energy = -1.0;           // -1 = unknown, expected unit-ish extractor scale
    int effectiveRating0To100 = -1; // -1 = unrated
    bool hasUserRating = false;
    // Optional precomputed L2-normalized audio centroid for synthetic seeds
    // (such as multi-recording Artist Radio). Empty for ordinary tracks.
    QVector<float> audioCentroid;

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
    qint64 lastPlayedAtSecs = 0;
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

// The rolling mood context a candidate is scored against.
struct SeedContext {
    QStringList genresFolded;          // seed + last few played tracks (folded)
    // Normalized folded genre weights for moving-context sessions.
    QHash<QString, double> weightedGenres;
    // Folded genre -> IDF weight (log(taggedLibraryTracks / trackCount(genre))),
    // covering the full library vocabulary so rolling-context genres picked up
    // from played tracks (not just the seed's) resolve too. A genre absent from
    // this map (including an empty map altogether) scores as IDF 0 — it
    // contributes nothing to the genre component. See TrackScorer.cpp for how
    // this is turned into the genre score.
    QHash<QString, double> genreIdf;
    QSet<QString> recentArtistsFolded; // for the soft same-artist term (not the hard constraint)
    int year = 0;
    double contextYear = 0.0;
    double contextTempoBpm = -1.0;
    double contextEnergy = -1.0;
    QVector<float> audioCentroid;       // L2-normalized; empty = unknown
    const QHash<qint64, QVector<float>> *embeddingsByGroup = nullptr;
    qint64 nowSecs = 0;
    int exploration0To100 = 30;        // conservative .. exploratory
    // One-based radio pick number. RadioSession advances it for every queued
    // radio pick, including picks later skipped by the listener.
    int sessionTrackNumber = 1;
    RadioSessionDecay sessionDecay;
    const TasteProfile *tasteProfile = nullptr;
    QString tasteProfileName;

    // A rolling DSP or CLAP context. The candidate's embedding is checked
    // against embeddingsByGroup when scoring.
    bool hasValidDspClap() const;
    bool hasValidGenre() const;
};

struct Component {
    QString name;
    double value = 0.0;
};

struct Scored {
    QString path;
    double score = 0.0;
    QList<Component> components;    // retained for explainability (Stage 3)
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
    QString key;
    QString label;
    QString tooltip;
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
QVector<WeightSpec> weightSpecs();
bool weightValue(const Weights &weights, const QString &key, double *value);
bool setWeightValue(Weights &weights, const QString &key, double value);
Weights weightsFromJson(const QByteArray &json, QString *error = nullptr);
QByteArray weightsToJson(const Weights &weights);

Scored score(const Candidate &candidate, const Affinity &affinity, const SeedContext &seed);
Scored score(const Candidate &candidate, const Affinity &affinity, const SeedContext &seed,
             const Weights &weights);

} // namespace TrackScorer
