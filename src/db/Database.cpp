#include "db/Database.h"
#include "app/StorePathChecks.h"
#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "core/ThreadGuard.h"
#include "db/LegacyRating.h"
#include "db/Schema.h"
#include "db/SettingsMirror.h"
#include "db/SqlUtil.h"
#include "mpd/MpdCatalogueSql.h"
#include "native/Fs.h"
#include "native/ScopeGuard.h"
#include "native/Utf8.h"
#include "scanner/DirectoryExclusion.h"
#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

#include <sqlite3.h>

#include <algorithm>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using muzaiten::native::SqliteDb;
using muzaiten::native::SqliteOpenOptions;
using muzaiten::native::SqliteStmt;

constexpr int kInteractiveCacheKiB = 16384;
constexpr int kReadOnlyCacheKiB = 4096;
constexpr int kIdleCacheKiB = 2000;
constexpr int kTrackSongIdentityKeyVersion = 1;

// These spellings are persisted in the DB column. See ratingSourceName() in
// mpris/MprisService.cpp for the separately persisted status-JSON spellings;
// they must not be unified.
std::string sourceName(Rating::Source source)
{
    switch (source) {
    case Rating::Source::None:
        return "none";
    case Rating::Source::MusicBeeCompatible:
        return "musicbee-compatible";
    case Rating::Source::VorbisRating:
        return "vorbis-rating";
    case Rating::Source::Id3Popularimeter:
        return "id3-popm";
    case Rating::Source::Mp4Rate:
        return "mp4-rate";
    case Rating::Source::Unknown:
        return "unknown";
    }
    return "unknown";
}

Rating::Source sourceFromName(std::string_view name)
{
    if (name == "musicbee-compatible") {
        return Rating::Source::MusicBeeCompatible;
    }
    if (name == "vorbis-rating") {
        return Rating::Source::VorbisRating;
    }
    if (name == "id3-popm") {
        return Rating::Source::Id3Popularimeter;
    }
    if (name == "mp4-rate") {
        return Rating::Source::Mp4Rate;
    }
    if (name == "unknown") {
        return Rating::Source::Unknown;
    }
    return Rating::Source::None;
}

bool execSql(SqliteDb &db, std::string_view sql, std::string *error)
{
    return SqlUtil::exec(db, sql, error);
}

bool execSql(SqliteDb &db, const char *sql, std::string *error)
{
    return SqlUtil::exec(db, sql, error);
}

void bindArg(SqliteStmt &stmt, int index, std::string_view value)
{
    SqlUtil::bindText(stmt, index, value);
}

void bindArg(SqliteStmt &stmt, int index, int value)
{
    stmt.bind(index, value);
}

void bindArg(SqliteStmt &stmt, int index, std::int64_t value)
{
    stmt.bind(index, value);
}

std::string trackFlagColumn(Database::TrackFlag flag)
{
    switch (flag) {
    case Database::TrackFlag::NeverRadio:
        return "never_radio";
    case Database::TrackFlag::NoLearn:
        return "no_learn";
    }
    return {};
}

std::string normalizeCleanPath(const std::filesystem::path &path)
{
    std::string normalized = path.lexically_normal().string();
    while (normalized.size() > 2 && normalized.ends_with("/.")) {
        normalized.resize(normalized.size() - 2);
    }
    if (normalized == "/.") {
        normalized = "/";
    }
    while (normalized.size() > 1 && normalized.ends_with('/')) {
        normalized.pop_back();
    }
    return normalized;
}

std::string cleanPathString(const std::string &path)
{
    if (path.empty()) {
        return {};
    }
    return normalizeCleanPath(std::filesystem::path(path));
}

std::string absoluteParentDir(const std::string &path)
{
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    const std::filesystem::path abs = std::filesystem::absolute(fsPath, ec);
    const std::filesystem::path parent = (ec ? fsPath : abs).parent_path();
    return normalizeCleanPath(parent);
}

std::string cleanRootPath(const std::string &path)
{
    if (path.empty()) {
        return {};
    }
    std::error_code ec;
    const std::filesystem::path fsPath(path);
    const std::filesystem::path abs = std::filesystem::absolute(fsPath, ec);
    return normalizeCleanPath(ec ? fsPath : abs);
}

// True when path lies below directory, at any depth. "/" holds every absolute path.
bool isBelowDirectory(std::string_view path, std::string_view directory)
{
    if (directory == "/") return path.size() > 1 && path.front() == '/';
    return path.size() > directory.size() && path.starts_with(directory) && path[directory.size()] == '/';
}

bool hasScanRoots(const SqliteDb &database)
{
    auto stmt = SqlUtil::prepare(database, "SELECT 1 FROM scan_roots LIMIT 1;");
    return stmt && SqlUtil::step(*stmt);
}

std::string sqlQuote(std::string_view value)
{
    std::string out;
    out.reserve(value.size() + 2);
    out.push_back('\'');
    for (const char ch : value) {
        if (ch == '\'') out.push_back('\'');
        out.push_back(ch);
    }
    out.push_back('\'');
    return out;
}

// A track the scanner admitted but nothing can actually play: it could not be
// opened, or it exposes no audio characteristics at all. It stays in the
// library, visible with its reason, because it exists on disk and hiding it
// would hide the problem. What it must not do is get picked automatically.
//
// Deliberately not a duration test. TagLib reports no length for a valid FLAC
// stream in an Ogg container, so excluding zero-duration rows would hide real
// music.
std::string playablePredicate(std::string_view alias)
{
    return "COALESCE(" + std::string(alias) + ".scan_error, '') = ''";
}

// Predicate restricting tracks to the enabled library roots. The roots are
// resolved once by the caller and inlined as an explicit OR chain, instead of a
// correlated EXISTS subquery that re-scanned scan_roots for every track row.
// Empty roots -> "0" (no track matches), matching the EXISTS semantics when
// scan_roots exist but none are library-enabled.
//
// Binary path order puts every descendant of a root between its slash prefix
// and the same prefix ending in the next ASCII character, so letter case is
// kept apart and % and _ are plain characters. The unary plus leaves the choice
// of index to the query's own conditions: a root usually holds most tracks.
std::string enabledLibraryRootPredicate(std::string_view trackAlias, const std::vector<ScanRoot> &roots)
{
    if (roots.empty()) {
        return "0";
    }
    const std::string column = "+" + std::string(trackAlias) + ".path";
    std::string out = "(";
    for (std::size_t i = 0; i < roots.size(); ++i) {
        if (i > 0) out += " OR ";
        std::string first = roots[i].path;
        if (!first.ends_with('/')) first.push_back('/');
        std::string end = first;
        end.back() = '0';
        out += column + " = " + sqlQuote(roots[i].path)
            + " OR (" + column + " >= " + sqlQuote(first) + " AND " + column + " < " + sqlQuote(end) + ")";
    }
    out += ")";
    return out;
}

// Browse-visibility predicate: fully-scanned rows always, plus path-guessed
// placeholders (metadata_scanned=0 with a guessed album_artist_name) when the
// "show guessed metadata" setting is on. Blank placeholders (NULL artist) and the
// off state both reduce to the plain metadata_scanned=1 check.
//
// Nearly every row is scanned and present, but SQLite has no statistics here
// and would rate the indexes on those flags as highly as one on an artist, a
// folder or a path. A unary plus keeps a flag out of that choice. Queries that
// narrow the library down write +t.missing for the same reason.
std::string visibleTrackPredicate(std::string_view alias, bool showGuessed)
{
    if (showGuessed) {
        return "(+" + std::string(alias) + ".metadata_scanned = 1 OR " + std::string(alias) + ".album_artist_name IS NOT NULL)";
    }
    return "+" + std::string(alias) + ".metadata_scanned = 1";
}

std::vector<std::string> radioGenreLookupTerms(
    const std::vector<std::string> &foldedGenres,
    const std::unordered_map<std::string, std::string> &aliases,
    const std::unordered_set<std::string> &ignored)
{
    std::vector<std::string> terms;
    std::unordered_set<std::string> seen;
    for (const std::string &genre : foldedGenres) {
        const std::string canonical = GenreTags::canonical(genre, aliases);
        if (ignored.contains(canonical)) {
            continue;
        }
        if (!canonical.empty() && seen.insert(canonical).second) {
            terms.push_back(canonical);
        }
        for (const auto &[alias, target] : aliases) {
            if (target == canonical && seen.insert(alias).second) {
                terms.push_back(alias);
            }
        }
    }
    return terms;
}

// Canonical column list + FROM/JOINs shared by every Track reader below. All of
// them select these columns in this exact order and decode each row through
// readTrackRow(), so the pending-rating overlay (the utr/p LEFT JOINs and the
// effective-rating resolution) stays in lockstep across queries.
constexpr char kTrackSelectColumns[] =
    "t.path, t.parent_dir, t.filename, t.title, t.artist_name, t.album_artist_name, t.album_title, "
    "t.track_number, t.disc_number, t.duration_ms, t.rating_0_100, utr.rating_0_100, t.date, "
    "t.original_date, t.file_size, t.file_mtime, p.status, t.missing, "
    "t.codec, t.sample_rate_hz, t.bitrate_kbps, t.bit_depth, t.channels";
constexpr int kTrackSelectColumnCount = 23;

constexpr char kTrackSelectFrom[] =
    "FROM tracks t "
    "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
    "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path ";

constexpr char kRatingOverlayStatusesSql[] = "'pending', 'failed', 'blocked_no_writable_path'";

std::string effectiveRatingSql(std::string_view scannedColumn,
                               std::string_view userColumn,
                               std::string_view statusColumn)
{
    return "CASE WHEN " + std::string(statusColumn) + " IN (" + std::string(kRatingOverlayStatusesSql)
        + ") AND " + std::string(userColumn) + " IS NOT NULL THEN " + std::string(userColumn)
        + " ELSE COALESCE(" + std::string(scannedColumn) + ", " + std::string(userColumn) + ") END";
}

// "SELECT <cols> <from/joins> " prefix; callers append their WHERE/ORDER/LIMIT.
std::string trackSelectPrefix()
{
    return std::string("SELECT ") + kTrackSelectColumns + ' ' + kTrackSelectFrom;
}

// Decode one row produced by trackSelectPrefix() into a Track. Resolves the
// effective rating from the pending-write status: a queued/failed/blocked DB write
// shadows the on-disk rating with the user's latest value until the writer drains;
// otherwise the on-disk rating wins, falling back to the user rating only when no
// DB rating is set.
Track readTrackRow(const SqliteStmt &stmt)
{
    Track track;
    track.path            = SqlUtil::columnString(stmt, 0);
    track.parentDir       = SqlUtil::columnString(stmt, 1);
    track.filename        = SqlUtil::columnString(stmt, 2);
    track.title           = SqlUtil::columnString(stmt, 3);
    track.artistName      = SqlUtil::columnString(stmt, 4);
    track.albumArtistName = SqlUtil::columnString(stmt, 5);
    track.albumTitle      = SqlUtil::columnString(stmt, 6);
    track.trackNumber     = stmt.columnInt(7);
    track.discNumber      = stmt.columnInt(8);
    track.durationMs      = stmt.columnInt64(9);
    track.rating0To100    = stmt.columnIsNull(10) ? Rating::unset : stmt.columnInt(10);
    track.hasUserRating   = !stmt.columnIsNull(11);
    track.effectiveRating0To100 = LegacyRating::effective(track.rating0To100,
                                                          track.hasUserRating,
                                                          stmt.columnInt(11),
                                                          SqlUtil::columnString(stmt, 16));
    track.date         = SqlUtil::columnString(stmt, 12);
    track.originalDate = SqlUtil::columnString(stmt, 13);
    track.fileSize     = stmt.columnInt64(14);
    track.fileMtime    = stmt.columnInt64(15);
    track.missing      = stmt.columnInt(17) != 0;
    track.codec        = SqlUtil::columnString(stmt, 18);
    track.sampleRateHz = stmt.columnInt(19);
    track.bitrateKbps  = stmt.columnInt(20);
    track.bitDepth     = stmt.columnInt(21);
    track.channels     = stmt.columnInt(22);
    return track;
}

// Leading 4-digit year of a release date ("2004-05-01", "2004", ...); 0 when the
// string has no parseable leading year. Kept in C++ rather than SQL so the date
// forms scanned into `date`/`original_date` are all handled the same way.
int parseLeadingYear(std::string_view date)
{
    if (date.size() < 4) {
        return 0;
    }
    for (std::size_t i = 0; i < 4; ++i) {
        if (date[i] < '0' || date[i] > '9') return 0;
    }
    int year = 0;
    const auto [ptr, ec] = std::from_chars(date.data(), date.data() + 4, year);
    return (ec == std::errc{} && ptr == date.data() + 4) ? year : 0;
}

// GROUP_CONCAT separator for the folded genre list: the ASCII unit separator can
// never appear inside a simplified()/case-folded genre value.
constexpr char kGenreSeparator = '\x1F';

// Decode one row from the radio-candidate query; mirrors readTrackRow's
// pending-write effective-rating overlay exactly.
RadioCandidateRow readRadioCandidateRow(const SqliteStmt &stmt)
{
    RadioCandidateRow row;
    row.path            = SqlUtil::columnString(stmt, 0);
    row.artistName      = SqlUtil::columnString(stmt, 1);
    row.title           = SqlUtil::columnString(stmt, 2);
    row.albumArtistName = SqlUtil::columnString(stmt, 3);
    row.albumTitle      = SqlUtil::columnString(stmt, 4);
    row.mbRecordingId   = SqlUtil::columnString(stmt, 5);
    row.releaseGroupId  = SqlUtil::columnString(stmt, 6);
    const std::string genres = SqlUtil::columnString(stmt, 7);
    if (!genres.empty()) {
        std::size_t pos = 0;
        while (pos < genres.size()) {
            const std::size_t next = genres.find(kGenreSeparator, pos);
            const std::size_t end = next == std::string::npos ? genres.size() : next;
            if (end > pos) {
                row.genresFolded.emplace_back(genres.substr(pos, end - pos));
            }
            if (next == std::string::npos) break;
            pos = next + 1;
        }
    }
    // An original date without a readable year says nothing; the release date still does.
    row.year = parseLeadingYear(stmt.columnTextView(8));
    if (row.year == 0) row.year = parseLeadingYear(stmt.columnTextView(9));
    const int scannedRating = stmt.columnIsNull(10) ? Rating::unset : stmt.columnInt(10);
    row.hasUserRating = !stmt.columnIsNull(11);
    row.effectiveRating0To100 = LegacyRating::effective(scannedRating,
                                                        row.hasUserRating,
                                                        stmt.columnInt(11),
                                                        SqlUtil::columnString(stmt, 12));
    return row;
}

std::vector<std::string> nonEmptyFilters(const std::vector<std::string> &filters)
{
    std::vector<std::string> out;
    out.reserve(filters.size());
    for (const std::string &f : filters) {
        if (!f.empty()) out.push_back(f);
    }
    return out;
}

bool parseStrictNonNegativeInt64(std::string_view text, std::int64_t &out) noexcept
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' || text.front() == '\r' || text.front() == '\n')) {
        text.remove_prefix(1);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r' || text.back() == '\n')) {
        text.remove_suffix(1);
    }
    if (text.empty()) {
        return false;
    }
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size() || value < 0) {
        return false;
    }
    out = value;
    return true;
}

} // namespace

struct Database::ExclusionFilterState {
    std::string excludedKey;
    bool hasRoots = false;
    std::optional<std::vector<std::string>> roots;
    muzaiten::scanner::DirectoryExclusionMatcher matcher;
    std::unordered_map<std::string, bool> dirCache;
    bool active = false;

    static void sqlPathExcludedFunc(sqlite3_context *ctx, int argc, sqlite3_value **argv)
    {
        auto *state = static_cast<ExclusionFilterState *>(sqlite3_user_data(ctx));
        if (!state || !state->active || argc < 1 || sqlite3_value_type(argv[0]) == SQLITE_NULL) {
            sqlite3_result_int(ctx, 0);
            return;
        }
        const auto *text = reinterpret_cast<const char *>(sqlite3_value_text(argv[0]));
        const int bytes = sqlite3_value_bytes(argv[0]);
        if (!text || bytes <= 0) {
            sqlite3_result_int(ctx, 0);
            return;
        }
        const std::string_view path(text, static_cast<std::size_t>(bytes));
        const std::size_t lastSlash = path.rfind('/');
        if (lastSlash == std::string_view::npos) {
            sqlite3_result_int(ctx, 0);
            return;
        }
        const std::string_view parent = lastSlash == 0 ? std::string_view("/") : path.substr(0, lastSlash);
        std::string key(parent);
        if (const auto it = state->dirCache.find(key); it != state->dirCache.end()) {
            sqlite3_result_int(ctx, it->second ? 1 : 0);
            return;
        }
        if (state->dirCache.size() >= 32768) {
            state->dirCache.clear();
        }
        const bool excluded = state->matcher.matchesAbsolutePath(parent, state->roots, /*isFile=*/false);
        state->dirCache.emplace(std::move(key), excluded);
        sqlite3_result_int(ctx, excluded ? 1 : 0);
    }
};

Database::Database(std::string connectionName)
    : m_connectionName(std::move(connectionName))
{
}

Database::~Database()
{
    m_db.close();
}

bool Database::open(const std::string &path, bool ensureWalFrame)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::open");
    const std::filesystem::path dbFsPath(path);
    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::absolute(dbFsPath, ec).parent_path();
    if (!parent.empty()) {
        (void)muzaiten::native::ensureDir(parent);
    }

    m_db.close();
    m_walFrameWrittenOnOpen = false;
    m_hasMissingPathIndexOnOpen = false;
    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(dbFsPath, opts);
    if (!opened) {
        m_lastError = opened.error();
        return false;
    }
    m_db = std::move(*opened);
    registerExclusionSqlFunction();

    // Configure the connection, setting synchronous=NORMAL before switching a
    // new database into WAL mode. Keep temp B-trees/sorts in RAM and cap mmap
    // and page cache to bounded interactive budgets.
    const std::string initPragmas =
        "PRAGMA foreign_keys = ON;"
        "PRAGMA synchronous = NORMAL;"
        "PRAGMA temp_store = MEMORY;"
        "PRAGMA mmap_size = 67108864;"
        "PRAGMA cache_size = -" + std::to_string(kInteractiveCacheKiB) + ";";
    if (!execSql(m_db, initPragmas, &m_lastError) || !SqlUtil::enableWal(m_db, &m_lastError)) {
        return false;
    }

    if (!migrate()) {
        return false;
    }
    bool hasMissingPathIndex = m_hasMissingPathIndexOnOpen;
    if (!hasMissingPathIndex) {
        auto idxStmt = SqlUtil::prepare(
            m_db,
            "SELECT 1 FROM sqlite_master WHERE type = 'index' AND name = 'idx_tracks_missing_path';",
            &m_lastError);
        if (!idxStmt) return false;
        bool hadError = false;
        hasMissingPathIndex = SqlUtil::stepChecked(*idxStmt, &hadError, &m_lastError);
        if (hadError) return false;
    }
    if (!hasMissingPathIndex) {
        if (!execSql(m_db, "CREATE INDEX IF NOT EXISTS idx_tracks_missing_path "
                           "ON tracks(path) WHERE missing = 1;", &m_lastError)) {
            return false;
        }
        m_walFrameWrittenOnOpen = true;
    }
    if (ensureWalFrame) {
        // Opening a current library writes nothing, and the WAL is removed when
        // the last connection closes: without a frame here, the session's first
        // rating would pay the fresh WAL's syncs. Failing it only leaves them to
        // that write.
        (void)this->ensureWalFrame();
    }
    return loadSettingsMirror(path);
}

