#include "db/Database.h"
#include "app/StorePathChecks.h"
#include "db/LegacyRating.h"
#include "db/SettingsMirror.h"
#include "core/ThreadGuard.h"

#include "core/FoldKey.h"
#include "core/GenreTags.h"
#include "db/Schema.h"
#include "db/SqlUtil.h"
#include "mpd/MpdCatalogueSql.h"
#include "scanner/DirectoryExclusion.h"
#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QScopeGuard>
#include <QSqlDriver>
#include <QSqlError>
#include <QSqlQuery>
#include <QStringList>
#include <QVariant>

#include <sqlite3.h>

#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace {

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

bool execSql(QSqlQuery &query, const QString &sql, QString *error)
{
    if (!query.exec(sql)) {
        if (error != nullptr) {
            *error = query.lastError().text();
        }
        return false;
    }
    return true;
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

QString cleanRootPath(const QString &path)
{
    const QString cleaned = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
    if (cleaned.size() > 1 && cleaned.endsWith(QLatin1Char('/'))) {
        return cleaned.left(cleaned.size() - 1);
    }
    return cleaned;
}

bool hasScanRoots(QSqlDatabase database)
{
    SqlUtil::Query query(database);
    return query.exec(QStringLiteral("SELECT 1 FROM scan_roots LIMIT 1")) && query.next();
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
    QStringList terms;
    QSet<QString> seen;
    for (const QString &genre : foldedGenres) {
        const QString canonical = GenreTags::canonical(genre, aliases);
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
Track readTrackRow(const QSqlQuery &query)
{
    Track track;
    track.path            = query.value(0).toString();
    track.parentDir       = query.value(1).toString();
    track.filename        = query.value(2).toString();
    track.title           = query.value(3).toString();
    track.artistName      = query.value(4).toString();
    track.albumArtistName = query.value(5).toString();
    track.albumTitle      = query.value(6).toString();
    track.trackNumber     = query.value(7).toInt();
    track.discNumber      = query.value(8).toInt();
    track.durationMs      = query.value(9).toLongLong();
    track.rating0To100    = query.value(10).isNull() ? Rating::unset : query.value(10).toInt();
    track.hasUserRating   = !query.value(11).isNull();
    track.effectiveRating0To100 = LegacyRating::effective(track.rating0To100,
                                                        track.hasUserRating,
                                                        query.value(11).toInt(),
                                                        query.value(16).toString());
    track.date         = query.value(12).toString();
    track.originalDate = query.value(13).toString();
    track.fileSize     = query.value(14).toLongLong();
    track.fileMtime    = query.value(15).toLongLong();
    track.missing      = query.value(17).toInt() != 0;
    track.codec        = query.value(18).toString();
    track.sampleRateHz = query.value(19).toInt();
    track.bitrateKbps  = query.value(20).toInt();
    track.bitDepth     = query.value(21).toInt();
    track.channels     = query.value(22).toInt();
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
RadioCandidateRow readRadioCandidateRow(const QSqlQuery &query)
{
    RadioCandidateRow row;
    row.path            = query.value(0).toString();
    row.artistName      = query.value(1).toString();
    row.title           = query.value(2).toString();
    row.albumArtistName = query.value(3).toString();
    row.albumTitle      = query.value(4).toString();
    row.mbRecordingId   = query.value(5).toString();
    row.releaseGroupId  = query.value(6).toString();
    const QString genres = query.value(7).toString();
    if (!genres.isEmpty()) {
        row.genresFolded = genres.split(kGenreSeparator, Qt::SkipEmptyParts);
    }
    const QString original = query.value(8).toString();
    row.year = parseLeadingYear(!original.isEmpty() ? original : query.value(9).toString());
    const int scannedRating = query.value(10).isNull() ? Rating::unset : query.value(10).toInt();
    row.hasUserRating = !query.value(11).isNull();
    row.effectiveRating0To100 = LegacyRating::effective(scannedRating,
                                                      row.hasUserRating,
                                                      query.value(11).toInt(),
                                                      query.value(12).toString());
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
    if (m_db.isValid()) {
        m_db.close();
    }
    m_db = QSqlDatabase();
    QSqlDatabase::removeDatabase(m_connectionName);
}

bool Database::open(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::open");
    QFileInfo info(path);
    QDir().mkpath(info.absolutePath());

    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(path);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) {
        m_lastError = m_db.lastError().text();
        return false;
    }
    registerExclusionSqlFunction();

    SqlUtil::Query pragma(m_db);
    if (!execSql(pragma, QStringLiteral("PRAGMA busy_timeout=5000"), &m_lastError)
        || !execSql(pragma, QStringLiteral("PRAGMA journal_mode=WAL"), &m_lastError)
        || !execSql(pragma, QStringLiteral("PRAGMA synchronous=NORMAL"), &m_lastError)
        || !execSql(pragma, QStringLiteral("PRAGMA foreign_keys=ON"), &m_lastError)) {
        return false;
    }
    // Keep temp B-trees/sorts in RAM, cap mmap and page cache to bounded
    // interactive budgets per connection. All settings are per-connection and
    // safe with WAL.
    pragma.exec(QStringLiteral("PRAGMA temp_store=MEMORY"));
    pragma.exec(QStringLiteral("PRAGMA mmap_size=67108864"));
    pragma.exec(QStringLiteral("PRAGMA cache_size=-%1").arg(kInteractiveCacheKiB));

    if (!migrate()
        || !execSql(pragma, QStringLiteral("SELECT 1 FROM sqlite_master "
                                          "WHERE type = 'index' AND name = 'idx_tracks_missing_path'"), &m_lastError)) {
        return false;
    }
    const bool hasMissingPathIndex = pragma.next();
    if (pragma.lastError().isValid()) {
        m_lastError = pragma.lastError().text();
        return false;
    }
    pragma.finish();
    return (hasMissingPathIndex
            || execSql(pragma, QStringLiteral("CREATE INDEX IF NOT EXISTS idx_tracks_missing_path "
                                               "ON tracks(path) WHERE missing = 1"), &m_lastError))
        && loadSettingsMirror(path);
}

bool Database::openReadOnly(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::openReadOnly");
    if (!QFileInfo(path).isFile()) {
        m_lastError = QStringLiteral("Library database not found");
        return false;
    }
    m_db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), m_connectionName);
    m_db.setDatabaseName(path);
    m_db.setConnectOptions(QStringLiteral("QSQLITE_OPEN_READONLY;QSQLITE_BUSY_TIMEOUT=5000"));
    if (!m_db.open()) {
        m_lastError = m_db.lastError().text();
        return false;
    }
    registerExclusionSqlFunction();
    SqlUtil::Query query(m_db);
    if (!execSql(query, QStringLiteral("SELECT MAX(version) FROM schema_migrations"), &m_lastError)) return false;
    const int version = query.next() ? query.value(0).toInt() : -1;
    query.finish();
    if (version == 19 && Schema::currentVersion == 20) {
        // Schema 19 exposes its entire MPD catalogue directly in mpd_tracks.
        if (!execSql(query, QStringLiteral("CREATE TEMP VIEW visible_mpd_tracks AS SELECT * FROM main.mpd_tracks"),
                     &m_lastError)) return false;
    } else if (version != Schema::currentVersion) {
        m_lastError = QStringLiteral("Library schema is not current; start muzaiten once to update it");
        return false;
    }
    if (!execSql(query, QStringLiteral("PRAGMA query_only=ON"), &m_lastError)) return false;
    query.exec(QStringLiteral("PRAGMA cache_size=-%1").arg(kReadOnlyCacheKiB));
    query.exec(QStringLiteral("PRAGMA mmap_size=0"));
    return loadSettingsMirror(path);
}

bool Database::loadSettingsMirror(const QString &path)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::loadSettingsMirror");
    QHash<QString, QString> values;
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("SELECT key,value FROM app_settings"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    while (query.next()) values.insert(query.value(0).toString(), query.value(1).toString());
    query.finish();
    m_settingsMirror = SettingsMirror::acquire(path, SettingsMirror::Table::Library, std::move(values));
    return true;
}

void Database::releaseCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::releaseCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    SqlUtil::Query pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA cache_size=-%1").arg(kIdleCacheKiB));
    pragma.exec(QStringLiteral("PRAGMA shrink_memory"));
}

void Database::shrinkCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::shrinkCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    SqlUtil::Query pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA shrink_memory"));
}

void Database::restoreCacheMemory()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::restoreCacheMemory");
    if (!m_db.isOpen()) {
        return;
    }

    SqlUtil::Query pragma(m_db);
    pragma.exec(QStringLiteral("PRAGMA cache_size=-%1").arg(kInteractiveCacheKiB));
}

bool Database::rebuildTrackGenres(bool clearFirst, QString *error)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::rebuildTrackGenres");
    SqlUtil::Savepoint transaction(m_db, error);
    if (!transaction.active()) return false;

    SqlUtil::Query query(m_db);
    if (clearFirst && !execSql(query, QStringLiteral("DELETE FROM track_genres"), error)) {
        return false;
    }

    SqlUtil::Query bfQuery(m_db);
    bfQuery.prepare(QStringLiteral(
        "SELECT t.id, m.raw_size, m.data FROM tracks t JOIN track_metadata m ON m.track_id = t.id"));
    if (!bfQuery.exec()) {
        if (error != nullptr) {
            *error = bfQuery.lastError().text();
        }
        return false;
    }

    SqlUtil::Query ins(m_db);
    ins.prepare(QStringLiteral(
        "INSERT OR IGNORE INTO track_genres(track_id, genre, genre_folded) VALUES(?, ?, ?)"));
    while (bfQuery.next()) {
        const qint64 trackId = bfQuery.value(0).toLongLong();
        const qint64 rawSize = bfQuery.value(1).toLongLong();
        const QByteArray blob = bfQuery.value(2).toByteArray();
        const MetadataBlob::FullMetadata meta = MetadataBlob::decode(blob, rawSize);
        for (const QString &genre : GenreTags::fromMetadata(meta)) {
            ins.addBindValue(trackId);
            ins.addBindValue(genre);
            ins.addBindValue(GenreTags::folded(genre));
            if (!ins.exec()) {
                if (error != nullptr) {
                    *error = ins.lastError().text();
                }
                return false;
            }
        }
    }

    return transaction.commit();
}

