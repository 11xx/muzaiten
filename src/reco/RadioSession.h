#pragma once

#include "core/Track.h"
#include "native/Json.h"
#include "reco/TrackScorer.h"

#include <cstdint>
#include <functional>
#include <random>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// A radio recommendation session: turns a scored candidate pool into a
// constraint-sequenced stream of picks. Seeded Start Radio sessions keep the
// seed's genres as a mood anchor; anchorless sessions start without a seed and
// let notePlayed() build the mood solely from the rolling listening context.
// Sequencing is the hard part (a deterministic top-1 queue feels dead), so
// picks are a weighted-random draw among the top-scoring candidates, subject to
// hard constraints (artist/album throttling, no repeats) that are enforced
// before scoring rather than as score terms. Plain C++ value object: PlayerCore's
// provider closure calls it on the main thread. Not thread-safe.
class RadioSession final {
public:
    enum class ContextMode { PermanentAnchor, MovingContext };

    struct PickReason {
        std::string path;
        std::vector<TrackScorer::Component> components;
    };

    // The seed candidate anchors the mood: its genres are always part of the
    // rolling genre window (stoplisted placeholder genres are filtered out
    // first, see GenreTags::informative). `genreIdf` is the library-wide
    // folded-genre -> IDF map (see TrackScorer::SeedContext::genreIdf); an
    // empty map makes every genre score as IDF 0. `nowSecs` fixes "now" for
    // recency scoring (injected so tests are deterministic). `rng` defaults to
    // the global generator; tests pass a privately-seeded one for reproducible
    // picks.
    RadioSession(std::vector<TrackScorer::Candidate> pool,
                 std::unordered_map<std::string, TrackScorer::Affinity> affinities,
                 std::unordered_map<std::string, double> genreIdf,
                 TrackScorer::Candidate seed,
                 int exploration0To100,
                 std::int64_t nowSecs,
                 std::mt19937_64 *rng = nullptr,
                 TrackScorer::Weights weights = TrackScorer::defaultWeights(),
                 std::unordered_map<std::int64_t, std::vector<float>> embeddingsByGroup = {},
                 TrackScorer::RadioSessionDecay sessionDecay = TrackScorer::defaultSessionDecay());

    // Anchorless ambient-radio mode: no fixed seed, so rollingGenres() starts
    // empty and becomes the last few notePlayed() tracks.
    RadioSession(std::vector<TrackScorer::Candidate> pool,
                 std::unordered_map<std::string, TrackScorer::Affinity> affinities,
                 std::unordered_map<std::string, double> genreIdf,
                 int exploration0To100,
                 std::int64_t nowSecs,
                 std::mt19937_64 *rng = nullptr,
                 TrackScorer::Weights weights = TrackScorer::defaultWeights(),
                 std::unordered_map<std::int64_t, std::vector<float>> embeddingsByGroup = {},
                 TrackScorer::RadioSessionDecay sessionDecay = TrackScorer::defaultSessionDecay());

    RadioSession(std::vector<TrackScorer::Candidate> pool,
                 std::unordered_map<std::string, TrackScorer::Affinity> affinities,
                 std::unordered_map<std::string, double> genreIdf,
                 std::vector<TrackScorer::Candidate> anchors,
                 ContextMode contextMode,
                 int exploration0To100,
                 std::int64_t nowSecs,
                 std::mt19937_64 *rng = nullptr,
                 TrackScorer::Weights weights = TrackScorer::defaultWeights(),
                 std::unordered_map<std::int64_t, std::vector<float>> embeddingsByGroup = {},
                 TrackScorer::RadioSessionDecay sessionDecay = TrackScorer::defaultSessionDecay());

    // Up to `count` picks scored against the CURRENT rolling context, resolved to
    // full Tracks via `resolveTrack`. `excludePaths` (typically the live queue)
    // and the session's own already-picked/played paths are hard-excluded.
    std::vector<Track> nextTracks(int count, const std::unordered_set<std::string> &excludePaths,
                                  const std::function<Track(const std::string &path)> &resolveTrack);