bool Database::openReadOnly(const std::string &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::openReadOnly");
    std::error_code ec;
    const std::filesystem::path dbFsPath(path);
    if (!std::filesystem::is_regular_file(dbFsPath, ec) || ec) {
        m_lastError = "Library database not found";
        return false;
    }
    m_db.close();
    SqliteOpenOptions opts;
    opts.readOnly = true;
    opts.createIfMissing = false;
    opts.walMode = false;
    opts.foreignKeys = false;
    opts.synchronousNormal = false;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(dbFsPath, opts);
    if (!opened) {
        m_lastError = opened.error();
        return false;
    }
    m_db = std::move(*opened);
    registerExclusionSqlFunction();
    int version = -1;
    {
        auto stmt = SqlUtil::prepare(m_db, "SELECT MAX(version) FROM schema_migrations;", &m_lastError);
        if (!stmt) return false;
        bool hadError = false;
        if (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
            version = stmt->columnInt(0);
        }
        if (hadError) return false;
    }
    if (version == 19 && Schema::currentVersion == 20) {
        // Schema 19 exposes its entire MPD catalogue directly in mpd_tracks.
        if (!execSql(m_db, "CREATE TEMP VIEW visible_mpd_tracks AS SELECT * FROM main.mpd_tracks;",
                     &m_lastError)) return false;
    } else if (version != Schema::currentVersion) {
        m_lastError = "Library schema is not current; start muzaiten once to update it";
        return false;
    }
    const std::string roPragmas =
        "PRAGMA query_only=ON;"
        "PRAGMA cache_size=-" + std::to_string(kReadOnlyCacheKiB) + ";"
        "PRAGMA mmap_size=0;";
    if (!execSql(m_db, roPragmas, &m_lastError)) return false;
    return loadSettingsMirror(path);
}

bool Database::loadSettingsMirror(const std::string &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::loadSettingsMirror");
    std::unordered_map<std::string, std::string> values;
    auto stmt = SqlUtil::prepare(m_db, "SELECT key,value FROM app_settings;", &m_lastError);
    if (!stmt) return false;
    bool hadError = false;
    while (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
        values[SqlUtil::columnString(*stmt, 0)] = SqlUtil::columnString(*stmt, 1);
    }
    if (hadError) return false;
    stmt.reset();
    m_settingsMirror = SettingsMirror::acquire(path, SettingsMirror::Table::Library, std::move(values));
    return true;
}

void Database::releaseCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    (void)m_db.exec("PRAGMA cache_size=-" + std::to_string(kIdleCacheKiB) + ";");
    (void)m_db.exec("PRAGMA shrink_memory;");
}

void Database::shrinkCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::shrinkCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    (void)m_db.exec("PRAGMA shrink_memory;");
}

void Database::restoreCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::restoreCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    (void)m_db.exec("PRAGMA cache_size=-" + std::to_string(kInteractiveCacheKiB) + ";");
}

bool Database::rebuildTrackGenres(bool clearFirst, std::string *error)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::rebuildTrackGenres");
    SqlUtil::Savepoint transaction(m_db, error);
    if (!transaction.active()) return false;

    if (clearFirst && !execSql(m_db, "DELETE FROM track_genres;", error)) {
        return false;
    }

    auto bfQuery = SqlUtil::prepare(
        m_db,
        "SELECT t.id, m.raw_size, m.data FROM tracks t JOIN track_metadata m ON m.track_id = t.id;",
        error);
    if (!bfQuery) return false;

    auto ins = SqlUtil::prepare(
        m_db,
        "INSERT OR IGNORE INTO track_genres(track_id, genre, genre_folded) VALUES(?, ?, ?);",
        error);
    if (!ins) return false;

    bool hadError = false;
    while (SqlUtil::stepChecked(*bfQuery, &hadError, error)) {
        const std::int64_t trackId = bfQuery->columnInt64(0);
        const std::int64_t rawSize = bfQuery->columnInt64(1);
        const auto blob = SqlUtil::columnBytes(*bfQuery, 2);
        const MetadataBlob::FullMetadata meta = MetadataBlob::decode(blob, rawSize);
        for (const std::string &genre : GenreTags::fromMetadata(meta)) {
            ins->resetAndClear();
            ins->bind(1, trackId);
            SqlUtil::bindText(*ins, 2, genre);
            SqlUtil::bindText(*ins, 3, GenreTags::folded(genre));
            if (!SqlUtil::execStmt(*ins, error)) {
                return false;
            }
        }
    }
    if (hadError) return false;
    bfQuery.reset();
    ins.reset();

    return transaction.commit();
}