bool Database::migrate()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::migrate");
    if (!SqlUtil::validateSchemaVersion(m_db, QStringLiteral("schema_migrations"), {}, Schema::currentVersion, &m_lastError)) return false;
    SqlUtil::Query current(m_db);
    const bool latest = current.exec(QStringLiteral("SELECT MAX(version), COUNT(*) FROM schema_migrations WHERE version > 0"))
        && current.next() && current.value(0).toInt() == Schema::currentVersion
        && current.value(1).toInt() == Schema::currentVersion;
    current.finish();
    if (latest && current.exec(QStringLiteral("SELECT key_version FROM track_song_identity_meta WHERE slot=1"))
        && current.next() && current.value(0).toInt() == kTrackSongIdentityKeyVersion) {
        current.finish();
        return ensureSearchRevision();
    }
    current.finish();
    SqlUtil::Savepoint migration(m_db, &m_lastError);
    if (!migration.active()) return false;
    SqlUtil::Query query(m_db);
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
        if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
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

    // Backfill from stored metadata blobs for rows that have a blob but NULL tech columns.
    // Guard on v7 so blobs without technical properties are not decoded again
    // on every launch.
    {
        SqlUtil::Query versionCheck(m_db);
        versionCheck.prepare(QStringLiteral("SELECT 1 FROM schema_migrations WHERE version = 7"));
        if (!versionCheck.exec()) {
            m_lastError = versionCheck.lastError().text();
            return false;
        }
        if (!versionCheck.next()) {
            SqlUtil::Query bfQuery(m_db);
            bfQuery.prepare(QStringLiteral(
                "SELECT t.path, t.id, m.raw_size, m.data "
                "FROM tracks t JOIN track_metadata m ON m.track_id = t.id "
                "WHERE t.sample_rate_hz IS NULL AND t.bitrate_kbps IS NULL"));
            if (!bfQuery.exec()) {
                m_lastError = bfQuery.lastError().text();
                return false;
            }
            SqlUtil::Query upd(m_db);
            upd.prepare(QStringLiteral(
                "UPDATE tracks SET sample_rate_hz=?, bitrate_kbps=?, channels=?, codec=? WHERE id=?"));
            while (bfQuery.next()) {
                const qint64 trackId = bfQuery.value(1).toLongLong();
                const qint64 rawSize = bfQuery.value(2).toLongLong();
                const QByteArray blob = bfQuery.value(3).toByteArray();
                const MetadataBlob::FullMetadata meta = MetadataBlob::decode(blob, rawSize);
                if (meta.sampleRateHz > 0 || meta.bitrateKbps > 0 || !meta.codec.isEmpty()) {
                    upd.addBindValue(meta.sampleRateHz > 0 ? QVariant(meta.sampleRateHz) : QVariant());
                    upd.addBindValue(meta.bitrateKbps > 0 ? QVariant(meta.bitrateKbps) : QVariant());
                    upd.addBindValue(meta.channels > 0 ? QVariant(meta.channels) : QVariant());
                    upd.addBindValue(meta.codec.isEmpty() ? QVariant() : QVariant(meta.codec));
                    upd.addBindValue(trackId);
                    if (!upd.exec()) {
                        m_lastError = upd.lastError().text();
                        return false;
                    }
                }
            }
            if (!execSql(query, QStringLiteral("INSERT INTO schema_migrations(version, applied_at) VALUES(7, datetime('now'))"), &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
            return false;
        }
    }

    // One-time backfill from blobs already in the DB, guarded so it never
    // reruns: unlike v7's every-startup WHERE-clause backfill, decoding every
    // track's metadata blob on each launch would not scale to large libraries.
    {
        SqlUtil::Query versionCheck(m_db);
        versionCheck.prepare(QStringLiteral("SELECT 1 FROM schema_migrations WHERE version = 10"));
        if (!versionCheck.exec()) {
            m_lastError = versionCheck.lastError().text();
            return false;
        }
        if (!versionCheck.next()) {
            if (!rebuildTrackGenres(false, &m_lastError)) {
                return false;
            }
        }
    }

    if (!execSql(query, QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(10, datetime('now'))"), &m_lastError)) {
        return false;
    }

    // v11: per-track taste flags. AppCore applies these per song key so the
    // storage remains path-scoped and does not need recommender identity logic.
    const QStringList v11Statements = {
        QStringLiteral("CREATE TABLE IF NOT EXISTS user_track_flags (track_path TEXT PRIMARY KEY, never_radio INTEGER NOT NULL DEFAULT 0, no_learn INTEGER NOT NULL DEFAULT 0, updated_at TEXT NOT NULL)"),
        QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(11, datetime('now'))"),
    };
    for (const QString &statement : v11Statements) {
        if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
            return false;
        }
    }

    // v13: re-backfill queryable genres after the splitter learned about '|'
    // packed genre tags. Metadata blobs stay untouched; track_genres is the
    // derived index and can be rebuilt deterministically.
    {
        SqlUtil::Query versionCheck(m_db);
        versionCheck.prepare(QStringLiteral("SELECT 1 FROM schema_migrations WHERE version = 13"));
        if (!versionCheck.exec()) {
            m_lastError = versionCheck.lastError().text();
            return false;
        }
        if (!versionCheck.next()) {
            if (!rebuildTrackGenres(true, &m_lastError)) {
                return false;
            }
        }
    }

    if (!execSql(query, QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(13, datetime('now'))"), &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
            return false;
        }
    }

    // v17: collapse artist/album rows accumulated by the old insert-first
    // upserts. References move to each practical-key group's oldest row before
    // duplicate rows are removed. Artwork follows albums as well so its foreign
    // key cannot block cleanup and cached art remains associated with the kept
    // album.
    {
        SqlUtil::Query versionCheck(m_db);
        versionCheck.prepare(QStringLiteral("SELECT 1 FROM schema_migrations WHERE version = 17"));
        if (!versionCheck.exec()) {
            m_lastError = versionCheck.lastError().text();
            return false;
        }
        if (!versionCheck.next()) {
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
                if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
            return false;
        }
    }

    bool rebuildSongIdentityKeys = true;
    SqlUtil::Query keyVersionQuery(m_db);
    if (keyVersionQuery.exec(QStringLiteral(
            "SELECT key_version FROM track_song_identity_meta WHERE slot = 1"))
        && keyVersionQuery.next()) {
        rebuildSongIdentityKeys = keyVersionQuery.value(0).toInt() != kTrackSongIdentityKeyVersion;
    }
    keyVersionQuery.finish();
    if (rebuildSongIdentityKeys
        && !execSql(query, QStringLiteral("DELETE FROM track_song_identity_keys"), &m_lastError)) {
        return false;
    }
    SqlUtil::Query missingKeys(m_db);
    if (!missingKeys.exec(QStringLiteral(
            "SELECT t.id, t.artist_name, t.title FROM tracks t "
            "LEFT JOIN track_song_identity_keys i ON i.track_id = t.id "
            "WHERE i.track_id IS NULL"))) {
        m_lastError = missingKeys.lastError().text();
        return false;
    }
    QList<std::tuple<qint64, QString, QString>> missingKeyRows;
    while (missingKeys.next()) {
        missingKeyRows.emplaceBack(missingKeys.value(0).toLongLong(),
                                   missingKeys.value(1).toString(),
                                   missingKeys.value(2).toString());
    }
    missingKeys.finish();
    for (const auto &[trackId, artist, title] : missingKeyRows) {
        if (!updateTrackSongIdentityKey(trackId, artist, title)) {
            return false;
        }
    }
    SqlUtil::Query recordKeyVersion(m_db);
    recordKeyVersion.prepare(QStringLiteral(
        "INSERT INTO track_song_identity_meta(slot, key_version) VALUES(1, ?) "
        "ON CONFLICT(slot) DO UPDATE SET key_version=excluded.key_version"));
    recordKeyVersion.addBindValue(kTrackSongIdentityKeyVersion);
    if (!recordKeyVersion.exec()) {
        m_lastError = recordKeyVersion.lastError().text();
        return false;
    }

    // v18: TagLib reports an absent legacy year field as 0. Keep unknown track
    // dates NULL so album MIN(date) ignores them instead of selecting year 0.
    {
        SqlUtil::Query versionCheck(m_db);
        versionCheck.prepare(QStringLiteral("SELECT 1 FROM schema_migrations WHERE version = 18"));
        if (!versionCheck.exec()) {
            m_lastError = versionCheck.lastError().text();
            return false;
        }
        if (!versionCheck.next()) {
            const QStringList v18Statements = {
                QStringLiteral("UPDATE tracks SET date = NULL WHERE date = '0'"),
                QStringLiteral("INSERT INTO schema_migrations(version, applied_at) VALUES(18, datetime('now'))"),
            };
            for (const QString &statement : v18Statements) {
                if (!execSql(query, statement, &m_lastError)) {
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
        if (!execSql(query, statement, &m_lastError)) {
            return false;
        }
    }

    if (!ensureSearchRevision()) return false;
    if (!execSql(query, QStringLiteral("INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(19, datetime('now'))"), &m_lastError)) return false;
    if (!execSql(query, QStringLiteral("SELECT 1 FROM schema_migrations WHERE version=20"), &m_lastError)) return false;
    const bool mpdSchemaInstalled = query.next();
    if (query.lastError().isValid()) {
        m_lastError = query.lastError().text();
        return false;
    }
    query.finish();
    if (!mpdSchemaInstalled) {
        for (const char *definition : MpdCatalogue::Sql::schema) {
            if (!execSql(query, QString::fromLatin1(definition), &m_lastError)) return false;
        }
        if (!execSql(query, QStringLiteral(R"(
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
        )"), &m_lastError)
            || !execSql(query, QStringLiteral(
                "INSERT OR IGNORE INTO schema_migrations(version, applied_at) VALUES(20, datetime('now'))"), &m_lastError))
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
    if (!m_db.transaction()) {
        m_lastError = m_db.lastError().text();
        return false;
    }
    return true;
}

bool Database::beginImmediateTransaction()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::beginImmediateTransaction");
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("BEGIN IMMEDIATE"))) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

Database::WalCheckpoint Database::checkpointWalPassive()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::checkpointWalPassive");
    WalCheckpoint result;
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("PRAGMA page_size")) || !query.next()) {
        m_lastError = query.lastError().text();
        return result;
    }
    const qint64 pageSize = query.value(0).toLongLong();
    query.finish();
    if (!query.exec(QStringLiteral("PRAGMA wal_checkpoint(PASSIVE)")) || !query.next()) {
        m_lastError = query.lastError().text();
        return result;
    }
    result.ok = true;
    result.busy = query.value(0).toInt() != 0;
    result.logFrames = query.value(1).toLongLong();
    result.checkpointedFrames = query.value(2).toLongLong();
    // Each WAL frame is one page plus its 24-byte frame header.
    result.frameBytes = pageSize + 24;
    if (result.logFrames < 0) {
        // The WAL file holds a 32-byte header and then whole frames.
        const qint64 walBytes = QFileInfo(m_db.databaseName() + QStringLiteral("-wal")).size();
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
    if (!m_db.rollback()) {
        m_lastError = m_db.lastError().text();
        return false;
    }
    return true;
}

bool Database::commitTransaction()
{
    MUZAITEN_ASSERT_NOT_GUI("Database::commitTransaction");
    if (!m_db.commit()) {
        m_lastError = m_db.lastError().text();
        return false;
    }
    return true;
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
    SqlUtil::Query select(m_db);
    select.prepare(QStringLiteral("SELECT id FROM artists WHERE name = ? ORDER BY id LIMIT 1"));
    select.addBindValue(safeName);
    if (!select.exec()) {
        m_lastError = select.lastError().text();
        return 0;
    }
    qint64 id = 0;
    if (select.next()) {
        id = select.value(0).toLongLong();
    } else {
        SqlUtil::Query insert(m_db);
        insert.prepare(QStringLiteral("INSERT INTO artists(name, sort_name, musicbrainz_artist_id) VALUES(?, ?, NULL)"));
        insert.addBindValue(safeName);
        insert.addBindValue(sortName);
        if (!insert.exec()) {
            m_lastError = insert.lastError().text();
            return 0;
        }
        id = insert.lastInsertId().toLongLong();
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
    SqlUtil::Query select(m_db);
    select.prepare(QStringLiteral("SELECT id FROM albums WHERE title = ? AND album_artist_id = ? ORDER BY id LIMIT 1"));
    select.addBindValue(title);
    select.addBindValue(albumArtistId);
    if (!select.exec()) {
        m_lastError = select.lastError().text();
        return 0;
    }
    qint64 id = 0;
    if (select.next()) {
        id = select.value(0).toLongLong();
    } else {
        SqlUtil::Query insert(m_db);
        insert.prepare(QStringLiteral("INSERT INTO albums(title, album_artist_id, sort_title, date, original_date, musicbrainz_release_id, musicbrainz_release_group_id, artwork_cache_key) VALUES(?, ?, NULL, ?, ?, ?, ?, NULL)"));
        insert.addBindValue(title);
        insert.addBindValue(albumArtistId);
        insert.addBindValue(track.date);
        insert.addBindValue(track.originalDate);
        insert.addBindValue(track.musicBrainz.releaseId);
        insert.addBindValue(track.musicBrainz.releaseGroupId);
        if (!insert.exec()) {
            m_lastError = insert.lastError().text();
            return 0;
        }
        id = insert.lastInsertId().toLongLong();
    }
    if (m_scanSession) {
        m_albumIdCache.insert(cacheKey, id);
    }
    return id;
}

bool Database::updateTrackSongIdentityKey(qint64 trackId, const QString &artist, const QString &title)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::updateTrackSongIdentityKey");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO track_song_identity_keys(track_id, fallback_key) VALUES(?, ?) "
        "ON CONFLICT(track_id) DO UPDATE SET fallback_key=excluded.fallback_key"));
    return updateTrackSongIdentityKey(query, trackId, artist, title);
}

