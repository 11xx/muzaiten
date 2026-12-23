#include "db/Database.h"
#include "app/StorePathChecks.h"
#include "db/LegacyRating.h"
#include "db/SettingsMirror.h"
#include "core/ThreadGuard.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "db/Schema.h"
#include "native/Utf8.h"
#include "db/SqlUtilQt.h"
#include "mpd/MpdCatalogueSql.h"
#include "scanner/DirectoryExclusion.h"
#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

#include "native/Fs.h"

#include <QHash>
#include "native/ScopeGuard.h"
#include <QStringList>

#include <sqlite3.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <unordered_map>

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
QString sourceName(Rating::Source source)
{
    switch (source) {
    case Rating::Source::None:
        return QStringLiteral("none");
    case Rating::Source::MusicBeeCompatible:
        return QStringLiteral("musicbee-compatible");
    case Rating::Source::VorbisRating:
        return QStringLiteral("vorbis-rating");
    case Rating::Source::Id3Popularimeter:
        return QStringLiteral("id3-popm");
    case Rating::Source::Mp4Rate:
        return QStringLiteral("mp4-rate");
    case Rating::Source::Unknown:
        return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

Rating::Source sourceFromName(const QString &name)
{
    if (name == QStringLiteral("musicbee-compatible")) {
        return Rating::Source::MusicBeeCompatible;
    }
    if (name == QStringLiteral("vorbis-rating")) {
        return Rating::Source::VorbisRating;
    }
    if (name == QStringLiteral("id3-popm")) {
        return Rating::Source::Id3Popularimeter;
    }
    if (name == QStringLiteral("mp4-rate")) {
        return Rating::Source::Mp4Rate;
    }
    if (name == QStringLiteral("unknown")) {
        return Rating::Source::Unknown;
    }
    return Rating::Source::None;
}

bool execSql(SqliteDb &db, const QString &sql, QString *error)
{
    return SqlUtil::exec(db, sql, error);
}

bool execSql(SqliteDb &db, std::string_view sql, QString *error)
{
    return SqlUtil::exec(db, sql, error);
}

bool execSql(SqliteDb &db, const char *sql, QString *error)
{
    return SqlUtil::exec(db, sql, error);
}

void bindArg(SqliteStmt &stmt, int index, const QString &value)
{
    SqlUtil::bindText(stmt, index, value);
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

void bindArg(SqliteStmt &stmt, int index, qint64 value)
{
    stmt.bind(index, static_cast<std::int64_t>(value));
}

QString trackFlagColumn(Database::TrackFlag flag)
{
    switch (flag) {
    case Database::TrackFlag::NeverRadio:
        return QStringLiteral("never_radio");
    case Database::TrackFlag::NoLearn:
        return QStringLiteral("no_learn");
    }
    return {};
}

QString normalizeCleanPath(const std::filesystem::path &path)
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
    return SqlUtil::fromUtf8(normalized);
}

QString cleanPathString(const QString &path)
{
    if (path.isEmpty()) {
        return {};
    }
    return normalizeCleanPath(SqlUtil::fsPath(path));
}

QString absoluteParentDir(const QString &path)
{
    std::error_code ec;
    const std::filesystem::path abs = std::filesystem::absolute(SqlUtil::fsPath(path), ec);
    const std::filesystem::path parent = (ec ? SqlUtil::fsPath(path) : abs).parent_path();
    return normalizeCleanPath(parent);
}

QString cleanRootPath(const QString &path)
{
    if (path.isEmpty()) {
        return {};
    }
    std::error_code ec;
    const std::filesystem::path abs = std::filesystem::absolute(SqlUtil::fsPath(path), ec);
    return normalizeCleanPath(ec ? SqlUtil::fsPath(path) : abs);
}

bool hasScanRoots(const SqliteDb &database)
{
    auto stmt = SqlUtil::prepare(database, "SELECT 1 FROM scan_roots LIMIT 1;");
    return stmt && SqlUtil::step(*stmt);
}

QString sqlQuote(const QString &value)
{
    QString escaped = value;
    escaped.replace(QLatin1Char('\''), QStringLiteral("''"));
    return QLatin1Char('\'') + escaped + QLatin1Char('\'');
}

// Predicate restricting tracks to the enabled library roots. The roots are
// resolved once by the caller and inlined as an explicit OR chain, instead of a
// correlated EXISTS subquery that re-scanned scan_roots for every track row (the
// dominant per-row cost when building the search index over a large library).
// Empty roots -> "0" (no track matches), matching the old EXISTS semantics when
// scan_roots exist but none are library-enabled. Paths are SQL- and LIKE-escaped
// so arbitrary path characters are handled safely.
// A track the scanner admitted but nothing can actually play: it could not be
// opened, or it exposes no audio characteristics at all. It stays in the
// library, visible with its reason, because it exists on disk and hiding it
// would hide the problem. What it must not do is get picked automatically.
//
// Deliberately not a duration test. TagLib reports no length for a valid FLAC
// stream in an Ogg container, so excluding zero-duration rows would hide real
// music.
QString playablePredicate(const QString &alias)
{
    return QStringLiteral("COALESCE(%1.scan_error, '') = ''").arg(alias);
}

QString enabledLibraryRootPredicate(const QString &trackAlias, const QVector<ScanRoot> &roots)
{
    if (roots.isEmpty()) {
        return QStringLiteral("0");
    }
    QStringList clauses;
    clauses.reserve(roots.size());
    for (const ScanRoot &root : roots) {
        QString likePrefix = SqlUtil::likeEscaped(root.path);
        likePrefix += QStringLiteral("/%");
        clauses << QStringLiteral("%1.path = %2 OR %1.path LIKE %3 ESCAPE '\\'")
                       .arg(trackAlias, sqlQuote(root.path), sqlQuote(likePrefix));
    }
    return QStringLiteral("(") + clauses.join(QStringLiteral(" OR ")) + QStringLiteral(")");
}

// Browse-visibility predicate: fully-scanned rows always, plus path-guessed
// placeholders (metadata_scanned=0 with a guessed album_artist_name) when the
// "show guessed metadata" setting is on. Blank placeholders (NULL artist) and the
// off state both reduce to the plain metadata_scanned=1 check.
QString visibleTrackPredicate(const QString &alias, bool showGuessed)
{
    if (showGuessed) {
        return QStringLiteral("(%1.metadata_scanned = 1 OR %1.album_artist_name IS NOT NULL)").arg(alias);
    }
    return QStringLiteral("%1.metadata_scanned = 1").arg(alias);
}

QStringList radioGenreLookupTerms(const QStringList &foldedGenres, const QHash<QString, QString> &aliases,
                                  const QSet<QString> &ignored)
{
    std::unordered_map<std::string, std::string> nativeAliases;
    nativeAliases.reserve(static_cast<std::size_t>(aliases.size()));
    for (auto it = aliases.cbegin(); it != aliases.cend(); ++it) {
        nativeAliases.emplace(it.key().toStdString(), it.value().toStdString());
    }
    QStringList terms;
    QSet<QString> seen;
    for (const QString &genre : foldedGenres) {
        const QString canonical = QString::fromStdString(GenreTags::canonical(genre.toStdString(), nativeAliases));
        if (ignored.contains(canonical)) {
            continue;
        }
        if (!canonical.isEmpty() && !seen.contains(canonical)) {
            seen.insert(canonical);
            terms.push_back(canonical);
        }
        for (auto it = aliases.cbegin(); it != aliases.cend(); ++it) {
            if (it.value() == canonical && !seen.contains(it.key())) {
                seen.insert(it.key());
                terms.push_back(it.key());
            }
        }
    }
    return terms;
}

// Collapse a repeated string (album/artist/codec/date and their lowercased
// forms) to a single shared COW buffer, so the in-memory search index holds one
// allocation per distinct value instead of one per track.  QString is implicitly
// shared, so callers and the matcher read it exactly as before.
QString internString(QHash<QString, QString> &pool, const QString &value)
{
    if (value.isEmpty()) {
        return value;
    }
    const auto it = pool.constFind(value);
    if (it != pool.constEnd()) {
        return it.value();
    }
    pool.insert(value, value);
    return value;
}

// Canonical column list + FROM/JOINs shared by every QVector<Track>/Track reader
// below. All of them select these columns in this exact order and decode each row
// through readTrackRow(), so the pending-rating overlay (the utr/p LEFT JOINs and
// the effective-rating resolution) stays in lockstep across queries instead of
// being hand-copied per site — the divergence review finding #6 guarded against.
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

QString effectiveRatingSql(const QString &scannedColumn,
                           const QString &userColumn,
                           const QString &statusColumn)
{
    return QStringLiteral(
               "CASE WHEN %1 IN (%2) AND %3 IS NOT NULL THEN %3 ELSE COALESCE(%4, %3) END")
        .arg(statusColumn,
             QString::fromLatin1(kRatingOverlayStatusesSql),
             userColumn,
             scannedColumn);
}

// "SELECT <cols> <from/joins> " prefix; callers append their WHERE/ORDER/LIMIT.
QString trackSelectPrefix()
{
    return QStringLiteral("SELECT ") + QString::fromLatin1(kTrackSelectColumns) + QLatin1Char(' ')
        + QString::fromLatin1(kTrackSelectFrom);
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
int parseLeadingYear(const QString &date)
{
    if (date.size() < 4) {
        return 0;
    }
    bool ok = false;
    const int year = QStringView(date).left(4).toInt(&ok);
    return ok ? year : 0;
}

// GROUP_CONCAT separator for the folded genre list: the ASCII unit separator can
// never appear inside a simplified()/case-folded genre value.
constexpr QChar kGenreSeparator = QChar(0x1F);

// Decode one row from the radio-candidate query (see the two callers below);
// mirrors readTrackRow's pending-write effective-rating overlay exactly.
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
    const QString genres = SqlUtil::columnString(stmt, 7);
    if (!genres.isEmpty()) {
        row.genresFolded = genres.split(kGenreSeparator, Qt::SkipEmptyParts);
    }
    const QString original = SqlUtil::columnString(stmt, 8);
    row.year = parseLeadingYear(!original.isEmpty() ? original : SqlUtil::columnString(stmt, 9));
    const int scannedRating = stmt.columnIsNull(10) ? Rating::unset : stmt.columnInt(10);
    row.hasUserRating = !stmt.columnIsNull(11);
    row.effectiveRating0To100 = LegacyRating::effective(scannedRating,
                                                      row.hasUserRating,
                                                      stmt.columnInt(11),
                                                      SqlUtil::columnString(stmt, 12));
    return row;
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

Database::Database(QString connectionName)
    : m_connectionName(std::move(connectionName))
{
}

Database::~Database()
{
    m_db.close();
}

bool Database::open(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::open");
    const std::filesystem::path dbFsPath = SqlUtil::fsPath(path);
    std::error_code ec;
    const std::filesystem::path parent = std::filesystem::absolute(dbFsPath, ec).parent_path();
    if (!parent.empty()) {
        (void)muzaiten::native::ensureDir(parent);
    }

    m_db.close();
    SqliteOpenOptions opts;
    opts.readOnly = false;
    opts.createIfMissing = true;
    opts.walMode = true;
    opts.foreignKeys = true;
    opts.synchronousNormal = true;
    opts.busyTimeoutMs = 5000;
    auto opened = SqliteDb::open(SqlUtil::fsPath(path), opts);
    if (!opened) {
        m_lastError = SqlUtil::fromUtf8(opened.error());
        return false;
    }
    m_db = std::move(*opened);
    registerExclusionSqlFunction();

    // Keep temp B-trees/sorts in RAM, cap mmap and page cache to bounded
    // interactive budgets per connection. All settings are per-connection and
    // safe with WAL.
    (void)m_db.exec("PRAGMA temp_store=MEMORY;");
    (void)m_db.exec("PRAGMA mmap_size=67108864;");
    (void)m_db.exec("PRAGMA cache_size=-" + std::to_string(kInteractiveCacheKiB) + ";");

    if (!migrate()) {
        return false;
    }
    bool hasMissingPathIndex = false;
    {
        auto idxStmt = SqlUtil::prepare(
            m_db,
            "SELECT 1 FROM sqlite_master WHERE type = 'index' AND name = 'idx_tracks_missing_path';",
            &m_lastError);
        if (!idxStmt) return false;
        bool hadError = false;
        hasMissingPathIndex = SqlUtil::stepChecked(*idxStmt, &hadError, &m_lastError);
        if (hadError) return false;
    }
    return (hasMissingPathIndex
            || execSql(m_db, "CREATE INDEX IF NOT EXISTS idx_tracks_missing_path "
                             "ON tracks(path) WHERE missing = 1;", &m_lastError))
        && loadSettingsMirror(path);
}

bool Database::openReadOnly(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::openReadOnly");
    std::error_code ec;
    if (!std::filesystem::is_regular_file(SqlUtil::fsPath(path), ec) || ec) {
        m_lastError = QStringLiteral("Library database not found");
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
    auto opened = SqliteDb::open(SqlUtil::fsPath(path), opts);
    if (!opened) {
        m_lastError = SqlUtil::fromUtf8(opened.error());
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
        m_lastError = QStringLiteral("Library schema is not current; start muzaiten once to update it");
        return false;
    }
    if (!execSql(m_db, "PRAGMA query_only=ON;", &m_lastError)) return false;
    (void)m_db.exec("PRAGMA cache_size=-" + std::to_string(kReadOnlyCacheKiB) + ";");
    (void)m_db.exec("PRAGMA mmap_size=0;");
    return loadSettingsMirror(path);
}

bool Database::loadSettingsMirror(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::loadSettingsMirror");
    QHash<QString, QString> values;
    auto stmt = SqlUtil::prepare(m_db, "SELECT key,value FROM app_settings;", &m_lastError);
    if (!stmt) return false;
    bool hadError = false;
    while (SqlUtil::stepChecked(*stmt, &hadError, &m_lastError)) {
        values.insert(SqlUtil::columnString(*stmt, 0), SqlUtil::columnString(*stmt, 1));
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

bool Database::rebuildTrackGenres(bool clearFirst, QString *error)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::rebuildTrackGenres");
    SqlUtil::SavepointQt transaction(m_db, error);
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
        const qint64 trackId = bfQuery->columnInt64(0);
        const qint64 rawSize = bfQuery->columnInt64(1);
        const QByteArray blob = SqlUtil::columnBytes(*bfQuery, 2);
        const MetadataBlob::FullMetadata meta = MetadataBlob::decode(SqlUtil::blobSpan(blob), rawSize);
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
    if (!SqlUtil::validateSchemaVersion(m_db, QStringLiteral("schema_migrations"), {}, Schema::currentVersion, &m_lastError)) return false;
    bool latest = false;
    if (auto current = m_db.prepare("SELECT MAX(version), COUNT(*) FROM schema_migrations WHERE version > 0;")) {
        if (auto row = current->step(); row && *row) {
            latest = current->columnInt(0) == Schema::currentVersion
                && current->columnInt(1) == Schema::currentVersion;
        }
    }
    if (latest) {
        if (auto kv = m_db.prepare("SELECT key_version FROM track_song_identity_meta WHERE slot=1;")) {
            if (auto row = kv->step(); row && *row && kv->columnInt(0) == kTrackSongIdentityKeyVersion) {
                kv->reset();
                return ensureSearchRevision();
            }
        }
    }
    SqlUtil::SavepointQt migration(m_db, &m_lastError);
    if (!migration.active()) return false;
    const QStringList statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS schema_migrations (version INTEGER PRIMARY KEY, applied_at TEXT NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS scan_roots (id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, name TEXT, scan_enabled INTEGER NOT NULL DEFAULT 1, library_enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT, last_scanned_at TEXT, last_error TEXT)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS artists (id INTEGER PRIMARY KEY, name TEXT NOT NULL, sort_name TEXT, musicbrainz_artist_id TEXT, UNIQUE(name, musicbrainz_artist_id))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS albums (id INTEGER PRIMARY KEY, title TEXT NOT NULL, album_artist_id INTEGER, sort_title TEXT, date TEXT, original_date TEXT, musicbrainz_release_id TEXT, musicbrainz_release_group_id TEXT, artwork_cache_key TEXT, FOREIGN KEY(album_artist_id) REFERENCES artists(id))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS tracks (id INTEGER PRIMARY KEY, path TEXT NOT NULL UNIQUE, parent_dir TEXT NOT NULL, filename TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, album_id INTEGER, track_number INTEGER, track_total INTEGER, disc_number INTEGER, disc_total INTEGER, duration_ms INTEGER, rating_0_100 INTEGER, rating_source TEXT NOT NULL DEFAULT 'none', play_count INTEGER, date TEXT, original_date TEXT, musicbrainz_recording_id TEXT, musicbrainz_track_id TEXT, musicbrainz_release_id TEXT, file_size INTEGER NOT NULL, file_mtime INTEGER NOT NULL, scanned_at TEXT NOT NULL, scan_error TEXT, FOREIGN KEY(album_id) REFERENCES albums(id))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS artwork (id INTEGER PRIMARY KEY, album_id INTEGER, source_type TEXT NOT NULL, source_path TEXT, cache_path TEXT, width INTEGER, height INTEGER, content_hash TEXT, updated_at TEXT NOT NULL, FOREIGN KEY(album_id) REFERENCES albums(id))"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_artists_name ON artists(name)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_albums_album_artist ON albums(album_artist_id)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_album ON tracks(album_id)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_album_artist ON tracks(album_artist_name)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_rating ON tracks(rating_0_100)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(1, datetime('now'))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS user_track_ratings (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER, updated_at TEXT NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS user_album_ratings (album_artist_name TEXT NOT NULL, album_title TEXT NOT NULL, rating_0_100 INTEGER, updated_at TEXT NOT NULL, PRIMARY KEY(album_artist_name, album_title))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS app_settings (key TEXT PRIMARY KEY, value TEXT NOT NULL, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(2, datetime('now'))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS media_sources (id INTEGER PRIMARY KEY AUTOINCREMENT, kind TEXT NOT NULL, name TEXT NOT NULL, root_hint TEXT, config_path TEXT, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS link_roots (id INTEGER PRIMARY KEY AUTOINCREMENT, name TEXT NOT NULL, source_prefix TEXT NOT NULL, target_prefix TEXT NOT NULL, priority INTEGER NOT NULL, readable INTEGER NOT NULL DEFAULT 1, writable INTEGER NOT NULL DEFAULT 0, enabled INTEGER NOT NULL DEFAULT 1, created_at TEXT NOT NULL, updated_at TEXT NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS mpd_tracks (id INTEGER PRIMARY KEY AUTOINCREMENT, source_id INTEGER NOT NULL, uri TEXT NOT NULL, title TEXT, artist_name TEXT, album_artist_name TEXT, album_title TEXT, track_number INTEGER, disc_number INTEGER, duration_ms INTEGER, date TEXT, musicbrainz_artist_id TEXT, musicbrainz_album_artist_id TEXT, musicbrainz_album_id TEXT, musicbrainz_recording_id TEXT, musicbrainz_release_track_id TEXT, last_seen_at TEXT NOT NULL, UNIQUE(source_id, uri))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS playlists (id INTEGER PRIMARY KEY AUTOINCREMENT, source_kind TEXT NOT NULL, source_id INTEGER, name TEXT NOT NULL, external_path TEXT, created_at TEXT NOT NULL, updated_at TEXT NOT NULL)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS playlist_tracks (playlist_id INTEGER NOT NULL, position INTEGER NOT NULL, source_kind TEXT NOT NULL, source_uri TEXT NOT NULL, track_path TEXT, title_snapshot TEXT, artist_snapshot TEXT, album_snapshot TEXT, duration_ms INTEGER, PRIMARY KEY(playlist_id, position))"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(3, datetime('now'))"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS pending_track_rating_writes (track_path TEXT PRIMARY KEY, rating_0_100 INTEGER NOT NULL, status TEXT NOT NULL, last_error TEXT, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(4, datetime('now'))"),
    };

    for (const QString &statement : statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    const QVector<QPair<QString, QString>> scanRootColumns = {
        {QStringLiteral("name"), QStringLiteral("name TEXT")},
        {QStringLiteral("scan_enabled"), QStringLiteral("scan_enabled INTEGER NOT NULL DEFAULT 1")},
        {QStringLiteral("library_enabled"), QStringLiteral("library_enabled INTEGER NOT NULL DEFAULT 1")},
        {QStringLiteral("updated_at"), QStringLiteral("updated_at TEXT")},
        {QStringLiteral("last_error"), QStringLiteral("last_error TEXT")},
    };
    for (const auto &column : scanRootColumns) {
        if (!SqlUtil::ensureColumn(m_db, QStringLiteral("scan_roots"), column.first, column.second, &m_lastError)) {
            return false;
        }
    }

    const QStringList sourceDirectoryStatements = {
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_scan_roots_scan_enabled ON scan_roots(scan_enabled)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_scan_roots_library_enabled ON scan_roots(library_enabled)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_path ON tracks(path)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_parent_dir ON tracks(parent_dir)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(5, datetime('now'))"),
    };
    for (const QString &statement : sourceDirectoryStatements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    const QVector<QPair<QString, QString>> trackColumns = {
        {QStringLiteral("missing"), QStringLiteral("missing INTEGER NOT NULL DEFAULT 0")},
        {QStringLiteral("missing_since"), QStringLiteral("missing_since TEXT")},
    };
    for (const auto &column : trackColumns) {
        if (!SqlUtil::ensureColumn(m_db, QStringLiteral("tracks"), column.first, column.second, &m_lastError)) {
            return false;
        }
    }

    const QStringList fullMetadataStatements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS track_metadata (track_id INTEGER PRIMARY KEY, format INTEGER NOT NULL DEFAULT 1, raw_size INTEGER NOT NULL, data BLOB NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_missing ON tracks(missing)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(6, datetime('now'))"),
    };
    for (const QString &statement : fullMetadataStatements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v7: promote audio technical properties to tracks table for fast search indexing
    const QVector<QPair<QString, QString>> techColumns = {
        {QStringLiteral("sample_rate_hz"), QStringLiteral("sample_rate_hz INTEGER")},
        {QStringLiteral("bitrate_kbps"),   QStringLiteral("bitrate_kbps INTEGER")},
        {QStringLiteral("channels"),       QStringLiteral("channels INTEGER")},
        {QStringLiteral("codec"),          QStringLiteral("codec TEXT")},
    };
    for (const auto &column : techColumns) {
        if (!SqlUtil::ensureColumn(m_db, QStringLiteral("tracks"), column.first, column.second, &m_lastError)) {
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
                const qint64 trackId = bfQuery->columnInt64(1);
                const qint64 rawSize = bfQuery->columnInt64(2);
                const QByteArray blob = SqlUtil::columnBytes(*bfQuery, 3);
                const MetadataBlob::FullMetadata meta = MetadataBlob::decode(SqlUtil::blobSpan(blob), rawSize);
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
    //  - metadata_scanned distinguishes enumerated-only placeholder rows (0) from
    //    fully tag-read rows (1). Existing rows default to 1 so they are unaffected;
    //    only the new fast-pass insert writes 0. Browse/search queries filter
    //    metadata_scanned=1; the directory/file view intentionally does not.
    //  - bit_depth holds the lossless sample bit depth (lossy formats stay NULL).
    const QVector<QPair<QString, QString>> v8Columns = {
        {QStringLiteral("metadata_scanned"), QStringLiteral("metadata_scanned INTEGER NOT NULL DEFAULT 1")},
        {QStringLiteral("bit_depth"),        QStringLiteral("bit_depth INTEGER")},
    };
    for (const auto &column : v8Columns) {
        if (!SqlUtil::ensureColumn(m_db, QStringLiteral("tracks"), column.first, column.second, &m_lastError)) {
            return false;
        }
    }
    const QStringList v8Statements = {
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_metadata_scanned ON tracks(metadata_scanned)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(8, datetime('now'))"),
    };
    for (const QString &statement : v8Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v9: sort/reading names (Picard *sort tags) on tracks, folded into the
    // search index for non-Latin recall (romaji/kana sort names).
    const QVector<QPair<QString, QString>> sortColumns = {
        {QStringLiteral("title_sort"),        QStringLiteral("title_sort TEXT")},
        {QStringLiteral("artist_sort"),       QStringLiteral("artist_sort TEXT")},
        {QStringLiteral("album_artist_sort"), QStringLiteral("album_artist_sort TEXT")},
        {QStringLiteral("album_sort"),        QStringLiteral("album_sort TEXT")},
    };
    for (const auto &column : sortColumns) {
        if (!SqlUtil::ensureColumn(m_db, QStringLiteral("tracks"), column.first, column.second, &m_lastError)) {
            return false;
        }
    }

    // (A transient backfill that populated these columns from existing metadata
    // blobs lived here; removed now that the library has been rescanned. New/
    // updated rows get the sort columns from TagReader on scan.)

    const QStringList v9Statements = {
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(9, datetime('now'))"),
    };
    for (const QString &statement : v9Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v10: queryable genres. track_genres mirrors the GENRE tag(s) already
    // captured in each track's metadata blob into SQL rows, so genre browsing/
    // filtering doesn't need to decode a blob per track.
    const QStringList v10Statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS track_genres (track_id INTEGER NOT NULL, genre TEXT NOT NULL, genre_folded TEXT NOT NULL, PRIMARY KEY(track_id, genre_folded), FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_track_genres_folded ON track_genres(genre_folded)"),
    };
    for (const QString &statement : v10Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // One-time backfill from blobs already in the DB, guarded so it never
    // reruns: unlike v7's every-startup WHERE-clause backfill, decoding every
    // track's metadata blob on each launch would not scale to large libraries.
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

    // v11: per-track taste flags. AppCore applies these per song key so the
    // storage remains path-scoped and does not need recommender identity logic.
    const QStringList v11Statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS user_track_flags (track_path TEXT PRIMARY KEY, never_radio INTEGER NOT NULL DEFAULT 0, no_learn INTEGER NOT NULL DEFAULT 0, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(11, datetime('now'))"),
    };
    for (const QString &statement : v11Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v12: engine-side genre aliases. Raw track_genres rows stay as scanned;
    // radio lookups and scoring canonicalize through this table at session time.
    const QStringList v12Statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS genre_aliases (alias_folded TEXT PRIMARY KEY, canonical_folded TEXT NOT NULL, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO genre_aliases(alias_folded, canonical_folded, updated_at) VALUES('clássica', 'classical', datetime('now'))"),
        QStringLiteral("INSERT OR IGNORE INTO genre_aliases(alias_folded, canonical_folded, updated_at) VALUES('classique', 'classical', datetime('now'))"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(12, datetime('now'))"),
    };
    for (const QString &statement : v12Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v13: re-backfill queryable genres after the splitter learned about '|'
    // packed genre tags. Metadata blobs stay untouched; track_genres is the
    // derived index and can be rebuilt deterministically.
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

    // v14: per-library radio-only genre ignore list. Raw track_genres rows
    // remain visible; AppCore and radio lookup joins consult this table when
    // building a session snapshot.
    const QStringList v14Statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS radio_ignored_genres (genre_folded TEXT PRIMARY KEY, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(14, datetime('now'))"),
    };
    for (const QString &statement : v14Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v15: named runtime radio scoring-weight profiles. The active profile
    // remains the existing app_settings radio.scoringWeights value; this table
    // stores listable snapshots that muzaiten can apply without sqlite3.
    const QStringList v15Statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS radio_weight_profiles (name TEXT PRIMARY KEY, weights_json TEXT NOT NULL, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(15, datetime('now'))"),
    };
    for (const QString &statement : v15Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v16: per-content-group best-copy pins. The content-group ids come from
    // the read-only features.sqlite, but user preference lives in the
    // writable library DB.
    const QStringList v16Statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS content_group_pins (content_group_id INTEGER PRIMARY KEY, pinned_path TEXT NOT NULL, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(16, datetime('now'))"),
    };
    for (const QString &statement : v16Statements) {
        if (!execSql(m_db, statement, &m_lastError)) {
            return false;
        }
    }

    // v17: collapse artist/album rows accumulated by the old insert-first
    // upserts. References move to each practical-key group's oldest row before
    // duplicate rows are removed. Artwork follows albums as well so its foreign
    // key cannot block cleanup and cached art remains associated with the kept
    // album.
    {
        bool hasV17 = false;
        if (!hasMigrationVersion(17, hasV17)) return false;
        if (!hasV17) {
            const QStringList v17Statements = {
                QStringLiteral(
                    "UPDATE albums SET album_artist_id = ("
                    "SELECT MIN(kept.id) FROM artists duplicate "
                    "JOIN artists kept ON kept.name = duplicate.name "
                    "WHERE duplicate.id = albums.album_artist_id) "
                    "WHERE EXISTS (SELECT 1 FROM artists duplicate "
                    "JOIN artists kept ON kept.name = duplicate.name AND kept.id < duplicate.id "
                    "WHERE duplicate.id = albums.album_artist_id)"),
                QStringLiteral(
                    "UPDATE tracks SET album_id = ("
                    "SELECT MIN(kept.id) FROM albums duplicate "
                    "JOIN albums kept ON kept.title = duplicate.title "
                    "AND kept.album_artist_id IS duplicate.album_artist_id "
                    "WHERE duplicate.id = tracks.album_id) "
                    "WHERE EXISTS (SELECT 1 FROM albums duplicate "
                    "JOIN albums kept ON kept.title = duplicate.title "
                    "AND kept.album_artist_id IS duplicate.album_artist_id AND kept.id < duplicate.id "
                    "WHERE duplicate.id = tracks.album_id)"),
                QStringLiteral(
                    "UPDATE artwork SET album_id = ("
                    "SELECT MIN(kept.id) FROM albums duplicate "
                    "JOIN albums kept ON kept.title = duplicate.title "
                    "AND kept.album_artist_id IS duplicate.album_artist_id "
                    "WHERE duplicate.id = artwork.album_id) "
                    "WHERE EXISTS (SELECT 1 FROM albums duplicate "
                    "JOIN albums kept ON kept.title = duplicate.title "
                    "AND kept.album_artist_id IS duplicate.album_artist_id AND kept.id < duplicate.id "
                    "WHERE duplicate.id = artwork.album_id)"),
                QStringLiteral(
                    "DELETE FROM albums WHERE EXISTS (SELECT 1 FROM albums kept "
                    "WHERE kept.title = albums.title "
                    "AND kept.album_artist_id IS albums.album_artist_id AND kept.id < albums.id)"),
                QStringLiteral(
                    "DELETE FROM artists WHERE EXISTS (SELECT 1 FROM artists kept "
                    "WHERE kept.name = artists.name AND kept.id < artists.id)"),
                QStringLiteral("INSERT INTO schema_migrations(version, applied_at) VALUES(17, datetime('now'))"),
            };
            for (const QString &statement : v17Statements) {
                if (!execSql(m_db, statement, &m_lastError)) {
                    return false;
                }
            }
        }
    }

    // Derived exact-fold index for narrow song-identity traversal. This is
    // versioned separately from the library schema because it contains no
    // source data and can be rebuilt from tracks whenever FoldKey changes.
    const QStringList songIdentityStatements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS track_song_identity_keys (track_id INTEGER PRIMARY KEY, fallback_key TEXT NOT NULL, FOREIGN KEY(track_id) REFERENCES tracks(id) ON DELETE CASCADE)"),
        QStringLiteral("CREATE TABLE IF NOT EXISTS track_song_identity_meta (slot INTEGER PRIMARY KEY CHECK(slot = 1), key_version INTEGER NOT NULL)"),
    };
    for (const QString &statement : songIdentityStatements) {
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
    QList<std::tuple<qint64, QString, QString>> missingKeyRows;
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
            missingKeyRows.emplaceBack(missingKeys->columnInt64(0),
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
            const QStringList v18Statements = {
                QStringLiteral("UPDATE tracks SET date = NULL WHERE date = '0'"),
                QStringLiteral("INSERT INTO schema_migrations(version, applied_at) VALUES(18, datetime('now'))"),
            };
            for (const QString &statement : v18Statements) {
                if (!execSql(m_db, statement, &m_lastError)) {
                    return false;
                }
            }
        }
    }

    const QStringList songIdentityIndexStatements = {
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_recording_mbid ON tracks(musicbrainz_recording_id)"),
        QStringLiteral("CREATE INDEX IF NOT EXISTS idx_track_song_identity_fallback ON track_song_identity_keys(fallback_key)"),
    };
    for (const QString &statement : songIdentityIndexStatements) {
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

    return migration.commit();
}

QString Database::lastError() const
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
    qint64 pageSize = 0;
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
        const qint64 walBytes = ec ? 0 : static_cast<qint64>(sz);
        result.logFrames = std::max<qint64>(0, walBytes - 32) / result.frameBytes;
        result.checkpointedFrames = 0;
    }
    return result;
}

bool Database::writeWalFrame()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::writeWalFrame");
    return SqlUtil::writeWalFrame(m_db, &m_lastError);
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

qint64 Database::upsertArtist(const QString &name, const QString &sortName)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertArtist");
    const QString safeName = name.trimmed().isEmpty() ? QStringLiteral("[unknown]") : name.trimmed();
    if (m_scanSession) {
        const auto cached = m_artistIdCache.constFind(safeName);
        if (cached != m_artistIdCache.constEnd()) {
            return cached.value();
        }
    }
    qint64 id = 0;
    {
        auto select = SqlUtil::prepare(m_db, "SELECT id FROM artists WHERE name = ? ORDER BY id LIMIT 1;", &m_lastError);
        if (!select) return 0;
        SqlUtil::bindText(*select, 1, safeName);
        bool hadError = false;
        if (SqlUtil::stepChecked(*select, &hadError, &m_lastError)) {
            id = select->columnInt64(0);
        } else if (hadError) {
            return 0;
        }
    }
    if (id == 0) {
        auto insert = SqlUtil::prepare(m_db, "INSERT INTO artists(name, sort_name, musicbrainz_artist_id) VALUES(?, ?, NULL);", &m_lastError);
        if (!insert) return 0;
        SqlUtil::bindText(*insert, 1, safeName);
        SqlUtil::bindText(*insert, 2, sortName);
        if (!SqlUtil::execStmt(*insert, &m_lastError)) {
            return 0;
        }
        id = m_db.lastInsertRowId();
    }
    if (m_scanSession) {
        m_artistIdCache.insert(safeName, id);
    }
    return id;
}

qint64 Database::upsertAlbum(const Track &track, qint64 albumArtistId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertAlbum");
    const QString title = track.albumTitle.trimmed().isEmpty() ? QStringLiteral("[unknown album]") : track.albumTitle.trimmed();
    QString cacheKey;
    if (m_scanSession) {
        cacheKey = QString::number(albumArtistId) + QLatin1Char('\x1f') + title;
        const auto cached = m_albumIdCache.constFind(cacheKey);
        if (cached != m_albumIdCache.constEnd()) {
            return cached.value();
        }
    }
    qint64 id = 0;
    {
        auto select = SqlUtil::prepare(m_db, "SELECT id FROM albums WHERE title = ? AND album_artist_id = ? ORDER BY id LIMIT 1;", &m_lastError);
        if (!select) return 0;
        SqlUtil::bindText(*select, 1, title);
        select->bind(2, albumArtistId);
        bool hadError = false;
        if (SqlUtil::stepChecked(*select, &hadError, &m_lastError)) {
            id = select->columnInt64(0);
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
        SqlUtil::bindText(*insert, 3, track.date);
        SqlUtil::bindText(*insert, 4, track.originalDate);
        SqlUtil::bindText(*insert, 5, track.musicBrainz.releaseId);
        SqlUtil::bindText(*insert, 6, track.musicBrainz.releaseGroupId);
        if (!SqlUtil::execStmt(*insert, &m_lastError)) {
            return 0;
        }
        id = m_db.lastInsertRowId();
    }
    if (m_scanSession) {
        m_albumIdCache.insert(cacheKey, id);
    }
    return id;
}

bool Database::updateTrackSongIdentityKey(qint64 trackId, const QString &artist, const QString &title)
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

bool Database::updateTrackSongIdentityKey(SqliteStmt &stmt, qint64 trackId, const QString &artist, const QString &title)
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
    const qint64 artistId = upsertArtist(track.albumArtistName.isEmpty() ? track.artistName : track.albumArtistName);
    if (artistId == 0) {
        return false;
    }
    const qint64 albumId = upsertAlbum(track, artistId);
    if (albumId == 0) {
        return false;
    }

    qint64 trackId = 0;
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
        SqlUtil::bindText(*stmt, 17, track.date);
        SqlUtil::bindText(*stmt, 18, track.originalDate);
        SqlUtil::bindText(*stmt, 19, track.musicBrainz.recordingId);
        SqlUtil::bindText(*stmt, 20, track.musicBrainz.trackId);
        SqlUtil::bindText(*stmt, 21, track.musicBrainz.releaseId);
        stmt->bind(22, track.fileSize);
        stmt->bind(23, track.fileMtime);
        SqlUtil::bindText(*stmt, 24, track.scanError);
        if (track.sampleRateHz > 0) stmt->bind(25, track.sampleRateHz); else stmt->bindNull(25);
        if (track.bitrateKbps > 0) stmt->bind(26, track.bitrateKbps); else stmt->bindNull(26);
        if (track.channels > 0) stmt->bind(27, track.channels); else stmt->bindNull(27);
        if (!track.codec.isEmpty()) SqlUtil::bindText(*stmt, 28, track.codec); else stmt->bindNull(28);
        if (track.bitDepth > 0) stmt->bind(29, track.bitDepth); else stmt->bindNull(29);
        if (!track.titleSort.isEmpty()) SqlUtil::bindText(*stmt, 30, track.titleSort); else stmt->bindNull(30);
        if (!track.artistSort.isEmpty()) SqlUtil::bindText(*stmt, 31, track.artistSort); else stmt->bindNull(31);
        if (!track.albumArtistSort.isEmpty()) SqlUtil::bindText(*stmt, 32, track.albumArtistSort); else stmt->bindNull(32);
        if (!track.albumSort.isEmpty()) SqlUtil::bindText(*stmt, 33, track.albumSort); else stmt->bindNull(33);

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

    if (!track.fullMetadataBlob.isEmpty()) {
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
        const MetadataBlob::FullMetadata meta = MetadataBlob::decode(SqlUtil::blobSpan(track.fullMetadataBlob), track.fullMetadataRawSize);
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

bool Database::insertEnumeratedPlaceholders(const QVector<Track> &tracks)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::insertEnumeratedPlaceholders");
    if (tracks.isEmpty()) {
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

bool Database::insertEnumeratedPlaceholdersInTransaction(const QVector<Track> &tracks)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::insertEnumeratedPlaceholdersInTransaction");
    if (tracks.isEmpty()) {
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
        if (!track.artistName.isEmpty()) SqlUtil::bindText(*query, 5, track.artistName); else query->bindNull(5);
        if (!track.albumArtistName.isEmpty()) SqlUtil::bindText(*query, 6, track.albumArtistName); else query->bindNull(6);
        if (!track.albumTitle.isEmpty()) SqlUtil::bindText(*query, 7, track.albumTitle); else query->bindNull(7);
        if (track.trackNumber > 0) query->bind(8, track.trackNumber); else query->bindNull(8);
        query->bind(9, track.fileSize);
        query->bind(10, track.fileMtime);
        bool hadError = false;
        if (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            const qint64 trackId = query->columnInt64(0);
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

QStringList Database::enumeratedOnlyPaths(const QString &parentDir, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enumeratedOnlyPaths");
    QStringList paths;
    QString sql = QStringLiteral("SELECT t.path FROM tracks t WHERE t.metadata_scanned = 0 AND t.missing = 0");
    if (!parentDir.isEmpty()) {
        sql += QStringLiteral(" AND t.parent_dir = ?");
    }
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (limit > 0) {
        sql += QStringLiteral(" LIMIT %1").arg(limit);
    }
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return paths;
    if (!parentDir.isEmpty()) {
        SqlUtil::bindText(*query, 1, parentDir);
    }
    while (SqlUtil::step(*query)) {
        paths.append(SqlUtil::columnString(*query, 0));
    }
    return paths;
}

int Database::enumeratedOnlyCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enumeratedOnlyCount");
    QString sql = QStringLiteral("SELECT COUNT(*) FROM tracks t WHERE t.metadata_scanned = 0 AND t.missing = 0");
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    auto query = SqlUtil::prepare(m_db, sql);
    if (query && SqlUtil::step(*query)) {
        return query->columnInt(0);
    }
    return 0;
}

std::expected<QHash<QString, TrackFingerprint>, QString> Database::trackFingerprints(const QString &rootPrefix) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackFingerprints");
    QHash<QString, TrackFingerprint> fingerprints;
    QString error;
    auto query = SqlUtil::prepare(
        m_db,
        rootPrefix.isEmpty()
            ? std::string_view("SELECT path, file_mtime, file_size, metadata_scanned, missing FROM tracks;")
            : std::string_view("SELECT path, file_mtime, file_size, metadata_scanned, missing FROM tracks "
                               "WHERE path = ? OR (path >= ? AND path < ?);"),
        &error);
    if (!query) {
        return std::unexpected(error);
    }
    if (!rootPrefix.isEmpty()) {
        // Binary path order puts every descendant between the slash prefix
        // and the same prefix ending in the next ASCII character.
        QString lower = rootPrefix;
        if (!lower.endsWith(QLatin1Char('/'))) lower += QLatin1Char('/');
        QString upper = lower;
        upper.back() = QLatin1Char('0');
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
        fingerprints.insert(SqlUtil::columnString(*query, 0), fingerprint);
    }
    if (hadError) {
        return std::unexpected(error);
    }
    return fingerprints;
}

int Database::markTracksMissing(const QStringList &paths)
{
    const auto changed = setTracksMissing(paths, true);
    return changed ? static_cast<int>(changed->size()) : -1;
}

std::optional<QStringList> Database::setTracksMissing(const QStringList &paths, bool missing)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setTracksMissing");
    QStringList changed;
    if (paths.isEmpty()) return changed;

    SqlUtil::SavepointQt transaction(m_db, &m_lastError);
    if (!transaction.active()) return std::nullopt;
    constexpr qsizetype chunkSize = 500;
    const QString update = missing
        ? QStringLiteral("UPDATE tracks SET missing=1, missing_since=datetime('now') WHERE missing=0")
        : QStringLiteral("UPDATE tracks SET missing=0, missing_since=NULL WHERE missing=1");
    for (qsizetype start = 0; start < paths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, paths.size() - start);
        auto query = SqlUtil::prepare(
            m_db,
            update + QStringLiteral(" AND path IN (%1) RETURNING path").arg(SqlUtil::sqlPlaceholdersQt(count)),
            &m_lastError);
        if (!query) return std::nullopt;
        for (qsizetype i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, paths.at(start + i));
        }
        bool hadError = false;
        while (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            changed.append(SqlUtil::columnString(*query, 0));
        }
        if (hadError) return std::nullopt;
    }
    if (!transaction.commit()) return std::nullopt;
    return changed;
}

QStringList Database::missingTrackPaths() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::missingTrackPaths");
    QStringList paths;
    auto query = SqlUtil::prepare(m_db, "SELECT path FROM tracks WHERE missing = 1 ORDER BY path;");
    if (!query) return paths;
    while (SqlUtil::step(*query)) {
        paths.push_back(SqlUtil::columnString(*query, 0));
    }
    return paths;
}

QList<Database::TrackMatchRow> Database::trackMatchRows() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackMatchRows");
    QList<TrackMatchRow> rows;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT path, artist_name, title, musicbrainz_recording_id FROM tracks WHERE missing = 0;");
    if (!query) return rows;
    while (SqlUtil::step(*query)) {
        rows.emplaceBack(SqlUtil::columnString(*query, 0), SqlUtil::columnString(*query, 1),
                         SqlUtil::columnString(*query, 2), SqlUtil::columnString(*query, 3));
    }
    return rows;
}

QList<Database::TrackMatchRow> Database::trackMatchRowsForIdentityKeys(
    const QStringList &paths,
    const QStringList &recordingMbids,
    const QStringList &fallbackKeys) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackMatchRowsForIdentityKeys");
    QList<TrackMatchRow> rows;
    QSet<QString> seenPaths;
    constexpr qsizetype kChunk = 500;

    const auto appendMatches = [this, &rows, &seenPaths, kChunk](QStringList values,
                                                                 const QString &join,
                                                                 const QString &valueExpression,
                                                                 const QString &extraPredicate) {
        values.removeAll(QString());
        values.removeDuplicates();
        for (qsizetype start = 0; start < values.size(); start += kChunk) {
            const qsizetype count = std::min(kChunk, values.size() - start);
            QString sql = QStringLiteral(
                "SELECT t.path, t.artist_name, t.title, t.musicbrainz_recording_id "
                "FROM tracks t %1 WHERE t.missing = 0 AND %2 IN (%3)")
                              .arg(join, valueExpression, SqlUtil::sqlPlaceholdersQt(count));
            if (!extraPredicate.isEmpty()) {
                sql += QStringLiteral(" AND ") + extraPredicate;
            }
            auto query = SqlUtil::prepare(m_db, sql);
            if (!query) continue;
            for (qsizetype i = 0; i < count; ++i) {
                SqlUtil::bindText(*query, static_cast<int>(i) + 1, values.at(start + i));
            }
            while (SqlUtil::step(*query)) {
                const QString path = SqlUtil::columnString(*query, 0);
                if (seenPaths.contains(path)) {
                    continue;
                }
                seenPaths.insert(path);
                rows.emplaceBack(path, SqlUtil::columnString(*query, 1), SqlUtil::columnString(*query, 2),
                                 SqlUtil::columnString(*query, 3));
            }
        }
    };

    appendMatches(paths, {}, QStringLiteral("t.path"), {});
    appendMatches(recordingMbids, {}, QStringLiteral("t.musicbrainz_recording_id"), {});
    appendMatches(fallbackKeys,
                  QStringLiteral("JOIN track_song_identity_keys i ON i.track_id = t.id"),
                  QStringLiteral("i.fallback_key"),
                  QStringLiteral("(t.musicbrainz_recording_id IS NULL OR t.musicbrainz_recording_id = '')"));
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

std::optional<QStringList> Database::removeMissingTracks(const QStringList &paths)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeMissingTracks");
    QStringList removed;
    if (paths.isEmpty()) return removed;

    QStringList uniquePaths = paths;
    uniquePaths.removeDuplicates();

    SqlUtil::SavepointQt transaction(m_db, &m_lastError);
    if (!transaction.active()) return std::nullopt;
    constexpr qsizetype chunkSize = 500;
    for (qsizetype start = 0; start < uniquePaths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, uniquePaths.size() - start);
        auto query = SqlUtil::prepare(
            m_db,
            QStringLiteral("DELETE FROM tracks WHERE missing = 1 AND path IN (%1) RETURNING path")
                .arg(SqlUtil::sqlPlaceholdersQt(count)),
            &m_lastError);
        if (!query) return std::nullopt;
        for (qsizetype i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, uniquePaths.at(start + i));
        }
        bool hadError = false;
        while (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            removed.append(SqlUtil::columnString(*query, 0));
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

MetadataBlob::FullMetadata Database::fullMetadata(const QString &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::fullMetadata");
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT m.raw_size, m.data FROM track_metadata m JOIN tracks t ON t.id = m.track_id WHERE t.path = ?;");
    if (!query) return {};
    SqlUtil::bindText(*query, 1, path);
    if (SqlUtil::step(*query)) {
        const qint64 rawSize = query->columnInt64(0);
        const QByteArray blob = SqlUtil::columnBytes(*query, 1);
        return MetadataBlob::decode(SqlUtil::blobSpan(blob), rawSize);
    }
    return {};
}

QStringList Database::genresForTrack(const QString &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genresForTrack");
    QStringList genres;
    auto query = SqlUtil::prepare(
        m_db,
        "SELECT g.genre FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE t.path = ? ORDER BY g.genre_folded;");
    if (!query) return genres;
    SqlUtil::bindText(*query, 1, path);
    while (SqlUtil::step(*query)) {
        genres.append(SqlUtil::columnString(*query, 0));
    }
    return genres;
}

QHash<QString, int> Database::genreTrackCounts(int *taggedTrackTotal) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreTrackCounts");
    QHash<QString, int> counts;
    // track_genres' primary key is (track_id, genre_folded), so COUNT(*) per
    // genre_folded is already a distinct-track count.
    if (auto query = SqlUtil::prepare(m_db, "SELECT genre_folded, COUNT(*) FROM track_genres GROUP BY genre_folded;")) {
        while (SqlUtil::step(*query)) {
            counts.insert(SqlUtil::columnString(*query, 0), query->columnInt(1));
        }
    }
    if (taggedTrackTotal != nullptr) {
        *taggedTrackTotal = 0;
        if (auto totalQuery = SqlUtil::prepare(m_db, "SELECT COUNT(DISTINCT track_id) FROM track_genres;");
            totalQuery && SqlUtil::step(*totalQuery)) {
            *taggedTrackTotal = totalQuery->columnInt(0);
        }
    }
    return counts;
}

QVector<QPair<QString, int>> Database::genreCountsForArtist(const QString &albumArtist) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreCountsForArtist");
    QVector<QPair<QString, int>> counts;
    if (albumArtist.isEmpty()) {
        return counts;
    }

    QString sql = QStringLiteral(
        "SELECT g.genre_folded, COUNT(*) "
        "FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE t.album_artist_name = ? AND t.missing = 0 AND %1")
        .arg(visibleTrackPredicate(QStringLiteral("t"), m_showGuessedPlaceholders));
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" GROUP BY g.genre_folded ORDER BY COUNT(*) DESC, g.genre_folded");

    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return counts;
    SqlUtil::bindText(*query, 1, albumArtist);
    while (SqlUtil::step(*query)) {
        counts.push_back({SqlUtil::columnString(*query, 0), query->columnInt(1)});
    }
    return counts;
}

QStringList Database::sampleArtistsForGenre(const QString &folded, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::sampleArtistsForGenre");
    QStringList artists;
    if (folded.isEmpty() || limit <= 0) {
        return artists;
    }

    auto query = SqlUtil::prepare(
        m_db,
        "SELECT DISTINCT t.artist_name "
        "FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE g.genre_folded = ? AND t.artist_name IS NOT NULL AND t.artist_name <> '' "
        "ORDER BY t.artist_name COLLATE NOCASE, t.artist_name "
        "LIMIT ?;");
    if (!query) return artists;
    SqlUtil::bindText(*query, 1, folded);
    query->bind(2, limit);
    while (SqlUtil::step(*query)) {
        artists.append(SqlUtil::columnString(*query, 0));
    }
    return artists;
}

QHash<QString, QString> Database::genreAliases() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreAliases");
    QHash<QString, QString> aliases;
    if (auto query = SqlUtil::prepare(m_db, "SELECT alias_folded, canonical_folded FROM genre_aliases;")) {
        while (SqlUtil::step(*query)) {
            aliases.insert(SqlUtil::columnString(*query, 0), SqlUtil::columnString(*query, 1));
        }
    }
    return aliases;
}

bool Database::setGenreAlias(const QString &alias, const QString &canonical)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setGenreAlias");
    const std::string aliasFolded = GenreTags::folded(alias.toStdString());
    const std::string canonicalFolded = GenreTags::folded(canonical.toStdString());
    if (aliasFolded.empty() || canonicalFolded.empty()) {
        m_lastError = QStringLiteral("Genre alias and canonical genre are required");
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

bool Database::removeGenreAlias(const QString &alias)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeGenreAlias");
    const std::string aliasFolded = GenreTags::folded(alias.toStdString());
    if (aliasFolded.empty()) {
        m_lastError = QStringLiteral("Genre alias is required");
        return false;
    }

    auto query = SqlUtil::prepare(m_db, "DELETE FROM genre_aliases WHERE alias_folded = ?;", &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, aliasFolded);
    return SqlUtil::execStmt(*query, &m_lastError);
}

QSet<QString> Database::ignoredRadioGenres() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::ignoredRadioGenres");
    QSet<QString> ignored;
    if (auto query = SqlUtil::prepare(m_db, "SELECT genre_folded FROM radio_ignored_genres;")) {
        while (SqlUtil::step(*query)) {
            ignored.insert(SqlUtil::columnString(*query, 0));
        }
    }
    return ignored;
}

bool Database::setRadioGenreIgnored(const QString &genreFolded, bool ignored)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setRadioGenreIgnored");
    const std::string folded = GenreTags::folded(genreFolded.toStdString());
    if (folded.empty()) {
        m_lastError = QStringLiteral("Genre is required");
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

QVector<Artist> Database::albumArtists() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::albumArtists");
    QVector<Artist> artists;
    QString sql = QStringLiteral("SELECT album_artist_name, COUNT(DISTINCT album_title) FROM tracks t WHERE t.missing = 0 AND ")
        + visibleTrackPredicate(QStringLiteral("t"), m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (prepareExclusionFilter()) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    sql += QStringLiteral(" GROUP BY album_artist_name ORDER BY lower(album_artist_name)");
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return artists;
    while (SqlUtil::step(*query)) {
        Artist artist;
        artist.name = SqlUtil::columnString(*query, 0);
        artist.albumCount = query->columnInt(1);
        artists.push_back(artist);
    }
    return artists;
}

QVector<Album> Database::albumsForArtist(const QString &albumArtist) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::albumsForArtist");
    QVector<Album> albums;
    const QString effectiveTrackRating = effectiveRatingSql(QStringLiteral("t.rating_0_100"),
                                                            QStringLiteral("utr.rating_0_100"),
                                                            QStringLiteral("p.status"));
    const QString excludedClause = prepareExclusionFilter()
        ? QStringLiteral(" AND mzt_path_excluded(t.path) = 0")
        : QString();
    auto query = SqlUtil::prepare(
        m_db,
        QStringLiteral(
            "SELECT t.album_title, MIN(t.date), COUNT(*), "
            "AVG(%1), "
            "COUNT(%1), "
            "MIN(t.parent_dir), uar.rating_0_100, "
            "MIN(t.original_date), MAX(t.file_mtime) "
            "FROM tracks t "
            "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
            "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
            "LEFT JOIN user_album_ratings uar ON uar.album_artist_name = t.album_artist_name AND uar.album_title = t.album_title "
            "WHERE t.album_artist_name = ? AND t.missing = 0 AND %3 %2%4 "
            "GROUP BY t.album_title, uar.rating_0_100")
            .arg(effectiveTrackRating,
                 hasScanRoots(m_db) ? QStringLiteral("AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots())) : QString(),
                 visibleTrackPredicate(QStringLiteral("t"), m_showGuessedPlaceholders),
                 excludedClause));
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
        albums.push_back(album);
    }
    return albums;
}

QVector<Database::AlbumWithPath> Database::allAlbumsWithRepresentativePath() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allAlbumsWithRepresentativePath");
    QVector<AlbumWithPath> albums;
    const QString effectiveTrackRating = effectiveRatingSql(QStringLiteral("t.rating_0_100"),
                                                            QStringLiteral("utr.rating_0_100"),
                                                            QStringLiteral("p.status"));
    const QString excludedClause = prepareExclusionFilter()
        ? QStringLiteral(" AND mzt_path_excluded(t.path) = 0")
        : QString();
    auto query = SqlUtil::prepare(
        m_db,
        QStringLiteral(
            "SELECT t.album_artist_name, t.album_title, MIN(t.date), COUNT(*), "
            "AVG(%1), "
            "COUNT(%1), "
            "MIN(t.parent_dir), uar.rating_0_100, "
            "MIN(t.original_date), MAX(t.file_mtime), MIN(t.path) "
            "FROM tracks t "
            "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
            "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
            "LEFT JOIN user_album_ratings uar ON uar.album_artist_name = t.album_artist_name AND uar.album_title = t.album_title "
            "WHERE t.missing = 0 AND %3 %2%4 "
            "GROUP BY t.album_artist_name, t.album_title, uar.rating_0_100")
            .arg(effectiveTrackRating,
                 hasScanRoots(m_db) ? QStringLiteral("AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots())) : QString(),
                 visibleTrackPredicate(QStringLiteral("t"), m_showGuessedPlaceholders),
                 excludedClause));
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

QVector<Track> Database::tracksForArtist(const QString &albumArtist, const QString &albumTitleFilter) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForArtist");
    return tracksForArtist(albumArtist,
                           albumTitleFilter.isEmpty() ? QStringList() : QStringList{albumTitleFilter});
}

QVector<Track> Database::tracksForArtist(const QString &albumArtist, const QStringList &albumTitleFilters) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForArtist");
    QStringList filters = albumTitleFilters;
    filters.removeAll(QString());

    QVector<Track> tracks;
    QString sql = trackSelectPrefix()
        + QStringLiteral("WHERE t.album_artist_name = ? AND t.missing = 0 AND ")
        + visibleTrackPredicate(QStringLiteral("t"), m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (prepareExclusionFilter()) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    if (!filters.isEmpty()) {
        sql += QStringLiteral(" AND t.album_title IN (%1)").arg(SqlUtil::sqlPlaceholdersQt(filters.size()));
    }
    sql += QStringLiteral(" ORDER BY lower(t.album_title), t.disc_number, t.track_number, lower(t.title)");
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    int bindIdx = 1;
    SqlUtil::bindText(*query, bindIdx++, albumArtist);
    for (const QString &filter : filters) {
        SqlUtil::bindText(*query, bindIdx++, filter);
    }
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

QVector<Track> Database::allTracks(const QStringList &albumTitleFilters) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allTracks");
    QStringList filters = albumTitleFilters;
    filters.removeAll(QString());

    QVector<Track> tracks;
    QString sql = trackSelectPrefix()
        + QStringLiteral("WHERE t.missing = 0 AND ")
        + visibleTrackPredicate(QStringLiteral("t"), m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (prepareExclusionFilter()) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    if (!filters.isEmpty()) {
        sql += QStringLiteral(" AND t.album_title IN (%1)").arg(SqlUtil::sqlPlaceholdersQt(filters.size()));
    }
    sql += QStringLiteral(" ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title)");
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    int bindIdx = 1;
    for (const QString &filter : filters) {
        SqlUtil::bindText(*query, bindIdx++, filter);
    }
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

Track Database::trackForPath(const QString &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackForPath");
    auto query = SqlUtil::prepare(m_db, trackSelectPrefix() + QStringLiteral("WHERE t.path = ?"));
    if (!query) return {};
    SqlUtil::bindText(*query, 1, path);
    if (!SqlUtil::step(*query)) {
        return {};
    }
    return readTrackRow(*query);
}

QVector<Track> Database::tracksForPaths(const QStringList &paths) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForPaths");
    QHash<QString, Track> found;
    QStringList uniquePaths;
    QSet<QString> seen;
    for (const auto &path : paths) {
        if (!path.isEmpty() && !seen.contains(path)) {
            seen.insert(path);
            uniquePaths.push_back(path);
        }
    }
    constexpr qsizetype chunkSize = 500;
    for (qsizetype start = 0; start < uniquePaths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, uniquePaths.size() - start);
        auto query = SqlUtil::prepare(
            m_db,
            trackSelectPrefix() + QStringLiteral("WHERE t.path IN (%1)").arg(SqlUtil::sqlPlaceholdersQt(count)),
            &m_lastError);
        if (!query) return {};
        for (qsizetype i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, uniquePaths.at(start + i));
        }
        bool hadError = false;
        while (SqlUtil::stepChecked(*query, &hadError, &m_lastError)) {
            Track track = readTrackRow(*query);
            found.insert(track.path, std::move(track));
        }
        if (hadError) return {};
    }
    QVector<Track> result;
    result.reserve(paths.size());
    for (const auto &path : paths) result.push_back(found.value(path));
    return result;
}

void Database::enrichTrackForStatus(Track &track) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enrichTrackForStatus");
    if (track.path.isEmpty()) {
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

QVector<Track> Database::searchTracksLike(const QString &text, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::searchTracksLike");
    QVector<Track> tracks;
    const QString needle = text.trimmed();
    if (needle.isEmpty() || limit <= 0) {
        return tracks;
    }

    auto query = SqlUtil::prepare(
        m_db,
        trackSelectPrefix() + QStringLiteral(
            "WHERE t.missing = 0 AND (t.title LIKE ? ESCAPE '\\' OR t.artist_name LIKE ? ESCAPE '\\' "
            "OR t.album_artist_name LIKE ? ESCAPE '\\' OR t.album_title LIKE ? ESCAPE '\\' OR t.filename LIKE ? ESCAPE '\\') "
            "ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title) "
            "LIMIT ?"));
    if (!query) return tracks;
    const QString escaped = SqlUtil::likeEscaped(needle);
    const QString pattern = QStringLiteral("%%%1%%").arg(escaped);
    for (int i = 1; i <= 5; ++i) {
        SqlUtil::bindText(*query, i, pattern);
    }
    query->bind(6, limit);
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

bool Database::setUserTrackRating(const QString &trackPath, int rating0To100)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setUserTrackRating");
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        m_lastError = QStringLiteral("Invalid rating");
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

Database::TrackRatingSnapshot Database::trackRatingSnapshot(const QString &trackPath) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackRatingSnapshot");
    TrackRatingSnapshot snapshot;
    if (!m_db.isOpen() || trackPath.isEmpty()) {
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

bool Database::clearUserTrackRating(const QString &trackPath)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearUserTrackRating");
    auto query = SqlUtil::prepare(m_db, "DELETE FROM user_track_ratings WHERE track_path = ?;", &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::setTrackFlag(const QString &trackPath, TrackFlag flag, bool on)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setTrackFlag");
    if (trackPath.isEmpty()) {
        m_lastError = QStringLiteral("Track path is required");
        return false;
    }
    const QString column = trackFlagColumn(flag);
    if (column.isEmpty()) {
        m_lastError = QStringLiteral("Invalid track flag");
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        QStringLiteral(
            "INSERT INTO user_track_flags(track_path, %1, updated_at) VALUES(?, ?, datetime('now')) "
            "ON CONFLICT(track_path) DO UPDATE SET %1=excluded.%1, updated_at=datetime('now')")
            .arg(column),
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    query->bind(2, on ? 1 : 0);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::trackFlag(const QString &trackPath, TrackFlag flag) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackFlag");
    const QString column = trackFlagColumn(flag);
    if (trackPath.isEmpty() || column.isEmpty()) {
        return false;
    }

    auto query = SqlUtil::prepare(
        m_db,
        QStringLiteral("SELECT %1 FROM user_track_flags WHERE track_path = ?").arg(column));
    if (!query) return false;
    SqlUtil::bindText(*query, 1, trackPath);
    if (!SqlUtil::step(*query)) {
        return false;
    }
    return query->columnInt(0) != 0;
}

QSet<QString> Database::flaggedPaths(TrackFlag flag) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::flaggedPaths");
    QSet<QString> paths;
    const QString column = trackFlagColumn(flag);
    if (column.isEmpty()) {
        return paths;
    }

    if (auto query = SqlUtil::prepare(m_db, QStringLiteral("SELECT track_path FROM user_track_flags WHERE %1 <> 0").arg(column))) {
        while (SqlUtil::step(*query)) {
            paths.insert(SqlUtil::columnString(*query, 0));
        }
    }
    return paths;
}

bool Database::setPendingTrackRatingWrite(const QString &trackPath, int rating0To100, const QString &status, const QString &lastError)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setPendingTrackRatingWrite");
    static const QStringList allowed = {
        QStringLiteral("pending"),
        QStringLiteral("synced"),
        QStringLiteral("blocked_no_writable_path"),
        QStringLiteral("failed"),
    };
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0 || !allowed.contains(status)) {
        m_lastError = QStringLiteral("Invalid pending rating write");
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
    SqlUtil::bindText(*query, 4, lastError);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::clearPendingTrackRatingWrite(const QString &trackPath, int expectedRating)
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

bool Database::recordRatingWriteFailure(const QString &trackPath, int expectedRating,
                                      const QString &status, const QString &error)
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
    SqlUtil::bindText(*query, 4, error);
    SqlUtil::bindText(*query, 5, trackPath);
    query->bind(6, expectedRating);
    return SqlUtil::execStmt(*query, &m_lastError);
}

QVector<Track> Database::tracksWithUserRatings() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksWithUserRatings");
    QVector<Track> tracks;
    auto query = SqlUtil::prepare(
        m_db,
        QStringLiteral("SELECT %1 "
                       "FROM user_track_ratings utr JOIN tracks t ON t.path = utr.track_path "
                       "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
                       "ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title)")
            .arg(QString::fromLatin1(kTrackSelectColumns)));
    if (!query) return tracks;
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

QVector<Track> Database::tracksWithPendingRatingWrites() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksWithPendingRatingWrites");
    QVector<Track> tracks;
    auto query = SqlUtil::prepare(
        m_db,
        QStringLiteral("SELECT %1, p.rating_0_100 "
                       "FROM pending_track_rating_writes p JOIN tracks t ON t.path = p.track_path "
                       "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
                       "WHERE p.status IN (%2) "
                       "ORDER BY p.updated_at ASC")
            .arg(QString::fromLatin1(kTrackSelectColumns),
                 QString::fromLatin1(kRatingOverlayStatusesSql)));
    if (!query) return tracks;
    while (SqlUtil::step(*query)) {
        Track track = readTrackRow(*query);
        track.hasUserRating = true;
        track.effectiveRating0To100 = query->columnInt(kTrackSelectColumnCount);
        tracks.push_back(track);
    }
    return tracks;
}

bool Database::updateScannedTrackRating(const QString &trackPath, int rating0To100, Rating::Source source, qint64 fileSize, qint64 fileMtime)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::updateScannedTrackRating");
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        m_lastError = QStringLiteral("Invalid scanned rating");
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

bool Database::setUserAlbumRating(const QString &albumArtistName, const QString &albumTitle, int rating0To100)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setUserAlbumRating");
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        m_lastError = QStringLiteral("Invalid rating");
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

bool Database::clearUserAlbumRating(const QString &albumArtistName, const QString &albumTitle)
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

QVector<Database::RadioWeightProfile> Database::radioWeightProfiles() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioWeightProfiles");
    QVector<RadioWeightProfile> profiles;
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

QString Database::radioWeightProfile(const QString &name) const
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

bool Database::saveRadioWeightProfile(const QString &name, const QString &weightsJson)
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

bool Database::removeRadioWeightProfile(const QString &name)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeRadioWeightProfile");
    auto query = SqlUtil::prepare(m_db, "DELETE FROM radio_weight_profiles WHERE name = ?;", &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, name);
    return SqlUtil::execStmt(*query, &m_lastError);
}

QString Database::contentGroupPin(qint64 groupId) const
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

QHash<qint64, QString> Database::contentGroupPins() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::contentGroupPins");
    QHash<qint64, QString> pins;
    if (auto query = SqlUtil::prepare(m_db, "SELECT content_group_id, pinned_path FROM content_group_pins;")) {
        while (SqlUtil::step(*query)) {
            pins.insert(query->columnInt64(0), SqlUtil::columnString(*query, 1));
        }
    }
    return pins;
}

bool Database::setContentGroupPin(qint64 groupId, const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setContentGroupPin");
    if (m_rejectContentGroupPinWrites) {
        m_lastError = QStringLiteral("Legacy content-group pin writes are disabled while Core is active");
        return false;
    }
    if (groupId < 0 || path.isEmpty()) {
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

bool Database::removeContentGroupPin(qint64 groupId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeContentGroupPin");
    if (m_rejectContentGroupPinWrites) {
        m_lastError = QStringLiteral("Legacy content-group pin writes are disabled while Core is active");
        return false;
    }
    auto query = SqlUtil::prepare(m_db, "DELETE FROM content_group_pins WHERE content_group_id = ?;", &m_lastError);
    if (!query) return false;
    query->bind(1, groupId);
    return SqlUtil::execStmt(*query, &m_lastError);
}

QString Database::setting(const QString &key, const QString &fallback) const
{
    return m_settingsMirror ? m_settingsMirror->setting(key, fallback) : fallback;
}

QStringList Database::settingKeys(const QString &prefix) const
{
    return m_settingsMirror ? m_settingsMirror->settingKeys(prefix) : QStringList{};
}

bool Database::setSetting(const QString &key, const QString &value)
{
    return m_settingsMirror && m_settingsMirror->setSetting(key, value);
}

void Database::persistSetting(const QString &key, const QString &value,
                              muzaiten::native::AliveToken guard, std::function<void(bool, QString)> done)
{
    if (!m_settingsMirror) {
        if (done) {
            done(false, QStringLiteral("Settings store is unavailable."));
        }
        return;
    }
    m_settingsMirror->persistSetting(key, value, std::move(guard), std::move(done));
}

bool Database::removeSetting(const QString &key)
{
    return m_settingsMirror && m_settingsMirror->removeSetting(key);
}

std::vector<std::string> Database::effectiveExcludedDirectories() const
{
    const QString raw = setting(QStringLiteral("scan.excludedDirectories"));
    if (raw.isEmpty()) {
        return muzaiten::scanner::defaultExcludedDirectories();
    }
    const QByteArray utf8 = raw.toUtf8();
    return muzaiten::scanner::DirectoryExclusionMatcher::parseJsonArrayOrDefaults(
        std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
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
        r.reserve(static_cast<std::size_t>(enabled.size()));
        for (const ScanRoot &sr : enabled) {
            r.push_back(sr.path.toUtf8().toStdString());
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

QVector<LinkRoot> Database::linkRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::linkRoots");
    QVector<LinkRoot> roots;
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
        roots.push_back(root);
    }
    return roots;
}

bool Database::saveLinkRoot(const LinkRoot &linkRoot)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::saveLinkRoot");
    if (muzaiten::native::trim(linkRoot.sourcePrefix).empty() || muzaiten::native::trim(linkRoot.targetPrefix).empty()) {
        m_lastError = QStringLiteral("Link root source and target prefixes are required");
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

QVector<ScanRoot> Database::scanRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::scanRoots");
    QVector<ScanRoot> roots;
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
        roots.push_back(root);
    }
    return roots;
}

QVector<ScanRoot> Database::enabledScanRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enabledScanRoots");
    QVector<ScanRoot> roots;
    for (const ScanRoot &root : scanRoots()) {
        if (root.scanEnabled) {
            roots.push_back(root);
        }
    }
    return roots;
}

QVector<ScanRoot> Database::enabledLibraryRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enabledLibraryRoots");
    QVector<ScanRoot> roots;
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
    const QString path = cleanRootPath(root.path);
    if (path.trimmed().isEmpty()) {
        m_lastError = QStringLiteral("Source directory path is required");
        return false;
    }

    const std::filesystem::path rootFsPath = SqlUtil::fsPath(path);
    std::error_code ec;
    const std::filesystem::file_status st = std::filesystem::symlink_status(rootFsPath, ec);
    if (ec || !std::filesystem::exists(st) || !std::filesystem::is_directory(st)
        || std::filesystem::is_symlink(st)) {
        m_lastError = QStringLiteral("Source directory must be an existing non-symlink directory");
        return false;
    }

    const QString leafName = SqlUtil::fromUtf8(rootFsPath.filename().string());
    const QString fallbackName = leafName.isEmpty() ? path : leafName;
    const QString name = root.name.trimmed().isEmpty() ? fallbackName : root.name.trimmed();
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

bool Database::setScanRootLastScanned(int id, const QString &lastError)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setScanRootLastScanned");
    auto query = SqlUtil::prepare(
        m_db,
        "UPDATE scan_roots "
        "SET last_scanned_at = datetime('now'), last_error = ?, updated_at = datetime('now') "
        "WHERE id = ?;",
        &m_lastError);
    if (!query) return false;
    SqlUtil::bindText(*query, 1, lastError);
    query->bind(2, id);
    return SqlUtil::execStmt(*query, &m_lastError);
}

QVector<Track> Database::tracksForDirectory(const QString &directory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksForDirectory");
    QVector<Track> tracks;
    const QString cleanDirectory = cleanRootPath(directory);
    const bool filterExcluded = prepareExclusionFilter();
    if (filterExcluded && m_exclusionState
        && m_exclusionState->matcher.matchesAbsolutePath(
            cleanDirectory.toUtf8().toStdString(), m_exclusionState->roots, /*isFile=*/false)) {
        return tracks;
    }
    QString sql = trackSelectPrefix() + QStringLiteral("WHERE t.parent_dir = ? AND t.missing = 0");
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (filterExcluded) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    sql += QStringLiteral(" ORDER BY t.disc_number, t.track_number, lower(t.filename)");
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    SqlUtil::bindText(*query, 1, cleanDirectory);
    while (SqlUtil::step(*query)) {
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

QVector<Track> Database::randomTracks(int count, const QSet<QString> &excludePaths) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::randomTracks");
    QVector<Track> tracks;
    if (count <= 0) {
        return tracks;
    }
    // Over-fetch so the in-memory exclusion of queued paths still leaves enough
    // rows; ORDER BY RANDOM() is fine at library scale for an occasional pick.
    const int fetch = count + static_cast<int>(excludePaths.size());
    QString sql = trackSelectPrefix()
        + QStringLiteral("WHERE t.missing = 0 AND %1").arg(playablePredicate(QStringLiteral("t")));
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" ORDER BY RANDOM() LIMIT ?");
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    query->bind(1, fetch);
    while (SqlUtil::step(*query) && tracks.size() < count) {
        if (excludePaths.contains(SqlUtil::columnString(*query, 0))) {
            continue;
        }
        tracks.push_back(readTrackRow(*query));
    }
    return tracks;
}

QVector<RadioCandidateRow> Database::radioCandidates(const QStringList &foldedGenres, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioCandidates");
    QVector<RadioCandidateRow> rows;
    if (foldedGenres.isEmpty() || limit <= 0) {
        return rows;
    }
    const QStringList lookupGenres = radioGenreLookupTerms(foldedGenres, genreAliases(), ignoredRadioGenres());
    if (lookupGenres.isEmpty()) {
        return rows;
    }
    // Genre join selects the pool; the correlated subquery keeps a track that
    // shares ANY seed genre, while the outer GROUP_CONCAT still returns ALL of
    // that track's folded genres (not just the matched ones).
    QString sql = QStringLiteral(
        "SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
        "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
        "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
        "t.rating_0_100, utr.rating_0_100, p.status "
        "FROM tracks t "
        "JOIN track_genres g ON g.track_id = t.id "
        "LEFT JOIN albums a ON a.id = t.album_id "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE t.missing = 0 AND t.metadata_scanned = 1 AND %2 "
        "AND t.id IN (SELECT track_id FROM track_genres WHERE genre_folded IN (%1))")
        .arg(SqlUtil::sqlPlaceholdersQt(lookupGenres.size()), playablePredicate(QStringLiteral("t")));
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" GROUP BY t.id LIMIT ?");

    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return rows;
    int bindIdx = 1;
    for (const QString &genre : lookupGenres) {
        SqlUtil::bindText(*query, bindIdx++, genre);
    }
    query->bind(bindIdx, limit);
    while (SqlUtil::step(*query)) {
        rows.push_back(readRadioCandidateRow(*query));
    }
    return rows;
}

QVector<RadioCandidateRow> Database::radioFallbackCandidates(int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioFallbackCandidates");
    QVector<RadioCandidateRow> rows;
    if (limit <= 0) {
        return rows;
    }
    // No genre to match on (seed had none): a random sample of the library, with
    // whatever genres each track does carry still folded in.
    QString sql = QStringLiteral(
        "SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
        "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
        "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
        "t.rating_0_100, utr.rating_0_100, p.status "
        "FROM tracks t "
        "LEFT JOIN track_genres g ON g.track_id = t.id "
        "LEFT JOIN albums a ON a.id = t.album_id "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE t.missing = 0 AND t.metadata_scanned = 1 AND %1")
                      .arg(playablePredicate(QStringLiteral("t")));
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" GROUP BY t.id ORDER BY RANDOM() LIMIT ?");

    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return rows;
    query->bind(1, limit);
    while (SqlUtil::step(*query)) {
        rows.push_back(readRadioCandidateRow(*query));
    }
    return rows;
}

QVector<RadioCandidateRow> Database::radioCandidatesForPaths(const QStringList &paths) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioCandidatesForPaths");
    QVector<RadioCandidateRow> rows;
    if (paths.isEmpty()) {
        return rows;
    }

    QStringList uniquePaths;
    QSet<QString> seenPaths;
    uniquePaths.reserve(paths.size());
    for (const QString &path : paths) {
        if (path.isEmpty() || seenPaths.contains(path)) {
            continue;
        }
        seenPaths.insert(path);
        uniquePaths.push_back(path);
    }
    if (uniquePaths.isEmpty()) {
        return rows;
    }

    constexpr qsizetype kChunk = 500;
    for (qsizetype start = 0; start < uniquePaths.size(); start += kChunk) {
        const qsizetype count = std::min(kChunk, uniquePaths.size() - start);
        QString sql = QStringLiteral(
            "SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
            "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
            "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
            "t.rating_0_100, utr.rating_0_100, p.status "
            "FROM tracks t "
            "LEFT JOIN track_genres g ON g.track_id = t.id "
            "LEFT JOIN albums a ON a.id = t.album_id "
            "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
            "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
            "WHERE t.missing = 0 AND t.metadata_scanned = 1 AND %2 AND t.path IN (%1)")
            .arg(SqlUtil::sqlPlaceholdersQt(count), playablePredicate(QStringLiteral("t")));
        if (hasScanRoots(m_db)) {
            sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
        }
        sql += QStringLiteral(" GROUP BY t.id");

        auto query = SqlUtil::prepare(m_db, sql);
        if (!query) continue;
        for (qsizetype i = 0; i < count; ++i) {
            SqlUtil::bindText(*query, static_cast<int>(i) + 1, uniquePaths.at(start + i));
        }
        while (SqlUtil::step(*query)) {
            rows.push_back(readRadioCandidateRow(*query));
        }
    }
    return rows;
}

bool Database::libraryRadioRows(QVector<RadioCandidateRow> *rows, QString *error) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::libraryRadioRows");
    rows->clear();
    QString sql = QStringLiteral(
        "SELECT t.path, t.artist_name, t.title, t.album_artist_name, t.album_title, "
        "t.musicbrainz_recording_id, a.musicbrainz_release_group_id, "
        "GROUP_CONCAT(g.genre_folded, char(31)), t.original_date, t.date, "
        "t.rating_0_100, utr.rating_0_100, p.status "
        "FROM tracks t "
        "LEFT JOIN track_genres g ON g.track_id = t.id "
        "LEFT JOIN albums a ON a.id = t.album_id "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE t.missing = 0 AND t.metadata_scanned = 1 AND %1")
                      .arg(playablePredicate(QStringLiteral("t")));
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" GROUP BY t.id ORDER BY t.path");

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

std::optional<QStringList> Database::localExplorerScope(const QString &directory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::localExplorerScope");
    const auto selected = directory.isEmpty() ? QString{} : cleanRootPath(directory);
    QString error;
    SqlUtil::SavepointQt snapshot(m_db, &error);
    if (!snapshot.active()) {
        return {};
    }

    std::optional<QStringList> scope;
    if (hasScanRoots(m_db)) {
        scope.emplace();
        if (selected.isEmpty()) {
            if (auto roots = SqlUtil::prepare(m_db, "SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY path;")) {
                while (SqlUtil::step(*roots)) scope->push_back(SqlUtil::columnString(*roots, 0));
            }
        } else {
            if (auto root = SqlUtil::prepare(m_db, "SELECT path FROM scan_roots WHERE path=? AND library_enabled=1;")) {
                for (QString ancestor = selected;;) {
                    root->resetAndClear();
                    SqlUtil::bindText(*root, 1, ancestor);
                    if (SqlUtil::step(*root)) scope->push_back(SqlUtil::columnString(*root, 0));
                    if (!scope->isEmpty() || ancestor == QStringLiteral("/")) break;
                    ancestor.truncate(std::max<qsizetype>(1, ancestor.lastIndexOf(QLatin1Char('/'))));
                }
            }
            if (scope->isEmpty()) {
                const QString prefix = selected == QStringLiteral("/") ? selected : selected + QLatin1Char('/');
                QString end = prefix;
                end.back() = QLatin1Char('0');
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

QStringList Database::localLibraryDirectories(const QString &parentDirectory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::localLibraryDirectories");
    QStringList directories;
    const QString parent = parentDirectory.trimmed().isEmpty() ? QString() : cleanRootPath(parentDirectory);
    const bool filterExcluded = prepareExclusionFilter();
    if (filterExcluded && m_exclusionState && !parent.isEmpty()
        && m_exclusionState->matcher.matchesAbsolutePath(
            parent.toUtf8().toStdString(), m_exclusionState->roots, /*isFile=*/false)) {
        return directories;
    }
    QString sql = QStringLiteral("SELECT DISTINCT t.parent_dir FROM tracks t WHERE t.missing = 0");
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" ORDER BY lower(t.parent_dir)");
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return directories;

    const QVector<ScanRoot> libraryRoots = enabledLibraryRoots();
    while (SqlUtil::step(*query)) {
        const QString dir = cleanRootPath(SqlUtil::columnString(*query, 0));
        if (filterExcluded && m_exclusionState
            && m_exclusionState->matcher.matchesAbsolutePath(
                dir.toUtf8().toStdString(), m_exclusionState->roots, /*isFile=*/false)) {
            continue;
        }
        if (parent.isEmpty()) {
            if (libraryRoots.isEmpty()) {
                directories.push_back(dir);
                continue;
            }
            for (const ScanRoot &root : libraryRoots) {
                if (dir == root.path || dir.startsWith(root.path + QLatin1Char('/'))) {
                    directories.push_back(root.path);
                    break;
                }
            }
            continue;
        }

        if (!dir.startsWith(parent + QLatin1Char('/'))) {
            continue;
        }
        const QString remainder = dir.mid(parent.size() + 1);
        const qsizetype slash = remainder.indexOf(QLatin1Char('/'));
        directories.push_back(slash < 0 ? dir : parent + QLatin1Char('/') + remainder.left(slash));
    }

    directories.removeDuplicates();
    std::sort(directories.begin(), directories.end(), [](const QString &left, const QString &right) {
        return QString::localeAwareCompare(left, right) < 0;
    });
    return directories;
}

qint64 Database::upsertMediaSource(const QString &kind, const QString &name, const QString &rootHint, const QString &configPath)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertMediaSource");
    qint64 existingId = 0;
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
        SqlUtil::bindText(*update, 1, rootHint);
        SqlUtil::bindText(*update, 2, configPath);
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
    SqlUtil::bindText(*insert, 3, rootHint);
    SqlUtil::bindText(*insert, 4, configPath);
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
            bindArg(*stmt, bindIdx++, qint64(MpdCatalogue::bytes(track)));
            if (!SqlUtil::execStmt(*stmt, &m_lastError)) return false;
        }
    } else if (const auto *publish = std::get_if<MpdCatalogue::Publish>(&step)) {
        if (upsertMediaSource(QStringLiteral("mpd"), QString::fromStdString(publish->source),
                              QString::fromStdString(publish->musicDirectory), QString::fromStdString(publish->configPath)) <= 0
            || !execWith(MpdSql::beginBatch, publish->batch)
            || !execWith(MpdSql::publish, publish->batch, publish->source, publish->musicDirectory, publish->configPath)
            || !execSql(m_db, "UPDATE search_content_state SET revision=revision+1, revision_token=lower(hex(randomblob(16))) WHERE singleton=1;", &m_lastError)
            || !execSql(m_db, "UPDATE search_mpd_state SET revision=revision+1, revision_token=lower(hex(randomblob(16))) WHERE singleton=1;", &m_lastError))
            return false;
    } else {
        QString batch;
        {
            auto stmt = SqlUtil::prepare(m_db, std::string_view(MpdSql::retiredBatch), &m_lastError);
            if (!stmt) return false;
            bool hadError = false;
            more = SqlUtil::stepChecked(*stmt, &hadError, &m_lastError);
            if (hadError) return false;
            if (more) batch = SqlUtil::columnString(*stmt, 0);
        }
        if (more) {
            if (!execWith(MpdSql::pruneTracks, batch, qint64(MpdCatalogue::batchRows), qint64(MpdCatalogue::batchBytes))
                || !execWith(MpdSql::pruneBatch, batch, batch)) return false;
        }
    }
    if (cancelled.load() || !commitTransaction()) return false;
    rollback.dismiss();
    return true;
}

bool Database::clearMpdTracksForSource(qint64 sourceId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearMpdTracksForSource");
    auto query = SqlUtil::prepare(m_db, "DELETE FROM mpd_tracks WHERE source_id = ?;", &m_lastError);
    if (!query) return false;
    query->bind(1, sourceId);
    return SqlUtil::execStmt(*query, &m_lastError);
}

bool Database::upsertMpdTrack(qint64 sourceId, const MpdTrack &track)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertMpdTrack");
    if (sourceId <= 0 || track.uri.empty()) {
        m_lastError = QStringLiteral("MPD source id and URI are required");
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
    SqlUtil::bindText(*query, 10, track.date);
    SqlUtil::bindText(*query, 11, track.musicBrainz.artistId);
    SqlUtil::bindText(*query, 12, track.musicBrainz.albumArtistId);
    SqlUtil::bindText(*query, 13, track.musicBrainz.releaseId);
    SqlUtil::bindText(*query, 14, track.musicBrainz.recordingId);
    SqlUtil::bindText(*query, 15, track.musicBrainz.trackId);
    return SqlUtil::execStmt(*query, &m_lastError);
}

int Database::mpdTrackCount(qint64 sourceId) const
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

qint64 Database::mpdSourceId() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdSourceId");
    auto query = SqlUtil::prepare(m_db, "SELECT id FROM media_sources WHERE kind = 'mpd' ORDER BY id ASC LIMIT 1;");
    if (!query || !SqlUtil::step(*query)) {
        return 0;
    }
    return query->columnInt64(0);
}

QVector<Artist> Database::mpdAlbumArtists() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdAlbumArtists");
    QVector<Artist> artists;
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
        artists.push_back(artist);
    }
    return artists;
}