bool Database::migrate()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::migrate");
    // Fast single-query check for already-current databases (schema v20 with
    // song-identity metadata and missing-path index).
    if (auto probe = m_db.prepare(
            "SELECT (SELECT MAX(version) FROM schema_migrations WHERE version > 0),"
            "       (SELECT COUNT(*) FROM schema_migrations WHERE version > 0),"
            "       (SELECT key_version FROM track_song_identity_meta WHERE slot = 1),"
            "       EXISTS(SELECT 1 FROM sqlite_master WHERE type = 'index' AND name = 'idx_tracks_missing_path');")) {
        auto row = probe->step();
        if (!row) {
            m_lastError = row.error();
            return false;
        }
        if (*row && !probe->columnIsNull(0)) {
            std::int64_t version = 0;
            if (!parseStrictNonNegativeInt64(probe->columnTextView(0), version)) {
                m_lastError = "Invalid schema version metadata";
                return false;
            }
            if (version > Schema::currentVersion) {
                m_lastError = "Unsupported schema version " + std::to_string(version)
                    + " (maximum supported: " + std::to_string(Schema::currentVersion) + ")";
                return false;
            }
            if (version == Schema::currentVersion
                && probe->columnInt(1) == Schema::currentVersion
                && !probe->columnIsNull(2)
                && probe->columnInt(2) == kTrackSongIdentityKeyVersion) {
                m_hasMissingPathIndexOnOpen = probe->columnInt(3) != 0;
                probe->reset();
                return ensureSearchRevision();
            }
        }
    }

    // One connection changes the schema while the others wait here. What they
    // read below is under the write lock, so they find the finished schema.
    SqlUtil::Savepoint upgrade(m_db, &m_lastError, SqlUtil::Savepoint::Lock::Immediate);
    if (!upgrade.active()) return false;

    bool hasMigrationsTable = false;
    bool latest = false;
    if (auto current = m_db.prepare("SELECT MAX(version), COUNT(*) FROM schema_migrations WHERE version > 0;")) {
        hasMigrationsTable = true;
        auto row = current->step();
        if (!row) {
            m_lastError = row.error();
            return false;
        }
        if (*row && !current->columnIsNull(0)) {
            std::int64_t version = 0;
            if (!parseStrictNonNegativeInt64(current->columnTextView(0), version)) {
                m_lastError = "Invalid schema version metadata";
                return false;
            }
            if (version > Schema::currentVersion) {
                m_lastError = "Unsupported schema version " + std::to_string(version)
                    + " (maximum supported: " + std::to_string(Schema::currentVersion) + ")";
                return false;
            }
            latest = version == Schema::currentVersion
                && current->columnInt(1) == Schema::currentVersion;
        }
    } else {
        if (!SqlUtil::validateSchemaVersion(m_db, "schema_migrations", {}, Schema::currentVersion, &m_lastError)) {
            return false;
        }
    }
    if (latest) {
        if (auto kv = m_db.prepare("SELECT key_version FROM track_song_identity_meta WHERE slot=1;")) {
            if (auto row = kv->step(); row && *row && kv->columnInt(0) == kTrackSongIdentityKeyVersion) {
                kv->reset();
                return ensureSearchRevision() && upgrade.commit();
            }
        }
    }

    // Fresh database fast path: when no user tables exist yet, create the
    // final v20 schema in one batched DDL statement without walking incremental
    // ALTER TABLE migrations or empty-table backfills.
    if (!hasMigrationsTable) {
        int existingTables = -1;
        if (auto cnt = SqlUtil::prepare(
                m_db,
                "SELECT COUNT(*) FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%';",
                &m_lastError)) {
            bool hadError = false;
            if (SqlUtil::stepChecked(*cnt, &hadError, &m_lastError)) {
                existingTables = cnt->columnInt(0);
            }
            if (hadError) return false;
        } else {
            return false;
        }
        if (existingTables == 0) {
            SqlUtil::Savepoint migration(m_db, &m_lastError);
            if (!migration.active()) return false;
            static constexpr const char kFreshSchemaSql[] =
                "CREATE TABLE schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL);"
                "CREATE TABLE scan_roots (id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, name TEXT, scan_enabled INTEGER NOT NULL DEFAULT 1, library_enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT, last_scanned_at TEXT, last_error TEXT);"
                "CREATE TABLE artists (id INTEGER PRIMARY KEY, name TEXT NOT NULL, sort_name TEXT, musicbrainz_artist_id TEXT, UNIQUE(name, musicbrainz_artist_id));"
                "CREATE TABLE albums (id INTEGER PRIMARY KEY, title TEXT NOT NULL, album_artist_id INTEGER, sort_title TEXT, date TEXT, original_date TEXT, musicbrainz_release_id TEXT, musicbrainz_release_group_id TEXT, artwork_cache_key TEXT, FOREIGN KEY(album_artist_id) REFERENCES artists(id));"
                "CREATE TABLE tracks ("
                "id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, parent_dir TEXT NOT NULL, filename TEXT NOT NULL, "
                "title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, album_id INTEGER, "
                "track_number INTEGER, track_total INTEGER, disc_number INTEGER, disc_total INTEGER, duration_ms INTEGER, "
                "rating_0_100 INTEGER, rating_source TEXT NOT NULL DEFAULT 'none', play_count INTEGER, date TEXT, original_date TEXT, "
                "musicbrainz_recording_id TEXT, musicbrainz_track_id TEXT, musicbrainz_release_id TEXT, "
                "file_size INTEGER NOT NULL, file_mtime INTEGER NOT NULL, scanned_at TEXT NOT NULL, scan_error TEXT, "
                "missing INTEGER NOT NULL DEFAULT 0, missing_since TEXT, "
                "sample_rate_hz INTEGER, bitrate_kbps INTEGER, channels INTEGER, codec TEXT, "
                "metadata_scanned INTEGER NOT NULL DEFAULT 1, bit_depth INTEGER, "
                "title_sort TEXT, artist_sort TEXT, album_artist_sort TEXT, album_sort TEXT, "
                "FOREIGN KEY(album_id) REFERENCES albums(id));"
                "CREATE TABLE artwork (id INTEGER PRIMARY KEY, album_id INTEGER, source_type TEXT NOT NULL, source_path TEXT, cache_path TEXT, width INTEGER, height INTEGER, content_hash TEXT, updated_at TEXT NOT NULL, FOREIGN KEY(album_id) REFERENCES albums(id));"
                "CREATE TABLE user_track_ratings (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER, updated_at TEXT NOT NULL);"
                "CREATE TABLE user_album_ratings (album_artist_name TEXT NOT NULL, album_title TEXT NOT NULL, rating_0_100 INTEGER, updated_at TEXT NOT NULL, PRIMARY KEY(album_artist_name, album_title));"
                "CREATE TABLE app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL);"
                "CREATE TABLE media_sources (id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, name TEXT NOT NULL, root_hint TEXT, config_path TEXT, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);"
                "CREATE TABLE link_roots (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, source_prefix TEXT NOT NULL, target_prefix TEXT NOT NULL, priority INTEGER NOT NULL, readable INTEGER NOT NULL DEFAULT 1, writable INTEGER NOT NULL DEFAULT 0, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);"
                "CREATE TABLE mpd_tracks (id INTEGER PRIMARY KEY AUTOINCREMENT, source_id INTEGER NOT NULL, uri TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, track_number INTEGER, disc_number INTEGER, duration_ms INTEGER, date TEXT, musicbrainz_artist_id TEXT, musicbrainz_album_artist_id TEXT, musicbrainz_album_id TEXT, musicbrainz_recording_id TEXT, musicbrainz_release_track_id TEXT, last_seen_at TEXT NOT NULL, UNIQUE(source_id, uri));"
                "CREATE TABLE playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, source_kind TEXT NOT NULL, source_id INTEGER, name TEXT NOT NULL, external_path TEXT, created_at TEXT NOT NULL, updated_at TEXT NOT NULL);"
                "CREATE TABLE playlist_tracks (playlist_id INTEGER NOT NULL, position INTEGER NOT NULL, source_kind TEXT NOT NULL, source_uri TEXT NOT NULL, track_path TEXT, title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, duration_ms INTEGER, PRIMARY KEY(playlist_id, position));"
                "CREATE TABLE pending_track_rating_writes (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER NOT NULL, status TEXT NOT NULL, last_error TEXT, updated_at TEXT NOT NULL);"
                "CREATE TABLE track_metadata (track_id INTEGER PRIMARY KEY, format INTEGER NOT NULL DEFAULT 1, raw_size INTEGER NOT NULL, data BLOB NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE);"
                "CREATE TABLE track_genres (track_id INTEGER NOT NULL, genre TEXT NOT NULL, genre_folded TEXT NOT NULL, PRIMARY KEY(track_id, genre_folded), FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE);"
                "CREATE TABLE user_track_flags (track_path TEXT PRIMARY KEY, never_radio INTEGER NOT NULL DEFAULT 0, no_learn INTEGER NOT NULL DEFAULT 0, updated_at TEXT NOT NULL);"
                "CREATE TABLE genre_aliases (alias_folded TEXT PRIMARY KEY, canonical_folded TEXT NOT NULL, updated_at TEXT NOT NULL);"
                "CREATE TABLE radio_ignored_genres (genre_folded TEXT PRIMARY KEY, updated_at TEXT NOT NULL);"
                "CREATE TABLE radio_weight_profiles (name TEXT PRIMARY KEY, weights_json TEXT NOT NULL, updated_at TEXT NOT NULL);"
                "CREATE TABLE content_group_pins (content_group_id INTEGER PRIMARY KEY, pinned_path TEXT NOT NULL, updated_at TEXT NOT NULL);"
                "CREATE TABLE track_song_identity_keys (track_id INTEGER PRIMARY KEY, fallback_key TEXT NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE);"
                "CREATE TABLE track_song_identity_meta (slot INTEGER PRIMARY KEY CHECK(slot = 1), key_version INTEGER NOT NULL);"
                "CREATE INDEX idx_artists_name ON artists(name);"
                "CREATE INDEX idx_albums_album_artist ON albums(album_artist_id);"
                "CREATE INDEX idx_tracks_album ON tracks(album_id);"
                "CREATE INDEX idx_tracks_album_artist ON tracks(album_artist_name);"
                "CREATE INDEX idx_tracks_rating ON tracks(rating_0_100);"
                "CREATE INDEX idx_scan_roots_scan_enabled ON scan_roots(scan_enabled);"
                "CREATE INDEX idx_scan_roots_library_enabled ON scan_roots(library_enabled);"
                "CREATE INDEX idx_tracks_path ON tracks(path);"
                "CREATE INDEX idx_tracks_parent_dir ON tracks(parent_dir);"
                "CREATE INDEX idx_tracks_missing ON tracks(missing);"
                "CREATE INDEX idx_tracks_missing_path ON tracks(path) WHERE missing = 1;"
                "CREATE INDEX idx_tracks_metadata_scanned ON tracks(metadata_scanned);"
                "CREATE INDEX idx_track_genres_folded ON track_genres(genre_folded);"
                "CREATE INDEX idx_tracks_recording_mbid ON tracks(musicbrainz_recording_id);"
                "CREATE INDEX idx_track_song_identity_fallback ON track_song_identity_keys(fallback_key);"
                "INSERT INTO genre_aliases(alias_folded, canonical_folded, updated_at) VALUES"
                "('clássica', 'classical', datetime('now')),"
                "('classique', 'classical', datetime('now'));"
                "INSERT INTO track_song_identity_meta(slot, key_version) VALUES(1, 1);"
                "INSERT INTO schema_migrations(version, applied_at) VALUES"
                "(1,datetime('now')),(2,datetime('now')),(3,datetime('now')),(4,datetime('now')),(5,datetime('now')),"
                "(6,datetime('now')),(7,datetime('now')),(8,datetime('now')),(9,datetime('now')),(10,datetime('now')),"
                "(11,datetime('now')),(12,datetime('now')),(13,datetime('now')),(14,datetime('now')),(15,datetime('now')),"
                "(16,datetime('now')),(17,datetime('now')),(18,datetime('now')),(19,datetime('now')),(20,datetime('now'));";
            if (!execSql(m_db, kFreshSchemaSql, &m_lastError)) {
                return false;
            }
            for (const char *definition : MpdCatalogue::Sql::schema) {
                if (!execSql(m_db, std::string_view(definition), &m_lastError)) return false;
            }
            if (!execSql(m_db, R"(
                CREATE VIEW visible_mpd_tracks AS
                SELECT s.id AS source_id, t.uri, t.title, t.artist_name, t.album_artist_name,
                    t.album_title, t.track_number, t.disc_number, t.duration_ms, t.date
                FROM published_mpd_catalogue t JOIN media_sources s ON s.kind='mpd' AND s.name=t.source
                UNION ALL
                SELECT t.source_id, t.uri, t.title, t.artist_name, t.album_artist_name,
                    t.album_title, t.track_number, t.disc_number, t.duration_ms, t.date
                FROM mpd_tracks t
                WHERE t.source_id NOT IN (
                    SELECT s.id FROM media_sources s JOIN mpd_catalogues c ON s.name=c.source WHERE s.kind='mpd')
            )", &m_lastError)) {
                return false;
            }
            if (!ensureSearchRevision()) return false;
            if (!migration.commit() || !upgrade.commit()) return false;
            m_walFrameWrittenOnOpen = true;
            m_hasMissingPathIndexOnOpen = true;
            return true;
        }
    }
    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;
    static constexpr const char *kStatements[] = {
        "CREATE TABLE IF NOT EXISTS schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)",
        "CREATE TABLE IF NOT EXISTS scan_roots (id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, name TEXT, scan_enabled INTEGER NOT NULL DEFAULT 1, library_enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT, last_scanned_at TEXT, last_error TEXT)",
        "CREATE TABLE IF NOT EXISTS artists (id INTEGER PRIMARY KEY, name TEXT NOT NULL, sort_name TEXT, musicbrainz_artist_id TEXT, UNIQUE(name, musicbrainz_artist_id))",
        "CREATE TABLE IF NOT EXISTS albums (id INTEGER PRIMARY KEY, title TEXT NOT NULL, album_artist_id INTEGER, sort_title TEXT, date TEXT, original_date TEXT, musicbrainz_release_id TEXT, musicbrainz_release_group_id TEXT, artwork_cache_key TEXT, FOREIGN KEY(album_artist_id) REFERENCES artists(id))",
        "CREATE TABLE IF NOT EXISTS tracks (id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, parent_dir TEXT NOT NULL, filename TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, album_id INTEGER, track_number INTEGER, track_total INTEGER, disc_number INTEGER, disc_total INTEGER, duration_ms INTEGER, rating_0_100 INTEGER, rating_source TEXT NOT NULL DEFAULT 'none', play_count INTEGER, date TEXT, original_date TEXT, musicbrainz_recording_id TEXT, musicbrainz_track_id TEXT, musicbrainz_release_id TEXT, file_size INTEGER NOT NULL, file_mtime INTEGER NOT NULL, scanned_at TEXT NOT NULL, scan_error TEXT, FOREIGN KEY(album_id) REFERENCES albums(id))",
        "CREATE TABLE IF NOT EXISTS artwork (id INTEGER PRIMARY KEY, album_id INTEGER, source_type TEXT NOT NULL, source_path TEXT, cache_path TEXT, width INTEGER, height INTEGER, content_hash TEXT, updated_at TEXT NOT NULL, FOREIGN KEY(album_id) REFERENCES albums(id))",
        "CREATE INDEX IF NOT EXISTS idx_artists_name ON artists(name)",
        "CREATE INDEX IF NOT EXISTS idx_albums_album_artist ON albums(album_artist_id)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_album ON tracks(album_id)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_album_artist ON tracks(album_artist_name)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_rating ON tracks(rating_0_100)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))",
        "CREATE TABLE IF NOT EXISTS user_track_ratings (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER, updated_at TEXT NOT NULL)",
        "CREATE TABLE IF NOT EXISTS user_album_ratings (album_artist_name TEXT NOT NULL, album_title TEXT NOT NULL, rating_0_100 INTEGER, updated_at TEXT NOT NULL, PRIMARY KEY(album_artist_name, album_title))",
        "CREATE TABLE IF NOT EXISTS app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(2, datetime('now'))",
        "CREATE TABLE IF NOT EXISTS media_sources (id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, name TEXT NOT NULL, root_hint TEXT, config_path TEXT, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL)",
        "CREATE TABLE IF NOT EXISTS link_roots (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, source_prefix TEXT NOT NULL, target_prefix TEXT NOT NULL, priority INTEGER NOT NULL, readable INTEGER NOT NULL DEFAULT 1, writable INTEGER NOT NULL DEFAULT 0, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL)",
        "CREATE TABLE IF NOT EXISTS mpd_tracks (id INTEGER PRIMARY KEY AUTOINCREMENT, source_id INTEGER NOT NULL, uri TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, track_number INTEGER, disc_number INTEGER, duration_ms INTEGER, date TEXT, musicbrainz_artist_id TEXT, musicbrainz_album_artist_id TEXT, musicbrainz_album_id TEXT, musicbrainz_recording_id TEXT, musicbrainz_release_track_id TEXT, last_seen_at TEXT NOT NULL, UNIQUE(source_id, uri))",
        "CREATE TABLE IF NOT EXISTS playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, source_kind TEXT NOT NULL, source_id INTEGER, name TEXT NOT NULL, external_path TEXT, created_at TEXT NOT NULL, updated_at TEXT NOT NULL)",
        "CREATE TABLE IF NOT EXISTS playlist_tracks (playlist_id INTEGER NOT NULL, position INTEGER NOT NULL, source_kind TEXT NOT NULL, source_uri TEXT NOT NULL, track_path TEXT, title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, duration_ms INTEGER, PRIMARY KEY(playlist_id, position))",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(3, datetime('now'))",
        "CREATE TABLE IF NOT EXISTS pending_track_rating_writes (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER NOT NULL, status TEXT NOT NULL, last_error TEXT, updated_at TEXT NOT NULL)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(4, datetime('now'))",
    };

    for (const char *statement : kStatements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    static constexpr std::pair<const char *, const char *> kScanRootColumns[] = {
        {"name", "name TEXT"},
        {"scan_enabled", "scan_enabled INTEGER NOT NULL DEFAULT 1"},
        {"library_enabled", "library_enabled INTEGER NOT NULL DEFAULT 1"},
        {"updated_at", "updated_at TEXT"},
        {"last_error", "last_error TEXT"},
    };
    for (const auto &[col, def] : kScanRootColumns) {
        if (!SqlUtil::ensureColumn(m_db, "scan_roots", col, def, &m_lastError)) {
            return false;
        }
    }

    static constexpr const char *kSourceDirectoryStatements[] = {
        "CREATE INDEX IF NOT EXISTS idx_scan_roots_scan_enabled ON scan_roots(scan_enabled)",
        "CREATE INDEX IF NOT EXISTS idx_scan_roots_library_enabled ON scan_roots(library_enabled)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_path ON tracks(path)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_parent_dir ON tracks(parent_dir)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(5, datetime('now'))",
    };
    for (const char *statement : kSourceDirectoryStatements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    static constexpr std::pair<const char *, const char *> kTrackColumns[] = {
        {"missing", "missing INTEGER NOT NULL DEFAULT 0"},
        {"missing_since", "missing_since TEXT"},
    };
    for (const auto &[col, def] : kTrackColumns) {
        if (!SqlUtil::ensureColumn(m_db, "tracks", col, def, &m_lastError)) {
            return false;
        }
    }

    static constexpr const char *kFullMetadataStatements[] = {
        "CREATE TABLE IF NOT EXISTS track_metadata (track_id INTEGER PRIMARY KEY, format INTEGER NOT NULL DEFAULT 1, raw_size INTEGER NOT NULL, data BLOB NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE)",
        "CREATE INDEX IF NOT EXISTS idx_tracks_missing ON tracks(missing)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(6, datetime('now'))",
    };
    for (const char *statement : kFullMetadataStatements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v7: promote audio technical properties to tracks table for fast search indexing
    static constexpr std::pair<const char *, const char *> kTechColumns[] = {
        {"sample_rate_hz", "sample_rate_hz INTEGER"},
        {"bitrate_kbps",   "bitrate_kbps INTEGER"},
        {"channels",       "channels INTEGER"},
        {"codec",          "codec TEXT"},
    };
    for (const auto &[col, def] : kTechColumns) {
        if (!SqlUtil::ensureColumn(m_db, "tracks", col, def, &m_lastError)) {
            return false;
        }
    }

    const auto hasMigrationVersion = [&](int version, bool &present) -> bool {
        auto stmt = SqlUtil::prepare(m_db, "SELECT 1 FROM schema_migrations WHERE version = ?;", &m_lastError);
        if (!stmt) return false;
        stmt->bind(1, version);
        bool hadError = false;
        present = SqlUtil::stepChecked(*stmt, &hadError, &m_lastError);
        return !hadError;
    };

    // Backfill from stored metadata blobs for rows that have a blob but NULL tech columns.
    // Guard on v7 so blobs without technical properties are not decoded again
    // on every launch.
    {
        bool hasV7 = false;
        if (!hasMigrationVersion(7, hasV7)) return false;
        if (!hasV7) {
            auto bfQuery = SqlUtil::prepare(
                m_db,
                "SELECT t.path, t.id, m.raw_size, m.data "
                "FROM tracks t JOIN track_metadata m ON m.track_id = t.id "
                "WHERE t.sample_rate_hz IS NULL AND t.bitrate_kbps IS NULL;",
                &m_lastError);
            if (!bfQuery) return false;
            auto upd = SqlUtil::prepare(
                m_db,
                "UPDATE tracks SET sample_rate_hz=?, bitrate_kbps=?, channels=?, codec=? WHERE id=?;",
                &m_lastError);
            if (!upd) return false;
            bool hadError = false;
            while (SqlUtil::stepChecked(*bfQuery, &hadError, &m_lastError)) {
                const std::int64_t trackId = bfQuery->columnInt64(1);
                const std::int64_t rawSize = bfQuery->columnInt64(2);
                const auto blob = SqlUtil::columnBytes(*bfQuery, 3);
                const MetadataBlob::FullMetadata meta = MetadataBlob::decode(blob, rawSize);
                if (meta.sampleRateHz > 0 || meta.bitrateKbps > 0 || !meta.codec.empty()) {
                    upd->resetAndClear();
                    if (meta.sampleRateHz > 0) upd->bind(1, meta.sampleRateHz); else upd->bindNull(1);
                    if (meta.bitrateKbps > 0) upd->bind(2, meta.bitrateKbps); else upd->bindNull(2);
                    if (meta.channels > 0) upd->bind(3, meta.channels); else upd->bindNull(3);
                    if (!meta.codec.empty()) SqlUtil::bindText(*upd, 4, meta.codec); else upd->bindNull(4);
                    upd->bind(5, trackId);
                    if (!SqlUtil::execStmt(*upd, &m_lastError)) {
                        return false;
                    }
                }
            }
            if (hadError) return false;
            bfQuery.reset();
            upd.reset();
            if (!execSql(m_db, "INSERT INTO schema_migrations(version, applied_at) VALUES(7, datetime('now'));", &m_lastError)) {
                return false;
            }
        }
    }

    // v8: fast-first-pass placeholders + bit depth.
    static constexpr std::pair<const char *, const char *> kV8Columns[] = {
        {"metadata_scanned", "metadata_scanned INTEGER NOT NULL DEFAULT 1"},
        {"bit_depth",        "bit_depth INTEGER"},
    };
    for (const auto &[col, def] : kV8Columns) {
        if (!SqlUtil::ensureColumn(m_db, "tracks", col, def, &m_lastError)) {
            return false;
        }
    }
    static constexpr const char *kV8Statements[] = {
        "CREATE INDEX IF NOT EXISTS idx_tracks_metadata_scanned ON tracks(metadata_scanned)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(8, datetime('now'))",
    };
    for (const char *statement : kV8Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v9: sort/reading names (Picard *sort tags) on tracks, folded into the
    // search index for non-Latin recall (romaji/kana sort names).
    static constexpr std::pair<const char *, const char *> kSortColumns[] = {
        {"title_sort",        "title_sort TEXT"},
        {"artist_sort",       "artist_sort TEXT"},
        {"album_artist_sort", "album_artist_sort TEXT"},
        {"album_sort",        "album_sort TEXT"},
    };
    for (const auto &[col, def] : kSortColumns) {
        if (!SqlUtil::ensureColumn(m_db, "tracks", col, def, &m_lastError)) {
            return false;
        }
    }

    if (!execSql(m_db, "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(9, datetime('now'))", &m_lastError)) {
        return false;
    }

    // v10: queryable genres.
    static constexpr const char *kV10Statements[] = {
        "CREATE TABLE IF NOT EXISTS track_genres (track_id INTEGER NOT NULL, genre TEXT NOT NULL, genre_folded TEXT NOT NULL, PRIMARY KEY(track_id, genre_folded), FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE)",
        "CREATE INDEX IF NOT EXISTS idx_track_genres_folded ON track_genres(genre_folded)",
    };
    for (const char *statement : kV10Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    {
        bool hasV10 = false;
        if (!hasMigrationVersion(10, hasV10)) return false;
        if (!hasV10) {
            if (!rebuildTrackGenres(false, &m_lastError)) {
                return false;
            }
        }
    }

    if (!execSql(m_db, "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(10, datetime('now'));", &m_lastError)) {
        return false;
    }

    // v11: per-track taste flags.
    static constexpr const char *kV11Statements[] = {
        "CREATE TABLE IF NOT EXISTS user_track_flags (track_path TEXT PRIMARY KEY, never_radio INTEGER NOT NULL DEFAULT 0, no_learn INTEGER NOT NULL DEFAULT 0, updated_at TEXT NOT NULL)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(11, datetime('now'))",
    };
    for (const char *statement : kV11Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v12: engine-side genre aliases.
    static constexpr const char *kV12Statements[] = {
        "CREATE TABLE IF NOT EXISTS genre_aliases (alias_folded TEXT PRIMARY KEY, canonical_folded TEXT NOT NULL, updated_at TEXT NOT NULL)",
        "INSERT OR IGNORE INTO genre_aliases(alias_folded, canonical_folded, updated_at) VALUES('clássica', 'classical', datetime('now'))",
        "INSERT OR IGNORE INTO genre_aliases(alias_folded, canonical_folded, updated_at) VALUES('classique', 'classical', datetime('now'))",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(12, datetime('now'))",
    };
    for (const char *statement : kV12Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v13: re-backfill queryable genres after '|' splitter support.
    {
        bool hasV13 = false;
        if (!hasMigrationVersion(13, hasV13)) return false;
        if (!hasV13) {
            if (!rebuildTrackGenres(true, &m_lastError)) {
                return false;
            }
        }
    }

    if (!execSql(m_db, "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(13, datetime('now'));", &m_lastError)) {
        return false;
    }

    // v14: per-library radio-only genre ignore list.
    static constexpr const char *kV14Statements[] = {
        "CREATE TABLE IF NOT EXISTS radio_ignored_genres (genre_folded TEXT PRIMARY KEY, updated_at TEXT NOT NULL)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(14, datetime('now'))",
    };
    for (const char *statement : kV14Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v15: named runtime radio scoring-weight profiles.
    static constexpr const char *kV15Statements[] = {
        "CREATE TABLE IF NOT EXISTS radio_weight_profiles (name TEXT PRIMARY KEY, weights_json TEXT NOT NULL, updated_at TEXT NOT NULL)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(15, datetime('now'))",
    };
    for (const char *statement : kV15Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v16: per-content-group best-copy pins.
    static constexpr const char *kV16Statements[] = {
        "CREATE TABLE IF NOT EXISTS content_group_pins (content_group_id INTEGER PRIMARY KEY, pinned_path TEXT NOT NULL, updated_at TEXT NOT NULL)",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(16, datetime('now'))",
    };
    for (const char *statement : kV16Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v17: collapse duplicate artist/album rows.
    {
        bool hasV17 = false;
        if (!hasMigrationVersion(17, hasV17)) return false;
        if (!hasV17) {
            static constexpr const char *kV17Statements[] = {
                "UPDATE albums SET album_artist_id = ("
                "SELECT MIN(kept.id) FROM artists duplicate "
                "JOIN artists kept ON kept.name = duplicate.name "
                "WHERE duplicate.id = albums.album_artist_id) "
                "WHERE EXISTS (SELECT 1 FROM artists duplicate "
                "JOIN artists kept ON kept.name = duplicate.name AND kept.id < duplicate.id "
                "WHERE duplicate.id = albums.album_artist_id)",
                "UPDATE tracks SET album_id = ("
                "SELECT MIN(kept.id) FROM albums duplicate "
                "JOIN albums kept ON kept.title = duplicate.title "
                "AND kept.album_artist_id IS duplicate.album_artist_id "
                "WHERE duplicate.id = tracks.album_id) "
                "WHERE EXISTS (SELECT 1 FROM albums duplicate "
                "JOIN albums kept ON kept.title = duplicate.title "
                "AND kept.album_artist_id IS duplicate.album_artist_id AND kept.id < duplicate.id "
                "WHERE duplicate.id = tracks.album_id)",
                "UPDATE artwork SET album_id = ("
                "SELECT MIN(kept.id) FROM albums duplicate "
                "JOIN albums kept ON kept.title = duplicate.title "
                "AND kept.album_artist_id IS duplicate.album_artist_id "
                "WHERE duplicate.id = artwork.album_id) "
                "WHERE EXISTS (SELECT 1 FROM albums duplicate "
                "JOIN albums kept ON kept.title = duplicate.title "
                "AND kept.album_artist_id IS duplicate.album_artist_id AND kept.id < duplicate.id "
                "WHERE duplicate.id = artwork.album_id)",
                "DELETE FROM albums WHERE EXISTS (SELECT 1 FROM albums kept "
                "WHERE kept.title = albums.title "
                "AND kept.album_artist_id IS albums.album_artist_id AND kept.id < albums.id)",
                "DELETE FROM artists WHERE EXISTS (SELECT 1 FROM artists kept "
                "WHERE kept.name = artists.name AND kept.id < artists.id)",
                "INSERT INTO schema_migrations(version, applied_at) VALUES(17, datetime('now'))",
            };
            for (const char *statement : kV17Statements) {
                if (!execSql(m_db, statement, &m_lastError)) {
                    return false;
                }
            }
        }
    }

    // Derived exact-fold index for narrow song-identity traversal.
    static constexpr const char *kSongIdentityStatements[] = {
        "CREATE TABLE IF NOT EXISTS track_song_identity_keys (track_id INTEGER PRIMARY KEY, fallback_key TEXT NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE)",
        "CREATE TABLE IF NOT EXISTS track_song_identity_meta (slot INTEGER PRIMARY KEY CHECK(slot = 1), key_version INTEGER NOT NULL)",
    };
    for (const char *statement : kSongIdentityStatements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    bool rebuildSongIdentityKeys = true;
    if (auto keyVersionQuery = m_db.prepare("SELECT key_version FROM track_song_identity_meta WHERE slot = 1;")) {
        if (auto row = keyVersionQuery->step(); row && *row) {
            rebuildSongIdentityKeys = keyVersionQuery->columnInt(0) != kTrackSongIdentityKeyVersion;
        }
    }
    if (rebuildSongIdentityKeys
        && !execSql(m_db, "DELETE FROM track_song_identity_keys;", &m_lastError)) {
        return false;
    }
    std::vector<std::tuple<std::int64_t, std::string, std::string>> missingKeyRows;
    {
        auto missingKeys = SqlUtil::prepare(
            m_db,
            "SELECT t.id, t.artist_name, t.title FROM tracks t "
            "LEFT JOIN track_song_identity_keys i ON i.track_id = t.id "
            "WHERE i.track_id IS NULL;",
            &m_lastError);
        if (!missingKeys) return false;
        bool hadError = false;
        while (SqlUtil::stepChecked(*missingKeys, &hadError, &m_lastError)) {
            missingKeyRows.emplace_back(missingKeys->columnInt64(0),
                                        SqlUtil::columnString(*missingKeys, 1),
                                        SqlUtil::columnString(*missingKeys, 2));
        }
        if (hadError) return false;
    }
    for (const auto &[trackId, artist, title] : missingKeyRows) {
        if (!updateTrackSongIdentityKey(trackId, artist, title)) {
            return false;
        }
    }
    {
        auto recordKeyVersion = SqlUtil::prepare(
            m_db,
            "INSERT INTO track_song_identity_meta(slot, key_version) VALUES(1, ?) "
            "ON CONFLICT(slot) DO UPDATE SET key_version=excluded.key_version;",
            &m_lastError);
        if (!recordKeyVersion) return false;
        recordKeyVersion->bind(1, kTrackSongIdentityKeyVersion);
        if (!SqlUtil::execStmt(*recordKeyVersion, &m_lastError)) {
            return false;
        }
    }

    // v18: TagLib reports an absent legacy year field as 0. Keep unknown track
    // dates NULL so album MIN(date) ignores them instead of selecting year 0.
    {
        bool hasV18 = false;
        if (!hasMigrationVersion(18, hasV18)) return false;
        if (!hasV18) {
            static constexpr const char *kV18Statements[] = {
                "UPDATE tracks SET date = NULL WHERE date = '0'",
                "INSERT INTO schema_migrations(version, applied_at) VALUES(18, datetime('now'))",
            };
            for (const char *statement : kV18Statements) {
                if (!execSql(m_db, statement, &m_lastError)) {
                    return false;
                }
            }
        }
    }

    static constexpr const char *kSongIdentityIndexStatements[] = {
        "CREATE INDEX IF NOT EXISTS idx_tracks_recording_mbid ON tracks(musicbrainz_recording_id)",
        "CREATE INDEX IF NOT EXISTS idx_track_song_identity_fallback ON track_song_identity_keys(fallback_key)",
    };
    for (const char *statement : kSongIdentityIndexStatements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    if (!ensureSearchRevision()) return false;
    if (!execSql(m_db, "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(19, datetime('now'));", &m_lastError)) return false;
    bool mpdSchemaInstalled = false;
    if (!hasMigrationVersion(20, mpdSchemaInstalled)) return false;
    if (!mpdSchemaInstalled) {
        for (const char *definition : MpdCatalogue::Sql::schema) {
            if (!execSql(m_db, std::string_view(definition), &m_lastError)) return false;
        }
        if (!execSql(m_db, R"(
            CREATE VIEW IF NOT EXISTS visible_mpd_tracks AS
            SELECT s.id AS source_id, t.uri, t.title, t.artist_name, t.album_artist_name,
                t.album_title, t.track_number, t.disc_number, t.duration_ms, t.date
            FROM published_mpd_catalogue t JOIN media_sources s ON s.kind='mpd' AND s.name=t.source
            UNION ALL
            SELECT t.source_id, t.uri, t.title, t.artist_name, t.album_artist_name,
                t.album_title, t.track_number, t.disc_number, t.duration_ms, t.date
            FROM mpd_tracks t
            WHERE t.source_id NOT IN (
                SELECT s.id FROM media_sources s JOIN mpd_catalogues c ON s.name=c.source WHERE s.kind='mpd')
        )", &m_lastError)
            || !execSql(m_db,
                "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(20, datetime('now'));", &m_lastError))
            return false;
    }

    if (!migration.commit() || !upgrade.commit()) return false;
    m_walFrameWrittenOnOpen = true;
    return true;
}

std::string Database::lastError() const
{
    return m_lastError;
}

bool Database::beginTransaction()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::beginTransaction");
    return SqlUtil::exec(m_db, "BEGIN;", &m_lastError);
}

bool Database::beginImmediateTransaction()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::beginImmediateTransaction");
    return SqlUtil::exec(m_db, "BEGIN IMMEDIATE;", &m_lastError);
}

Database::WalCheckpoint Database::checkpointWalPassive()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::checkpointWalPassive");
    WalCheckpoint result;
    std::int64_t pageSize = 0;
    {
        auto stmt = SqlUtil::prepare(m_db, "PRAGMA page_size;", &m_lastError);
        if (!stmt || !SqlUtil::step(*stmt, &m_lastError)) {
            return result;
        }
        pageSize = stmt->columnInt64(0);
    }
    {
        auto stmt = SqlUtil::prepare(m_db, "PRAGMA wal_checkpoint(PASSIVE);", &m_lastError);
        if (!stmt || !SqlUtil::step(*stmt, &m_lastError)) {
            return result;
        }
        result.ok = true;
        result.busy = stmt->columnInt(0) != 0;
        result.logFrames = stmt->columnInt64(1);
        result.checkpointedFrames = stmt->columnInt64(2);
    }
    // Each WAL frame is one page plus its 24-byte frame header.
    result.frameBytes = pageSize + 24;
    if (result.logFrames < 0) {
        // The WAL file holds a 32-byte header and then whole frames.
        std::error_code ec;
        const auto sz = std::filesystem::file_size(std::filesystem::path(m_db.path().string() + "-wal"), ec);
        const std::int64_t walBytes = ec ? 0 : static_cast<std::int64_t>(sz);
        result.logFrames = std::max<std::int64_t>(0, walBytes - 32) / result.frameBytes;
        result.checkpointedFrames = 0;
    }
    return result;
}

bool Database::writeWalFrame()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::writeWalFrame");
    return SqlUtil::writeWalFrame(m_db, &m_lastError);
}

bool Database::ensureWalFrame()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::ensureWalFrame");
    if (m_walFrameWrittenOnOpen) {
        return true;
    }
    if (!SqlUtil::writeWalFrame(m_db, &m_lastError)) {
        return false;
    }
    m_walFrameWrittenOnOpen = true;
    return true;
}

bool Database::disableAutoCheckpoint()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::disableAutoCheckpoint");
    return SqlUtil::disableAutoCheckpoint(m_db)
        && (!m_settingsMirror || m_settingsMirror->disableAutoCheckpoint());
}

bool Database::rollbackTransaction()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::rollbackTransaction");
    m_artistIdCache.clear();
    m_albumIdCache.clear();
    return SqlUtil::exec(m_db, "ROLLBACK;", &m_lastError);
}

bool Database::commitTransaction()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::commitTransaction");
    return SqlUtil::exec(m_db, "COMMIT;", &m_lastError);
}

void Database::beginScanSession()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::beginScanSession");
    m_scanSession = true;
    m_artistIdCache.clear();
    m_albumIdCache.clear();
}

void Database::endScanSession()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::endScanSession");
    m_scanSession = false;
    m_artistIdCache.clear();
    m_albumIdCache.clear();
}

std::int64_t Database::upsertArtist(const std::string &name, const std::string &sortName,
                                    const std::string &musicBrainzId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertArtist");
    const std::string trimmed = muzaiten::native::trimUnicode(name);
    const std::string safeName = trimmed.empty() ? std::string("[unknown]") : trimmed;
    // Files that name no artist share a row that stands for nobody, so it takes no ID.
    // The scanner writes "[unknown artist]" for them.
    const std::string artistId = trimmed.empty() || trimmed == "[unknown artist]"
        ? std::string() : muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(musicBrainzId));
    const std::string cacheKey = safeName + '\x1f' + artistId;
    if (m_scanSession) {
        const auto cached = m_artistIdCache.find(cacheKey);
        if (cached != m_artistIdCache.end()) {
            return cached->second;
        }
    }
    // A row with the same MusicBrainz ID is the artist. Otherwise the row that
    // has no ID yet takes it, so reading an existing library again keeps its
    // rows and links. A file without an ID joins any artist of that name.
    std::int64_t id = 0;
    bool adoptId = false;
    {
        auto select = SqlUtil::prepare(
            m_db,
            artistId.empty()
                ? std::string_view("SELECT id, 0 FROM artists WHERE name = ?1 "
                                   "ORDER BY musicbrainz_artist_id IS NOT NULL, id LIMIT 1;")
                : std::string_view("SELECT id, musicbrainz_artist_id IS NULL FROM artists "
                                   "WHERE name = ?1 AND (musicbrainz_artist_id = ?2 OR musicbrainz_artist_id IS NULL) "
                                   "ORDER BY musicbrainz_artist_id IS NULL, id LIMIT 1;"),
            &m_lastError);
        if (!select) return 0;
        SqlUtil::bindText(*select, 1, safeName);
        if (!artistId.empty()) SqlUtil::bindText(*select, 2, artistId);
        bool hadError = false;
        if (SqlUtil::stepChecked(*select, &hadError, &m_lastError)) {
            id = select->columnInt64(0);
            adoptId = select->columnInt(1) != 0;
        } else if (hadError) {
            return 0;
        }
    }
    if (adoptId) {
        auto update = SqlUtil::prepare(m_db, "UPDATE artists SET musicbrainz_artist_id = ? WHERE id = ?;", &m_lastError);
        if (!update) return 0;
        SqlUtil::bindText(*update, 1, artistId);
        update->bind(2, id);
        if (!SqlUtil::execStmt(*update, &m_lastError)) {
            return 0;
        }
    }
    if (id == 0) {
        auto insert = SqlUtil::prepare(m_db, "INSERT INTO artists(name, sort_name, musicbrainz_artist_id) VALUES(?, ?, ?);", &m_lastError);
        if (!insert) return 0;
        SqlUtil::bindText(*insert, 1, safeName);
        SqlUtil::bindNullableText(*insert, 2, sortName);
        SqlUtil::bindNullableText(*insert, 3, artistId);
        if (!SqlUtil::execStmt(*insert, &m_lastError)) {
            return 0;
        }
        id = m_db.lastInsertRowId();
    }
    if (m_scanSession) {
        m_artistIdCache[cacheKey] = id;
    }
    return id;
}