bool Database::updateTrackSongIdentityKey(QSqlQuery &query, qint64 trackId, const QString &artist, const QString &title)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::updateTrackSongIdentityKey");
    if (trackId <= 0) {
        return false;
    }
    query.addBindValue(trackId);
    query.addBindValue(FoldKey::songKey({}, artist, title));
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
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

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO tracks(path, parent_dir, filename, title, artist_name, album_artist_name, album_title, album_id, track_number, track_total, disc_number, disc_total, duration_ms, rating_0_100, rating_source, play_count, date, original_date, musicbrainz_recording_id, musicbrainz_track_id, musicbrainz_release_id, file_size, file_mtime, scanned_at, scan_error, sample_rate_hz, bitrate_kbps, channels, codec, bit_depth, title_sort, artist_sort, album_artist_sort, album_sort) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now'), ?, ?, ?, ?, ?, ?, ?, ?, ?, ?) "
        "ON CONFLICT(path) DO UPDATE SET parent_dir=excluded.parent_dir, filename=excluded.filename, title=excluded.title, artist_name=excluded.artist_name, album_artist_name=excluded.album_artist_name, album_title=excluded.album_title, album_id=excluded.album_id, track_number=excluded.track_number, track_total=excluded.track_total, disc_number=excluded.disc_number, disc_total=excluded.disc_total, duration_ms=excluded.duration_ms, rating_0_100=excluded.rating_0_100, rating_source=excluded.rating_source, play_count=excluded.play_count, date=excluded.date, original_date=excluded.original_date, musicbrainz_recording_id=excluded.musicbrainz_recording_id, musicbrainz_track_id=excluded.musicbrainz_track_id, musicbrainz_release_id=excluded.musicbrainz_release_id, file_size=excluded.file_size, file_mtime=excluded.file_mtime, scanned_at=datetime('now'), scan_error=excluded.scan_error, missing=0, missing_since=NULL, sample_rate_hz=excluded.sample_rate_hz, bitrate_kbps=excluded.bitrate_kbps, channels=excluded.channels, codec=excluded.codec, bit_depth=excluded.bit_depth, title_sort=excluded.title_sort, artist_sort=excluded.artist_sort, album_artist_sort=excluded.album_artist_sort, album_sort=excluded.album_sort, "
        "metadata_scanned=1 "
        "RETURNING id"));
    query.addBindValue(track.path);
    query.addBindValue(track.parentDir);
    query.addBindValue(track.filename);
    query.addBindValue(track.title);
    query.addBindValue(track.artistName);
    query.addBindValue(track.albumArtistName);
    query.addBindValue(track.albumTitle);
    query.addBindValue(albumId);
    query.addBindValue(track.trackNumber);
    query.addBindValue(track.trackTotal);
    query.addBindValue(track.discNumber);
    query.addBindValue(track.discTotal);
    query.addBindValue(track.durationMs);
    query.addBindValue(track.rating0To100 >= 0 ? QVariant(track.rating0To100) : QVariant(QMetaType(QMetaType::Int)));
    query.addBindValue(sourceName(track.ratingSource));
    query.addBindValue(track.playCount);
    query.addBindValue(track.date);
    query.addBindValue(track.originalDate);
    query.addBindValue(track.musicBrainz.recordingId);
    query.addBindValue(track.musicBrainz.trackId);
    query.addBindValue(track.musicBrainz.releaseId);
    query.addBindValue(track.fileSize);
    query.addBindValue(track.fileMtime);
    query.addBindValue(track.scanError);
    query.addBindValue(track.sampleRateHz > 0 ? QVariant(track.sampleRateHz) : QVariant());
    query.addBindValue(track.bitrateKbps > 0 ? QVariant(track.bitrateKbps) : QVariant());
    query.addBindValue(track.channels > 0 ? QVariant(track.channels) : QVariant());
    query.addBindValue(track.codec.isEmpty() ? QVariant() : QVariant(track.codec));
    query.addBindValue(track.bitDepth > 0 ? QVariant(track.bitDepth) : QVariant());
    query.addBindValue(track.titleSort.isEmpty() ? QVariant() : QVariant(track.titleSort));
    query.addBindValue(track.artistSort.isEmpty() ? QVariant() : QVariant(track.artistSort));
    query.addBindValue(track.albumArtistSort.isEmpty() ? QVariant() : QVariant(track.albumArtistSort));
    query.addBindValue(track.albumSort.isEmpty() ? QVariant() : QVariant(track.albumSort));

    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }

    qint64 trackId = 0;
    if (query.next()) {
        trackId = query.value(0).toLongLong();
    }
    if (trackId <= 0) {
        SqlUtil::Query idQuery(m_db);
        idQuery.prepare(QStringLiteral("SELECT id FROM tracks WHERE path = ?"));
        idQuery.addBindValue(track.path);
        if (idQuery.exec() && idQuery.next()) {
            trackId = idQuery.value(0).toLongLong();
        }
    }
    if (trackId <= 0 || !updateTrackSongIdentityKey(trackId, track.artistName, track.title)) {
        return false;
    }

    if (!track.fullMetadataBlob.isEmpty()) {
        // The upsert's RETURNING id gives the row id directly (insert or update),
        // avoiding a separate SELECT per track. Fall back to a lookup only if the
        // driver didn't surface the returned row.
        if (trackId > 0) {
            SqlUtil::Query metaQuery(m_db);
            metaQuery.prepare(QStringLiteral(
                "INSERT INTO track_metadata(track_id, format, raw_size, data) VALUES(?, 1, ?, ?) "
                "ON CONFLICT(track_id) DO UPDATE SET format=1, raw_size=excluded.raw_size, data=excluded.data"));
            metaQuery.addBindValue(trackId);
            metaQuery.addBindValue(track.fullMetadataRawSize);
            metaQuery.addBindValue(track.fullMetadataBlob);
            if (!metaQuery.exec()) {
                m_lastError = metaQuery.lastError().text();
                return false;
            }

            // Delete-then-insert (not upsert) so genre tags removed on rescan
            // disappear from track_genres instead of lingering.
            const MetadataBlob::FullMetadata meta = MetadataBlob::decode(track.fullMetadataBlob, track.fullMetadataRawSize);
            SqlUtil::Query deleteGenres(m_db);
            deleteGenres.prepare(QStringLiteral("DELETE FROM track_genres WHERE track_id = ?"));
            deleteGenres.addBindValue(trackId);
            if (!deleteGenres.exec()) {
                m_lastError = deleteGenres.lastError().text();
                return false;
            }
            SqlUtil::Query insertGenre(m_db);
            insertGenre.prepare(QStringLiteral(
                "INSERT OR IGNORE INTO track_genres(track_id, genre, genre_folded) VALUES(?, ?, ?)"));
            for (const QString &genre : GenreTags::fromMetadata(meta)) {
                insertGenre.addBindValue(trackId);
                insertGenre.addBindValue(genre);
                insertGenre.addBindValue(GenreTags::folded(genre));
                if (!insertGenre.exec()) {
                    m_lastError = insertGenre.lastError().text();
                    return false;
                }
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
        m_db.rollback();
        return false;
    }
    if (!m_db.commit()) {
        m_lastError = m_db.lastError().text();
        // A failed COMMIT leaves the transaction open; end it so the connection
        // can begin the next one.
        m_db.rollback();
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
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO tracks(path, parent_dir, filename, title, artist_name, album_artist_name, album_title, "
        "track_number, file_size, file_mtime, scanned_at, metadata_scanned) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now'), 0) "
        "ON CONFLICT(path) DO NOTHING RETURNING id"));
    // Prepared once per chunk and rebound per row.
    SqlUtil::Query identityKey(m_db);
    identityKey.prepare(QStringLiteral(
        "INSERT INTO track_song_identity_keys(track_id, fallback_key) VALUES(?, ?) "
        "ON CONFLICT(track_id) DO UPDATE SET fallback_key=excluded.fallback_key"));
    for (const Track &track : tracks) {
        query.addBindValue(track.path);
        query.addBindValue(track.parentDir);
        query.addBindValue(track.filename);
        query.addBindValue(track.title);
        // Guessed fields are empty unless the path guesser populated them; store
        // NULL so blank placeholders stay isolated from the artist/album browse.
        query.addBindValue(track.artistName.isEmpty() ? QVariant() : QVariant(track.artistName));
        query.addBindValue(track.albumArtistName.isEmpty() ? QVariant() : QVariant(track.albumArtistName));
        query.addBindValue(track.albumTitle.isEmpty() ? QVariant() : QVariant(track.albumTitle));
        query.addBindValue(track.trackNumber > 0 ? QVariant(track.trackNumber) : QVariant());
        query.addBindValue(track.fileSize);
        query.addBindValue(track.fileMtime);
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return false;
        }
        if (query.next()) {
            const qint64 trackId = query.value(0).toLongLong();
            if (!updateTrackSongIdentityKey(identityKey, trackId, track.artistName, track.title)) {
                return false;
            }
        }
        query.finish();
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
    SqlUtil::Query query(m_db);
    query.prepare(sql);
    if (!parentDir.isEmpty()) {
        query.addBindValue(parentDir);
    }
    if (query.exec()) {
        while (query.next()) {
            paths.append(query.value(0).toString());
        }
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
    SqlUtil::Query query(m_db);
    if (query.exec(sql) && query.next()) {
        return query.value(0).toInt();
    }
    return 0;
}

std::expected<QHash<QString, TrackFingerprint>, QString> Database::trackFingerprints(const QString &rootPrefix) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackFingerprints");
    QHash<QString, TrackFingerprint> fingerprints;
    SqlUtil::Query query(m_db);
    // A statement that cannot be prepared carries the useful error; exec() would
    // only report that there is no query.
    if (!query.prepare(rootPrefix.isEmpty()
            ? QStringLiteral("SELECT path, file_mtime, file_size, metadata_scanned, missing FROM tracks")
            : QStringLiteral("SELECT path, file_mtime, file_size, metadata_scanned, missing FROM tracks "
                             "WHERE path = ? OR (path >= ? AND path < ?)"))) {
        return std::unexpected(query.lastError().text());
    }
    if (!rootPrefix.isEmpty()) {
        // Binary path order puts every descendant between the slash prefix
        // and the same prefix ending in the next ASCII character.
        QString lower = rootPrefix;
        if (!lower.endsWith(QLatin1Char('/'))) lower += QLatin1Char('/');
        QString upper = lower;
        upper.back() = QLatin1Char('0');
        query.addBindValue(rootPrefix);
        query.addBindValue(lower);
        query.addBindValue(upper);
    }
    if (!query.exec()) {
        return std::unexpected(query.lastError().text());
    }
    while (query.next()) {
        TrackFingerprint fingerprint;
        fingerprint.mtime = query.value(1).toLongLong();
        fingerprint.size = query.value(2).toLongLong();
        fingerprint.metadataScanned = query.value(3).toInt() != 0;
        fingerprint.missing = query.value(4).toBool();
        fingerprints.insert(query.value(0).toString(), fingerprint);
    }
    if (query.lastError().isValid()) {
        return std::unexpected(query.lastError().text());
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

    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return std::nullopt;
    constexpr qsizetype chunkSize = 500;
    const QString update = missing
        ? QStringLiteral("UPDATE tracks SET missing=1, missing_since=datetime('now') WHERE missing=0")
        : QStringLiteral("UPDATE tracks SET missing=0, missing_since=NULL WHERE missing=1");
    for (qsizetype start = 0; start < paths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, paths.size() - start);
        SqlUtil::Query query(m_db);
        if (!query.prepare(update + QStringLiteral(" AND path IN (%1) RETURNING path").arg(SqlUtil::sqlPlaceholders(count)))) {
            m_lastError = query.lastError().text();
            return std::nullopt;
        }
        for (qsizetype i = 0; i < count; ++i) query.addBindValue(paths.at(start + i));
        if (query.exec()) {
            while (query.next()) changed.append(query.value(0).toString());
        }
        if (query.lastError().isValid()) {
            m_lastError = query.lastError().text();
            return std::nullopt;
        }
    }
    if (!transaction.commit()) return std::nullopt;
    return changed;
}

QStringList Database::missingTrackPaths() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::missingTrackPaths");
    QStringList paths;
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("SELECT path FROM tracks WHERE missing = 1 ORDER BY path"))) {
        return paths;
    }
    while (query.next()) {
        paths.push_back(query.value(0).toString());
    }
    return paths;
}