QVector<Album> Database::mpdAlbumsForArtist(const QString &albumArtist, const QString &musicDirectory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdAlbumsForArtist");
    QVector<Album> albums;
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
        const QString repUri = SqlUtil::columnString(*query, 3);
        if (!repUri.isEmpty() && !musicDirectory.trimmed().isEmpty()) {
            const QString cleanMusicDir = cleanPathString(musicDirectory);
            const std::filesystem::path repFsPath = SqlUtil::fsPath(repUri);
            const bool repIsAbs = repFsPath.is_absolute();
            const QString resolvedPath = repIsAbs
                ? normalizeCleanPath(repFsPath)
                : normalizeCleanPath(SqlUtil::fsPath(cleanMusicDir) / repFsPath);
            const bool withinMusicDir = repIsAbs
                || resolvedPath == cleanMusicDir
                || (cleanMusicDir == QLatin1String("/")
                        ? resolvedPath.startsWith(QLatin1Char('/'))
                        : resolvedPath.startsWith(cleanMusicDir + QLatin1Char('/')));
            if (withinMusicDir) {
                album.representativeDir = absoluteParentDir(resolvedPath);
            }
        }
        albums.push_back(album);
    }
    return albums;
}

namespace {

// SELECT column order is shared by the bulk readers and the streaming cursor;
// the row->record mappers below index into it positionally, so keep them in
// lockstep.
const QString kLocalSearchSelect = QStringLiteral(
    "SELECT t.path, t.filename, t.title, t.artist_name, t.album_artist_name, t.album_title, "
    "t.date, t.duration_ms, t.sample_rate_hz, t.bitrate_kbps, t.channels, t.codec, "
    "%1, "
    "t.track_number, t.disc_number, t.file_mtime, t.file_size, t.bit_depth, "
    "t.title_sort, t.artist_sort, t.album_artist_sort, t.album_sort "
    "FROM tracks t "
    "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
    "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
    "WHERE t.missing = 0 AND t.metadata_scanned = 1")
                                       .arg(effectiveRatingSql(QStringLiteral("t.rating_0_100"),
                                                               QStringLiteral("utr.rating_0_100"),
                                                               QStringLiteral("p.status")));

constexpr char kMpdSearchSelect[] =
    "SELECT uri, title, artist_name, album_artist_name, album_title, date, duration_ms, "
    "track_number, disc_number "
    "FROM visible_mpd_tracks";

// `pool` dedups the high-repetition fields (one buffer per distinct value).
// The records come back unfolded; Search::foldRecordBatch folds them.
Search::SearchRecord localRowToRecord(const SqliteStmt &stmt, QHash<QString, QString> &pool)
{
    Search::SearchRecord rec;
    rec.path              = SqlUtil::columnString(stmt, 0);
    rec.filename          = SqlUtil::columnString(stmt, 1);
    rec.title             = SqlUtil::columnString(stmt, 2);
    rec.artistName        = internString(pool, SqlUtil::columnString(stmt, 3));
    rec.albumArtistName   = internString(pool, SqlUtil::columnString(stmt, 4));
    rec.albumTitle        = internString(pool, SqlUtil::columnString(stmt, 5));
    rec.date              = internString(pool, SqlUtil::columnString(stmt, 6));
    rec.durationMs        = stmt.columnInt64(7);
    rec.sampleRateHz      = stmt.columnInt(8);
    rec.bitrateKbps       = stmt.columnInt(9);
    rec.channels          = stmt.columnInt(10);
    rec.codec             = internString(pool, SqlUtil::columnString(stmt, 11));
    rec.rating0To100      = stmt.columnIsNull(12) ? -1 : stmt.columnInt(12);
    rec.trackNumber       = stmt.columnInt(13);
    rec.discNumber        = stmt.columnInt(14);
    rec.fileMtime         = stmt.columnInt64(15);
    rec.fileSize          = stmt.columnInt64(16);
    rec.bitDepth          = stmt.columnInt(17);
    rec.titleSort         = SqlUtil::columnString(stmt, 18);
    rec.artistSort        = internString(pool, SqlUtil::columnString(stmt, 19));
    rec.albumArtistSort   = internString(pool, SqlUtil::columnString(stmt, 20));
    rec.albumSort         = internString(pool, SqlUtil::columnString(stmt, 21));
    rec.source            = Search::TrackSource::Local;
    return rec;
}

Search::SearchRecord mpdRowToRecord(const SqliteStmt &stmt, QHash<QString, QString> &pool)
{
    Search::SearchRecord rec;
    rec.path            = SqlUtil::columnString(stmt, 0);
    rec.filename        = rec.path.section(QLatin1Char('/'), -1);
    rec.title           = SqlUtil::columnString(stmt, 1);
    rec.artistName      = internString(pool, SqlUtil::columnString(stmt, 2));
    rec.albumArtistName = internString(pool, SqlUtil::columnString(stmt, 3));
    rec.albumTitle      = internString(pool, SqlUtil::columnString(stmt, 4));
    rec.date            = internString(pool, SqlUtil::columnString(stmt, 5));
    rec.durationMs      = stmt.columnInt64(6);
    rec.trackNumber     = stmt.columnInt(7);
    rec.discNumber      = stmt.columnInt(8);
    rec.rating0To100    = -1;
    rec.source          = Search::TrackSource::Mpd; // MPD tracks carry no sort tags
    return rec;
}

} // namespace