std::int64_t Database::upsertAlbum(const Track &track, std::int64_t albumArtistId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertAlbum");
    const std::string trimmed = muzaiten::native::trimUnicode(track.albumTitle);
    const std::string title = trimmed.empty() ? std::string("[unknown album]") : trimmed;
    std::string cacheKey;
    if (m_scanSession) {
        cacheKey = std::to_string(albumArtistId) + '\x1f' + title;
        const auto cached = m_albumIdCache.find(cacheKey);
        if (cached != m_albumIdCache.end()
            && (track.musicBrainz.releaseGroupId.empty() || cached->second.releaseGroupId == track.musicBrainz.releaseGroupId)) {
            return cached->second.id;
        }
    }
    std::int64_t id = 0;
    std::string releaseGroupId;
    {
        auto select = SqlUtil::prepare(m_db, "SELECT id, musicbrainz_release_group_id FROM albums WHERE title = ? AND album_artist_id = ? ORDER BY id LIMIT 1;", &m_lastError);
        if (!select) return 0;
        SqlUtil::bindText(*select, 1, title);
        select->bind(2, albumArtistId);
        bool hadError = false;
        if (SqlUtil::stepChecked(*select, &hadError, &m_lastError)) {
            id = select->columnInt64(0);
            releaseGroupId = SqlUtil::columnString(*select, 1);
        } else if (hadError) {
            return 0;
        }
    }
    if (id == 0) {
        auto insert = SqlUtil::prepare(
            m_db,
            "INSERT INTO albums(title, album_artist_id, sort_title, date, original_date, musicbrainz_release_id, musicbrainz_release_group_id, artwork_cache_key) "
            "VALUES(?, ?, NULL, ?, ?, ?, ?, NULL);",
            &m_lastError);
        if (!insert) return 0;
        SqlUtil::bindText(*insert, 1, title);
        insert->bind(2, albumArtistId);
        SqlUtil::bindNullableText(*insert, 3, track.date);
        SqlUtil::bindNullableText(*insert, 4, track.originalDate);
        SqlUtil::bindNullableText(*insert, 5, track.musicBrainz.releaseId);
        SqlUtil::bindNullableText(*insert, 6, track.musicBrainz.releaseGroupId);
        if (!SqlUtil::execStmt(*insert, &m_lastError)) {
            return 0;
        }
        id = m_db.lastInsertRowId();
        releaseGroupId = track.musicBrainz.releaseGroupId;
    } else if (!track.musicBrainz.releaseGroupId.empty() && releaseGroupId != track.musicBrainz.releaseGroupId) {
        // Tagging an album after its first scan reaches the existing row. A file
        // without the tag leaves the stored value alone.
        auto update = SqlUtil::prepare(m_db, "UPDATE albums SET musicbrainz_release_group_id = ? WHERE id = ?;", &m_lastError);
        if (!update) return 0;
        SqlUtil::bindText(*update, 1, track.musicBrainz.releaseGroupId);
        update->bind(2, id);
        if (!SqlUtil::execStmt(*update, &m_lastError)) {
            return 0;
        }
        releaseGroupId = track.musicBrainz.releaseGroupId;
    }
    if (m_scanSession) {
        m_albumIdCache[cacheKey] = {id, std::move(releaseGroupId)};
    }
    return id;
}

bool Database::updateTrackSongIdentityKey(std::int64_t trackId, const std::string &artist, const std::string &title)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::updateTrackSongIdentityKey");
    auto stmt = SqlUtil::prepare(
        m_db,
        "INSERT INTO track_song_identity_keys(track_id, fallback_key) VALUES(?, ?) "
        "ON CONFLICT(track_id) DO UPDATE SET fallback_key=excluded.fallback_key;",
        &m_lastError);
    if (!stmt) return false;
    return updateTrackSongIdentityKey(*stmt, trackId, artist, title);
}

bool Database::updateTrackSongIdentityKey(SqliteStmt &stmt, std::int64_t trackId, const std::string &artist, const std::string &title)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::updateTrackSongIdentityKey");
    if (trackId <= 0) {
        return false;
    }
    stmt.resetAndClear();
    stmt.bind(1, trackId);
    SqlUtil::bindText(stmt, 2, FoldKey::songKey({}, artist, title));
    return SqlUtil::execStmt(stmt, &m_lastError);
}

bool Database::upsertTrack(const Track &track)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertTrack");
    // The scanner copies the artist into an absent album artist, so equal names
    // mean the track artist's ID identifies the album artist too.
    const std::string &albumArtist = track.albumArtistName.empty() ? track.artistName : track.albumArtistName;
    const std::string &albumArtistMbid = track.musicBrainz.albumArtistId.empty() && albumArtist == track.artistName
        ? track.musicBrainz.artistId : track.musicBrainz.albumArtistId;
    const std::int64_t artistId = upsertArtist(albumArtist, {}, albumArtistMbid);
    if (artistId == 0) {
        return false;
    }
    const std::int64_t albumId = upsertAlbum(track, artistId);
    if (albumId == 0) {
        return false;
    }

    std::int64_t trackId = 0;
    {
        auto stmt = SqlUtil::prepare(
            m_db,
            "INSERT INTO tracks(path, parent_dir, filename, title, artist_name, album_artist_name, album_title, album_id, track_number, track_total, disc_number, disc_total, duration_ms, rating_0_100, rating_source, play_count, date, original_date, musicbrainz_recording_id, musicbrainz_track_id, musicbrainz_release_id, file_size, file_mtime, scanned_at, scan_error, sample_rate_hz, bitrate_kbps, channels, codec, bit_depth, title_sort, artist_sort, album_artist_sort, album_sort) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now'), ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
            "ON CONFLICT(path) DO UPDATE SET parent_dir=excluded.parent_dir, filename=excluded.filename, title=excluded.title, artist_name=excluded.artist_name, album_artist_name=excluded.album_artist_name, album_title=excluded.album_title, album_id=excluded.album_id, track_number=excluded.track_number, track_total=excluded.track_total, disc_number=excluded.disc_number, disc_total=excluded.disc_total, duration_ms=excluded.duration_ms, rating_0_100=excluded.rating_0_100, rating_source=excluded.rating_source, play_count=excluded.play_count, date=excluded.date, original_date=excluded.original_date, musicbrainz_recording_id=excluded.musicbrainz_recording_id, musicbrainz_track_id=excluded.musicbrainz_track_id, musicbrainz_release_id=excluded.musicbrainz_release_id, file_size=excluded.file_size, file_mtime=excluded.file_mtime, scanned_at=datetime('now'), scan_error=excluded.scan_error, missing=0, missing_since=NULL, sample_rate_hz=excluded.sample_rate_hz, bitrate_kbps=excluded.bitrate_kbps, channels=excluded.channels, codec=excluded.codec, bit_depth=excluded.bit_depth, title_sort=excluded.title_sort, artist_sort=excluded.artist_sort, album_artist_sort=excluded.album_artist_sort, album_sort=excluded.album_sort, "
            "metadata_scanned=1 "
            "RETURNING id;",
            &m_lastError);
        if (!stmt) return false;
        SqlUtil::bindText(*stmt, 1, track.path);
        SqlUtil::bindText(*stmt, 2, track.parentDir);
        SqlUtil::bindText(*stmt, 3, track.filename);
        SqlUtil::bindText(*stmt, 4, track.title);
        SqlUtil::bindText(*stmt, 5, track.artistName);
        SqlUtil::bindText(*stmt, 6, track.albumArtistName);
        SqlUtil::bindText(*stmt, 7, track.albumTitle);
        stmt->bind(8, albumId);
        stmt->bind(9, track.trackNumber);
        stmt->bind(10, track.trackTotal);
        stmt->bind(11, track.discNumber);
        stmt->bind(12, track.discTotal);
        stmt->bind(13, track.durationMs);
        if (track.rating0To100 >= 0) stmt->bind(14, track.rating0To100); else stmt->bindNull(14);
        SqlUtil::bindText(*stmt, 15, sourceName(track.ratingSource));
        stmt->bind(16, track.playCount);
        SqlUtil::bindNullableText(*stmt, 17, track.date);
        SqlUtil::bindNullableText(*stmt, 18, track.originalDate);
        SqlUtil::bindNullableText(*stmt, 19, track.musicBrainz.recordingId);
        SqlUtil::bindNullableText(*stmt, 20, track.musicBrainz.trackId);
        SqlUtil::bindNullableText(*stmt, 21, track.musicBrainz.releaseId);
        stmt->bind(22, track.fileSize);
        stmt->bind(23, track.fileMtime);
        SqlUtil::bindNullableText(*stmt, 24, track.scanError);
        if (track.sampleRateHz > 0) stmt->bind(25, track.sampleRateHz); else stmt->bindNull(25);
        if (track.bitrateKbps > 0) stmt->bind(26, track.bitrateKbps); else stmt->bindNull(26);
        if (track.channels > 0) stmt->bind(27, track.channels); else stmt->bindNull(27);
        SqlUtil::bindNullableText(*stmt, 28, track.codec);
        if (track.bitDepth > 0) stmt->bind(29, track.bitDepth); else stmt->bindNull(29);
        SqlUtil::bindNullableText(*stmt, 30, track.titleSort);
        SqlUtil::bindNullableText(*stmt, 31, track.artistSort);
        SqlUtil::bindNullableText(*stmt, 32, track.albumArtistSort);
        SqlUtil::bindNullableText(*stmt, 33, track.albumSort);

        bool hadError = false;
        if (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
            trackId = stmt->columnInt64(0);
        }
        if (hadError) return false;
    }

    if (trackId <= 0) {
        if (auto idQuery = SqlUtil::prepare(m_db, "SELECT id FROM tracks WHERE path = ?;", &m_lastError)) {
            SqlUtil::bindText(*idQuery, 1, track.path);
            if (SqlUtil::step(*idQuery, &m_lastError)) {
                trackId = idQuery->columnInt64(0);
            }
        }
    }
    if (trackId <= 0 || !updateTrackSongIdentityKey(trackId, track.artistName, track.title)) {
        return false;
    }

    if (!track.fullMetadataBlob.empty()) {
        {
            auto metaQuery = SqlUtil::prepare(
                m_db,
                "INSERT INTO track_metadata(track_id, format, raw_size, data) VALUES(?, 1, ?, ?) "
                "ON CONFLICT(track_id) DO UPDATE SET format=1, raw_size=excluded.raw_size, data=excluded.data;",
                &m_lastError);
            if (!metaQuery) return false;
            metaQuery->bind(1, trackId);
            metaQuery->bind(2, track.fullMetadataRawSize);
            SqlUtil::bindBlob(*metaQuery, 3, track.fullMetadataBlob);
            if (!SqlUtil::execStmt(*metaQuery, &m_lastError)) {
                return false;
            }
        }

        // Delete-then-insert (not upsert) so genre tags removed on rescan
        // disappear from track_genres instead of lingering.
        const MetadataBlob::FullMetadata meta = MetadataBlob::decode(track.fullMetadataBlob, track.fullMetadataRawSize);
        {
            auto deleteGenres = SqlUtil::prepare(m_db, "DELETE FROM track_genres WHERE track_id = ?;", &m_lastError);
            if (!deleteGenres) return false;
            deleteGenres->bind(1, trackId);
            if (!SqlUtil::execStmt(*deleteGenres, &m_lastError)) {
                return false;
            }
        }
        auto insertGenre = SqlUtil::prepare(
            m_db,
            "INSERT OR IGNORE INTO track_genres(track_id, genre, genre_folded) VALUES(?, ?, ?);",
            &m_lastError);
        if (!insertGenre) return false;
        for (const std::string &genre : GenreTags::fromMetadata(meta)) {
            insertGenre->resetAndClear();
            insertGenre->bind(1, trackId);
            SqlUtil::bindText(*insertGenre, 2, genre);
            SqlUtil::bindText(*insertGenre, 3, GenreTags::folded(genre));
            if (!SqlUtil::execStmt(*insertGenre, &m_lastError)) {
                return false;
            }
        }
    }
    return true;
}

bool Database::insertEnumeratedPlaceholders(const std::vector<Track> &tracks)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::insertEnumeratedPlaceholders");
    if (tracks.empty()) {
        return true;
    }
    if (!beginImmediateTransaction()) {
        return false;
    }
    if (!insertEnumeratedPlaceholdersInTransaction(tracks)) {
        (void)m_db.exec("ROLLBACK;");
        return false;
    }
    if (!SqlUtil::exec(m_db, "COMMIT;", &m_lastError)) {
        // A failed COMMIT leaves the transaction open; end it so the connection
        // can begin the next one.
        (void)m_db.exec("ROLLBACK;");
        return false;
    }
    return true;
}

bool Database::insertEnumeratedPlaceholdersInTransaction(const std::vector<Track> &tracks)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::insertEnumeratedPlaceholdersInTransaction");
    if (tracks.empty()) {
        return true;
    }
    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO tracks(path, parent_dir, filename, title, artist_name, album_artist_name, album_title, "
        "track_number, file_size, file_mtime, scanned_at, metadata_scanned) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now'), 0) "
        "ON CONFLICT(path) DO NOTHING RETURNING id;",
        &m_lastError);
    if (!query) return false;
    // Prepared once per chunk and rebound per row.
    auto identityKey = SqlUtil::prepare(
        m_db,
        "INSERT INTO track_song_identity_keys(track_id, fallback_key) VALUES(?, ?) "
        "ON CONFLICT(track_id) DO UPDATE SET fallback_key=excluded.fallback_key;",
        &m_lastError);
    if (!identityKey) return false;
    for (const Track &track : tracks) {
        query->resetAndClear();
        SqlUtil::bindText(*query, 1, track.path);
        SqlUtil::bindText(*query, 2, track.parentDir);
        SqlUtil::bindText(*query, 3, track.filename);
        SqlUtil::bindText(*query, 4, track.title);
        // Guessed fields are empty unless the path guesser populated them; store
        // NULL so blank placeholders stay isolated from the artist/album browse.
        SqlUtil::bindNullableText(*query, 5, track.artistName);
        SqlUtil::bindNullableText(*query, 6, track.albumArtistName);
        SqlUtil::bindNullableText(*query, 7, track.albumTitle);
        if (track.trackNumber > 0) query->bind(8, track.trackNumber); else query->bindNull(8);
        query->bind(9, track.fileSize);
        query->bind(10, track.fileMtime);
        bool hadError = false;
        if (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            const std::int64_t trackId = query->columnInt64(0);
            query->reset();
            if (!updateTrackSongIdentityKey(*identityKey, trackId, track.artistName, track.title)) {
                return false;
            }
        } else if (hadError) {
            return false;
        }
    }
    return true;
}

std::vector<std::string> Database::enumeratedOnlyPaths(const std::string &parentDir, int limit,
    const std::vector<std::string> &excludedRoots, const std::vector<std::string> &includedRoots) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enumeratedOnlyPaths");
    const auto prefixOf = [](const std::string &root) { return root.ends_with('/') ? root : root + '/'; };
    std::vector<std::string> prefixes;
    std::vector<std::string> paths;
    std::string sql = "SELECT t.path FROM tracks t WHERE t.metadata_scanned = 0 AND t.missing = 0";
    if (!parentDir.empty()) {
        sql += " AND t.parent_dir = ?";
    }
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    for (const std::string &root : excludedRoots) {
        prefixes.push_back(prefixOf(root));
        const std::string excluded = prefixes.back();
        sql += " AND (substr(t.path, 1, length(?)) <> ?";
        for (const std::string &included : includedRoots) {
            if (!included.starts_with(excluded)) continue;
            prefixes.push_back(prefixOf(included));
            sql += " OR substr(t.path, 1, length(?)) = ?";
        }
        sql += ")";
    }
    if (limit > 0) {
        sql += " LIMIT " + std::to_string(limit);
    }
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return paths;
    int bind = 1;
    if (!parentDir.empty()) {
        SqlUtil::bindText(*query, bind++, parentDir);
    }
    for (const std::string &prefix : prefixes) {
        SqlUtil::bindText(*query, bind++, prefix);
        SqlUtil::bindText(*query, bind++, prefix);
    }
    while (SqlUtil::step(*query)) {
        paths.push_back(SqlUtil::columnString(*query, 0));
    }
    return paths;
}