    // Batch generation can score on a worker using path-only placeholder
    // Tracks, then resolve the selected paths to the preferred playable copies
    // on the GUI thread. Teach the completed session about that substitution so
    // explanations, repeat prevention, and later notePlayed() calls follow the
    // path that actually entered the queue.
    void aliasResolvedPath(const std::string &candidatePath, const std::string &resolvedPath);

    // Reconcile queued generated identities without confirming any survivor;
    // returns whether the ordered pending list changed.
    bool retainPendingPaths(const std::vector<std::string> &orderedPaths);

    // Feed every track that actually becomes current while radio is active
    // (the seed, radio picks, and user-queued interruptions). Advances the
    // rolling context: last-3 artists, the last-3-played genre window, and the
    // per-session album counts.
    void notePlayed(const Track &track);

    // Report that a song already passed to notePlayed() was rejected early. It
    // leaves the rolling context, and later picks lean away from what sets the
    // skipped songs of this session apart from the heard ones.
    void noteSkipped(const Track &track);

    // Give back picks that were queued and never became current. Repeat, album
    // and depth limits forget them, so a later batch may choose them again.
    void returnPicks(const std::vector<std::string> &paths);

    // A selected aggregate seed belongs to the session snapshot. An empty name
    // deactivates its score term for future picks.
    void setTasteProfile(const std::string &name, TasteProfile profile);
    std::string tasteProfileName() const;
    std::string tasteProfileBytes() const;

    // Live-updates the exploration knob (e.g. the player-bar "Adventurous" boost
    // or a persisted-setting change). SeedContext::exploration0To100 is rebuilt
    // fresh from m_exploration inside nextTracks() on every call, so this takes
    // effect starting with the NEXT pick, never retroactively rescoring picks
    // already handed out.
    void setExploration(int exploration0To100);
    void setWeights(TrackScorer::Weights weights);
    void setSessionDecay(TrackScorer::RadioSessionDecay decay);

    // Terse, data-driven explanation for a pick made this session (component
    // names + rounded contributions). Empty when the path was never picked here.
    std::string reasonFor(const std::string &path) const;

    // Stored scorer components for a pick made this session. Empty when unknown.
    std::vector<TrackScorer::Component> reasonComponentsFor(const std::string &path) const;

    // Pick explanations in generation order. Deliberately live-only: restored
    // sessions resume sequencing but do not resurrect pre-restart explanations.
    std::vector<PickReason> pickReasons() const;

    // Sequencing state and the optional aggregate seed. Pick reasons are not
    // included: restored pre-restart rows can continue sequencing correctly, but
    // only new picks have freshly computed explanations.
    muzaiten::native::Json constraintState() const;

    // Counts every change to state a later batch would be scored against: the
    // owned RNG, the anchor cursor, recorded picks, resolved-path aliases and
    // retained pending paths.
    //
    // A batch can mutate all of that and still return nothing, when every
    // candidate it chose fails to resolve. Callers that decide whether an
    // in-flight batch's snapshot is now stale must compare this rather than
    // whether picks came back, or a queue-silent mutation goes unnoticed.
    std::uint64_t mutationGeneration() const { return m_mutationGeneration; }
    void restoreConstraintState(const muzaiten::native::Json &state);

    // Pure classifier for AppCore's radio re-roll heuristic: true when a play
    // ended before crossing the scrobble threshold (half the track's duration,
    // capped at 4 minutes), the same rule ListenTracker and
    // ListenHistoryStore::trackAffinities use to separate "listened" from
    // "rejected". Callers are responsible for checking outcome == "skipped" and
    // source == "radio" themselves; this only judges the timing.
    static bool isEarlySkip(std::int64_t playedMs, std::int64_t durationMs);

private:
    struct PlayedScalars {
        double tempoBpm = -1.0;
        double energy = -1.0;
    };

    struct ConfirmedContextEntry {
        std::string path;
        double weight = 0.0;
    };

    struct Outcome {
        std::string path;
        bool skipped = false;
    };