QVector<Search::SearchRecord> Database::allTracksForSearch() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allTracksForSearch");
    QVector<Search::SearchRecord> records;
    QString sql = kLocalSearchSelect;
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (prepareExclusionFilter()) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return records;
    QHash<QString, QString> pool;
    while (SqlUtil::step(*query)) {
        records.push_back(localRowToRecord(*query, pool));
    }
    Search::foldRecordBatch(records, &pool);
    return records;
}

QVector<Search::SearchRecord> Database::allMpdTracksForSearch() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allMpdTracksForSearch");
    QVector<Search::SearchRecord> records;
    auto query = SqlUtil::prepare(m_db, std::string_view(kMpdSearchSelect));
    if (!query) return records;
    QHash<QString, QString> pool;
    while (SqlUtil::step(*query)) {
        records.push_back(mpdRowToRecord(*query, pool));
    }
    Search::foldRecordBatch(records, &pool);
    return records;
}

std::unique_ptr<TrackSearchCursor> Database::beginTrackSearchStream(bool mpdOnly) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::beginTrackSearchStream");
    if (mpdOnly) {
        return std::unique_ptr<TrackSearchCursor>(new TrackSearchCursor(m_db, {},
            QString::fromLatin1(kMpdSearchSelect) + QStringLiteral(
                " WHERE source_id IN (SELECT id FROM media_sources WHERE kind='mpd' AND enabled=1)")));
    }
    QString localSql = kLocalSearchSelect;
    if (hasScanRoots(m_db)) {
        localSql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (prepareExclusionFilter()) {
        localSql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    return std::unique_ptr<TrackSearchCursor>(
        new TrackSearchCursor(m_db, std::move(localSql), QString::fromLatin1(kMpdSearchSelect)));
}

TrackSearchCursor::TrackSearchCursor(const SqliteDb &db, QString localSql, QString mpdSql)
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

bool TrackSearchCursor::nextBatch(int maxRows, QVector<Search::SearchRecord> &out)
{
    MUZAITEN_ASSERT_NOT_GUI("TrackSearchCursor::nextBatch");
    out.clear();
    if (maxRows < 1) {
        maxRows = 1;
    }
    out.reserve(maxRows);
    while (out.size() < maxRows && m_phase != Phase::Done) {
        if (!m_execed) {
            const QString &sql = (m_phase == Phase::Local) ? m_localSql : m_mpdSql;
            if (sql.isEmpty()) {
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
                              ? localRowToRecord(*m_stmt, m_pool)
                              : mpdRowToRecord(*m_stmt, m_pool));
        } else if (hadError) {
            m_phase = Phase::Done;
            break;
        } else {
            advancePhase(); // this phase drained; fall through to the next one
        }
    }
    Search::foldRecordBatch(out, &m_pool);
    // More may remain unless we've fully drained both phases and produced nothing.
    return m_error.isEmpty() && (m_phase != Phase::Done || !out.isEmpty());
}

QVector<Track> Database::mpdTracksForArtist(const QString &albumArtist, const QString &musicDirectory, const QString &albumTitleFilter) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdTracksForArtist");
    return mpdTracksForArtist(albumArtist, musicDirectory,
                              albumTitleFilter.isEmpty() ? QStringList() : QStringList{albumTitleFilter});
}