int Database::userRatingCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::userRatingCount");
    auto query = SqlUtil::prepare(m_db, "SELECT COUNT(*) FROM user_track_ratings WHERE rating_0_100 IS NOT NULL");
    return query && SqlUtil::step(*query) ? query->columnInt(0) : 0;
}

int Database::enumeratedOnlyCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enumeratedOnlyCount");
    std::string sql = "SELECT COUNT(*) FROM tracks t WHERE t.metadata_scanned = 0 AND t.missing = 0";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    auto query = SqlUtil::prepare(m_db, sql);
    if (query && SqlUtil::step(*query)) {
        return query->columnInt(0);
    }
    return 0;
}

std::expected<std::unordered_map<std::string, TrackFingerprint>, std::string> Database::trackFingerprints(const std::string &rootPrefix) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackFingerprints");
    std::unordered_map<std::string, TrackFingerprint> fingerprints;
    std::string error;
    auto query = SqlUtil::prepare(
        m_db,
        rootPrefix.empty()
            ? std::string_view("SELECT path, file_mtime, file_size, metadata_scanned, missing FROM tracks;")
            : std::string_view("SELECT path, file_mtime, file_size, metadata_scanned, missing FROM tracks "
                               "WHERE path = ? OR (path >= ? AND path < ?);"),
        &error);
    if (!query) {
        return std::unexpected(error);
    }
    if (!rootPrefix.empty()) {
        // Binary path order puts every descendant between the slash prefix
        // and the same prefix ending in the next ASCII character.
        std::string lower = rootPrefix;
        if (!lower.ends_with('/')) lower.push_back('/');
        std::string upper = lower;
        upper.back() = '0';
        SqlUtil::bindText(*query, 1, rootPrefix);
        SqlUtil::bindText(*query, 2, lower);
        SqlUtil::bindText(*query, 3, upper);
    }
    bool hadError = false;
    while (SqlUtil::stepChecked(*query, &hadError, &error)) {
        TrackFingerprint fingerprint;
        fingerprint.mtime = query->columnInt64(1);
        fingerprint.size = query->columnInt64(2);
        fingerprint.metadataScanned = query->columnInt(3) != 0;
        fingerprint.missing = query->columnInt(4) != 0;
        fingerprints[SqlUtil::columnString(*query, 0)] = fingerprint;
    }
    if (hadError) {
        return std::unexpected(error);
    }
    return fingerprints;
}

int Database::markTracksMissing(const std::vector<std::string> &paths)
{
    const auto changed = setTracksMissing(paths, true);
    return changed ? static_cast<int>(changed->size()) : -1;
}

std::optional<std::vector<std::string>> Database::setTracksMissing(const std::vector<std::string> &paths, bool missing)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setTracksMissing");
    std::vector<std::string> changed;
    if (paths.empty()) return changed;

    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return std::nullopt;
    constexpr std::size_t chunkSize = 500;
    const std::string update = missing
        ? "UPDATE tracks SET missing=1, missing_since=datetime('now') WHERE missing=0"
        : "UPDATE tracks SET missing=0, missing_since=NULL WHERE missing=1";
    for (std::size_t start = 0; start < paths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, paths.size() - start);
        auto query = SqlUtil::prepare(
            m_db,
            update + " AND path IN (" + SqlUtil::sqlPlaceholders(count) + ") RETURNING path",
            &m_lastError);
        if (!query) return std::nullopt;
        for (std::size_t i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, paths[start + i]);
        }
        bool hadError = false;
        while (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            changed.push_back(SqlUtil::columnString(*query, 0));
        }
        if (hadError) return std::nullopt;
    }
    if (!transaction.commit()) return std::nullopt;
    return changed;
}

std::vector<std::string> Database::missingTrackPaths() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::missingTrackPaths");
    std::vector<std::string> paths;
    auto query = SqlUtil::prepare(m_db, "SELECT path FROM tracks WHERE missing = 1 ORDER BY path;");
    if (!query) return paths;
    while (SqlUtil::step(*query)) {
        paths.push_back(SqlUtil::columnString(*query, 0));
    }
    return paths;
}

std::vector<Database::TrackMatchRow> Database::trackMatchRows() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackMatchRows");
    std::vector<TrackMatchRow> rows;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT path, artist_name, title, musicbrainz_recording_id FROM tracks WHERE missing = 0;");
    if (!query) return rows;
    while (SqlUtil::step(*query)) {
        rows.emplace_back(SqlUtil::columnString(*query, 0), SqlUtil::columnString(*query, 1),
                          SqlUtil::columnString(*query, 2), SqlUtil::columnString(*query, 3));
    }
    return rows;
}

std::vector<Database::TrackMatchRow> Database::trackMatchRowsForIdentityKeys(
    const std::vector<std::string> &paths,
    const std::vector<std::string> &recordingMbids,
    const std::vector<std::string> &fallbackKeys) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackMatchRowsForIdentityKeys");
    std::vector<TrackMatchRow> rows;
    std::unordered_set<std::string> seenPaths;
    constexpr std::size_t kChunk = 500;

    const auto appendMatches = [this, &rows, &seenPaths, kChunk](const std::vector<std::string> &rawValues,
                                                                 std::string_view join,
                                                                 std::string_view valueExpression,
                                                                 std::string_view extraPredicate) {
        std::vector<std::string> values;
        std::unordered_set<std::string> seenVal;
        values.reserve(rawValues.size());
        for (const std::string &v : rawValues) {
            if (!v.empty() && seenVal.insert(v).second) values.push_back(v);
        }
        for (std::size_t start = 0; start < values.size(); start += kChunk) {
            const std::size_t count = std::min(kChunk, values.size() - start);
            std::string sql =
                "SELECT t.path, t.artist_name, t.title, t.musicbrainz_recording_id "
                "FROM tracks t " + std::string(join) + " WHERE +t.missing = 0 AND "
                + std::string(valueExpression) + " IN (" + SqlUtil::sqlPlaceholders(count) + ")";
            if (!extraPredicate.empty()) {
                sql += " AND " + std::string(extraPredicate);
            }
            auto query = SqlUtil::prepare(m_db, sql);
            if (!query) continue;
            for (std::size_t i = 0; i < count; ++i) {
                SqlUtil::bindText(*query, static_cast<int>(i) + 1, values[start + i]);
            }
            while (SqlUtil::step(*query)) {
                const std::string path = SqlUtil::columnString(*query, 0);
                if (!seenPaths.insert(path).second) {
                    continue;
                }
                rows.emplace_back(path, SqlUtil::columnString(*query, 1), SqlUtil::columnString(*query, 2),
                                  SqlUtil::columnString(*query, 3));
            }
        }
    };

    appendMatches(paths, {}, "t.path", {});
    appendMatches(recordingMbids, {}, "t.musicbrainz_recording_id", {});
    appendMatches(fallbackKeys,
                  "JOIN track_song_identity_keys i ON i.track_id = t.id",
                  "i.fallback_key",
                  "(t.musicbrainz_recording_id IS NULL OR t.musicbrainz_recording_id = '')");
    return rows;
}

int Database::removeMissingTracks()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeMissingTracks");
    if (!SqlUtil::exec(m_db, "DELETE FROM tracks WHERE missing = 1;", &m_lastError)) {
        return -1;
    }
    return m_db.changes();
}

std::optional<std::vector<std::string>> Database::removeMissingTracks(const std::vector<std::string> &paths)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeMissingTracks");
    std::vector<std::string> removed;
    if (paths.empty()) return removed;

    std::vector<std::string> uniquePaths;
    std::unordered_set<std::string> seen;
    uniquePaths.reserve(paths.size());
    for (const std::string &p : paths) {
        if (seen.insert(p).second) uniquePaths.push_back(p);
    }

    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return std::nullopt;
    constexpr std::size_t chunkSize = 500;
    for (std::size_t start = 0; start < uniquePaths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, uniquePaths.size() - start);
        auto query = SqlUtil::prepare(
            m_db,
            "DELETE FROM tracks WHERE missing = 1 AND path IN (" + SqlUtil::sqlPlaceholders(count) + ") RETURNING path",
            &m_lastError);
        if (!query) return std::nullopt;
        for (std::size_t i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, uniquePaths[start + i]);
        }
        bool hadError = false;
        while (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            removed.push_back(SqlUtil::columnString(*query, 0));
        }
        if (hadError) return std::nullopt;
    }
    if (!transaction.commit()) return std::nullopt;
    return removed;
}

int Database::missingTrackCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::missingTrackCount");
    auto query = SqlUtil::prepare(m_db, "SELECT COUNT(*) FROM tracks WHERE missing = 1;");
    if (query && SqlUtil::step(*query)) {
        return query->columnInt(0);
    }
    return 0;
}

MetadataBlob::FullMetadata Database::fullMetadata(const std::string &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::fullMetadata");
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT m.raw_size, m.data FROM track_metadata m JOIN tracks t ON t.id = m.track_id WHERE t.path = ?;");
    if (!query) return {};
    SqlUtil::bindText(*query, 1, path);
    if (SqlUtil::step(*query)) {
        const std::int64_t rawSize = query->columnInt64(0);
        const auto blob = SqlUtil::columnBytes(*query, 1);
        return MetadataBlob::decode(blob, rawSize);
    }
    return {};
}

std::vector<std::string> Database::genresForTrack(const std::string &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genresForTrack");
    std::vector<std::string> genres;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT g.genre FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE t.path = ? ORDER BY g.genre_folded;");
    if (!query) return genres;
    SqlUtil::bindText(*query, 1, path);
    while (SqlUtil::step(*query)) {
        genres.push_back(SqlUtil::columnString(*query, 0));
    }
    return genres;
}

std::unordered_map<std::string, int> Database::genreTrackCounts(int *taggedTrackTotal) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreTrackCounts");
    std::unordered_map<std::string, int> counts;
    std::string sql = "FROM track_genres g JOIN tracks t ON t.id = g.track_id WHERE t.missing = 0";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    // track_genres' primary key is (track_id, genre_folded), so COUNT(*) per
    // genre_folded is already a distinct-track count.
    if (auto query = SqlUtil::prepare(m_db, "SELECT g.genre_folded, COUNT(*) " + sql + " GROUP BY g.genre_folded")) {
        while (SqlUtil::step(*query)) {
            counts[SqlUtil::columnString(*query, 0)] = query->columnInt(1);
        }
    }
    if (taggedTrackTotal != nullptr) {
        *taggedTrackTotal = 0;
        if (auto totalQuery = SqlUtil::prepare(m_db, "SELECT COUNT(DISTINCT g.track_id) " + sql);
            totalQuery && SqlUtil::step(*totalQuery)) {
            *taggedTrackTotal = totalQuery->columnInt(0);
        }
    }
    return counts;
}

std::vector<std::pair<std::string, int>> Database::genreCountsForArtist(const std::string &albumArtist) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreCountsForArtist");
    std::vector<std::pair<std::string, int>> counts;
    if (albumArtist.empty()) {
        return counts;
    }

    std::string sql =
        "SELECT g.genre_folded, COUNT(*) "
        "FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE t.album_artist_name = ? AND +t.missing = 0 AND "
        + visibleTrackPredicate("t", m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " GROUP BY g.genre_folded ORDER BY COUNT(*) DESC, g.genre_folded";

    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return counts;
    SqlUtil::bindText(*query, 1, albumArtist);
    while (SqlUtil::step(*query)) {
        counts.emplace_back(SqlUtil::columnString(*query, 0), query->columnInt(1));
    }
    return counts;
}

std::vector<std::string> Database::sampleArtistsForGenre(const std::string &folded, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::sampleArtistsForGenre");
    std::vector<std::string> artists;
    if (folded.empty() || limit <= 0) {
        return artists;
    }

    std::string sql =
        "SELECT DISTINCT t.artist_name "
        "FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE g.genre_folded = ? AND t.artist_name IS NOT NULL AND t.artist_name <> '' AND t.missing = 0";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " ORDER BY t.artist_name COLLATE NOCASE, t.artist_name LIMIT ?";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return artists;
    SqlUtil::bindText(*query, 1, folded);
    query->bind(2, limit);
    while (SqlUtil::step(*query)) {
        artists.push_back(SqlUtil::columnString(*query, 0));
    }
    return artists;
}

std::unordered_map<std::string, std::string> Database::genreAliases() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreAliases");
    std::unordered_map<std::string, std::string> aliases;
    if (auto query = SqlUtil::prepare(m_db, "SELECT alias_folded, canonical_folded FROM genre_aliases;")) {
        while (SqlUtil::step(*query)) {
            aliases[SqlUtil::columnString(*query, 0)] = SqlUtil::columnString(*query, 1);
        }
    }
    return aliases;
}

bool Database::setGenreAlias(const std::string &alias, const std::string &canonical)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setGenreAlias");
    const std::string aliasFolded = GenreTags::folded(alias);
    const std::string canonicalFolded = GenreTags::folded(canonical);
    if (aliasFolded.empty() || canonicalFolded.empty()) {
        m_lastError = "Genre alias and canonical genre are required";
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO genre_aliases(alias_folded, canonical_folded, updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(alias_folded) DO UPDATE SET canonical_folded=excluded.canonical_folded, updated_at=datetime('now');",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, aliasFolded);
    SqlUtil::bindText(*query, 2, canonicalFolded);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::removeGenreAlias(const std::string &alias)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeGenreAlias");
    const std::string aliasFolded = GenreTags::folded(alias);
    if (aliasFolded.empty()) {
        m_lastError = "Genre alias is required";
        return false;
    }

    auto query = SqlUtil::prepare(m_db, "DELETE FROM genre_aliases WHERE alias_folded = ?;", &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, aliasFolded);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::unordered_set<std::string> Database::ignoredRadioGenres() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::ignoredRadioGenres");
    std::unordered_set<std::string> ignored;
    if (auto query = SqlUtil::prepare(m_db, "SELECT genre_folded FROM radio_ignored_genres;")) {
        while (SqlUtil::step(*query)) {
            ignored.insert(SqlUtil::columnString(*query, 0));
        }
    }
    return ignored;
}

bool Database::setRadioGenreIgnored(const std::string &genreFolded, bool ignored)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setRadioGenreIgnored");
    const std::string folded = GenreTags::folded(genreFolded);
    if (folded.empty()) {
        m_lastError = "Genre is required";
        return false;
    }

    const std::string_view sql = ignored
        ? "INSERT INTO radio_ignored_genres(genre_folded, updated_at) VALUES(?, datetime('now')) "
          "ON CONFLICT(genre_folded) DO UPDATE SET updated_at=datetime('now');"
        : "DELETE FROM radio_ignored_genres WHERE genre_folded = ?;";
    auto query = SqlUtil::prepare(m_db, sql, &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, folded);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::vector<Artist> Database::albumArtists() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::albumArtists");
    std::vector<Artist> artists;
    std::string sql = "SELECT album_artist_name, COUNT(DISTINCT album_title) FROM tracks t WHERE t.missing = 0 AND "
        + visibleTrackPredicate("t", m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " GROUP BY album_artist_name ORDER BY lower(album_artist_name)";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return artists;
    while (SqlUtil::step(*query)) {
        Artist artist;
        artist.name = SqlUtil::columnString(*query, 0);
        artist.albumCount = query->columnInt(1);
        artists.push_back(std::move(artist));
    }
    return artists;
}

std::vector<Album> Database::albumsForArtist(const std::string &albumArtist) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::albumsForArtist");
    std::vector<Album> albums;
    const std::string effectiveTrackRating = effectiveRatingSql("t.rating_0_100", "utr.rating_0_100", "p.status");
    const std::string rootClause = hasScanRoots(m_db)
        ? ("AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots()))
        : std::string();
    const std::string excludedClause = prepareExclusionFilter()
        ? " AND mzt_path_excluded(t.path) = 0"
        : std::string();
    const std::string sql =
        "SELECT t.album_title, MIN(t.date), COUNT(*), "
        "AVG(" + effectiveTrackRating + "), "
        "COUNT(" + effectiveTrackRating + "), "
        "MIN(t.parent_dir), uar.rating_0_100, "
        "MIN(t.original_date), MAX(t.file_mtime) "
        "FROM tracks t "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "LEFT JOIN user_album_ratings uar ON uar.album_artist_name = t.album_artist_name AND uar.album_title = t.album_title "
        "WHERE t.album_artist_name = ? AND +t.missing = 0 AND " + visibleTrackPredicate("t", m_showGuessedPlaceholders)
        + " " + rootClause + excludedClause + " "
        "GROUP BY t.album_title, uar.rating_0_100";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return albums;
    SqlUtil::bindText(*query, 1, albumArtist);
    while (SqlUtil::step(*query)) {
        Album album;
        album.title = SqlUtil::columnString(*query, 0);
        album.albumArtistName = albumArtist;
        album.date = SqlUtil::columnString(*query, 1);
        album.trackCount = query->columnInt(2);
        album.averageRating0To100 = query->columnIsNull(3) ? -1 : query->columnInt(3);
        album.knownRatingCount = query->columnInt(4);
        album.representativeDir = SqlUtil::columnString(*query, 5);
        album.hasUserRating = !query->columnIsNull(6);
        album.effectiveRating0To100 = album.hasUserRating ? query->columnInt(6) : album.averageRating0To100;
        album.originalDate = SqlUtil::columnString(*query, 7);
        album.addedMtime = query->columnInt64(8);
        albums.push_back(std::move(album));
    }
    return albums;
}

std::vector<Database::AlbumWithPath> Database::allAlbumsWithRepresentativePath() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allAlbumsWithRepresentativePath");
    std::vector<AlbumWithPath> albums;
    const std::string effectiveTrackRating = effectiveRatingSql("t.rating_0_100", "utr.rating_0_100", "p.status");
    const std::string rootClause = hasScanRoots(m_db)
        ? ("AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots()))
        : std::string();
    const std::string excludedClause = prepareExclusionFilter()
        ? " AND mzt_path_excluded(t.path) = 0"
        : std::string();
    const std::string sql =
        "SELECT t.album_artist_name, t.album_title, MIN(t.date), COUNT(*), "
        "AVG(" + effectiveTrackRating + "), "
        "COUNT(" + effectiveTrackRating + "), "
        "MIN(t.parent_dir), uar.rating_0_100, "
        "MIN(t.original_date), MAX(t.file_mtime), MIN(t.path) "
        "FROM tracks t "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "LEFT JOIN user_album_ratings uar ON uar.album_artist_name = t.album_artist_name AND uar.album_title = t.album_title "
        "WHERE t.missing = 0 AND " + visibleTrackPredicate("t", m_showGuessedPlaceholders)
        + " " + rootClause + excludedClause + " "
        "GROUP BY t.album_artist_name, t.album_title, uar.rating_0_100";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return albums;
    while (SqlUtil::step(*query)) {
        AlbumWithPath row;
        row.album.albumArtistName = SqlUtil::columnString(*query, 0);
        row.album.title = SqlUtil::columnString(*query, 1);
        row.album.date = SqlUtil::columnString(*query, 2);
        row.album.trackCount = query->columnInt(3);
        row.album.averageRating0To100 = query->columnIsNull(4) ? -1 : query->columnInt(4);
        row.album.knownRatingCount = query->columnInt(5);
        row.album.representativeDir = SqlUtil::columnString(*query, 6);
        row.album.hasUserRating = !query->columnIsNull(7);
        row.album.effectiveRating0To100 = row.album.hasUserRating ? query->columnInt(7) : row.album.averageRating0To100;
        row.album.originalDate = SqlUtil::columnString(*query, 8);
        row.album.addedMtime = query->columnInt64(9);
        row.representativePath = SqlUtil::columnString(*query, 10);
        albums.push_back(std::move(row));
    }
    return albums;
}

std::vector<Track> Database::tracksForArtist(const std::string &albumArtist, const std::string &albumTitleFilter) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForArtist");
    return tracksForArtist(albumArtist,
                           albumTitleFilter.empty() ? std::vector<std::string>{} : std::vector<std::string>{albumTitleFilter});
}