QList<Database::TrackMatchRow> Database::trackMatchRows() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackMatchRows");
    QList<TrackMatchRow> rows;
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral(
            "SELECT path, artist_name, title, musicbrainz_recording_id FROM tracks WHERE missing = 0"))) {
        return rows;
    }
    while (query.next()) {
        rows.emplaceBack(query.value(0).toString(), query.value(1).toString(),
                         query.value(2).toString(), query.value(3).toString());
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
                              .arg(join, valueExpression, SqlUtil::sqlPlaceholders(count));
            if (!extraPredicate.isEmpty()) {
                sql += QStringLiteral(" AND ") + extraPredicate;
            }
            SqlUtil::Query query(m_db);
            query.prepare(sql);
            for (qsizetype i = 0; i < count; ++i) {
                query.addBindValue(values.at(start + i));
            }
            if (!query.exec()) {
                continue;
            }
            while (query.next()) {
                const QString path = query.value(0).toString();
                if (seenPaths.contains(path)) {
                    continue;
                }
                seenPaths.insert(path);
                rows.emplaceBack(path, query.value(1).toString(), query.value(2).toString(),
                                 query.value(3).toString());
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
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral("DELETE FROM tracks WHERE missing = 1"))) {
        m_lastError = query.lastError().text();
        return -1;
    }
    return query.numRowsAffected();
}

std::optional<QStringList> Database::removeMissingTracks(const QStringList &paths)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeMissingTracks");
    QStringList removed;
    if (paths.isEmpty()) return removed;

    QStringList uniquePaths = paths;
    uniquePaths.removeDuplicates();

    SqlUtil::Savepoint transaction(m_db, &m_lastError);
    if (!transaction.active()) return std::nullopt;
    constexpr qsizetype chunkSize = 500;
    for (qsizetype start = 0; start < uniquePaths.size(); start += chunkSize) {
        const auto count = std::min(chunkSize, uniquePaths.size() - start);
        SqlUtil::Query query(m_db);
        if (!query.prepare(QStringLiteral("DELETE FROM tracks WHERE missing = 1 AND path IN (%1) RETURNING path")
                               .arg(SqlUtil::sqlPlaceholders(count)))) {
            m_lastError = query.lastError().text();
            return std::nullopt;
        }
        for (qsizetype i = 0; i < count; ++i) {
            query.addBindValue(uniquePaths.at(start + i));
        }
        if (query.exec()) {
            while (query.next()) {
                removed.append(query.value(0).toString());
            }
        }
        if (query.lastError().isValid()) {
            m_lastError = query.lastError().text();
            return std::nullopt;
        }
    }
    if (!transaction.commit()) return std::nullopt;
    return removed;
}

int Database::missingTrackCount() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::missingTrackCount");
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("SELECT COUNT(*) FROM tracks WHERE missing = 1")) && query.next()) {
        return query.value(0).toInt();
    }
    return 0;
}


MetadataBlob::FullMetadata Database::fullMetadata(const QString &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::fullMetadata");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT m.raw_size, m.data FROM track_metadata m JOIN tracks t ON t.id = m.track_id WHERE t.path = ?"));
    query.addBindValue(path);
    if (query.exec() && query.next()) {
        const qint64 rawSize = query.value(0).toLongLong();
        const QByteArray blob = query.value(1).toByteArray();
        return MetadataBlob::decode(blob, rawSize);
    }
    return {};
}

QStringList Database::genresForTrack(const QString &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genresForTrack");
    QStringList genres;
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT g.genre FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE t.path = ? ORDER BY g.genre_folded"));
    query.addBindValue(path);
    if (query.exec()) {
        while (query.next()) {
            genres.append(query.value(0).toString());
        }
    }
    return genres;
}

QHash<QString, int> Database::genreTrackCounts(int *taggedTrackTotal) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreTrackCounts");
    QHash<QString, int> counts;
    // track_genres' primary key is (track_id, genre_folded), so COUNT(*) per
    // genre_folded is already a distinct-track count — no DISTINCT needed.
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("SELECT genre_folded, COUNT(*) FROM track_genres GROUP BY genre_folded"))) {
        while (query.next()) {
            counts.insert(query.value(0).toString(), query.value(1).toInt());
        }
    }
    if (taggedTrackTotal != nullptr) {
        *taggedTrackTotal = 0;
        SqlUtil::Query totalQuery(m_db);
        if (totalQuery.exec(QStringLiteral("SELECT COUNT(DISTINCT track_id) FROM track_genres")) && totalQuery.next()) {
            *taggedTrackTotal = totalQuery.value(0).toInt();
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

    SqlUtil::Query query(m_db);
    query.prepare(sql);
    query.addBindValue(albumArtist);
    if (query.exec()) {
        while (query.next()) {
            counts.push_back({query.value(0).toString(), query.value(1).toInt()});
        }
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

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT DISTINCT t.artist_name "
        "FROM track_genres g JOIN tracks t ON t.id = g.track_id "
        "WHERE g.genre_folded = ? AND t.artist_name IS NOT NULL AND t.artist_name <> '' "
        "ORDER BY t.artist_name COLLATE NOCASE, t.artist_name "
        "LIMIT ?"));
    query.addBindValue(folded);
    query.addBindValue(limit);
    if (query.exec()) {
        while (query.next()) {
            artists.append(query.value(0).toString());
        }
    }
    return artists;
}

QHash<QString, QString> Database::genreAliases() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::genreAliases");
    QHash<QString, QString> aliases;
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("SELECT alias_folded, canonical_folded FROM genre_aliases"))) {
        while (query.next()) {
            aliases.insert(query.value(0).toString(), query.value(1).toString());
        }
    }
    return aliases;
}

bool Database::setGenreAlias(const QString &alias, const QString &canonical)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setGenreAlias");
    const QString aliasFolded = GenreTags::folded(alias);
    const QString canonicalFolded = GenreTags::folded(canonical);
    if (aliasFolded.isEmpty() || canonicalFolded.isEmpty()) {
        m_lastError = QStringLiteral("Genre alias and canonical genre are required");
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO genre_aliases(alias_folded, canonical_folded, updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(alias_folded) DO UPDATE SET canonical_folded=excluded.canonical_folded, updated_at=datetime('now')"));
    query.addBindValue(aliasFolded);
    query.addBindValue(canonicalFolded);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::removeGenreAlias(const QString &alias)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeGenreAlias");
    const QString aliasFolded = GenreTags::folded(alias);
    if (aliasFolded.isEmpty()) {
        m_lastError = QStringLiteral("Genre alias is required");
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM genre_aliases WHERE alias_folded = ?"));
    query.addBindValue(aliasFolded);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

QSet<QString> Database::ignoredRadioGenres() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::ignoredRadioGenres");
    QSet<QString> ignored;
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("SELECT genre_folded FROM radio_ignored_genres"))) {
        while (query.next()) {
            ignored.insert(query.value(0).toString());
        }
    }
    return ignored;
}

bool Database::setRadioGenreIgnored(const QString &genreFolded, bool ignored)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setRadioGenreIgnored");
    const QString folded = GenreTags::folded(genreFolded);
    if (folded.isEmpty()) {
        m_lastError = QStringLiteral("Genre is required");
        return false;
    }

    SqlUtil::Query query(m_db);
    if (ignored) {
        query.prepare(QStringLiteral(
            "INSERT INTO radio_ignored_genres(genre_folded, updated_at) VALUES(?, datetime('now')) "
            "ON CONFLICT(genre_folded) DO UPDATE SET updated_at=datetime('now')"));
    } else {
        query.prepare(QStringLiteral("DELETE FROM radio_ignored_genres WHERE genre_folded = ?"));
    }
    query.addBindValue(folded);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

QVector<Artist> Database::albumArtists() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::albumArtists");
    QVector<Artist> artists;
    SqlUtil::Query query(m_db);
    QString sql = QStringLiteral("SELECT album_artist_name, COUNT(DISTINCT album_title) FROM tracks t WHERE t.missing = 0 AND ")
        + visibleTrackPredicate(QStringLiteral("t"), m_showGuessedPlaceholders);
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (prepareExclusionFilter()) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    sql += QStringLiteral(" GROUP BY album_artist_name ORDER BY lower(album_artist_name)");
    query.exec(sql);
    while (query.next()) {
        Artist artist;
        artist.name = query.value(0).toString();
        artist.albumCount = query.value(1).toInt();
        artists.push_back(artist);
    }
    return artists;
}

