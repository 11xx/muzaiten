#pragma once

#include "app/StoreFile.h"

#include "core/Track.h"
#include "reco/RadioMix.h"
#include "reco/TasteProfile.h"
#include "reco/SelectedRadioLibrary.h"
#include "reco/TrackScorer.h"

#include "native/Json.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class Database;
class FeatureStore;
class ListenHistoryStore;
class RadioSession;
namespace muzaiten::domain { class HistoryPath; class HistoryStore; }

// Whether artist and title say which song a file holds. The scanner fills in
// "[unknown artist]" and the file name for a file without tags, and every
// album has a "01".
bool textIdentifiesSong(std::string_view artist);

// The library, analysis and listening-history reads that turn a radio request
// into a session's inputs. Borrows its stores, so every call runs on the thread
// that owns them: AppCore's own stores on the runtime thread, or a worker's
// RadioWorkerStores during a start preparation. A null store reads as empty.
class RadioSources final {
public:
    using GroupPeersMap = std::unordered_map<std::int64_t, std::vector<std::string>>;

    RadioSources(const Database *library, const FeatureStore *features, const ListenHistoryStore *history);
    RadioSources(const Database *library, const FeatureStore *features,
        std::shared_ptr<const muzaiten::domain::HistoryPath> selected,
        std::shared_ptr<const GroupPeersMap> groupPeers = {}, std::function<bool()> cancelled = {});

    const Database *library() const { return m_library; }
    const FeatureStore *features() const;
    GroupPeersMap selectedGroupPeers() const;

    bool isOpen() const;
    std::string error() const;
    std::int64_t revision() const;
    muzaiten::domain::CoreResult<muzaiten::domain::GenreSettings> genreSettings() const;
    Track trackForPath(const std::string &path) const;
    std::vector<Track> randomTracks(int count, const std::unordered_set<std::string> &excludePaths) const;
    std::vector<Track> tracksForArtist(const std::string &artist) const;
    // Whether tracksForArtist(artist) finds this track.
    bool isByArtist(const Track &track, const std::string &artist) const;
    std::vector<std::pair<std::string, int>> genreCountsForArtist(const std::string &artist) const;
    std::unordered_set<std::string> flaggedPaths(Database::TrackFlag flag) const;
    bool trackFlag(const std::string &path, Database::TrackFlag flag) const;
    bool trackFlag(const Track &track, Database::TrackFlag flag) const;
    // Whether the listener keeps this artist or album out of radio.
    // Exclusions that match requestedArtist, the one a listener asked for, do not count.
    bool isExcluded(std::string_view artist, std::string_view album, std::string_view requestedArtist = {}) const;
    // Whether this song can be the first one of the radio of an artist.
    bool canOpenArtistRadio(const Track &track, std::string_view requestedArtist) const;

