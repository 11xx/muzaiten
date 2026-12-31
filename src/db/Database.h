#pragma once

#include "core/Album.h"
#include "core/Artist.h"
#include "core/MetadataBlob.h"
#include "core/MusicSort.h"
#include "core/ScanRoot.h"
#include "core/Track.h"
#include "core/TrackFingerprint.h"
#include "fs/LinkRoot.h"
#include "mpd/MpdCatalogue.h"
#include "mpd/MpdTrack.h"
#include "native/EventLoop.h"
#include "native/SqliteDb.h"
#include "search/SearchRecord.h"

#include <atomic>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

class Database;
class SettingsMirror;

// One library track offered to the radio recommender (Stage 1). Deliberately
// lighter than Track: only the fields TrackScorer needs, plus the raw genre and
// rating pieces the caller folds/resolves. `year` is parsed from the date in
// C++; `effectiveRating0To100` mirrors the pending-write rating overlay used by
// the full track loaders; `genresFolded` is every folded genre of the track.
struct RadioCandidateRow {
    std::string path;
    std::string artistName;
    std::string title;
    std::string albumArtistName;
    std::string albumTitle;
    std::string mbRecordingId;
    std::string releaseGroupId;
    std::vector<std::string> genresFolded;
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
    bool nextBatch(int maxRows, std::vector<Search::SearchRecord> &out);
    std::string lastError() const { return m_error; }

private:
    friend class Database;
    TrackSearchCursor(const muzaiten::native::SqliteDb &db, std::string localSql, std::string mpdSql);
    void advancePhase();

    enum class Phase { Local, Mpd, Done };
    const muzaiten::native::SqliteDb *m_db = nullptr;
    std::optional<muzaiten::native::SqliteStmt> m_stmt;
    std::string m_localSql;
    std::string m_mpdSql;
    Phase       m_phase = Phase::Local;
    bool        m_execed = false;
    std::string m_error;
    std::unordered_map<std::string, std::string> m_pool;
};

class Database final {
public:
    using TrackMatchRow = std::tuple<std::string, std::string, std::string, std::string>;

    enum class TrackFlag {
        NeverRadio,
        NoLearn,
    };

    struct TrackRatingSnapshot {
        bool found = false;
        bool hasUserRating = false;
        int userRating0To100 = -1;
        int effectiveRating0To100 = -1;
        std::string mbRecordingId;
    };

    struct RadioWeightProfile {
        std::string name;
        std::string weightsJson;
        std::string updatedAt;
    };

    explicit Database(std::string connectionName);
    ~Database();

    Database(const Database &) = delete;
    Database &operator=(const Database &) = delete;