QVector<Album> Database::albumsForArtist(const QString &albumArtist) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::albumsForArtist");
    QVector<Album> albums;
    SqlUtil::Query query(m_db);
    const QString effectiveTrackRating = effectiveRatingSql(QStringLiteral("t.rating_0_100"),
                                                            QStringLiteral("utr.rating_0_100"),
                                                            QStringLiteral("p.status"));
    const QString excludedClause = prepareExclusionFilter()
        ? QStringLiteral(" AND mzt_path_excluded(t.path) = 0")
        : QString();
    query.prepare(QStringLiteral(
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
    query.addBindValue(albumArtist);
    query.exec();
    while (query.next()) {
        Album album;
        album.title = query.value(0).toString();
        album.albumArtistName = albumArtist;
        album.date = query.value(1).toString();
        album.trackCount = query.value(2).toInt();
        album.averageRating0To100 = query.value(3).isNull() ? -1 : query.value(3).toInt();
        album.knownRatingCount = query.value(4).toInt();
        album.representativeDir = query.value(5).toString();
        album.hasUserRating = !query.value(6).isNull();
        album.effectiveRating0To100 = album.hasUserRating ? query.value(6).toInt() : album.averageRating0To100;
        album.originalDate = query.value(7).toString();
        album.addedMtime = query.value(8).toLongLong();
        albums.push_back(album);
    }
    return albums;
}

QVector<Database::AlbumWithPath> Database::allAlbumsWithRepresentativePath() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allAlbumsWithRepresentativePath");
    QVector<AlbumWithPath> albums;
    SqlUtil::Query query(m_db);
    const QString effectiveTrackRating = effectiveRatingSql(QStringLiteral("t.rating_0_100"),
                                                            QStringLiteral("utr.rating_0_100"),
                                                            QStringLiteral("p.status"));
    const QString excludedClause = prepareExclusionFilter()
        ? QStringLiteral(" AND mzt_path_excluded(t.path) = 0")
        : QString();
    query.prepare(QStringLiteral(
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
    query.exec();
    while (query.next()) {
        AlbumWithPath row;
        row.album.albumArtistName = query.value(0).toString();
        row.album.title = query.value(1).toString();
        row.album.date = query.value(2).toString();
        row.album.trackCount = query.value(3).toInt();
        row.album.averageRating0To100 = query.value(4).isNull() ? -1 : query.value(4).toInt();
        row.album.knownRatingCount = query.value(5).toInt();
        row.album.representativeDir = query.value(6).toString();
        row.album.hasUserRating = !query.value(7).isNull();
        row.album.effectiveRating0To100 = row.album.hasUserRating ? query.value(7).toInt() : row.album.averageRating0To100;
        row.album.originalDate = query.value(8).toString();
        row.album.addedMtime = query.value(9).toLongLong();
        row.representativePath = query.value(10).toString();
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
    SqlUtil::Query query(m_db);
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
        sql += QStringLiteral(" AND t.album_title IN (%1)").arg(SqlUtil::sqlPlaceholders(filters.size()));
    }
    sql += QStringLiteral(" ORDER BY lower(t.album_title), t.disc_number, t.track_number, lower(t.title)");
    query.prepare(sql);
    query.addBindValue(albumArtist);
    for (const QString &filter : filters) {
        query.addBindValue(filter);
    }
    query.exec();
    while (query.next()) {
        tracks.push_back(readTrackRow(query));
    }
    return tracks;
}

QVector<Track> Database::allTracks(const QStringList &albumTitleFilters) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allTracks");
    QStringList filters = albumTitleFilters;
    filters.removeAll(QString());

    QVector<Track> tracks;
    SqlUtil::Query query(m_db);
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
        sql += QStringLiteral(" AND t.album_title IN (%1)").arg(SqlUtil::sqlPlaceholders(filters.size()));
    }
    sql += QStringLiteral(" ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title)");
    query.prepare(sql);
    for (const QString &filter : filters) {
        query.addBindValue(filter);
    }
    query.exec();
    while (query.next()) {
        tracks.push_back(readTrackRow(query));
    }
    return tracks;
}

Track Database::trackForPath(const QString &path) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackForPath");
    SqlUtil::Query query(m_db);
    query.prepare(trackSelectPrefix() + QStringLiteral("WHERE t.path = ?"));
    query.addBindValue(path);
    if (!query.exec() || !query.next()) {
        return {};
    }
    return readTrackRow(query);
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
        SqlUtil::Query query(m_db);
        query.prepare(trackSelectPrefix() + QStringLiteral("WHERE t.path IN (%1)").arg(SqlUtil::sqlPlaceholders(count)));
        for (qsizetype i = 0; i < count; ++i) query.addBindValue(uniquePaths.at(start + i));
        if (!query.exec()) {
            m_lastError = query.lastError().text();
            return {};
        }
        while (query.next()) {
            Track track = readTrackRow(query);
            found.insert(track.path, std::move(track));
        }
        if (query.lastError().isValid()) {
            m_lastError = query.lastError().text();
            return {};
        }
    }
    QVector<Track> result;
    result.reserve(paths.size());
    for (const auto &path : paths) result.push_back(found.value(path));
    return result;
}

void Database::enrichTrackForStatus(Track &track) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::enrichTrackForStatus");
    // Fill the rich scanned columns that the queue/album loaders skip for speed,
    // so the status JSON can expose audio props, totals, sort/reading names, the
    // rating source, and the track-level MusicBrainz ids. Leaves already-set
    // fields (title/artist/ratings/…) untouched.
    if (track.path.isEmpty()) {
        return;
    }
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT track_total, disc_total, rating_source, sample_rate_hz, bitrate_kbps, channels, codec, bit_depth, "
        "title_sort, artist_sort, album_artist_sort, album_sort, "
        "musicbrainz_recording_id, musicbrainz_track_id, musicbrainz_release_id "
        "FROM tracks WHERE path = ?"));
    query.addBindValue(track.path);
    if (!query.exec() || !query.next()) {
        return;
    }
    track.trackTotal = query.value(0).toInt();
    track.discTotal = query.value(1).toInt();
    track.ratingSource = sourceFromName(query.value(2).toString());
    track.sampleRateHz = query.value(3).toInt();
    track.bitrateKbps = query.value(4).toInt();
    track.channels = query.value(5).toInt();
    track.codec = query.value(6).toString();
    track.bitDepth = query.value(7).toInt();
    track.titleSort = query.value(8).toString();
    track.artistSort = query.value(9).toString();
    track.albumArtistSort = query.value(10).toString();
    track.albumSort = query.value(11).toString();
    track.musicBrainz.recordingId = query.value(12).toString();
    track.musicBrainz.trackId = query.value(13).toString();
    track.musicBrainz.releaseId = query.value(14).toString();
}

QVector<Track> Database::searchTracksLike(const QString &text, int limit) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::searchTracksLike");
    QVector<Track> tracks;
    const QString needle = text.trimmed();
    if (needle.isEmpty() || limit <= 0) {
        return tracks;
    }

    SqlUtil::Query query(m_db);
    query.prepare(trackSelectPrefix() + QStringLiteral(
        "WHERE t.missing = 0 AND (t.title LIKE ? ESCAPE '\\' OR t.artist_name LIKE ? ESCAPE '\\' "
        "OR t.album_artist_name LIKE ? ESCAPE '\\' OR t.album_title LIKE ? ESCAPE '\\' OR t.filename LIKE ? ESCAPE '\\') "
        "ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title) "
        "LIMIT ?"));
    const QString escaped = SqlUtil::likeEscaped(needle);
    const QString pattern = QStringLiteral("%%%1%%").arg(escaped);
    for (int i = 0; i < 5; ++i) {
        query.addBindValue(pattern);
    }
    query.addBindValue(limit);
    if (!query.exec()) {
        return tracks;
    }
    while (query.next()) {
        tracks.push_back(readTrackRow(query));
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

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO user_track_ratings(track_path, rating_0_100, updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(track_path) DO UPDATE SET rating_0_100=excluded.rating_0_100, updated_at=datetime('now')"));
    query.addBindValue(trackPath);
    query.addBindValue(normalized);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

Database::TrackRatingSnapshot Database::trackRatingSnapshot(const QString &trackPath) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackRatingSnapshot");
    TrackRatingSnapshot snapshot;
    if (!m_db.isOpen() || trackPath.isEmpty()) {
        return snapshot;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT t.rating_0_100, utr.rating_0_100, p.status, t.musicbrainz_recording_id "
        "FROM tracks t "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "WHERE t.path = ?"));
    query.addBindValue(trackPath);
    if (!query.exec() || !query.next()) {
        return snapshot;
    }

    snapshot.found = true;
    const int scannedRating = query.value(0).isNull() ? -1 : query.value(0).toInt();
    snapshot.hasUserRating = !query.value(1).isNull();
    snapshot.userRating0To100 = snapshot.hasUserRating ? query.value(1).toInt() : -1;
    snapshot.effectiveRating0To100 = LegacyRating::effective(scannedRating,
                                                            snapshot.hasUserRating,
                                                            snapshot.userRating0To100,
                                                            query.value(2).toString());
    snapshot.mbRecordingId = query.value(3).toString();
    return snapshot;
}

bool Database::clearUserTrackRating(const QString &trackPath)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearUserTrackRating");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM user_track_ratings WHERE track_path = ?"));
    query.addBindValue(trackPath);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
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

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO user_track_flags(track_path, %1, updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(track_path) DO UPDATE SET %1=excluded.%1, updated_at=datetime('now')")
                      .arg(column));
    query.addBindValue(trackPath);
    query.addBindValue(on ? 1 : 0);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::trackFlag(const QString &trackPath, TrackFlag flag) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::trackFlag");
    const QString column = trackFlagColumn(flag);
    if (trackPath.isEmpty() || column.isEmpty()) {
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("SELECT %1 FROM user_track_flags WHERE track_path = ?").arg(column));
    query.addBindValue(trackPath);
    if (!query.exec() || !query.next()) {
        return false;
    }
    return query.value(0).toBool();
}

QSet<QString> Database::flaggedPaths(TrackFlag flag) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::flaggedPaths");
    QSet<QString> paths;
    const QString column = trackFlagColumn(flag);
    if (column.isEmpty()) {
        return paths;
    }

    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("SELECT track_path FROM user_track_flags WHERE %1 <> 0").arg(column))) {
        while (query.next()) {
            paths.insert(query.value(0).toString());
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

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO pending_track_rating_writes(track_path, rating_0_100, status, last_error, updated_at) VALUES(?, ?, ?, ?, datetime('now')) "
        "ON CONFLICT(track_path) DO UPDATE SET rating_0_100=excluded.rating_0_100, status=excluded.status, last_error=excluded.last_error, updated_at=datetime('now')"));
    query.addBindValue(trackPath);
    query.addBindValue(normalized);
    query.addBindValue(status);
    query.addBindValue(lastError);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::clearPendingTrackRatingWrite(const QString &trackPath, int expectedRating)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearPendingTrackRatingWrite");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM pending_track_rating_writes WHERE track_path = ? AND (? < 0 OR rating_0_100 = ?)"));
    query.addBindValue(trackPath);
    query.addBindValue(expectedRating);
    query.addBindValue(expectedRating);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::recordRatingWriteFailure(const QString &trackPath, int expectedRating,
                                      const QString &status, const QString &error)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::recordRatingWriteFailure");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO pending_track_rating_writes(track_path, rating_0_100, status, last_error, updated_at) "
        "SELECT ?, ?, ?, ?, datetime('now') WHERE EXISTS ("
        "SELECT 1 FROM user_track_ratings WHERE track_path = ? AND rating_0_100 = ?) "
        "ON CONFLICT(track_path) DO UPDATE SET status=excluded.status, last_error=excluded.last_error, updated_at=excluded.updated_at "
        "WHERE pending_track_rating_writes.rating_0_100 = excluded.rating_0_100"));
    query.addBindValue(trackPath);
    query.addBindValue(expectedRating);
    query.addBindValue(status);
    query.addBindValue(error);
    query.addBindValue(trackPath);
    query.addBindValue(expectedRating);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