    std::vector<std::string> foldedGenresForTrack(const std::string &path,
                                                  const std::unordered_map<std::string, std::string> &genreAliases,
                                                  const std::unordered_set<std::string> &ignoredRadioGenres) const;
    // Library-wide path -> song key map with content groups merged
    // (SongIdentity::resolvedSongKeys). Reads every track: library scale.
    std::unordered_map<std::string, std::string> resolvedSongKeys() const;
    void attachFeatures(std::vector<TrackScorer::Candidate> &candidates) const;
    void attachFeatures(TrackScorer::Candidate &candidate) const;
    std::vector<std::string> neighborCandidatePaths(const std::vector<std::string> &anchorPaths) const;
    std::vector<std::string> expandedNeighborCandidatePaths(const std::vector<std::string> &anchorPaths,
                                                            int maxTracks = 2000) const;
    std::unordered_map<std::int64_t, std::vector<float>> embeddingsForSession(
        const std::vector<TrackScorer::Candidate> &pool,
        const std::vector<TrackScorer::Candidate> &anchors = {}) const;
    // The older library keeps release groups with its albums, so a Track read
    // from it has none. Fills it in, for the album key that candidates carry.
    Track withReleaseGroup(Track track) const;
    TrackScorer::Candidate seedCandidate(const Track &seed, const std::vector<std::string> &seedGenresFolded,
                                         const std::unordered_map<std::string, std::string> &resolvedSongKeys) const;
    std::vector<TrackScorer::Candidate> candidatePool(const std::vector<std::string> &informativeGenres,
                                                      const std::unordered_map<std::string, std::string> &genreAliases,
                                                      const std::unordered_set<std::string> &ignoredRadioGenres,
                                                      const std::unordered_map<std::string, std::string> &resolvedSongKeys,
                                                      const std::vector<std::string> &neighborAnchorPaths = {}) const;
    std::vector<TrackScorer::Candidate> fallbackPool(int limit,
                                                     const std::unordered_map<std::string, std::string> &genreAliases,
                                                     const std::unordered_set<std::string> &ignoredRadioGenres,
                                                     const std::unordered_map<std::string, std::string> &resolvedSongKeys) const;
    // The candidates of a mix, chosen from the whole library. A large result
    // is a random selection of at most `limit`.
    std::vector<TrackScorer::Candidate> mixPool(RadioMix::Mode mode, int limit, std::int64_t nowSecs,
                                                const std::unordered_map<std::string, TrackScorer::Affinity> &affinities,
                                                const std::unordered_map<std::string, std::string> &genreAliases,
                                                const std::unordered_set<std::string> &ignoredRadioGenres,
                                                const std::unordered_map<std::string, std::string> &resolvedSongKeys) const;
    std::unordered_map<std::string, double> genreIdf(const std::unordered_map<std::string, std::string> &genreAliases,
                                                     const std::unordered_set<std::string> &ignoredRadioGenres) const;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities(
        const std::unordered_map<std::string, std::string> &resolvedSongKeys) const;
    Track bestCopyForPick(const Track &track, const std::unordered_set<std::string> &blockedPaths) const;
    Track resolvePick(const std::string &path, const std::unordered_set<std::string> &blockedPaths) const;

private:
    struct Selected;
    struct Exclusions;
    // Artists and albums the listener keeps out of Radio, by name.
    Track bestCopy(const Track &track, const std::unordered_set<std::string> &blockedPaths) const;
    bool ensureCatalogueSnapshot(bool allowCompile) const;
    const SelectedRadioLibrary::Files &localFiles() const;
    const SelectedRadioLibrary::File *localFile(const std::string &path) const;
    std::vector<RadioCandidateRow> localCandidateRows(
        int limit, const std::vector<std::string> &paths = {},
        const std::vector<std::string> &genres = {},
        const std::unordered_map<std::string, std::string> &aliases = {},
        const std::unordered_set<std::string> &ignored = {}) const;
    std::unordered_map<std::string, TrackScorer::Affinity> localAffinities(
        const std::unordered_map<std::string, std::string> &keys,
        const std::unordered_set<std::string> &noLearn) const;
    std::shared_ptr<Selected> m_selected;
    // Read once: each use of these sources is one draw or one preparation.
    mutable std::shared_ptr<const Exclusions> m_exclusions;
    const Database *m_library = nullptr;
    const FeatureStore *m_features = nullptr;
    const ListenHistoryStore *m_history = nullptr;
};

// Where a worker opens its own connections, and whether the analysis store is
// part of radio at all (it is only when AppCore's own copy opened).
struct RadioStorePaths {
    StoreFile library;
    std::string features;
    StoreFile history;
    bool featuresOpen = false;
    std::shared_ptr<const muzaiten::domain::HistoryPath> selected = {};
    // Ends the wait for a running library build, and a build of its own.
    std::function<bool()> cancelled = {};
};

// Read-only connections that one start preparation opens and closes on its
// worker thread. Every library read happens inside one read transaction, so
// the preparation sees a single library snapshot, and libraryRevision() names
// it (Database::searchContentState): a different live revision at completion
// means the library changed after the snapshot was taken.
class RadioWorkerStores final {
public:
    explicit RadioWorkerStores(const RadioStorePaths &paths);
    ~RadioWorkerStores();

    RadioWorkerStores(const RadioWorkerStores &) = delete;
    RadioWorkerStores &operator=(const RadioWorkerStores &) = delete;

    bool isOpen() const { return m_error.empty(); }
    std::string error() const { return m_error; }
    std::int64_t libraryRevision() const { return m_libraryRevision; }
    RadioSources sources() const;

private:
    std::unique_ptr<Database> m_library;
    std::unique_ptr<FeatureStore> m_features;
    std::unique_ptr<ListenHistoryStore> m_history;
    std::optional<RadioSources> m_selected;
    std::int64_t m_libraryRevision = -1;
    bool m_inTransaction = false;
    std::string m_error;
};

// A worker preparation's result with the library revision of the snapshot it
// read. storesOpen is false when the worker could not open its stores.
template <typename Result>
struct RadioPrepared {
    bool storesOpen = false;
    std::string error;
    std::int64_t libraryRevision = -1;
    Result result;
};