    bool open(const std::string &path, bool ensureWalFrame = false);
    // Read-only connections use the current schema or a compatible projection
    // of the existing library. Only the writer migrates the on-disk schema.
    bool openReadOnly(const std::string &path);
    bool migrate();
    std::string lastError() const;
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
        std::int64_t logFrames = 0;           // frames in the WAL
        std::int64_t checkpointedFrames = 0;  // of those, already in the database
        std::int64_t frameBytes = 0;          // bytes per frame on disk
    };
    WalCheckpoint checkpointWalPassive();
    // Appends one WAL frame (SqlUtil::writeWalFrame), so a fresh or restarted
    // WAL has its header synced here instead of in the next write.
    bool writeWalFrame();
    // Ensures at least one WAL frame has been written on this open connection,
    // skipping a redundant frame when open() already committed schema writes.
    bool ensureWalFrame();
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
    bool insertEnumeratedPlaceholders(const std::vector<Track> &tracks);
    // Inserts placeholder rows within the caller's active transaction.
    bool insertEnumeratedPlaceholdersInTransaction(const std::vector<Track> &tracks);
    // path -> {file_mtime, file_size, metadata_scanned} for tracks under
    // rootPrefix, for the incremental-rescan diff. Empty rootPrefix returns all
    // tracks. metadata_scanned lets the diff re-queue enumerated-only placeholders.
    // A failed read is an error, never an empty or partial map: the scanner
    // treats paths absent from the map as new files.
    std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> trackFingerprints(const std::string &rootPrefix = {}) const;
    // Paths of enumerated-only placeholder rows (metadata_scanned=0) awaiting a tag
    // read, optionally scoped to one directory and/or capped, for the lazy fill.
    std::vector<std::string> enumeratedOnlyPaths(const std::string &parentDir = {}, int limit = 0) const;
    // Count of the pending metadata-fill backlog (metadata_scanned=0), one indexed
    // COUNT, for progress display and "queued for fill" messages.
    int enumeratedOnlyCount() const;
    // When true, the artist/album/track browse also includes path-guessed
    // placeholders (metadata_scanned=0 with a guessed album_artist_name); off keeps
    // the browse real-data only. Drives the "show guessed metadata" setting.
    void setGuessedPlaceholdersVisible(bool visible) { m_showGuessedPlaceholders = visible; }
    [[nodiscard]] bool guessedPlaceholdersVisible() const { return m_showGuessedPlaceholders; }
    // Flags the given track paths as missing (file no longer present).
    int markTracksMissing(const std::vector<std::string> &paths);
    // Returns the exact paths whose flag changed, or nullopt on rollback.
    std::optional<std::vector<std::string>> setTracksMissing(const std::vector<std::string> &paths, bool missing);
    std::vector<std::string> missingTrackPaths() const;
    int removeMissingTracks();
    // Deletes only the given paths that are still marked missing inside a
    // transaction, returning the exact removed paths or nullopt on error.
    std::optional<std::vector<std::string>> removeMissingTracks(const std::vector<std::string> &paths);
    int missingTrackCount() const;
    MetadataBlob::FullMetadata fullMetadata(const std::string &path) const;
    TrackRatingSnapshot trackRatingSnapshot(const std::string &trackPath) const;
    bool setUserTrackRating(const std::string &trackPath, int rating0To100);
    bool clearUserTrackRating(const std::string &trackPath);
    bool setTrackFlag(const std::string &trackPath, TrackFlag flag, bool on);
    bool trackFlag(const std::string &trackPath, TrackFlag flag) const;
    std::unordered_set<std::string> flaggedPaths(TrackFlag flag) const;
    bool setPendingTrackRatingWrite(const std::string &trackPath, int rating0To100, const std::string &status, const std::string &lastError = {});
    bool clearPendingTrackRatingWrite(const std::string &trackPath, int expectedRating = -1);
    bool recordRatingWriteFailure(const std::string &trackPath, int expectedRating,
                                  const std::string &status, const std::string &error);
    std::vector<Track> tracksWithUserRatings() const;
    std::vector<Track> tracksWithPendingRatingWrites() const;
    bool updateScannedTrackRating(const std::string &trackPath, int rating0To100, Rating::Source source, std::int64_t fileSize, std::int64_t fileMtime);
    bool setUserAlbumRating(const std::string &albumArtistName, const std::string &albumTitle, int rating0To100);
    bool clearUserAlbumRating(const std::string &albumArtistName, const std::string &albumTitle);
    // Display-form genres for a library track (see track_genres, Schema v10),
    // ordered by genre_folded; empty when the track is unknown or has no
    // genre tag.
    std::vector<std::string> genresForTrack(const std::string &path) const;
    // Folded-genre -> distinct-track count across the whole library (the
    // radio engine's IDF denominator per genre). The vocabulary is small
    // (~400 entries) so this is cheap to call once and cache per session.
    // `taggedTrackTotal`, if non-null, receives the count of distinct tracks
    // carrying at least one genre (the IDF numerator base).
    std::unordered_map<std::string, int> genreTrackCounts(int *taggedTrackTotal = nullptr) const;
    // Folded-genre -> distinct-track count for one album artist. Ordered
    // deterministically by descending count, then folded genre, for artist
    // radio seed aggregation.
    std::vector<std::pair<std::string, int>> genreCountsForArtist(const std::string &albumArtist) const;
    // Deterministic display samples for human genre curation reports.
    std::vector<std::string> sampleArtistsForGenre(const std::string &folded, int limit = 3) const;
    std::unordered_map<std::string, std::string> genreAliases() const;
    bool setGenreAlias(const std::string &alias, const std::string &canonical);
    bool removeGenreAlias(const std::string &alias);
    std::unordered_set<std::string> ignoredRadioGenres() const;
    bool setRadioGenreIgnored(const std::string &genreFolded, bool ignored);
    std::vector<RadioWeightProfile> radioWeightProfiles() const;
    std::string radioWeightProfile(const std::string &name) const;
    bool saveRadioWeightProfile(const std::string &name, const std::string &weightsJson);
    bool removeRadioWeightProfile(const std::string &name);
    std::string contentGroupPin(std::int64_t groupId) const;
    std::unordered_map<std::int64_t, std::string> contentGroupPins() const;
    bool setContentGroupPin(std::int64_t groupId, const std::string &path);
    bool removeContentGroupPin(std::int64_t groupId);
    std::shared_ptr<SettingsMirror> settingsMirror() const { return m_settingsMirror; }
    std::string setting(const std::string &key, const std::string &fallback = {}) const;
    std::vector<std::string> settingKeys(const std::string &prefix) const;
    bool setSetting(const std::string &key, const std::string &value);
    void persistSetting(const std::string &key, const std::string &value,
                        muzaiten::native::AliveToken guard = {},
                        std::function<void(bool, std::string)> done = {});
    bool removeSetting(const std::string &key);
    std::vector<std::string> effectiveExcludedDirectories() const;
    std::vector<LinkRoot> linkRoots() const;
    bool saveLinkRoot(const LinkRoot &linkRoot);
    bool removeLinkRoot(int id);
    std::vector<ScanRoot> scanRoots() const;
    std::vector<ScanRoot> enabledScanRoots() const;
    std::vector<ScanRoot> enabledLibraryRoots() const;
    bool saveScanRoot(const ScanRoot &root);
    bool removeScanRoot(int id);
    bool setScanRootLastScanned(int id, const std::string &lastError = {});
    Track trackForPath(const std::string &path) const;
    // Preserves input order and duplicates; absent paths produce empty Tracks.
    std::vector<Track> tracksForPaths(const std::vector<std::string> &paths) const;
    // Lightweight (path, artist_name, title, musicbrainz_recording_id) rows for
    // every non-missing library track, for building the scrobbler-backfill match
    // index without loading full Track objects.
    std::vector<TrackMatchRow> trackMatchRows() const;
    // Indexed frontier lookup for one song-identity component. Paths come from
    // content-group expansion; MBIDs and fallback keys come from rows already
    // reached. Results are de-duplicated and exclude missing tracks.
    std::vector<TrackMatchRow> trackMatchRowsForIdentityKeys(const std::vector<std::string> &paths,
                                                             const std::vector<std::string> &recordingMbids,
                                                             const std::vector<std::string> &fallbackKeys) const;
    // Fill the rich scanned columns (audio props, totals, sort names, rating
    // source, track-level MusicBrainz ids) that the lighter loaders omit.
    void enrichTrackForStatus(Track &track) const;
    // Case-insensitive substring search over title/artist/album/filename for
    // external consumers (IPC); the in-app Search view uses the fzf engine.
    std::vector<Track> searchTracksLike(const std::string &text, int limit = 50) const;
    // Up to `count` random non-missing library tracks for library-wide shuffle,
    // skipping any path in `excludePaths` (typically the current queue).
    std::vector<Track> randomTracks(int count, const std::unordered_set<std::string> &excludePaths = {}) const;
    // Radio candidate generation (Stage 1). Non-missing, metadata-scanned local
    // tracks that share ANY of `foldedGenres` (track_genres join). Each row
    // carries the track's full folded genre set, not just the matched ones.
    std::vector<RadioCandidateRow> radioCandidates(const std::vector<std::string> &foldedGenres, int limit = 2000) const;
    // Random-sample fallback for seeds with no genres to match on (same ORDER BY
    // RANDOM() idiom as randomTracks). Genres are still returned when present.
    std::vector<RadioCandidateRow> radioFallbackCandidates(int limit = 2000) const;
    // Targeted radio candidate rows for specific local library paths. Used by
    // semantic neighbor augmentation after the feature store has picked group
    // neighbors and the app has resolved each group to a preferred copy path.
    std::vector<RadioCandidateRow> radioCandidatesForPaths(const std::vector<std::string> &paths) const;
    // Every track radio may pick, in path order: non-missing, metadata-scanned
    // and playable, inside the library-enabled roots when any root exists.
    // False with `error` set when the read fails, so a whole-library
    // aggregate never summarizes a partial set.
    bool libraryRadioRows(std::vector<RadioCandidateRow> *rows, std::string *error) const;
    std::vector<Track> tracksForDirectory(const std::string &directory) const;
    // Visits the path of every visible track beneath a directory, at any depth and
    // in path order. False when the read fails or more than maxFiles rows match.
    bool visitDirectoryTree(const std::string &directory, std::size_t maxFiles,
                            const std::function<void(const std::string &path)> &visit) const;
    std::vector<std::string> localLibraryDirectories(const std::string &parentDirectory = {}) const;
    std::optional<std::vector<std::string>> localExplorerScope(const std::string &directory) const;
    std::int64_t upsertMediaSource(const std::string &kind, const std::string &name, const std::string &rootHint, const std::string &configPath);
    bool clearMpdTracksForSource(std::int64_t sourceId);
    bool applyMpdImport(const MpdCatalogue::Step &step, const std::atomic_bool &cancelled, bool &more);
    bool upsertMpdTrack(std::int64_t sourceId, const MpdTrack &track);
    int mpdTrackCount(std::int64_t sourceId) const;
    std::int64_t mpdSourceId() const;
    std::vector<Artist> mpdAlbumArtists() const;
    std::vector<Album> mpdAlbumsForArtist(const std::string &albumArtist, const std::string &musicDirectory) const;
    std::vector<Track> mpdTracksForArtist(const std::string &albumArtist, const std::string &musicDirectory, const std::string &albumTitleFilter = {}) const;
    // Narrow to several albums in a single query (album-sort order). An empty
    // list returns the whole artist; empty entries are ignored.
    std::vector<Track> mpdTracksForArtist(const std::string &albumArtist, const std::string &musicDirectory, const std::vector<std::string> &albumTitleFilters) const;
    struct AlbumWithPath {
        Album album;
        std::string representativePath;
    };

    std::vector<Artist> albumArtists() const;
    std::vector<Album> albumsForArtist(const std::string &albumArtist) const;
    std::vector<AlbumWithPath> allAlbumsWithRepresentativePath() const;
    std::vector<Track> tracksForArtist(const std::string &albumArtist, const std::string &albumTitleFilter = {}) const;
    std::vector<Track> tracksForArtist(const std::string &albumArtist, const std::vector<std::string> &albumTitleFilters) const;
    std::vector<Track> allTracks(const std::vector<std::string> &albumTitleFilters = {}) const;
    // The tracks of allTracks(), or of tracksForArtist() when an album artist
    // is given, in the same order. A row holds only what sorting and filtering
    // need, and its id reads the whole track back through tracksForIds().
    // Returns false when the read failed or the visitor stopped it.
    bool visitTrackKeys(const std::string &albumArtist, const std::vector<std::string> &albumTitleFilters,
                        const std::function<bool(std::int64_t id, MusicSort::TrackKeys keys)> &visit) const;
    // Preserves input order. Rows that no longer exist are left out.
    std::vector<Track> tracksForIds(const std::vector<std::int64_t> &ids) const;
    // Lightweight row set for building the search index: all non-missing local
    // tracks, folded (CJK romaji + sort-reading enrichment) for matching.
    std::vector<Search::SearchRecord> allTracksForSearch() const;
    // Lightweight row set for MPD-imported tracks.
    std::vector<Search::SearchRecord> allMpdTracksForSearch() const;
    // Streaming alternative to the two functions above: returns a cursor that
    // yields the same records (local then MPD) in batches, so the search index
    // can be filled incrementally instead of in one blocking read.
    std::unique_ptr<TrackSearchCursor> beginTrackSearchStream(bool mpdOnly = false) const;

    struct SearchContentState {
        std::string databaseId;
        std::string databasePath;
        std::int64_t revision = -1;
        std::string revisionToken;
    };
    SearchContentState searchContentState(bool mpdOnly = false) const;
    void setRejectContentGroupPinWrites(bool reject) { m_rejectContentGroupPinWrites = reject; }
    muzaiten::native::SqliteDb &sqliteDb() { return m_db; }
    const muzaiten::native::SqliteDb &sqliteDb() const { return m_db; }