QVector<Track> Database::tracksWithUserRatings() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksWithUserRatings");
    QVector<Track> tracks;
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral("SELECT %1 "
        "FROM user_track_ratings utr JOIN tracks t ON t.path = utr.track_path "
        "LEFT JOIN pending_track_rating_writes p ON p.track_path = t.path "
        "ORDER BY lower(t.album_artist_name), lower(t.album_title), t.disc_number, t.track_number, lower(t.title)")
                   .arg(QString::fromLatin1(kTrackSelectColumns)));
    while (query.next()) {
        tracks.push_back(readTrackRow(query));
    }
    return tracks;
}

QVector<Track> Database::tracksWithPendingRatingWrites() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::tracksWithPendingRatingWrites");
    QVector<Track> tracks;
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral("SELECT %1, p.rating_0_100 "
        "FROM pending_track_rating_writes p JOIN tracks t ON t.path = p.track_path "
        "LEFT JOIN user_track_ratings utr ON utr.track_path = t.path "
        "WHERE p.status IN (%2) "
        "ORDER BY p.updated_at ASC")
                   .arg(QString::fromLatin1(kTrackSelectColumns),
                        QString::fromLatin1(kRatingOverlayStatusesSql)));
    while (query.next()) {
        Track track = readTrackRow(query);
        track.hasUserRating = true;
        track.effectiveRating0To100 = query.value(kTrackSelectColumnCount).toInt();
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

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "UPDATE tracks SET rating_0_100 = ?, rating_source = ?, file_size = ?, file_mtime = ?, scanned_at = datetime('now') WHERE path = ?"));
    query.addBindValue(normalized);
    query.addBindValue(sourceName(source));
    query.addBindValue(fileSize);
    query.addBindValue(fileMtime);
    query.addBindValue(trackPath);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return query.numRowsAffected() > 0;
}

bool Database::setUserAlbumRating(const QString &albumArtistName, const QString &albumTitle, int rating0To100)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setUserAlbumRating");
    const int normalized = Rating::normalized0To100(rating0To100);
    if (!Rating::isValidStoredValue(normalized) || normalized < 0) {
        m_lastError = QStringLiteral("Invalid rating");
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO user_album_ratings(album_artist_name, album_title, rating_0_100, updated_at) VALUES(?, ?, ?, datetime('now')) "
        "ON CONFLICT(album_artist_name, album_title) DO UPDATE SET rating_0_100=excluded.rating_0_100, updated_at=datetime('now')"));
    query.addBindValue(albumArtistName);
    query.addBindValue(albumTitle);
    query.addBindValue(normalized);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::clearUserAlbumRating(const QString &albumArtistName, const QString &albumTitle)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearUserAlbumRating");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM user_album_ratings WHERE album_artist_name = ? AND album_title = ?"));
    query.addBindValue(albumArtistName);
    query.addBindValue(albumTitle);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

QVector<Database::RadioWeightProfile> Database::radioWeightProfiles() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioWeightProfiles");
    QVector<RadioWeightProfile> profiles;
    SqlUtil::Query query(m_db);
    if (!query.exec(QStringLiteral(
            "SELECT name, weights_json, updated_at FROM radio_weight_profiles ORDER BY name COLLATE NOCASE ASC"))) {
        return profiles;
    }
    while (query.next()) {
        profiles.push_back({
            query.value(0).toString(),
            query.value(1).toString(),
            query.value(2).toString(),
        });
    }
    return profiles;
}

QString Database::radioWeightProfile(const QString &name) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::radioWeightProfile");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("SELECT weights_json FROM radio_weight_profiles WHERE name = ?"));
    query.addBindValue(name);
    if (!query.exec() || !query.next()) {
        return {};
    }
    return query.value(0).toString();
}

bool Database::saveRadioWeightProfile(const QString &name, const QString &weightsJson)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::saveRadioWeightProfile");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO radio_weight_profiles(name, weights_json, updated_at) VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(name) DO UPDATE SET weights_json=excluded.weights_json, updated_at=datetime('now')"));
    query.addBindValue(name);
    query.addBindValue(weightsJson);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::removeRadioWeightProfile(const QString &name)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeRadioWeightProfile");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM radio_weight_profiles WHERE name = ?"));
    query.addBindValue(name);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

QString Database::contentGroupPin(qint64 groupId) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::contentGroupPin");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("SELECT pinned_path FROM content_group_pins WHERE content_group_id = ?"));
    query.addBindValue(groupId);
    if (query.exec() && query.next()) {
        return query.value(0).toString();
    }
    return {};
}

QHash<qint64, QString> Database::contentGroupPins() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::contentGroupPins");
    QHash<qint64, QString> pins;
    SqlUtil::Query query(m_db);
    if (query.exec(QStringLiteral("SELECT content_group_id, pinned_path FROM content_group_pins"))) {
        while (query.next()) {
            pins.insert(query.value(0).toLongLong(), query.value(1).toString());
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

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO content_group_pins(content_group_id, pinned_path, updated_at) "
        "VALUES(?, ?, datetime('now')) "
        "ON CONFLICT(content_group_id) DO UPDATE SET "
        "pinned_path = excluded.pinned_path, updated_at = excluded.updated_at"));
    query.addBindValue(groupId);
    query.addBindValue(path);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::removeContentGroupPin(qint64 groupId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeContentGroupPin");
    if (m_rejectContentGroupPinWrites) {
        m_lastError = QStringLiteral("Legacy content-group pin writes are disabled while Core is active");
        return false;
    }
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM content_group_pins WHERE content_group_id = ?"));
    query.addBindValue(groupId);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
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
                              QObject *context, std::function<void(bool, QString)> done)
{
    if (!m_settingsMirror) {
        if (done) {
            done(false, QStringLiteral("Settings store is unavailable."));
        }
        return;
    }
    m_settingsMirror->persistSetting(key, value, context, std::move(done));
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
    if (!m_db.isOpen() || !m_db.driver()) return;
    const QVariant handle = m_db.driver()->handle();
    if (!handle.isValid() || std::strcmp(handle.typeName(), "sqlite3*") != 0) return;
    sqlite3 *sqlite = *static_cast<sqlite3 *const *>(handle.constData());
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
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral(
        "SELECT id, name, source_prefix, target_prefix, priority, readable, writable, enabled "
        "FROM link_roots "
        "ORDER BY priority DESC, id ASC"));
    while (query.next()) {
        LinkRoot root;
        root.id = query.value(0).toInt();
        root.name = query.value(1).toString();
        root.sourcePrefix = query.value(2).toString();
        root.targetPrefix = query.value(3).toString();
        root.priority = query.value(4).toInt();
        root.readable = query.value(5).toBool();
        root.writable = query.value(6).toBool();
        root.enabled = query.value(7).toBool();
        roots.push_back(root);
    }
    return roots;
}

bool Database::saveLinkRoot(const LinkRoot &linkRoot)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::saveLinkRoot");
    if (linkRoot.sourcePrefix.trimmed().isEmpty() || linkRoot.targetPrefix.trimmed().isEmpty()) {
        m_lastError = QStringLiteral("Link root source and target prefixes are required");
        return false;
    }

    SqlUtil::Query query(m_db);
    if (linkRoot.id > 0) {
        query.prepare(QStringLiteral(
            "UPDATE link_roots "
            "SET name = ?, source_prefix = ?, target_prefix = ?, priority = ?, readable = ?, writable = ?, enabled = ?, updated_at = datetime('now') "
            "WHERE id = ?"));
        query.addBindValue(linkRoot.name);
        query.addBindValue(linkRoot.sourcePrefix);
        query.addBindValue(linkRoot.targetPrefix);
        query.addBindValue(linkRoot.priority);
        query.addBindValue(linkRoot.readable ? 1 : 0);
        query.addBindValue(linkRoot.writable ? 1 : 0);
        query.addBindValue(linkRoot.enabled ? 1 : 0);
        query.addBindValue(linkRoot.id);
    } else {
        query.prepare(QStringLiteral(
            "INSERT INTO link_roots(name, source_prefix, target_prefix, priority, readable, writable, enabled, created_at, updated_at) "
            "VALUES(?, ?, ?, ?, ?, ?, ?, datetime('now'), datetime('now'))"));
        query.addBindValue(linkRoot.name);
        query.addBindValue(linkRoot.sourcePrefix);
        query.addBindValue(linkRoot.targetPrefix);
        query.addBindValue(linkRoot.priority);
        query.addBindValue(linkRoot.readable ? 1 : 0);
        query.addBindValue(linkRoot.writable ? 1 : 0);
        query.addBindValue(linkRoot.enabled ? 1 : 0);
    }

    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::removeLinkRoot(int id)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeLinkRoot");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM link_roots WHERE id = ?"));
    query.addBindValue(id);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