std::vector<Track> Database::tracksForArtist(const std::string &albumArtist, const std::vector<std::string> &albumTitleFilters) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForArtist");
    const auto filters = nonEmptyFilters(albumTitleFilters);

    std::vector<Track> tracks;
    std::string sql = trackSelectPrefix()
        + "WHERE t.album_artist_name = ? AND +t.missing = 0 AND "
        + visibleTrackPredicate("t", m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    if (!filters.empty()) {
        sql += " AND t.album_title IN (" + SqlUtil::sqlPlaceholders(filters.size()) + ")";
    }
    sql += " ORDER BY lower(t.album_title), t.disc_number, t.track_number, lower(t.title)";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    int bindIdx = 1;
    SqlUtil::bindText(*query, bindIdx++, albumArtist);
    for (const std::string &filter : filters) {
        SqlUtil::bindText(*query, bindIdx++, filter);
    }
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

std::vector<Track> Database::allTracks(const std::vector<std::string> &albumTitleFilters) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allTracks");
    const auto filters = nonEmptyFilters(albumTitleFilters);

    std::vector<Track> tracks;
    std::string sql = trackSelectPrefix()
        + "WHERE t.missing = 0 AND "
        + visibleTrackPredicate("t", m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    if (!filters.empty()) {
        sql += " AND t.album_title IN (" + SqlUtil::sqlPlaceholders(filters.size()) + ")";
    }
    sql += " ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title)";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    int bindIdx = 1;
    for (const std::string &filter : filters) {
        SqlUtil::bindText(*query, bindIdx++, filter);
    }
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

Track Database::trackForPath(const std::string &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackForPath");
    auto query = SqlUtil::prepare(m_db, trackSelectPrefix() + "WHERE t.path = ?");
    if (!query) return {};
    SqlUtil::bindText(*query, 1, path);
    if (!SqlUtil::step(*query)) {
        return {};
    }
    return readTrackRow(*query);
}

std::vector<Track> Database::tracksForPaths(const std::vector<std::string> &paths) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForPaths");
    std::unordered_map<std::string, Track> found;
    std::vector<std::string> uniquePaths;
    std::unordered_set<std::string> seen;
    for (const auto &path : paths) {
        if (!path.empty() && seen.insert(path).second) {
            uniquePaths.push_back(path);
        }
    }
    constexpr std::size_t chunkSize = 500;
    for (std::size_t start = 0; start < uniquePaths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, uniquePaths.size() - start);
        auto query = SqlUtil::prepare(
            m_db,
            trackSelectPrefix() + "WHERE t.path IN (" + SqlUtil::sqlPlaceholders(count) + ")",
            &m_lastError);
        if (!query) return {};
        for (std::size_t i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, uniquePaths[start + i]);
        }
        bool hadError = false;
        while (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            Track track = readTrackRow(*query);
            const std::string key = track.path;
            found[key] = std::move(track);
        }
        if (hadError) return {};
    }
    std::vector<Track> result;
    result.reserve(paths.size());
    for (const auto &path : paths) {
        const auto it = found.find(path);
        result.push_back(it != found.end() ? it->second : Track{});
    }
    return result;
}

void Database::enrichTrackForStatus(Track &track) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enrichTrackForStatus");
    if (track.path.empty()) {
        return;
    }
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT track_total, disc_total, rating_source, sample_rate_hz, bitrate_kbps, channels, codec, bit_depth, "
        "title_sort, artist_sort, album_artist_sort, album_sort, "
        "musicbrainz_recording_id, musicbrainz_track_id, musicbrainz_release_id "
        "FROM tracks WHERE path = ?;");
    if (!query) return;
    SqlUtil::bindText(*query, 1, track.path);
    if (!SqlUtil::step(*query)) {
        return;
    }
    track.trackTotal = query->columnInt(0);
    track.discTotal = query->columnInt(1);
    track.ratingSource = sourceFromName(SqlUtil::columnString(*query, 2));
    track.sampleRateHz = query->columnInt(3);
    track.bitrateKbps = query->columnInt(4);
    track.channels = query->columnInt(5);
    track.codec = SqlUtil::columnString(*query, 6);
    track.bitDepth = query->columnInt(7);
    track.titleSort = SqlUtil::columnString(*query, 8);
    track.artistSort = SqlUtil::columnString(*query, 9);
    track.albumArtistSort = SqlUtil::columnString(*query, 10);
    track.albumSort = SqlUtil::columnString(*query, 11);
    track.musicBrainz.recordingId = SqlUtil::columnString(*query, 12);
    track.musicBrainz.trackId = SqlUtil::columnString(*query, 13);
    track.musicBrainz.releaseId = SqlUtil::columnString(*query, 14);
}

std::vector<Track> Database::searchTracksLike(const std::string &text, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::searchTracksLike");
    std::vector<Track> tracks;
    const std::string needle = muzaiten::native::trimUnicode(text);
    if (needle.empty() || limit <= 0) {
        return tracks;
    }

    std::string sql = trackSelectPrefix()
        + "WHERE t.missing = 0 AND (t.title LIKE ? ESCAPE '\\' OR t.artist_name LIKE ? ESCAPE '\\' "
          "OR t.album_artist_name LIKE ? ESCAPE '\\' OR t.album_title LIKE ? ESCAPE '\\' OR t.filename LIKE ? ESCAPE '\\')";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title) "
           "LIMIT ?";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    const std::string pattern = "%" + SqlUtil::likeEscaped(needle) + "%";
    for (int i = 1; i <= 5; ++i) {
        SqlUtil::bindText(*query, i, pattern);
    }
    query->bind(6, limit);
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

bool Database::setUserTrackRating(const std::string &trackPath, int rating0To100)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setUserTrackRating");
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        m_lastError = "Invalid rating";
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(track_path) DO UPDATE SET rating_0_100=excluded.rating_0_100, updated_at=datetime('now');",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    query->bind(2, normalized);
    return SqlUtil::execStmt(*query, &m_lastError);
}

Database::TrackRatingSnapshot Database::trackRatingSnapshot(const std::string &trackPath) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackRatingSnapshot");
    TrackRatingSnapshot snapshot;
    if (!m_db.isOpen() || trackPath.empty()) {
        return snapshot;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "SELECT t.rating_0_100, utr.rating_0_100, p.status, t.musicbrainz_recording_id "
        "FROM tracks t "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE t.path = ?;");
    if (!query) return snapshot;
    SqlUtil::bindText(*query, 1, trackPath);
    if (!SqlUtil::step(*query)) {
        return snapshot;
    }

    snapshot.found = true;
    const int scannedRating = query->columnIsNull(0) ? -1 : query->columnInt(0);
    snapshot.hasUserRating = !query->columnIsNull(1);
    snapshot.userRating0To100 = snapshot.hasUserRating ? query->columnInt(1) : -1;
    snapshot.effectiveRating0To100 = LegacyRating::effective(scannedRating,
                                                             snapshot.hasUserRating,
                                                             snapshot.userRating0To100,
                                                             SqlUtil::columnString(*query, 2));
    snapshot.mbRecordingId = SqlUtil::columnString(*query, 3);
    return snapshot;
}

bool Database::clearUserTrackRating(const std::string &trackPath)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearUserTrackRating");
    auto query = SqlUtil::prepare(m_db, "DELETE FROM user_track_ratings WHERE track_path = ?;", &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::setTrackFlag(const std::string &trackPath, TrackFlag flag, bool on)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setTrackFlag");
    if (trackPath.empty()) {
        m_lastError = "Track path is required";
        return false;
    }
    const std::string column = trackFlagColumn(flag);
    if (column.empty()) {
        m_lastError = "Invalid track flag";
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO user_track_flags(track_path, " + column + ", updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(track_path) DO UPDATE SET " + column + "=excluded." + column + ", updated_at=datetime('now')",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    query->bind(2, on ? 1 : 0);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::trackFlag(const std::string &trackPath, TrackFlag flag) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackFlag");
    const std::string column = trackFlagColumn(flag);
    if (trackPath.empty() || column.empty()) {
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "SELECT " + column + " FROM user_track_flags WHERE track_path = ?");
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    if (!SqlUtil::step(*query)) {
        return false;
    }
    return query->columnInt(0) != 0;
}

std::unordered_set<std::string> Database::flaggedPaths(TrackFlag flag) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::flaggedPaths");
    std::unordered_set<std::string> paths;
    const std::string column = trackFlagColumn(flag);
    if (column.empty()) {
        return paths;
    }

    if (auto query = SqlUtil::prepare(m_db, "SELECT track_path FROM user_track_flags WHERE " + column + " <> 0")) {
        while (SqlUtil::step(*query)) {
            paths.insert(SqlUtil::columnString(*query, 0));
        }
    }
    return paths;
}

bool Database::setPendingTrackRatingWrite(const std::string &trackPath, int rating0To100, const std::string &status, const std::string &lastError)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setPendingTrackRatingWrite");
    const bool validStatus = status == "pending" || status == "synced"
        || status == "blocked_no_writable_path" || status == "failed";
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0 || !validStatus) {
        m_lastError = "Invalid pending rating write";
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO pending_track_rating_writes(track_path, rating_0_100, status, last_error, updated_at) VALUES(?, ?, ?, ?, datetime('now')) "
        "ON CONFLICT(track_path) DO UPDATE SET rating_0_100=excluded.rating_0_100, status=excluded.status, last_error=excluded.last_error, updated_at=datetime('now');",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    query->bind(2, normalized);
    SqlUtil::bindText(*query, 3, status);
    SqlUtil::bindNullableText(*query, 4, lastError);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::clearPendingTrackRatingWrite(const std::string &trackPath, int expectedRating)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearPendingTrackRatingWrite");
    auto query = SqlUtil::prepare(
        m_db,
        "DELETE FROM pending_track_rating_writes WHERE track_path = ? AND (? < 0 OR rating_0_100 = ?);",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    query->bind(2, expectedRating);
    query->bind(3, expectedRating);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::recordRatingWriteFailure(const std::string &trackPath, int expectedRating,
                                        const std::string &status, const std::string &error)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::recordRatingWriteFailure");
    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO pending_track_rating_writes(track_path, rating_0_100, status, last_error, updated_at) "
        "SELECT ?, ?, ?, ?, datetime('now') WHERE EXISTS ("
        "SELECT 1 FROM user_track_ratings WHERE track_path = ? AND rating_0_100 = ?) "
        "ON CONFLICT(track_path) DO UPDATE SET status=excluded.status, last_error=excluded.last_error, updated_at=excluded.updated_at "
        "WHERE pending_track_rating_writes.rating_0_100 = excluded.rating_0_100;",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    query->bind(2, expectedRating);
    SqlUtil::bindText(*query, 3, status);
    SqlUtil::bindNullableText(*query, 4, error);
    SqlUtil::bindText(*query, 5, trackPath);
    query->bind(6, expectedRating);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::vector<Track> Database::tracksWithUserRatings() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksWithUserRatings");
    std::vector<Track> tracks;
    auto query = SqlUtil::prepare(
        m_db,
        std::string("SELECT ") + kTrackSelectColumns
            + " FROM user_track_ratings utr JOIN tracks t ON t.path = utr.track_path "
              "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
              "ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title)");
    if (!query) return tracks;
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

std::vector<Track> Database::tracksWithPendingRatingWrites() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksWithPendingRatingWrites");
    std::vector<Track> tracks;
    auto query = SqlUtil::prepare(
        m_db,
        std::string("SELECT ") + kTrackSelectColumns + ", p.rating_0_100 "
            "FROM pending_track_rating_writes p JOIN tracks t ON t.path = p.track_path "
            "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
            "WHERE p.status IN (" + kRatingOverlayStatusesSql + ") "
            "ORDER BY p.updated_at ASC");
    if (!query) return tracks;
    while (SqlUtil::step(*query)) {
        Track track = readTrackRow(*query);
        track.hasUserRating = true;
        track.effectiveRating0To100 = query->columnInt(kTrackSelectColumnCount);
        tracks.push_back(std::move(track));
    }
    return tracks;
}

bool Database::updateScannedTrackRating(const std::string &trackPath, int rating0To100, Rating::Source source, std::int64_t fileSize, std::int64_t fileMtime)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::updateScannedTrackRating");
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        m_lastError = "Invalid scanned rating";
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "UPDATE tracks SET rating_0_100 = ?, rating_source = ?, file_size = ?, file_mtime = ?, scanned_at = datetime('now') WHERE path = ?;",
        &m_lastError);
    if (!query) return false;
    query->bind(1, normalized);
    SqlUtil::bindText(*query, 2, sourceName(source));
    query->bind(3, fileSize);
    query->bind(4, fileMtime);
    SqlUtil::bindText(*query, 5, trackPath);
    if (!SqlUtil::execStmt(*query, &m_lastError)) {
        return false;
    }
    return m_db.changes() > 0;
}

bool Database::setUserAlbumRating(const std::string &albumArtistName, const std::string &albumTitle, int rating0To100)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setUserAlbumRating");
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        m_lastError = "Invalid rating";
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO user_album_ratings(album_artist_name, album_title, rating_0_100, updated_at) VALUES(?, ?, ?, datetime('now')) "
        "ON CONFLICT(album_artist_name, album_title) DO UPDATE SET rating_0_100=excluded.rating_0_100, updated_at=datetime('now');",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, albumArtistName);
    SqlUtil::bindText(*query, 2, albumTitle);
    query->bind(3, normalized);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::clearUserAlbumRating(const std::string &albumArtistName, const std::string &albumTitle)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearUserAlbumRating");
    auto query = SqlUtil::prepare(
        m_db,
        "DELETE FROM user_album_ratings WHERE album_artist_name = ? AND album_title = ?;",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, albumArtistName);
    SqlUtil::bindText(*query, 2, albumTitle);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::vector<Database::RadioWeightProfile> Database::radioWeightProfiles() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioWeightProfiles");
    std::vector<RadioWeightProfile> profiles;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT name, weights_json, updated_at FROM radio_weight_profiles ORDER BY name COLLATE NOCASE ASC;");
    if (!query) return profiles;
    while (SqlUtil::step(*query)) {
        profiles.push_back({
            SqlUtil::columnString(*query, 0),
            SqlUtil::columnString(*query, 1),
            SqlUtil::columnString(*query, 2),
        });
    }
    return profiles;
}

std::string Database::radioWeightProfile(const std::string &name) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioWeightProfile");
    auto query = SqlUtil::prepare(m_db, "SELECT weights_json FROM radio_weight_profiles WHERE name = ?;");
    if (!query) return {};
    SqlUtil::bindText(*query, 1, name);
    if (!SqlUtil::step(*query)) {
        return {};
    }
    return SqlUtil::columnString(*query, 0);
}

bool Database::saveRadioWeightProfile(const std::string &name, const std::string &weightsJson)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::saveRadioWeightProfile");
    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO radio_weight_profiles(name, weights_json, updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(name) DO UPDATE SET weights_json=excluded.weights_json, updated_at=datetime('now');",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, name);
    SqlUtil::bindText(*query, 2, weightsJson);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::removeRadioWeightProfile(const std::string &name)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeRadioWeightProfile");
    auto query = SqlUtil::prepare(m_db, "DELETE FROM radio_weight_profiles WHERE name = ?;", &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, name);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::string Database::contentGroupPin(std::int64_t groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::contentGroupPin");
    auto query = SqlUtil::prepare(m_db, "SELECT pinned_path FROM content_group_pins WHERE content_group_id = ?;");
    if (!query) return {};
    query->bind(1, groupId);
    if (SqlUtil::step(*query)) {
        return SqlUtil::columnString(*query, 0);
    }
    return {};
}

std::unordered_map<std::int64_t, std::string> Database::contentGroupPins() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::contentGroupPins");
    std::unordered_map<std::int64_t, std::string> pins;
    if (auto query = SqlUtil::prepare(m_db, "SELECT content_group_id, pinned_path FROM content_group_pins;")) {
        while (SqlUtil::step(*query)) {
            pins[query->columnInt64(0)] = SqlUtil::columnString(*query, 1);
        }
    }
    return pins;
}

bool Database::setContentGroupPin(std::int64_t groupId, const std::string &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setContentGroupPin");
    if (m_rejectContentGroupPinWrites) {
        m_lastError = "Legacy content-group pin writes are disabled while Core is active";
        return false;
    }
    if (groupId < 0 || path.empty()) {
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO content_group_pins(content_group_id, pinned_path, updated_at) "
        "VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(content_group_id) DO UPDATE SET "
        "pinned_path = excluded.pinned_path, updated_at = excluded.updated_at;",
        &m_lastError);
    if (!query) return false;
    query->bind(1, groupId);
    SqlUtil::bindText(*query, 2, path);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::removeContentGroupPin(std::int64_t groupId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeContentGroupPin");
    if (m_rejectContentGroupPinWrites) {
        m_lastError = "Legacy content-group pin writes are disabled while Core is active";
        return false;
    }
    auto query = SqlUtil::prepare(m_db, "DELETE FROM content_group_pins WHERE content_group_id = ?;", &m_lastError);
    if (!query) return false;
    query->bind(1, groupId);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::string Database::setting(const std::string &key, const std::string &fallback) const
{
    return m_settingsMirror ? m_settingsMirror->setting(key, fallback) : fallback;
}

std::vector<std::string> Database::settingKeys(const std::string &prefix) const
{
    return m_settingsMirror ? m_settingsMirror->settingKeys(prefix) : std::vector<std::string>{};
}

bool Database::setSetting(const std::string &key, const std::string &value)
{
    return m_settingsMirror && m_settingsMirror->setSetting(key, value);
}

void Database::persistSetting(const std::string &key, const std::string &value,
                              muzaiten::native::AliveToken guard, std::function<void(bool, std::string)> done)
{
    if (!m_settingsMirror) {
        if (done) {
            done(false, "Settings store is unavailable.");
        }
        return;
    }
    m_settingsMirror->persistSetting(key, value, std::move(guard), std::move(done));
}

bool Database::removeSetting(const std::string &key)
{
    return m_settingsMirror && m_settingsMirror->removeSetting(key);
}

std::vector<std::string> Database::effectiveExcludedDirectories() const
{
    const std::string raw = setting("scan.excludedDirectories");
    if (raw.empty()) {
        return muzaiten::scanner::defaultExcludedDirectories();
    }
    return muzaiten::scanner::DirectoryExclusionMatcher::parseJsonArrayOrDefaults(raw);
}

void Database::registerExclusionSqlFunction()
{
    m_exclusionFuncRegistered = false;
    sqlite3 *sqlite = m_db.raw();
    if (!sqlite) return;
    if (!m_exclusionState) m_exclusionState = std::make_unique<ExclusionFilterState>();
    if (sqlite3_create_function_v2(
            sqlite, "mzt_path_excluded", 1, SQLITE_UTF8, m_exclusionState.get(),
            &Database::ExclusionFilterState::sqlPathExcludedFunc, nullptr, nullptr, nullptr) == SQLITE_OK) {
        m_exclusionFuncRegistered = true;
    }
}

bool Database::prepareExclusionFilter() const
{
    if (!m_exclusionFuncRegistered || !m_exclusionState) return false;
    const auto patterns = effectiveExcludedDirectories();
    const std::string key = muzaiten::scanner::DirectoryExclusionMatcher::canonicalKey(patterns);
    if (key.empty()) {
        m_exclusionState->active = false;
        if (!m_exclusionState->excludedKey.empty()) {
            m_exclusionState->excludedKey.clear();
            m_exclusionState->matcher = {};
            m_exclusionState->dirCache.clear();
        }
        return false;
    }
    const bool rootsConfigured = hasScanRoots(m_db);
    std::optional<std::vector<std::string>> currentRoots;
    if (rootsConfigured) {
        std::vector<std::string> r;
        const auto enabled = enabledLibraryRoots();
        r.reserve(enabled.size());
        for (const ScanRoot &sr : enabled) {
            r.push_back(sr.path);
        }
        std::sort(r.begin(), r.end());
        currentRoots = std::move(r);
    }
    if (m_exclusionState->excludedKey != key
        || m_exclusionState->hasRoots != rootsConfigured
        || m_exclusionState->roots != currentRoots) {
        m_exclusionState->excludedKey = key;
        m_exclusionState->hasRoots = rootsConfigured;
        m_exclusionState->roots = std::move(currentRoots);
        m_exclusionState->matcher = muzaiten::scanner::DirectoryExclusionMatcher(patterns);
        m_exclusionState->dirCache.clear();
    }
    m_exclusionState->active = !m_exclusionState->matcher.empty();
    return m_exclusionState->active;
}

std::vector<LinkRoot> Database::linkRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::linkRoots");
    std::vector<LinkRoot> roots;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT id, name, source_prefix, target_prefix, priority, readable, writable, enabled "
        "FROM link_roots "
        "ORDER BY priority DESC, id ASC;");
    if (!query) return roots;
    while (SqlUtil::step(*query)) {
        LinkRoot root;
        root.id = query->columnInt(0);
        root.name = std::string(query->columnTextView(1));
        root.sourcePrefix = std::string(query->columnTextView(2));
        root.targetPrefix = std::string(query->columnTextView(3));
        root.priority = query->columnInt(4);
        root.readable = query->columnInt(5) != 0;
        root.writable = query->columnInt(6) != 0;
        root.enabled = query->columnInt(7) != 0;
        roots.push_back(std::move(root));
    }
    return roots;
}

