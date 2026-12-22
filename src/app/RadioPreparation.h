#pragma once

#include "app/StoreFile.h"

#include "core/Track.h"
#include "reco/TasteProfile.h"
#include "reco/SelectedRadioLibrary.h"
#include "reco/TrackScorer.h"

#include "native/Json.h"

#include <QHash>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <memory>
#include <optional>

class Database;
class FeatureStore;
class ListenHistoryStore;
class RadioSession;
namespace muzaiten::domain { class HistoryPath; class HistoryStore; }

// The library, analysis and listening-history reads that turn a radio request
// into a session's inputs. Borrows its stores, so every call runs on the thread
// that owns them: AppCore's own stores on the runtime thread, or a worker's
// RadioWorkerStores during a start preparation. A null store reads as empty.
class RadioSources final {
public:
    RadioSources(const Database *library, const FeatureStore *features, const ListenHistoryStore *history);
    RadioSources(const Database *library, const FeatureStore *features,
        std::shared_ptr<const muzaiten::domain::HistoryPath> selected,
        std::shared_ptr<const QHash<qint64, QStringList>> groupPeers = {});

    const Database *library() const { return m_library; }
    const FeatureStore *features() const;
    QHash<qint64, QStringList> selectedGroupPeers() const;

    bool isOpen() const;
    QString error() const;
    qint64 revision() const;
    muzaiten::domain::CoreResult<muzaiten::domain::GenreSettings> genreSettings() const;
    Track trackForPath(const QString &path) const;
    QVector<Track> randomTracks(int count, const QSet<QString> &excludePaths) const;
    QVector<Track> tracksForArtist(const QString &artist) const;
    QVector<QPair<QString, int>> genreCountsForArtist(const QString &artist) const;
    QSet<QString> flaggedPaths(Database::TrackFlag flag) const;
    bool trackFlag(const QString &path, Database::TrackFlag flag) const;
    bool trackFlag(const Track &track, Database::TrackFlag flag) const;

    QStringList foldedGenresForTrack(const QString &path, const QHash<QString, QString> &genreAliases,
                                     const QSet<QString> &ignoredRadioGenres) const;
    // Library-wide path -> song key map with content groups merged
    // (SongIdentity::resolvedSongKeys). Reads every track: library scale.
    QHash<QString, QString> resolvedSongKeys() const;
    void attachFeatures(QVector<TrackScorer::Candidate> &candidates) const;
    void attachFeatures(TrackScorer::Candidate &candidate) const;
    QStringList neighborCandidatePaths(const QStringList &anchorPaths) const;
    QStringList expandedNeighborCandidatePaths(const QStringList &anchorPaths, int maxTracks = 2000) const;
    QHash<qint64, QVector<float>> embeddingsForSession(const QVector<TrackScorer::Candidate> &pool,
                                                       const QVector<TrackScorer::Candidate> &anchors = {}) const;
    TrackScorer::Candidate seedCandidate(const Track &seed, const QStringList &seedGenresFolded,
                                         const QHash<QString, QString> &resolvedSongKeys) const;
    QVector<TrackScorer::Candidate> candidatePool(const QStringList &informativeGenres,
                                                  const QHash<QString, QString> &genreAliases,
                                                  const QSet<QString> &ignoredRadioGenres,
                                                  const QHash<QString, QString> &resolvedSongKeys,
                                                  const QStringList &neighborAnchorPaths = {}) const;
    QVector<TrackScorer::Candidate> fallbackPool(int limit, const QHash<QString, QString> &genreAliases,
                                                 const QSet<QString> &ignoredRadioGenres,
                                                 const QHash<QString, QString> &resolvedSongKeys) const;
    QHash<QString, double> genreIdf(const QHash<QString, QString> &genreAliases,
                                    const QSet<QString> &ignoredRadioGenres) const;
    QHash<QString, TrackScorer::Affinity> affinities(const QHash<QString, QString> &resolvedSongKeys) const;
    Track bestCopyForPick(const Track &track, const QSet<QString> &blockedPaths) const;
    Track resolvePick(const QString &path, const QSet<QString> &blockedPaths) const;

private:
    struct Selected;
    bool ensureCatalogueSnapshot(bool allowCompile) const;
    const SelectedRadioLibrary::Files &localFiles() const;
    const SelectedRadioLibrary::File *localFile(const QString &path) const;
    QVector<RadioCandidateRow> localCandidateRows(int limit, const QStringList &paths = {},
        const QStringList &genres = {}, const QHash<QString, QString> &aliases = {},
        const QSet<QString> &ignored = {}) const;
    QHash<QString, TrackScorer::Affinity> localAffinities(const QHash<QString, QString> &keys,
        const QSet<QString> &noLearn) const;
    std::shared_ptr<Selected> m_selected;
    const Database *m_library = nullptr;
    const FeatureStore *m_features = nullptr;
    const ListenHistoryStore *m_history = nullptr;
};

// Where a worker opens its own connections, and whether the analysis store is
// part of radio at all (it is only when AppCore's own copy opened).
struct RadioStorePaths {
    StoreFile library;
    QString features;
    StoreFile history;
    bool featuresOpen = false;
    std::shared_ptr<const muzaiten::domain::HistoryPath> selected = {};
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

