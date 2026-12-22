#pragma once

#include "native/SqliteDb.h"

#include <QString>
#include <QVector>

#include <QList>

#include <tuple>

#include <QHash>
#include <QPair>
#include <QSet>
#include <QStringList>

#include <atomic>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/Album.h"
#include "core/Artist.h"
#include "core/MetadataBlob.h"
#include "core/ScanRoot.h"
#include "core/Track.h"
#include "mpd/MpdCatalogue.h"
#include "core/TrackFingerprint.h"
#include "fs/LinkRoot.h"
#include "mpd/MpdTrack.h"
#include "search/SearchRecord.h"

class Database;
#include "native/EventLoop.h"
class SettingsMirror;

// One library track offered to the radio recommender (Stage 1). Deliberately
// lighter than Track: only the fields TrackScorer needs, plus the raw genre and
// rating pieces the caller folds/resolves. `year` is parsed from the date in
// C++; `effectiveRating0To100` mirrors the pending-write rating overlay used by
// the full track loaders; `genresFolded` is every folded genre of the track.
struct RadioCandidateRow {
    QString path;
    QString artistName;
    QString title;
    QString albumArtistName;
    QString albumTitle;
    QString mbRecordingId;
    QString releaseGroupId;
    QStringList genresFolded;
    int year = 0;                   // 0 = unknown
    int effectiveRating0To100 = -1; // -1 = unrated
    bool hasUserRating = false;
};

// Streaming cursor over the search row set: local tracks first, then MPD
// tracks. Each batch is read on the database connection's thread, then folded
// into its norm fields across cores (Search::foldRecordBatch). Lets the search
// worker build the in-memory index incrementally (fzf-from-a-pipe style)
// instead of blocking on a full read of the library before the first query can
// run. Obtain one from Database::beginTrackSearchStream() and pump nextBatch()
// until it returns false.
class TrackSearchCursor final {
public:
    TrackSearchCursor(const TrackSearchCursor &) = delete;
    TrackSearchCursor &operator=(const TrackSearchCursor &) = delete;

    // Pull up to `maxRows` more folded records into `out` (cleared first).
    // Returns false when drained or on error; inspect lastError before publishing
    // the accumulated records as a complete index.
    bool nextBatch(int maxRows, QVector<Search::SearchRecord> &out);
    QString lastError() const { return m_error; }

private:
    friend class Database;
    TrackSearchCursor(const muzaiten::native::SqliteDb &db, QString localSql, QString mpdSql);
    void advancePhase();

    enum class Phase { Local, Mpd, Done };
    const muzaiten::native::SqliteDb *m_db = nullptr;
    std::optional<muzaiten::native::SqliteStmt> m_stmt;
    QString   m_localSql;
    QString   m_mpdSql;
    Phase     m_phase = Phase::Local;
    bool      m_execed = false;
    QString m_error;
    // Intern pool for the high-repetition fields, shared across both phases so
    // dedup spans the whole library.
    QHash<QString, QString> m_pool;
};

class Database final {
public:
    using TrackMatchRow = std::tuple<QString, QString, QString, QString>;

    enum class TrackFlag {
        NeverRadio,
        NoLearn,
    };

    struct TrackRatingSnapshot {
        bool found = false;
        bool hasUserRating = false;
        int userRating0To100 = -1;
        int effectiveRating0To100 = -1;
        QString mbRecordingId;
    };

    struct RadioWeightProfile {
        QString name;
        QString weightsJson;
        QString updatedAt;
    };

    explicit Database(QString connectionName);
    ~Database();

    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;

    bool open(const QString &path);
    // Read-only connections use the current schema or a compatible projection
    // of the existing library. Only the writer migrates the on-disk schema.
    bool openReadOnly(const QString &path);
    bool migrate();
    QString lastError() const;
    void releaseCacheMemory();
    void shrinkCacheMemory();
    void restoreCacheMemory();