    // What the skips of this session say about the next pick. Empty without a skip.
    struct SkipLean {
        std::vector<float> direction; // from the heard songs towards the skipped ones
        double mean = 0.0;            // of the pool along that direction
        double deviation = 0.0;       // 0 = no usable direction
        double trust = 0.0;           // 0 to 1, grows with the number of skips
        std::vector<std::pair<const TrackScorer::Candidate *, double>> skipped; // weight fades with later plays
    };
    SkipLean skipLean() const;
    double leanFor(const TrackScorer::Candidate &candidate, const SkipLean &lean) const;
    // Scores one candidate against the context and the skips of this session.
    TrackScorer::Scored scoreCandidate(const TrackScorer::Candidate &candidate,
                                       const TrackScorer::SeedContext &context, const SkipLean &lean) const;

    TrackScorer::SeedContext movingContext(const TrackScorer::Candidate *anchor) const;
    TrackScorer::SeedContext permanentMultiContext(const TrackScorer::Candidate *anchor,
                                                   const std::vector<std::string> &recentArtists) const;
    const TrackScorer::Candidate *nextAnchor();
    void consumeAnchor();
    std::vector<std::string> pendingArtists() const;
    bool anchorExcluded(const TrackScorer::Candidate &candidate) const;
    double drawRandomDouble();
    std::uint64_t nextOwnedRandom();
    std::uint64_t ownedBounded(std::uint64_t bound);

    // Rolling genre window: seed genres unioned with the last few played tracks'
    // genres; the seed anchors the mood and the window lets it drift.
    std::vector<std::string> rollingGenres() const;
    double rollingTempoBpm() const;
    double rollingEnergy() const;
    std::vector<float> rollingAudioCentroid() const;
    // Score-ordered eligible candidates for the current context, honoring the hard
    // constraints (excludePaths + the per-batch recent-artist list).
    void recordPick(const TrackScorer::Candidate &candidate, const TrackScorer::Scored &scored,
                    const std::string &resolvedPath);

    std::uint64_t m_mutationGeneration = 0;
    ContextMode m_contextMode = ContextMode::PermanentAnchor;
    bool m_vectorAnchorSession = false;
    std::vector<TrackScorer::Candidate> m_anchors;
    std::unordered_set<std::string> m_anchorPaths;
    std::unordered_set<std::string> m_anchorSongKeys;
    std::vector<ConfirmedContextEntry> m_confirmedContext;
    std::unordered_map<std::string, std::string> m_contextSourcePaths;
    std::vector<std::string> m_pendingPaths;
    std::vector<int> m_anchorRoundOrder;
    int m_anchorCursor = 0;
    std::uint64_t m_ownedRngState = 0;
    bool m_usesOwnedRng = false;

    std::vector<TrackScorer::Candidate> m_pool;
    std::unordered_map<std::string, TrackScorer::Affinity> m_affinities;
    std::unordered_map<std::string, TrackScorer::Candidate> m_byPath; // pool + anchors, for notePlayed lookups
    std::unordered_map<std::string, double> m_genreIdf;
    std::unordered_map<std::int64_t, std::vector<float>> m_embeddingsByGroup;
    TrackScorer::Candidate m_seed;
    TrackScorer::Weights m_weights;
    TrackScorer::RadioSessionDecay m_sessionDecay = TrackScorer::defaultSessionDecay();
    TasteProfile m_tasteProfile;
    std::string m_tasteProfileName;
    int m_generatedPickCount = 0;
    int m_exploration = 30;
    std::int64_t m_nowSecs = 0;
    std::mt19937_64 *m_rng = nullptr;

    std::vector<std::string> m_recentArtists;              // last 3 played/picked (folded, consecutive-deduped)
    std::vector<std::vector<std::string>> m_playedGenres;  // last 3 played tracks' folded genres
    std::vector<PlayedScalars> m_playedScalars;            // last 3 played tracks' known acoustic scalars
    std::vector<std::int64_t> m_playedContentGroups;       // last 3 played tracks' feature groups (-1 = unknown)
    std::vector<Outcome> m_outcomes;                       // recent songs that became current, oldest first
    std::unordered_map<std::string, int> m_albumCounts;    // albumKey -> tracks committed this session
    std::unordered_set<std::string> m_usedPaths;           // never pick/repeat a path twice
    std::unordered_set<std::string> m_usedSongKeys;        // never pick/repeat a song twice through duplicate files
    std::unordered_map<std::string, std::vector<TrackScorer::Component>> m_pickReasons;
    std::vector<std::string> m_pickReasonOrder;
};