bool Database::saveLinkRoot(const LinkRoot &linkRoot)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::saveLinkRoot");
    if (muzaiten::native::trim(linkRoot.sourcePrefix).empty() || muzaiten::native::trim(linkRoot.targetPrefix).empty()) {
        m_lastError = "Link root source and target prefixes are required";
        return false;
    }

    if (linkRoot.id > 0) {
        auto query = SqlUtil::prepare(
            m_db,
            "UPDATE link_roots "
            "SET name = ?, source_prefix = ?, target_prefix = ?, priority = ?, readable = ?, writable = ?, enabled = ?, updated_at = datetime('now') "
            "WHERE id = ?;",
            &m_lastError);
        if (!query) return false;
        SqlUtil::bindText(*query, 1, linkRoot.name);
        SqlUtil::bindText(*query, 2, linkRoot.sourcePrefix);
        SqlUtil::bindText(*query, 3, linkRoot.targetPrefix);
        query->bind(4, linkRoot.priority);
        query->bind(5, linkRoot.readable ? 1 : 0);
        query->bind(6, linkRoot.writable ? 1 : 0);
        query->bind(7, linkRoot.enabled ? 1 : 0);
        query->bind(8, linkRoot.id);
        return SqlUtil::execStmt(*query, &m_lastError);
    }
    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO link_roots(name, source_prefix, target_prefix, priority, readable, writable, enabled, created_at, updated_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, datetime('now'), datetime('now'));",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, linkRoot.name);
    SqlUtil::bindText(*query, 2, linkRoot.sourcePrefix);
    SqlUtil::bindText(*query, 3, linkRoot.targetPrefix);
    query->bind(4, linkRoot.priority);
    query->bind(5, linkRoot.readable ? 1 : 0);
    query->bind(6, linkRoot.writable ? 1 : 0);
    query->bind(7, linkRoot.enabled ? 1 : 0);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::removeLinkRoot(int id)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeLinkRoot");
    auto query = SqlUtil::prepare(m_db, "DELETE FROM link_roots WHERE id = ?;", &m_lastError);
    if (!query) return false;
    query->bind(1, id);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::vector<ScanRoot> Database::scanRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::scanRoots");
    std::vector<ScanRoot> roots;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT id, name, path, scan_enabled, library_enabled, created_at, updated_at, last_scanned_at, last_error "
        "FROM scan_roots "
        "ORDER BY lower(path);");
    if (!query) return roots;
    while (SqlUtil::step(*query)) {
        ScanRoot root;
        root.id = query->columnInt(0);
        root.name = SqlUtil::columnString(*query, 1);
        root.path = SqlUtil::columnString(*query, 2);
        root.scanEnabled = query->columnInt(3) != 0;
        root.libraryEnabled = query->columnInt(4) != 0;
        root.createdAt = SqlUtil::columnString(*query, 5);
        root.updatedAt = SqlUtil::columnString(*query, 6);
        root.lastScannedAt = SqlUtil::columnString(*query, 7);
        root.lastError = SqlUtil::columnString(*query, 8);
        roots.push_back(std::move(root));
    }
    return roots;
}

std::vector<ScanRoot> Database::enabledScanRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enabledScanRoots");
    std::vector<ScanRoot> roots;
    for (const ScanRoot &root : scanRoots()) {
        if (root.scanEnabled) {
            roots.push_back(root);
        }
    }
    return roots;
}

std::vector<ScanRoot> Database::enabledLibraryRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enabledLibraryRoots");
    std::vector<ScanRoot> roots;
    for (const ScanRoot &root : scanRoots()) {
        if (root.libraryEnabled) {
            roots.push_back(root);
        }
    }
    return roots;
}

bool Database::saveScanRoot(const ScanRoot &root)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::saveScanRoot");
    const std::string dbName = m_db.path().string();
    const auto rootsLock = (!dbName.empty() && dbName != ":memory:")
        ? StorePaths::lockLibraryRoots(StorePaths::absolute(dbName))
        : StorePaths::LibraryRootsLock{};
    const std::string path = cleanRootPath(root.path);
    if (muzaiten::native::trimUnicode(path).empty()) {
        m_lastError = "Source directory path is required";
        return false;
    }

    const std::filesystem::path rootFsPath(path);
    std::error_code ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(rootFsPath, ec);
    if (ec || !std::filesystem::exists(st) || !std::filesystem::is_directory(st)
        || std::filesystem::is_symlink(st)) {
        m_lastError = "Source directory must be an existing non-symlink directory";
        return false;
    }

    const std::string leafName = rootFsPath.filename().string();
    const std::string fallbackName = leafName.empty() ? path : leafName;
    const std::string trimmedName = muzaiten::native::trimUnicode(root.name);
    const std::string name = trimmedName.empty() ? fallbackName : trimmedName;
    if (root.id > 0) {
        auto query = SqlUtil::prepare(
            m_db,
            "UPDATE scan_roots "
            "SET name = ?, path = ?, scan_enabled = ?, library_enabled = ?, updated_at = datetime('now') "
            "WHERE id = ?;",
            &m_lastError);
        if (!query) return false;
        SqlUtil::bindText(*query, 1, name);
        SqlUtil::bindText(*query, 2, path);
        query->bind(3, root.scanEnabled ? 1 : 0);
        query->bind(4, root.libraryEnabled ? 1 : 0);
        query->bind(5, root.id);
        return SqlUtil::execStmt(*query, &m_lastError);
    }
    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO scan_roots(path, name, scan_enabled, library_enabled, created_at, updated_at) "
        "VALUES(?, ?, ?, ?, datetime('now'), datetime('now'));",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, path);
    SqlUtil::bindText(*query, 2, name);
    query->bind(3, root.scanEnabled ? 1 : 0);
    query->bind(4, root.libraryEnabled ? 1 : 0);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::removeScanRoot(int id)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeScanRoot");
    const std::string dbName = m_db.path().string();
    const auto rootsLock = (!dbName.empty() && dbName != ":memory:")
        ? StorePaths::lockLibraryRoots(StorePaths::absolute(dbName))
        : StorePaths::LibraryRootsLock{};
    auto query = SqlUtil::prepare(m_db, "DELETE FROM scan_roots WHERE id = ?;", &m_lastError);
    if (!query) return false;
    query->bind(1, id);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::setScanRootLastScanned(int id, const std::string &lastError)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setScanRootLastScanned");
    auto query = SqlUtil::prepare(
        m_db,
        "UPDATE scan_roots "
        "SET last_scanned_at = datetime('now'), last_error = ?, updated_at = datetime('now') "
        "WHERE id = ?;",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindNullableText(*query, 1, lastError);
    query->bind(2, id);
    return SqlUtil::execStmt(*query, &m_lastError);
}

std::vector<Track> Database::tracksForDirectory(const std::string &directory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForDirectory");
    std::vector<Track> tracks;
    const std::string cleanDirectory = cleanRootPath(directory);
    const bool filterExcluded = prepareExclusionFilter();
    if (filterExcluded && m_exclusionState
        && m_exclusionState->matcher.matchesAbsolutePath(
            cleanDirectory, m_exclusionState->roots, /*isFile=*/false)) {
        return tracks;
    }
    std::string sql = trackSelectPrefix() + "WHERE t.parent_dir = ? AND +t.missing = 0";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (filterExcluded) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " ORDER BY t.disc_number, t.track_number, lower(t.filename)";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    SqlUtil::bindText(*query, 1, cleanDirectory);
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

bool Database::visitDirectoryTree(const std::string &directory, std::size_t maxFiles,
                                  const std::function<void(const std::string &path)> &visit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::visitDirectoryTree");
    const std::string cleanDirectory = cleanRootPath(directory);
    if (cleanDirectory.empty()) return false;
    const bool filterExcluded = prepareExclusionFilter();
    if (filterExcluded && m_exclusionState
        && m_exclusionState->matcher.matchesAbsolutePath(
            cleanDirectory, m_exclusionState->roots, /*isFile=*/false)) {
        return true;
    }
    const std::string first = cleanDirectory == "/" ? cleanDirectory : cleanDirectory + '/';
    std::string end = first;
    end.back() = '0';
    std::string sql = "SELECT t.path FROM tracks t WHERE t.path >= ? AND t.path < ? AND +t.missing = 0";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (filterExcluded) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " ORDER BY t.path";
    auto query = SqlUtil::prepare(m_db, sql, &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, first);
    SqlUtil::bindText(*query, 2, end);
    bool hadError = false;
    std::size_t visited = 0;
    while (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
        if (visited == maxFiles) return false;
        ++visited;
        visit(SqlUtil::columnString(*query, 0));
    }
    return !hadError;
}

std::vector<Track> Database::randomTracks(int count, const std::unordered_set<std::string> &excludePaths) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::randomTracks");
    std::vector<Track> tracks;
    if (count <= 0) {
        return tracks;
    }
    // Over-fetch so the in-memory exclusion of queued paths still leaves enough
    // rows; ORDER BY RANDOM() is fine at library scale for an occasional pick.
    const int fetch = count + static_cast<int>(excludePaths.size());
    std::string sql = trackSelectPrefix()
        + "WHERE t.missing = 0 AND " + playablePredicate("t");
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " ORDER BY RANDOM() LIMIT ?";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    query->bind(1, fetch);
    while (SqlUtil::step(*query) && static_cast<int>(tracks.size()) < count) {
        if (excludePaths.contains(SqlUtil::columnString(*query, 0))) {
            continue;
        }
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

std::vector<RadioCandidateRow> Database::radioCandidates(const std::vector<std::string> &foldedGenres, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioCandidates");
    std::vector<RadioCandidateRow> rows;
    if (foldedGenres.empty() || limit <= 0) {
        return rows;
    }
    const std::vector<std::string> lookupGenres = radioGenreLookupTerms(foldedGenres, genreAliases(), ignoredRadioGenres());
    if (lookupGenres.empty()) {
        return rows;
    }
    // Genre join selects the pool; the correlated subquery keeps a track that
    // shares ANY seed genre, while the outer GROUP_CONCAT still returns ALL of
    // that track's folded genres (not just the matched ones). A genre larger
    // than the limit is sampled, so every track in it has the same chance;
    // the sample comes back in library order.
    std::string sql =
        "SELECT * FROM (SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
        "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
        "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
        "t.rating_0_100, utr.rating_0_100, p.status, t.id AS sample_id "
        "FROM tracks t "
        "JOIN track_genres g ON g.track_id = t.id "
        "LEFT JOIN albums a ON a.id = t.album_id "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE +t.missing = 0 AND +t.metadata_scanned = 1 AND " + playablePredicate("t")
        + " AND t.id IN (SELECT track_id FROM track_genres WHERE genre_folded IN ("
        + SqlUtil::sqlPlaceholders(lookupGenres.size()) + "))";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " GROUP BY t.id ORDER BY RANDOM() LIMIT ?) ORDER BY sample_id";

    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return rows;
    int bindIdx = 1;
    for (const std::string &genre : lookupGenres) {
        SqlUtil::bindText(*query, bindIdx++, genre);
    }
    query->bind(bindIdx, limit);
    while (SqlUtil::step(*query)) {
        rows.push_back(readRadioCandidateRow(*query));
    }
    return rows;
}

std::vector<RadioCandidateRow> Database::radioFallbackCandidates(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioFallbackCandidates");
    std::vector<RadioCandidateRow> rows;
    if (limit <= 0) {
        return rows;
    }
    std::string sql =
        "SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
        "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
        "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
        "t.rating_0_100, utr.rating_0_100, p.status "
        "FROM tracks t "
        "LEFT JOIN track_genres g ON g.track_id = t.id "
        "LEFT JOIN albums a ON a.id = t.album_id "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE t.missing = 0 AND t.metadata_scanned = 1 AND " + playablePredicate("t");
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " GROUP BY t.id ORDER BY RANDOM() LIMIT ?";

    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return rows;
    query->bind(1, limit);
    while (SqlUtil::step(*query)) {
        rows.push_back(readRadioCandidateRow(*query));
    }
    return rows;
}

std::vector<RadioCandidateRow> Database::radioCandidatesForPaths(const std::vector<std::string> &paths) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioCandidatesForPaths");
    std::vector<RadioCandidateRow> rows;
    if (paths.empty()) {
        return rows;
    }

    std::vector<std::string> uniquePaths;
    std::unordered_set<std::string> seenPaths;
    uniquePaths.reserve(paths.size());
    for (const std::string &path : paths) {
        if (!path.empty() && seenPaths.insert(path).second) {
            uniquePaths.push_back(path);
        }
    }
    if (uniquePaths.empty()) {
        return rows;
    }

    constexpr std::size_t kChunk = 500;
    for (std::size_t start = 0; start < uniquePaths.size(); start += kChunk) {
        const std::size_t count = std::min(kChunk, uniquePaths.size() - start);
        std::string sql =
            "SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
            "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
            "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
            "t.rating_0_100, utr.rating_0_100, p.status "
            "FROM tracks t "
            "LEFT JOIN track_genres g ON g.track_id = t.id "
            "LEFT JOIN albums a ON a.id = t.album_id "
            "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
            "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
            "WHERE +t.missing = 0 AND +t.metadata_scanned = 1 AND " + playablePredicate("t")
            + " AND t.path IN (" + SqlUtil::sqlPlaceholders(count) + ")";
        if (hasScanRoots(m_db)) {
            sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
        }
        if (prepareExclusionFilter()) {
            sql += " AND mzt_path_excluded(t.path) = 0";
        }
        sql += " GROUP BY t.id";

        auto query = SqlUtil::prepare(m_db, sql);
        if (!query) continue;
        for (std::size_t i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, uniquePaths[start + i]);
        }
        while (SqlUtil::step(*query)) {
            rows.push_back(readRadioCandidateRow(*query));
        }
    }
    return rows;
}

bool Database::libraryRadioRows(std::vector<RadioCandidateRow> *rows, std::string *error) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::libraryRadioRows");
    rows->clear();
    std::string sql =
        "SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
        "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
        "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
        "t.rating_0_100, utr.rating_0_100, p.status "
        "FROM tracks t "
        "LEFT JOIN track_genres g ON g.track_id = t.id "
        "LEFT JOIN albums a ON a.id = t.album_id "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE t.missing = 0 AND t.metadata_scanned = 1 AND " + playablePredicate("t");
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    sql += " GROUP BY t.id ORDER BY t.path";

    auto query = SqlUtil::prepare(m_db, sql, error);
    if (!query) return false;
    bool hadError = false;
    while (SqlUtil::stepChecked(*query, &hadError, error)) {
        rows->push_back(readRadioCandidateRow(*query));
    }
    if (hadError) {
        rows->clear();
        return false;
    }
    return true;
}

std::optional<std::vector<std::string>> Database::localExplorerScope(const std::string &directory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::localExplorerScope");
    const std::string selected = directory.empty() ? std::string{} : cleanRootPath(directory);
    std::string error;
    SqlUtil::Savepoint snapshot(m_db, &error);
    if (!snapshot.active()) {
        return {};
    }

    std::optional<std::vector<std::string>> scope;
    if (hasScanRoots(m_db)) {
        scope.emplace();
        if (selected.empty()) {
            if (auto roots = SqlUtil::prepare(m_db, "SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY path;")) {
                while (SqlUtil::step(*roots)) scope->push_back(SqlUtil::columnString(*roots, 0));
            }
        } else {
            if (auto root = SqlUtil::prepare(m_db, "SELECT path FROM scan_roots WHERE path=? AND library_enabled=1;")) {
                for (std::string ancestor = selected;;) {
                    root->resetAndClear();
                    SqlUtil::bindText(*root, 1, ancestor);
                    if (SqlUtil::step(*root)) scope->push_back(SqlUtil::columnString(*root, 0));
                    if (!scope->empty() || ancestor == "/") break;
                    const std::size_t slash = ancestor.rfind('/');
                    if (slash == std::string::npos) break;
                    ancestor.resize(std::max<std::size_t>(1, slash));
                }
            }
            if (scope->empty()) {
                const std::string prefix = selected == "/" ? selected : selected + '/';
                std::string end = prefix;
                end.back() = '0';
                // The path index bounds the scan to descendants of this directory.
                if (auto roots = SqlUtil::prepare(
                        m_db,
                        "SELECT path FROM scan_roots WHERE path>? AND path<? AND +library_enabled=1 ORDER BY path;")) {
                    SqlUtil::bindText(*roots, 1, prefix);
                    SqlUtil::bindText(*roots, 2, end);
                    while (SqlUtil::step(*roots)) scope->push_back(SqlUtil::columnString(*roots, 0));
                }
            }
        }
    }
    (void)snapshot.commit();
    return scope;
}

std::vector<std::string> Database::localLibraryDirectories(const std::string &parentDirectory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::localLibraryDirectories");
    std::vector<std::string> directories;
    const std::string parent = muzaiten::native::trimUnicode(parentDirectory).empty()
        ? std::string{} : cleanRootPath(parentDirectory);
    const bool filterExcluded = prepareExclusionFilter();
    if (filterExcluded && m_exclusionState && !parent.empty()
        && m_exclusionState->matcher.matchesAbsolutePath(
            parent, m_exclusionState->roots, /*isFile=*/false)) {
        return directories;
    }
    std::string sql = "SELECT DISTINCT t.parent_dir FROM tracks t WHERE t.missing = 0";
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    sql += " ORDER BY lower(t.parent_dir)";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return directories;

    const std::vector<ScanRoot> libraryRoots = enabledLibraryRoots();
    std::unordered_set<std::string> seenDirs;
    const auto pushUnique = [&](const std::string &d) {
        if (seenDirs.insert(d).second) directories.push_back(d);
    };
    while (SqlUtil::step(*query)) {
        const std::string dir = cleanRootPath(SqlUtil::columnString(*query, 0));
        if (filterExcluded && m_exclusionState
            && m_exclusionState->matcher.matchesAbsolutePath(
                dir, m_exclusionState->roots, /*isFile=*/false)) {
            continue;
        }
        if (parent.empty()) {
            if (libraryRoots.empty()) {
                pushUnique(dir);
                continue;
            }
            for (const ScanRoot &root : libraryRoots) {
                if (dir == root.path || isBelowDirectory(dir, root.path)) {
                    pushUnique(root.path);
                    break;
                }
            }
            continue;
        }

        if (!isBelowDirectory(dir, parent)) {
            continue;
        }
        const std::string prefix = parent == "/" ? parent : parent + '/';
        const std::string_view remainder = std::string_view(dir).substr(prefix.size());
        const std::size_t slash = remainder.find('/');
        pushUnique(slash == std::string_view::npos
            ? dir
            : prefix + std::string(remainder.substr(0, slash)));
    }

    std::sort(directories.begin(), directories.end(), [](const std::string &left, const std::string &right) {
        const int c = muzaiten::native::compareCollate(left, right);
        return c != 0 ? c < 0 : left < right;
    });
    return directories;
}