QVector<ScanRoot> Database::scanRoots() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::scanRoots");
    QVector<ScanRoot> roots;
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral(
        "SELECT id, name, path, scan_enabled, library_enabled, created_at, updated_at, last_scanned_at, last_error "
        "FROM scan_roots "
        "ORDER BY lower(path)"));
    while (query.next()) {
        ScanRoot root;
        root.id = query.value(0).toInt();
        root.name = query.value(1).toString();
        root.path = query.value(2).toString();
        root.scanEnabled = query.value(3).toBool();
        root.libraryEnabled = query.value(4).toBool();
        root.createdAt = query.value(5).toString();
        root.updatedAt = query.value(6).toString();
        root.lastScannedAt = query.value(7).toString();
        root.lastError = query.value(8).toString();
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
    const QString dbName = m_db.databaseName();
    const auto rootsLock = (!dbName.isEmpty() && dbName != QLatin1String(":memory:"))
        ? StorePaths::lockLibraryRoots(StorePaths::absolute(dbName))
        : StorePaths::LibraryRootsLock{};
    const QString path = cleanRootPath(root.path);
    if (path.trimmed().isEmpty()) {
        m_lastError = QStringLiteral("Source directory path is required");
        return false;
    }

    const QFileInfo info(path);
    if (!info.exists() || !info.isDir() || info.isSymLink()) {
        m_lastError = QStringLiteral("Source directory must be an existing non-symlink directory");
        return false;
    }

    const QString fallbackName = info.fileName().isEmpty() ? path : info.fileName();
    const QString name = root.name.trimmed().isEmpty() ? fallbackName : root.name.trimmed();
    SqlUtil::Query query(m_db);
    if (root.id > 0) {
        query.prepare(QStringLiteral(
            "UPDATE scan_roots "
            "SET name = ?, path = ?, scan_enabled = ?, library_enabled = ?, updated_at = datetime('now') "
            "WHERE id = ?"));
        query.addBindValue(name);
        query.addBindValue(path);
        query.addBindValue(root.scanEnabled ? 1 : 0);
        query.addBindValue(root.libraryEnabled ? 1 : 0);
        query.addBindValue(root.id);
    } else {
        query.prepare(QStringLiteral(
            "INSERT INTO scan_roots(path, name, scan_enabled, library_enabled, created_at, updated_at) "
            "VALUES(?, ?, ?, ?, datetime('now'), datetime('now'))"));
        query.addBindValue(path);
        query.addBindValue(name);
        query.addBindValue(root.scanEnabled ? 1 : 0);
        query.addBindValue(root.libraryEnabled ? 1 : 0);
    }

    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::removeScanRoot(int id)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::removeScanRoot");
    const QString dbName = m_db.databaseName();
    const auto rootsLock = (!dbName.isEmpty() && dbName != QLatin1String(":memory:"))
        ? StorePaths::lockLibraryRoots(StorePaths::absolute(dbName))
        : StorePaths::LibraryRootsLock{};
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM scan_roots WHERE id = ?"));
    query.addBindValue(id);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::setScanRootLastScanned(int id, const QString &lastError)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::setScanRootLastScanned");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "UPDATE scan_roots "
        "SET last_scanned_at = datetime('now'), last_error = ?, updated_at = datetime('now') "
        "WHERE id = ?"));
    query.addBindValue(lastError);
    query.addBindValue(id);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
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
    SqlUtil::Query query(m_db);
    QString sql = trackSelectPrefix() + QStringLiteral("WHERE t.parent_dir = ? AND t.missing = 0");
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (filterExcluded) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    sql += QStringLiteral(" ORDER BY t.disc_number, t.track_number, lower(t.filename)");
    query.prepare(sql);
    query.addBindValue(cleanDirectory);
    query.exec();
    while (query.next()) {
        tracks.push_back(readTrackRow(query));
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
    SqlUtil::Query query(m_db);
    QString sql = trackSelectPrefix()
        + QStringLiteral("WHERE t.missing = 0 AND %1").arg(playablePredicate(QStringLiteral("t")));
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" ORDER BY RANDOM() LIMIT ?");
    query.prepare(sql);
    query.addBindValue(fetch);
    query.exec();
    while (query.next() && tracks.size() < count) {
        if (excludePaths.contains(query.value(0).toString())) {
            continue;
        }
        tracks.push_back(readTrackRow(query));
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
        .arg(SqlUtil::sqlPlaceholders(lookupGenres.size()), playablePredicate(QStringLiteral("t")));
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" GROUP BY t.id LIMIT ?");

    SqlUtil::Query query(m_db);
    query.prepare(sql);
    for (const QString &genre : lookupGenres) {
        query.addBindValue(genre);
    }
    query.addBindValue(limit);
    if (!query.exec()) {
        return rows;
    }
    while (query.next()) {
        rows.push_back(readRadioCandidateRow(query));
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

    SqlUtil::Query query(m_db);
    query.prepare(sql);
    query.addBindValue(limit);
    if (!query.exec()) {
        return rows;
    }
    while (query.next()) {
        rows.push_back(readRadioCandidateRow(query));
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
            .arg(SqlUtil::sqlPlaceholders(count), playablePredicate(QStringLiteral("t")));
        if (hasScanRoots(m_db)) {
            sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
        }
        sql += QStringLiteral(" GROUP BY t.id");

        SqlUtil::Query query(m_db);
        query.prepare(sql);
        for (qsizetype i = 0; i < count; ++i) {
            query.addBindValue(uniquePaths.at(start + i));
        }
        if (!query.exec()) {
            continue;
        }
        while (query.next()) {
            rows.push_back(readRadioCandidateRow(query));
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

    SqlUtil::Query query(m_db);
    if (!query.exec(sql)) {
        *error = query.lastError().text();
        return false;
    }
    while (query.next()) {
        rows->push_back(readRadioCandidateRow(query));
    }
    if (query.lastError().isValid()) {
        *error = query.lastError().text();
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
    SqlUtil::Savepoint snapshot(m_db, &error);
    if (!snapshot.active()) {
        SqlUtil::ErrorCapture::record(error);
        return {};
    }

    std::optional<QStringList> scope;
    if (hasScanRoots(m_db)) {
        scope.emplace();
        if (selected.isEmpty()) {
            SqlUtil::Query roots(m_db);
            roots.exec(QStringLiteral("SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY path"));
            while (roots.next()) scope->push_back(roots.value(0).toString());
        } else {
            SqlUtil::Query root(m_db);
            root.prepare(QStringLiteral("SELECT path FROM scan_roots WHERE path=? AND library_enabled=1"));
            for (QString ancestor = selected;;) {
                root.bindValue(0, ancestor);
                if (root.exec() && root.next()) scope->push_back(root.value(0).toString());
                root.finish();
                if (!scope->isEmpty() || ancestor == QStringLiteral("/")) break;
                ancestor.truncate(std::max<qsizetype>(1, ancestor.lastIndexOf(QLatin1Char('/'))));
            }
            if (scope->isEmpty()) {
                const QString prefix = selected == QStringLiteral("/") ? selected : selected + QLatin1Char('/');
                QString end = prefix;
                end.back() = QLatin1Char('0');
                SqlUtil::Query roots(m_db);
                // The path index bounds the scan to descendants of this directory.
                roots.prepare(QStringLiteral("SELECT path FROM scan_roots WHERE path>? AND path<? AND +library_enabled=1 ORDER BY path"));
                roots.addBindValue(prefix);
                roots.addBindValue(end);
                if (roots.exec()) while (roots.next()) scope->push_back(roots.value(0).toString());
            }
        }
    }
    if (!snapshot.commit()) SqlUtil::ErrorCapture::record(error);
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
    SqlUtil::Query query(m_db);
    QString sql = QStringLiteral("SELECT DISTINCT t.parent_dir FROM tracks t WHERE t.missing = 0");
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    sql += QStringLiteral(" ORDER BY lower(t.parent_dir)");
    query.exec(sql);

    const QVector<ScanRoot> libraryRoots = enabledLibraryRoots();
    while (query.next()) {
        const QString dir = cleanRootPath(query.value(0).toString());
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
    SqlUtil::Query select(m_db);
    select.prepare(QStringLiteral("SELECT id FROM media_sources WHERE kind = ? AND name = ?"));
    select.addBindValue(kind);
    select.addBindValue(name);
    if (!select.exec()) {
        m_lastError = select.lastError().text();
        return 0;
    }

    if (select.next()) {
        const qint64 id = select.value(0).toLongLong();
        SqlUtil::Query update(m_db);
        update.prepare(QStringLiteral(
            "UPDATE media_sources "
            "SET root_hint = ?, config_path = ?, enabled = 1, updated_at = datetime('now') "
            "WHERE id = ?"));
        update.addBindValue(rootHint);
        update.addBindValue(configPath);
        update.addBindValue(id);
        if (!update.exec()) {
            m_lastError = update.lastError().text();
            return 0;
        }
        return id;
    }

    SqlUtil::Query insert(m_db);
    insert.prepare(QStringLiteral(
        "INSERT INTO media_sources(kind, name, root_hint, config_path, enabled, created_at, updated_at) "
        "VALUES(?, ?, ?, ?, 1, datetime('now'), datetime('now'))"));
    insert.addBindValue(kind);
    insert.addBindValue(name);
    insert.addBindValue(rootHint);
    insert.addBindValue(configPath);
    if (!insert.exec()) {
        m_lastError = insert.lastError().text();
        return 0;
    }
    return insert.lastInsertId().toLongLong();
}

bool Database::applyMpdImport(const MpdCatalogue::Step &step, const std::atomic_bool &cancelled, bool &more)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::applyMpdImport");
    namespace MpdSql = MpdCatalogue::Sql;
    more = false;
    if (cancelled.load() || !beginImmediateTransaction()) return false;
    auto rollback = qScopeGuard([this] { rollbackTransaction(); });
    SqlUtil::Query query(m_db);
    const auto exec = [&]<class... Args>(const char *sql, const Args &...args) {
        if (!query.prepare(QString::fromLatin1(sql))) {
            m_lastError = query.lastError().text();
            return false;
        }
        (query.addBindValue(args), ...);
        if (query.exec()) return true;
        m_lastError = query.lastError().text();
        return false;
    };
    if (const auto *stage = std::get_if<MpdCatalogue::Stage>(&step)) {
        if (!exec(MpdSql::beginBatch, stage->batch)) return false;
        if (!query.prepare(QString::fromLatin1(MpdSql::stage))) {
            m_lastError = query.lastError().text();
            return false;
        }
        for (const auto &track : stage->tracks) {
            query.addBindValue(stage->batch);
            std::apply([&](const auto &...field) { (query.addBindValue(field), ...); }, MpdCatalogue::fields(track));
            query.addBindValue(qint64(MpdCatalogue::bytes(track)));
            if (!query.exec()) {
                m_lastError = query.lastError().text();
                return false;
            }
        }
    } else if (const auto *publish = std::get_if<MpdCatalogue::Publish>(&step)) {
        if (upsertMediaSource(QStringLiteral("mpd"), publish->source, publish->musicDirectory, publish->configPath) <= 0
            || !exec(MpdSql::beginBatch, publish->batch)
            || !exec(MpdSql::publish, publish->batch, publish->source, publish->musicDirectory, publish->configPath)
            || !execSql(query, QStringLiteral("UPDATE search_content_state SET revision=revision+1, revision_token=lower(hex(randomblob(16))) WHERE singleton=1"), &m_lastError)
            || !execSql(query, QStringLiteral("UPDATE search_mpd_state SET revision=revision+1, revision_token=lower(hex(randomblob(16))) WHERE singleton=1"), &m_lastError))
            return false;
    } else {
        if (!exec(MpdSql::retiredBatch)) return false;
        more = query.next();
        if (query.lastError().isValid()) {
            m_lastError = query.lastError().text();
            return false;
        }
        if (more) {
            const auto batch = query.value(0).toString();
            query.finish();
            if (!exec(MpdSql::pruneTracks, batch, qint64(MpdCatalogue::batchRows), qint64(MpdCatalogue::batchBytes))
                || !exec(MpdSql::pruneBatch, batch, batch)) return false;
        }
    }
    query.finish();
    if (cancelled.load() || !commitTransaction()) return false;
    rollback.dismiss();
    return true;
}

bool Database::clearMpdTracksForSource(qint64 sourceId)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::clearMpdTracksForSource");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("DELETE FROM mpd_tracks WHERE source_id = ?"));
    query.addBindValue(sourceId);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

bool Database::upsertMpdTrack(qint64 sourceId, const MpdTrack &track)
{
    MUZAITEN_ASSERT_NOT_GUI("Database::upsertMpdTrack");
    if (sourceId <= 0 || track.uri.isEmpty()) {
        m_lastError = QStringLiteral("MPD source id and URI are required");
        return false;
    }

    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "INSERT INTO mpd_tracks(source_id, uri, title, artist_name, album_artist_name, album_title, track_number, disc_number, duration_ms, date, musicbrainz_artist_id, musicbrainz_album_artist_id, musicbrainz_album_id, musicbrainz_recording_id, musicbrainz_release_track_id, last_seen_at) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, datetime('now')) "
        "ON CONFLICT(source_id, uri) DO UPDATE SET title=excluded.title, artist_name=excluded.artist_name, album_artist_name=excluded.album_artist_name, album_title=excluded.album_title, track_number=excluded.track_number, disc_number=excluded.disc_number, duration_ms=excluded.duration_ms, date=excluded.date, musicbrainz_artist_id=excluded.musicbrainz_artist_id, musicbrainz_album_artist_id=excluded.musicbrainz_album_artist_id, musicbrainz_album_id=excluded.musicbrainz_album_id, musicbrainz_recording_id=excluded.musicbrainz_recording_id, musicbrainz_release_track_id=excluded.musicbrainz_release_track_id, last_seen_at=datetime('now')"));
    query.addBindValue(sourceId);
    query.addBindValue(track.uri);
    query.addBindValue(track.title);
    query.addBindValue(track.artistName);
    query.addBindValue(track.albumArtistName);
    query.addBindValue(track.albumTitle);
    query.addBindValue(track.trackNumber);
    query.addBindValue(track.discNumber);
    query.addBindValue(track.durationMs);
    query.addBindValue(track.date);
    query.addBindValue(track.musicBrainz.artistId);
    query.addBindValue(track.musicBrainz.albumArtistId);
    query.addBindValue(track.musicBrainz.releaseId);
    query.addBindValue(track.musicBrainz.recordingId);
    query.addBindValue(track.musicBrainz.trackId);
    if (!query.exec()) {
        m_lastError = query.lastError().text();
        return false;
    }
    return true;
}

int Database::mpdTrackCount(qint64 sourceId) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdTrackCount");
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral("SELECT COUNT(*) FROM visible_mpd_tracks WHERE source_id = ?"));
    query.addBindValue(sourceId);
    if (!query.exec() || !query.next()) {
        return 0;
    }
    return query.value(0).toInt();
}