// Inputs of a seeded (Start Radio) session. `seedsMissing` reports that a
// requested seed has left the library, which ends the start.
struct SeededRadioInputs {
    bool seedsMissing = false;
    std::vector<std::string> seedPaths;
    std::vector<TrackScorer::Candidate> anchors;
    std::vector<TrackScorer::Candidate> pool;
    std::unordered_map<std::string, double> genreIdf;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    std::unordered_map<std::int64_t, std::vector<float>> embeddings;
    RadioSources::GroupPeersMap groupPeers;
};

SeededRadioInputs prepareSeededRadio(const RadioSources &sources,
                                     const std::vector<std::string> &requestedSeedPaths);

// Optional test seam allowing callers to construct RadioSession instances with
// a deterministic RNG.
struct RadioSessionFactory {
    std::function<std::unique_ptr<RadioSession>(
        std::vector<TrackScorer::Candidate>, std::unordered_map<std::string, TrackScorer::Affinity>,
        std::unordered_map<std::string, double>, TrackScorer::Candidate, int, std::int64_t,
        TrackScorer::Weights, std::unordered_map<std::int64_t, std::vector<float>>,
        TrackScorer::RadioSessionDecay)> makeSeeded;
    std::function<std::shared_ptr<RadioSession>(
        std::vector<TrackScorer::Candidate>, std::unordered_map<std::string, TrackScorer::Affinity>,
        std::unordered_map<std::string, double>, int, std::int64_t, TrackScorer::Weights,
        std::unordered_map<std::int64_t, std::vector<float>>,
        TrackScorer::RadioSessionDecay)> makeAnchorless;
};

// A mix or taste-seed (pool) start, fully decided by the runtime thread before the
// preparation runs; the preparation draws the opening picks too.
struct PoolRadioRequest {
    std::string mode;
    std::optional<TasteProfile> taste;
    std::string tasteName;
    int batchSize = 15;
    int exploration = 30;
    TrackScorer::Weights weights;
    TrackScorer::RadioSessionDecay sessionDecay;
    std::int64_t nowSecs = 0;
    RadioSessionFactory sessionFactory;
};

// An empty `session` means the request cannot start: the filtered pool, the
// taste seed or the opening picks came out empty.
struct PoolRadioStart {
    std::shared_ptr<RadioSession> session;
    std::vector<Track> picks;
    RadioSources::GroupPeersMap groupPeers;
};

PoolRadioStart preparePoolRadio(const RadioSources &sources, const PoolRadioRequest &request);

// Inputs of an artist-seeded session. An empty `representative` means the
// artist has left the library.
struct ArtistRadioInputs {
    Track representative;
    TrackScorer::Candidate seedCandidate;
    std::vector<TrackScorer::Candidate> pool;
    std::unordered_map<std::string, double> genreIdf;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    std::unordered_map<std::int64_t, std::vector<float>> embeddings;
    RadioSources::GroupPeersMap groupPeers;
};

ArtistRadioInputs prepareArtistRadio(const RadioSources &sources, const std::string &artistName);

// Inputs of the ambient Radio shuffle session, drawn around `seed`: the
// current track when it is in the library, otherwise empty.
struct ShuffleRadioInputs {
    Track seed;
    std::vector<TrackScorer::Candidate> pool;
    std::unordered_map<std::string, double> genreIdf;
    std::unordered_map<std::string, TrackScorer::Affinity> affinities;
    std::unordered_map<std::int64_t, std::vector<float>> embeddings;
    RadioSources::GroupPeersMap groupPeers;
};

ShuffleRadioInputs prepareShuffleRadio(const RadioSources &sources, const std::string &currentPath);

// A saved session (the "radio.session.state" document) to resume, with the
// runtime-thread values its rebuild depends on.
struct RestoredRadioRequest {
    muzaiten::native::Json state = muzaiten::native::Json::object();
    std::string kind;
    std::string anchorMode;
    int exploration = 30;
    std::int64_t nowSecs = 0;
    TrackScorer::Weights weights;
    TrackScorer::RadioSessionDecay sessionDecay;
    std::string currentPath;
};

// The rebuilt session with its constraint state restored. A null `session`
// means the saved state is malformed or stale and is to be cleared;
// `discardReason`, when set, says why.
struct RestoredRadio {
    std::shared_ptr<RadioSession> session;
    std::vector<std::string> seedPaths;
    std::string seedPath;
    std::string artistName;
    std::string representativePath;
    std::vector<std::string> artistWitnessPaths;
    RadioSources::GroupPeersMap groupPeers;
    std::string discardReason;
};

RestoredRadio prepareRestoredRadio(const RadioSources &sources, const RestoredRadioRequest &request);