    bool beginTransaction();
    // Takes the write lock with the transaction's first statement. A writer
    // sharing the file with another connection uses it: a deferred transaction
    // that reads first fails instead of waiting when the other connection
    // commits between its read and its first write.
    bool beginImmediateTransaction();
    bool commitTransaction();
    bool rollbackTransaction();
    // One PASSIVE checkpoint on this connection: copies what no reader still
    // needs from the WAL into the database and never waits for a lock. While
    // another connection is checkpointing, SQLite reports no counts; then
    // logFrames counts every frame the WAL file holds and none of them as
    // checkpointed.
    struct WalCheckpoint {
        bool ok = false;
        bool busy = false;
        qint64 logFrames = 0;           // frames in the WAL
        qint64 checkpointedFrames = 0;  // of those, already in the database
        qint64 frameBytes = 0;          // bytes per frame on disk
    };
    WalCheckpoint checkpointWalPassive();
    // Appends one WAL frame (SqlUtil::writeWalFrame), so a fresh or restarted
    // WAL has its header synced here instead of in the next write.
    bool writeWalFrame();
    // Turns off this connection's automatic checkpoints, for a connection whose
    // WAL a WalCheckpointer checkpoints from its own thread.
    bool disableAutoCheckpoint();
    // Brackets a scan/ingest run so upsertTrack can memoize artist/album ids
    // (append-only during a scan) instead of re-querying them per track. The
    // caches are cleared on begin and end; outside a session no caching happens.
    void beginScanSession();
    void endScanSession();
    bool upsertTrack(const Track &track);
    // Fast first pass: insert path-derived placeholder rows (metadata_scanned=0)
    // for newly-enumerated files, without touching artists/albums. ON CONFLICT DO
    // NOTHING so it never clobbers an already-scanned row or resets its flag.
    // One immediate transaction; a failure rolls it back.
    bool insertEnumeratedPlaceholders(const QVector<Track> &tracks);
    // Inserts placeholder rows within the caller's active transaction.
    bool insertEnumeratedPlaceholdersInTransaction(const QVector<Track> &tracks);
    // path -> {file_mtime, file_size, metadata_scanned} for tracks under
    // rootPrefix, for the incremental-rescan diff. Empty rootPrefix returns all
    // tracks. metadata_scanned lets the diff re-queue enumerated-only placeholders.
    // A failed read is an error, never an empty or partial map: the scanner
    // treats paths absent from the map as new files.
    std::expected<QHash<QString, TrackFingerprint>, QString> trackFingerprints(const QString &rootPrefix = {}) const;
    // Paths of enumerated-only placeholder rows (metadata_scanned=0) awaiting a tag
    // read, optionally scoped to one directory and/or capped, for the lazy fill.
    QStringList enumeratedOnlyPaths(const QString &parentDir = {}, int limit = 0) const;
    // Count of the pending metadata-fill backlog (metadata_scanned=0), one indexed
    // COUNT — for progress display and "queued for fill" messages.
    int enumeratedOnlyCount() const;
    // When true, the artist/album/track browse also includes path-guessed
    // placeholders (metadata_scanned=0 with a guessed album_artist_name); off keeps
    // the browse real-data only. Drives the "show guessed metadata" setting.
    void setGuessedPlaceholdersVisible(bool visible) { m_showGuessedPlaceholders = visible; }
    // Flags the given track paths as missing (file no longer present).
    int markTracksMissing(const QStringList &paths);
    // Returns the exact paths whose flag changed, or nullopt on rollback.
    std::optional<QStringList> setTracksMissing(const QStringList &paths, bool missing);
    QStringList missingTrackPaths() const;
    int removeMissingTracks();
    // Deletes only the given paths that are still marked missing inside a
    // transaction, returning the exact removed paths or nullopt on error.
    std::optional<QStringList> removeMissingTracks(const QStringList &paths);
    int missingTrackCount() const;
    MetadataBlob::FullMetadata fullMetadata(const QString &path) const;
    TrackRatingSnapshot trackRatingSnapshot(const QString &trackPath) const;
    bool setUserTrackRating(const QString &trackPath, int rating0To100);
    bool clearUserTrackRating(const QString &trackPath);
    bool setTrackFlag(const QString &trackPath, TrackFlag flag, bool on);
    bool trackFlag(const QString &trackPath, TrackFlag flag) const;
    QSet<QString> flaggedPaths(TrackFlag flag) const;
    bool setPendingTrackRatingWrite(const QString &trackPath, int rating0To100, const QString &status, const QString &lastError = {});
    bool clearPendingTrackRatingWrite(const QString &trackPath, int expectedRating = -1);
    bool recordRatingWriteFailure(const QString &trackPath, int expectedRating,
                                 const QString &status, const QString &error);
    QVector<Track> tracksWithUserRatings() const;
    QVector<Track> tracksWithPendingRatingWrites() const;
    bool updateScannedTrackRating(const QString &trackPath, int rating0To100, Rating::Source source, qint64 fileSize, qint64 fileMtime);
    bool setUserAlbumRating(const QString &albumArtistName, const QString &albumTitle, int rating0To100);
    bool clearUserAlbumRating(const QString &albumArtistName, const QString &albumTitle);
    // Display-form genres for a library track (see track_genres, Schema v10),
    // ordered by genre_folded; empty when the track is unknown or has no
    // genre tag.
    QStringList genresForTrack(const QString &path) const;
    // Folded-genre -> distinct-track count across the whole library (the
    // radio engine's IDF denominator per genre). The vocabulary is small
    // (~400 entries) so this is cheap to call once and cache per session.
    // `taggedTrackTotal`, if non-null, receives the count of distinct tracks
    // carrying at least one genre (the IDF numerator base).
    QHash<QString, int> genreTrackCounts(int *taggedTrackTotal = nullptr) const;
    // Folded-genre -> distinct-track count for one album artist. Ordered
    // deterministically by descending count, then folded genre, for artist
    // radio seed aggregation.
    QVector<QPair<QString, int>> genreCountsForArtist(const QString &albumArtist) const;
    // Deterministic display samples for human genre curation reports.
    QStringList sampleArtistsForGenre(const QString &folded, int limit = 3) const;
    QHash<QString, QString> genreAliases() const;
    bool setGenreAlias(const QString &alias, const QString &canonical);
    bool removeGenreAlias(const QString &alias);
    QSet<QString> ignoredRadioGenres() const;
    bool setRadioGenreIgnored(const QString &genreFolded, bool ignored);
    QVector<RadioWeightProfile> radioWeightProfiles() const;
    QString radioWeightProfile(const QString &name) const;
    bool saveRadioWeightProfile(const QString &name, const QString &weightsJson);
    bool removeRadioWeightProfile(const QString &name);
    QString contentGroupPin(qint64 groupId) const;
    QHash<qint64, QString> contentGroupPins() const;
    bool setContentGroupPin(qint64 groupId, const QString &path);
    bool removeContentGroupPin(qint64 groupId);
    std::shared_ptr<SettingsMirror> settingsMirror() const { return m_settingsMirror; }
    QString setting(const QString &key, const QString &fallback = {}) const;
    QStringList settingKeys(const QString &prefix) const;
    bool setSetting(const QString &key, const QString &value);
    void persistSetting(const QString &key, const QString &value,
                        muzaiten::native::AliveToken guard = {},
                        std::function<void(bool, QString)> done = {});
    bool removeSetting(const QString &key);
    std::vector<std::string> effectiveExcludedDirectories() const;
    QVector<LinkRoot> linkRoots() const;
    bool saveLinkRoot(const LinkRoot &linkRoot);
    bool removeLinkRoot(int id);
    QVector<ScanRoot> scanRoots() const;
    QVector<ScanRoot> enabledScanRoots() const;
    QVector<ScanRoot> enabledLibraryRoots() const;
    bool saveScanRoot(const ScanRoot &root);
    bool removeScanRoot(int id);
    bool setScanRootLastScanned(int id, const QString &lastError = {});
    Track trackForPath(const QString &path) const;
    // Preserves input order and duplicates; absent paths produce empty Tracks.
    QVector<Track> tracksForPaths(const QStringList &paths) const;
    // Lightweight (path, artist_name, title, musicbrainz_recording_id) rows for
    // every non-missing library track, for building the scrobbler-backfill match
    // index without loading full Track objects.
    QList<TrackMatchRow> trackMatchRows() const;
    // Indexed frontier lookup for one song-identity component. Paths come from
    // content-group expansion; MBIDs and fallback keys come from rows already
    // reached. Results are de-duplicated and exclude missing tracks.
    QList<TrackMatchRow> trackMatchRowsForIdentityKeys(const QStringList &paths,
                                                       const QStringList &recordingMbids,
                                                       const QStringList &fallbackKeys) const;
    // Fill the rich scanned columns (audio props, totals, sort names, rating
    // source, track-level MusicBrainz ids) that the lighter loaders omit.
    void enrichTrackForStatus(Track &track) const;
    // Case-insensitive substring search over title/artist/album/filename for
    // external consumers (IPC); the in-app Search view uses the fzf engine.
    QVector<Track> searchTracksLike(const QString &text, int limit = 50) const;
    // Up to `count` random non-missing library tracks for library-wide shuffle,
    // skipping any path in `excludePaths` (typically the current queue).
    QVector<Track> randomTracks(int count, const QSet<QString> &excludePaths = {}) const;
    // Radio candidate generation (Stage 1). Non-missing, metadata-scanned local
    // tracks that share ANY of `foldedGenres` (track_genres join). Each row
    // carries the track's full folded genre set, not just the matched ones.
    QVector<RadioCandidateRow> radioCandidates(const QStringList &foldedGenres, int limit = 2000) const;
    // Random-sample fallback for seeds with no genres to match on (same ORDER BY
    // RANDOM() idiom as randomTracks). Genres are still returned when present.
    QVector<RadioCandidateRow> radioFallbackCandidates(int limit = 2000) const;
    // Targeted radio candidate rows for specific local library paths. Used by
    // semantic neighbor augmentation after the feature store has picked group
    // neighbors and the app has resolved each group to a preferred copy path.
    QVector<RadioCandidateRow> radioCandidatesForPaths(const QStringList &paths) const;
    // Every track radio may pick, in path order: non-missing, metadata-scanned
    // and playable, inside the library-enabled roots when any root exists.
    // False with `error` set when the read fails, so a whole-library
    // aggregate never summarizes a partial set.
    bool libraryRadioRows(QVector<RadioCandidateRow> *rows, QString *error) const;
    QVector<Track> tracksForDirectory(const QString &directory) const;
    QStringList localLibraryDirectories(const QString &parentDirectory = {}) const;
    std::optional<QStringList> localExplorerScope(const QString &directory) const;
    qint64 upsertMediaSource(const QString &kind, const QString &name, const QString &rootHint, const QString &configPath);
    bool clearMpdTracksForSource(qint64 sourceId);
    bool applyMpdImport(const MpdCatalogue::Step &step, const std::atomic_bool &cancelled, bool &more);
    bool upsertMpdTrack(qint64 sourceId, const MpdTrack &track);
    int mpdTrackCount(qint64 sourceId) const;
    qint64 mpdSourceId() const;
    QVector<Artist> mpdAlbumArtists() const;
    QVector<Album> mpdAlbumsForArtist(const QString &albumArtist, const QString &musicDirectory) const;
    QVector<Track> mpdTracksForArtist(const QString &albumArtist, const QString &musicDirectory, const QString &albumTitleFilter = {}) const;
    // Narrow to several albums in a single query (album-sort order). An empty
    // list returns the whole artist; empty entries are ignored.
    QVector<Track> mpdTracksForArtist(const QString &albumArtist, const QString &musicDirectory, const QStringList &albumTitleFilters) const;
    struct AlbumWithPath {
        Album album;
        QString representativePath;
    };