QVector<Track> Database::mpdTracksForArtist(const QString &albumArtist, const QString &musicDirectory, const QStringList &albumTitleFilters) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdTracksForArtist");
    QStringList filters = albumTitleFilters;
    filters.removeAll(QString());

    QVector<Track> tracks;
    QString sql = QStringLiteral(
        "SELECT uri, title, artist_name, album_artist_name, album_title, "
        "track_number, disc_number, duration_ms, date "
        "FROM visible_mpd_tracks "
        "WHERE album_artist_name = ?");
    if (!filters.isEmpty()) {
        sql += QStringLiteral(" AND album_title IN (%1)").arg(SqlUtil::sqlPlaceholdersQt(filters.size()));
    }
    sql += QStringLiteral(" ORDER BY lower(album_title), disc_number, track_number, lower(title)");
    auto query = SqlUtil::prepare(m_db, sql);
    if (!query) return tracks;
    int bindIdx = 1;
    SqlUtil::bindText(*query, bindIdx++, albumArtist);
    for (const QString &filter : filters) {
        SqlUtil::bindText(*query, bindIdx++, filter);
    }
    while (SqlUtil::step(*query)) {
        Track track;
        const QString uri = SqlUtil::columnString(*query, 0);
        const std::filesystem::path uriFsPath = SqlUtil::fsPath(uri);
        if (uriFsPath.is_absolute()) {
            track.path = normalizeCleanPath(uriFsPath);
        } else {
            const QString cleanMusicDir = cleanPathString(musicDirectory);
            const QString resolved = normalizeCleanPath(SqlUtil::fsPath(cleanMusicDir) / uriFsPath);
            const bool withinMusicDir = !cleanMusicDir.isEmpty()
                && (resolved == cleanMusicDir
                    || (cleanMusicDir == QLatin1String("/")
                            ? resolved.startsWith(QLatin1Char('/'))
                            : resolved.startsWith(cleanMusicDir + QLatin1Char('/'))));
            if (!withinMusicDir) {
                continue;
            }
            track.path = resolved;
        }
        track.parentDir = absoluteParentDir(track.path);
        track.filename = SqlUtil::fromUtf8(SqlUtil::fsPath(track.path).filename().string());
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
        tracks.push_back(track);
    }
    return tracks;
}