std::int64_t Database::upsertMediaSource(const std::string &kind, const std::string &name, const std::string &rootHint, const std::string &configPath)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertMediaSource");
    std::int64_t existingId = 0;
    {
        auto select = SqlUtil::prepare(m_db, "SELECT id FROM media_sources WHERE kind = ? AND name = ?;", &m_lastError);
        if (!select) return 0;
        SqlUtil::bindText(*select, 1, kind);
        SqlUtil::bindText(*select, 2, name);
        bool hadError = false;
        if (SqlUtil::stepChecked(*select, &hadError, &m_lastError)) {
            existingId = select->columnInt64(0);
        } else if (hadError) {
            return 0;
        }
    }

    if (existingId > 0) {
        auto update = SqlUtil::prepare(
            m_db,
            "UPDATE media_sources "
            "SET root_hint = ?, config_path = ?, enabled = 1, updated_at = datetime('now') "
            "WHERE id = ?;",
            &m_lastError);
        if (!update) return 0;
        SqlUtil::bindNullableText(*update, 1, rootHint);
        SqlUtil::bindNullableText(*update, 2, configPath);
        update->bind(3, existingId);
        if (!SqlUtil::execStmt(*update, &m_lastError)) {
            return 0;
        }
        return existingId;
    }

    auto insert = SqlUtil::prepare(
        m_db,
        "INSERT INTO media_sources(kind, name, root_hint, config_path, enabled, created_at, updated_at) "
        "VALUES(?, ?, ?, ?, 1, datetime('now'), datetime('now'));",
        &m_lastError);
    if (!insert) return 0;
    SqlUtil::bindText(*insert, 1, kind);
    SqlUtil::bindText(*insert, 2, name);
    SqlUtil::bindNullableText(*insert, 3, rootHint);
    SqlUtil::bindNullableText(*insert, 4, configPath);
    if (!SqlUtil::execStmt(*insert, &m_lastError)) {
        return 0;
    }
    return m_db.lastInsertRowId();
}

bool Database::applyMpdImport(const MpdCatalogue::Step &step, const std::atomic_bool &cancelled, bool &more)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::applyMpdImport");
    namespace MpdSql = MpdCatalogue::Sql;
    more = false;
    if (cancelled.load() || !beginImmediateTransaction()) return false;
    auto rollback = muzaiten::native::makeScopeGuard([this] { rollbackTransaction(); });
    const auto execWith = [&]<class... Args>(const char *sql, const Args &...args) {
        auto stmt = SqlUtil::prepare(m_db, std::string_view(sql), &m_lastError);
        if (!stmt) return false;
        int bindIdx = 1;
        (bindArg(*stmt, bindIdx++, args), ...);
        return SqlUtil::execStmt(*stmt, &m_lastError);
    };
    if (const auto *stage = std::get_if<MpdCatalogue::Stage>(&step)) {
        if (!execWith(MpdSql::beginBatch, stage->batch)) return false;
        auto stmt = SqlUtil::prepare(m_db, std::string_view(MpdSql::stage), &m_lastError);
        if (!stmt) return false;
        for (const auto &track : stage->tracks) {
            stmt->resetAndClear();
            int bindIdx = 1;
            bindArg(*stmt, bindIdx++, stage->batch);
            std::apply([&](const auto &...field) { (bindArg(*stmt, bindIdx++, field), ...); },
                       MpdCatalogue::fields(track));
            bindArg(*stmt, bindIdx++, static_cast<std::int64_t>(MpdCatalogue::bytes(track)));
            if (!SqlUtil::execStmt(*stmt, &m_lastError)) return false;
        }
    } else if (const auto *publish = std::get_if<MpdCatalogue::Publish>(&step)) {
        if (upsertMediaSource("mpd", publish->source, publish->musicDirectory, publish->configPath) <= 0
            || !execWith(MpdSql::beginBatch, publish->batch)
            || !execWith(MpdSql::publish, publish->batch, publish->source, publish->musicDirectory, publish->configPath)
            || !execSql(m_db, "UPDATE search_content_state SET revision=revision+1, revision_token=lower(hex(randomblob(16))) WHERE singleton=1;", &m_lastError)
            || !execSql(m_db, "UPDATE search_mpd_state SET revision=revision+1, revision_token=lower(hex(randomblob(16))) WHERE singleton=1;", &m_lastError))
            return false;
    } else {
        std::string batch;
        {
            auto stmt = SqlUtil::prepare(m_db, std::string_view(MpdSql::retiredBatch), &m_lastError);
            if (!stmt) return false;
            bool hadError = false;
            more = SqlUtil::stepChecked(*stmt, &hadError, &m_lastError);
            if (hadError) return false;
            if (more) batch = SqlUtil::columnString(*stmt, 0);
        }
        if (more) {
            if (!execWith(MpdSql::pruneTracks, batch, static_cast<std::int64_t>(MpdCatalogue::batchRows),
                          static_cast<std::int64_t>(MpdCatalogue::batchBytes))
                || !execWith(MpdSql::pruneBatch, batch, batch)) return false;
        }
    }
    if (cancelled.load() || !commitTransaction()) return false;
    rollback.dismiss();
    return true;
}

bool Database::clearMpdTracksForSource(std::int64_t sourceId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearMpdTracksForSource");
    auto query = SqlUtil::prepare(m_db, "DELETE FROM mpd_tracks WHERE source_id = ?;", &m_lastError);
    if (!query) return false;
    query->bind(1, sourceId);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::upsertMpdTrack(std::int64_t sourceId, const MpdTrack &track)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertMpdTrack");
    if (sourceId <= 0 || track.uri.empty()) {
        m_lastError = "MPD source id and URI are required";
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "INSERT INTO mpd_tracks(source_id, uri, title, artist_name, album_artist_name, album_title, track_number, disc_number, duration_ms, date, musicbrainz_artist_id, musicbrainz_album_artist_id, musicbrainz_album_id, musicbrainz_recording_id, musicbrainz_release_track_id, last_seen_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now')) "
        "ON CONFLICT(source_id, uri) DO UPDATE SET title=excluded.title, artist_name=excluded.artist_name, album_artist_name=excluded.album_artist_name, album_title=excluded.album_title, track_number=excluded.track_number, disc_number=excluded.disc_number, duration_ms=excluded.duration_ms, date=excluded.date, musicbrainz_artist_id=excluded.musicbrainz_artist_id, musicbrainz_album_artist_id=excluded.musicbrainz_album_artist_id, musicbrainz_album_id=excluded.musicbrainz_album_id, musicbrainz_recording_id=excluded.musicbrainz_recording_id, musicbrainz_release_track_id=excluded.musicbrainz_release_track_id, last_seen_at=datetime('now');",
        &m_lastError);
    if (!query) return false;
    query->bind(1, sourceId);
    SqlUtil::bindText(*query, 2, track.uri);
    SqlUtil::bindText(*query, 3, track.title);
    SqlUtil::bindText(*query, 4, track.artistName);
    SqlUtil::bindText(*query, 5, track.albumArtistName);
    SqlUtil::bindText(*query, 6, track.albumTitle);
    query->bind(7, track.trackNumber);
    query->bind(8, track.discNumber);
    query->bind(9, track.durationMs);
    SqlUtil::bindNullableText(*query, 10, track.date);
    SqlUtil::bindNullableText(*query, 11, track.musicBrainz.artistId);
    SqlUtil::bindNullableText(*query, 12, track.musicBrainz.albumArtistId);
    SqlUtil::bindNullableText(*query, 13, track.musicBrainz.releaseId);
    SqlUtil::bindNullableText(*query, 14, track.musicBrainz.recordingId);
    SqlUtil::bindNullableText(*query, 15, track.musicBrainz.trackId);
    return SqlUtil::execStmt(*query, &m_lastError);
}

int Database::mpdTrackCount(std::int64_t sourceId) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdTrackCount");
    auto query = SqlUtil::prepare(m_db, "SELECT COUNT(*) FROM visible_mpd_tracks WHERE source_id = ?;");
    if (!query) return 0;
    query->bind(1, sourceId);
    if (!SqlUtil::step(*query)) {
        return 0;
    }
    return query->columnInt(0);
}

std::int64_t Database::mpdSourceId() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdSourceId");
    auto query = SqlUtil::prepare(m_db, "SELECT id FROM media_sources WHERE kind = 'mpd' ORDER BY id ASC LIMIT 1;");
    if (!query || !SqlUtil::step(*query)) {
        return 0;
    }
    return query->columnInt64(0);
}

std::vector<Artist> Database::mpdAlbumArtists() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdAlbumArtists");
    std::vector<Artist> artists;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT album_artist_name, COUNT(DISTINCT album_title) "
        "FROM visible_mpd_tracks "
        "WHERE album_artist_name IS NOT NULL AND album_artist_name != '' "
        "GROUP BY album_artist_name "
        "ORDER BY lower(album_artist_name);");
    if (!query) return artists;
    while (SqlUtil::step(*query)) {
        Artist artist;
        artist.name = SqlUtil::columnString(*query, 0);
        artist.albumCount = query->columnInt(1);
        artists.push_back(std::move(artist));
    }
    return artists;
}

std::vector<Album> Database::mpdAlbumsForArtist(const std::string &albumArtist, const std::string &musicDirectory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdAlbumsForArtist");
    std::vector<Album> albums;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT album_title, MIN(date), COUNT(*), MIN(uri) "
        "FROM visible_mpd_tracks "
        "WHERE album_artist_name = ? "
        "GROUP BY album_title "
        "ORDER BY lower(album_title);");
    if (!query) return albums;
    SqlUtil::bindText(*query, 1, albumArtist);
    while (SqlUtil::step(*query)) {
        Album album;
        album.title = SqlUtil::columnString(*query, 0);
        album.albumArtistName = albumArtist;
        album.date = SqlUtil::columnString(*query, 1);
        album.trackCount = query->columnInt(2);
        album.averageRating0To100 = Rating::unset;
        album.effectiveRating0To100 = Rating::unset;
        const std::string repUri = SqlUtil::columnString(*query, 3);
        if (!repUri.empty() && !muzaiten::native::trimUnicode(musicDirectory).empty()) {
            const std::string cleanMusicDir = cleanPathString(musicDirectory);
            const std::filesystem::path repFsPath(repUri);
            const bool repIsAbs = repFsPath.is_absolute();
            const std::string resolvedPath = repIsAbs
                ? normalizeCleanPath(repFsPath)
                : normalizeCleanPath(std::filesystem::path(cleanMusicDir) / repFsPath);
            const bool withinMusicDir = repIsAbs
                || resolvedPath == cleanMusicDir
                || (cleanMusicDir == "/"
                        ? resolvedPath.starts_with('/')
                        : (resolvedPath.size() > cleanMusicDir.size()
                           && resolvedPath.starts_with(cleanMusicDir)
                           && resolvedPath[cleanMusicDir.size()] == '/'));
            if (withinMusicDir) {
                album.representativeDir = absoluteParentDir(resolvedPath);
            }
        }
        albums.push_back(std::move(album));
    }
    return albums;
}

namespace {

// SELECT column order is shared by the bulk readers and the streaming cursor;
// the row->record mappers below index into it positionally, so keep them in
// lockstep.
std::string localSearchSelect()
{
    return "SELECT t.path, t.filename, t.title, t.artist_name, t.album_artist_name, t.album_title, "
           "t.date, t.duration_ms, t.sample_rate_hz, t.bitrate_kbps, t.channels, t.codec, "
           + effectiveRatingSql("t.rating_0_100", "utr.rating_0_100", "p.status") + ", "
           "t.track_number, t.disc_number, t.file_mtime, t.file_size, t.bit_depth, "
           "t.title_sort, t.artist_sort, t.album_artist_sort, t.album_sort "
           "FROM tracks t "
           "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
           "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
           "WHERE t.missing = 0 AND t.metadata_scanned = 1";
}

constexpr char kMpdSearchSelect[] =
    "SELECT uri, title, artist_name, album_artist_name, album_title, date, duration_ms, "
    "track_number, disc_number "
    "FROM visible_mpd_tracks";

// The records come back unfolded; Search::foldRecordBatch folds them.
Search::SearchRecord localRowToRecord(const SqliteStmt &stmt)
{
    Search::SearchRecord rec;
    rec.path              = SqlUtil::columnString(stmt, 0);
    rec.filename          = SqlUtil::columnString(stmt, 1);
    rec.title             = SqlUtil::columnString(stmt, 2);
    rec.artistName        = SqlUtil::columnString(stmt, 3);
    rec.albumArtistName   = SqlUtil::columnString(stmt, 4);
    rec.albumTitle        = SqlUtil::columnString(stmt, 5);
    rec.date              = SqlUtil::columnString(stmt, 6);
    rec.durationMs        = stmt.columnInt64(7);
    rec.sampleRateHz      = stmt.columnInt(8);
    rec.bitrateKbps       = stmt.columnInt(9);
    rec.channels          = stmt.columnInt(10);
    rec.codec             = SqlUtil::columnString(stmt, 11);
    rec.rating0To100      = stmt.columnIsNull(12) ? -1 : stmt.columnInt(12);
    rec.trackNumber       = stmt.columnInt(13);
    rec.discNumber        = stmt.columnInt(14);
    rec.fileMtime         = stmt.columnInt64(15);
    rec.fileSize          = stmt.columnInt64(16);
    rec.bitDepth          = stmt.columnInt(17);
    rec.titleSort         = SqlUtil::columnString(stmt, 18);
    rec.artistSort        = SqlUtil::columnString(stmt, 19);
    rec.albumArtistSort   = SqlUtil::columnString(stmt, 20);
    rec.albumSort         = SqlUtil::columnString(stmt, 21);
    rec.source            = Search::TrackSource::Local;
    return rec;
}

Search::SearchRecord mpdRowToRecord(const SqliteStmt &stmt)
{
    Search::SearchRecord rec;
    rec.path            = SqlUtil::columnString(stmt, 0);
    const std::size_t slash = rec.path.rfind('/');
    rec.filename        = slash == std::string::npos ? rec.path : rec.path.substr(slash + 1);
    rec.title           = SqlUtil::columnString(stmt, 1);
    rec.artistName      = SqlUtil::columnString(stmt, 2);
    rec.albumArtistName = SqlUtil::columnString(stmt, 3);
    rec.albumTitle      = SqlUtil::columnString(stmt, 4);
    rec.date            = SqlUtil::columnString(stmt, 5);
    rec.durationMs      = stmt.columnInt64(6);
    rec.trackNumber     = stmt.columnInt(7);
    rec.discNumber      = stmt.columnInt(8);
    rec.rating0To100    = -1;
    rec.source          = Search::TrackSource::Mpd; // MPD tracks carry no sort tags
    return rec;
}

} // namespace

std::vector<Search::SearchRecord> Database::allTracksForSearch() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allTracksForSearch");
    std::vector<Search::SearchRecord> records;
    std::string sql = localSearchSelect();
    if (hasScanRoots(m_db)) {
        sql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        sql += " AND mzt_path_excluded(t.path) = 0";
    }
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return records;
    while (SqlUtil::step(*query)) {
        records.push_back(localRowToRecord(*query));
    }
    Search::foldRecordBatch(records);
    return records;
}

std::vector<Search::SearchRecord> Database::allMpdTracksForSearch() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allMpdTracksForSearch");
    std::vector<Search::SearchRecord> records;
    auto query = SqlUtil::prepare(m_db, std::string_view(kMpdSearchSelect));
    if (!query) return records;
    while (SqlUtil::step(*query)) {
        records.push_back(mpdRowToRecord(*query));
    }
    Search::foldRecordBatch(records);
    return records;
}

std::unique_ptr<TrackSearchCursor> Database::beginTrackSearchStream(bool mpdOnly) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::beginTrackSearchStream");
    if (mpdOnly) {
        return std::unique_ptr<TrackSearchCursor>(new TrackSearchCursor(m_db, {},
            std::string(kMpdSearchSelect)
            + " WHERE source_id IN (SELECT id FROM media_sources WHERE kind='mpd' AND enabled=1)"));
    }
    std::string localSql = localSearchSelect();
    if (hasScanRoots(m_db)) {
        localSql += " AND " + enabledLibraryRootPredicate("t", enabledLibraryRoots());
    }
    if (prepareExclusionFilter()) {
        localSql += " AND mzt_path_excluded(t.path) = 0";
    }
    return std::unique_ptr<TrackSearchCursor>(
        new TrackSearchCursor(m_db, std::move(localSql), std::string(kMpdSearchSelect)));
}

TrackSearchCursor::TrackSearchCursor(const SqliteDb &db, std::string localSql, std::string mpdSql)
    : m_db(&db)
    , m_localSql(std::move(localSql))
    , m_mpdSql(std::move(mpdSql))
{
}

void TrackSearchCursor::advancePhase()
{
    m_stmt.reset();
    m_execed = false;
    m_phase = (m_phase == Phase::Local) ? Phase::Mpd : Phase::Done;
}

bool TrackSearchCursor::nextBatch(int maxRows, std::vector<Search::SearchRecord> &out)
{
    MUZAITEN_ASSERT_NOT_GUI("TrackSearchCursor::nextBatch");
    out.clear();
    if (maxRows < 1) {
        maxRows = 1;
    }
    out.reserve(static_cast<std::size_t>(maxRows));
    while (static_cast<int>(out.size()) < maxRows && m_phase != Phase::Done) {
        if (!m_execed) {
            const std::string &sql = (m_phase == Phase::Local) ? m_localSql : m_mpdSql;
            if (sql.empty()) {
                advancePhase();
                continue;
            }
            m_stmt = SqlUtil::prepare(*m_db, sql, &m_error);
            if (!m_stmt) {
                m_phase = Phase::Done;
                break;
            }
            m_execed = true;
        }
        bool hadError = false;
        if (SqlUtil::stepChecked(*m_stmt, &hadError, &m_error)) {
            out.push_back(m_phase == Phase::Local
                              ? localRowToRecord(*m_stmt)
                              : mpdRowToRecord(*m_stmt));
        } else if (hadError) {
            m_phase = Phase::Done;
            break;
        } else {
            advancePhase(); // this phase drained; fall through to the next one
        }
    }
    Search::foldRecordBatch(out, &m_pool);
    // More may remain unless we've fully drained both phases and produced nothing.
    return m_error.empty() && (m_phase != Phase::Done || !out.empty());
}

std::vector<Track> Database::mpdTracksForArtist(const std::string &albumArtist, const std::string &musicDirectory, const std::string &albumTitleFilter) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdTracksForArtist");
    return mpdTracksForArtist(albumArtist, musicDirectory,
                              albumTitleFilter.empty() ? std::vector<std::string>{} : std::vector<std::string>{albumTitleFilter});
}

std::vector<Track> Database::mpdTracksForArtist(const std::string &albumArtist, const std::string &musicDirectory, const std::vector<std::string> &albumTitleFilters) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdTracksForArtist");
    const auto filters = nonEmptyFilters(albumTitleFilters);

    std::vector<Track> tracks;
    std::string sql =
        "SELECT uri, title, artist_name, album_artist_name, album_title, "
        "track_number, disc_number, duration_ms, date "
        "FROM visible_mpd_tracks "
        "WHERE album_artist_name = ?";
    if (!filters.empty()) {
        sql += " AND album_title IN (" + SqlUtil::sqlPlaceholders(filters.size()) + ")";
    }
    sql += " ORDER BY lower(album_title), disc_number, track_number, lower(title)";
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    int bindIdx = 1;
    SqlUtil::bindText(*query, bindIdx++, albumArtist);
    for (const std::string &filter : filters) {
        SqlUtil::bindText(*query, bindIdx++, filter);
    }
    while (SqlUtil::step(*query)) {
        Track track;
        const std::string uri = SqlUtil::columnString(*query, 0);
        const std::filesystem::path uriFsPath(uri);
        if (uriFsPath.is_absolute()) {
            track.path = normalizeCleanPath(uriFsPath);
        } else {
            const std::string cleanMusicDir = cleanPathString(musicDirectory);
            const std::string resolved = normalizeCleanPath(std::filesystem::path(cleanMusicDir) / uriFsPath);
            const bool withinMusicDir = !cleanMusicDir.empty()
                && (resolved == cleanMusicDir
                    || (cleanMusicDir == "/"
                            ? resolved.starts_with('/')
                            : (resolved.size() > cleanMusicDir.size()
                               && resolved.starts_with(cleanMusicDir)
                               && resolved[cleanMusicDir.size()] == '/')));
            if (!withinMusicDir) {
                continue;
            }
            track.path = resolved;
        }
        track.parentDir = absoluteParentDir(track.path);
        track.filename = std::filesystem::path(track.path).filename().string();
        track.title = SqlUtil::columnString(*query, 1);
        track.artistName = SqlUtil::columnString(*query, 2);
        track.albumArtistName = SqlUtil::columnString(*query, 3);
        track.albumTitle = SqlUtil::columnString(*query, 4);
        track.trackNumber = query->columnInt(5);
        track.discNumber = query->columnInt(6);
        track.durationMs = query->columnInt64(7);
        track.date = SqlUtil::columnString(*query, 8);
        track.rating0To100 = Rating::unset;
        track.effectiveRating0To100 = Rating::unset;
        track.mpdCatalogue = true;
        tracks.push_back(std::move(track));
    }
    return tracks;
}