qint64 Database::mpdSourceId() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdSourceId");
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral("SELECT id FROM media_sources WHERE kind = 'mpd' ORDER BY id ASC LIMIT 1"));
    if (!query.next()) {
        return 0;
    }
    return query.value(0).toLongLong();
}

QVector<Artist> Database::mpdAlbumArtists() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdAlbumArtists");
    QVector<Artist> artists;
    SqlUtil::Query query(m_db);
    query.exec(QStringLiteral(
        "SELECT album_artist_name, COUNT(DISTINCT album_title) "
        "FROM visible_mpd_tracks "
        "WHERE album_artist_name IS NOT NULL AND album_artist_name != '' "
        "GROUP BY album_artist_name "
        "ORDER BY lower(album_artist_name)"));
    while (query.next()) {
        Artist artist;
        artist.name = query.value(0).toString();
        artist.albumCount = query.value(1).toInt();
        artists.push_back(artist);
    }
    return artists;
}

QVector<Album> Database::mpdAlbumsForArtist(const QString &albumArtist, const QString &musicDirectory) const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::mpdAlbumsForArtist");
    QVector<Album> albums;
    SqlUtil::Query query(m_db);
    query.prepare(QStringLiteral(
        "SELECT album_title, MIN(date), COUNT(*), MIN(uri) "
        "FROM visible_mpd_tracks "
        "WHERE album_artist_name = ? "
        "GROUP BY album_title "
        "ORDER BY lower(album_title)"));
    query.addBindValue(albumArtist);
    query.exec();
    while (query.next()) {
        Album album;
        album.title = query.value(0).toString();
        album.albumArtistName = albumArtist;
        album.date = query.value(1).toString();
        album.trackCount = query.value(2).toInt();
        album.averageRating0To100 = Rating::unset;
        album.effectiveRating0To100 = Rating::unset;
        const QString repUri = query.value(3).toString();
        if (!repUri.isEmpty() && !musicDirectory.trimmed().isEmpty()) {
            const QString cleanMusicDir = QDir::cleanPath(musicDirectory);
            const QString resolvedPath = QDir::isAbsolutePath(repUri)
                ? QDir::cleanPath(repUri)
                : QDir::cleanPath(QDir(cleanMusicDir).filePath(repUri));
            const bool withinMusicDir = QDir::isAbsolutePath(repUri)
                || resolvedPath == cleanMusicDir
                || (cleanMusicDir == QLatin1String("/")
                        ? resolvedPath.startsWith(QLatin1Char('/'))
                        : resolvedPath.startsWith(cleanMusicDir + QLatin1Char('/')));
            if (withinMusicDir) {
                album.representativeDir = QFileInfo(resolvedPath).absolutePath();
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
Search::SearchRecord localRowToRecord(QSqlQuery &query, QHash<QString, QString> &pool)
{
    Search::SearchRecord rec;
    rec.path              = query.value(0).toString();
    rec.filename          = query.value(1).toString();
    rec.title             = query.value(2).toString();
    rec.artistName        = internString(pool, query.value(3).toString());
    rec.albumArtistName   = internString(pool, query.value(4).toString());
    rec.albumTitle        = internString(pool, query.value(5).toString());
    rec.date              = internString(pool, query.value(6).toString());
    rec.durationMs        = query.value(7).toLongLong();
    rec.sampleRateHz      = query.value(8).toInt();
    rec.bitrateKbps       = query.value(9).toInt();
    rec.channels          = query.value(10).toInt();
    rec.codec             = internString(pool, query.value(11).toString());
    rec.rating0To100      = query.value(12).isNull() ? -1 : query.value(12).toInt();
    rec.trackNumber       = query.value(13).toInt();
    rec.discNumber        = query.value(14).toInt();
    rec.fileMtime         = query.value(15).toLongLong();
    rec.fileSize          = query.value(16).toLongLong();
    rec.bitDepth          = query.value(17).toInt();
    rec.titleSort         = query.value(18).toString();
    rec.artistSort        = internString(pool, query.value(19).toString());
    rec.albumArtistSort   = internString(pool, query.value(20).toString());
    rec.albumSort         = internString(pool, query.value(21).toString());
    rec.source            = Search::TrackSource::Local;
    return rec;
}

Search::SearchRecord mpdRowToRecord(QSqlQuery &query, QHash<QString, QString> &pool)
{
    Search::SearchRecord rec;
    rec.path            = query.value(0).toString();
    rec.filename        = rec.path.section(QLatin1Char('/'), -1);
    rec.title           = query.value(1).toString();
    rec.artistName      = internString(pool, query.value(2).toString());
    rec.albumArtistName = internString(pool, query.value(3).toString());
    rec.albumTitle      = internString(pool, query.value(4).toString());
    rec.date            = internString(pool, query.value(5).toString());
    rec.durationMs      = query.value(6).toLongLong();
    rec.trackNumber     = query.value(7).toInt();
    rec.discNumber      = query.value(8).toInt();
    rec.rating0To100    = -1;
    rec.source          = Search::TrackSource::Mpd; // MPD tracks carry no sort tags
    return rec;
}

} // namespace

QVector<Search::SearchRecord> Database::allTracksForSearch() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allTracksForSearch");
    QVector<Search::SearchRecord> records;
    SqlUtil::Query query(m_db);
    QString sql = kLocalSearchSelect;
    if (hasScanRoots(m_db)) {
        sql += QStringLiteral(" AND %1").arg(enabledLibraryRootPredicate(QStringLiteral("t"), enabledLibraryRoots()));
    }
    if (prepareExclusionFilter()) {
        sql += QStringLiteral(" AND mzt_path_excluded(t.path) = 0");
    }
    if (!query.exec(sql)) {
        return records;
    }
    QHash<QString, QString> pool;
    while (query.next()) {
        records.push_back(localRowToRecord(query, pool));
    }
    Search::foldRecordBatch(records, &pool);
    return records;
}

QVector<Search::SearchRecord> Database::allMpdTracksForSearch() const
{
    MUZAITEN_ASSERT_NOT_GUI("Database::allMpdTracksForSearch");
    QVector<Search::SearchRecord> records;
    SqlUtil::Query query(m_db);
    if (!query.exec(QString::fromLatin1(kMpdSearchSelect))) {
        return records;
    }
    QHash<QString, QString> pool;
    while (query.next()) {
        records.push_back(mpdRowToRecord(query, pool));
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

TrackSearchCursor::TrackSearchCursor(const QSqlDatabase &db, QString localSql, QString mpdSql)
    : m_query(db)
    , m_localSql(std::move(localSql))
    , m_mpdSql(std::move(mpdSql))
{
    m_query.setForwardOnly(true); // stream rows; don't buffer the whole result
}

void TrackSearchCursor::advancePhase()
{
    m_query.finish();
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
            if (!m_query.exec(sql)) {
                m_error = m_query.lastError().text();
                m_phase = Phase::Done;
                break;
            }
            m_execed = true;
        }
        if (m_query.next()) {
            out.push_back(m_phase == Phase::Local
                              ? localRowToRecord(m_query, m_pool)
                              : mpdRowToRecord(m_query, m_pool));
        } else {
            if (m_query.lastError().isValid()) {
                m_error = m_query.lastError().text();
                m_phase = Phase::Done;
                break;
            }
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
    SqlUtil::Query query(m_db);
    QString sql = QStringLiteral(
        "SELECT uri, title, artist_name, album_artist_name, album_title, "
        "track_number, disc_number, duration_ms, date "
        "FROM visible_mpd_tracks "
        "WHERE album_artist_name = ?");
    if (!filters.isEmpty()) {
        sql += QStringLiteral(" AND album_title IN (%1)").arg(SqlUtil::sqlPlaceholders(filters.size()));
    }
    sql += QStringLiteral(" ORDER BY lower(album_title), disc_number, track_number, lower(title)");
    query.prepare(sql);
    query.addBindValue(albumArtist);
    for (const QString &filter : filters) {
        query.addBindValue(filter);
    }
    query.exec();
    while (query.next()) {
        Track track;
        const QString uri = query.value(0).toString();
        if (QDir::isAbsolutePath(uri)) {
            track.path = QDir::cleanPath(uri);
        } else {
            const QString cleanMusicDir = QDir::cleanPath(musicDirectory);
            const QString resolved = QDir::cleanPath(QDir(cleanMusicDir).filePath(uri));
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
        track.parentDir = QFileInfo(track.path).absolutePath();
        track.filename = QFileInfo(track.path).fileName();
        track.title = query.value(1).toString();
        track.artistName = query.value(2).toString();
        track.albumArtistName = query.value(3).toString();
        track.albumTitle = query.value(4).toString();
        track.trackNumber = query.value(5).toInt();
        track.discNumber = query.value(6).toInt();
        track.durationMs = query.value(7).toLongLong();
        track.date = query.value(8).toString();
        track.rating0To100 = Rating::unset;
        track.effectiveRating0To100 = Rating::unset;
        track.mpdCatalogue = true;
        tracks.push_back(track);
    }
    return tracks;
}