private:
    struct ExclusionFilterState;
    void registerExclusionSqlFunction();
    bool prepareExclusionFilter() const;
    bool loadSettingsMirror(const std::string &path);
    bool ensureSearchRevision();
    bool rebuildTrackGenres(bool clearFirst, std::string *error);
    std::int64_t upsertArtist(const std::string &name, const std::string &sortName = {});
    std::int64_t upsertAlbum(const Track &track, std::int64_t albumArtistId);
    bool updateTrackSongIdentityKey(std::int64_t trackId, const std::string &artist, const std::string &title);
    bool updateTrackSongIdentityKey(muzaiten::native::SqliteStmt &prepared, std::int64_t trackId, const std::string &artist, const std::string &title);

    std::string m_connectionName;
    mutable muzaiten::native::SqliteDb m_db;
    mutable std::string m_lastError;
    std::shared_ptr<SettingsMirror> m_settingsMirror;

    // Per-scan-session id memoization (see beginScanSession). Only consulted
    // while m_scanSession is true; artists/albums are append-only during a scan
    // so a resolved id stays valid until the session ends.
    bool m_scanSession = false;
    std::unordered_map<std::string, std::int64_t> m_artistIdCache;
    std::unordered_map<std::string, std::int64_t> m_albumIdCache;
    bool m_showGuessedPlaceholders = false;
    bool m_rejectContentGroupPinWrites = false;
    bool m_exclusionFuncRegistered = false;
    bool m_walFrameWrittenOnOpen = false;
    bool m_hasMissingPathIndexOnOpen = false;
    mutable std::unique_ptr<ExclusionFilterState> m_exclusionState;
};