    bool isOpen() const { return m_error.isEmpty(); }
    QString error() const { return m_error; }
    qint64 libraryRevision() const { return m_libraryRevision; }
    RadioSources sources() const;

private:
    std::unique_ptr<Database> m_library;
    std::unique_ptr<FeatureStore> m_features;
    std::unique_ptr<ListenHistoryStore> m_history;
    std::optional<RadioSources> m_selected;
    qint64 m_libraryRevision = -1;
    bool m_inTransaction = false;
    QString m_error;
};

// A worker preparation's result with the library revision of the snapshot it
// read. storesOpen is false when the worker could not open its stores.
template <typename Result>
struct RadioPrepared {
    bool storesOpen = false;
    QString error;
    qint64 libraryRevision = -1;
    Result result;
};

// Inputs of a seeded (Start Radio) session. `seedsMissing` reports that a
// requested seed has left the library, which ends the start.
struct SeededRadioInputs {
    bool seedsMissing = false;
    QStringList seedPaths;
    QVector<TrackScorer::Candidate> anchors;
    QVector<TrackScorer::Candidate> pool;
    QHash<QString, double> genreIdf;
    QHash<QString, TrackScorer::Affinity> affinities;
    QHash<qint64, QVector<float>> embeddings;
    QHash<qint64, QStringList> groupPeers;
};

SeededRadioInputs prepareSeededRadio(const RadioSources &sources, const QStringList &requestedSeedPaths);

// Optional test seam allowing callers to construct RadioSession instances with
// a deterministic RNG without exposing Qt RNG types in app headers.
struct RadioSessionFactory {
    std::function<std::unique_ptr<RadioSession>(
        QVector<TrackScorer::Candidate>, QHash<QString, TrackScorer::Affinity>, QHash<QString, double>,
        TrackScorer::Candidate, int, qint64, TrackScorer::Weights, QHash<qint64, QVector<float>>,
        TrackScorer::RadioSessionDecay)> makeSeeded;
    std::function<std::shared_ptr<RadioSession>(
        QVector<TrackScorer::Candidate>, QHash<QString, TrackScorer::Affinity>, QHash<QString, double>,
        int, qint64, TrackScorer::Weights, QHash<qint64, QVector<float>>,
        TrackScorer::RadioSessionDecay)> makeAnchorless;
};

// A mix or taste-seed (pool) start, fully decided by the runtime thread before the
// preparation runs; the preparation draws the opening picks too.
struct PoolRadioRequest {
    QString mode;
    std::optional<TasteProfile> taste;
    QString tasteName;
    int batchSize = 15;
    int exploration = 30;
    TrackScorer::Weights weights;
    TrackScorer::RadioSessionDecay sessionDecay;
    qint64 nowSecs = 0;
    RadioSessionFactory sessionFactory;
};

// An empty `session` means the request cannot start: the filtered pool, the
// taste seed or the opening picks came out empty.
struct PoolRadioStart {
    std::shared_ptr<RadioSession> session;
    QVector<Track> picks;
    QHash<qint64, QStringList> groupPeers;
};

PoolRadioStart preparePoolRadio(const RadioSources &sources, const PoolRadioRequest &request);

// Inputs of an artist-seeded session. An empty `representative` means the
// artist has left the library.
struct ArtistRadioInputs {
    Track representative;
    TrackScorer::Candidate seedCandidate;
    QVector<TrackScorer::Candidate> pool;
    QHash<QString, double> genreIdf;
    QHash<QString, TrackScorer::Affinity> affinities;
    QHash<qint64, QVector<float>> embeddings;
    QHash<qint64, QStringList> groupPeers;
};

ArtistRadioInputs prepareArtistRadio(const RadioSources &sources, const QString &artistName);

// Inputs of the ambient Radio shuffle session, drawn around `seed`: the
// current track when it is in the library, otherwise empty.
struct ShuffleRadioInputs {
    Track seed;
    QVector<TrackScorer::Candidate> pool;
    QHash<QString, double> genreIdf;
    QHash<QString, TrackScorer::Affinity> affinities;
    QHash<qint64, QVector<float>> embeddings;
    QHash<qint64, QStringList> groupPeers;
};

ShuffleRadioInputs prepareShuffleRadio(const RadioSources &sources, const QString &currentPath);

// A saved session (the "radio.session.state" document) to resume, with the
// runtime-thread values its rebuild depends on.
struct RestoredRadioRequest {
    muzaiten::native::Json state = muzaiten::native::Json::object();
    QString kind;
    QString anchorMode;
    int exploration = 30;
    qint64 nowSecs = 0;
    TrackScorer::Weights weights;
    TrackScorer::RadioSessionDecay sessionDecay;
    QString currentPath;
};

// The rebuilt session with its constraint state restored. A null `session`
// means the saved state is malformed or stale and is to be cleared;
// `discardReason`, when set, says why.
struct RestoredRadio {
    std::shared_ptr<RadioSession> session;
    QStringList seedPaths;
    QString seedPath;
    QString artistName;
    QString representativePath;
    QStringList artistWitnessPaths;
    QHash<qint64, QStringList> groupPeers;
    QString discardReason;
};

RestoredRadio prepareRestoredRadio(const RadioSources &sources, const RestoredRadioRequest &request);