    QVector<Artist> albumArtists() const;
    QVector<Album> albumsForArtist(const QString &albumArtist) const;
    QVector<AlbumWithPath> allAlbumsWithRepresentativePath() const;
    QVector<Track> tracksForArtist(const QString &albumArtist, const QString &albumTitleFilter = {}) const;
    QVector<Track> tracksForArtist(const QString &albumArtist, const QStringList &albumTitleFilters) const;
    QVector<Track> allTracks(const QStringList &albumTitleFilters = {}) const;
    // Lightweight row set for building the search index — all non-missing local
    // tracks, folded (CJK romaji + sort-reading enrichment) for matching.
    QVector<Search::SearchRecord> allTracksForSearch() const;
    // Lightweight row set for MPD-imported tracks.
    QVector<Search::SearchRecord> allMpdTracksForSearch() const;
    // Streaming alternative to the two functions above: returns a cursor that
    // yields the same records (local then MPD) in batches, so the search index
    // can be filled incrementally instead of in one blocking read.
    std::unique_ptr<TrackSearchCursor> beginTrackSearchStream(bool mpdOnly = false) const;

    struct SearchContentState {
        QString databaseId;
        QString databasePath;
        qint64 revision = -1;
        QString revisionToken;
    };
    SearchContentState searchContentState(bool mpdOnly = false) const;
    void setRejectContentGroupPinWrites(bool reject) { m_rejectContentGroupPinWrites = reject; }
    muzaiten::native::SqliteDb &sqliteDb() { return m_db; }
    const muzaiten::native::SqliteDb &sqliteDb() const { return m_db; }

private:
    struct ExclusionFilterState;
    void registerExclusionSqlFunction();
    bool prepareExclusionFilter() const;
    bool loadSettingsMirror(const QString &path);
    bool ensureSearchRevision();
    bool rebuildTrackGenres(bool clearFirst, QString *error);
    qint64 upsertArtist(const QString &name, const QString &sortName = {});
    qint64 upsertAlbum(const Track &track, qint64 albumArtistId);
    bool updateTrackSongIdentityKey(qint64 trackId, const QString &artist, const QString &title);
    bool updateTrackSongIdentityKey(muzaiten::native::SqliteStmt &prepared, qint64 trackId, const QString &artist, const QString &title);

    QString m_connectionName;
    mutable muzaiten::native::SqliteDb m_db;
    mutable QString m_lastError;
    std::shared_ptr<SettingsMirror> m_settingsMirror;

    // Per-scan-session id memoization (see beginScanSession). Only consulted
    // while m_scanSession is true; artists/albums are append-only during a scan
    // so a resolved id stays valid until the session ends.
    bool m_scanSession = false;
    QHash<QString, qint64> m_artistIdCache;
    QHash<QString, qint64> m_albumIdCache;
    bool m_showGuessedPlaceholders = false;
    bool m_rejectContentGroupPinWrites = false;
    bool m_exclusionFuncRegistered = false;
    mutable std::unique_ptr<ExclusionFilterState> m_exclusionState;
};
