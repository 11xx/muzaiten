#include "domain/CoreStore.h"

#include "domain/CatalogueChanges.h"
#include "domain/HistoryStore.h"
#include "domain/CorePlaylists.h"
#include "domain/LegacyConstants.h"

#include "app/StoreGeneration.h"
#include "app/StorePathChecks.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "domain/CatalogueObservationInterface.h"
#include "domain/CoreSchema.h"
#include "domain/CheckpointGenreSettings.h"
#include "domain/HistoryRecords.h"
#include "domain/FilePlacementsSql.h"
#include "domain/FileCapturesSql.h"
#include "domain/binding/BindingWriter.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalBindingRestore.h"
#include "domain/binding/LocalFileBinding.h"
#include "domain/RatingIntentsSql.h"
#include "domain/RatingPublicationProof.h"
#include "domain/PairProtocol.h"
#include "domain/PortableImport.h"
#include "domain/PublicListingIdentity.h"
#include "domain/PairSchema.h"
#include "domain/GenerationLease.h"
#include "domain/DomainCommands.h"
#include "domain/CoreViewsInternal.h"
#include "domain/SourceIndexWriter.h"
#include "projections/MappedProjection.h"
#include "domain/binding/RecordingBinding.h"
#include "musicdata/CodecError.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "mpd/MpdCatalogueSql.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "scanner/DirectoryExclusion.h"
#include "scanner/FileTagObservation.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <limits>
#include <map>
#include <memory_resource>
#include <mutex>
#include <numeric>
#include <set>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace detail {

bool StatementCache::reusable(std::string_view sql)
{
    using namespace std::string_view_literals;
    const auto start = sql.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos) return false;
    sql.remove_prefix(start);
    return std::ranges::any_of(std::array{"SELECT"sv, "INSERT"sv, "UPDATE"sv, "DELETE"sv, "WITH"sv, "REPLACE"sv},
        [&](std::string_view verb) { return sql.starts_with(verb); });
}

sqlite3_stmt *StatementCache::take(std::string_view sql)
{
    const std::scoped_lock lock(m_mutex);
    const auto found = m_bySql.find(sql);
    if (found == m_bySql.end()) return nullptr;
    auto *statement = *found->second;
    m_idle.erase(found->second);
    m_bySql.erase(found);
    return statement;
}

void StatementCache::give(sqlite3_stmt *statement)
{
    sqlite3_stmt *surplus = statement;
    if (sqlite3_reset(statement) == SQLITE_OK && sqlite3_clear_bindings(statement) == SQLITE_OK) {
        const std::scoped_lock lock(m_mutex);
        if (!m_closed) {
            surplus = nullptr;
            m_idle.push_front(statement);
            m_bySql.emplace(sqlite3_sql(statement), m_idle.begin());
            if (m_idle.size() > maxIdle) {
                const auto oldest = std::prev(m_idle.end());
                surplus = *oldest;
                auto [entry, last] = m_bySql.equal_range(sqlite3_sql(surplus));
                while (entry != last && entry->second != oldest) ++entry;
                m_bySql.erase(entry);
                m_idle.erase(oldest);
            }
        }
    }
    sqlite3_finalize(surplus);
}

void StatementCache::clear()
{
    Idle idle;
    {
        const std::scoped_lock lock(m_mutex);
        m_bySql.clear();
        idle.swap(m_idle);
    }
    for (auto *statement : idle) sqlite3_finalize(statement);
}

void StatementCache::close()
{
    {
        const std::scoped_lock lock(m_mutex);
        m_closed = true;
    }
    clear();
}

Database::Database(const std::filesystem::path &file, DatabaseAccess access,
    std::optional<CacheProfile> profile)
{
    const bool writable = access == DatabaseAccess::Write;
    sqlite3 *connection = nullptr;
    int flags = writable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
    if (file.empty() && writable) flags |= SQLITE_OPEN_CREATE;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    std::string name = file.native();
    if (access == DatabaseAccess::ReadOnlyWal || access == DatabaseAccess::Immutable) {
        // URI paths need escaping independently of the host path encoding.
        const auto encoded = native::percentEncodePath(file.native());
        name = "file:" + encoded
            + (access == DatabaseAccess::Immutable ? "?immutable=1" : "?readonly_shm=1");
        flags |= SQLITE_OPEN_URI;
    }
    const int status = sqlite3_open_v2(name.c_str(), &connection, flags, nullptr);
    handle.reset(connection);
    check(status);
    check(sqlite3_busy_timeout(get(), 1500));
    // Plans do not depend on bound values. Otherwise binding a value that the
    // planner looked at, such as a LIMIT, makes the next step compile again.
    check(sqlite3_db_config(get(), SQLITE_DBCONFIG_ENABLE_QPSG, 1, nullptr));
    const auto effective = profile.value_or(writable ? CacheProfile::WritableOwner : CacheProfile::TransientReader);
    const char *cachePragma = "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA cache_size=-2048";
    const char *mmapPragma = "PRAGMA mmap_size=0";
    switch (effective) {
    case CacheProfile::WritableOwner:
        cachePragma = "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA cache_size=-4096";
        mmapPragma = "PRAGMA mmap_size=67108864";
        break;
    case CacheProfile::WritableNoMmap:
        cachePragma = "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA cache_size=-2048";
        mmapPragma = "PRAGMA mmap_size=0";
        break;
    case CacheProfile::ReusableReader:
        cachePragma = "PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON; PRAGMA cache_size=-8192";
        mmapPragma = "PRAGMA mmap_size=33554432";
        break;
    case CacheProfile::TransientReader:
        break;
    }
    exec(cachePragma);
    if constexpr (sizeof(void *) >= 8) {
        if (!file.empty()) exec(mmapPragma);
    }
}

namespace {
std::mutex &verifiedSchemaMutex()
{
    static std::mutex mutex;
    return mutex;
}

std::vector<VerifiedSchemaKey> &verifiedSchemaCache()
{
    static std::vector<VerifiedSchemaKey> entries;
    return entries;
}
}

bool isSchemaVerifiedCached(const VerifiedSchemaKey &key)
{
    std::scoped_lock lock(verifiedSchemaMutex());
    const auto &entries = verifiedSchemaCache();
    return std::find(entries.begin(), entries.end(), key) != entries.end();
}

void markSchemaVerified(VerifiedSchemaKey key)
{
    std::scoped_lock lock(verifiedSchemaMutex());
    auto &entries = verifiedSchemaCache();
    if (std::find(entries.begin(), entries.end(), key) != entries.end()) return;
    constexpr std::size_t kMaxCachedSchemas = 32;
    if (entries.size() >= kMaxCachedSchemas) entries.erase(entries.begin());
    entries.push_back(std::move(key));
}

void Database::check(int status) const
{
    if (status == SQLITE_OK) return;
    const int extended = get() ? sqlite3_extended_errcode(get()) : status;
    const int result = (extended & 0xff) == status ? extended : status;
    if ((status & 0xff) == SQLITE_FULL) fail(CoreErrorCode::ResourceRefused, "Domain store disk limit exceeded", result);
    if (status == SQLITE_INTERRUPT) fail(CoreErrorCode::Cancelled, "Core read was cancelled", result);
    if ((status & 0xff) == SQLITE_BUSY || (status & 0xff) == SQLITE_LOCKED)
        fail(CoreErrorCode::Busy, "Domain store is busy", result);
    if (status == SQLITE_NOTADB) fail(CoreErrorCode::WrongApplication, "File is not a domain database", result);
    fail(CoreErrorCode::Storage, get() ? sqlite3_errmsg(get()) : sqlite3_errstr(status), result);
}

void upsertChromaprintIndex(const Database &db, RowId fileRid, RowId evidenceRid,
    std::uint32_t algorithm, std::uint64_t durationMs, musicdata::ByteView fingerprint)
{
    if (durationMs == 0 || fingerprint.size() < 4 || fingerprint.size() % 4 != 0) return;
    if (!Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_chromaprint_index'").next()) return;
    const std::size_t frameCount = fingerprint.size() / 4;
    write(db, R"(INSERT INTO ops_chromaprint_index(file_rid,evidence_rid,algorithm,duration_ms,frames,fingerprint)
        VALUES(?1,?2,?3,?4,?5,?6)
        ON CONFLICT(file_rid) DO UPDATE SET evidence_rid=excluded.evidence_rid, algorithm=excluded.algorithm,
            duration_ms=excluded.duration_ms, frames=excluded.frames, fingerprint=excluded.fingerprint)",
        fileRid, evidenceRid, static_cast<RowId>(algorithm), static_cast<RowId>(durationMs),
        static_cast<RowId>(frameCount), fingerprint);
    write(db, "DELETE FROM ops_chromaprint_band WHERE file_rid=?1", fileRid);
    const std::size_t stride = std::max<std::size_t>(1, frameCount / 256);
    Query insertBand(db, "INSERT OR IGNORE INTO ops_chromaprint_band(band,hash,file_rid) VALUES(?1,?2,?3)");
    for (std::size_t idx = 0; idx < frameCount; idx += stride) {
        const auto *p = fingerprint.data() + idx * 4;
        const std::uint32_t frame = static_cast<std::uint32_t>(p[0])
            | (static_cast<std::uint32_t>(p[1]) << 8)
            | (static_cast<std::uint32_t>(p[2]) << 16)
            | (static_cast<std::uint32_t>(p[3]) << 24);
        const std::array<std::uint32_t, 4> bands{
            frame & 0xFFFFu,
            (frame >> 16) & 0xFFFFu,
            ((frame & 0x00FFu) << 8) | ((frame >> 24) & 0x00FFu),
            (frame >> 8) & 0xFFFFu,
        };
        for (int b = 0; b < 4; ++b) {
            insertBand.bindInteger(1, b);
            insertBand.bindInteger(2, static_cast<RowId>(bands[static_cast<std::size_t>(b)]));
            insertBand.bindInteger(3, fileRid);
            insertBand.next();
            insertBand.reset();
        }
    }
}

namespace {
std::string joinUnitSeparated(const std::vector<std::string> &items)
{
    if (items.empty()) return {};
    std::string out;
    bool first = true;
    for (const std::string &item : items) {
        if (item.empty()) continue;
        if (!first) out.push_back('\x1f');
        first = false;
        out.append(item);
    }
    return out;
}
} // namespace

std::string inodeDigest(std::string_view inode)
{
    return "inode:" + std::string(inode);
}

SourceProof sourceProof(const std::optional<std::string> &whole, const std::optional<binding::ContentMatch> &audio)
{
    return {whole, audio ? std::optional(std::string(binding::audioBasisName(audio->basis)) + ':' + audio->sha256)
                         : std::nullopt};
}

SourceProof currentSourceProof(const Database &db, RowId file)
{
    SourceProof proof;
    Query whole(db, R"(SELECT w.whole,w.file_inode FROM ops_file_capture c
        JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version WHERE c.file_rid=?1)", file);
    if (!whole.next()) return proof;
    if (!whole.null(0)) proof.whole = std::string(whole.text(0));
    if (!whole.null(1)) proof.inode = inodeDigest(whole.text(1));
    if (!Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_binding_audio_proof'").next())
        return proof;
    Query audio(db, R"(SELECT p.audio_basis||':'||p.audio_digest FROM ops_file_capture c
        JOIN ops_binding_audio_proof p ON p.file_rid=c.file_rid AND p.version=c.version WHERE c.file_rid=?1)", file);
    if (audio.next()) proof.audio = std::string(audio.text(0));
    return proof;
}

void upsertFileSummary(const Database &db, RowId fileRid, RowId version, std::string_view nativePath,
    std::int64_t durationMs, musicdata::ByteView archive, std::int64_t archiveSize)
{
    if (archive.empty() || archiveSize <= 0) return;
    if (!Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_file_summary'").next()) return;
    constexpr std::int64_t maxCaptureBytes = 256 * 1024;
    const auto decoded = MetadataBlob::decodeChecked(archive, archiveSize, maxCaptureBytes);
    if (!decoded) return;
    const auto slash = nativePath.rfind('/');
    const auto base = slash == std::string_view::npos ? nativePath : nativePath.substr(slash + 1);
    const auto summary = MetadataBlob::summarizeCaptured(*decoded, base);
    const auto utf8 = [](const std::string &value) -> const std::string & { return value; };
    Query stmt(db, R"(INSERT INTO ops_file_summary(
            file_rid,version,title,artist_name,album_artist_name,album_title,
            title_sort,artist_sort,album_artist_sort,album_sort,
            date,original_date,track_number,disc_number,duration_ms,
            sample_rate_hz,bitrate_kbps,channels,bit_depth,codec,file_rating,
            genres,media_tags,mb_recording_id,mb_release_group_id)
        VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25)
        ON CONFLICT(file_rid) DO UPDATE SET
            version=excluded.version,title=excluded.title,artist_name=excluded.artist_name,
            album_artist_name=excluded.album_artist_name,album_title=excluded.album_title,
            title_sort=excluded.title_sort,artist_sort=excluded.artist_sort,
            album_artist_sort=excluded.album_artist_sort,album_sort=excluded.album_sort,
            date=excluded.date,original_date=excluded.original_date,
            track_number=excluded.track_number,disc_number=excluded.disc_number,
            duration_ms=excluded.duration_ms,sample_rate_hz=excluded.sample_rate_hz,
            bitrate_kbps=excluded.bitrate_kbps,channels=excluded.channels,
            bit_depth=excluded.bit_depth,codec=excluded.codec,file_rating=excluded.file_rating,
            genres=excluded.genres,media_tags=excluded.media_tags,
            mb_recording_id=excluded.mb_recording_id,mb_release_group_id=excluded.mb_release_group_id)",
        fileRid, version, utf8(summary.title), utf8(summary.artistName), utf8(summary.albumArtistName),
        utf8(summary.albumTitle), utf8(summary.titleSort), utf8(summary.artistSort),
        utf8(summary.albumArtistSort), utf8(summary.albumSort), utf8(summary.date), utf8(summary.originalDate),
        static_cast<RowId>(summary.trackNumber), static_cast<RowId>(summary.discNumber),
        static_cast<RowId>(durationMs), static_cast<RowId>(summary.sampleRateHz),
        static_cast<RowId>(summary.bitrateKbps), static_cast<RowId>(summary.channels),
        static_cast<RowId>(summary.bitDepth), utf8(summary.codec), static_cast<RowId>(summary.rating0To100),
        joinUnitSeparated(summary.foldedGenres), joinUnitSeparated(summary.mediaTags),
        utf8(summary.mbRecordingId), utf8(summary.mbReleaseGroupId));
    stmt.next();
}

namespace {
const std::vector<std::string_view> &expectedCoreSchemaDefinitions(RowId version)
{
    static std::mutex cacheMutex;
    static std::map<RowId, std::vector<std::string_view>> cache;
    std::scoped_lock lock(cacheMutex);
    if (const auto it = cache.find(version); it != cache.end()) return it->second;
    std::vector<std::string_view> definitions(std::begin(catalogueSchema), std::end(catalogueSchema));
    const auto appendRange = [&](const auto &range) {
        definitions.insert(definitions.end(), std::begin(range), std::end(range));
    };
    if (version >= assertionSchemaVersion) appendRange(assertionSchema);
    if (version >= viewSchemaVersion) appendRange(viewSchema);
    if (version >= commandSchemaVersion) appendRange(commandSchema);
    if (version >= pairSchemaVersion) appendRange(corePairSchema);
    if (version >= observationSchemaVersion && version < observationCoordinateSchemaVersion)
        appendRange(observationSchema);
    if (version >= observationCoordinateSchemaVersion)
        appendRange(observationCoordinateSchema);
    if (version >= sourceSchemaVersion) definitions.push_back(sourceSchema);
    if (version >= placementSchemaVersion) appendRange(filePlacementSchema);
    if (version >= captureSchemaVersion) appendRange(fileCaptureSchema);
    if (version >= scannerSourceSchemaVersion) appendRange(scannerSourceSchema);
    if (version >= bindingSchemaVersion) appendRange(bindingSchema);
    if (version >= ratingIntentSchemaVersion) appendRange(ratingIntentSchema);
    if (version >= catalogueRevisionSchemaVersion) definitions.push_back(catalogueRevisionSchema);
    if (version >= playlistSchemaVersion) appendRange(playlistSchema);
    if (version >= queueSchemaVersion) appendRange(queueSchema);
    if (version >= mpdSchemaVersion) appendRange(MpdCatalogue::Sql::schema);
    if (version >= portableSchemaVersion) appendRange(portableSchema);
    if (version >= portableProvenanceSchemaVersion) appendRange(portableProvenanceSchema);
    if (version >= restoreProposalSchemaVersion) definitions.push_back(restoreProposalSchema);
    if (version >= genreSettingsSchemaVersion) definitions.push_back(genreSettingsSchema);
    if (version >= privateDerivedIndexSchemaVersion) definitions.push_back(queueHintSchema);
    if (version >= pairEventIndexSchemaVersion) definitions.push_back(pairEventStateIndexSchema);
    if (version >= fileLocatorIndexSchemaVersion) appendRange(fileLocatorIndexSchema);
    if (version >= adHocFileSchemaVersion) appendRange(adHocFileSchema);
    if (version >= exactContentIdentitySchemaVersion) appendRange(exactContentIdentitySchema);
    if (version >= adHocContentProofSchemaVersion) appendRange(adHocContentProofSchema);
    if (version >= chromaprintMatchSchemaVersion) appendRange(chromaprintMatchSchema);
    if (version == fileSummarySchemaVersion) definitions.push_back(fileSummarySchema);
    else if (version >= fileSummaryRadioSchemaVersion) definitions.push_back(fileSummaryRadioSchema);
    if (version >= fileSummaryPendingSchemaVersion) appendRange(fileSummaryPendingSchema);
    if (version >= artworkIndexSchemaVersion) appendRange(artworkIndexSchema);
    if (version >= observationRetirementSchemaVersion) appendRange(observationRetirementSchema);
    if (version >= movedSourceSchemaVersion) appendRange(movedSourceSchema);
    std::sort(definitions.begin(), definitions.end());
    definitions.erase(std::unique(definitions.begin(), definitions.end()), definitions.end());
    return cache.emplace(version, std::move(definitions)).first->second;
}
}

void verifyCoreSchemaObjects(const Database &db, RowId version)
{
    const auto &expected = expectedCoreSchemaDefinitions(version);
    std::vector<std::uint8_t> seen(expected.size(), 0);
    std::size_t remaining = expected.size();
    Query objects(db, R"(SELECT sql FROM sqlite_master WHERE sql IS NOT NULL
        AND NOT (type='table' AND name GLOB 'sqlite_stat[1-4]'))");
    while (objects.next()) {
        const auto sql = objects.text(0);
        const auto it = std::lower_bound(expected.begin(), expected.end(), sql);
        if (it == expected.end() || *it != sql)
            fail(CoreErrorCode::UnknownSchema, "Unexpected Core schema object");
        const auto index = static_cast<std::size_t>(it - expected.begin());
        if (seen[index])
            fail(CoreErrorCode::UnknownSchema, "Unexpected Core schema object");
        seen[index] = 1;
        --remaining;
    }
    if (remaining != 0) fail(CoreErrorCode::UnknownSchema, "Incomplete Core schema");
}

CoreInstallation readInstallation(const Database &db)
{
    Query row(db, "SELECT local_generation,listener_id,writer_origin,frontier FROM core_meta WHERE singleton=1");
    if (!row.next() || row.integer(3) < 0)
        fail(CoreErrorCode::UnknownSchema, "Incomplete Core installation");
    return {std::string(row.text(0)), std::string(row.text(1)), std::string(row.text(2)),
        static_cast<std::uint64_t>(row.integer(3))};
}

namespace fs = std::filesystem;

void createPrivateDirectories(const fs::path &path)
{
    if (::mkdir(path.c_str(), 0700) == 0 || errno == EEXIST) return;
    if (errno == ENOENT) {
        createPrivateDirectories(path.parent_path());
        if (::mkdir(path.c_str(), 0700) == 0 || errno == EEXIST) return;
    }
    fail(CoreErrorCode::Storage, "Cannot create domain store directories");
}


static std::optional<struct stat> checkedPrivateFile(const fs::path &file)
{
    try {
        return StorePaths::privateFile(file);
    } catch (const StorePaths::Refusal &error) {
        fail(CoreErrorCode::UnsafePath, error.what());
    }
}

bool privateFileExists(const fs::path &file)
{
    return checkedPrivateFile(file).has_value();
}

bool databaseFootprint(const fs::path &file)
{
    for (const auto *suffix : {"", "-journal", "-wal", "-shm", ".lock"})
        if (privateFileExists(file.native() + suffix)) return true;
    return false;
}

std::optional<DiskHeader> readDiskHeader(const fs::path &file)
{
    const auto info = checkedPrivateFile(file);
    if (!info) return std::nullopt;
    if (info->st_size == 0) return DiskHeader{0, 0, true};

    // Use SQLite's VFS for the physical header read so descriptor closure
    // respects SQLite's process-wide POSIX locks on an already open inode.
    auto *vfs = sqlite3_vfs_find(nullptr);
    if (!vfs) fail(CoreErrorCode::Storage, "SQLite VFS unavailable");
    auto name = file.native();
    name.append(3, '\0');
    const auto dispose = [](sqlite3_file *raw) {
        if (raw->pMethods) raw->pMethods->xClose(raw);
        sqlite3_free(raw);
    };
    std::unique_ptr<sqlite3_file, decltype(dispose)> raw(
        static_cast<sqlite3_file *>(sqlite3_malloc(vfs->szOsFile)), dispose);
    if (!raw) fail(CoreErrorCode::Storage, "Cannot allocate domain store file handle");
    raw->pMethods = nullptr;
    int flags = SQLITE_OPEN_MAIN_DB | SQLITE_OPEN_READONLY;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    const int opened = vfs->xOpen(vfs, name.c_str(), raw.get(), flags, nullptr);
    if (opened != SQLITE_OK) fail(CoreErrorCode::Storage, "Cannot open the domain store file header", opened);
    std::array<unsigned char, 100> header{};
    const auto read = raw->pMethods->xRead(raw.get(), header.data(), static_cast<int>(header.size()), 0);
    if (read != SQLITE_OK && read != SQLITE_IOERR_SHORT_READ)
        fail(CoreErrorCode::Storage, "Cannot read the domain store file header", read);
    // Reject a foreign file before SQLite can recover its journal or open WAL sidecars.
    constexpr std::string_view magic("SQLite format 3\0", 16);
    if (read != SQLITE_OK || !std::ranges::equal(magic, std::span(header).first(16)))
        fail(CoreErrorCode::WrongApplication, "File is not a domain database");
    const auto word = [&](std::size_t offset) {
        std::uint32_t value = 0;
        for (const auto byte : std::span(header).subspan(offset, 4)) value = (value << 8) | byte;
        return value;
    };
    return DiskHeader{word(68), word(60)};
}

std::uint64_t walFileBytes(const fs::path &file)
{
    struct stat info{};
    if (::stat(file.c_str(), &info) == 0) return static_cast<std::uint64_t>(info.st_size);
    if (errno == ENOENT) return 0;
    fail(CoreErrorCode::Storage, "Cannot measure checkpoint WAL");
}

void seedDatabase(const fs::path &file, bool exclusive)
{
    const int fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) {
        ::close(fd);
    } else if (errno != EEXIST || exclusive) {
        fail(CoreErrorCode::Storage, "Cannot create domain store file");
    }
}

RowId pragma(const Database &db, const char *sql)
{
    Query row(db, sql);
    if (!row.next()) fail(CoreErrorCode::Storage, "Domain store header unavailable");
    return row.integer(0);
}

void Database::configureWal(bool persistent) const
{
    exec("PRAGMA synchronous=FULL");
    if (persistent) {
        int setting = 1;
        check(sqlite3_file_control(get(), "main", SQLITE_FCNTL_PERSIST_WAL, &setting));
        // Keep the sidecars available to readers, but discard checkpointed
        // frames when the last writer closes cleanly.
        exec("PRAGMA journal_size_limit=0");
    }
    const bool wal = [&] {
        Query setting(*this, "PRAGMA journal_mode");
        return setting.next() && setting.text(0) == "wal";
    }();
    if (!wal) {
        Query journal(*this, "PRAGMA journal_mode=WAL");
        if (!journal.next() || journal.text(0) != "wal")
            fail(CoreErrorCode::Busy, "Cannot establish domain store WAL mode");
    }
}
}

namespace {
namespace fs = std::filesystem;
using namespace detail;
using musicdata::TypeId;

enum class FileState {
    Missing = -1, Empty = 0, Catalogue = catalogueSchemaVersion,
    Assertions = assertionSchemaVersion, Views = viewSchemaVersion,
    Commands = commandSchemaVersion, Pair = pairSchemaVersion, Observation = observationSchemaVersion,
    Sources = sourceSchemaVersion, FilePlacement = placementSchemaVersion, FileCapture = captureSchemaVersion,
    ScannerSource = scannerSourceSchemaVersion, FileBinding = bindingSchemaVersion, RatingIntent = ratingIntentSchemaVersion,
    CatalogueRevision = catalogueRevisionSchemaVersion, Playlist = playlistSchemaVersion, Queue = queueSchemaVersion,
    Mpd = mpdSchemaVersion, Portable = portableSchemaVersion, PortableProvenance = portableProvenanceSchemaVersion,
    RestoreProposal = restoreProposalSchemaVersion, GenreSettings = genreSettingsSchemaVersion,
    PrivateDerivedIndex = privateDerivedIndexSchemaVersion, PairEventIndex = pairEventIndexSchemaVersion,
    FileLocatorIndex = fileLocatorIndexSchemaVersion, AdHocFile = adHocFileSchemaVersion,
    ExactContentIdentity = exactContentIdentitySchemaVersion,
    AdHocContentProof = adHocContentProofSchemaVersion,
    ChromaprintMatch = chromaprintMatchSchemaVersion,
    FileSummary = fileSummarySchemaVersion,
    FileSummaryRadio = fileSummaryRadioSchemaVersion,
    ObservationCoordinate = observationCoordinateSchemaVersion,
    FileSummaryPending = fileSummaryPendingSchemaVersion,
    Draft5Header = draft5HeaderSchemaVersion,
    ArtworkIndex = artworkIndexSchemaVersion,
    ObservationRetirement = observationRetirementSchemaVersion,
    MovedSource = movedSourceSchemaVersion
};

FileState diskFile(const fs::path &file)
{
    const auto header = readDiskHeader(file);
    if (!header) return FileState::Missing;
    if (header->empty) return FileState::Empty;
    if (header->application != applicationId)
        fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
    // Page one in the WAL may hold a later schema than this checkpoint.
    switch (header->version) {
    case catalogueSchemaVersion: return FileState::Catalogue;
    case assertionSchemaVersion: return FileState::Assertions;
    case viewSchemaVersion: return FileState::Views;
    case commandSchemaVersion: return FileState::Commands;
    case pairSchemaVersion: return FileState::Pair;
    case observationSchemaVersion: return FileState::Observation;
    case sourceSchemaVersion: return FileState::Sources;
    case placementSchemaVersion: return FileState::FilePlacement;
    case captureSchemaVersion: return FileState::FileCapture;
    case scannerSourceSchemaVersion: return FileState::ScannerSource;
    case bindingSchemaVersion: return FileState::FileBinding;
    case ratingIntentSchemaVersion: return FileState::RatingIntent;
    case catalogueRevisionSchemaVersion: return FileState::CatalogueRevision;
    case playlistSchemaVersion: return FileState::Playlist;
    case queueSchemaVersion: return FileState::Queue;
    case mpdSchemaVersion: return FileState::Mpd;
    case portableSchemaVersion: return FileState::Portable;
    case portableProvenanceSchemaVersion: return FileState::PortableProvenance;
    case restoreProposalSchemaVersion: return FileState::RestoreProposal;
    case genreSettingsSchemaVersion: return FileState::GenreSettings;
    case privateDerivedIndexSchemaVersion: return FileState::PrivateDerivedIndex;
    case pairEventIndexSchemaVersion: return FileState::PairEventIndex;
    case fileLocatorIndexSchemaVersion: return FileState::FileLocatorIndex;
    case adHocFileSchemaVersion: return FileState::AdHocFile;
    case exactContentIdentitySchemaVersion: return FileState::ExactContentIdentity;
    case adHocContentProofSchemaVersion: return FileState::AdHocContentProof;
    case chromaprintMatchSchemaVersion: return FileState::ChromaprintMatch;
    case fileSummarySchemaVersion: return FileState::FileSummary;
    case fileSummaryRadioSchemaVersion: return FileState::FileSummaryRadio;
    case observationCoordinateSchemaVersion: return FileState::ObservationCoordinate;
    case fileSummaryPendingSchemaVersion: return FileState::FileSummaryPending;
    case draft5HeaderSchemaVersion: return FileState::Draft5Header;
    case artworkIndexSchemaVersion: return FileState::ArtworkIndex;
    case observationRetirementSchemaVersion: return FileState::ObservationRetirement;
    case movedSourceSchemaVersion: return FileState::MovedSource;
    default: fail(CoreErrorCode::UnknownSchema, "Unsupported Core schema");
    }
}

struct VerifiedInstallation {
    int version;
    CoreInstallation metadata;
};

VerifiedInstallation verifyInstallation(const Database &db, const GenerationId &generation,
    const std::optional<struct stat> &fileInfo = std::nullopt, bool allowSchemaCache = false)
{
    if (pragma(db, "PRAGMA application_id") != applicationId)
        fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
    const auto version = pragma(db, "PRAGMA user_version");
    if (version < catalogueSchemaVersion || version > schemaVersion)
        fail(CoreErrorCode::UnknownSchema, "Unsupported Core schema");
    std::optional<VerifiedSchemaKey> cacheKey;
    if (fileInfo) {
        cacheKey = VerifiedSchemaKey{
            fileInfo->st_dev,
            fileInfo->st_ino,
            applicationId,
            version,
            pragma(db, "PRAGMA schema_version"),
            generation.text(),
        };
    }
    const bool cached = allowSchemaCache && cacheKey && isSchemaVerifiedCached(*cacheKey);
    if (!cached) verifyCoreSchemaObjects(db, version);
    auto meta = readInstallation(db);
    const auto validLocalId = [](std::string_view value, std::string_view prefix, bool minted) {
        try {
            const auto id = TypeId::parse(value);
            return id.prefix == prefix && id.format() == value && (!minted || (id.uuid[6] >> 4 == 7 && id.uuid[8] >> 6 == 2));
        } catch (const musicdata::CodecError &) {
            return false;
        }
    };
    if (meta.localGeneration != generation.text()
        || !validLocalId(meta.listener, "listener", version < restoreProposalSchemaVersion)
        || !validLocalId(meta.writerOrigin, "origin", true)) {
        fail(CoreErrorCode::UnknownSchema, "Invalid Core installation identity");
    }
    Query basis(db, R"(SELECT 1 FROM identity i JOIN principal_trust t ON t.origin_rid=i.rid
        WHERE i.public_id=?1 AND t.basis='own-origin')", meta.writerOrigin);
    if (!basis.next()) fail(CoreErrorCode::UnknownSchema, "Missing local writer basis");
    if (cacheKey && !cached) markSchemaVerified(std::move(*cacheKey));
    return {static_cast<int>(version), std::move(meta)};
}

void installAssertions(const Database &db)
{
    for (const auto *definition : assertionSchema) db.exec(definition);
}

void installCatalogueRevision(const Database &db)
{
    db.exec(catalogueRevisionSchema);
    db.exec("INSERT INTO ops_catalogue_revision(singleton) VALUES(1)");
}

void upgrade(const Database &db, const GenerationId &generation, const std::function<bool()> &cancelled)
{
    Transaction tx(db);
    const auto version = verifyInstallation(db, generation).version;
    bool sourceInputsMigrated = false;
    if (version == catalogueSchemaVersion) installAssertions(db);
    if (version < viewSchemaVersion) installViewIndexes(db);
    if (version < commandSchemaVersion)
        for (const auto *definition : commandSchema) db.exec(definition);
    if (version < pairSchemaVersion)
        for (const auto *definition : corePairSchema) db.exec(definition);
    if (version < catalogueRevisionSchemaVersion) installCatalogueRevision(db);
    if (version < observationSchemaVersion)
        for (const auto *definition : observationCoordinateSchema) db.exec(definition);
    if (version < sourceSchemaVersion) {
        db.exec(sourceSchema);
        SourceIndexWriter::backfill(db, cancelled);
    }
    if (version < placementSchemaVersion)
        for (const auto *definition : filePlacementSchema) db.exec(definition);
    if (version < captureSchemaVersion)
        for (const auto *definition : fileCaptureSchema) db.exec(definition);
    if (version < scannerSourceSchemaVersion) {
        for (const auto *definition : scannerSourceSchema) db.exec(definition);
        // Schema 9 stored one result bit for loss, interruption and partial
        // scans. Require a complete scan before offering an uncertain root.
        if (version == captureSchemaVersion) {
            db.exec("INSERT INTO ops_file_root_unavailable SELECT root FROM ops_file_scan_result WHERE succeeded=0");
            sourceInputsMigrated |= sqlite3_changes(db.get()) != 0;
            SourceIndexWriter::backfill(db, cancelled, true);
        }
    }
    if (version < bindingSchemaVersion) {
        for (const auto *definition : bindingSchema) db.exec(definition);
        setBindingInstallation(db);
        backfillBindings(db, cancelled);
        db.exec(R"(INSERT INTO ops_binding_failed SELECT f.file_rid,p.root FROM ops_file_failure f
            JOIN ops_file_placement p ON p.file_rid=f.file_rid)");
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
    }
    if (version < ratingIntentSchemaVersion)
        for (const auto *definition : ratingIntentSchema) db.exec(definition);
    if (version < playlistSchemaVersion)
        for (const auto *definition : playlistSchema) db.exec(definition);
    if (version < queueSchemaVersion)
        for (const auto *definition : queueSchema) db.exec(definition);
    if (version < mpdSchemaVersion) {
        for (const auto *definition : MpdCatalogue::Sql::schema) db.exec(definition);
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
    }
    if (version < portableSchemaVersion)
        for (const auto *definition : portableSchema) db.exec(definition);
    if (version < portableProvenanceSchemaVersion) {
        for (const auto *definition : portableProvenanceSchema) db.exec(definition);
        Query listings(db, R"(SELECT e.rid,r.body FROM entity e JOIN record r USING(rid) WHERE e.kind='listing')");
        while (listings.next()) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            indexPortableListingKey(db, listings.integer(0), musicdata::decodeRecord(listings.bytes(1)));
        }
        if (version == portableSchemaVersion) recoverLegacyPortableExtensions(db, cancelled);
    }
    if (version < restoreProposalSchemaVersion) {
        db.exec(restoreProposalSchema);
        db.exec(R"(INSERT INTO ops_portable_proposal_carrier
            SELECT p.playlist_rid,p.digest,i.carrier FROM ops_portable_proposal p
            JOIN ops_portable_import i USING(digest))");
    }
    if (version < genreSettingsSchemaVersion) db.exec(genreSettingsSchema);
    if (version < privateDerivedIndexSchemaVersion) {
        db.exec(queueHintSchema);
        Query unindexed(db, R"(SELECT l.rid,r.body FROM link l JOIN record r USING(rid)
            WHERE l.private_derived=1 AND l.private_rid IS NULL)");
        while (unindexed.next()) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            const auto body = musicdata::decodeRecord(unindexed.bytes(1));
            const auto privateId = musicdata::textMember(body, "private_derived");
            if (privateId.empty()) continue;
            write(db, "INSERT OR IGNORE INTO identity(public_id,required_kind) VALUES(?1,?2)",
                privateId, musicdata::prefix(privateId));
            const auto privateRid = identityRow(db, privateId);
            if (!privateRid) fail(CoreErrorCode::Storage, "Missing retained private-derived identity");
            write(db, "UPDATE link SET private_rid=?1 WHERE rid=?2", *privateRid, unindexed.integer(0));
        }
    }
    if (version < pairEventIndexSchemaVersion) db.exec(pairEventStateIndexSchema);
    if (version < fileLocatorIndexSchemaVersion) {
        for (const auto *definition : fileLocatorIndexSchema) db.exec(definition);
        Query files(db, R"(SELECT e.rid,r.body FROM entity e JOIN record r USING(rid) WHERE e.kind='file')");
        while (files.next()) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            indexFileLocator(db, files.integer(0), musicdata::decodeRecord(files.bytes(1)));
        }
    }
    if (version < adHocFileSchemaVersion) {
        for (const auto *definition : adHocFileSchema) db.exec(definition);
    }
    if (version < exactContentIdentitySchemaVersion) {
        for (const auto *definition : exactContentIdentitySchema) db.exec(definition);
    }
    if (version < adHocContentProofSchemaVersion) {
        for (const auto *definition : adHocContentProofSchema) db.exec(definition);
    }
    if (version < chromaprintMatchSchemaVersion) {
        for (const auto *definition : chromaprintMatchSchema) db.exec(definition);
        Query existing(db, R"(SELECT e.subject_rid, e.rid, r.body
            FROM evidence e JOIN record r ON r.rid=e.rid
            WHERE e.kind='chromaprint/1' ORDER BY e.rid ASC)");
        while (existing.next()) {
            const auto body = musicdata::decodeRecord(existing.bytes(2), CatalogueBatch::maxRecordBytes);
            const auto *val = musicdata::member(body, "value");
            const auto *alg = musicdata::get<std::uint64_t>(musicdata::member(val, "algorithm"));
            const auto *dur = musicdata::get<std::uint64_t>(musicdata::member(val, "duration_ms"));
            const auto *fp = musicdata::get<musicdata::Bytes>(musicdata::member(val, "fingerprint"));
            if (alg && dur && fp && *dur > 0 && fp->size() >= 4 && fp->size() % 4 == 0) {
                upsertChromaprintIndex(db, existing.integer(0), existing.integer(1),
                    static_cast<std::uint32_t>(*alg), *dur, musicdata::ByteView(*fp));
            }
        }
    }
    if (version < fileSummarySchemaVersion) {
        db.exec(fileSummaryRadioSchema);
    } else if (version < fileSummaryRadioSchemaVersion) {
        db.exec("DROP TABLE ops_file_summary");
        db.exec(fileSummaryRadioSchema);
    }
    if (version < observationCoordinateSchemaVersion) {
        if (version >= observationSchemaVersion) {
            db.exec(observationCoordinateSchema[2]); // ops_observation_identity_v29
            db.exec(R"(INSERT INTO ops_observation_identity_v29(
                    extension,account,service,item,opaque_key,subject_kind,record_kind,public_id)
                SELECT extension,account,service,item,opaque_key,subject_kind,record_kind,public_id
                FROM ops_observation_identity)");
            sourceInputsMigrated |= sqlite3_changes(db.get()) != 0;
            db.exec("DROP TABLE ops_observation_identity");
            db.exec(observationCoordinateSchema[0]); // v30 ops_observation_identity
            db.exec(observationCoordinateSchema[1]); // ops_observation_by_id
            db.exec(observationCoordinateSchema[3]); // ops_observation_v29_coordinate
            db.exec(observationCoordinateSchema[4]); // ops_observation_v29_by_id
            db.exec(observationCoordinateSchema[5]); // ops_local_credit_artist
            db.exec(R"(INSERT INTO ops_observation_identity(
                    scope,extension,account,service,item,opaque_key,record_kind,public_id)
                SELECT 1,v.extension,v.account,v.service,v.item,v.opaque_key,v.record_kind,v.public_id
                FROM ops_observation_identity_v29 v
                WHERE v.extension<>'' AND v.account<>''
                  AND NOT EXISTS (
                      SELECT 1 FROM ops_observation_identity_v29 other
                      WHERE other.extension=v.extension AND other.account=v.account
                        AND other.service=v.service AND other.item=v.item
                        AND other.opaque_key=v.opaque_key AND other.record_kind=v.record_kind
                        AND other.subject_kind<>v.subject_kind
                  ))");
        }
        if (version >= portableProvenanceSchemaVersion) {
            Query listings(db, R"(SELECT e.rid,r.body FROM entity e JOIN record r USING(rid) WHERE e.kind='listing')");
            while (listings.next()) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                const auto body = musicdata::decodeRecord(listings.bytes(1));
                if (musicdata::textMember(body, "scope") == "public")
                    indexPortableListingKey(db, listings.integer(0), body);
            }
        }
    }
    if (version < fileSummaryPendingSchemaVersion) {
        for (const auto *definition : fileSummaryPendingSchema) db.exec(definition);
        db.exec(R"(INSERT OR IGNORE INTO ops_file_summary_pending(file_rid)
            SELECT c.file_rid
            FROM ops_file_capture c
            LEFT JOIN ops_file_summary s ON s.file_rid=c.file_rid AND s.version=c.version
            WHERE s.file_rid IS NULL)");
    }
    if (version < artworkIndexSchemaVersion) {
        std::vector<std::pair<RowId, musicdata::Bytes>> updatedPlaylists;
        {
            Query rows(db, "SELECT playlist_rid,header FROM playlist");
            while (rows.next()) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                auto header = musicdata::decodeRecord(rows.bytes(1));
                if (normalizeStoredHeaderDraft(header))
                    updatedPlaylists.emplace_back(rows.integer(0), musicdata::encodeRecord(header));
            }
        }
        for (const auto &[rid, encoded] : updatedPlaylists) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            write(db, "UPDATE playlist SET header=?2 WHERE playlist_rid=?1", rid, musicdata::ByteView(encoded));
        }
        struct ProposalHeaderUpdate {
            RowId playlistRid;
            musicdata::Bytes digest;
            musicdata::Bytes header;
        };
        std::vector<ProposalHeaderUpdate> updatedProposals;
        {
            Query rows(db, "SELECT playlist_rid,digest,header FROM ops_portable_proposal");
            while (rows.next()) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                auto header = musicdata::decodeRecord(rows.bytes(2));
                if (normalizeStoredHeaderDraft(header)) {
                    const auto dig = rows.bytes(1);
                    updatedProposals.push_back({
                        rows.integer(0),
                        {dig.begin(), dig.end()},
                        musicdata::encodeRecord(header),
                    });
                }
            }
        }
        for (const auto &entry : updatedProposals) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            write(db, "UPDATE ops_portable_proposal SET header=?3 WHERE playlist_rid=?1 AND digest=?2",
                entry.playlistRid, musicdata::ByteView(entry.digest), musicdata::ByteView(entry.header));
        }
        struct InertHeaderUpdate {
            musicdata::Bytes digest;
            RowId seq;
            musicdata::Bytes header;
        };
        std::vector<InertHeaderUpdate> updatedInert;
        {
            Query rows(db, "SELECT digest,seq,body FROM ops_portable_inert WHERE kind='header'");
            while (rows.next()) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                try {
                    auto header = musicdata::decodeRecord(rows.bytes(2));
                    if (normalizeStoredHeaderDraft(header)) {
                        const auto dig = rows.bytes(0);
                        updatedInert.push_back({
                            {dig.begin(), dig.end()},
                            rows.integer(1),
                            musicdata::encodeRecord(header),
                        });
                    }
                } catch (const musicdata::CodecError &) {
                    continue;
                }
            }
        }
        for (const auto &entry : updatedInert) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            write(db, "UPDATE ops_portable_inert SET body=?3 WHERE digest=?1 AND seq=?2",
                musicdata::ByteView(entry.digest), entry.seq, musicdata::ByteView(entry.header));
        }

        // Migrate legacy Draft 5 artwork evidence records: drop legacy signatures.pdq
        // (never relabel it to pdq/2) and omit empty signatures maps before indexing.
        std::vector<std::pair<RowId, musicdata::Bytes>> updatedArtworks;
        {
            Query rows(db, R"(SELECT e.rid,r.body
                FROM evidence e
                JOIN record r ON r.rid=e.rid
                WHERE e.kind IN ('catalogue-image/1','private-image/1'))");
            while (rows.next()) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                try {
                    auto body = musicdata::decodeRecord(rows.bytes(1), CatalogueBatch::maxRecordBytes);
                    if (auto *val = musicdata::editMember(body, "value")) {
                        if (auto *sigs = musicdata::editMember(*val, "signatures")) {
                            if (musicdata::member(*sigs, "pdq") != nullptr) {
                                musicdata::eraseMember(*sigs, "pdq");
                                if (const auto *sigMap = musicdata::get<musicdata::Value::Map>(sigs);
                                    sigMap && sigMap->empty()) {
                                    musicdata::eraseMember(*val, "signatures");
                                }
                                updatedArtworks.emplace_back(rows.integer(0), musicdata::encodeRecord(body));
                            }
                        }
                    }
                } catch (const musicdata::CodecError &) {
                    continue;
                }
            }
        }
        for (const auto &[rid, encoded] : updatedArtworks) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            write(db, "UPDATE record SET body=?2 WHERE rid=?1", rid, musicdata::ByteView(encoded));
        }

        // Retire legacy Draft 5 similar-cover links whose rule is not pdq-close/2
        // so Draft 6 checkpoints verify and restore cleanly and stale rules cannot resolve.
        std::vector<std::pair<RowId, RowId>> retiredSimilarLinks;
        {
            Query rows(db, R"(SELECT l.rid,l.k,r.body
                FROM link l
                JOIN link_key lk ON lk.k=l.k
                JOIN record r ON r.rid=l.rid
                WHERE lk.relation='similar-cover')");
            while (rows.next()) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                try {
                    const auto body = musicdata::decodeRecord(rows.bytes(2), CatalogueBatch::maxRecordBytes);
                    if (musicdata::textMember(body, "rule") != "pdq-close/2") {
                        retiredSimilarLinks.emplace_back(rows.integer(0), rows.integer(1));
                    }
                } catch (const musicdata::CodecError &) {
                    retiredSimilarLinks.emplace_back(rows.integer(0), rows.integer(1));
                }
            }
        }
        if (!retiredSimilarLinks.empty()) {
            std::set<RowId> affectedKeys;
            for (const auto &[rid, keyRow] : retiredSimilarLinks) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                affectedKeys.insert(keyRow);
                write(db, "DELETE FROM link_head WHERE rid=?1", rid);
                write(db, "DELETE FROM link_parent WHERE child=?1 OR parent=?1", rid);
                write(db, "DELETE FROM cites WHERE revision_rid=?1", rid);
                write(db, "DELETE FROM link WHERE rid=?1", rid);
                write(db, "DELETE FROM record WHERE rid=?1", rid);
            }
            GraphChanges remainingChanges;
            for (const auto keyRow : affectedKeys) {
                if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
                if (!Query(db, "SELECT 1 FROM link WHERE k=?1 LIMIT 1", keyRow).next()) {
                    write(db, "DELETE FROM link_head WHERE k=?1", keyRow);
                    write(db, "DELETE FROM link_parent WHERE k=?1", keyRow);
                    write(db, "DELETE FROM link_key WHERE k=?1", keyRow);
                } else {
                    remainingChanges.keys.insert({musicdata::RecordKind::Link, keyRow});
                    remainingChanges.causal.insert({musicdata::RecordKind::Link, keyRow});
                }
            }
            if (!remainingChanges.keys.empty()) {
                GraphBudget budget(cancelled);
                (void)reprojectGraph(db, remainingChanges, budget);
            }
        }

        for (const auto *definition : artworkIndexSchema) db.exec(definition);
        Query artworks(db, R"(SELECT e.rid,e.subject_rid,r.body
            FROM evidence e
            JOIN record r ON r.rid=e.rid
            WHERE e.kind IN ('catalogue-image/1','private-image/1'))");
        while (artworks.next()) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core schema upgrade cancelled");
            try {
                const auto body = musicdata::decodeRecord(artworks.bytes(2), CatalogueBatch::maxRecordBytes);
                indexArtworkEvidence(db, artworks.integer(0), artworks.integer(1), body);
            } catch (const musicdata::CodecError &) {
                continue;
            }
        }
    }
    if (version < observationRetirementSchemaVersion) {
        for (const auto *definition : observationRetirementSchema) db.exec(definition);
    }
    if (version < movedSourceSchemaVersion) {
        for (const auto *definition : movedSourceSchema) db.exec(definition);
        SourceIndexWriter::rebuildMoved(db, cancelled);
    }
    if (sourceInputsMigrated) db.exec("UPDATE ops_catalogue_revision SET revision=revision+1 WHERE singleton=1");
    db.exec(("PRAGMA user_version=" + std::to_string(schemaVersion)).c_str());
    tx.commit();
}

void initialize(const Database &db, const GenerationId &generation)
{
    Transaction tx(db);
    const auto marker = pragma(db, "PRAGMA application_id");
    if (marker == 0) {
        if (pragma(db, "PRAGMA user_version") != 0 || pragma(db, "SELECT count(*) FROM sqlite_master") != 0)
            fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
        const auto listener = TypeId::mint("listener").format();
        const auto origin = TypeId::mint("origin").format();
        initializeCoreSchema(db, generation.text(), listener, origin);
    } else {
        const auto version = verifyInstallation(db, generation).version;
        if (version != schemaVersion)
            fail(CoreErrorCode::UnknownSchema, "Core seed has an incompatible schema");
    }
    tx.commit();
}

Holding readHolding(const Query &row)
{
    const auto body = row.bytes(2);
    Holding holding{std::nullopt, std::string(row.text(1)), {body.begin(), body.end()}, std::nullopt};
    if (!row.null(0)) holding.id.emplace(row.text(0));
    if (!row.null(3)) holding.release.emplace(row.text(3));
    return holding;
}

template<class... Args>
std::vector<Holding> related(const Database &db, unsigned limit, const char *sql, const Args &...args)
{
    if (limit == 0 || limit > 1000) fail(CoreErrorCode::Rejected, "Invalid Core lookup limit");
    Query rows(db, sql, args..., static_cast<RowId>(limit));
    std::vector<Holding> found;
    std::size_t bytes = 0;
    while (rows.next()) {
        bytes += rows.bytes(2).size();
        if (bytes > CatalogueBatch::maxBytes) fail(CoreErrorCode::Rejected, "Core lookup exceeds the byte limit");
        found.push_back(readHolding(rows));
    }
    return found;
}
}

namespace detail {
void initializeCoreSchema(const Database &db, std::string_view generation, std::string_view listener,
    std::string_view origin, bool temporary)
{
    for (const auto *definition : catalogueSchema) db.exec(definition);
    installAssertions(db);
    installViewIndexes(db);
    for (const auto *definition : commandSchema) db.exec(definition);
    for (const auto *definition : corePairSchema) db.exec(definition);
    for (const auto *definition : observationCoordinateSchema) db.exec(definition);
    db.exec(sourceSchema);
    for (const auto *definition : filePlacementSchema) db.exec(definition);
    for (const auto *definition : fileCaptureSchema) db.exec(definition);
    for (const auto *definition : scannerSourceSchema) db.exec(definition);
    for (const auto *definition : bindingSchema) db.exec(definition);
    if (!temporary) setBindingInstallation(db);
    for (const auto *definition : ratingIntentSchema) db.exec(definition);
    installCatalogueRevision(db);
    for (const auto *definition : playlistSchema) db.exec(definition);
    for (const auto *definition : queueSchema) db.exec(definition);
    for (const auto *definition : MpdCatalogue::Sql::schema) db.exec(definition);
    for (const auto *definition : portableSchema) db.exec(definition);
    for (const auto *definition : portableProvenanceSchema) db.exec(definition);
    db.exec(restoreProposalSchema);
    db.exec(genreSettingsSchema);
    db.exec(queueHintSchema);
    db.exec(pairEventStateIndexSchema);
    for (const auto *definition : fileLocatorIndexSchema) db.exec(definition);
    for (const auto *definition : adHocFileSchema) db.exec(definition);
    for (const auto *definition : exactContentIdentitySchema) db.exec(definition);
    for (const auto *definition : adHocContentProofSchema) db.exec(definition);
    for (const auto *definition : chromaprintMatchSchema) db.exec(definition);
    db.exec(fileSummaryRadioSchema);
    for (const auto *definition : fileSummaryPendingSchema) db.exec(definition);
    for (const auto *definition : artworkIndexSchema) db.exec(definition);
    for (const auto *definition : observationRetirementSchema) db.exec(definition);
    for (const auto *definition : movedSourceSchema) db.exec(definition);
    db.exec(("PRAGMA user_version=" + std::to_string(schemaVersion)).c_str());
    write(db, "INSERT INTO core_meta VALUES(1,?1,?2,?3,0)", generation, listener, origin);
    write(db, "INSERT INTO identity(public_id,required_kind) VALUES(?1,'listener'),(?2,'origin')", listener, origin);
    write(db, "INSERT INTO principal_trust VALUES(?1,'own-origin')", db.inserted());
    db.exec(("PRAGMA application_id=" + std::to_string(applicationId)).c_str());
}
}

struct CoreStore::Connection {
    Connection(const CorePath &path, std::shared_ptr<GenerationLease> owner, bool write, bool roWal, bool reusableMode)
        : lease(std::move(owner)), snapshot(lease ? nullptr : std::make_unique<LocalSnapshot>(path)),
          sql(path.file, write, roWal,
              write ? CacheProfile::WritableOwner
                    : (reusableMode ? CacheProfile::ReusableReader : CacheProfile::TransientReader)),
          sources(sql), writable(write),
          profile(path.profilePaths()), file(path.file),
          dataRoot(StorePaths::absolute(path.profilePaths().data)),
          generation(path.generationId().text()),
          readOnlyWal(roWal) {}
    void requireAssertions() const
    {
        if (version == catalogueSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Core assertion views require a schema upgrade");
    }
    std::shared_ptr<GenerationLease> lease;
    std::unique_ptr<LocalSnapshot> snapshot;
    detail::Database sql;
    SourceIndexWriter sources;
    std::unique_ptr<Query> observationLookup;
    // Prepared for capturedFileVersion, because the statement text follows the schema.
    std::unique_ptr<Query> capturedFileLookup;
    int capturedFileVersion = 0;
    bool writable;
    bool witnessAdvanced = false;
    int version = schemaVersion;
    // A pinned read transaction observes one installation row for its lifetime.
    std::optional<CoreInstallation> snapshotInstallation;
    std::function<bool()> readCancelled;
    unsigned readStepsLeft = 0;
    AppPaths::Profile profile;
    std::filesystem::path file;
    std::filesystem::path dataRoot;
    std::string generation;
    dev_t device = 0;
    ino_t inode = 0;
    bool readOnlyWal = false;
    bool reusable = false;
    bool inSnapshot = false;
    bool poisoned = false;
};

CoreStore::ReadSnapshotScope::~ReadSnapshotScope()
{
    if (!connection) return;
    if (sqlite3_exec(connection->sql.get(), "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK
        || !sqlite3_get_autocommit(connection->sql.get())) {
        connection->poisoned = true;
    }
    connection->inSnapshot = false;
}

CoreStore::ReadSnapshotScope::ReadSnapshotScope(ReadSnapshotScope &&other) noexcept
    : connection(std::exchange(other.connection, nullptr))
{
}

CoreStore::ReadSnapshotScope &CoreStore::ReadSnapshotScope::operator=(ReadSnapshotScope &&other) noexcept
{
    if (this != &other) {
        if (connection) {
            if (sqlite3_exec(connection->sql.get(), "ROLLBACK", nullptr, nullptr, nullptr) != SQLITE_OK
                || !sqlite3_get_autocommit(connection->sql.get())) {
                connection->poisoned = true;
            }
            connection->inSnapshot = false;
        }
        connection = std::exchange(other.connection, nullptr);
    }
    return *this;
}

CoreStore::CoreStore(std::unique_ptr<Connection> connection) : db(std::move(connection)) {}
CoreStore::~CoreStore() = default;
CoreStore::CoreStore(CoreStore &&) noexcept = default;
CoreStore &CoreStore::operator=(CoreStore &&) noexcept = default;

CoreResult<CoreStore> CoreStore::open(const CorePath &path)
{
    return open(path, CoreOpen::ReadSnapshot, {});
}

CoreResult<CoreStore> CoreStore::openReusableReader(const CorePath &path)
{
    return open(path, CoreOpen::ReusableRead, {});
}

CoreResult<CoreStore> CoreStore::openBoundedSnapshot(const CorePath &path,
    const std::function<bool()> &cancelled, unsigned maxVmSteps)
{
    return open(path, CoreOpen::ReadSnapshot, {}, false, cancelled, maxVmSteps);
}

bool CoreStore::matchesPath(const CorePath &path) const
{
    if (!db || !db->reusable || db->poisoned || db->inSnapshot) return false;
    if (db->file != path.file || db->generation != path.generation.text()) return false;
    try {
        const auto info = StorePaths::privateFile(path.file);
        if (!info || info->st_dev != db->device || info->st_ino != db->inode) return false;
        const bool paired = StorePaths::privateFile(path.file.parent_path() / "history.sqlite").has_value();
        if (paired != db->readOnlyWal) return false;
        if (db->readOnlyWal && StorePaths::privateFile(path.file.native() + "-journal").has_value()) return false;
        return true;
    } catch (const StorePaths::Refusal &) {
        return false;
    }
}

void CoreStore::shrinkMemory() const
{
    if (db) db->sql.shrinkMemory();
}

CoreResult<CoreStore::ReadSnapshotScope> CoreStore::beginSnapshot(const CorePath &path)
{
    return storeResult([&] {
        if (!db || !db->reusable || db->poisoned || db->inSnapshot)
            fail(CoreErrorCode::Unopened, "Reusable Core reader is unavailable");
        checkedResult(path.recheck());
        if (db->file != path.file || db->generation != path.generation.text())
            fail(CoreErrorCode::StaleRevision, "Reusable Core reader target changed");
        const auto info = checkedPrivateFile(path.file);
        if (!info || info->st_dev != db->device || info->st_ino != db->inode)
            fail(CoreErrorCode::StaleRevision, "Core file was replaced");
        const bool paired = privateFileExists(path.file.parent_path() / "history.sqlite");
        if (paired != db->readOnlyWal)
            fail(CoreErrorCode::StaleRevision, "Core pairing mode changed");
        if (db->readOnlyWal && privateFileExists(path.file.native() + "-journal"))
            fail(CoreErrorCode::Busy, "Core requires journal recovery by its owner");
        db->sql.exec("BEGIN");
        db->inSnapshot = true;
        ReadSnapshotScope scope(db.get());
        const auto version = pragma(db->sql, "PRAGMA user_version");
        if (version < catalogueSchemaVersion || version > schemaVersion)
            fail(CoreErrorCode::UnknownSchema, "Unsupported Core schema");
        if (version != db->version)
            db->version = verifyInstallation(db->sql, path.generation, info, true).version;
        return scope;
    });
}

CoreResult<CoreStore> CoreStore::open(const CorePath &path, CoreOpen mode,
    std::shared_ptr<GenerationLease> lease, bool forcePaired, const std::function<bool()> &cancelled, unsigned maxReadVmSteps)
{
    return storeResult([&] {
        const bool writable = mode == CoreOpen::WriteExisting || mode == CoreOpen::Initialize;
        const bool reusable = mode == CoreOpen::ReusableRead;
        const bool owned = writable || mode == CoreOpen::PeerSnapshot;
        if (owned != bool(lease) || (lease && !lease->covers(path)))
            fail(CoreErrorCode::WrongOwner, "Core owner operation requires the selected generation lease");
        const auto recheck = [&] {
            checkedResult(path.recheck());
        };
        recheck();
        if (writable && !path.isStaging())
            checkedResult(HistoryPath::checkNotUnpublishedRestoreStage(path.profile, path.generation));
        const auto history = path.file.parent_path() / "history.sqlite";
        const bool paired = forcePaired || privateFileExists(history);
        if (forcePaired && mode == CoreOpen::Initialize) {
            // Reserve the directory before bootstrapping either partner. An
            // interrupted bootstrap requires explicit recovery.
            if (::mkdir(path.file.parent_path().c_str(), 0700) != 0)
                fail(errno == EEXIST ? CoreErrorCode::Busy : CoreErrorCode::Storage,
                    "Pair initialization requires a fresh generation directory");
        }
        auto state = diskFile(path.file);
        if (mode == CoreOpen::Initialize && (state == FileState::Missing || state == FileState::Empty)) {
            if (databaseFootprint(history))
                fail(CoreErrorCode::Unopened, "History has no complete Core partner");
            if (state == FileState::Missing) {
                createPrivateDirectories(path.file.parent_path());
                recheck();
                seedDatabase(path.file);
                state = diskFile(path.file);
            }
        }
        if (state == FileState::Missing || (state == FileState::Empty && mode != CoreOpen::Initialize))
            fail(CoreErrorCode::Unopened, "Core has not been initialized");

        const auto statInfo = checkedPrivateFile(path.file);
        const bool readOnlyWal = paired && !writable;
        if (readOnlyWal && privateFileExists(path.file.native() + "-journal"))
            fail(CoreErrorCode::Busy, "Core requires journal recovery by its owner");
        auto connection = std::make_unique<Connection>(path, std::move(lease), writable, readOnlyWal, reusable);
        const auto &sql = connection->sql;
        if (maxReadVmSteps) {
            connection->readCancelled = cancelled;
            connection->readStepsLeft = maxReadVmSteps / 256;
            sql.check(sqlite3_busy_timeout(sql.get(), 0));
            sqlite3_progress_handler(sql.get(), 256, [](void *context) {
                auto &snapshot = *static_cast<Connection *>(context);
                if (snapshot.readStepsLeft == 0 || (snapshot.readCancelled && snapshot.readCancelled())) return 1;
                --snapshot.readStepsLeft;
                return 0;
            }, connection.get());
        }
        if (state == FileState::Empty) {
            initialize(sql, path.generation);
            if (statInfo) {
                markSchemaVerified({statInfo->st_dev, statInfo->st_ino, applicationId, schemaVersion,
                    pragma(sql, "PRAGMA schema_version"), path.generation.text()});
            }
        } else {
            sql.exec("BEGIN");
            auto verified = verifyInstallation(sql, path.generation, statInfo, !writable);
            connection->version = verified.version;
            if (connection->version < static_cast<int>(state))
                fail(CoreErrorCode::UnknownSchema, "Core WAL predates its checkpointed schema");
            if (writable && connection->version < schemaVersion) {
                if (connection->version >= pairSchemaVersion)
                    checkWitness(sql, verified.metadata.writerOrigin);
                else if (privateFileExists(path.file.native() + ".accepted"))
                    fail(CoreErrorCode::RecoveryRequired, "Core schema predates its acknowledged write witness");
            }
            if (writable || reusable) sql.exec("COMMIT");
            else connection->snapshotInstallation.emplace(std::move(verified.metadata));
        }
        if (reusable) {
            if (!statInfo) fail(CoreErrorCode::Unopened, "Core has not been initialized");
            connection->generation = path.generation.text();
            connection->device = statInfo->st_dev;
            connection->inode = statInfo->st_ino;
            connection->readOnlyWal = readOnlyWal;
            connection->reusable = true;
        }
        if (writable) {
            sql.exec("PRAGMA synchronous=FULL");
            // Pairs with the observation schema can verify both partners
            // before upgrading. Older stores may need the pair tables to open.
            const bool deferUpgrade = forcePaired && connection->version >= observationSchemaVersion;
            if (connection->version < schemaVersion && !deferUpgrade) {
                upgrade(sql, path.generation, cancelled);
                connection->version = schemaVersion;
                if (statInfo) {
                    markSchemaVerified({statInfo->st_dev, statInfo->st_ino, applicationId, schemaVersion,
                        pragma(sql, "PRAGMA schema_version"), path.generation.text()});
                }
            }
            sql.configureWal(paired);
            // The first WAL mapping in this process belongs to the owner.
            pragma(sql, "SELECT frontier FROM core_meta WHERE singleton=1");
        }
        return CoreStore(std::move(connection));
    });
}

CoreResult<CoreInstallation> CoreStore::installation() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->snapshotInstallation) return *db->snapshotInstallation;
        return readInstallation(db->sql);
    });
}

CoreResult<int> CoreStore::storeSchemaVersion() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        return db->version;
    });
}

bool CoreStore::isGenerationLocked(const CorePath &path)
{
    return GenerationLease::isLocked(path);
}

CoreResult<ExtensionConversionReport> CoreStore::planExtensionObservationConversion(
    const std::vector<ExtensionConversionManifest> &manifests,
    bool liveInstanceDetected,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        return detail::planExtensionObservationConversion(
            db->sql, db->file, manifests, liveInstanceDetected, cancelled);
    });
}

CoreResult<std::optional<FileScanToken>> CoreStore::fileRoot(std::string_view absoluteRoot) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < placementSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "File placements require a Core schema upgrade");
        checkScanPath(absoluteRoot, true);
        return findFileRoot(db->sql, absoluteRoot);
    });
}

CoreResult<std::optional<FilePlacement>> CoreStore::filePlacement(std::int64_t root, std::string_view relativePath) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < placementSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "File placements require a Core schema upgrade");
        checkScanPath(relativePath, false);
        return readFilePlacement(db->sql, root, relativePath, db->version >= captureSchemaVersion,
            db->version > scannerSourceSchemaVersion);
    });
}

CoreResult<std::vector<FilePlacement>> CoreStore::filePlacements(std::int64_t root, std::string_view after,
    unsigned limit, FilePlacementFilter filter) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < placementSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "File placements require a Core schema upgrade");
        if (limit > maxFilePlacementPage)
            fail(CoreErrorCode::ResourceRefused, "File placement page exceeds the row limit");
        if (!after.empty()) checkScanPath(after, false);
        return readFilePlacements(db->sql, root, after, limit, filter, db->version >= captureSchemaVersion,
            db->version > scannerSourceSchemaVersion);
    });
}

namespace {

std::string directoryPrefix(std::string_view path)
{
    return path == "/" ? std::string("/") : std::string(path) + '/';
}

std::string directoryEnd(std::string prefix)
{
    prefix.back() = '0';
    return prefix;
}

std::string nativeFilePath(std::string_view root, std::string_view relative)
{
    return directoryPrefix(root).append(relative);
}

constexpr std::string_view availableRoot = R"(NOT EXISTS (
    SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root))";

constexpr std::string_view eligiblePlacement = R"(p.present=1 AND NOT EXISTS (
    SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version))";

std::string currentCaptureJoin(int version)
{
    return std::string("c.file_rid=p.file_rid AND ")
        + std::string(version == scannerSourceSchemaVersion ? unwitnessedCurrentCapture : currentCapture);
}

class DirectoryReadCancellation {
public:
    DirectoryReadCancellation(const Database &db, const std::function<bool()> &cancelled) : m_db(db), m_cancelled(cancelled)
    {
        if (m_cancelled) {
            sqlite3_progress_handler(m_db.get(), 1024, [](void *context) {
                return (*static_cast<const std::function<bool()> *>(context))() ? 1 : 0;
            }, const_cast<std::function<bool()> *>(&m_cancelled));
        }
    }
    ~DirectoryReadCancellation() { sqlite3_progress_handler(m_db.get(), 0, nullptr, nullptr); }
    DirectoryReadCancellation(const DirectoryReadCancellation &) = delete;

    void check() const
    {
        if (m_cancelled && m_cancelled()) fail(CoreErrorCode::Cancelled, "Core read was cancelled");
    }

private:
    const Database &m_db;
    const std::function<bool()> &m_cancelled;
};

// The callback returns true when the requested scope is satisfied.
template<typename Visit>
bool visitDirectoryRoots(const Database &db, std::string_view directory, Visit visit)
{
    const std::string select = "SELECT r.root,r.absolute_path FROM ops_file_root r WHERE ";
    if (!directory.empty()) {
        for (auto ancestor = directory;; ancestor = ancestor.substr(0, std::max<std::size_t>(1, ancestor.rfind('/')))) {
            Query row(db, select + "r.absolute_path=?1 AND " + std::string(availableRoot), ancestor);
            if (row.next() && visit(row.integer(0), row.text(1))) return true;
            if (ancestor == "/") break;
        }
    }
    const auto prefix = directoryPrefix(directory);
    const std::string descendants = directory.empty() ? "" : "r.absolute_path>?1 AND r.absolute_path<?2 AND ";
    const auto sql = select + descendants + std::string(availableRoot);
    auto rows = directory.empty() ? Query(db, sql) : Query(db, sql, prefix, directoryEnd(prefix));
    while (rows.next()) {
        if (visit(rows.integer(0), rows.text(1))) return true;
    }
    return false;
}

std::string relativeDirectoryPrefix(std::string_view root, std::string_view directory)
{
    if (directory.size() <= root.size()) return {};
    return std::string(directory.substr(root == "/" ? 1 : root.size() + 1)) + '/';
}

struct ExcludedPathFilter {
    muzaiten::scanner::DirectoryExclusionMatcher matcher;
    const std::optional<std::vector<std::string>> *roots = nullptr;
    std::unordered_map<std::string, bool> dirCache;

    ExcludedPathFilter(const std::vector<std::string> *patterns,
                       const std::optional<std::vector<std::string>> *enabledRoots)
        : matcher(patterns ? *patterns : std::vector<std::string>{})
        , roots(enabledRoots)
    {
    }

    bool active() const noexcept { return !matcher.empty(); }

    bool isDirExcluded(std::string_view dirPath)
    {
        if (matcher.empty()) return false;
        std::string key(dirPath);
        if (const auto it = dirCache.find(key); it != dirCache.end()) {
            return it->second;
        }
        const bool excluded = matcher.matchesAbsolutePath(dirPath, roots ? *roots : std::nullopt, /*isFile=*/false);
        dirCache.emplace(std::move(key), excluded);
        return excluded;
    }

    bool isFileExcluded(std::string_view filePath)
    {
        if (matcher.empty()) return false;
        const auto slash = filePath.rfind('/');
        if (slash == std::string_view::npos) return false;
        const std::string_view parent = slash == 0 ? std::string_view("/") : filePath.substr(0, slash);
        return isDirExcluded(parent);
    }

    bool isPlacementDirExcluded(std::string_view absDirPath, std::string_view relDir)
    {
        if (matcher.empty()) return false;
        if (roots && *roots) {
            return isDirExcluded(absDirPath);
        }
        std::string key(absDirPath);
        if (const auto it = dirCache.find(key); it != dirCache.end()) {
            return it->second;
        }
        const bool excluded = matcher.matchesPathUnderRoot(relDir, /*isFile=*/false);
        dirCache.emplace(std::move(key), excluded);
        return excluded;
    }

    bool isPlacementFileExcluded(std::string_view absFilePath, std::string_view relFilePath)
    {
        if (matcher.empty()) return false;
        if (roots && *roots) {
            return isFileExcluded(absFilePath);
        }
        const auto slash = absFilePath.rfind('/');
        const auto relSlash = relFilePath.rfind('/');
        if (slash == std::string_view::npos || relSlash == std::string_view::npos) return false;
        const std::string_view absParent = slash == 0 ? std::string_view("/") : absFilePath.substr(0, slash);
        return isPlacementDirExcluded(absParent, relFilePath.substr(0, relSlash));
    }
};

bool hasDirectoryFiles(const Database &db, std::string_view directory, const DirectoryReadCancellation &cancel,
    ExcludedPathFilter &excluded)
{
    return visitDirectoryRoots(db, directory, [&](RowId root, std::string_view path) {
        cancel.check();
        const auto prefix = relativeDirectoryPrefix(path, directory);
        if (!excluded.active()) {
            const auto sql = std::string("SELECT 1 FROM ops_file_placement p WHERE p.root=?1 AND ")
                + std::string(eligiblePlacement);
            if (prefix.empty()) return Query(db, sql + " LIMIT 1", root).next();
            return Query(db, sql + " AND p.relative_path>=?2 AND p.relative_path<?3 LIMIT 1",
                root, prefix, directoryEnd(prefix)).next();
        }
        const auto sql = std::string("SELECT p.relative_path FROM ops_file_placement p WHERE p.root=?1 AND ")
            + std::string(eligiblePlacement)
            + (prefix.empty() ? "" : " AND p.relative_path>=?2 AND p.relative_path<?3");
        auto rows = prefix.empty()
            ? Query(db, sql, root)
            : Query(db, sql, root, prefix, directoryEnd(prefix));
        while (rows.next()) {
            cancel.check();
            const auto rel = rows.text(0);
            if (!excluded.isPlacementFileExcluded(nativeFilePath(path, rel), rel)) return true;
        }
        return false;
    });
}

std::optional<ScanReadWitness> matchingFileWitness(const Query &row, std::string_view path, int signature, int witness,
    const std::optional<ScanReadWitness> &observedLive = {})
{
    const auto live = observedLive ? observedLive : scanPathWitness(std::string(path));
    if (!live || live->signature.size != row.integer(signature) || live->signature.mtimeSeconds != row.integer(signature + 1)
        || (!row.null(signature + 2) && live->signature.mtimeNanoseconds != row.integer(signature + 2))) return {};
    if (const auto captured = storedFileWitness(row, witness, live->signature);
        captured && !scanWitnessMatchesPersisted(*captured, *live)) return {};
    return live;
}

void visitDirectoryFile(const Query &row, std::string_view path, const std::function<void(const LocalDirectoryFile &)> &visit,
    const std::optional<ScanReadWitness> &observedLive = {})
{
    const auto live = matchingFileWitness(row, path, 3, 10, observedLive);
    if (!live) return;

    const auto comparable = row.bytes(9);
    const auto measurements = comparable.empty() ? musicdata::Value{} : musicdata::decodeRecord(comparable);
    const auto *duration = musicdata::get<std::uint64_t>(musicdata::member(measurements, "duration"));
    visit({path, row.text(1), row.integer(2),
        {row.integer(3), row.integer(4), row.null(5) ? std::nullopt : std::optional(static_cast<int>(row.integer(5)))},
        row.integer(6) != 0, *live, row.bytes(7), row.integer(8), duration ? static_cast<std::int64_t>(*duration) : 0, row.text(14)});
}

constexpr auto adHocFileColumns = R"(SELECT a.native_path,i.public_id,a.version,a.byte_size,
    a.mtime_seconds,a.mtime_nanoseconds,a.file_device,a.file_inode,a.ctime_seconds,a.ctime_nanoseconds,
    a.archive,a.archive_size,a.duration_ms,a.recording
    FROM identity i JOIN ops_adhoc_file a ON a.file_rid=i.rid )";

bool visitAdHocFileRow(const Query &row, const std::function<void(const LocalDirectoryFile &)> &visit,
    FileCheck check = FileCheck::Live)
{
    const auto path = row.text(0);
    const ScanFileSignature storedSig{row.integer(3), row.integer(4), static_cast<int>(row.integer(5))};
    const auto stored = storedFileWitness(row, 6, storedSig);
    const auto live = check == FileCheck::Recorded ? stored : directDiskWitness(std::string(path));
    if (!live) return false;
    if (!stored || !scanWitnessMatchesPersisted(*stored, *live)) return false;
    visit({path, row.text(1), row.integer(2), storedSig, false, *live,
        row.bytes(10), row.integer(11), row.integer(12), row.text(13), true});
    return true;
}

constexpr auto directoryFileColumns = R"(SELECT p.relative_path,i.public_id,p.version,p.byte_size,
    p.mtime_seconds,p.mtime_nanoseconds,p.pending AND c.observed_at IS NOT 0,c.archive,c.archive_size,c.comparable )";

struct DirectoryFileSql {
    std::string columns, captureJoin;
};

std::string directoryWitnessColumns(int version)
{
    return version == scannerSourceSchemaVersion ? "NULL,NULL,NULL,NULL"
        : "w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds";
}

DirectoryFileSql directoryFileSql(int version)
{
    auto columns = std::string(directoryFileColumns) + "," + directoryWitnessColumns(version) + ",c.recording,c.observed_at=0 ";
    auto join = currentCaptureJoin(version);
    if (version != scannerSourceSchemaVersion)
        join += " LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version ";
    return {std::move(columns), std::move(join)};
}

ScanReadWitness recordedFileWitness(const Query &row, int signatureColumn = 3, int witnessColumn = 10)
{
    const ScanFileSignature signature{row.integer(signatureColumn), row.integer(signatureColumn + 1),
        row.null(signatureColumn + 2) ? std::nullopt : std::optional(static_cast<int>(row.integer(signatureColumn + 2)))};
    if (const auto stored = storedFileWitness(row, witnessColumn, signature)) return *stored;
    return ScanReadWitness{signature, 0, 0, 0, 0};
}

void visitImmediateDirectory(const Database &db, int version, std::string_view directory, const LocalDirectoryVisitor &visit,
    const DirectoryReadCancellation &cancel, ExcludedPathFilter &excluded)
{
    if (excluded.active() && !directory.empty() && excluded.isDirExcluded(directory)) {
        return;
    }
    visitDirectoryRoots(db, directory, [&](RowId root, std::string_view rootPath) {
        cancel.check();
        const auto base = directoryPrefix(directory);
        if (rootPath.size() > directory.size()) {
            const auto child = rootPath.substr(0, rootPath.find('/', base.size()));
            if (excluded.active() && excluded.isDirExcluded(child)) {
                return false;
            }
            if (hasDirectoryFiles(db, rootPath, cancel, excluded)) {
                visit.directory(child);
            }
            return false;
        }

        const auto prefix = relativeDirectoryPrefix(rootPath, directory);
        const auto fileSql = directoryFileSql(version);
        const auto sql = fileSql.columns + R"(FROM ops_file_placement p
            JOIN identity i ON i.rid=p.file_rid LEFT JOIN ops_file_capture c ON
            instr(substr(CAST(p.relative_path AS BLOB),?3),x'2f')=0 AND )" + fileSql.captureJoin
            + " WHERE p.root=?1 AND p.relative_path>=?2 AND " + std::string(eligiblePlacement)
            + (prefix.empty() ? "" : " AND p.relative_path<?4") + " ORDER BY p.relative_path";
        auto after = prefix;
        for (;;) {
            cancel.check();
            const auto offset = static_cast<RowId>(prefix.size() + 1);
            auto rows = prefix.empty() ? Query(db, sql, root, after, offset)
                                       : Query(db, sql, root, after, offset, directoryEnd(prefix));
            bool seek = false;
            while (rows.next()) {
                cancel.check();
                const auto relative = rows.text(0);
                const auto slash = relative.find('/', prefix.size());
                if (slash == relative.npos) {
                    const std::string fullFile = nativeFilePath(rootPath, relative);
                    if (!excluded.isPlacementFileExcluded(fullFile, relative)) {
                        visitDirectoryFile(rows, fullFile, visit.file,
                            visit.recordedOnly ? std::optional(recordedFileWitness(rows)) : std::nullopt);
                    }
                    continue;
                }
                const std::string_view subRel = relative.substr(0, slash);
                const std::string subAbs = nativeFilePath(rootPath, subRel);
                if (!excluded.isPlacementDirExcluded(subAbs, subRel)) {
                    visit.directory(subAbs);
                }
                after = directoryEnd(std::string(relative.substr(0, slash + 1)));
                seek = true;
                break;
            }
            if (!seek) return false;
        }
    });
}

} // namespace

CoreResult<void> CoreStore::visitLocalDirectory(std::string_view directory,
    const std::optional<std::vector<std::string>> &enabledRoots, const LocalDirectoryVisitor &visit,
    const std::function<bool()> &cancelled, const std::vector<std::string> *excludedDirectories) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local file browsing requires a Core schema upgrade");
        if (!directory.empty()) checkScanPath(directory, true);
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        const std::vector<std::string> *effectiveExcluded =
            excludedDirectories ? excludedDirectories : m_scopedExcludedDirectories;
        ExcludedPathFilter excluded(effectiveExcluded, &enabledRoots);
        if (directory.empty() && !enabledRoots) {
            // Without source configuration the virtual root lists the distinct
            // containing directories. This is a placement-only scan.
            visitDirectoryRoots(db->sql, {}, [&](RowId root, std::string_view path) {
                Query rows(db->sql, "SELECT p.relative_path FROM ops_file_placement p WHERE p.root=?1 AND "
                    + std::string(eligiblePlacement), root);
                std::set<std::string> parents;
                while (rows.next()) {
                    cancel.check();
                    const auto relative = rows.text(0);
                    const auto slash = relative.rfind('/');
                    const auto parent = relative.substr(0, slash == relative.npos ? 0 : slash);
                    if (parents.emplace(parent).second) {
                        const std::string fullParent = parent.empty() ? std::string(path) : nativeFilePath(path, parent);
                        if (!excluded.isPlacementDirExcluded(fullParent, parent)) {
                            visit.directory(fullParent);
                        }
                    }
                }
                return false;
            });
            return;
        }

        const auto base = directoryPrefix(directory);
        if (!enabledRoots || (!directory.empty() && std::ranges::any_of(*enabledRoots, [&](const auto &root) {
            return directory == root || directory.starts_with(directoryPrefix(root));
        }))) {
            visitImmediateDirectory(db->sql, db->version, directory, visit, cancel, excluded);
        } else {
            for (const auto &root : *enabledRoots) {
                cancel.check();
                if (directory.empty()) {
                    if (hasDirectoryFiles(db->sql, root, cancel, excluded)) visit.directory(root);
                } else if (root.starts_with(base) && hasDirectoryFiles(db->sql, root, cancel, excluded)) {
                    visit.directory(std::string_view(root).substr(0, root.find('/', base.size())));
                }
            }
        }
    });
}

CoreResult<bool> CoreStore::visitLocalDirectoryTree(std::string_view directory,
    const std::optional<std::vector<std::string>> &enabledRoots, std::size_t maxFiles,
    const std::function<void(std::string_view path)> &visit, const std::function<bool()> &cancelled,
    const std::vector<std::string> *excludedDirectories) const
{
    return storeResult([&]() -> bool {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local file browsing requires a Core schema upgrade");
        checkScanPath(directory, true);
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        const std::vector<std::string> *effectiveExcluded =
            excludedDirectories ? excludedDirectories : m_scopedExcludedDirectories;
        ExcludedPathFilter excluded(effectiveExcluded, &enabledRoots);
        if (excluded.active() && excluded.isDirExcluded(directory)) return true;

        std::vector<std::string> prefixes;
        if (enabledRoots) {
            prefixes.reserve(enabledRoots->size());
            for (const auto &root : *enabledRoots) prefixes.push_back(directoryPrefix(root));
        }
        std::size_t rowsRead = 0;
        bool complete = true;
        visitDirectoryRoots(db->sql, directory, [&](RowId root, std::string_view rootPath) {
            const auto prefix = relativeDirectoryPrefix(rootPath, directory);
            const auto sql = "SELECT p.relative_path FROM ops_file_placement p WHERE p.root=?1 AND "
                + std::string(eligiblePlacement)
                + (prefix.empty() ? "" : " AND p.relative_path>=?2 AND p.relative_path<?3")
                + " ORDER BY p.relative_path";
            auto rows = prefix.empty()
                ? Query(db->sql, sql, root)
                : Query(db->sql, sql, root, prefix, directoryEnd(prefix));
            while (rows.next()) {
                cancel.check();
                if (rowsRead == maxFiles) {
                    complete = false;
                    return true;
                }
                ++rowsRead;
                const auto relative = rows.text(0);
                const std::string path = nativeFilePath(rootPath, relative);
                const bool inScope = !enabledRoots || std::ranges::any_of(prefixes, [&](const auto &enabled) {
                    return path.starts_with(enabled);
                });
                if (inScope && !excluded.isPlacementFileExcluded(path, relative)) visit(path);
            }
            return false;
        });
        return complete;
    });
}

CoreResult<void> CoreStore::visitLocalFile(std::string_view path, const FilePlacementHandle &file,
    const std::function<void(const LocalDirectoryFile &)> &visit, bool allowNewerVersion, FileCheck check) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local file browsing requires a Core schema upgrade");
        checkScanPath(path, true);
        const auto fileSql = directoryFileSql(db->version);
        const auto versionPredicate = allowNewerVersion ? " AND p.version>=?2 AND " : " AND p.version=?2 AND ";
        Query row(db->sql, fileSql.columns + R"(,r.absolute_path
            FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid
            JOIN ops_file_root r ON r.root=p.root LEFT JOIN ops_file_capture c ON )" + fileSql.captureJoin
            + " WHERE i.public_id=?1" + std::string(versionPredicate) + std::string(eligiblePlacement)
            + " AND " + std::string(availableRoot), file.file, file.version);
        if (row.next() && nativeFilePath(row.text(16), row.text(0)) == path) {
            visitDirectoryFile(row, path, visit,
                check == FileCheck::Recorded ? std::optional(recordedFileWitness(row)) : std::nullopt);
            return;
        }
        if (db->version >= adHocFileSchemaVersion) {
            const auto adHocVersion = allowNewerVersion ? " AND a.version>=?2" : " AND a.version=?2";
            Query adHoc(db->sql, std::string(adHocFileColumns) + "WHERE i.public_id=?1" + adHocVersion
                + " AND a.native_path=?3", file.file, file.version, path);
            if (adHoc.next()) visitAdHocFileRow(adHoc, visit, check);
        }
    });
}

CoreResult<void> CoreStore::visitLocalFileRatingArchives(std::span<const FilePlacementHandle> files,
    const std::function<void(std::size_t index, musicdata::ByteView archive, std::int64_t archiveSize)> &visit,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local file browsing requires a Core schema upgrade");
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        if (files.empty()) return;

        const std::string captureJoin = currentCaptureJoin(db->version);
        Query placement(db->sql, "SELECT c.file_rid,c.evidence FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid "
            "JOIN ops_file_root r ON r.root=p.root JOIN ops_file_capture c ON " + captureJoin
            + " WHERE i.public_id=?1 AND p.version>=?2 AND " + std::string(eligiblePlacement)
            + " AND " + std::string(availableRoot));
        Query evidenceBody(db->sql, "SELECT r.body FROM identity i JOIN record r ON r.rid=i.rid WHERE i.public_id=?1");
        Query archiveRow(db->sql, "SELECT c.archive,c.archive_size FROM ops_file_capture c WHERE c.file_rid=?1");

        const auto containsBytes = [](musicdata::ByteView haystack, std::string_view needle) {
            if (needle.empty() || haystack.size() < needle.size()) return false;
            const auto found = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); });
            return found != haystack.end();
        };
        const auto containsAsciiCaseInsensitive = [](musicdata::ByteView haystack, std::string_view needle) {
            if (needle.empty() || haystack.size() < needle.size()) return false;
            const auto lower = [](std::uint8_t ch) -> std::uint8_t {
                return (ch >= 'A' && ch <= 'Z') ? static_cast<std::uint8_t>(ch + ('a' - 'A')) : ch;
            };
            const auto found = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                [&](std::uint8_t a, char b) { return lower(a) == lower(static_cast<std::uint8_t>(b)); });
            return found != haystack.end();
        };

        std::map<std::string, bool, std::less<>> evidenceMayHaveRating;
        for (std::size_t index = 0; index < files.size(); ++index) {
            cancel.check();
            const auto &handle = files[index];
            placement.bindText(1, handle.file);
            placement.bindInteger(2, handle.version);
            if (!placement.next()) {
                placement.reset();
                continue;
            }
            const RowId fileRid = placement.integer(0);
            const std::string evidenceId(placement.text(1));
            placement.reset();

            bool mayHaveRating = true;
            if (!evidenceId.empty()) {
                if (const auto cached = evidenceMayHaveRating.find(evidenceId); cached != evidenceMayHaveRating.end()) {
                    mayHaveRating = cached->second;
                } else {
                    evidenceBody.bindText(1, evidenceId);
                    if (evidenceBody.next()) {
                        const auto body = evidenceBody.bytes(0);
                        if (containsBytes(body, "org.muzaiten.file-tags"))
                            mayHaveRating = containsAsciiCaseInsensitive(body, "rating");
                    }
                    evidenceBody.reset();
                    evidenceMayHaveRating.emplace(evidenceId, mayHaveRating);
                }
            }
            if (!mayHaveRating) continue;

            archiveRow.bindInteger(1, fileRid);
            if (archiveRow.next()) {
                const auto raw = archiveRow.bytes(0);
                const auto rawSize = archiveRow.integer(1);
                if (!raw.empty() && rawSize > 0) visit(index, raw, rawSize);
            }
            archiveRow.reset();
        }
    });
}

CoreResult<void> CoreStore::visitLocalFileRatings(std::span<const FilePlacementHandle> files,
    const std::function<void(std::size_t index, int rating0To100)> &onSummaryRating,
    const std::function<void(std::size_t index, musicdata::ByteView archive, std::int64_t archiveSize)> &onFallbackArchive,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local file browsing requires a Core schema upgrade");
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        if (files.empty()) return;

        const bool hasSummary = db->version >= fileSummarySchemaVersion;
        const std::string captureJoin = currentCaptureJoin(db->version);
        const std::string sql = hasSummary
            ? "SELECT c.file_rid,c.evidence,s.file_rating FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid "
              "JOIN ops_file_root r ON r.root=p.root JOIN ops_file_capture c ON " + captureJoin
              + " LEFT JOIN ops_file_summary s ON s.file_rid=c.file_rid AND s.version=c.version "
                "WHERE i.public_id=?1 AND p.version>=?2 AND " + std::string(eligiblePlacement)
              + " AND " + std::string(availableRoot)
            : "SELECT c.file_rid,c.evidence,NULL FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid "
              "JOIN ops_file_root r ON r.root=p.root JOIN ops_file_capture c ON " + captureJoin
              + " WHERE i.public_id=?1 AND p.version>=?2 AND " + std::string(eligiblePlacement)
              + " AND " + std::string(availableRoot);
        Query placement(db->sql, sql);
        std::optional<Query> evidenceBody;
        std::optional<Query> archiveRow;

        const auto containsBytes = [](musicdata::ByteView haystack, std::string_view needle) {
            if (needle.empty() || haystack.size() < needle.size()) return false;
            const auto found = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                [](std::uint8_t a, char b) { return a == static_cast<std::uint8_t>(b); });
            return found != haystack.end();
        };
        const auto containsAsciiCaseInsensitive = [](musicdata::ByteView haystack, std::string_view needle) {
            if (needle.empty() || haystack.size() < needle.size()) return false;
            const auto lower = [](std::uint8_t ch) -> std::uint8_t {
                return (ch >= 'A' && ch <= 'Z') ? static_cast<std::uint8_t>(ch + ('a' - 'A')) : ch;
            };
            const auto found = std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end(),
                [&](std::uint8_t a, char b) { return lower(a) == lower(static_cast<std::uint8_t>(b)); });
            return found != haystack.end();
        };

        std::map<std::string, bool, std::less<>> evidenceMayHaveRating;
        for (std::size_t index = 0; index < files.size(); ++index) {
            cancel.check();
            const auto &handle = files[index];
            placement.bindText(1, handle.file);
            placement.bindInteger(2, handle.version);
            if (!placement.next()) {
                placement.reset();
                continue;
            }
            if (hasSummary && !placement.null(2)) {
                const int rating = static_cast<int>(placement.integer(2));
                placement.reset();
                if (onSummaryRating) onSummaryRating(index, rating);
                continue;
            }
            const RowId fileRid = placement.integer(0);
            const std::string evidenceId(placement.text(1));
            placement.reset();

            if (!onFallbackArchive) continue;
            bool mayHaveRating = true;
            if (!evidenceId.empty()) {
                if (const auto cached = evidenceMayHaveRating.find(evidenceId); cached != evidenceMayHaveRating.end()) {
                    mayHaveRating = cached->second;
                } else {
                    if (!evidenceBody)
                        evidenceBody.emplace(db->sql, "SELECT r.body FROM identity i JOIN record r ON r.rid=i.rid WHERE i.public_id=?1");
                    evidenceBody->bindText(1, evidenceId);
                    if (evidenceBody->next()) {
                        const auto body = evidenceBody->bytes(0);
                        if (containsBytes(body, "org.muzaiten.file-tags"))
                            mayHaveRating = containsAsciiCaseInsensitive(body, "rating");
                    }
                    evidenceBody->reset();
                    evidenceMayHaveRating.emplace(evidenceId, mayHaveRating);
                }
            }
            if (!mayHaveRating) continue;

            if (!archiveRow)
                archiveRow.emplace(db->sql, "SELECT c.archive,c.archive_size FROM ops_file_capture c WHERE c.file_rid=?1");
            archiveRow->bindInteger(1, fileRid);
            if (archiveRow->next()) {
                const auto raw = archiveRow->bytes(0);
                const auto rawSize = archiveRow->integer(1);
                if (!raw.empty() && rawSize > 0) onFallbackArchive(index, raw, rawSize);
            }
            archiveRow->reset();
        }
    });
}

namespace {
// The files' row ids as a JSON array, for json_each.
std::string fileRowList(const Database &db, const std::vector<std::string> &files)
{
    std::string list = "[";
    Query row(db, "SELECT rid FROM identity WHERE public_id=?1");
    for (const auto &file : files) {
        row.bindText(1, file);
        if (row.next()) {
            if (list.size() > 1) list += ',';
            list += std::to_string(row.integer(0));
        }
        row.reset();
    }
    return list + ']';
}

// The columns of a complete summary, which start with column 13 of a row.
constexpr auto summaryColumns = "s.file_rid,s.title,s.artist_name,s.album_artist_name,s.album_title,"
    "s.title_sort,s.artist_sort,s.album_artist_sort,s.album_sort,"
    "s.date,s.original_date,s.track_number,s.disc_number,s.duration_ms,"
    "s.sample_rate_hz,s.bitrate_kbps,s.channels,s.bit_depth,s.codec,s.file_rating,"
    "s.genres,s.media_tags,s.mb_recording_id,s.mb_release_group_id";

void readSummary(const Query &rows, bool hasRadioSummary, CoreStore::LocalFileSummaryRow &out)
{
    out.hasSummary = true;
    out.title = rows.text(14);
    out.artistName = rows.text(15);
    out.albumArtistName = rows.text(16);
    out.albumTitle = rows.text(17);
    out.titleSort = rows.text(18);
    out.artistSort = rows.text(19);
    out.albumArtistSort = rows.text(20);
    out.albumSort = rows.text(21);
    out.date = rows.text(22);
    out.originalDate = rows.text(23);
    out.trackNumber = static_cast<int>(rows.integer(24));
    out.discNumber = static_cast<int>(rows.integer(25));
    out.durationMs = rows.integer(26);
    out.sampleRateHz = static_cast<int>(rows.integer(27));
    out.bitrateKbps = static_cast<int>(rows.integer(28));
    out.channels = static_cast<int>(rows.integer(29));
    out.bitDepth = static_cast<int>(rows.integer(30));
    out.codec = rows.text(31);
    out.fileRating = static_cast<int>(rows.integer(32));
    if (hasRadioSummary) {
        out.hasRadioSummary = true;
        out.genres = rows.text(33);
        out.mediaTags = rows.text(34);
        out.mbRecordingId = rows.text(35);
        out.mbReleaseGroupId = rows.text(36);
    }
}
}

CoreResult<void> CoreStore::visitStoredFileSummaries(const std::function<bool(std::string_view)> &wanted,
    const std::function<void(const LocalFileSummaryRow &)> &visit,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < fileSummaryPendingSchemaVersion) return;
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        // A summary of another version than the capture is always pending.
        Query rows(db->sql, std::string("SELECT i.public_id,p.version,p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,"
            "r.absolute_path,p.relative_path,s.file_rid,'',"
            "w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,") + summaryColumns
            + " FROM ops_file_summary s CROSS JOIN ops_binding_content w ON w.file_rid=s.file_rid AND w.version=s.version"
              " CROSS JOIN ops_file_placement p ON p.file_rid=s.file_rid CROSS JOIN ops_file_root r ON r.root=p.root"
              " CROSS JOIN identity i ON i.rid=s.file_rid"
              " WHERE w.file_device IS NOT NULL AND " + std::string(eligiblePlacement) + " AND " + std::string(availableRoot)
            + " AND NOT EXISTS (SELECT 1 FROM ops_file_summary_pending q WHERE q.file_rid=s.file_rid) ORDER BY s.file_rid");
        while (rows.next()) {
            cancel.check();
            if (!wanted(rows.text(0))) continue;
            LocalFileSummaryRow out;
            out.signature = {rows.integer(2), rows.integer(3),
                rows.null(4) ? std::nullopt : std::optional(static_cast<int>(rows.integer(4)))};
            const auto observed = storedFileWitness(rows, 9, out.signature);
            if (!observed) continue;
            const std::string path = nativeFilePath(rows.text(5), rows.text(6));
            out.fileId = rows.text(0);
            out.placementVersion = rows.integer(1);
            out.path = path;
            out.observed = *observed;
            readSummary(rows, true, out);
            visit(out);
        }
    });
}

CoreResult<void> CoreStore::visitLocalFileSummaries(const std::optional<std::vector<std::string>> &enabledRoots,
    const std::function<void(const LocalFileSummaryRow &)> &visit,
    const std::function<bool()> &cancelled,
    const std::vector<std::string> *excludedDirectories,
    const std::vector<std::string> *files) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local file browsing requires a Core schema upgrade");
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        if (enabledRoots && enabledRoots->empty()) return;

        const std::vector<std::string> *effectiveExcluded =
            excludedDirectories ? excludedDirectories : m_scopedExcludedDirectories;
        ExcludedPathFilter excluded(effectiveExcluded, &enabledRoots);

        std::vector<std::string> prefixes;
        if (enabledRoots) {
            prefixes.reserve(enabledRoots->size());
            for (const auto &root : *enabledRoots) prefixes.push_back(directoryPrefix(root));
        }
        const auto inScope = [&](std::string_view path) {
            return !enabledRoots || std::ranges::any_of(prefixes, [&](const auto &prefix) {
                return path.starts_with(prefix);
            });
        };

        const bool hasBinding = db->version > scannerSourceSchemaVersion;
        const bool hasSummaryTable = db->version >= fileSummarySchemaVersion;
        const bool hasRadioSummary = db->version >= fileSummaryRadioSchemaVersion;
        const std::string captureJoin = currentCaptureJoin(db->version);
        const std::string witnessCols = hasBinding
            ? "w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds"
            : "NULL,NULL,NULL,NULL";
        const std::string witnessJoin = hasBinding
            ? " LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version"
            : "";
        const std::string summaryCols = hasRadioSummary
            ? summaryColumns
            : (hasSummaryTable
                ? "s.file_rid,s.title,s.artist_name,s.album_artist_name,s.album_title,"
                  "s.title_sort,s.artist_sort,s.album_artist_sort,s.album_sort,"
                  "s.date,s.original_date,s.track_number,s.disc_number,s.duration_ms,"
                  "s.sample_rate_hz,s.bitrate_kbps,s.channels,s.bit_depth,s.codec,s.file_rating,"
                  "NULL,NULL,NULL,NULL"
                : "NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,"
                  "NULL,NULL,NULL,NULL");
        const std::string summaryJoin = hasSummaryTable
            ? " LEFT JOIN ops_file_summary s ON s.file_rid=c.file_rid AND s.version=c.version"
            : "";

        const std::string sql =
            "SELECT i.public_id,p.version,p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,"
            "r.absolute_path,p.relative_path,c.file_rid,c.recording,"
            + witnessCols + "," + summaryCols + ",c.observed_at=0"
            + (files ? " FROM json_each(?1) f CROSS JOIN ops_file_placement p ON p.file_rid=f.value "
                     : " FROM ops_file_placement p ")
            + "JOIN identity i ON i.rid=p.file_rid "
              "JOIN ops_file_root r ON r.root=p.root JOIN ops_file_capture c ON " + captureJoin
            + witnessJoin + summaryJoin
            + " WHERE " + std::string(eligiblePlacement) + " AND " + std::string(availableRoot);

        Query rows(db->sql, sql);
        if (files) rows.bindText(1, fileRowList(db->sql, *files));
        std::optional<Query> fallbackCapture;
        while (rows.next()) {
            cancel.check();
            const auto relPath = rows.text(6);
            const std::string fullPath = nativeFilePath(rows.text(5), relPath);
            if (!inScope(fullPath) || excluded.isPlacementFileExcluded(fullPath, relPath)) continue;

            const ScanFileSignature signature{
                rows.integer(2),
                rows.integer(3),
                rows.null(4) ? std::nullopt : std::optional(static_cast<int>(rows.integer(4)))
            };
            std::optional<ScanReadWitness> observed;
            if (!rows.null(9)) {
                observed = storedFileWitness(rows, 9, signature);
            }
            if (!observed) {
                observed = rows.integer(37) ? recordedFileWitness(rows, 2, 9) : matchingFileWitness(rows, fullPath, 2, 9);
                if (!observed) continue;
            }

            LocalFileSummaryRow out;
            out.fileId = rows.text(0);
            out.placementVersion = rows.integer(1);
            out.path = fullPath;
            out.signature = signature;
            out.observed = *observed;
            out.recording = rows.text(8);

            if (hasSummaryTable && !rows.null(13)) {
                readSummary(rows, hasRadioSummary, out);
                visit(out);
                continue;
            }

            if (!fallbackCapture) {
                fallbackCapture.emplace(db->sql,
                    "SELECT archive,archive_size,comparable FROM ops_file_capture WHERE file_rid=?1");
            }
            fallbackCapture->bindInteger(1, rows.integer(7));
            if (fallbackCapture->next()) {
                const auto comparable = fallbackCapture->bytes(2);
                const auto measurements = comparable.empty() ? musicdata::Value{} : musicdata::decodeRecord(comparable);
                const auto *duration = musicdata::get<std::uint64_t>(musicdata::member(measurements, "duration"));
                out.durationMs = duration ? static_cast<std::int64_t>(*duration) : 0;
                out.archive = fallbackCapture->bytes(0);
                out.archiveSize = fallbackCapture->integer(1);
                visit(out);
            }
            fallbackCapture->reset();
        }
    });
}

CoreResult<bool> CoreStore::hasUnbackfilledFileSummaries() const
{
    return storeResult([&]() -> bool {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < fileSummarySchemaVersion) return false;
        if (db->version >= fileSummaryPendingSchemaVersion) {
            Query row(db->sql,
                "SELECT 1 FROM ops_file_summary_pending WHERE file_rid>=-9223372036854775808 LIMIT 1");
            return row.next();
        }
        Query row(db->sql, R"(SELECT 1
            FROM ops_file_capture c
            LEFT JOIN ops_file_summary s ON s.file_rid=c.file_rid AND s.version=c.version
            WHERE s.file_rid IS NULL
            LIMIT 1)");
        return row.next();
    });
}

CoreResult<std::size_t> CoreStore::backfillFileSummaries(unsigned limit, const std::function<bool()> &cancelled)
{
    return storeResult([&]() -> std::size_t {
        if (!db || !db->writable) fail(CoreErrorCode::WrongOwner, "File summary backfill requires the selected Core writer");
        if (db->version < fileSummarySchemaVersion || limit == 0) return 0;
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();

        struct PendingSummary {
            RowId fileRid = 0;
            RowId version = 0;
            std::string path;
            std::int64_t durationMs = 0;
            std::int64_t archiveSize = 0;
            musicdata::Bytes archive;
        };
        std::vector<PendingSummary> batch;
        batch.reserve(std::min<unsigned>(limit, 1024));

        Transaction tx(db->sql);
        {
            const char *pendingSql = db->version >= fileSummaryPendingSchemaVersion
                ? R"(SELECT c.file_rid,c.version,r.absolute_path,p.relative_path,
                        c.archive,c.archive_size,c.comparable
                    FROM ops_file_summary_pending q
                    JOIN ops_file_capture c ON c.file_rid=q.file_rid
                    JOIN ops_file_placement p ON p.file_rid=c.file_rid
                    JOIN ops_file_root r ON r.root=p.root
                    LEFT JOIN ops_file_summary s ON s.file_rid=c.file_rid AND s.version=c.version
                    WHERE q.file_rid>=-9223372036854775808 AND s.file_rid IS NULL
                    ORDER BY q.file_rid
                    LIMIT ?1)"
                : R"(SELECT c.file_rid,c.version,r.absolute_path,p.relative_path,
                        c.archive,c.archive_size,c.comparable
                    FROM ops_file_capture c
                    JOIN ops_file_placement p ON p.file_rid=c.file_rid
                    JOIN ops_file_root r ON r.root=p.root
                    LEFT JOIN ops_file_summary s ON s.file_rid=c.file_rid AND s.version=c.version
                    WHERE s.file_rid IS NULL
                    ORDER BY c.file_rid
                    LIMIT ?1)";
            Query rows(db->sql, pendingSql, static_cast<RowId>(limit));
            while (rows.next()) {
                cancel.check();
                const auto raw = rows.bytes(4);
                const auto comparable = rows.bytes(6);
                const auto measurements = comparable.empty() ? musicdata::Value{} : musicdata::decodeRecord(comparable);
                const auto *duration = musicdata::get<std::uint64_t>(musicdata::member(measurements, "duration"));
                batch.push_back({
                    rows.integer(0),
                    rows.integer(1),
                    nativeFilePath(rows.text(2), rows.text(3)),
                    duration ? static_cast<std::int64_t>(*duration) : 0,
                    rows.integer(5),
                    musicdata::Bytes(raw.begin(), raw.end())
                });
            }
        }
        if (batch.empty()) return 0;

        Query upsert(db->sql, R"(INSERT INTO ops_file_summary(
                file_rid,version,title,artist_name,album_artist_name,album_title,
                title_sort,artist_sort,album_artist_sort,album_sort,
                date,original_date,track_number,disc_number,duration_ms,
                sample_rate_hz,bitrate_kbps,channels,bit_depth,codec,file_rating,
                genres,media_tags,mb_recording_id,mb_release_group_id)
            VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21,?22,?23,?24,?25)
            ON CONFLICT(file_rid) DO UPDATE SET
                version=excluded.version,title=excluded.title,artist_name=excluded.artist_name,
                album_artist_name=excluded.album_artist_name,album_title=excluded.album_title,
                title_sort=excluded.title_sort,artist_sort=excluded.artist_sort,
                album_artist_sort=excluded.album_artist_sort,album_sort=excluded.album_sort,
                date=excluded.date,original_date=excluded.original_date,
                track_number=excluded.track_number,disc_number=excluded.disc_number,
                duration_ms=excluded.duration_ms,sample_rate_hz=excluded.sample_rate_hz,
                bitrate_kbps=excluded.bitrate_kbps,channels=excluded.channels,
                bit_depth=excluded.bit_depth,codec=excluded.codec,file_rating=excluded.file_rating,
                genres=excluded.genres,media_tags=excluded.media_tags,
                mb_recording_id=excluded.mb_recording_id,mb_release_group_id=excluded.mb_release_group_id)");

        std::size_t filled = 0;
        constexpr std::int64_t maxCaptureBytes = 256 * 1024;
        for (const auto &entry : batch) {
            cancel.check();
            if (entry.archive.empty() || entry.archiveSize <= 0) continue;
            const auto decoded = MetadataBlob::decodeChecked(entry.archive, entry.archiveSize, maxCaptureBytes);
            if (!decoded) continue;
            const auto slash = entry.path.rfind('/');
            const auto base = slash == std::string::npos ? std::string_view(entry.path)
                                                         : std::string_view(entry.path).substr(slash + 1);
            const auto summary = MetadataBlob::summarizeCaptured(*decoded, base);
            const auto bindStr = [&](int col, const std::string &value) {
                upsert.bindText(col, value);
            };
            upsert.bindInteger(1, entry.fileRid);
            upsert.bindInteger(2, entry.version);
            bindStr(3, summary.title);
            bindStr(4, summary.artistName);
            bindStr(5, summary.albumArtistName);
            bindStr(6, summary.albumTitle);
            bindStr(7, summary.titleSort);
            bindStr(8, summary.artistSort);
            bindStr(9, summary.albumArtistSort);
            bindStr(10, summary.albumSort);
            bindStr(11, summary.date);
            bindStr(12, summary.originalDate);
            upsert.bindInteger(13, static_cast<RowId>(summary.trackNumber));
            upsert.bindInteger(14, static_cast<RowId>(summary.discNumber));
            upsert.bindInteger(15, static_cast<RowId>(entry.durationMs));
            upsert.bindInteger(16, static_cast<RowId>(summary.sampleRateHz));
            upsert.bindInteger(17, static_cast<RowId>(summary.bitrateKbps));
            upsert.bindInteger(18, static_cast<RowId>(summary.channels));
            upsert.bindInteger(19, static_cast<RowId>(summary.bitDepth));
            bindStr(20, summary.codec);
            upsert.bindInteger(21, static_cast<RowId>(summary.rating0To100));
            const std::string genresJoined = joinUnitSeparated(summary.foldedGenres);
            const std::string mediaJoined = joinUnitSeparated(summary.mediaTags);
            upsert.bindText(22, genresJoined);
            upsert.bindText(23, mediaJoined);
            bindStr(24, summary.mbRecordingId);
            bindStr(25, summary.mbReleaseGroupId);
            upsert.next();
            upsert.reset();
            ++filled;
        }
        if (filled > 0) tx.commit();
        return filled;
    });
}

CoreResult<std::string> CoreStore::currentObservedRecordingForPath(std::string_view path) const
{
    return storeResult([&]() -> std::string {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion) return {};
        checkScanPath(path, true);
        const auto fileSql = directoryFileSql(db->version);
        const auto select = "SELECT p.byte_size,p.mtime_seconds,p.mtime_nanoseconds," + directoryWitnessColumns(db->version)
            + R"(,c.recording,c.file_rid FROM ops_file_root r
            CROSS JOIN ops_file_placement p ON p.root=r.root
            JOIN ops_file_capture c ON )" + fileSql.captureJoin
            + " WHERE r.absolute_path=?1 AND p.relative_path=?2 AND " + std::string(eligiblePlacement)
            + " AND " + std::string(availableRoot);
        for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
            Query row(db->sql, select, path.substr(0, slash ? slash : 1), path.substr(slash + 1));
            if (row.next() && matchingFileWitness(row, path, 0, 3)) {
                const std::string recording(row.text(7));
                return db->version < bindingSchemaVersion ? recording
                    : detail::standingRecording(db->sql, row.integer(8), recording);
            }
        }
        return {};
    });
}

CoreResult<void> CoreStore::visitCapturedLocalFile(std::string_view path, const std::optional<ScanReadWitness> &expected,
    const std::function<void(const LocalDirectoryFile &)> &visit,
    const std::optional<ScanReadWitness> &observedLive) const
{
    return storeResult([&] {
        if (!db || db->version < bindingSchemaVersion) return;
        checkScanPath(path, true);
        // Only a reset statement stays with the connection. A visitor that
        // re-enters this read prepares its own, and a throwing visitor discards
        // the one in use.
        auto statement = std::move(db->capturedFileLookup);
        if (!statement || db->capturedFileVersion != db->version) {
            const auto fileSql = directoryFileSql(db->version);
            const auto select = fileSql.columns + R"(FROM ops_file_root r
                CROSS JOIN ops_file_placement p ON p.root=r.root
                JOIN identity i ON i.rid=p.file_rid JOIN ops_file_capture c ON )" + fileSql.captureJoin
                + " WHERE r.absolute_path=?1 AND p.relative_path=?2 AND c.archive_size>0 AND "
                + std::string(eligiblePlacement) + " AND " + std::string(availableRoot);
            statement = std::make_unique<Query>(db->sql, select);
        }
        auto &row = *statement;
        bool found = false;
        for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
            row.bindText(1, path.substr(0, slash ? slash : 1));
            row.bindText(2, path.substr(slash + 1));
            if (row.next() && !row.text(14).empty()) {
                visitDirectoryFile(row, path, [&](const LocalDirectoryFile &file) {
                    if (expected && !scanWitnessMatchesPersisted(*expected, file.observed)) return;
                    if (!row.integer(15)
                        && !scanWitnessMatchesPersisted(storedFileWitness(row, 10, file.observed.signature), file.observed)) return;
                    found = true;
                    visit(file);
                }, observedLive);
            }
            row.reset();
            if (found) break;
        }
        db->capturedFileVersion = db->version;
        db->capturedFileLookup = std::move(statement);
    });
}

CoreResult<std::optional<CoreQueueDocument>> CoreStore::currentQueue() const
{
    return storeResult([&]() -> std::optional<CoreQueueDocument> {
        if (!db || db->version < queueSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Queue store is unavailable");
        auto documents = readQueues(db->sql, "current", {}, db->version >= privateDerivedIndexSchemaVersion);
        if (documents.empty()) return std::nullopt;
        return std::move(documents.front());
    });
}

CoreResult<std::optional<std::vector<CorePlaylistOccurrence>>> CoreStore::currentQueuePage(
    std::int64_t firstPlace, unsigned limit) const
{
    return storeResult([&]() -> std::optional<std::vector<CorePlaylistOccurrence>> {
        if (!db || db->version < queueSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Queue store is unavailable");
        if (firstPlace < 0 || limit == 0 || limit > 129)
            fail(CoreErrorCode::Rejected, "Invalid queue read window");
        Query queue(db->sql, "SELECT playlist_rid FROM ops_queue_doc WHERE role='current' AND retired=0");
        if (!queue.next()) return std::nullopt;
        const bool hasHints = db->version >= privateDerivedIndexSchemaVersion;
        Query rows(db->sql, hasHints
                ? R"(SELECT o.occurrence_rid,o.place,o.body,h.body FROM occurrence o
                    LEFT JOIN ops_queue_occurrence_hint h ON h.occurrence_rid=o.occurrence_rid
                    WHERE o.playlist_rid=?1 AND o.current=1 AND o.place>=?2 ORDER BY o.place LIMIT ?3)"
                : R"(SELECT occurrence_rid,place,body,NULL FROM occurrence
                    WHERE playlist_rid=?1 AND current=1 AND place>=?2 ORDER BY place LIMIT ?3)",
            queue.integer(0), firstPlace, static_cast<RowId>(limit));
        std::vector<CorePlaylistOccurrence> page;
        while (rows.next()) {
            if (db->readCancelled && db->readCancelled()) fail(CoreErrorCode::Cancelled, "Core read was cancelled");
            const auto body = rows.bytes(2);
            const auto hints = rows.bytes(3);
            if (body.size() > 64 * 1024 || hints.size() > 64 * 1024)
                fail(CoreErrorCode::ResourceRefused, "Queue occurrence exceeds the projection limit");
            page.push_back({rows.integer(0), rows.integer(1), musicdata::decodeRecord(body, 256 * 1024),
                hints.empty() ? musicdata::Value{} : musicdata::decodeRecord(hints, 256 * 1024)});
        }
        return page;
    });
}

CoreResult<std::vector<CoreQueueSummary>> CoreStore::savedQueueSummaries() const
{
    return storeResult([&] {
        if (!db || db->version < queueSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Queue store is unavailable");
        Query rows(db->sql, R"(SELECT i.public_id,q.role,q.queue_key,q.name,q.source_kind,q.source_name,
            q.saved_at,q.current_index,
            (SELECT count(*) FROM occurrence o WHERE o.playlist_rid=q.playlist_rid AND o.current=1)
            FROM ops_queue_doc q JOIN identity i ON i.rid=q.playlist_rid
            WHERE q.retired=0 AND q.role IN ('saved','auto','radio')
            ORDER BY q.saved_at DESC,q.ring_seq DESC,q.playlist_rid DESC)");
        std::vector<CoreQueueSummary> result;
        while (rows.next()) {
            const auto text = [&](int column) { return std::string(rows.text(column)); };
            result.push_back({text(0), text(1), text(2), text(3), text(4), text(5),
                rows.integer(6), rows.integer(7), rows.integer(8)});
        }
        return result;
    });
}

CoreResult<std::vector<CoreQueueDocument>> CoreStore::savedQueues() const
{
    return storeResult([&] {
        if (!db || db->version < queueSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Queue store is unavailable");
        return readQueues(db->sql, {}, {}, db->version >= privateDerivedIndexSchemaVersion);
    });
}

CoreResult<std::optional<CoreQueueDocument>> CoreStore::queueDocument(std::string_view keyOrId) const
{
    return storeResult([&]() -> std::optional<CoreQueueDocument> {
        if (!db || db->version < queueSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Queue store is unavailable");
        if (keyOrId.empty()) return std::nullopt;
        auto documents = readQueues(db->sql, {}, keyOrId, db->version >= privateDerivedIndexSchemaVersion);
        if (documents.empty()) return std::nullopt;
        return std::move(documents.front());
    });
}

CoreResult<std::vector<CorePlaylist>> CoreStore::playlists() const
{
    return storeResult([&] {
        if (!db || db->version < playlistSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Playlist store is unavailable");
        Query rows(db->sql, R"(SELECT p.playlist_rid,p.header,
            (SELECT count(*) FROM occurrence o WHERE o.playlist_rid=p.playlist_rid AND o.current=1)
            FROM playlist p WHERE p.retired=0 AND p.kind='playlist' ORDER BY p.updated_at DESC,p.playlist_rid DESC)");
        std::vector<CorePlaylist> result;
        while (rows.next()) result.push_back({rows.integer(0), musicdata::decodeRecord(rows.bytes(1)), rows.integer(2)});
        return result;
    });
}

CoreResult<std::optional<CorePlaylist>> CoreStore::playlist(std::string_view id) const
{
    return storeResult([&]() -> std::optional<CorePlaylist> {
        if (!db || db->version < playlistSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Playlist store is unavailable");
        checkIdentity(id, "playlist");
        Query row(db->sql, R"(SELECT p.playlist_rid,p.header,
            (SELECT count(*) FROM occurrence o WHERE o.playlist_rid=p.playlist_rid AND o.current=1)
            FROM identity i JOIN playlist p ON p.playlist_rid=i.rid
            WHERE i.public_id=?1 AND p.retired=0 AND p.kind='playlist')", id);
        if (!row.next()) return std::nullopt;
        return CorePlaylist{row.integer(0), musicdata::decodeRecord(row.bytes(1)), row.integer(2)};
    });
}

CoreResult<std::vector<CorePlaylistOccurrence>> CoreStore::playlistOccurrences(std::string_view id) const
{
    return storeResult([&] {
        if (!db || db->version < playlistSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Playlist store is unavailable");
        checkIdentity(id, "playlist");
        Query rows(db->sql, R"(SELECT o.occurrence_rid,o.place,o.body
            FROM identity i JOIN playlist p ON p.playlist_rid=i.rid JOIN occurrence o ON o.playlist_rid=p.playlist_rid
            WHERE i.public_id=?1 AND p.kind='playlist' AND p.retired=0 AND o.current=1 ORDER BY o.place)", id);
        std::vector<CorePlaylistOccurrence> result;
        while (rows.next()) result.push_back({rows.integer(0), rows.integer(1), musicdata::decodeRecord(rows.bytes(2))});
        return result;
    });
}

CoreResult<void> CoreStore::visitPlaylistEditorRows(std::string_view id,
    const std::function<void(const PlaylistEditorRow &)> &visit,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db || db->version < playlistSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Playlist store is unavailable");
        checkIdentity(id, "playlist");
        DirectoryReadCancellation cancel(db->sql, cancelled);
        const auto installation = readInstallation(db->sql);
        const auto listenerRid = identityRow(db->sql, installation.listener);

        struct RawOccurrence {
            RowId row = 0;
            RowId place = 0;
            musicdata::Bytes body;
        };
        std::vector<RawOccurrence> occurrences;
        RowId playlistRid = 0;
        {
            Query rows(db->sql, R"(SELECT o.occurrence_rid,o.place,o.body,p.playlist_rid
                FROM identity i JOIN playlist p ON p.playlist_rid=i.rid JOIN occurrence o ON o.playlist_rid=p.playlist_rid
                WHERE i.public_id=?1 AND p.kind='playlist' AND p.retired=0 AND o.current=1 ORDER BY o.place)", id);
            while (rows.next()) {
                cancel.check();
                if (playlistRid == 0) playlistRid = rows.integer(3);
                const auto body = rows.bytes(2);
                occurrences.push_back({rows.integer(0), rows.integer(1), musicdata::Bytes(body.begin(), body.end())});
            }
        }
        if (occurrences.empty()) return;

        // Conflicting legacy observations remain available for export. Neither is an editor default.
        std::unordered_map<RowId, musicdata::Bytes> legacyMatches;
        {
            Query rows(db->sql, R"(SELECT o.occurrence_rid,r.body
                FROM occurrence o
                JOIN evidence e ON e.subject_rid=o.occurrence_rid AND e.kind=?2
                JOIN record r ON r.rid=e.rid
                WHERE o.playlist_rid=?1 AND o.current=1
                GROUP BY o.occurrence_rid
                HAVING count(*)=1)", playlistRid, legacyPlaylistMatchKind);
            while (rows.next()) {
                cancel.check();
                const auto raw = rows.bytes(1);
                legacyMatches.emplace(rows.integer(0), musicdata::Bytes(raw.begin(), raw.end()));
            }
        }

        std::unordered_map<RowId, musicdata::Bytes> editorMetadata;
        {
            Query rows(db->sql, R"(SELECT o.occurrence_rid,r.body
                FROM occurrence o
                JOIN evidence e ON e.subject_rid=o.occurrence_rid AND e.kind=?2
                JOIN record r ON r.rid=e.rid
                WHERE o.playlist_rid=?1 AND o.current=1
                ORDER BY o.occurrence_rid,e.rid DESC)", playlistRid, playlistItemMetadataKind);
            while (rows.next()) {
                cancel.check();
                const RowId occRid = rows.integer(0);
                if (editorMetadata.contains(occRid)) continue;
                const auto raw = rows.bytes(1);
                editorMetadata.emplace(occRid, musicdata::Bytes(raw.begin(), raw.end()));
            }
        }

        std::unordered_map<RowId, std::string> comments;
        if (listenerRid) {
            Query rows(db->sql, R"(SELECT o.occurrence_rid,r.body
                FROM occurrence o
                JOIN annotation_key k ON k.listener_rid=?2 AND k.subject_rid=o.occurrence_rid AND k.kind='comment/1'
                JOIN annotation_head h ON h.k=k.k
                JOIN annotation a ON a.rid=h.rid
                JOIN record r ON r.rid=a.rid
                WHERE o.playlist_rid=?1 AND o.current=1
                ORDER BY o.occurrence_rid, CASE WHEN a.state='set' THEN 0 ELSE 1 END, a.rid DESC)",
                playlistRid, *listenerRid);
            while (rows.next()) {
                cancel.check();
                const RowId occRid = rows.integer(0);
                if (comments.contains(occRid)) continue;
                const auto ann = musicdata::decodeRecord(rows.bytes(1));
                if (musicdata::textMember(ann, "state") == "set")
                    comments.emplace(occRid, std::string(musicdata::textMember(ann, "value")));
                else
                    comments.emplace(occRid, std::string{});
            }
        }

        for (const auto &occ : occurrences) {
            cancel.check();
            const auto legacyIt = legacyMatches.find(occ.row);
            const auto metaIt = editorMetadata.find(occ.row);
            const auto commentIt = comments.find(occ.row);
            visit(PlaylistEditorRow{
                occ.row,
                occ.place,
                occ.body,
                legacyIt != legacyMatches.end() ? musicdata::ByteView(legacyIt->second) : musicdata::ByteView{},
                metaIt != editorMetadata.end() ? musicdata::ByteView(metaIt->second) : musicdata::ByteView{},
                commentIt != comments.end() ? std::optional<std::string_view>(commentIt->second) : std::nullopt,
            });
        }
    });
}

CoreResult<std::vector<std::pair<musicdata::RecordKind, musicdata::Value>>> CoreStore::playlistHistory(std::string_view id) const
{
    return storeResult([&] {
        if (!db || db->version < playlistSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Playlist store is unavailable");
        checkIdentity(id, "playlist");
        Query rows(db->sql, R"(SELECT h.kind,h.body FROM identity i JOIN playlist_history h ON h.playlist_rid=i.rid
            WHERE i.public_id=?1 ORDER BY h.seq)", id);
        std::vector<std::pair<musicdata::RecordKind, musicdata::Value>> result;
        while (rows.next()) result.emplace_back(musicdata::recordKind(rows.text(0)), musicdata::decodeRecord(rows.bytes(1)));
        return result;
    });
}

CoreResult<std::string> CoreStore::resolvePlaylistRecording(std::string_view recording, std::string_view boundSource,
    const std::optional<std::vector<std::string>> &enabledRoots,
    const std::function<void(const LocalDirectoryFile &)> &visit, const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db || db->version < playlistSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Playlist store is unavailable");
        const auto &sql = db->sql;
        GraphBudget budget(cancelled);
        const auto group = readCanonical(sql, AliasRelation::SameAs, recording, GraphTrust{}, budget);
        const auto fileSql = directoryFileSql(db->version);
        const auto base = fileSql.columns + R"(,r.absolute_path
            FROM ops_file_capture c JOIN ops_file_placement p ON )" + fileSql.captureJoin + R"(
            JOIN ops_file_root r ON r.root=p.root JOIN identity i ON i.rid=p.file_rid
            WHERE )" + std::string(eligiblePlacement) + " AND " + std::string(availableRoot);
        const auto visitCandidate = [&](const Query &row) {
            const auto path = nativeFilePath(row.text(16), row.text(0));
            if (enabledRoots && std::ranges::none_of(*enabledRoots, [&](const auto &root) {
                return path.starts_with(directoryPrefix(root));
            })) return false;
            bool found = false;
            visitDirectoryFile(row, path, [&](const LocalDirectoryFile &file) {
                found = true;
                visit(file);
            });
            return found;
        };
        const auto sources = readSourceGroup(sql, group.canonical);
        const auto visitBound = [&](std::string_view id) {
            Query row(sql, base + " AND i.public_id=?1", id);
            if (!row.next()) return false;
            const bool accepted = sources && std::ranges::any_of(sources->sources, [&](const auto &source) {
                return source.accepted.id == id && std::holds_alternative<LocalSourceAddress>(source.address);
            });
            return (accepted || std::ranges::binary_search(group.members, row.text(14))) && visitCandidate(row);
        };
        if (boundSource.starts_with("file_") && visitBound(boundSource)) return group.canonical;
        if (sources) {
            for (const auto &source : sources->sources) {
                budget.step();
                if (source.accepted.id != boundSource && std::holds_alternative<LocalSourceAddress>(source.address)
                    && visitBound(source.accepted.id)) return group.canonical;
            }
        }
        for (const auto &member : group.members) {
            Query rows(sql, base + " AND c.recording=?1 ORDER BY i.public_id", member);
            while (rows.next()) {
                budget.step();
                if (rows.text(1) != boundSource && visitCandidate(rows)) return group.canonical;
            }
        }
        if (db->version >= adHocFileSchemaVersion) {
            const auto visitBoundAdHoc = [&](std::string_view id) {
                Query row(sql, std::string(adHocFileColumns) + "WHERE i.public_id=?1", id);
                if (!row.next()) return false;
                const bool accepted = sources && std::ranges::any_of(sources->sources, [&](const auto &source) {
                    return source.accepted.id == id && std::holds_alternative<LocalSourceAddress>(source.address);
                });
                return (accepted || std::ranges::binary_search(group.members, row.text(13)))
                    && visitAdHocFileRow(row, visit);
            };
            if (boundSource.starts_with("file_") && visitBoundAdHoc(boundSource)) return group.canonical;
            if (sources) {
                for (const auto &source : sources->sources) {
                    budget.step();
                    if (source.accepted.id != boundSource && std::holds_alternative<LocalSourceAddress>(source.address)
                        && visitBoundAdHoc(source.accepted.id)) return group.canonical;
                }
            }
            for (const auto &member : group.members) {
                Query rows(sql, std::string(adHocFileColumns) + "WHERE a.recording=?1 ORDER BY i.public_id", member);
                while (rows.next()) {
                    budget.step();
                    if (rows.text(1) != boundSource && visitAdHocFileRow(rows, visit)) return group.canonical;
                }
            }
        }
        return group.canonical;
    });
}

namespace {

constexpr std::string_view subjectRowSql = R"(SELECT i.rid,a.canon_rid
    FROM identity i
    LEFT JOIN alias a ON a.relation='same-as' AND a.member_rid=i.rid
    WHERE i.public_id=?1)";

// Null when the store holds no such identity.
const CoreStore::ResolvedSubject *readSubjectRow(Query &lookup, CoreStore::ResolvedSubjects &known, std::string_view id)
{
    if (const auto it = known.find(id); it != known.end()) return &it->second;
    lookup.bindText(1, id);
    std::optional<CoreStore::ResolvedSubject> found;
    if (lookup.next()) {
        found.emplace();
        found->row = lookup.integer(0);
        if (!lookup.null(1)) found->canonical = lookup.integer(1);
    }
    lookup.reset();
    return found ? &known.emplace(std::string(id), *found).first->second : nullptr;
}

struct SubjectVisits {
    std::vector<const CoreStore::ResolvedSubject *> rows; // By subject index. Null when unknown.
    std::vector<std::size_t> order;                       // Subject indexes by ascending row.
};

// Public IDs are random and annotation keys follow row IDs, so each index is
// walked in its own order. A small page cache then rarely rereads a page.
SubjectVisits subjectVisits(const Database &db, std::span<const std::string> subjects,
    CoreStore::ResolvedSubjects &known, const DirectoryReadCancellation &cancel)
{
    SubjectVisits visits;
    visits.rows.resize(subjects.size());
    visits.order.resize(subjects.size());
    std::iota(visits.order.begin(), visits.order.end(), std::size_t{0});
    std::ranges::sort(visits.order, {}, [&](std::size_t i) { return std::string_view(subjects[i]); });
    Query lookup(db, subjectRowSql);
    for (const auto i : visits.order) {
        cancel.check();
        visits.rows[i] = readSubjectRow(lookup, known, subjects[i]);
    }
    std::ranges::sort(visits.order, {}, [&](std::size_t i) {
        return std::pair(visits.rows[i] ? visits.rows[i]->row : std::int64_t{0}, i);
    });
    return visits;
}

// Same-as groups under installation trust, each read once per snapshot.
class RecordingGroups {
public:
    RecordingGroups(const Database &database, GraphBudget &graphBudget, CoreStore::ResolvedSubjects *known)
        : m_db(database), m_budget(graphBudget), m_subjects(known ? *known : m_ownSubjects),
          m_lookup(database, subjectRowSql)
    {
    }
    RecordingGroups(const RecordingGroups &) = delete;
    RecordingGroups &operator=(const RecordingGroups &) = delete;

    // Reads the identity rows in index order. Invalid IDs are reported by resolve().
    void prefetch(std::vector<std::string_view> recordings, const DirectoryReadCancellation &cancel)
    {
        std::ranges::sort(recordings);
        const auto repeated = std::ranges::unique(recordings);
        recordings.erase(repeated.begin(), repeated.end());
        for (const auto recording : recordings) {
            cancel.check();
            (void)row(recording);
        }
    }

    const CoreStore::ResolvedSubject *row(std::string_view recording)
    {
        return readSubjectRow(m_lookup, m_subjects, recording);
    }

    const AliasGroup &resolve(std::string_view recording)
    {
        if (const auto it = m_byMember.find(recording); it != m_byMember.end()) return *it->second;
        checkIdentity(recording);
        if (!coreCatalogueOwnerKind(musicdata::prefix(recording)))
            fail(CoreErrorCode::WrongOwner, "Identity is outside Core catalogue alias scope");
        const auto *subject = row(recording);
        if (!subject || !subject->canonical) {
            auto group = std::make_shared<AliasGroup>(AliasGroup{std::string(recording), {std::string(recording)}, {}});
            return *m_byMember.emplace(std::string(recording), std::move(group)).first->second;
        }
        const RowId canonRid = *subject->canonical;
        if (const auto it = m_byCanonRid.find(canonRid); it != m_byCanonRid.end()) {
            m_byMember.emplace(std::string(recording), it->second);
            return *it->second;
        }
        auto group = std::make_shared<AliasGroup>(
            readCanonical(m_db, AliasRelation::SameAs, recording, GraphTrust{}, m_budget));
        m_byCanonRid.emplace(canonRid, group);
        for (const auto &member : group->members) m_byMember.emplace(member, group);
        return *group;
    }

private:
    const Database &m_db;
    GraphBudget &m_budget;
    CoreStore::ResolvedSubjects m_ownSubjects;
    CoreStore::ResolvedSubjects &m_subjects;
    Query m_lookup;
    std::map<std::string, std::shared_ptr<const AliasGroup>, std::less<>> m_byMember;
    std::map<RowId, std::shared_ptr<const AliasGroup>> m_byCanonRid;
};

} // namespace

CoreResult<std::vector<std::string>> CoreStore::canonicalRecordings(std::span<const std::string> recordings,
    const std::function<bool()> &cancelled, ResolvedSubjects *known) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        std::vector<std::string> result;
        if (recordings.empty()) return result;
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        GraphBudget budget(cancelled);
        RecordingGroups groups(db->sql, budget, known);
        groups.prefetch(std::vector<std::string_view>(recordings.begin(), recordings.end()), cancel);
        result.reserve(recordings.size());
        for (const auto &recording : recordings) {
            cancel.check();
            result.push_back(groups.resolve(recording).canonical);
        }
        return result;
    });
}

CoreResult<void> CoreStore::resolvePlaylistRecordings(std::span<const PlaylistRecordingQuery> queries,
    const std::optional<std::vector<std::string>> &enabledRoots,
    const std::function<void(std::size_t index, std::string_view canonical,
        const LocalFileSummaryRow *summary, const LocalDirectoryFile *adHoc)> &visit,
    const std::function<bool()> &cancelled, ResolvedSubjects *known, FileCheck check) const
{
    return storeResult([&] {
        if (!db || db->version < playlistSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Playlist store is unavailable");
        if (queries.empty()) return;
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();

        const auto &sql = db->sql;
        GraphBudget budget(cancelled);
        std::vector<std::string> prefixes;
        if (enabledRoots) {
            prefixes.reserve(enabledRoots->size());
            for (const auto &root : *enabledRoots) prefixes.push_back(directoryPrefix(root));
        }
        const auto inScope = [&](std::string_view path) {
            return !enabledRoots || std::ranges::any_of(prefixes, [&](const auto &prefix) {
                return path.starts_with(prefix);
            });
        };

        const bool hasBinding = db->version > scannerSourceSchemaVersion;
        const bool hasSummaryTable = db->version >= fileSummarySchemaVersion;
        const bool hasRadioSummary = db->version >= fileSummaryRadioSchemaVersion;
        const std::string captureJoin = currentCaptureJoin(db->version);
        const std::string witnessCols = hasBinding
            ? "w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds"
            : "NULL,NULL,NULL,NULL";
        const std::string witnessJoin = hasBinding
            ? " LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version"
            : "";
        const std::string summaryCols = hasRadioSummary
            ? summaryColumns
            : (hasSummaryTable
                ? "s.file_rid,s.title,s.artist_name,s.album_artist_name,s.album_title,"
                  "s.title_sort,s.artist_sort,s.album_artist_sort,s.album_sort,"
                  "s.date,s.original_date,s.track_number,s.disc_number,s.duration_ms,"
                  "s.sample_rate_hz,s.bitrate_kbps,s.channels,s.bit_depth,s.codec,s.file_rating,"
                  "NULL,NULL,NULL,NULL"
                : "NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,"
                  "NULL,NULL,NULL,NULL");
        const std::string summaryJoin = hasSummaryTable
            ? " LEFT JOIN ops_file_summary s ON s.file_rid=c.file_rid AND s.version=c.version"
            : "";
        // Column 0 is the file's public ID in every managed-file statement.
        const std::string fileCols =
            ",p.version,p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,"
            "r.absolute_path,p.relative_path,c.file_rid,c.recording,"
            + witnessCols + "," + summaryCols;

        RecordingGroups groups(sql, budget, known);
        Query lookupFile(sql, "SELECT rid FROM identity WHERE public_id=?1");
        // ?2 repeats the ID that selected the row, which spares its identity page.
        Query byFileRow(sql, "SELECT ?2" + fileCols
            + " FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root "
              "JOIN ops_file_capture c ON " + captureJoin
            + witnessJoin + summaryJoin
            + " WHERE p.file_rid=?1 AND " + std::string(eligiblePlacement) + " AND " + std::string(availableRoot));
        std::optional<Query> sourceGroup;
        std::optional<Query> byRecording;
        std::optional<Query> fallbackCapture;
        std::optional<Query> adHocById;
        std::optional<Query> adHocByRecording;

        std::map<std::string, std::optional<IndexedRecordingSources>, std::less<>> sourceGroups;
        std::map<std::string, std::optional<RowId>, std::less<>> fileRows;

        const auto fileRow = [&](std::string_view fileId) -> std::optional<RowId> {
            if (const auto it = fileRows.find(fileId); it != fileRows.end()) return it->second;
            lookupFile.bindText(1, fileId);
            std::optional<RowId> row;
            if (lookupFile.next()) row = lookupFile.integer(0);
            lookupFile.reset();
            fileRows.emplace(std::string(fileId), row);
            return row;
        };

        const auto loadSourceGroup = [&](const std::string &canonical) -> const std::optional<IndexedRecordingSources> & {
            if (const auto it = sourceGroups.find(canonical); it != sourceGroups.end()) return it->second;
            if (!sourceGroup) sourceGroup.emplace(sql, sourceGroupSql);
            return sourceGroups.emplace(canonical, readSourceGroup(*sourceGroup, canonical)).first->second;
        };

        // Queries that share a recording and a bound source share one answer.
        std::span<const std::size_t> indexes;
        const auto deliver = [&](std::string_view canonical, const LocalFileSummaryRow *summary,
            const LocalDirectoryFile *adHoc) {
            for (const auto index : indexes) visit(index, canonical, summary, adHoc);
        };

        const auto emitManagedRow = [&](std::string_view canonical, const Query &row) -> bool {
            const std::string fullPath = nativeFilePath(row.text(5), row.text(6));
            if (!inScope(fullPath)) return false;
            const auto live = matchingFileWitness(row, fullPath, 2, 9,
                check == FileCheck::Recorded ? std::optional(recordedFileWitness(row, 2, 9)) : std::nullopt);
            if (!live) return false;

            LocalFileSummaryRow out;
            out.fileId = row.text(0);
            out.placementVersion = row.integer(1);
            out.path = fullPath;
            out.signature = {
                row.integer(2),
                row.integer(3),
                row.null(4) ? std::nullopt : std::optional(static_cast<int>(row.integer(4)))
            };
            out.observed = *live;
            out.recording = row.text(8);

            if (hasSummaryTable && !row.null(13)) {
                out.hasSummary = true;
                out.title = row.text(14);
                out.artistName = row.text(15);
                out.albumArtistName = row.text(16);
                out.albumTitle = row.text(17);
                out.titleSort = row.text(18);
                out.artistSort = row.text(19);
                out.albumArtistSort = row.text(20);
                out.albumSort = row.text(21);
                out.date = row.text(22);
                out.originalDate = row.text(23);
                out.trackNumber = static_cast<int>(row.integer(24));
                out.discNumber = static_cast<int>(row.integer(25));
                out.durationMs = row.integer(26);
                out.sampleRateHz = static_cast<int>(row.integer(27));
                out.bitrateKbps = static_cast<int>(row.integer(28));
                out.channels = static_cast<int>(row.integer(29));
                out.bitDepth = static_cast<int>(row.integer(30));
                out.codec = row.text(31);
                out.fileRating = static_cast<int>(row.integer(32));
                if (hasRadioSummary) {
                    out.hasRadioSummary = true;
                    out.genres = row.text(33);
                    out.mediaTags = row.text(34);
                    out.mbRecordingId = row.text(35);
                    out.mbReleaseGroupId = row.text(36);
                }
                deliver(canonical, &out, nullptr);
                return true;
            }

            if (!fallbackCapture) {
                fallbackCapture.emplace(sql,
                    "SELECT archive,archive_size,comparable FROM ops_file_capture WHERE file_rid=?1");
            }
            fallbackCapture->bindInteger(1, row.integer(7));
            bool ok = false;
            if (fallbackCapture->next()) {
                const auto comparable = fallbackCapture->bytes(2);
                const auto measurements = comparable.empty() ? musicdata::Value{} : musicdata::decodeRecord(comparable);
                const auto *duration = musicdata::get<std::uint64_t>(musicdata::member(measurements, "duration"));
                out.durationMs = duration ? static_cast<std::int64_t>(*duration) : 0;
                out.archive = fallbackCapture->bytes(0);
                out.archiveSize = fallbackCapture->integer(1);
                deliver(canonical, &out, nullptr);
                ok = true;
            }
            fallbackCapture->reset();
            return ok;
        };

        // Identity rows are found through a random public ID, while placements,
        // captures and summaries follow the file row. Read each in its own order
        // so that the small page cache keeps neighbouring rows.
        std::vector<std::size_t> order(queries.size());
        {
            std::vector<std::string_view> recordings;
            std::vector<std::string_view> files;
            recordings.reserve(queries.size());
            files.reserve(queries.size());
            for (const auto &query : queries) {
                recordings.push_back(query.recording);
                if (query.boundSource.starts_with("file_")) files.push_back(query.boundSource);
            }
            groups.prefetch(std::move(recordings), cancel);
            std::ranges::sort(files);
            for (const auto file : files) {
                cancel.check();
                (void)fileRow(file);
            }

            constexpr RowId unplaced = std::numeric_limits<RowId>::max();
            std::vector<std::pair<RowId, RowId>> places;
            places.reserve(queries.size());
            for (const auto &query : queries) {
                const auto file = query.boundSource.starts_with("file_")
                    ? fileRow(query.boundSource) : std::optional<RowId>{};
                const auto *subject = groups.row(query.recording);
                places.emplace_back(file.value_or(unplaced), subject ? RowId{subject->row} : unplaced);
            }
            std::iota(order.begin(), order.end(), std::size_t{0});
            std::ranges::sort(order, {}, [&](std::size_t i) {
                return std::tuple(places[i], queries[i].recording, queries[i].boundSource, i);
            });
        }

        for (std::size_t first = 0, next = 0; first < order.size(); first = next) {
            cancel.check();
            const auto recording = queries[order[first]].recording;
            const auto boundSource = queries[order[first]].boundSource;
            for (next = first + 1; next < order.size(); ++next) {
                const auto &query = queries[order[next]];
                if (query.recording != recording || query.boundSource != boundSource) break;
            }
            indexes = std::span<const std::size_t>(order).subspan(first, next - first);
            const auto &group = groups.resolve(recording);

            bool matched = false;
            const std::optional<IndexedRecordingSources> *loadedSources = nullptr;
            const auto getSources = [&]() -> const std::optional<IndexedRecordingSources> & {
                if (!loadedSources) loadedSources = &loadSourceGroup(group.canonical);
                return *loadedSources;
            };

            const auto tryManagedFileId = [&](std::string_view fileId, bool alreadyAccepted) -> bool {
                const auto file = fileRow(fileId);
                if (!file) return false;
                byFileRow.bindInteger(1, *file);
                byFileRow.bindText(2, fileId);
                bool hit = false;
                if (byFileRow.next()) {
                    const bool inMembers = std::ranges::binary_search(group.members, byFileRow.text(8));
                    bool allowed = alreadyAccepted || inMembers;
                    if (!allowed) {
                        const auto &sources = getSources();
                        allowed = sources && std::ranges::any_of(sources->sources, [&](const auto &source) {
                            return source.accepted.id == fileId
                                && std::holds_alternative<LocalSourceAddress>(source.address);
                        });
                    }
                    if (allowed) hit = emitManagedRow(group.canonical, byFileRow);
                }
                byFileRow.reset();
                return hit;
            };

            if (boundSource.starts_with("file_") && tryManagedFileId(boundSource, false)) {
                continue;
            }

            const auto &sources = getSources();
            if (sources) {
                for (const auto &source : sources->sources) {
                    cancel.check();
                    if (source.accepted.id != boundSource
                        && std::holds_alternative<LocalSourceAddress>(source.address)
                        && tryManagedFileId(source.accepted.id, true)) {
                        matched = true;
                        break;
                    }
                }
            }
            if (matched) continue;

            for (const auto &member : group.members) {
                cancel.check();
                if (!byRecording) {
                    byRecording.emplace(sql, "SELECT i.public_id" + fileCols
                        + " FROM ops_file_capture c JOIN ops_file_placement p ON " + captureJoin
                        + " JOIN ops_file_root r ON r.root=p.root JOIN identity i ON i.rid=p.file_rid"
                        + witnessJoin + summaryJoin
                        + " WHERE c.recording=?1 AND " + std::string(eligiblePlacement)
                        + " AND " + std::string(availableRoot) + " ORDER BY i.public_id");
                }
                byRecording->bindText(1, member);
                while (byRecording->next()) {
                    cancel.check();
                    if (byRecording->text(0) != boundSource && emitManagedRow(group.canonical, *byRecording)) {
                        matched = true;
                        break;
                    }
                }
                byRecording->reset();
                if (matched) break;
            }
            if (matched) continue;

            if (db->version >= adHocFileSchemaVersion) {
                const auto emitAdHoc = [&](const LocalDirectoryFile &file) {
                    deliver(group.canonical, nullptr, &file);
                };
                const auto tryAdHocFileId = [&](std::string_view fileId, bool alreadyAccepted) -> bool {
                    if (!adHocById) adHocById.emplace(sql, std::string(adHocFileColumns) + "WHERE i.public_id=?1");
                    adHocById->bindText(1, fileId);
                    bool hit = false;
                    if (adHocById->next()) {
                        const bool allowed = alreadyAccepted
                            || std::ranges::binary_search(group.members, adHocById->text(13))
                            || (sources && std::ranges::any_of(sources->sources, [&](const auto &source) {
                                return source.accepted.id == fileId
                                    && std::holds_alternative<LocalSourceAddress>(source.address);
                            }));
                        if (allowed) hit = visitAdHocFileRow(*adHocById, emitAdHoc, check);
                    }
                    adHocById->reset();
                    return hit;
                };
                if (boundSource.starts_with("file_") && tryAdHocFileId(boundSource, false)) continue;
                if (sources) {
                    for (const auto &source : sources->sources) {
                        cancel.check();
                        if (source.accepted.id != boundSource
                            && std::holds_alternative<LocalSourceAddress>(source.address)
                            && tryAdHocFileId(source.accepted.id, true)) {
                            matched = true;
                            break;
                        }
                    }
                }
                if (matched) continue;
                for (const auto &member : group.members) {
                    cancel.check();
                    if (!adHocByRecording) {
                        adHocByRecording.emplace(sql,
                            std::string(adHocFileColumns) + "WHERE a.recording=?1 ORDER BY i.public_id");
                    }
                    adHocByRecording->bindText(1, member);
                    while (adHocByRecording->next()) {
                        cancel.check();
                        if (adHocByRecording->text(1) != boundSource && visitAdHocFileRow(*adHocByRecording, emitAdHoc, check)) {
                            matched = true;
                            break;
                        }
                    }
                    adHocByRecording->reset();
                    if (matched) break;
                }
                if (matched) continue;
            }

            deliver(group.canonical, nullptr, nullptr);
        }
    });
}

CoreResult<std::string> CoreStore::standingRecording(std::string_view file, std::string_view recording) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        const auto rid = db->version < bindingSchemaVersion ? std::nullopt : detail::identityRow(db->sql, file);
        return rid ? detail::standingRecording(db->sql, *rid, recording) : std::string(recording);
    });
}

CoreResult<std::string> CoreStore::observedRecordingForPath(std::string_view path) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        checkScanPath(path, true);
        for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
            Query row(db->sql, R"(SELECT c.recording FROM ops_file_root r
                JOIN ops_file_placement p ON p.root=r.root JOIN ops_file_capture c ON c.file_rid=p.file_rid
                WHERE r.absolute_path=?1 AND p.relative_path=?2)", path.substr(0, slash ? slash : 1),
                path.substr(slash + 1));
            if (row.next()) return std::string(row.text(0));
        }
        return std::string();
    });
}

namespace {
void visitBridgedTrackRows(const Database &db, std::string_view recording,
    const std::function<void(const musicdata::Value &)> &visit)
{
    using namespace musicdata;
    Query rows(db, R"(SELECT r.body FROM identity i
        JOIN evidence e ON e.subject_rid=i.rid JOIN record r ON r.rid=e.rid
        WHERE i.public_id=?1 AND e.kind='org.muzaiten.library-row/1')", recording);
    while (rows.next()) {
        const auto body = decodeRecord(rows.bytes(0));
        const auto *value = member(body, "value");
        if (!value || textMember(*value, "table") != "library.tracks") continue;
        if (const auto *columns = member(*value, "columns")) visit(*columns);
    }
}
}

CoreResult<std::vector<std::string>> CoreStore::legacyFilesToCarry(std::span<const std::string> enabledRoots,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < fileSummaryRadioSchemaVersion) return std::vector<std::string>{};
        return detail::legacyFilesToCarry(db->sql, enabledRoots, cancelled);
    });
}

CoreResult<void> CoreStore::visitBridgedLocalFiles(
    const std::function<void(std::string_view, std::string_view, std::string_view, const musicdata::Value &)> &visit) const
{
    return storeResult([&] {
        using namespace musicdata;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        visitSourceGroups(db->sql, [&](IndexedRecordingSources group) {
            for (const auto &source : group.sources) {
                const auto *address = std::get_if<LocalSourceAddress>(&source.address);
                if (!address || address->managedPresent.has_value()) continue;
                for (const auto &binding : source.accepted.bindings) {
                    if (binding.release) continue;
                    visitBridgedTrackRows(db->sql, binding.target, [&](const Value &columns) {
                        visit(source.accepted.id, address->locator, binding.target, columns);
                    });
                }
            }
        }, {});
    });
}

CoreResult<void> CoreStore::visitBridgedLocalFile(std::string_view file, std::string_view nativePath,
    const std::function<void(std::string_view, const musicdata::Value &)> &visit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < assertionSchemaVersion) return;
        const auto heldLocator = checkedResult(fileLocator(file));
        if (!heldLocator) return;
        const auto decoded = native::localPathFromFileUrl(*heldLocator);
        if (!decoded || *decoded != nativePath) return;
        if (db->version >= placementSchemaVersion && Query(db->sql, R"(SELECT 1 FROM identity i
            JOIN ops_file_placement p ON p.file_rid=i.rid WHERE i.public_id=?1)", file).next()) return;
        if (db->version >= adHocFileSchemaVersion && Query(db->sql, R"(SELECT 1 FROM identity i
            JOIN ops_adhoc_file a ON a.file_rid=i.rid WHERE i.public_id=?1)", file).next()) return;
        for (const auto &[key, heads] : checkedResult(fileBindingHeads(file))) {
            const auto &target = std::get<EntityTarget>(key.to).id;
            if (heads.state != LinkState::Accepted || musicdata::prefix(target) != "recording") continue;
            visitBridgedTrackRows(db->sql, target, [&](const musicdata::Value &columns) { visit(target, columns); });
        }
    });
}

CoreResult<void> CoreStore::visitBridgedLocalFileByPath(std::string_view nativePath,
    const std::function<void(std::string_view, std::string_view, const musicdata::Value &)> &visit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < assertionSchemaVersion) return;
        const auto visitMatchedFile = [&](std::string_view fileId) {
            for (const auto &[key, heads] : checkedResult(fileBindingHeads(fileId))) {
                const auto &target = std::get<EntityTarget>(key.to).id;
                if (heads.state != LinkState::Accepted || musicdata::prefix(target) != "recording") continue;
                visitBridgedTrackRows(db->sql, target, [&](const musicdata::Value &columns) {
                    visit(fileId, target, columns);
                });
            }
        };
        if (db->version >= fileLocatorIndexSchemaVersion) {
            const char *locatorSql = db->version >= adHocFileSchemaVersion
                ? R"(SELECT i.public_id
                    FROM ops_file_locator l
                    JOIN identity i ON i.rid=l.file_rid
                    WHERE l.native_path=?1
                      AND NOT EXISTS (SELECT 1 FROM ops_file_placement p WHERE p.file_rid=l.file_rid)
                      AND NOT EXISTS (SELECT 1 FROM ops_adhoc_file a WHERE a.file_rid=l.file_rid))"
                : R"(SELECT i.public_id
                    FROM ops_file_locator l
                    JOIN identity i ON i.rid=l.file_rid
                    WHERE l.native_path=?1
                      AND NOT EXISTS (SELECT 1 FROM ops_file_placement p WHERE p.file_rid=l.file_rid))";
            Query files(db->sql, locatorSql, nativePath);
            while (files.next()) {
                visitMatchedFile(files.text(0));
            }
            return;
        }
        const char *sql = db->version >= placementSchemaVersion
            ? R"(SELECT i.public_id, r.body
                 FROM entity e
                 JOIN identity i ON i.rid=e.rid
                 JOIN record r ON r.rid=e.rid
                 WHERE e.kind='file'
                   AND NOT EXISTS (SELECT 1 FROM ops_file_placement p WHERE p.file_rid=e.rid))"
            : R"(SELECT i.public_id, r.body
                 FROM entity e
                 JOIN identity i ON i.rid=e.rid
                 JOIN record r ON r.rid=e.rid
                 WHERE e.kind='file')";
        Query files(db->sql, sql);
        while (files.next()) {
            const auto body = musicdata::decodeRecord(files.bytes(1));
            const auto locator = musicdata::textMember(body, "locator");
            if (locator.empty()) continue;
            const auto decoded = native::localPathFromFileUrl(locator);
            if (!decoded || *decoded != nativePath) {
                continue;
            }
            visitMatchedFile(files.text(0));
        }
    });
}

namespace {
// The persisted projection is ordered by recording. Keep a compact inverse
// lookup until the placement scan can consume each file's witnesses.
class LocalCatalogueMemberships {
public:
    struct Text {
        std::uint32_t offset = 0, size = 0;
    };

private:
    struct Entry {
        Text file, canonical, recording, target, release, links, plays;
    };

public:
    Text retain(std::string_view value)
    {
        if (value.empty()) return {};
        const auto start = spanStart();
        append(value);
        return spanFrom(start);
    }

    void add(Text file, Text canonical, std::string_view recording, const SourceBinding &binding)
    {
        const auto target = retain(binding.target);
        auto original = target;
        if (recording == view(canonical)) original = canonical;
        else if (recording != binding.target) original = retain(recording);
        const auto release = binding.release ? retain(*binding.release) : Text{};
        const auto links = retainIds(binding.links);
        const auto plays = retainIds(binding.playsRecording);
        entries.push_back({file, canonical, original, target, release, links, plays});
        checkStorage();
    }

    std::uint32_t size() const { return static_cast<std::uint32_t>(entries.size()); }

    std::string_view playWitness(std::uint32_t entry) const
    {
        const auto list = view(entries[entry].plays);
        return list.substr(0, list.find('\0'));
    }

    void setRecording(std::uint32_t index, std::string_view recording)
    {
        const auto canonical = entries[index].canonical, target = entries[index].target;
        auto held = target;
        if (recording == view(canonical)) held = canonical;
        else if (recording != view(target)) held = retain(recording);
        entries[index].recording = held;
        checkStorage();
    }

    void sort()
    {
        std::ranges::sort(entries, {}, [this](const Entry &entry) {
            return std::tuple(view(entry.file), entry.file.offset, entry.target.offset);
        });
    }

    std::vector<LocalCatalogueFile::Membership> forFile(std::string_view file) const
    {
        using Membership = LocalCatalogueFile::Membership;
        std::vector<Membership> result;
        const auto key = [this](const Entry &entry) { return view(entry.file); };
        auto entry = std::ranges::lower_bound(entries, file, {}, key);
        while (entry != entries.end() && key(*entry) == file) {
            SourceBinding binding{std::string(view(entry->target)), ids(entry->links), ids(entry->plays), {}};
            if (entry->release.size) binding.release.emplace(view(entry->release));
            result.push_back({std::string(view(entry->canonical)), std::string(view(entry->recording)), std::move(binding)});
            ++entry;
        }
        return result;
    }

private:
    static constexpr std::size_t limit = 96 * 1024 * 1024;

    void checkStorage() const
    {
        if (bytes.capacity() + entries.capacity() * sizeof(Entry) > limit)
            fail(CoreErrorCode::ResourceRefused, "Local source memberships exceed the browse memory limit");
    }

    void append(std::string_view value)
    {
        if (value.size() > limit - bytes.size())
            fail(CoreErrorCode::ResourceRefused, "Local source memberships exceed the browse memory limit");
        bytes.append(value.data(), value.size());
    }

    std::uint32_t spanStart() const { return static_cast<std::uint32_t>(bytes.size()); }
    Text spanFrom(std::uint32_t start) const { return {start, spanStart() - start}; }

    std::string_view view(Text text) const { return {bytes.data() + text.offset, text.size}; }

    Text retainIds(const std::vector<std::string> &values)
    {
        const auto start = spanStart();
        for (const auto &id : values) {
            if (id.contains('\0')) fail(CoreErrorCode::Storage, "Invalid local source witness ID");
            append(id);
            append(std::string_view("\0", 1));
        }
        return spanFrom(start);
    }

    std::vector<std::string> ids(Text text) const
    {
        std::vector<std::string> result;
        for (auto list = view(text); !list.empty();) {
            const auto end = list.find('\0');
            result.emplace_back(list.substr(0, end));
            list.remove_prefix(end + 1);
        }
        return result;
    }

    std::string bytes;
    std::vector<Entry> entries;
};
} // namespace

CoreResult<std::vector<std::string>> CoreStore::localFilePaths(const std::vector<std::string> &files) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        std::vector<std::string> paths;
        if (db->version < placementSchemaVersion) return paths;
        Query rows(db->sql, R"(SELECT r.absolute_path,p.relative_path FROM json_each(?1) w
            CROSS JOIN ops_file_placement p ON p.file_rid=w.value CROSS JOIN ops_file_root r ON r.root=p.root)");
        rows.bindText(1, fileRowList(db->sql, files));
        while (rows.next()) paths.push_back(nativeFilePath(rows.text(0), rows.text(1)));
        return paths;
    });
}

CoreResult<std::optional<std::vector<std::string>>> CoreStore::changedCatalogueFiles(std::int64_t from, std::int64_t to) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        return CatalogueChangeLog::between(detail::catalogueChangeStore(db->sql), from, to);
    });
}

namespace {

// What a scan would observe in a file, from the tags an older library recorded.
// One statement for many IDs. `ids` is sorted by the caller: IDs grow with
// time like the rows they name, so sorted lookups pass each page once. The
// statement selects the position in the list first.
constexpr std::size_t idLookupBatch = 256;

void visitById(Query &rows, std::span<const std::string_view> ids, const std::function<void(std::size_t)> &visit)
{
    if (ids.empty()) return;
    auto list = native::Json::array();
    for (const auto id : ids) list.emplace_back(id);
    const auto text = native::dumpJson(list);
    rows.bindText(1, text);
    while (rows.next()) visit(static_cast<std::size_t>(rows.integer(0)));
    rows.reset();
}

// A file between the pass that reads it and the visit. The bytes belong to the
// arena and the shared records of that pass.
struct HeldCatalogueFile {
    RowId file = 0, version = 0, modified = 0;
    std::string_view root, relative, id, recording, track, release;
    // Encoded fields. Files of one album often state the same ones.
    const std::string *releaseFields = nullptr, *performerFields = nullptr, *workFields = nullptr;
    musicdata::ByteView layout;
    std::vector<std::string> composers;
    bool captured = false, scannerEdition = false, carried = false;
};

void describeCarriedFile(LocalCatalogueFile &file, musicdata::ByteView archive, std::int64_t archiveSize)
{
    using namespace musicdata;
    file.carried = true;
    FileTagCapture tags;
    tags.path = file.path;
    tags.channels = 1; // An observation needs a readable stream. Its parameters are not used here.
    tags.archive.assign(archive.begin(), archive.end());
    tags.archiveSize = archiveSize;
    const auto observed = scanner::prepareFileObservation(tags);
    if (!observed) return;
    const auto withCredits = [](const Value &fields, const scanner::PreparedFileObservation::CreditList &list) {
        auto result = decodeRecord(encodeRecord(fields));
        Value::Array credits;
        for (const auto &held : list.credits) {
            auto credit = object();
            setMember(credit, "name", stringValue(held.name));
            if (held.join) setMember(credit, "join", stringValue(*held.join));
            credits.push_back(std::move(credit));
        }
        if (!credits.empty() && !list.unusableNames) setMember(result, "credits", Value{std::move(credits)});
        return result;
    };
    file.performerFields = withCredits(observed->recordingFields(), observed->performers());
    const auto none = object();
    const auto &release = observed->releaseFields();
    file.releaseFields = withCredits(release ? *release : none, observed->albumArtists());
    if (const auto &place = observed->releasePosition()) {
        file.medium = static_cast<int>(place->medium);
        file.position = static_cast<int>(place->track);
    }
}

}

CoreResult<void> CoreStore::visitLocalCatalogue(const std::optional<std::vector<std::string>> &enabledRoots,
    const std::function<void(LocalCatalogueFile)> &visit, const std::function<bool()> &cancelled,
    LocalCatalogueReadOptions options,
    const std::vector<std::string> *excludedDirectories) const
{
    return storeResult([&] {
        using namespace musicdata;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local catalogue browsing requires a Core schema upgrade");
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        if (enabledRoots && enabledRoots->empty()) return;
        const std::vector<std::string> *effectiveExcluded =
            excludedDirectories ? excludedDirectories : m_scopedExcludedDirectories;
        ExcludedPathFilter excluded(effectiveExcluded, &enabledRoots);
        const auto &sql = db->sql;
        std::vector<std::string> prefixes;
        if (enabledRoots) {
            prefixes.reserve(enabledRoots->size());
            for (const auto &root : *enabledRoots) prefixes.push_back(directoryPrefix(root));
        }
        const auto inScope = [&](std::string_view path) {
            return !enabledRoots || std::ranges::any_of(prefixes, [&](const auto &prefix) {
                return path.starts_with(prefix);
            });
        };
        const auto selected = options.files ? std::optional(fileRowList(sql, *options.files)) : std::nullopt;
        LocalCatalogueMemberships memberships;
        // Entries whose recording is the one that their witness plays.
        std::vector<std::uint32_t> witnessed;
        visitManagedLocalSourceGroups(sql, [&](IndexedRecordingSources group) {
            LocalCatalogueMemberships::Text canonical;
            for (const auto &source : group.sources) {
                const auto *address = std::get_if<LocalSourceAddress>(&source.address);
                if (!address || address->managedPresent != true || !inScope(address->locator)
                    || excluded.isFileExcluded(address->locator)) continue;
                if (canonical.size == 0) canonical = memberships.retain(group.canonical);
                const auto file = memberships.retain(source.accepted.id);
                for (const auto &binding : source.accepted.bindings) {
                    cancel.check();
                    if (binding.release) {
                        if (binding.playsRecording.empty())
                            fail(CoreErrorCode::Storage, "Accepted slot lacks its recording witness");
                        if (group.members.size() != 1) witnessed.push_back(memberships.size());
                        memberships.add(file, canonical, group.canonical, binding);
                    } else {
                        memberships.add(file, canonical, binding.target, binding);
                    }
                }
            }
        }, cancelled, selected ? &*selected : nullptr);
        cancel.check();
        {
            std::ranges::sort(witnessed, {}, [&](auto entry) { return memberships.playWitness(entry); });
            Query play(sql, R"(SELECT w.key,k.to_term FROM json_each(?1) w CROSS JOIN identity i ON i.public_id=w.value
                CROSS JOIN link l ON l.rid=i.rid CROSS JOIN link_key k ON k.k=l.k)");
            for (std::size_t at = 0; at < witnessed.size(); at += idLookupBatch) {
                cancel.check();
                const auto batch = std::span(witnessed).subspan(at, std::min(idLookupBatch, witnessed.size() - at));
                std::vector<std::string_view> ids;
                for (const auto entry : batch) ids.push_back(memberships.playWitness(entry));
                std::size_t found = 0;
                std::vector<std::string> recordings(batch.size());
                visitById(play, ids, [&](std::size_t index) {
                    recordings[index] = play.text(1);
                    ++found;
                });
                if (found != batch.size()) fail(CoreErrorCode::Storage, "Accepted recording witness is missing");
                for (std::size_t i = 0; i < batch.size(); ++i) memberships.setRecording(batch[i], recordings[i]);
            }
            witnessed = {};
        }
        memberships.sort();
        const std::string captureJoin = currentCaptureJoin(db->version);
        const std::string placed = std::string(" WHERE ") + std::string(availableRoot) + " AND " + std::string(eligiblePlacement);
        // One pass in the order of the rows, which is the order in which a scan
        // stored a file together with its evidence. The files are sorted by path
        // afterwards: by path, almost every file would need other pages.
        std::pmr::monotonic_buffer_resource arena;
        const auto keep = [&](std::string_view value) -> std::string_view {
            if (value.empty()) return {};
            auto *data = static_cast<char *>(arena.allocate(value.size(), 1));
            std::ranges::copy(value, data);
            return {data, value.size()};
        };
        std::vector<HeldCatalogueFile> entries;
        std::set<std::string, std::less<>> rootPaths;
        std::unordered_set<std::string> shared;
        const auto share = [&](const Value &value) {
            const auto bytes = encodeRecord(value);
            return &*shared.emplace(reinterpret_cast<const char *>(bytes.data()), bytes.size()).first;
        };
        const auto opened = [](const std::string *bytes) {
            return bytes ? decodeRecord(ByteView(reinterpret_cast<const std::uint8_t *>(bytes->data()), bytes->size())) : Value{};
        };

        struct Wanted {
            std::string id;
            std::size_t file;
            bool work = false;
        };
        // Visits the values of the records named in one batch.
        Query records(sql, R"(SELECT w.key,r.body FROM json_each(?1) w CROSS JOIN identity i ON i.public_id=w.value
            CROSS JOIN record r ON r.rid=i.rid)");
        const auto visitValues = [&](std::vector<Wanted> &wanted, const auto &visitValue) {
            std::ranges::sort(wanted, {}, &Wanted::id);
            for (std::size_t at = 0; at < wanted.size(); at += idLookupBatch) {
                cancel.check();
                const auto batch = std::span(wanted).subspan(at, std::min(idLookupBatch, wanted.size() - at));
                std::vector<std::string_view> ids;
                for (const auto &entry : batch) ids.push_back(entry.id);
                visitById(records, ids, [&](std::size_t index) {
                    auto body = decodeRecord(records.bytes(1));
                    if (auto *value = editMember(body, "value")) visitValue(batch[index], *value);
                });
            }
        };
        // A scanner-created slot has a private assertion on this exact file. Any
        // independently accepted head or held copy makes the release a concrete
        // choice, regardless of the writer origin. These rows come in the order
        // of the files too.
        Query slotRows(sql, std::string(R"(SELECT scanned.file_rid,e.public_id,
            CASE WHEN EXISTS(SELECT 1 FROM evidence ev WHERE ev.subject_rid=owner.release_rid AND ev.kind='catalogue-metadata/1')
                 THEN NULL ELSE r.body END
            FROM )") + (selected ? "json_each(?1) w CROSS JOIN ops_file_slot_assertion scanned ON scanned.file_rid=w.value"
                                 : "ops_file_slot_assertion scanned") + R"(
            CROSS JOIN ops_file_capture c ON c.file_rid=scanned.file_rid
            CROSS JOIN identity t ON t.rid=scanned.track_rid AND c.track=t.public_id
            CROSS JOIN track owner ON owner.track_rid=scanned.track_rid
            CROSS JOIN identity e ON e.rid=owner.release_rid
            LEFT JOIN record r ON r.rid=owner.release_rid AND r.kind='release'
            CROSS JOIN link_head h ON h.rid=scanned.revision_rid
            CROSS JOIN link_key k ON k.k=h.k AND k.state=3
            WHERE NOT EXISTS (
                SELECT 1 FROM track other WHERE other.release_rid=owner.release_rid AND other.track_rid<>scanned.track_rid
            ) AND NOT EXISTS (
                SELECT 1 FROM link_key binding JOIN link_head head ON head.k=binding.k
                JOIN link accepted ON accepted.rid=head.rid AND accepted.state='accepted'
                WHERE binding.to_rid=scanned.track_rid AND binding.relation='file-of' AND binding.state=3
                    AND head.rid<>scanned.revision_rid)"
            // A link that a move made is no choice of an edition.
            + std::string(db->version < bindingSchemaVersion ? "" : R"(
                    AND NOT EXISTS (SELECT 1 FROM ops_binding_revision own
                        WHERE own.revision=head.rid AND own.rule='org.muzaiten.local-move/1'))")
            + ") ORDER BY scanned.file_rid");
        if (selected) slotRows.bindText(1, *selected);
        bool slotsLeft = slotRows.next();
        // Without a witnessed position the scanner holds only a bare release and
        // file-scoped evidence, with no layout.
        Query bare(sql, R"(SELECT w.key,r.body FROM json_each(?1) w CROSS JOIN identity i ON i.public_id=w.value
            CROSS JOIN record r ON r.rid=i.rid AND r.kind='release'
            WHERE NOT EXISTS (SELECT 1 FROM track t WHERE t.release_rid=i.rid))");
        std::unordered_set<RowId> movedFiles;
        if (db->version >= bindingSchemaVersion) {
            Query rows(sql, std::string("SELECT s.file_rid FROM ")
                + (selected ? "json_each(?2) w CROSS JOIN ops_binding_source s ON s.file_rid=w.value"
                            : "ops_binding_source s") + " WHERE s.rule=?1", binding::localMoveRule);
            if (selected) rows.bindText(2, *selected);
            while (rows.next()) movedFiles.insert(rows.integer(0));
        }

        // The first file of a batch and the evidence that describes its files.
        std::size_t first = 0;
        std::vector<std::string> evidence;
        std::vector<Wanted> release;
        const auto describeBatch = [&] {
            std::vector<bool> credited(entries.size() - first);
            visitValues(release, [&](const Wanted &entry, Value &value) {
                auto *fields = editMember(value, "fields");
                if (!fields) return;
                auto &file = entries[entry.file];
                if (entry.work) {
                    file.workFields = share(*fields);
                    return;
                }
                credited[entry.file - first] = !items(member(*fields, "credits")).empty();
                file.releaseFields = share(*fields);
            });
            release.clear();
            std::vector<Wanted> performers;
            for (auto at = first; at < entries.size(); ++at)
                if (!evidence[at - first].empty()
                    && (options.includeRecordingFields || options.includeWorkFields || !credited[at - first]))
                    performers.push_back({std::move(evidence[at - first]), at});
            visitValues(performers, [&](const Wanted &entry, Value &value) {
                auto &file = entries[entry.file];
                if (options.includeWorkFields) {
                    const auto *tags = member(member(member(value, "extensions"), "org.muzaiten.file-tags"), "tags");
                    for (const auto &raw : items(member(tags, "COMPOSER")))
                        if (const auto text = asText(raw); !text.empty()) file.composers.emplace_back(text);
                }
                if (const auto *fields = member(value, "fields")) file.performerFields = share(*fields);
            });
            evidence.clear();

            std::vector<std::size_t> untracked;
            for (auto at = first; at < entries.size(); ++at) {
                auto &file = entries[at];
                while (slotsLeft && slotRows.integer(0) < file.file) slotsLeft = slotRows.next();
                if (file.track.empty()) {
                    if (!file.release.empty()) untracked.push_back(at);
                    continue;
                }
                for (; slotsLeft && slotRows.integer(0) == file.file; slotsLeft = slotRows.next()) {
                    const bool own = slotRows.text(1) == file.release;
                    file.scannerEdition |= own;
                    if (slotRows.null(2) || (!own && !movedFiles.contains(file.file))) continue;
                    const auto raw = slotRows.bytes(2);
                    if (raw.size() > CatalogueBatch::maxRecordBytes) continue;
                    const auto layout = keep({reinterpret_cast<const char *>(raw.data()), raw.size()});
                    file.layout = {reinterpret_cast<const std::uint8_t *>(layout.data()), layout.size()};
                }
            }
            std::ranges::sort(untracked, {}, [&](auto at) { return entries[at].release; });
            for (std::size_t at = 0; at < untracked.size(); at += idLookupBatch) {
                cancel.check();
                const auto batch = std::span(untracked).subspan(at, std::min(idLookupBatch, untracked.size() - at));
                std::vector<std::string_view> ids;
                for (const auto file : batch) ids.push_back(entries[file].release);
                visitById(bare, ids, [&](std::size_t index) {
                    const auto body = decodeRecord(bare.bytes(1));
                    const auto *attributes = get<Value::Map>(&body);
                    entries[batch[index]].scannerEdition = attributes && attributes->size() == 1 && member(body, "id");
                });
            }
            first = entries.size();
        };
        const std::string from = selected
            ? "json_each(?1) w CROSS JOIN ops_file_placement p ON p.file_rid=w.value"
            : "ops_file_placement p";
        {
            Query rows(sql, R"(SELECT r.absolute_path,p.relative_path,i.public_id,p.version,p.mtime_seconds,
                c.recording,c.evidence,c.subject_evidence,p.file_rid,c.track,c.observed_at=0 FROM )" + from
                + " CROSS JOIN ops_file_root r ON r.root=p.root CROSS JOIN identity i ON i.rid=p.file_rid"
                  " LEFT JOIN ops_file_capture c ON " + captureJoin + placed + " ORDER BY p.file_rid");
            if (selected) rows.bindText(1, *selected);
            while (rows.next()) {
                cancel.check();
                const auto relative = rows.text(1);
                const auto path = nativeFilePath(rows.text(0), relative);
                if (!inScope(path) || excluded.isPlacementFileExcluded(path, relative)) continue;
                HeldCatalogueFile file;
                file.file = rows.integer(8);
                file.version = rows.integer(3);
                file.modified = rows.integer(4);
                file.root = *rootPaths.emplace(rows.text(0)).first;
                file.relative = keep(relative);
                file.id = keep(rows.text(2));
                file.recording = keep(rows.text(5));
                std::string own;
                if (!rows.null(7)) {
                    file.captured = true;
                    file.carried = rows.integer(10) != 0;
                    file.track = keep(rows.text(9));
                    const auto subjects = decodeRecord(rows.bytes(7));
                    const auto *references = get<Value::Map>(&subjects);
                    if (!references) fail(CoreErrorCode::Storage, "Invalid current file evidence references");
                    bool work = false;
                    for (const auto &[subject, reference] : *references) {
                        const auto id = asText(subject);
                        if (file.release.empty() && id.starts_with("release_")) {
                            file.release = keep(id);
                            release.push_back({std::string(asText(reference)), entries.size()});
                        } else if (options.includeWorkFields && !work && id.starts_with("work_")) {
                            work = true;
                            release.push_back({std::string(asText(reference)), entries.size(), true});
                        }
                    }
                    if (!file.carried) own = rows.text(6);
                }
                evidence.push_back(std::move(own));
                entries.push_back(std::move(file));
                if (entries.size() - first == idLookupBatch) describeBatch();
            }
            describeBatch();
        }
        slotRows.reset();
        std::ranges::sort(entries, {}, [](const HeldCatalogueFile &file) { return std::pair(file.root, file.relative); });

        // A moved file is listed under the recording and the track of the song it
        // was before. Its own tags still describe that song, so a track that only
        // scans know takes the title, credits, dates and position from them.
        const auto describeMovedFile = [&](LocalCatalogueFile &file, const HeldCatalogueFile &origin) {
            if (!movedFiles.contains(origin.file)) return;
            if (std::ranges::contains(file.memberships, file.observedRecording,
                    [](const auto &membership) -> const std::string & { return membership.source.target; })) return;
            Query move(sql, "SELECT 1 FROM ops_binding_source WHERE file_rid=?1 AND target=?2 AND rule=?3");
            const auto moved = [&](std::string_view target) {
                move.bindInteger(1, origin.file);
                move.bindText(2, target);
                move.bindText(3, binding::localMoveRule);
                const bool held = move.next();
                move.reset();
                return held;
            };
            const auto song = std::ranges::find_if(file.memberships, [&](const auto &membership) {
                return prefix(membership.source.target) == "recording" && moved(membership.source.target);
            });
            if (song == file.memberships.end()) return;
            file.observedRecording = song->source.target;
            auto layout = origin.layout.empty() ? std::nullopt
                : std::optional(decodeRecord(origin.layout, CatalogueBatch::maxRecordBytes));
            Value *slot = nullptr;
            if (layout) {
                if (auto *media = editMember(*layout, "media"); media && get<Value::Array>(media)) {
                    for (auto &medium : std::get<Value::Array>(media->data)) {
                        auto *tracks = editMember(medium, "tracks");
                        if (!tracks || !get<Value::Array>(tracks)) continue;
                        for (auto &track : std::get<Value::Array>(tracks->data)) {
                            if (textMember(track, "id") != origin.track) continue;
                            slot = &track;
                            const auto position = [](const Value &body) {
                                const auto *value = get<std::uint64_t>(member(body, "position"));
                                return value && std::in_range<int>(*value) ? static_cast<int>(*value) : 0;
                            };
                            file.medium = position(medium);
                            file.position = position(track);
                        }
                    }
                }
            }
            for (const auto &membership : file.memberships) {
                if (!membership.source.release || !moved(membership.source.target)) continue;
                Query scan(sql, R"(SELECT EXISTS(SELECT 1 FROM evidence ev
                        WHERE ev.subject_rid=owner.release_rid AND ev.kind='catalogue-metadata/1')
                    FROM identity t JOIN track owner ON owner.track_rid=t.rid
                    WHERE t.public_id=?1 AND EXISTS (
                        SELECT 1 FROM link_key k JOIN ops_file_slot_assertion a ON a.file_rid=k.from_rid AND a.track_rid=k.to_rid
                        WHERE k.to_rid=t.rid AND k.relation='file-of'
                    ) AND NOT EXISTS (
                        SELECT 1 FROM track other WHERE other.release_rid=owner.release_rid AND other.track_rid<>t.rid
                    ) AND NOT EXISTS (
                        SELECT 1 FROM link_key k JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid AND l.state='accepted'
                        WHERE k.to_rid=t.rid AND k.relation='file-of'
                            AND NOT EXISTS (SELECT 1 FROM ops_file_slot_assertion a WHERE a.revision_rid=h.rid
                                AND a.file_rid=k.from_rid AND a.track_rid=k.to_rid)
                            AND NOT EXISTS (SELECT 1 FROM ops_binding_revision r WHERE r.revision=h.rid AND r.rule=?2)
                    ))", membership.source.target, binding::localMoveRule);
                if (!scan.next()) continue;
                file.observedRelease = *membership.source.release;
                file.scannerEdition = true;
                file.observedReleaseLayout = {};
                if (slot && scan.integer(0) == 0) {
                    setMember(*slot, "id", stringValue(membership.source.target));
                    file.observedReleaseLayout = std::move(*layout);
                }
                break;
            }
        };
        std::optional<Query> archive;
        const auto visitHeld = [&](const HeldCatalogueFile &origin) {
            cancel.check();
            LocalCatalogueFile file{nativeFilePath(origin.root, origin.relative), std::string(origin.id),
                std::string(origin.recording), origin.version, origin.modified, std::string(origin.release),
                opened(origin.releaseFields), opened(origin.performerFields), opened(origin.workFields), {}, false, {}};
            if (origin.carried) {
                if (!archive) archive.emplace(sql, "SELECT archive,archive_size FROM ops_file_capture WHERE file_rid=?1");
                archive->bindInteger(1, origin.file);
                if (!archive->next()) fail(CoreErrorCode::Storage, "Current file capture is missing");
                describeCarriedFile(file, archive->bytes(0), archive->integer(1));
                archive->reset();
            }
            if (origin.captured) file.memberships = memberships.forFile(file.file);
            file.scannerEdition = origin.scannerEdition;
            if (origin.scannerEdition && !origin.layout.empty())
                file.observedReleaseLayout = decodeRecord(origin.layout, CatalogueBatch::maxRecordBytes);
            file.tagComposers = origin.composers;
            if (origin.captured && !origin.carried) describeMovedFile(file, origin);
            visit(std::move(file));
        };
        // Files that no scan has read yet follow the others.
        for (const auto &origin : entries) if (!origin.carried) visitHeld(origin);
        for (const auto &origin : entries) if (origin.carried) visitHeld(origin);
    });
}

CoreResult<LocalCatalogueFileLookup> CoreStore::visitLocalCatalogueFile(std::string_view path,
    const std::optional<std::vector<std::string>> &enabledRoots,
    const std::function<void(const LocalDirectoryFile &,
                             const std::vector<LocalCatalogueFile::Membership> &)> &visit) const
{
    return storeResult([&]() -> LocalCatalogueFileLookup {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < scannerSourceSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local catalogue browsing requires a Core schema upgrade");
        checkScanPath(path, true);
        if (enabledRoots && enabledRoots->empty()) return LocalCatalogueFileLookup::NotManaged;
        std::vector<std::string> prefixes;
        if (enabledRoots) {
            prefixes.reserve(enabledRoots->size());
            for (const auto &root : *enabledRoots) prefixes.push_back(directoryPrefix(root));
        }
        const auto inScope = [&](std::string_view candidate) {
            return !enabledRoots || std::ranges::any_of(prefixes, [&](const auto &prefix) {
                return candidate.starts_with(prefix);
            });
        };
        if (!inScope(path)) return LocalCatalogueFileLookup::NotManaged;

        const auto &sql = db->sql;
        const auto fileSql = directoryFileSql(db->version);
        const auto select = fileSql.columns
            + ",i.rid,(c.subject_evidence IS NOT NULL),(" + std::string(eligiblePlacement)
            + " AND " + std::string(availableRoot) + ") "
            + "FROM ops_file_root r "
            + "CROSS JOIN ops_file_placement p ON p.root=r.root "
            + "JOIN identity i ON i.rid=p.file_rid "
            + "LEFT JOIN ops_file_capture c ON " + fileSql.captureJoin
            + " WHERE r.absolute_path=?1 AND p.relative_path=?2";
        Query row(sql, select);
        for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
            row.bindText(1, path.substr(0, slash ? slash : 1));
            row.bindText(2, path.substr(slash + 1));
            if (!row.next()) {
                row.reset();
                continue;
            }
            if (row.integer(18) == 0) {
                return LocalCatalogueFileLookup::ManagedUnavailable;
            }
            const RowId fileRid = row.integer(16);
            const std::string filePublicId(row.text(1));
            const bool hasSubjectEvidence = row.integer(17) != 0;
            bool matched = false;
            visitDirectoryFile(row, path, [&](const LocalDirectoryFile &capture) {
                std::vector<LocalCatalogueFile::Membership> memberships;
                if (hasSubjectEvidence) {
                    Query canonicals(sql, R"(
                        WITH bound_target(to_rid) AS (
                            SELECT DISTINCT k.to_rid
                            FROM link_key k
                            WHERE k.from_rid=?1 AND k.relation='file-of' AND k.state=3 AND k.to_rid IS NOT NULL
                        ),
                        bound_recording(rec_rid) AS (
                            SELECT b.to_rid
                            FROM bound_target b
                            JOIN identity i ON i.rid=b.to_rid
                            WHERE i.public_id>='recording_' AND i.public_id<'recording`'
                            UNION
                            SELECT pr.to_rid
                            FROM bound_target b
                            LEFT JOIN alias ta ON ta.relation='same-as' AND ta.member_rid=b.to_rid
                            LEFT JOIN alias tm ON tm.relation='same-as' AND tm.canon_rid=ta.canon_rid
                            JOIN track t ON t.track_rid=COALESCE(tm.member_rid, b.to_rid)
                            JOIN link_key pr ON pr.from_rid=t.track_rid AND pr.relation='plays-recording'
                                AND pr.state=3 AND pr.to_rid IS NOT NULL
                        )
                        SELECT DISTINCT i.public_id
                        FROM bound_recording r
                        LEFT JOIN alias ra ON ra.relation='same-as' AND ra.member_rid=r.rec_rid
                        JOIN identity i ON i.rid=COALESCE(ra.canon_rid, r.rec_rid)
                        ORDER BY i.public_id)", fileRid);
                    Query play(sql, R"(SELECT k.to_term FROM identity i JOIN link l ON l.rid=i.rid
                        JOIN link_key k ON k.k=l.k WHERE i.public_id=?1)");
                    while (canonicals.next()) {
                        const auto group = readSourceGroup(sql, canonicals.text(0));
                        if (!group) continue;
                        for (const auto &source : group->sources) {
                            if (source.accepted.id != filePublicId) continue;
                            const auto *address = std::get_if<LocalSourceAddress>(&source.address);
                            if (!address || address->managedPresent != true || !inScope(address->locator)) continue;
                            for (const auto &binding : source.accepted.bindings) {
                                if (binding.release) {
                                    if (binding.playsRecording.empty())
                                        fail(CoreErrorCode::Storage, "Accepted slot lacks its recording witness");
                                    if (group->members.size() == 1) {
                                        memberships.push_back({group->canonical, group->canonical, binding});
                                    } else {
                                        play.bindText(1, binding.playsRecording.front());
                                        if (!play.next())
                                            fail(CoreErrorCode::Storage, "Accepted recording witness is missing");
                                        memberships.push_back({group->canonical, std::string(play.text(0)), binding});
                                        play.reset();
                                    }
                                } else {
                                    memberships.push_back({group->canonical, binding.target, binding});
                                }
                            }
                        }
                    }
                }
                matched = true;
                visit(capture, memberships);
            });
            return matched ? LocalCatalogueFileLookup::Matched : LocalCatalogueFileLookup::ManagedUnavailable;
        }
        return LocalCatalogueFileLookup::NotManaged;
    });
}

CoreResult<std::string> CoreStore::localArtistCanonical(std::string_view artist) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        Query row(db->sql, R"(SELECT c.public_id FROM identity i JOIN alias a ON a.member_rid=i.rid
            JOIN identity c ON c.rid=a.canon_rid WHERE i.public_id=?1 AND a.relation='same-as')", artist);
        return std::string(row.next() ? row.text(0) : artist);
    });
}

CoreResult<LocalArtistAliases> CoreStore::localArtistAliases(std::size_t maxBytes,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        LocalArtistAliases result;
        if (db->version < assertionSchemaVersion) return result;
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        Query rows(db->sql, R"(SELECT m.public_id,c.public_id FROM identity m
            CROSS JOIN alias a ON a.relation='same-as' AND a.member_rid=m.rid AND a.canon_rid<>m.rid
            CROSS JOIN identity c ON c.rid=a.canon_rid
            WHERE m.public_id>='artist_' AND m.public_id<'artist`')");
        std::size_t bytes = 0;
        while (rows.next()) {
            cancel.check();
            std::string member(rows.text(0));
            std::string canonical(rows.text(1));
            const auto entryBytes = 4 * sizeof(void *) + sizeof(std::pair<const std::string, std::string>)
                + member.capacity() + canonical.capacity();
            if (entryBytes > maxBytes || bytes > maxBytes - entryBytes) {
                result.canonical.clear();
                result.complete = false;
                return result;
            }
            bytes += entryBytes;
            result.canonical.emplace(std::move(member), std::move(canonical));
        }
        return result;
    });
}

CoreResult<std::vector<PendingFileRead>> CoreStore::pendingFileReads(std::string_view directory, unsigned limit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < captureSchemaVersion) fail(CoreErrorCode::MigrationRequired, "Pending files require a Core schema upgrade");
        if (!directory.empty()) checkScanPath(directory, true);
        if (!limit || limit > maxFilePlacementPage) fail(CoreErrorCode::ResourceRefused, "Invalid pending file limit");
        return detail::pendingFileReads(db->sql, directory, limit);
    });
}

CoreResult<std::optional<PendingFileRead>> CoreStore::pendingFileRead(std::string_view absolutePath) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < captureSchemaVersion) fail(CoreErrorCode::MigrationRequired, "Pending files require a Core schema upgrade");
        checkScanPath(absolutePath, true);
        return detail::pendingFileRead(db->sql, absolutePath);
    });
}

CoreResult<int> CoreStore::pendingFileCount() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < captureSchemaVersion) return 0;
        return detail::pendingFileCount(db->sql);
    });
}

CoreResult<std::shared_ptr<const binding::LocalBindingRestore>> CoreStore::prepareLocalBindingRestore(
    const CorePath &destination, const GenerationId &former, std::string_view bundleDigest, const CatalogueBatch &bundle)
{
    return storeResult([&] {
        if (former.text() == destination.generation.text() || bundleDigest.size() != 64)
            fail(CoreErrorCode::Rejected, "Invalid local binding restore coordinate");
        const auto sourcePath = checkedResult(CorePath::checked(destination.profile, former));
        auto source = checkedResult(CoreStore::open(sourcePath));
        if (source.db->version < bindingSchemaVersion || !checkBindingInstallation(source.db->sql))
            fail(CoreErrorCode::Unheld, "The selected installation has no original binding witness");
        const auto installation = checkedResult(source.installation());
        if (bundle.source.origin != installation.writerOrigin)
            fail(CoreErrorCode::Rejected, "The private bundle does not name the selected local emitter");

        std::map<std::string, musicdata::ByteView> carried;
        std::vector<std::string> files;
        for (const auto &record : bundle.records) {
            if (record.kind != musicdata::RecordKind::File && record.kind != musicdata::RecordKind::Link && record.kind != musicdata::RecordKind::Evidence)
                continue;
            const auto body = musicdata::decodeRecord(record.body, CatalogueBatch::maxRecordBytes);
            const auto id = musicdata::textMember(body, "id");
            if (id.empty()) continue;
            carried.emplace(id, record.body);
            if (record.kind == musicdata::RecordKind::File) files.emplace_back(id);
        }
        const auto unchangedRecord = [&](std::string_view id) {
            const auto found = carried.find(std::string(id));
            if (found == carried.end()) return false;
            const auto held = checkedResult(source.find(id));
            return held && std::ranges::equal(found->second, held->body);
        };
        auto result = std::shared_ptr<binding::LocalBindingRestore>(new binding::LocalBindingRestore);
        result->m_destination = destination.generation.text();
        result->m_generation = installation.localGeneration;
        result->m_origin = installation.writerOrigin;
        result->m_stamp = checkedResult(source.committedWriteStamp());
        result->m_digest = bundleDigest;
        for (const auto &file : files) {
            if (!unchangedRecord(file)) continue;
            Query row(source.db->sql, R"(SELECT c.recording,c.track,c.evidence,r.absolute_path,p.relative_path,
                w.root_device,w.root_inode,w.whole
                FROM identity i JOIN ops_file_capture c ON c.file_rid=i.rid
                JOIN ops_binding_content w ON w.file_rid=i.rid AND w.version=c.version
                JOIN ops_file_placement p ON p.file_rid=i.rid
                JOIN ops_file_root r ON r.root=p.root
                WHERE i.public_id=?1 AND w.whole IS NOT NULL AND p.present=1 AND p.pending=0
                AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds AND c.mtime_nanoseconds IS p.mtime_nanoseconds)", file);
            if (!row.next() || !unchangedRecord(row.text(2))) continue;
            for (const auto target : {row.text(0), row.text(1)}) {
                if (target.empty()) continue;
                const auto act = checkedResult(source.linkHeads({file, "file-of", EntityTarget{std::string(target)}}));
                if (act.state != LinkState::Accepted || act.negative || act.heads.ids.empty()
                    || !std::ranges::all_of(act.heads.ids, unchangedRecord)) continue;
                std::vector<std::string> playHeads;
                if (target == row.text(1)) {
                    const auto plays = checkedResult(source.linkHeads({std::string(target), "plays-recording",
                        EntityTarget{std::string(row.text(0))}}));
                    if (plays.state != LinkState::Accepted || plays.heads.ids.empty()
                        || !std::ranges::all_of(plays.heads.ids, unchangedRecord)) continue;
                    playHeads = plays.heads.ids;
                }
                if (result->m_sources.size() == binding::maxLocalBindingChanges)
                    fail(CoreErrorCode::ResourceRefused, "Local binding restore exceeds the proof limit");
                result->m_sources.push_back({file, std::string(target), std::string(row.text(0)), std::string(row.text(2)),
                    std::string(row.text(3)), std::string(row.text(4)), std::string(row.text(5)), std::string(row.text(6)),
                    std::string(row.text(7)), act.heads.ids, std::move(playHeads)});
            }
        }
        return std::shared_ptr<const binding::LocalBindingRestore>(std::move(result));
    });
}

std::expected<FileRatingObservation, MetadataBlob::DecodeError> CoreStore::CurrentFileCapture::ratingObservation() const
{
    return MetadataBlob::decodeChecked(archive, archiveSize, 256 * 1024).transform(observeFileRating);
}

CoreResult<std::optional<CoreStore::CurrentFileCapture>> CoreStore::currentFileCapture(std::string_view file) const
{
    return storeResult([&]() -> std::optional<CurrentFileCapture> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < captureSchemaVersion) fail(CoreErrorCode::MigrationRequired, "File captures require a Core schema upgrade");
        Query row(db->sql, R"(SELECT c.version,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,c.recording,
            c.evidence,c.track,c.archive,c.archive_size,c.subject_evidence,c.observed_at=0 FROM identity i JOIN ops_file_capture c ON c.file_rid=i.rid
            WHERE i.public_id=?1)", file);
        if (!row.next()) {
            if (db->version < adHocFileSchemaVersion) return {};
            Query adHoc(db->sql, R"(SELECT a.version,a.byte_size,a.mtime_seconds,a.mtime_nanoseconds,a.recording,
                a.evidence,a.archive,a.archive_size,a.subject_evidence,
                a.file_device,a.file_inode,a.ctime_seconds,a.ctime_nanoseconds
                FROM identity i JOIN ops_adhoc_file a ON a.file_rid=i.rid WHERE i.public_id=?1)", file);
            if (!adHoc.next()) return {};
            const auto raw = adHoc.bytes(6);
            CurrentFileCapture result{adHoc.integer(0),
                {adHoc.integer(1), adHoc.integer(2), static_cast<int>(adHoc.integer(3))},
                std::string(adHoc.text(4)), std::string(adHoc.text(5)), std::nullopt,
                musicdata::Bytes(raw.begin(), raw.end()), adHoc.integer(7), {}};
            result.witness = readNativeCapture(adHoc, 9, result.signature);
            const auto ids = musicdata::decodeRecord(adHoc.bytes(8));
            const auto *references = musicdata::get<musicdata::Value::Map>(&ids);
            if (!references) fail(CoreErrorCode::Storage, "Invalid current ad-hoc file evidence references");
            for (const auto &[subject, evidence] : *references)
                result.subjectEvidence.emplace_back(musicdata::asText(subject), musicdata::asText(evidence));
            return result;
        }
        const auto raw = row.bytes(7);
        CurrentFileCapture result{row.integer(0), {row.integer(1), row.integer(2), static_cast<int>(row.integer(3))},
            std::string(row.text(4)), std::string(row.text(5)),
            row.null(6) ? std::nullopt : std::optional(std::string(row.text(6))),
            musicdata::Bytes(raw.begin(), raw.end()), row.integer(8), {}};
        if (db->version >= bindingSchemaVersion) {
            Query witness(db->sql, R"(SELECT w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds FROM identity i
                JOIN ops_binding_content w ON w.file_rid=i.rid AND w.version=?2 WHERE i.public_id=?1)",
                file, result.version);
            if (witness.next()) result.witness = readNativeCapture(witness, 0, result.signature);
        }
        if (row.integer(10)) {
            result.signature.mtimeNanoseconds.reset();
            result.witness = ScanReadWitness{result.signature, 0, 0, 0, 0};
        }
        const auto ids = musicdata::decodeRecord(row.bytes(9));
        const auto *references = musicdata::get<musicdata::Value::Map>(&ids);
        if (!references) fail(CoreErrorCode::Storage, "Invalid current file evidence references");
        for (const auto &[subject, evidence] : *references)
            result.subjectEvidence.emplace_back(musicdata::asText(subject), musicdata::asText(evidence));
        return result;
    });
}

CoreResult<std::optional<RatingSelection>> CoreStore::ratingSelection(std::string_view path) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::MigrationRequired, "Rating selection needs the rating schema");
        std::optional<Transaction> read;
        if (db->writable) read.emplace(db->sql, false);
        return selectFileRating(db->sql, path);
    });
}

CoreResult<bool> CoreStore::isRatingPublicationSuccessor(std::string_view fileId,
    const ScanReadWitness &heldWitness, const ScanReadWitness &liveWitness) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (scanWitnessMatchesPersisted(heldWitness, liveWitness)) return true;
        if (db->version < ratingIntentSchemaVersion) return false;
        checkIdentity(fileId, "file");
        std::optional<Transaction> read;
        if (db->writable) read.emplace(db->sql, false);
        const auto fileRid = identityRow(db->sql, fileId);
        if (!fileRid) return false;
        const auto heldBytes = encodeRatingWitness(heldWitness);
        auto current = encodeRatingWitness(liveWitness);
        Query rows(db->sql, R"(SELECT native,delivered_native FROM ops_rating_intent
            WHERE file_rid=?1 AND disposition=?2 AND native IS NOT NULL AND delivered_native IS NOT NULL
            ORDER BY intent DESC)",
            *fileRid, static_cast<RowId>(RatingIntentState::Published));
        while (rows.next()) {
            const auto delivered = rows.bytes(1);
            if (!ratingWitnessBytesMatchPersisted(delivered, current)) continue;
            const auto before = rows.bytes(0);
            current.assign(before.begin(), before.end());
            if (ratingWitnessBytesMatchPersisted(current, heldBytes)) return true;
        }
        return false;
    });
}

CoreResult<std::vector<RatingReviewRow>> CoreStore::ratingReview(std::optional<std::int64_t> before) const
{
    return storeResult([&] {
        if (!db || db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::Unopened, "Rating store is unavailable");
        return readRatingReview(db->sql, before);
    });
}

CoreResult<std::vector<RatingSplitChoice>> CoreStore::ratingSplits(std::string_view recording) const
{
    return storeResult([&] {
        if (!db || db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::Unopened, "Rating store is unavailable");
        checkIdentity(recording, "recording");
        return readRatingSplits(db->sql, recording);
    });
}

CoreResult<std::vector<RatingReviewRow>> CoreStore::ratingDifferences(std::string_view recording,
    std::optional<std::string_view> split) const
{
    return storeResult([&] {
        if (!db || db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::Unopened, "Rating store is unavailable");
        checkIdentity(recording, "recording");
        return readRatingDifferences(db->sql, recording, split);
    });
}

namespace {

std::vector<std::pair<std::string, std::string>> confirmedAvailableRoots(const Database &db, RowId root)
{
    std::vector<std::pair<std::string, std::string>> roots;
    if (Query(db, "SELECT 1 FROM ops_file_root_unavailable WHERE root=?1", root).next())
        return roots;
    if (Query(db, R"(SELECT 1
            FROM ops_binding_root br
            JOIN ops_file_root r ON r.root=br.root AND r.epoch=br.epoch
            WHERE br.root=?1)", root).next()) {
        Query walk(db, R"(SELECT DISTINCT br.device,br.inode,w.root_device
            FROM ops_binding_root br
            JOIN ops_file_root r ON r.root=br.root AND r.epoch=br.epoch
            JOIN ops_file_scan_result sr ON sr.root=br.root AND sr.epoch=br.epoch AND sr.succeeded=1
            JOIN ops_file_placement p ON p.root=r.root AND p.present=1 AND p.pending=0
            JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
                AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
                AND c.mtime_nanoseconds IS p.mtime_nanoseconds
            JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
                AND w.root_inode=br.inode
            WHERE br.root=?1
                AND NOT EXISTS (SELECT 1 FROM ops_file_failure f
                    WHERE f.file_rid=p.file_rid AND f.version=p.version))", root);
        while (walk.next()) {
            if (!walk.null(0) && !walk.null(1) && !walk.null(2)
                && muzaiten::fs_identity::deviceStringsMatchPersisted(walk.text(2), walk.text(0))) {
                roots.emplace_back(std::string(walk.text(0)), std::string(walk.text(1)));
                break;
            }
        }
        return roots;
    }
    Query siblings(db, R"(SELECT DISTINCT w.root_device,w.root_inode
        FROM ops_file_placement p
        JOIN ops_file_root r ON r.root=p.root
        JOIN ops_file_scan_result sr ON sr.root=r.root AND sr.epoch=r.epoch AND sr.succeeded=1
        JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
        JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
        WHERE p.root=?1 AND p.present=1 AND p.pending=0
            AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
            AND c.mtime_nanoseconds IS p.mtime_nanoseconds
            AND NOT EXISTS (SELECT 1 FROM ops_file_failure f
                WHERE f.file_rid=p.file_rid AND f.version=p.version)
            AND w.root_device IS NOT NULL AND w.root_inode IS NOT NULL)", root);
    while (siblings.next()) {
        if (!siblings.null(0) && !siblings.null(1))
            roots.emplace_back(std::string(siblings.text(0)), std::string(siblings.text(1)));
    }
    return roots;
}

std::pair<std::string, std::string> resolveExpectedRoot(
    const Query &row, int contentDevCol, int contentInoCol, int walkDevCol, int walkInoCol,
    const std::vector<std::pair<std::string, std::string>> &confirmedRoots)
{
    if (!row.null(contentDevCol) && !row.null(contentInoCol))
        return {std::string(row.text(contentDevCol)), std::string(row.text(contentInoCol))};
    if (!row.null(walkDevCol) && !row.null(walkInoCol)) {
        const std::string_view dev = row.text(walkDevCol);
        const std::string_view ino = row.text(walkInoCol);
        const bool confirmed = std::ranges::any_of(confirmedRoots, [&](const auto &entry) {
            return muzaiten::fs_identity::deviceStringsMatchPersisted(entry.first, dev) && entry.second == ino;
        });
        if (confirmed)
            return {std::string(dev), std::string(ino)};
    }
    return {};
}

}

CoreResult<std::vector<RatingJournalEntry>> CoreStore::ratingJournals(std::int64_t after) const
{
    return storeResult([&] {
        if (!db || db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::Unopened, "Rating store is unavailable");
        std::vector<RatingJournalEntry> result;
        if (!localRatingInstallation(db->sql)) return result;
        std::map<RowId, std::vector<std::pair<std::string, std::string>>> confirmedByRoot;
        Query rows(db->sql, R"(SELECT p.intent,p.attempt,p.manifest,p.settled,i.disposition,
                EXISTS(SELECT 1 FROM ops_file_placement fp
                    JOIN ops_file_root_unavailable u ON u.root=fp.root
                    WHERE fp.file_rid=i.file_rid),
                r.absolute_path,w.root_device,w.root_inode,br.device,br.inode,
                fp.root
            FROM ops_rating_publication p JOIN ops_rating_intent i ON i.intent=p.intent
            JOIN ops_rating_act a ON a.edit=i.edit
            LEFT JOIN ops_file_placement fp ON fp.file_rid=i.file_rid
            LEFT JOIN ops_file_root r ON r.root=fp.root
            LEFT JOIN ops_file_capture c ON c.file_rid=i.file_rid
            LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            LEFT JOIN ops_binding_root br ON br.root=fp.root
            WHERE p.intent>?1 AND a.installation=?2 AND a.generation=?3 AND
            (p.settled=0
                OR (i.disposition=12 AND i.delivered_native IS NOT NULL AND substr(p.manifest,1,4)=x'00000001')
                OR (i.disposition<>11 AND i.disposition<>12 AND substr(p.manifest,1,4)=x'00000001'))
            ORDER BY p.intent LIMIT ?4)", after, sqlite3_db_filename(db->sql.get(), "main"),
            readInstallation(db->sql).localGeneration, maxRatingIntentPage);
        while (rows.next()) {
            const auto bytes = rows.bytes(2);
            const bool unavailable = rows.integer(5) != 0;
            std::vector<std::pair<std::string, std::string>> confirmed;
            if (!unavailable && !rows.null(11)) {
                const auto rootId = rows.integer(11);
                auto [it, inserted] = confirmedByRoot.try_emplace(rootId);
                if (inserted) it->second = confirmedAvailableRoots(db->sql, rootId);
                confirmed = it->second;
            }
            auto [expectedDevice, expectedInode] = resolveExpectedRoot(rows, 7, 8, 9, 10, confirmed);
            result.push_back({rows.integer(0), std::string(rows.text(1)),
                std::string(reinterpret_cast<const char *>(bytes.data()), bytes.size()),
                rows.integer(3) != 0, static_cast<RatingIntentState>(rows.integer(4)),
                unavailable,
                rows.null(6) ? std::string{} : std::string(rows.text(6)),
                std::move(expectedDevice),
                std::move(expectedInode),
                std::move(confirmed)});
        }
        return result;
    });
}

CoreResult<void> CoreStore::finishRatingRetirement(std::int64_t intent, std::string_view attempt)
{
    return storeResult([&] {
        if (!db || !db->writable || !localRatingInstallation(db->sql))
            fail(CoreErrorCode::WrongOwner, "Rating retirement requires the local owner");
        Transaction tx(db->sql);
        Query row(db->sql, R"(SELECT p.manifest FROM ops_rating_publication p
            JOIN ops_rating_intent i ON i.intent=p.intent JOIN ops_rating_act a ON a.edit=i.edit
            WHERE p.intent=?1 AND p.attempt=?2 AND p.settled=1 AND i.disposition=12
                AND i.delivered_native IS NOT NULL AND a.installation=?3 AND a.generation=?4)",
            intent, attempt, sqlite3_db_filename(db->sql.get(), "main"), readInstallation(db->sql).localGeneration);
        if (!row.next()) fail(CoreErrorCode::StaleRevision, "Rating retirement lost its completed receipt");
        const auto stored = row.bytes(0);
        auto proof = RatingPublicationProof::restore(
            std::string_view(reinterpret_cast<const char *>(stored.data()), stored.size()));
        if (!proof || proof->sideName.empty()) fail(CoreErrorCode::Storage, "Invalid rating retirement receipt");
        if (!proof->retired) {
            proof->retired = true;
            const auto receipt = proof->manifest();
            write(db->sql, "UPDATE ops_rating_publication SET manifest=?2 WHERE intent=?1", intent,
                musicdata::ByteView(reinterpret_cast<const std::uint8_t *>(receipt.data()), receipt.size()));
            recordStamp(db->sql);
        }
        tx.commit();
        PairProtocol::publish(*this);
    });
}

CoreResult<void> CoreStore::finishRatingCleanup(std::int64_t intent, std::string_view attempt)
{
    return storeResult([&] {
        if (!db || !db->writable || !localRatingInstallation(db->sql))
            fail(CoreErrorCode::WrongOwner, "Rating cleanup requires the local owner");
        Transaction tx(db->sql);
        Query row(db->sql, R"(SELECT i.disposition,p.manifest FROM ops_rating_publication p
            JOIN ops_rating_intent i ON i.intent=p.intent JOIN ops_rating_act a ON a.edit=i.edit
            WHERE p.intent=?1 AND p.attempt=?2 AND p.settled=1 AND i.disposition NOT IN (11,12)
                AND a.installation=?3 AND a.generation=?4)",
            intent, attempt, sqlite3_db_filename(db->sql.get(), "main"), readInstallation(db->sql).localGeneration);
        if (!row.next()) fail(CoreErrorCode::StaleRevision, "Rating cleanup lost its settled journal");
        const auto disposition = static_cast<RatingIntentState>(row.integer(0));
        const auto stored = row.bytes(1);
        auto proof = RatingPublicationProof::restore(
            std::string_view(reinterpret_cast<const char *>(stored.data()), stored.size()));
        if (!proof || (disposition != RatingIntentState::ExternalConflict && proof->sideName.empty()))
            fail(CoreErrorCode::Storage, "Invalid rating cleanup receipt");
        if (disposition == RatingIntentState::ExternalConflict) {
            if (!proof->preservedOriginalPath().empty())
                fail(CoreErrorCode::StaleRevision, "Preserved rating original still requires attention");
            if (!proof->retired) {
                proof->retired = true;
                const auto receipt = proof->manifest();
                write(db->sql, "UPDATE ops_rating_publication SET manifest=?2 WHERE intent=?1", intent,
                    musicdata::ByteView(reinterpret_cast<const std::uint8_t *>(receipt.data()), receipt.size()));
                recordStamp(db->sql);
            }
        } else {
            write(db->sql, "DELETE FROM ops_rating_publication WHERE intent=?1", intent);
            recordStamp(db->sql);
        }
        tx.commit();
        PairProtocol::publish(*this);
    });
}

CoreResult<void> CoreStore::recordRatingJournal(const RatingMirrorClaim &claim, std::string_view manifest)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::WrongOwner, "Rating journal requires the owner");
        Transaction tx(db->sql);
        if (readRatingClaim(db->sql, claim.intent, claim.attempt) != claim)
            fail(CoreErrorCode::StaleRevision, "Rating claim changed before recording the prepared file");
        if (manifest.empty() || manifest.size() > 8192)
            fail(CoreErrorCode::ResourceRefused, "Rating journal entry exceeds the proof limit");
        Query missingRoot(db->sql, R"(SELECT p.file_rid,r.absolute_path,p.relative_path,w.version
            FROM ops_rating_intent i
            JOIN ops_file_placement p ON p.file_rid=i.file_rid
            JOIN ops_file_root r ON r.root=p.root
            JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
            JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            WHERE i.intent=?1 AND (w.root_device IS NULL OR w.root_inode IS NULL))", claim.intent);
        if (missingRoot.next()) {
            if (const auto observed = binding::FileContentProof::observeRoot(
                    missingRoot.text(1), missingRoot.text(2), claim.witness)) {
                write(db->sql, R"(UPDATE ops_binding_content SET root_device=?2,root_inode=?3
                    WHERE file_rid=?1 AND version=?4 AND (root_device IS NULL OR root_inode IS NULL))",
                    missingRoot.integer(0), std::to_string(observed->device), std::to_string(observed->inode),
                    missingRoot.integer(3));
            }
        }
        write(db->sql, "INSERT INTO ops_rating_publication(intent,attempt,manifest) VALUES(?1,?2,?3)",
            claim.intent, claim.attempt, musicdata::ByteView(reinterpret_cast<const std::uint8_t *>(manifest.data()),
                manifest.size()));
        recordStamp(db->sql);
        tx.commit();
        const auto witnessed = storeResult([&] { PairProtocol::publish(*this); });
        if (!witnessed)
            fail(CoreErrorCode::RecoveryRequired, "Prepared rating journal could not be acknowledged. " + witnessed.error().detail);
    });
}

CoreResult<void> CoreStore::fenceRatingPublication(const RatingMirrorClaim &claim, const std::function<void()> &publish)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::WrongOwner, "Rating publication requires the owner");
        Transaction tx(db->sql);
        if (readRatingClaim(db->sql, claim.intent, claim.attempt) != claim
            || !Query(db->sql, "SELECT 1 FROM ops_rating_publication WHERE intent=?1 AND attempt=?2 AND settled=0",
                claim.intent, claim.attempt).next())
            fail(CoreErrorCode::StaleRevision, "Rating authorization changed before publication");
        publish();
        tx.commit();
    });
}

namespace {

struct AuthorizedBindingTarget {
    std::string target;
    std::vector<std::string> links;
    std::vector<std::string> playsRecording;
    std::string release;
};

std::optional<std::vector<std::string>> decodeStringList(const musicdata::Value &value)
{
    const auto *items = musicdata::get<musicdata::Value::Array>(&value);
    if (!items) return {};
    std::vector<std::string> result;
    result.reserve(items->size());
    for (const auto &item : *items) {
        const auto text = musicdata::asText(item);
        if (text.empty()) return {};
        result.emplace_back(text);
    }
    return result;
}

std::vector<std::string> decodeActRecordingGroup(musicdata::ByteView encoded)
{
    try {
        const auto decoded = musicdata::decodeRecord(encoded);
        const auto *basis = musicdata::get<musicdata::Value::Array>(&decoded);
        if (!basis || basis->empty()) return {};
        std::optional<musicdata::Value> unpacked;
        if (const auto *fresh = musicdata::get<musicdata::Bytes>(&basis->front())) {
            unpacked = musicdata::decodeRecord(*fresh);
            basis = musicdata::get<musicdata::Value::Array>(&*unpacked);
        }
        if (!basis || basis->size() != 2) return {};
        auto recordings = decodeStringList((*basis)[1]);
        if (!recordings || recordings->empty()) return {};
        for (const auto &id : *recordings) {
            if (musicdata::prefix(id) != "recording") return {};
        }
        std::ranges::sort(*recordings);
        return std::move(*recordings);
    } catch (const musicdata::CodecError &) {
        return {};
    }
}

std::vector<AuthorizedBindingTarget> decodeIntentBindingTargets(musicdata::ByteView encoded)
{
    std::vector<AuthorizedBindingTarget> targets;
    try {
        const auto decoded = musicdata::decodeRecord(encoded);
        const auto *rows = musicdata::get<musicdata::Value::Array>(&decoded);
        if (!rows || rows->empty()) return {};
        targets.reserve(rows->size());
        for (const auto &entry : *rows) {
            const auto *fields = musicdata::get<musicdata::Value::Array>(&entry);
            if (!fields || fields->size() != 4) return {};
            const auto target = musicdata::asText((*fields)[0]);
            auto links = decodeStringList((*fields)[1]);
            auto plays = decodeStringList((*fields)[2]);
            if (target.empty() || !links || !plays) return {};
            targets.push_back({std::string(target), std::move(*links), std::move(*plays),
                std::string(musicdata::asText((*fields)[3]))});
        }
    } catch (const musicdata::CodecError &) {
        return {};
    }
    return targets;
}

bool trackPlaysRecording(const Database &db, std::string_view trackId, std::string_view recordingId)
{
    return Query(db, R"(SELECT 1 FROM identity t
        JOIN track tr ON tr.track_rid=t.rid
        JOIN link_key k ON k.from_rid=t.rid
        WHERE t.public_id=?1 AND k.relation='plays-recording' AND k.to_term=?2 AND k.state=3
        LIMIT 1)", trackId, recordingId).next();
}

std::optional<CaptureReconcileTarget> resolvePriorCapture(const Database &db, RowId fileRid, std::string_view fileId,
    std::string_view intentEvidence, std::span<const AuthorizedBindingTarget> intentTargets)
{
    Query primary(db, R"(SELECT e.rid,e.origin_rid,s.public_id,r.body
        FROM identity i JOIN evidence e ON e.rid=i.rid
        JOIN identity s ON s.rid=e.subject_rid JOIN record r ON r.rid=e.rid
        WHERE i.public_id=?1 AND e.kind='private-metadata/1')", intentEvidence);
    if (!primary.next() || musicdata::prefix(primary.text(2)) != "recording") return {};
    const auto primaryBody = musicdata::decodeRecord(primary.bytes(3));
    const auto *primarySource = musicdata::member(musicdata::member(primaryBody, "value"), "source");
    if (!primarySource || musicdata::textMember(*primarySource, "file") != fileId) return {};
    CaptureReconcileTarget target;
    target.recording = std::string(primary.text(2));
    target.evidenceRid = primary.integer(0);
    musicdata::setMember(target.subjectEvidence, target.recording, musicdata::stringValue(intentEvidence));
    const auto *observedAt = musicdata::get<std::uint64_t>(musicdata::member(primaryBody, "at"));
    if (!primary.null(1) && observedAt) {
        Query siblings(db, R"(SELECT s.public_id,i.public_id,r.body
            FROM evidence e JOIN identity s ON s.rid=e.subject_rid
            JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
            WHERE e.origin_rid=?1 AND e.rid<?2 AND e.kind='private-metadata/1'
            ORDER BY e.rid DESC LIMIT 16)", primary.integer(1), primary.integer(0));
        while (siblings.next()) {
            const auto body = musicdata::decodeRecord(siblings.bytes(2));
            const auto *at = musicdata::get<std::uint64_t>(musicdata::member(body, "at"));
            const auto *source = musicdata::member(musicdata::member(body, "value"), "source");
            if (!at || *at != *observedAt || !source || musicdata::textMember(*source, "file") != fileId)
                break;
            const auto subject = siblings.text(0);
            const auto evidenceId = siblings.text(1);
            musicdata::setMember(target.subjectEvidence, subject, musicdata::stringValue(evidenceId));
            const auto kind = musicdata::prefix(subject);
            if (kind == "release" && !target.release) target.release.emplace(subject);
            else if (kind == "track" && !target.track) target.track.emplace(subject);
            else if (kind == "release_group" && !target.releaseGroup) target.releaseGroup.emplace(subject);
            else if (kind == "work" && !target.work) target.work.emplace(subject);
        }
    }
    if (!target.track) {
        // Position metadata may be removed while the scanner retains its held track slot.
        // Recover the retained track only from durable authorization or capture history
        // recorded at or before the authorized evidence cutoff.
        std::optional<std::string> authorizedTrack;
        bool multipleAuthorized = false;
        for (const auto &binding : intentTargets) {
            if (musicdata::prefix(binding.target) != "track") continue;
            if (!trackPlaysRecording(db, binding.target, target.recording)) continue;
            if (authorizedTrack && *authorizedTrack != binding.target) {
                multipleAuthorized = true;
                break;
            }
            authorizedTrack = binding.target;
        }
        if (authorizedTrack && !multipleAuthorized) {
            target.track = std::move(*authorizedTrack);
        } else {
            const auto witnessed = witnessedFileTrackSlots(db, fileRid, target.recording, primary.integer(0));
            Query heldTrack(db, R"(SELECT c.track,c.evidence FROM ops_file_capture c
                WHERE c.file_rid=?1 AND c.recording=?2 AND c.track IS NOT NULL)", fileRid, target.recording);
            if (heldTrack.next()) {
                const auto candidate = heldTrack.text(0);
                const auto heldEvidenceRid = identityRow(db, heldTrack.text(1));
                const bool atOrBeforeAuth = heldEvidenceRid && *heldEvidenceRid <= primary.integer(0);
                const bool preAuthWitnessed = std::ranges::any_of(witnessed, [&](const auto &entry) {
                    return entry.second.track == candidate;
                });
                if ((atOrBeforeAuth || preAuthWitnessed)
                    && trackPlaysRecording(db, candidate, target.recording)) {
                    const bool anchored = Query(db, R"(SELECT 1 FROM ops_file_slot_assertion o
                            JOIN identity t ON t.rid=o.track_rid
                            WHERE o.file_rid=?1 AND t.public_id=?2
                        UNION ALL SELECT 1 FROM link_key k
                            WHERE k.from_rid=?1 AND k.relation='file-of' AND k.to_term=?2 AND k.state=3
                        LIMIT 1)", fileRid, candidate).next();
                    if (anchored) target.track.emplace(candidate);
                }
            }
            if (!target.track && witnessed.size() == 1)
                target.track.emplace(witnessed.begin()->second.track);
        }
    }
    return target;
}

bool hasInterveningCapture(const Database &db, std::string_view fileId, RowId authEvidenceRid,
    std::string_view currentEvidence)
{
    const auto currentRid = identityRow(db, currentEvidence);
    if (!currentRid || *currentRid <= authEvidenceRid) return false;
    const auto writerOriginRid = identityRow(db, readInstallation(db).writerOrigin);
    if (!writerOriginRid) return true;
    Query rows(db, R"(SELECT r.body FROM evidence e
        JOIN entity s ON s.rid=e.subject_rid AND s.kind='recording'
        JOIN record r ON r.rid=e.rid
        WHERE e.origin_rid=?1 AND e.kind='private-metadata/1'
          AND e.rid>?2 AND e.rid<?3)",
        *writerOriginRid, authEvidenceRid, *currentRid);
    while (rows.next()) {
        const auto body = musicdata::decodeRecord(rows.bytes(0));
        const auto *source = musicdata::member(musicdata::member(body, "value"), "source");
        if (source && musicdata::textMember(*source, "file") == fileId) return true;
    }
    return false;
}

struct PendingSourceProof {
    std::string_view evidence;
    SourceProof content;
};

bool hasRestoredLineage(const Database &db, RowId fileRid,
    const std::function<bool(std::string_view)> &inRecordingGroup,
    std::string_view currentEvidence, const SourceProof &currentProof,
    const std::optional<PendingSourceProof> &pendingSourceProof, GraphBudget &budget)
{
    Query rows(db, R"(SELECT source.rule,source.target,previous.recording,
            source.capture_evidence,source.digest
        FROM ops_binding_source source
        LEFT JOIN ops_binding_restore previous ON source.rule=?2
            AND previous.file_rid=source.former_rid AND previous.target=source.target
            AND previous.status='qualified'
        JOIN link_key k ON k.from_rid=source.file_rid AND k.relation='file-of' AND k.to_term=source.target
        WHERE source.file_rid=?1 AND source.rule IN (?2,?3) AND k.state=3
        ORDER BY source.target)",
        fileRid, binding::restoredBindingRule, binding::localMoveRule);
    bool matched = false;
    while (rows.next()) {
        budget.step();
        const auto rule = rows.text(0);
        const auto target = rows.text(1);
        const auto evidence = rows.text(3);
        const auto digest = rows.text(4);
        const bool matchesCurrent = !currentEvidence.empty()
            && evidence == currentEvidence && currentProof.matches(digest);
        const bool matchesPending = pendingSourceProof && !pendingSourceProof->evidence.empty()
            && evidence == pendingSourceProof->evidence && pendingSourceProof->content.matches(digest);
        if (!matchesCurrent && !matchesPending) continue;
        if (rule == binding::restoredBindingRule) {
            if (rows.null(2)) continue;
            if (!inRecordingGroup(rows.text(2))) return false;
            matched = true;
            continue;
        }
        const auto kind = musicdata::prefix(target);
        if (kind == "recording") {
            if (!inRecordingGroup(target)) return false;
            matched = true;
            continue;
        }
        if (kind == "track") {
            const auto trackGroup = readCanonical(db, AliasRelation::SameAs, target, GraphTrust{}, budget);
            bool hasPlay = false;
            for (const auto &member : trackGroup.members) {
                Query plays(db, R"(SELECT k.to_term,k.state FROM identity t
                    JOIN link_key k ON k.from_rid=t.rid
                    WHERE t.public_id=?1 AND k.relation='plays-recording' AND k.state IN (3,4))", member);
                while (plays.next()) {
                    budget.step();
                    if (plays.integer(1) != static_cast<RowId>(musicdata::LinkState::Accepted)
                        || !inRecordingGroup(plays.text(0)))
                        return false;
                    hasPlay = true;
                }
            }
            if (!hasPlay) return false;
            matched = true;
        }
    }
    return matched;
}

bool intentTargetsAccepted(const Database &db, RowId fileRid, std::span<const AuthorizedBindingTarget> targets,
    std::span<const std::string> authorizedRecordings, std::span<const std::string> liveRecordings,
    std::string_view currentEvidence, const SourceProof &currentProof,
    const std::optional<PendingSourceProof> &pendingSourceProof = {})
{
    if (targets.empty() || authorizedRecordings.empty() || liveRecordings.empty()) return false;
    const auto inRecordingGroup = [&](std::string_view recording) {
        return std::ranges::binary_search(authorizedRecordings, recording)
            && std::ranges::binary_search(liveRecordings, recording);
    };
    GraphBudget budget;
    Query cap(db, "SELECT recording,track FROM ops_file_capture WHERE file_rid=?1", fileRid);
    const bool hasCap = cap.next();
    const std::string capRecording = hasCap ? std::string(cap.text(0)) : std::string{};
    const auto capTrack = hasCap && !cap.null(1) ? std::optional<std::string>(cap.text(1)) : std::nullopt;
    const std::optional<std::string_view> capTrackView = capTrack
        ? std::optional<std::string_view>(*capTrack) : std::nullopt;
    const bool restored = hasRestoredLineage(db, fileRid, inRecordingGroup,
        currentEvidence, currentProof, pendingSourceProof, budget);
    const auto isProvisionalRecording = [&](std::string_view target) {
        return restored && !capRecording.empty() && target == capRecording
            && provisionalScannerRecording(db, fileRid, target, capTrackView);
    };
    const auto isProvisionalTrack = [&](std::string_view target) {
        return restored && capTrackView && target == *capTrackView && !capRecording.empty()
            && provisionalScannerTrack(db, fileRid, target, capRecording);
    };

    std::set<std::string, std::less<>> authorizedTargets;
    std::set<std::string, std::less<>> authorizedTrackMembers;
    std::optional<std::string> authorizedEdition;
    for (const auto &binding : targets) {
        if (!Query(db, R"(SELECT 1 FROM link_key
                WHERE from_rid=?1 AND relation='file-of' AND to_term=?2 AND state=3)",
                fileRid, binding.target).next())
            return false;
        authorizedTargets.insert(binding.target);
        const auto kind = musicdata::prefix(binding.target);
        if (kind == "recording") {
            if (!inRecordingGroup(binding.target)) return false;
            continue;
        }
        if (kind != "track") return false;
        Query owner(db, R"(SELECT r.public_id FROM identity t
            JOIN track tr ON tr.track_rid=t.rid JOIN identity r ON r.rid=tr.release_rid
            WHERE t.public_id=?1)", binding.target);
        const bool hasRelease = owner.next();
        const std::string releaseId = hasRelease ? std::string(owner.text(0)) : std::string{};
        if (!binding.release.empty() && (!hasRelease || releaseId != binding.release))
            return false;
        const bool provisionalTrack = isProvisionalTrack(binding.target);
        if (!provisionalTrack) {
            if (!hasRelease) return false;
            if (authorizedEdition && *authorizedEdition != releaseId) return false;
            authorizedEdition = releaseId;
        }
        if (binding.playsRecording.empty()) return false;
        const auto trackGroup = readCanonical(db, AliasRelation::SameAs, binding.target, GraphTrust{}, budget);
        for (const auto &playRevision : binding.playsRecording) {
            Query witnessed(db, R"(SELECT src.public_id,k.to_term,k.state,l.state,
                    EXISTS(SELECT 1 FROM link_head h WHERE h.k=k.k AND h.rid=l.rid)
                FROM identity rev
                JOIN link l ON l.rid=rev.rid
                JOIN link_key k ON k.k=l.k
                JOIN identity src ON src.rid=k.from_rid
                WHERE rev.public_id=?1 AND k.relation='plays-recording')", playRevision);
            if (!witnessed.next()
                || witnessed.integer(2) != static_cast<RowId>(musicdata::LinkState::Accepted)
                || witnessed.text(3) != "accepted"
                || witnessed.integer(4) == 0
                || !std::ranges::binary_search(trackGroup.members, witnessed.text(0))
                || !inRecordingGroup(witnessed.text(1)))
                return false;
        }
        bool hasAcceptedPlay = false;
        for (const auto &trackMember : trackGroup.members) {
            Query plays(db, R"(SELECT k.to_term,k.state
                FROM identity t JOIN link_key k ON k.from_rid=t.rid
                WHERE t.public_id=?1 AND k.relation='plays-recording' AND k.state IN (3,4))", trackMember);
            while (plays.next()) {
                budget.step();
                if (plays.integer(1) != static_cast<RowId>(musicdata::LinkState::Accepted)
                    || !inRecordingGroup(plays.text(0)))
                    return false;
                hasAcceptedPlay = true;
            }
        }
        if (!hasAcceptedPlay) return false;
        if (!provisionalTrack) {
            for (const auto &trackMember : trackGroup.members)
                authorizedTrackMembers.insert(trackMember);
        }
    }

    // Every live accepted or conflicted file-of link on the file must belong to
    // the authorized binding group or satisfy the proved provisional scanner
    // allowance for a restored or moved placement.
    Query live(db, R"(SELECT to_term,state FROM link_key
        WHERE from_rid=?1 AND relation='file-of' AND state IN (3,4))", fileRid);
    while (live.next()) {
        budget.step();
        if (live.integer(1) != static_cast<RowId>(musicdata::LinkState::Accepted))
            return false;
        const auto target = live.text(0);
        if (authorizedTargets.contains(target)) continue;
        const auto kind = musicdata::prefix(target);
        if (kind == "recording") {
            if (inRecordingGroup(target) || isProvisionalRecording(target))
                continue;
            return false;
        }
        if (kind == "track") {
            if (isProvisionalTrack(target))
                continue;
            if (!authorizedTrackMembers.contains(target))
                return false;
            Query owner(db, R"(SELECT r.public_id FROM identity t
                JOIN track tr ON tr.track_rid=t.rid JOIN identity r ON r.rid=tr.release_rid
                WHERE t.public_id=?1)", target);
            if (!owner.next()) return false;
            if (authorizedEdition && owner.text(0) != *authorizedEdition)
                return false;
            continue;
        }
        return false;
    }
    return true;
}

bool intentLineageCurrent(const Database &db, RowId fileRid, std::span<const AuthorizedBindingTarget> targets,
    std::span<const std::string> authorizedRecordings, std::span<const std::string> liveRecordings,
    std::string_view currentEvidence, const SourceProof &currentProof)
{
    if (!intentTargetsAccepted(db, fileRid, targets, authorizedRecordings, liveRecordings,
            currentEvidence, currentProof))
        return false;
    for (const auto &binding : targets) {
        if (Query(db, R"(SELECT 1 FROM ops_binding_source s
                JOIN link_key k ON k.from_rid=s.file_rid AND k.relation='file-of' AND k.to_term=s.target
                WHERE s.file_rid=?1 AND s.target=?2
                  AND NOT (s.capture_evidence=?3 AND (s.digest IS ?4 OR s.digest IS ?5 OR s.digest IS ?6))
                  AND NOT EXISTS (
                      SELECT 1 FROM link_head h JOIN link l ON l.rid=h.rid
                      WHERE h.k=k.k AND l.state='accepted'
                        AND NOT EXISTS (SELECT 1 FROM ops_binding_revision own WHERE own.revision=h.rid)
                  )
                LIMIT 1)", fileRid, binding.target, currentEvidence,
                currentProof.whole, currentProof.audio, currentProof.inode).next())
            return false;
    }
    return true;
}

bool scannerOwnedLinkSuccessor(const Database &db, RowId fileRid, std::string_view target,
    const std::vector<std::string> &originalHeads, const std::vector<std::string> &currentHeads)
{
    if (originalHeads.size() != 1 || currentHeads.size() != 1 || originalHeads == currentHeads)
        return false;
    const auto headRid = identityRow(db, currentHeads.front());
    if (!headRid) return false;
    const auto kind = musicdata::prefix(target);
    const bool owned = kind == "track"
        ? Query(db, R"(SELECT 1 FROM ops_file_slot_assertion o
                JOIN identity t ON t.rid=o.track_rid
                WHERE o.file_rid=?1 AND t.public_id=?2 AND o.revision_rid=?3)",
                fileRid, target, *headRid).next()
        : (kind == "recording"
            && Query(db, R"(SELECT 1 FROM ops_binding_scan_recording
                WHERE file_rid=?1 AND revision_rid=?2)", fileRid, *headRid).next());
    if (!owned) return false;
    Query keyRow(db, R"(SELECT k FROM link_key
        WHERE from_rid=?1 AND relation='file-of' AND to_term=?2)", fileRid, target);
    if (!keyRow.next()) return false;
    const auto key = keyRow.integer(0);
    std::map<RowId, std::vector<RowId>> parents;
    Query edges(db, "SELECT child,parent FROM link_parent WHERE k=?1 AND disposition=1", key);
    while (edges.next()) parents[edges.integer(0)].push_back(edges.integer(1));
    std::set<RowId> ancestors;
    std::vector<RowId> stack{*headRid};
    while (!stack.empty()) {
        const auto cur = stack.back();
        stack.pop_back();
        if (const auto it = parents.find(cur); it != parents.end()) {
            for (const RowId parent : it->second) {
                if (ancestors.insert(parent).second) stack.push_back(parent);
            }
        }
    }
    return std::ranges::all_of(originalHeads, [&](const std::string &orig) {
        const auto origRid = identityRow(db, orig);
        return origRid && ancestors.contains(*origRid);
    });
}

std::optional<musicdata::Bytes> refreshReconciledIntentBinding(const Database &db, RowId fileRid,
    std::string_view fileId, musicdata::ByteView originalBinding, const CaptureReconcileTarget &prior,
    const CoreInvalidation &invalidation)
{
    const auto invalidatedTarget = [&](std::string_view target) {
        return std::ranges::any_of(invalidation.links, [&](const LinkKey &key) {
            const auto *endpoint = std::get_if<EntityTarget>(&key.to);
            return key.from == fileId && key.relation == "file-of" && endpoint && endpoint->id == target;
        });
    };
    auto decoded = musicdata::decodeRecord(originalBinding);
    auto *rows = std::get_if<musicdata::Value::Array>(&decoded.data);
    if (!rows) return {};
    bool updated = false;
    for (auto &entry : *rows) {
        auto *fields = std::get_if<musicdata::Value::Array>(&entry.data);
        if (!fields || fields->size() != 4) return {};
        const auto target = musicdata::asText((*fields)[0]);
        if (target != prior.recording && (!prior.track || target != *prior.track)) continue;
        std::vector<std::string> heads;
        Query linkRows(db, R"(SELECT i.public_id FROM link_key k
            JOIN link_head h ON h.k=k.k JOIN identity i ON i.rid=h.rid
            WHERE k.from_rid=?1 AND k.relation='file-of' AND k.to_term=?2 AND k.state=3)",
            fileRid, target);
        while (linkRows.next()) heads.emplace_back(linkRows.text(0));
        if (heads.empty()) return {};
        std::ranges::sort(heads);
        const auto originalHeads = decodeStringList((*fields)[1]);
        if (!originalHeads) return {};
        if (!invalidatedTarget(target)
            && !scannerOwnedLinkSuccessor(db, fileRid, target, *originalHeads, heads))
            continue;
        musicdata::Value::Array values;
        values.reserve(heads.size());
        for (const auto &head : heads) values.push_back(musicdata::Value{head});
        (*fields)[1] = musicdata::Value{std::move(values)};
        updated = true;
    }
    if (!updated) return {};
    return musicdata::encodeRecord(decoded);
}

}

CoreResult<RatingPublicationSettlement> CoreStore::settleRatingPublication(std::int64_t intent, std::string_view attempt,
    RatingIntentState state, bool journal, const RatingPublicationRead *published, bool &invalidated, bool &captured,
    bool fileModified, const std::optional<RatingConflictWitness> &conflictWitness)
{
    return storeResult([&]() -> RatingPublicationSettlement {
        if (!db || !db->writable || !localRatingInstallation(db->sql))
            fail(CoreErrorCode::WrongOwner, "Rating completion requires the local owner");
        Transaction tx(db->sql);
        Query held(db->sql, R"(SELECT i.disposition,i.attempt,p.attempt,p.settled,i.file_rid,i.version,i.evidence,
                i.native,p.manifest,i.binding,a.recording,a.basis
            FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
            LEFT JOIN ops_rating_publication p ON p.intent=i.intent
            WHERE i.intent=?1)", intent);
        if (!held.next() || (journal ? held.text(2) != attempt : held.text(1) != attempt || !held.null(2)))
            fail(CoreErrorCode::StaleRevision, "Rating attempt changed before completion");

        std::optional<RatingPublicationProof> proof;
        if (journal && !held.null(8)) {
            const auto raw = held.bytes(8);
            auto restored = RatingPublicationProof::restore(
                std::string_view(reinterpret_cast<const char *>(raw.data()), raw.size()));
            if (!restored) fail(CoreErrorCode::Storage, "Invalid rating publication manifest");
            proof = std::move(*restored);
        }
        if (journal && held.integer(3)) {
            const auto settledState = static_cast<RatingIntentState>(held.integer(0));
            const auto preserved = settledState == RatingIntentState::ExternalConflict && proof
                ? proof->preservedOriginalPath() : std::string{};
            const bool needsCleanup = proof && !proof->sideName.empty() && !proof->retired
                && settledState != RatingIntentState::Matching
                && settledState != RatingIntentState::Published
                && (settledState != RatingIntentState::ExternalConflict || preserved.empty());
            PairProtocol::publish(*this);
            return {settledState, preserved, needsCleanup};
        }

        const auto previous = static_cast<RatingIntentState>(held.integer(0));
        const bool terminalPrior = previous == RatingIntentState::Superseded || previous == RatingIntentState::Cancelled;
        const bool terminalNoOp = terminalPrior && proof && proof->sideName.empty();
        std::string journalRootPath, journalRootDevice, journalRootInode;
        std::vector<std::pair<std::string, std::string>> confirmedRoots;
        if (journal && !terminalNoOp) {
            Query rootRow(db->sql, R"(SELECT p.root,r.absolute_path,
                    EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root),
                    w.root_device,w.root_inode,br.device,br.inode
                FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root
                LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
                LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
                LEFT JOIN ops_binding_root br ON br.root=p.root
                WHERE p.file_rid=?1 LIMIT 1)", held.integer(4));
            if (rootRow.next()) {
                if (rootRow.integer(2) != 0)
                    fail(CoreErrorCode::StaleRevision, "Rating scan root is currently unavailable");
                journalRootPath = std::string(rootRow.text(1));
                confirmedRoots = confirmedAvailableRoots(db->sql, rootRow.integer(0));
                std::tie(journalRootDevice, journalRootInode) =
                    resolveExpectedRoot(rootRow, 3, 4, 5, 6, confirmedRoots);
                if (proof && !proof->scanRootReachable(journalRootPath, journalRootDevice, journalRootInode, confirmedRoots))
                    fail(CoreErrorCode::StaleRevision, "Rating scan root is currently unavailable");
            }
        }

        const auto matchingLive = [&] {
            if (!journal || !proof || !proof->sideName.empty()) return false;
            if (!held.null(7)) {
                const auto expectedBefore = encodeRatingWitness(proof->before);
                if (!ratingWitnessBytesMatchPersisted(held.bytes(7), expectedBefore)) return false;
            }
            return proof->verifyAnchoredWitness(proof->before);
        };
        const auto bytesToHex = [](std::string_view raw) {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string hex;
            hex.reserve(raw.size() * 2);
            for (const unsigned char b : raw) {
                hex.push_back(kHex[b >> 4]);
                hex.push_back(kHex[b & 0x0F]);
            }
            return hex;
        };
        const auto publishedFileMatches = [&] {
            if (!published) return false;
            if (proof) {
                if (proof->sideName.empty() || proof->sourcePath != published->tags.path) return false;
                if (published->witness.signature != proof->output.signature
                    || !muzaiten::fs_identity::devicesMatchPersisted(proof->output.device, published->witness.device)
                    || published->witness.inode != proof->output.inode)
                    return false;
                if (!proof->verifyAnchoredWitness(published->witness)) return false;
            } else if (scanPathWitness(published->tags.path) != published->witness) {
                return false;
            }
            if (published->content) {
                if (published->content->witness() != published->witness
                    || published->content->duration() != published->tags.duration)
                    return false;
                if (proof && (!published->content->whole()
                        || published->content->whole()->sha256 != bytesToHex(proof->outputHash)))
                    return false;
            }
            return true;
        };

        const auto incomingState = state;
        if (state == RatingIntentState::Matching && !matchingLive())
            state = RatingIntentState::ExternalConflict;
        if (state == RatingIntentState::Published && !publishedFileMatches())
            state = RatingIntentState::ExternalConflict;
        std::optional<RatingConflictWitness> expectedConflict =
            incomingState == RatingIntentState::ExternalConflict ? conflictWitness : std::nullopt;
        const auto validateExternalConflict = [&](bool initialCheck) {
            if (!journal || terminalNoOp || state != RatingIntentState::ExternalConflict || !proof)
                return;
            if (!journalRootPath.empty()
                && !proof->scanRootReachable(journalRootPath, journalRootDevice, journalRootInode, confirmedRoots))
                fail(CoreErrorCode::StaleRevision, "Rating scan root is currently unavailable");
            const auto live = proof->observeConflictWitness(journalRootPath);
            if (!live)
                fail(CoreErrorCode::StaleRevision, "Rating conflict state could not be verified");
            if (expectedConflict) {
                if (*live != *expectedConflict)
                    fail(CoreErrorCode::StaleRevision, "Rating file state changed before conflict acknowledgement");
                if (proof->sideName.empty() && matchingLive())
                    fail(CoreErrorCode::StaleRevision, "Matching rating returned before conflict acknowledgement");
            } else {
                if (proof->sideName.empty() && matchingLive())
                    fail(CoreErrorCode::StaleRevision, "Matching rating returned before conflict acknowledgement");
                if (!proof->sideName.empty() && incomingState == RatingIntentState::ExternalConflict
                    && proof->matchesIntactLayout(*live))
                    fail(CoreErrorCode::StaleRevision, "Published rating layout returned before conflict acknowledgement");
                if (initialCheck)
                    expectedConflict = *live;
            }
        };
        validateExternalConflict(true);

        CatalogueCommit captureChange;
        std::optional<CompleteFileCapture> capture;
        std::optional<std::pair<std::string, std::string>> verifiedRootLocation;
        bool reconciled = false;
        bool structureChanged = false;
        if (state == RatingIntentState::Matching && !terminalPrior) {
            const auto fileRid = held.integer(4);
            const std::string intentEvidence = held.null(6) ? std::string{} : std::string(held.text(6));
            const auto intentTargets = decodeIntentBindingTargets(held.bytes(9));
            const std::string actRecording(held.text(10));
            const auto authorizedRecordings = decodeActRecordingGroup(held.bytes(11));
            const bool validActGroup = !authorizedRecordings.empty()
                && std::ranges::binary_search(authorizedRecordings, actRecording);
            GraphBudget groupBudget;
            const auto liveRecordings = validActGroup
                ? readCanonical(db->sql, AliasRelation::SameAs, actRecording, GraphTrust{}, groupBudget).members
                : std::vector<std::string>{};
            const std::string beforeHex = bytesToHex(proof->beforeHash);
            Query current(db->sql, R"(SELECT p.present,p.pending,p.version,r.absolute_path,p.relative_path,
                    NOT EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root),
                    NOT EXISTS(SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid),
                    p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,
                    c.version,c.evidence,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,
                    w.version,w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,w.whole
                FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root
                LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
                LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
                WHERE p.file_rid=?1)", fileRid);
            if (!current.next() || !current.integer(0) || current.integer(1)
                || !current.integer(5) || !current.integer(6) || current.null(10))
                fail(CoreErrorCode::StaleRevision, "Matching rating file placement or capture is not current");
            const ScanFileSignature placeSig{current.integer(7), current.integer(8),
                current.null(9) ? std::nullopt : std::optional(static_cast<int>(current.integer(9)))};
            const ScanFileSignature capSig{current.integer(12), current.integer(13),
                current.null(14) ? std::nullopt : std::optional(static_cast<int>(current.integer(14)))};
            if (current.integer(2) != current.integer(10) && (placeSig != capSig || current.null(15)))
                fail(CoreErrorCode::StaleRevision, "Matching rating file placement or capture is not current");
            const std::string rootPath(current.text(3));
            const std::string expectedPath = rootPath + (rootPath == "/" ? "" : "/") + std::string(current.text(4));
            if (expectedPath != proof->sourcePath)
                fail(CoreErrorCode::StaleRevision, "Matching rating file locator changed before acknowledgement");
            const auto capWitness = !current.null(15) ? readNativeCapture(current, 16, capSig) : std::nullopt;
            if (!capWitness || !scanWitnessMatchesPersisted(*capWitness, proof->before))
                fail(CoreErrorCode::StaleRevision, "Matching rating capture no longer matches the file");
            const std::string capEvidence = current.null(11) ? intentEvidence : std::string(current.text(11));
            const auto capWhole = !current.null(20)
                ? std::optional<std::string>(std::string(current.text(20))) : std::nullopt;
            if (capWhole && *capWhole != beforeHex)
                fail(CoreErrorCode::StaleRevision, "Matching rating capture content no longer matches the file");
            if (!intentLineageCurrent(db->sql, fileRid, intentTargets, authorizedRecordings, liveRecordings,
                    capEvidence, currentSourceProof(db->sql, fileRid)))
                fail(CoreErrorCode::StaleRevision, "Matching rating binding is no longer eligible");
        }
        if (state == RatingIntentState::Published) {
            const auto fileRid = held.integer(4);
            // Any pre-existing conflicted file-of link on the file must fail
            // before capture reconciliation can touch link heads.
            if (Query(db->sql, R"(SELECT 1 FROM link_key
                    WHERE from_rid=?1 AND relation='file-of' AND state=4 LIMIT 1)", fileRid).next())
                fail(CoreErrorCode::StaleRevision, "Published rating file has a conflicted binding");
            const auto intentVersion = held.integer(5);
            const std::string intentEvidence = held.null(6) ? std::string{} : std::string(held.text(6));
            const auto rawBinding = held.bytes(9);
            const musicdata::Bytes intentBindingBytes(rawBinding.begin(), rawBinding.end());
            const auto intentTargets = decodeIntentBindingTargets(intentBindingBytes);
            const std::string actRecording(held.text(10));
            const auto authorizedRecordings = decodeActRecordingGroup(held.bytes(11));
            const bool validActGroup = !authorizedRecordings.empty()
                && std::ranges::binary_search(authorizedRecordings, actRecording);
            GraphBudget groupBudget;
            const auto liveRecordings = validActGroup
                ? readCanonical(db->sql, AliasRelation::SameAs, actRecording, GraphTrust{}, groupBudget).members
                : std::vector<std::string>{};
            const auto packed = encodeRatingWitness(published->witness);
            write(db->sql, "UPDATE ops_rating_intent SET delivered_native=?2 WHERE intent=?1", intent, musicdata::ByteView(packed));
            const std::string beforeHex = proof ? bytesToHex(proof->beforeHash) : std::string{};
            const std::string outputHex = proof ? bytesToHex(proof->outputHash) : std::string{};
            bool captureCurrent = false;
            Query placement(db->sql, R"(SELECT p.root,r.epoch,r.absolute_path,p.relative_path,p.version,p.pending,
                    p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,i.public_id,p.present,
                    NOT EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)
                FROM ops_file_placement p JOIN ops_file_root r ON r.root=p.root
                JOIN identity i ON i.rid=p.file_rid
                WHERE p.file_rid=?1)",
                fileRid);
            if (placement.next()) {
                if (!placement.integer(11))
                    fail(CoreErrorCode::StaleRevision, "Published rating scan root is currently unavailable");
                const FileScanToken root{placement.integer(0), placement.integer(1), readInstallation(db->sql).localGeneration};
                const std::string rootPath(placement.text(2));
                const std::string rel(placement.text(3));
                const auto expectedPath = rootPath + (rootPath == "/" ? "" : "/") + rel;
                const std::string fileId(placement.text(9));
                const bool placementPresent = placement.integer(10) != 0;
                if (expectedPath == published->tags.path) {
                    if (published->content && !published->content->verifyLocation(rootPath, rel)) {
                        if (!publishedFileMatches())
                            fail(CoreErrorCode::StaleRevision, "Published rating changed before acknowledgement");
                        fail(CoreErrorCode::StaleRevision, "Published rating scan root or locator changed before acknowledgement");
                    }
                    verifiedRootLocation.emplace(rootPath, rel);

                    const auto placementVersion = placement.integer(4);
                    const bool placementPending = placement.integer(5) != 0;
                    const ScanFileSignature placementSig{placement.integer(6), placement.integer(7),
                        placement.null(8) ? std::nullopt : std::optional(static_cast<int>(placement.integer(8)))};
                    const bool hasFailure = Query(db->sql,
                        "SELECT 1 FROM ops_file_failure WHERE file_rid=?1 AND version=?2",
                        fileRid, placementVersion).next();
                    // A rating changes the tags of a file and leaves its audio alone.
                    const auto publishedAudio = published->content ? published->content->audio() : std::nullopt;
                    auto beforeProof = sourceProof(beforeHex, publishedAudio);
                    if (proof) beforeProof.inode = inodeDigest(std::to_string(proof->before.inode));
                    const bool hasMatchingSource = proof && !intentEvidence.empty()
                        && Query(db->sql, R"(SELECT 1 FROM ops_binding_source
                            WHERE file_rid=?1 AND capture_evidence=?2 AND (digest=?3 OR digest IS ?4 OR digest IS ?5) LIMIT 1)",
                            fileRid, intentEvidence, beforeHex, beforeProof.audio, beforeProof.inode).next();
                    const auto priorCapture = !intentEvidence.empty()
                        ? resolvePriorCapture(db->sql, fileRid, fileId, intentEvidence, intentTargets)
                        : std::nullopt;
                    const bool hasAuthorizedCapture = intentEvidence.empty() || priorCapture.has_value();

                    Query cap(db->sql, R"(SELECT c.version,c.evidence,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,
                            w.version,w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,
                            w.whole,w.root_device,w.root_inode,c.recording,c.track
                        FROM ops_file_capture c
                        LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
                        WHERE c.file_rid=?1)", fileRid);
                    const bool hasCap = cap.next();
                    const RowId capVersion = hasCap ? cap.integer(0) : 0;
                    const std::string capEvidence = hasCap ? std::string(cap.text(1)) : std::string{};
                    const ScanFileSignature capSig = hasCap
                        ? ScanFileSignature{cap.integer(2), cap.integer(3),
                            cap.null(4) ? std::nullopt : std::optional(static_cast<int>(cap.integer(4)))}
                        : ScanFileSignature{};
                    const auto capWitness = hasCap && !cap.null(5) ? readNativeCapture(cap, 6, capSig) : std::nullopt;
                    const auto capWhole = hasCap && !cap.null(10) ? std::optional(std::string(cap.text(10))) : std::nullopt;
                    const auto capProof = currentSourceProof(db->sql, fileRid);
                    const auto capRootDevice = hasCap && !cap.null(11) ? std::optional(std::string(cap.text(11))) : std::nullopt;
                    const auto capRootInode = hasCap && !cap.null(12) ? std::optional(std::string(cap.text(12))) : std::nullopt;
                    const std::string capRecording = hasCap ? std::string(cap.text(13)) : std::string{};
                    const auto capTrack = hasCap && !cap.null(14) ? std::optional(std::string(cap.text(14))) : std::nullopt;

                    const bool requireContent = hasMatchingSource || capWhole.has_value()
                        || (published->tags.duration > 0 && published->witness.signature.size > 0);
                    if (requireContent && !published->content)
                        fail(CoreErrorCode::StaleRevision, "Published rating lacks its verified content proof");

                    const bool capMatchesPrior = !priorCapture
                        || (capRecording == priorCapture->recording && capTrack == priorCapture->track);
                    const bool scannerCapturedSameObject = proof && hasCap && capWitness
                        && muzaiten::fs_identity::devicesMatchPersisted(capWitness->device, published->witness.device)
                        && capWitness->inode == published->witness.inode
                        && capSig == published->witness.signature
                        && (!capWhole || *capWhole == outputHex);
                    const auto pendingSourceProof = hasMatchingSource
                        ? std::optional(PendingSourceProof{intentEvidence, beforeProof}) : std::nullopt;
                    const bool cleanCaptureHistory = !priorCapture || !priorCapture->evidenceRid
                        || !hasInterveningCapture(db->sql, fileId, *priorCapture->evidenceRid, capEvidence);
                    const bool scannerAdmittedPublished = placementPresent && !placementPending && !hasFailure
                        && hasAuthorizedCapture && capMatchesPrior && cleanCaptureHistory
                        && scannerCapturedSameObject && capVersion == placementVersion
                        && scanWitnessMatchesPersisted(*capWitness, published->witness)
                        && intentTargetsAccepted(db->sql, fileRid, intentTargets, authorizedRecordings, liveRecordings,
                            capEvidence, capProof, pendingSourceProof);
                    const bool canAdmitNow = hasAuthorizedCapture
                        && (proof.has_value()
                            || (!hasCap && placementPresent && placementVersion == intentVersion && !placementPending)
                            || (hasCap && placementPresent && capVersion == intentVersion
                                && (intentEvidence.empty() || capEvidence == intentEvidence)));

                    if (scannerAdmittedPublished) {
                        const bool needsProof = !capWhole || !capRootDevice || !capRootInode
                            || (published->content
                                && (!muzaiten::fs_identity::deviceStringsMatchPersisted(
                                        *capRootDevice, std::to_string(published->content->root().device))
                                    || *capRootInode != std::to_string(published->content->root().inode)));
                        if (published->content) {
                            if (needsProof) {
                                const CompleteFileCapture synthetic{{root, rel, {fileId, capVersion}, published->witness.signature},
                                    published->witness, published->tags, published->content};
                                saveBindingContent(db->sql, fileRid, capVersion, synthetic);
                            }
                            bool advancedSource = false;
                            if (hasMatchingSource && published->content->whole()) {
                                write(db->sql, R"(UPDATE ops_binding_source SET capture_evidence=?4,digest=?5
                                    WHERE file_rid=?1 AND capture_evidence=?2 AND (digest=?3 OR digest IS ?6 OR digest IS ?7))",
                                    fileRid, intentEvidence, beforeHex,
                                    capEvidence, published->content->whole()->sha256, beforeProof.audio, beforeProof.inode);
                                advancedSource = sqlite3_changes(db->sql.get()) > 0;
                            }
                            if (needsProof || advancedSource) {
                                wakeBindingRoot(db->sql, root.root);
                                queueBindingFile(db->sql, fileId);
                                captureChange.changedLocalFiles.push_back(fileId);
                                reconciled = true;
                            }
                        }
                        const auto finalProof = published->content && published->content->whole()
                            ? sourceProof(published->content->whole()->sha256, publishedAudio) : capProof;
                        if (intentLineageCurrent(db->sql, fileRid, intentTargets, authorizedRecordings, liveRecordings,
                                capEvidence, finalProof))
                            captureCurrent = true;
                    } else if (canAdmitNow) {
                        std::optional<FilePlacementHandle> handle;
                        if (placementPresent && placementPending && placementSig == published->witness.signature) {
                            handle.emplace(FilePlacementHandle{fileId, placementVersion});
                        } else {
                            const UpdateFilePlacements update{root, {{rel, placementVersion, published->witness.signature, true}}};
                            auto changed = updateFilePlacements(db->sql, update, {});
                            if (changed.handles.size() == 1) handle.emplace(std::move(changed.handles.front()));
                        }
                        if (handle) {
                            capture.emplace(CompleteFileCapture{{root, rel, *handle, published->witness.signature},
                                published->witness, published->tags, published->content});
                            const auto admitted = admitFileCapture(db->sql, *capture, {}, captureChange,
                                priorCapture ? CaptureRecordingPolicy::Reconcile : CaptureRecordingPolicy::Preserve,
                                priorCapture ? &*priorCapture : nullptr);
                            structureChanged = !hasCap || !capMatchesPrior || admitted.recording != capRecording;
                            if (published->content && published->content->whole()) {
                                if (hasMatchingSource) {
                                    write(db->sql, R"(UPDATE ops_binding_source SET capture_evidence=?4,digest=?5
                                        WHERE file_rid=?1 AND capture_evidence=?2 AND (digest=?3 OR digest IS ?6 OR digest IS ?7))",
                                        fileRid, intentEvidence, beforeHex,
                                        admitted.evidence, published->content->whole()->sha256, beforeProof.audio,
                                        beforeProof.inode);
                                } else if (!proof && hasCap && (capProof.whole || capProof.audio || capProof.inode)) {
                                    write(db->sql, R"(UPDATE ops_binding_source SET capture_evidence=?4,digest=?5
                                        WHERE file_rid=?1 AND capture_evidence=?2 AND (digest IS ?3 OR digest IS ?6 OR digest IS ?7))",
                                        fileRid, capEvidence, capProof.whole,
                                        admitted.evidence, published->content->whole()->sha256, capProof.audio, capProof.inode);
                                }
                            }
                            const auto finalProof = published->content && published->content->whole()
                                ? sourceProof(published->content->whole()->sha256, publishedAudio)
                                : (hasCap && capWitness && scanWitnessMatchesPersisted(*capWitness, published->witness) ? capProof : SourceProof{});
                            if (intentLineageCurrent(db->sql, fileRid, intentTargets, authorizedRecordings, liveRecordings,
                                    admitted.evidence, finalProof)) {
                                if (priorCapture) {
                                    if (const auto refreshed = refreshReconciledIntentBinding(db->sql, fileRid, fileId,
                                            intentBindingBytes, *priorCapture, captureChange.invalidation)) {
                                        write(db->sql, "UPDATE ops_rating_intent SET binding=?2 WHERE intent=?1",
                                            intent, musicdata::ByteView(*refreshed));
                                    }
                                }
                                captureCurrent = true;
                            }
                        }
                    }
                }
            }
            if (!captureCurrent)
                fail(CoreErrorCode::StaleRevision, "Published rating capture could not be reconciled");
        }
        const bool hasSideDir = proof && !proof->sideName.empty();
        const bool preserveTerminal = journal && terminalPrior
            && (state == RatingIntentState::Matching
                || !hasSideDir
                || (!fileModified && state != RatingIntentState::Published));
        const bool updateDisposition = previous == RatingIntentState::Pending
            || (journal && terminalPrior && !preserveTerminal
                && (state == RatingIntentState::Published || state == RatingIntentState::ExternalConflict));
        const auto durableDisposition = updateDisposition ? state : previous;
        if (updateDisposition) {
            write(db->sql, "UPDATE ops_rating_intent SET disposition=?2 WHERE intent=?1",
                intent, static_cast<RowId>(state));
        }
        if (updateDisposition && state == RatingIntentState::Pending)
            write(db->sql, "UPDATE ops_rating_intent SET attempt=NULL,claimed_frontier=NULL WHERE intent=?1", intent);

        std::string preservedOriginal;
        if (journal && proof && durableDisposition == RatingIntentState::ExternalConflict)
            preservedOriginal = proof->preservedOriginalPath();

        bool cleanupNeeded = false;
        if (journal) {
            const bool keepJournalRow = durableDisposition == RatingIntentState::Matching
                || durableDisposition == RatingIntentState::Published
                || durableDisposition == RatingIntentState::ExternalConflict
                || hasSideDir;
            if (keepJournalRow) {
                if (durableDisposition == RatingIntentState::ExternalConflict && !hasSideDir && proof && !proof->retired) {
                    proof->retired = true;
                    const auto receipt = proof->manifest();
                    write(db->sql, "UPDATE ops_rating_publication SET settled=1,manifest=?2 WHERE intent=?1", intent,
                        musicdata::ByteView(reinterpret_cast<const std::uint8_t *>(receipt.data()), receipt.size()));
                } else {
                    write(db->sql, "UPDATE ops_rating_publication SET settled=1 WHERE intent=?1", intent);
                }
                cleanupNeeded = hasSideDir
                    && durableDisposition != RatingIntentState::Published
                    && durableDisposition != RatingIntentState::Matching
                    && (durableDisposition != RatingIntentState::ExternalConflict || preservedOriginal.empty());
            } else {
                write(db->sql, "DELETE FROM ops_rating_publication WHERE intent=?1", intent);
            }
        }
        if (updateDisposition || journal || state == RatingIntentState::Pending || state == RatingIntentState::Published)
            recordStamp(db->sql);
        const auto beforeCommit = [&] {
            if (state == RatingIntentState::Published) {
                if (!publishedFileMatches())
                    fail(CoreErrorCode::StaleRevision, "Published rating changed before acknowledgement");
                if (verifiedRootLocation && published && published->content
                    && !published->content->verifyLocation(verifiedRootLocation->first, verifiedRootLocation->second))
                    fail(CoreErrorCode::StaleRevision, "Published rating scan root or locator changed before acknowledgement");
            } else if (durableDisposition == RatingIntentState::Matching && !matchingLive()) {
                fail(CoreErrorCode::StaleRevision, "Matching rating changed before acknowledgement");
            } else if (state == RatingIntentState::ExternalConflict) {
                validateExternalConflict(false);
            }
            if (capture) verifyFileRead(db->sql, *capture, true);
        };
        if (capture || reconciled) {
            queueBindingChanges(db->sql, captureChange.invalidation);
            const bool obligation = recordInvalidation(db->sql, captureChange);
            db->sources.commit(tx, captureChange, structureChanged, {}, beforeCommit);
            invalidated = obligation;
            captured = !captureChange.changedLocalFiles.empty();
        } else {
            beforeCommit();
            tx.commit();
        }
        PairProtocol::publish(*this);
        return {durableDisposition, std::move(preservedOriginal), cleanupNeeded};
    });
}

CoreResult<std::vector<RatingIntentStatus>> CoreStore::ratingIntents(std::string_view edit,
    std::int64_t after, unsigned limit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::MigrationRequired, "Rating intents need the rating schema");
        if (!edit.empty()) checkIdentity(edit, "edit");
        if (after < 0 || !limit || limit > maxRatingIntentPage)
            fail(CoreErrorCode::ResourceRefused, "Invalid rating intent page");
        return readRatingIntents(db->sql, edit, after, limit);
    });
}

CoreResult<RatingMirrorClaim> CoreStore::ratingMirrorClaim(std::int64_t intent, std::string_view attempt) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::MigrationRequired, "Rating claims need the rating schema");
        std::optional<Transaction> read;
        if (db->writable) read.emplace(db->sql, false);
        return readRatingClaim(db->sql, intent, attempt);
    });
}

CoreResult<std::optional<std::pair<std::string, std::string>>> CoreStore::ratingIntentPlacement(std::int64_t intent) const
{
    return storeResult([&]() -> std::optional<std::pair<std::string, std::string>> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::MigrationRequired, "Rating intents need the rating schema");
        Query row(db->sql, R"(SELECT r.absolute_path,p.relative_path
            FROM ops_rating_intent i JOIN ops_file_placement p ON p.file_rid=i.file_rid
            JOIN ops_file_root r ON r.root=p.root WHERE i.intent=?1)", intent);
        if (!row.next()) return {};
        return std::pair<std::string, std::string>{std::string(row.text(0)), std::string(row.text(1))};
    });
}

CoreResult<std::optional<CoreStore::RatingIntentRootContext>> CoreStore::ratingIntentRoot(std::int64_t intent) const
{
    return storeResult([&]() -> std::optional<RatingIntentRootContext> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < ratingIntentSchemaVersion) fail(CoreErrorCode::MigrationRequired, "Rating intents need the rating schema");
        Query row(db->sql, R"(SELECT p.root,r.absolute_path,p.relative_path,
                EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root),
                w.root_device,w.root_inode,br.device,br.inode
            FROM ops_rating_intent i
            JOIN ops_file_placement p ON p.file_rid=i.file_rid
            JOIN ops_file_root r ON r.root=p.root
            LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
            LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            LEFT JOIN ops_binding_root br ON br.root=p.root
            WHERE i.intent=?1 LIMIT 1)", intent);
        if (!row.next()) return {};
        RatingIntentRootContext context;
        context.rootPath = std::string(row.text(1));
        context.relativePath = std::string(row.text(2));
        context.rootUnavailable = row.integer(3) != 0;
        if (!context.rootUnavailable)
            context.confirmedRoots = confirmedAvailableRoots(db->sql, row.integer(0));
        std::tie(context.rootDevice, context.rootInode) =
            resolveExpectedRoot(row, 4, 5, 6, 7, context.confirmedRoots);
        return context;
    });
}

CoreResult<bool> CoreStore::hasOwnOriginTrust(std::string_view origin) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        Query row(db->sql, R"(SELECT 1 FROM identity i JOIN principal_trust t ON i.rid=t.origin_rid
            WHERE i.public_id=?1 AND t.basis='own-origin')", origin);
        return row.next();
    });
}

namespace {
std::atomic<std::uint64_t> g_observationCollisionRefusals{0};
}

std::uint64_t detail::recordObservationCollisionRefusal(std::string_view context,
    const ObservationIdentity &key)
{
    const auto count = g_observationCollisionRefusals.fetch_add(1, std::memory_order_relaxed) + 1;
    std::fprintf(stderr,
        "Refusing durable observation on colliding v29 coordinate %.*s "
        "ext=%s account=%s service=%s item=%s key=%s record_kind=%.*s refusals=%llu\n",
        static_cast<int>(context.size()), context.data(),
        key.extension.c_str(), key.account.c_str(),
        key.service.c_str(), key.item.c_str(),
        key.key.c_str(),
        static_cast<int>(musicdata::recordName(key.recordKind).size()),
        musicdata::recordName(key.recordKind).data(),
        static_cast<unsigned long long>(count));
    return count;
}

std::uint64_t CoreStore::observationCollisionRefusals()
{
    return g_observationCollisionRefusals.load(std::memory_order_relaxed);
}

CoreResult<bool> CoreStore::hasPairedHistoryListen(std::string_view recordingId) const
{
    return storeResult([&]() -> bool {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (recordingId.empty()) return false;
        const auto gen = GenerationId::parse(db->generation);
        if (!gen) return false;
        const auto historyPath = HistoryPath::checked(db->profile, *gen);
        if (!historyPath || !historyPath->storesExist()) return false;
        const auto history = HistoryStore::open(*historyPath);
        if (!history) return false;
        if (const auto direct = history->hasListenForRecording(recordingId); direct && *direct)
            return true;
        if (const auto canon = canonical(AliasRelation::SameAs, recordingId); canon) {
            for (const auto &member : canon->members) {
                if (member == recordingId) continue;
                if (const auto hit = history->hasListenForRecording(member); hit && *hit)
                    return true;
            }
        }
        return false;
    });
}

CoreResult<std::optional<std::string>> CoreStore::observationIdentity(const ObservationIdentity &key) const
{
    return storeResult([&]() -> std::optional<std::string> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (!key.valid()) return std::nullopt;
        if (db->version < observationSchemaVersion) return std::nullopt;
        const std::string &ext = key.extension;
        const std::string &acct = key.account;
        const std::string &svc = key.service;
        const std::string &item = key.item;
        const std::string &opaque = key.key;
        const auto kind = musicdata::recordName(key.recordKind);
        if (db->version >= observationCoordinateSchemaVersion) {
            // Only the prepared statement belongs to the connection. Each lookup binds
            // the entire coordinate and reads the caller's current transaction.
            auto row = std::move(db->observationLookup);
            if (!row) {
                row = std::make_unique<Query>(db->sql, R"(SELECT public_id FROM ops_observation_identity
                    WHERE scope=?1 AND extension=?2 AND account=?3 AND service=?4 AND item=?5 AND opaque_key=?6
                        AND record_kind=?7)");
            }
            int i = 0;
            row->bindInteger(++i, static_cast<RowId>(key.scope));
            for (const auto field : {std::string_view(ext), std::string_view(acct), std::string_view(svc),
                                     std::string_view(item), std::string_view(opaque), kind})
                row->bindText(++i, field);
            std::optional<std::string> found;
            if (row->next()) found = std::string(row->text(0));
            row->reset();
            db->observationLookup = std::move(row);
            if (found) return found;
            if (key.scope == ObservationScope::Account) {
                return detail::lookupActiveV29Observation(
                    db->sql, key, "lookup", db->version >= observationRetirementSchemaVersion,
                    ext, acct, svc, item, opaque, kind);
            }
            return std::nullopt;
        }
        if (key.scope != ObservationScope::Account) return std::nullopt;
        Query row(db->sql, R"(SELECT public_id FROM ops_observation_identity
            WHERE extension=?1 AND account=?2 AND service=?3 AND item=?4 AND opaque_key=?5
                AND record_kind=?6)",
            ext, acct, svc, item, opaque, kind);
        std::optional<std::string> found;
        while (row.next()) {
            if (found) {
                detail::recordObservationCollisionRefusal("lookup-v29", key);
                fail(CoreErrorCode::Rejected, "observation_identity_collision");
            }
            found = std::string(row.text(0));
        }
        return found;
    });
}

CoreResult<std::optional<CoreStore::PublicListingPairMatch>> CoreStore::publicListingPair(
    std::string_view service, std::string_view key, const CoreViewOptions &options) const
{
    return storeResult([&]() -> std::optional<PublicListingPairMatch> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < observationCoordinateSchemaVersion) return std::nullopt;
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        GraphBudget budget(options.cancelled, options.maxRows, options.maxBytes);
        const auto found = detail::findUniquePublicListingPair(db->sql, service, key, budget);
        if (found.status != detail::PublicPairLookupStatus::Unique || !found.pair)
            return std::nullopt;
        return PublicListingPairMatch{found.pair->listingId, found.pair->recordingId};
    });
}

CoreResult<std::optional<std::string>> CoreStore::recordingForHeldListing(std::string_view listing,
    const CoreViewOptions &options) const
{
    return storeResult([&]() -> std::optional<std::string> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (listing.empty() || musicdata::prefix(listing) != "listing") return std::nullopt;
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        const auto listingRid = identityRow(db->sql, listing);
        if (!listingRid) return std::nullopt;
        GraphBudget budget(options.cancelled, options.maxRows, options.maxBytes);
        const GraphTrust trust(options.trust);
        std::set<std::string> recordings;
        const auto collectFromRid = [&](RowId rid) {
            Query targets(db->sql, R"(SELECT i.public_id,k.to_rid FROM link_key k JOIN identity i ON i.rid=k.to_rid
                WHERE k.from_rid=?1 AND k.relation='listing-of' AND k.state=3 AND k.to_rid IS NOT NULL
                ORDER BY i.public_id)", rid);
            while (targets.next()) {
                budget.step();
                const std::string target(targets.text(0));
                const auto kind = musicdata::prefix(target);
                if (kind == "recording") {
                    const auto group = readCanonical(db->sql, AliasRelation::SameAs, target, trust, budget);
                    recordings.insert(group.canonical);
                } else if (kind == "track") {
                    Query plays(db->sql, R"(SELECT r.public_id FROM link_key k JOIN identity r ON r.rid=k.to_rid
                        WHERE k.from_rid=?1 AND k.relation='plays-recording' AND k.state=3 AND k.to_rid IS NOT NULL)",
                        targets.integer(1));
                    while (plays.next()) {
                        budget.step();
                        const auto group = readCanonical(db->sql, AliasRelation::SameAs, plays.text(0), trust, budget);
                        recordings.insert(group.canonical);
                    }
                }
            }
        };
        if (db->version >= assertionSchemaVersion) {
            bool publicScope = false;
            Query rec(db->sql, R"(SELECT r.body FROM entity e JOIN record r USING(rid)
                WHERE e.rid=?1 AND e.kind='listing')", *listingRid);
            if (rec.next()) {
                const auto body = musicdata::decodeRecord(rec.bytes(0));
                publicScope = musicdata::textMember(body, "scope") == "public";
            }
            if (publicScope) {
                const auto listingGroup = readCanonical(db->sql, AliasRelation::SameAs, listing, trust, budget);
                for (const auto &memberId : listingGroup.members) {
                    budget.step();
                    if (musicdata::prefix(memberId) != "listing") continue;
                    const auto memberRid = identityRow(db->sql, memberId);
                    if (!memberRid) continue;
                    if (memberId != listing) {
                        Query mRec(db->sql, R"(SELECT r.body FROM entity e JOIN record r USING(rid)
                            WHERE e.rid=?1 AND e.kind='listing')", *memberRid);
                        if (!mRec.next() || musicdata::textMember(musicdata::decodeRecord(mRec.bytes(0)), "scope") != "public")
                            continue;
                    }
                    collectFromRid(*memberRid);
                }
            } else {
                collectFromRid(*listingRid);
            }
        }
        if (recordings.size() == 1) return *recordings.begin();
        if (recordings.size() > 1) return std::nullopt;

        // Pre-S1 account-scoped observations may predate listing-of edges; inspect scoped legacy siblings only.
        Query rec(db->sql, R"(SELECT r.body FROM entity e JOIN record r USING(rid)
            WHERE e.rid=?1 AND e.kind='listing')", *listingRid);
        if (!rec.next()) return std::nullopt;
        const auto body = musicdata::decodeRecord(rec.bytes(0));
        if (musicdata::textMember(body, "scope") != "account") return std::nullopt;
        if (db->version >= observationCoordinateSchemaVersion) {
            Query sibling(db->sql, R"(SELECT DISTINCT s.public_id FROM ops_observation_identity l
                JOIN ops_observation_identity s ON s.scope=1 AND s.extension=l.extension AND s.account=l.account
                    AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                    AND s.record_kind='recording'
                WHERE l.scope=1 AND l.public_id=?1 AND l.record_kind='listing')", listing);
            while (sibling.next()) {
                budget.step();
                if (db->version >= assertionSchemaVersion) {
                    const auto group = readCanonical(db->sql, AliasRelation::SameAs, sibling.text(0), trust, budget);
                    recordings.insert(group.canonical);
                } else {
                    recordings.emplace(sibling.text(0));
                }
            }
            if (recordings.empty()) {
                const bool hasRetirement = db->version >= observationRetirementSchemaVersion;
                Query legacy(db->sql, hasRetirement ? R"(SELECT DISTINCT s.public_id FROM ops_observation_identity_v29 l
                    JOIN ops_observation_identity_v29 s ON s.extension=l.extension AND s.account=l.account
                        AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                        AND s.subject_kind=l.subject_kind AND s.record_kind='recording'
                    WHERE l.public_id=?1 AND l.record_kind='listing'
                        AND NOT EXISTS (
                            SELECT 1 FROM ops_observation_identity_v29_retired rl
                            WHERE rl.extension=l.extension AND rl.account=l.account
                              AND rl.service=l.service AND rl.item=l.item
                              AND rl.opaque_key=l.opaque_key AND rl.subject_kind=l.subject_kind
                              AND rl.record_kind=l.record_kind
                        )
                        AND NOT EXISTS (
                            SELECT 1 FROM ops_observation_identity_v29_retired rs
                            WHERE rs.extension=s.extension AND rs.account=s.account
                              AND rs.service=s.service AND rs.item=s.item
                              AND rs.opaque_key=s.opaque_key AND rs.subject_kind=s.subject_kind
                              AND rs.record_kind=s.record_kind
                        ))" : R"(SELECT DISTINCT s.public_id FROM ops_observation_identity_v29 l
                    JOIN ops_observation_identity_v29 s ON s.extension=l.extension AND s.account=l.account
                        AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                        AND s.subject_kind=l.subject_kind AND s.record_kind='recording'
                    WHERE l.public_id=?1 AND l.record_kind='listing')", listing);
                while (legacy.next()) {
                    budget.step();
                    if (db->version >= assertionSchemaVersion) {
                        const auto group = readCanonical(db->sql, AliasRelation::SameAs, legacy.text(0), trust, budget);
                        recordings.insert(group.canonical);
                    } else {
                        recordings.emplace(legacy.text(0));
                    }
                }
            }
        } else if (db->version >= observationSchemaVersion) {
            Query sibling(db->sql, R"(SELECT DISTINCT s.public_id FROM ops_observation_identity l
                JOIN ops_observation_identity s ON s.extension=l.extension AND s.account=l.account
                    AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                    AND s.subject_kind=l.subject_kind AND s.record_kind='recording'
                WHERE l.public_id=?1 AND l.record_kind='listing')", listing);
            while (sibling.next()) {
                budget.step();
                if (db->version >= assertionSchemaVersion) {
                    const auto group = readCanonical(db->sql, AliasRelation::SameAs, sibling.text(0), trust, budget);
                    recordings.insert(group.canonical);
                } else {
                    recordings.emplace(sibling.text(0));
                }
            }
        }
        return recordings.size() == 1 ? std::optional<std::string>(*recordings.begin()) : std::nullopt;
    });
}

CoreResult<std::optional<Holding>> CoreStore::find(std::string_view id) const
{
    return storeResult([&]() -> std::optional<Holding> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        Query row(db->sql, R"(SELECT i.public_id,COALESCE(r.kind,'track'),COALESCE(r.body,t.body),owner.public_id
            FROM identity i LEFT JOIN record r ON r.rid=i.rid LEFT JOIN track t ON t.track_rid=i.rid
            LEFT JOIN identity owner ON owner.rid=t.release_rid
            WHERE i.public_id=?1 AND (r.rid IS NOT NULL OR t.track_rid IS NOT NULL))", id);
        return row.next() ? std::optional(readHolding(row)) : std::nullopt;
    });
}

CoreResult<bool> CoreStore::holdsOccurrence(std::string_view id) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < playlistSchemaVersion) return false;
        // Former places and places in retired sections still identify a
        // historical witness. Playback selection checks current membership.
        return Query(db->sql, R"(SELECT 1 FROM identity i
            JOIN occurrence o ON o.occurrence_rid=i.rid
            JOIN playlist p ON p.playlist_rid=o.playlist_rid
            WHERE i.public_id=?1)", id).next();
    });
}

CoreResult<std::vector<Holding>> CoreStore::evidenceFor(std::string_view subject, std::string_view kind,
    unsigned limit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        return related(db->sql, limit, R"(SELECT i.public_id,r.kind,r.body,NULL
            FROM identity subject JOIN evidence e ON e.subject_rid=subject.rid
            JOIN record r ON r.rid=e.rid JOIN identity i ON i.rid=r.rid
            WHERE subject.public_id=?1 AND e.kind=?2 ORDER BY e.rid LIMIT ?3)", subject, kind);
    });
}

CoreResult<std::vector<Holding>> CoreStore::extensionsAbout(std::string_view subject, unsigned limit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        return related(db->sql, limit, R"(SELECT i.public_id,r.kind,r.body,NULL
            FROM identity subject JOIN ext_about a ON a.target_rid=subject.rid
            JOIN record r ON r.rid=a.ext_rid JOIN identity i ON i.rid=r.rid
            WHERE subject.public_id=?1 ORDER BY a.ext_rid LIMIT ?2)", subject);
    });
}

CoreResult<CatalogueCommit> CoreStore::accept(const CatalogueBatch &batch, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::Unopened, "Core writer is unopened");
        Transaction tx(db->sql);
        auto outcome = acceptCatalogue(db->sql, batch, cancelled);
        commitSources(tx, outcome, cancelled);
        return outcome;
    });
}

void CoreStore::startSourceIndex(std::shared_ptr<PublishedSources> output, const GenerationId &generation,
    const std::function<bool()> &cancelled)
{
    if (db->version < schemaVersion) {
        upgrade(db->sql, generation, cancelled);
        db->version = schemaVersion;
    }
    const std::string dbPath = db->file.native();
    const std::string cacheDir = AppPaths::cacheDir(db->profile, false);
    const std::string cachePath = (!cacheDir.empty() && !dbPath.empty())
        ? projections::projectionCachePath(cacheDir, "source-index", dbPath)
        : std::string{};
    db->sources.publish(std::move(output), cancelled, cachePath, dbPath);
}

void CoreStore::commitSources(Transaction &tx, const CatalogueCommit &change,
    const std::function<bool()> &cancelled)
{
    db->sources.commit(tx, change, change.changed, cancelled);
}

namespace detail {
CoreCommandOutcome executeCoreCommand(const Database &, const CoreCommand &, const std::function<bool()> &,
    bool &, const std::function<void(Transaction &, const CatalogueCommit &, bool)> &,
    const LegacyReconciliationContext * = nullptr, const std::filesystem::path * = nullptr);
}

namespace {
std::atomic<std::shared_ptr<const ObservationAnnotationCommitHook>> observationAnnotationCommitHook;
}

ObservationAnnotationCommitHook setObservationAnnotationCommitHookForTesting(ObservationAnnotationCommitHook hook)
{
    const auto previous = observationAnnotationCommitHook.exchange(
        hook ? std::make_shared<const ObservationAnnotationCommitHook>(std::move(hook)) : nullptr);
    return previous ? *previous : ObservationAnnotationCommitHook{};
}

CoreResult<CoreCommandOutcome> CoreStore::execute(const CoreCommand &command,
    const std::function<bool()> &cancelled, bool &invalidated, CoreCommandOutcome *unpublishedEnqueue)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::WrongOwner, "Core command requires the owner");
        const auto *capture = std::get_if<CompleteFileCapture>(&command.body);
        const auto *placements = std::get_if<UpdateFilePlacements>(&command.body);
        std::optional<detail::LegacyReconciliationContext> reconcileContext;
        StorePaths::LibraryRootsLock rootsLock;
        std::function<void()> beforeCommit;
        if (std::holds_alternative<AdmitObservationAnnotation>(command.body)) {
            if (auto hook = observationAnnotationCommitHook.load()) beforeCommit = *hook;
        }
        if (capture) beforeCommit = [&] { verifyFileRead(db->sql, *capture, true); };
        if (const auto *adHoc = std::get_if<AdmitAdHocLocalFile>(&command.body))
            beforeCommit = [adHoc] { detail::verifyAdHocDiskWitness(adHoc->nativePath, adHoc->witness, true); };
        if (placements && placements->enumeratedRoot)
            beforeCommit = [&] { verifyPlacementRoot(db->sql, *placements); };
        if (std::holds_alternative<ApplyFileBindings>(command.body))
            beforeCommit = [&] { verifyBindingSources(db->sql, command.id); };
        if (const auto *reconcile = std::get_if<ReconcileLegacyIdentities>(&command.body)) {
            const auto anchor = StoreGeneration::legacyAdoptionAnchor(db->profile, db->generation);
            if (anchor.empty())
                fail(CoreErrorCode::Rejected, "Legacy identity reconciliation requires an adopted generation");
            const auto bridge = StoreGeneration::bridgeRuntimeProfile(db->profile, anchor);
            const auto bridgeState = StorePaths::absolute(bridge.state);
            const auto bridgeData = StorePaths::absolute(bridge.data);
            const auto witnessPath = bridgeState / ".legacy-playback.sqlite";
            const auto rootsPath = bridgeData / "library.sqlite";
            StorePaths::checkDatabase(witnessPath.native(), bridgeState, true);
            StorePaths::checkDatabase(rootsPath.native(), bridgeData, true);
            reconcileContext = detail::LegacyReconciliationContext{witnessPath, rootsPath};
            beforeCommit = [&, reconcile] {
                rootsLock = detail::verifyLegacyIdentityProofs(db->sql, *reconcile, *reconcileContext, cancelled);
            };
        }
        auto outcome = detail::executeCoreCommand(db->sql, command, cancelled, invalidated,
            [&](Transaction &tx, const CatalogueCommit &commit, bool catalogueChanged) {
                struct ReleaseRootsLock {
                    StorePaths::LibraryRootsLock &lock;
                    ~ReleaseRootsLock() { lock.unlock(); }
                } release{rootsLock};
                db->sources.commit(tx, commit, catalogueChanged, cancelled, beforeCommit,
                    command.queueRevision ? &*command.queueRevision : nullptr);
            },
            reconcileContext ? &*reconcileContext : nullptr, &db->file);
        auto published = storeResult([&] { PairProtocol::publish(*this); });
        if (!published && unpublishedEnqueue && !outcome.committedQueueKey.empty())
            *unpublishedEnqueue = std::move(outcome);
        if (!published) throw Failure{std::move(published.error())};
        return outcome;
    });
}

const Database &PairProtocol::sql(const CoreStore &store) { return store.db->sql; }

void PairProtocol::publish(const CoreStore &store)
{
    if (publishWitness(sql(store), readInstallation(sql(store)).writerOrigin))
        store.db->witnessAdvanced = true;
}

bool PairProtocol::coreWitnessAdvanced(const CoreStore &core) { return core.db->witnessAdvanced; }

void PairProtocol::clearCoreWitnessAdvanced(CoreStore &core) { core.db->witnessAdvanced = false; }

CoreResult<LinkHeads> CoreStore::linkHeads(const LinkKey &key, AssertionTrust trust) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        return readLinkHeads(db->sql, key, trust);
    });
}

CoreResult<bool> CoreStore::fileBindingWorkReady(const ApplyFileBindings &policy) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < bindingSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Binding work requires a Core schema upgrade");
        if (policy.scanRun == 0 && !Query(db->sql, "SELECT 1 FROM ops_binding_root LIMIT 1").next()) return false;
        const bool contentMatchReady = db->version >= exactContentIdentitySchemaVersion && (
            !Query(db->sql, "SELECT 1 FROM ops_binding_content_match_policy WHERE singleton=1 AND local_content_match=?1",
                RowId(policy.localContentMatch)).next()
            || (policy.localContentMatch && !policy.roots.empty()
                && Query(db->sql, "SELECT 1 FROM ops_binding_content_work WHERE pending IN (1,2) LIMIT 1").next()));
        return contentMatchReady
            || !Query(db->sql, R"(SELECT 1 FROM ops_binding_policy WHERE singleton=1
            AND file_tags=?1 AND recording_mbids=?2 AND local_moves=?3 AND restored_bindings=?4 AND change_limit=?5)",
                RowId(policy.fileTags), RowId(policy.recordingMbids), RowId(policy.localMoves),
                RowId(policy.restoredBindings), RowId(policy.changeLimit)).next()
            || Query(db->sql, R"(SELECT 1 FROM ops_binding_work WHERE ?1 AND scope='file' AND pending IN (1,2)
                UNION ALL SELECT 1 FROM ops_binding_work WHERE ?2 AND scope='recording' AND pending IN (1,2)
                UNION ALL SELECT 1 FROM ops_binding_loss WHERE ?3 AND reason='pending'
                UNION ALL SELECT 1 FROM ops_binding_restore WHERE ?4 AND status='pending' LIMIT 1)",
                RowId(policy.fileTags), RowId(policy.recordingMbids),
                RowId(policy.localMoves && !policy.roots.empty()), RowId(policy.restoredBindings && !policy.roots.empty())).next();
    });
}

CoreResult<GenreSettings> CoreStore::genreSettings() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < genreSettingsSchemaVersion) return GenreSettings{};
        return readGenreSettings(db->sql).value_or(GenreSettings{});
    });
}

CoreResult<std::string> CoreStore::editGenreSettings(const GenreSettingsEdit &edit, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::WrongOwner, "Genre settings require the selected Core writer");
        checkCancelled(cancelled);
        Transaction tx(db->sql);
        auto term = detail::editGenreSettings(db->sql, edit);
        checkCancelled(cancelled);
        tx.commit();
        PairProtocol::publish(*this);
        return term;
    });
}

CoreResult<LocalCatalogueRevision> CoreStore::localCatalogueRevision() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < catalogueRevisionSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Local catalogue revision requires a Core schema upgrade");
        Query row(db->sql, R"(SELECT local_generation, writer_origin, revision FROM core_meta
            CROSS JOIN ops_catalogue_revision c WHERE core_meta.singleton=1 AND c.singleton=1)");
        if (!row.next()) fail(CoreErrorCode::Storage, "Core catalogue revision is missing");
        return LocalCatalogueRevision{std::string(row.text(0)), std::string(row.text(1)), row.integer(2)};
    });
}

namespace {

const std::string &mpdField(const std::string &value) { return value; }
RowId mpdField(std::int64_t value) { return value; }
RowId mpdField(int value) { return value; }

std::string mpdText(const Query &row, int column)
{
    return std::string(row.text(column));
}

std::string mpdPath(std::string_view uri, std::string_view directory)
{
    if (!uri.empty() && uri.front() == '/') return std::string(uri);
    const std::filesystem::path joined = std::filesystem::path(directory) / uri;
    std::string clean = joined.lexically_normal().string();
    while (clean.size() > 1 && clean.back() == '/') clean.pop_back();
    return clean;
}

std::string mpdParentDir(std::string_view path)
{
    std::error_code ec;
    const std::filesystem::path abs = std::filesystem::absolute(std::filesystem::path(path), ec);
    const std::filesystem::path parent = (ec ? std::filesystem::path(path) : abs).parent_path();
    return parent.string();
}

constexpr std::string_view mpdTrackSelect = R"(SELECT uri, music_directory, title, artist_name,
    album_artist_name, album_title, track_number, disc_number, duration_ms, date,
    musicbrainz_artist_id, musicbrainz_album_artist_id, musicbrainz_album_id, musicbrainz_recording_id,
    musicbrainz_release_track_id FROM published_mpd_catalogue)";

CoreMpdTrack mpdTrack(const Query &row)
{
    CoreMpdTrack track;
    track.path = mpdPath(row.text(0), row.text(1));
    track.parentDir = mpdParentDir(track.path);
    track.filename = std::filesystem::path(track.path).filename().string();
    track.title = mpdText(row, 2);
    track.artistName = mpdText(row, 3);
    track.albumArtistName = mpdText(row, 4);
    track.albumTitle = mpdText(row, 5);
    track.trackNumber = static_cast<int>(row.integer(6));
    track.discNumber = static_cast<int>(row.integer(7));
    track.durationMs = row.integer(8);
    track.date = mpdText(row, 9);
    track.mbArtistId = mpdText(row, 10);
    track.mbAlbumArtistId = mpdText(row, 11);
    track.mbReleaseId = mpdText(row, 12);
    track.mbRecordingId = mpdText(row, 13);
    track.mbTrackId = mpdText(row, 14);
    return track;
}

}

CoreResult<bool> CoreStore::applyMpdImport(const MpdCatalogue::Step &step, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::WrongOwner, "MPD import requires the selected Core writer");
        if (cancelled()) fail(CoreErrorCode::Cancelled, "MPD import cancelled");
        Transaction tx(db->sql);
        namespace MpdSql = MpdCatalogue::Sql;
        bool more = false;
        const auto *publication = std::get_if<MpdCatalogue::Publish>(&step);
        if (const auto *stage = std::get_if<MpdCatalogue::Stage>(&step)) {
            const auto &batch = stage->batch;
            if (Query(db->sql, "SELECT 1 FROM mpd_catalogues WHERE batch=?", batch).next())
                fail(CoreErrorCode::StaleRevision, "An MPD batch has already been published");
            write(db->sql, MpdSql::beginBatch, batch);
            for (const auto &track : stage->tracks) {
                std::apply([&](const auto &...field) {
                    write(db->sql, MpdSql::stage, batch, mpdField(field)..., RowId(MpdCatalogue::bytes(track)));
                }, MpdCatalogue::fields(track));
            }
        } else if (publication) {
            const auto &batch = publication->batch;
            write(db->sql, MpdSql::beginBatch, batch);
            write(db->sql, MpdSql::publish, batch, publication->source,
                publication->musicDirectory, publication->configPath);
            recordStamp(db->sql);
        } else {
            std::string retired;
            {
                Query row(db->sql, MpdSql::retiredBatch);
                if (row.next()) retired = row.text(0);
            }
            if (!retired.empty()) {
                write(db->sql, MpdSql::pruneTracks, retired, RowId(MpdCatalogue::batchRows), RowId(MpdCatalogue::batchBytes));
                write(db->sql, MpdSql::pruneBatch, retired, retired);
                more = true;
            }
        }
        if (cancelled()) fail(CoreErrorCode::Cancelled, "MPD import cancelled");
        tx.commit();
        if (publication) {
            const auto witnessed = storeResult([&] { PairProtocol::publish(*this); });
            if (!witnessed)
                fail(CoreErrorCode::RecoveryRequired, "MPD catalogue committed but could not be acknowledged. "
                    + witnessed.error().detail);
        }
        return more;
    });
}

CoreResult<std::int64_t> CoreStore::mpdSourceId() const
{
    return storeResult([&]() -> std::int64_t {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < mpdSchemaVersion) return 0;
        Query row(db->sql, "SELECT id FROM mpd_catalogues ORDER BY id LIMIT 1");
        return row.next() ? row.integer(0) : 0;
    });
}

CoreResult<std::string> CoreStore::mpdCatalogueRevision() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < mpdSchemaVersion) return std::string{};
        Query row(db->sql, "SELECT group_concat(batch, ',') FROM (SELECT batch FROM mpd_catalogues ORDER BY id)");
        if (!row.next()) fail(CoreErrorCode::Storage, "MPD catalogue revision is missing");
        return mpdText(row, 0);
    });
}

CoreResult<std::vector<CoreMpdArtist>> CoreStore::mpdAlbumArtists() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        std::vector<CoreMpdArtist> artists;
        if (db->version < mpdSchemaVersion) return artists;
        Query rows(db->sql, R"(SELECT album_artist_name, COUNT(DISTINCT album_title)
            FROM published_mpd_catalogue WHERE album_artist_name != ''
            GROUP BY album_artist_name ORDER BY lower(album_artist_name))");
        while (rows.next()) {
            CoreMpdArtist artist;
            artist.name = mpdText(rows, 0);
            artist.albumCount = static_cast<int>(rows.integer(1));
            artists.push_back(std::move(artist));
        }
        return artists;
    });
}

CoreResult<std::vector<CoreMpdAlbum>> CoreStore::mpdAlbumsForArtist(std::string_view artist) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        std::vector<CoreMpdAlbum> albums;
        if (db->version < mpdSchemaVersion) return albums;
        Query rows(db->sql, R"(SELECT album_title, MIN(date), COUNT(*), MIN(uri),
            (SELECT music_directory FROM published_mpd_catalogue p
                WHERE p.album_artist_name=r.album_artist_name AND p.album_title IS r.album_title
                ORDER BY uri, catalogue_id LIMIT 1)
            FROM published_mpd_catalogue r WHERE album_artist_name=?
            GROUP BY album_title ORDER BY lower(album_title))", artist);
        while (rows.next()) {
            CoreMpdAlbum album;
            album.title = mpdText(rows, 0);
            album.albumArtistName = std::string(artist);
            album.date = mpdText(rows, 1);
            album.trackCount = static_cast<int>(rows.integer(2));
            album.representativeDir = mpdParentDir(mpdPath(rows.text(3), rows.text(4)));
            albums.push_back(std::move(album));
        }
        return albums;
    });
}

CoreResult<std::vector<CoreMpdTrack>> CoreStore::mpdTracksForArtist(std::string_view artist,
    const std::vector<std::string> &albums) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        std::vector<CoreMpdTrack> tracks;
        if (db->version < mpdSchemaVersion) return tracks;
        std::vector<std::string_view> filters;
        filters.reserve(albums.size());
        for (const auto &a : albums) {
            if (!a.empty()) filters.push_back(a);
        }
        std::string sql(mpdTrackSelect);
        sql += " WHERE album_artist_name=?";
        if (!filters.empty()) {
            sql += " AND album_title IN (?";
            for (std::size_t i = 1; i < filters.size(); ++i) sql += ",?";
            sql += ")";
        }
        sql += " ORDER BY lower(album_title), disc_number, track_number, lower(title), catalogue_id, uri";
        Query rows(db->sql, sql, artist);
        for (std::size_t i = 0; i < filters.size(); ++i)
            rows.bindText(static_cast<int>(i + 2), filters[i]);
        while (rows.next()) tracks.push_back(mpdTrack(rows));
        return tracks;
    });
}

CoreResult<void> CoreStore::visitMpdTracks(const std::function<bool(const CoreMpdTrack &)> &visit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < mpdSchemaVersion) return;
        Query rows(db->sql, mpdTrackSelect);
        while (rows.next() && visit(mpdTrack(rows))) {}
    });
}

CoreResult<std::string> CoreStore::committedWriteStamp() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        Query row(db->sql, "SELECT token FROM ops_stamp ORDER BY serial DESC LIMIT 1");
        if (!row.next()) fail(CoreErrorCode::RecoveryRequired, "Core lacks a committed write stamp");
        return std::string(row.text(0));
    });
}

CoreResult<std::vector<std::pair<LinkKey, LinkHeads>>> CoreStore::fileBindingHeads(std::string_view file) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        checkIdentity(file, "file");
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        std::vector<std::pair<LinkKey, LinkHeads>> result;
        const auto rid = identityRow(db->sql, file);
        if (!rid) return result;
        Query targets(db->sql, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.to_rid
            WHERE k.from_rid=?1 AND k.relation='file-of'
            ORDER BY k.to_term LIMIT 33)", *rid);
        while (targets.next()) {
            if (result.size() == 32) fail(CoreErrorCode::ResourceRefused, "Too many file binding targets");
            LinkKey key{std::string(file), "file-of", EntityTarget{std::string(targets.text(0))}};
            auto heads = readLinkHeads(db->sql, key, {});
            result.emplace_back(std::move(key), std::move(heads));
        }
        return result;
    });
}

CoreResult<AssertionHeads> CoreStore::annotationHeads(const AnnotationKey &key, AssertionTrust trust) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        return readAnnotationHeads(db->sql, key, trust);
    });
}

CoreResult<AliasGroup> CoreStore::canonical(AliasRelation relation, std::string_view id, AssertionTrust trust) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        checkTrust(trust);
        GraphBudget budget;
        return readCanonical(db->sql, relation, id, GraphTrust(trust), budget);
    });
}

template<class Call>
auto CoreStore::queryView(const CoreViewOptions &options, Call call) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < viewSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Core grouped views require a schema upgrade");
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        // Pin a writable handle's read transaction before the first view checkpoint.
        if (snapshot) readInstallation(db->sql);
        CoreView view(db->sql, options);
        auto value = call(view);
        view.budget.step();
        return value;
    });
}

CoreResult<LocalEdition> CoreStore::localEdition(std::string_view release, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) {
        auto layout = view.entity(release);
        if (!layout) fail(CoreErrorCode::Storage, "Accepted release is missing");
        auto metadata = view.exactCatalogueMetadata(release, &*layout);
        return LocalEdition{std::move(*layout), std::move(metadata)};
    });
}

CoreResult<AnnotationView> CoreStore::groupedAnnotations(std::string_view listener, std::string_view subject,
    std::string_view kind, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.annotations(listener, subject, kind); });
}

CoreResult<PreferenceView> CoreStore::preferenceView(std::string_view listener, std::string_view subject,
    const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.preference(listener, subject); });
}

CoreResult<std::vector<PersonalView>> CoreStore::personalViews(std::string_view listener,
    std::span<const std::string> subjects, const ActiveRatingPolicy &selection, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) {
        if (subjects.size() > maxCoreViewPage)
            fail(CoreErrorCode::ResourceRefused, "Core personal page exceeds the subject limit");
        checkIdentity(listener, "listener");
        checkRatingPolicy(selection);
        std::vector<PersonalView> page;
        page.reserve(subjects.size());
        for (const auto &subject : subjects) page.push_back(view.personal(listener, subject, selection));
        return page;
    });
}

namespace {

ActiveRating decodeSingleRatingHead(musicdata::ByteView bodyBytes)
{
    auto body = musicdata::decodeRecord(bodyBytes, CatalogueBatch::maxRecordBytes);
    const auto stateText = musicdata::textMember(body, "state");
    const auto *value = musicdata::member(body, "value");
    PersonalState state = PersonalState::Cleared;
    if (stateText == "set") {
        state = musicdata::marked(value) ? PersonalState::Withheld : PersonalState::Set;
    } else if (stateText == "erased") {
        state = PersonalState::Erased;
    }
    std::optional<unsigned> score;
    if (value) {
        if (const auto *number = musicdata::get<std::uint64_t>(value))
            score = static_cast<unsigned>(*number);
    }
    const auto at = musicdata::ViewTime::read(musicdata::member(body, "at"));
    return ActiveRating{state, score, std::string(musicdata::textMember(body, "id")), RatingReason::Causal,
        at.nonnegative ? at.order : 0};
}

ActivePreference decodeSinglePreferenceHead(musicdata::ByteView bodyBytes)
{
    auto body = musicdata::decodeRecord(bodyBytes, CatalogueBatch::maxRecordBytes);
    const auto stateText = musicdata::textMember(body, "state");
    const auto *value = musicdata::member(body, "value");
    PersonalState state = PersonalState::Cleared;
    if (stateText == "set") {
        state = musicdata::marked(value) ? PersonalState::Withheld : PersonalState::Set;
    } else if (stateText == "erased") {
        state = PersonalState::Erased;
    }
    std::optional<Preference> pref;
    if (state == PersonalState::Set && value) {
        const auto text = musicdata::asText(*value);
        if (text == "like") pref = Preference::Like;
        else if (text == "dislike") pref = Preference::Dislike;
    }
    return ActivePreference{state, pref};
}

} // namespace

CoreResult<std::vector<ActiveRating>> CoreStore::activeRatings(std::string_view listener,
    std::span<const std::string> subjects, const ActiveRatingPolicy &selection, const CoreViewOptions &options,
    ResolvedSubjects *known) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < viewSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Core grouped views require a schema upgrade");
        checkTrust(options.trust);
        checkIdentity(listener, "listener");
        checkRatingPolicy(selection);
        for (const auto &subject : subjects) checkCoreViewSubject(subject);

        std::vector<ActiveRating> results(subjects.size());
        if (subjects.empty()) return results;
        if (options.trust.scope == AssertionTrust::Scope::Selected && options.trust.origins.empty())
            return results;

        DirectoryReadCancellation cancel(db->sql, options.cancelled);
        cancel.check();
        std::optional<Transaction> snapshot;
        if (db->writable) {
            snapshot.emplace(db->sql, false);
            readInstallation(db->sql);
        }

        std::optional<CoreView> fallbackView;
        const auto ensureView = [&]() -> CoreView & {
            if (!fallbackView) fallbackView.emplace(db->sql, options);
            return *fallbackView;
        };

        if (options.trust.scope != AssertionTrust::Scope::Installation) {
            std::map<std::string_view, ActiveRating> cache;
            for (std::size_t i = 0; i < subjects.size(); ++i) {
                cancel.check();
                if (const auto it = cache.find(subjects[i]); it != cache.end()) {
                    results[i] = it->second;
                    continue;
                }
                auto rating = ensureView().activeRating(listener, subjects[i], selection);
                cache.emplace(subjects[i], rating);
                results[i] = std::move(rating);
            }
            return results;
        }

        GraphBudget aliasBudget(options.cancelled, options.maxRows, options.maxBytes);
        const auto people = readCanonical(db->sql, AliasRelation::SameListener, listener, GraphTrust{}, aliasBudget);
        std::vector<RowId> peopleRids;
        peopleRids.reserve(people.members.size());
        for (const auto &member : people.members) {
            if (const auto rid = identityRow(db->sql, member)) peopleRids.push_back(*rid);
        }
        if (peopleRids.empty()) return results;

        std::optional<Query> singleHeadQuery;
        if (peopleRids.size() == 1) {
            singleHeadQuery.emplace(db->sql, R"(SELECT h.rid,r.body
                FROM annotation_key k
                JOIN annotation_head h ON h.k=k.k
                JOIN record r ON r.rid=h.rid
                WHERE k.listener_rid=?1 AND k.subject_rid=?2 AND k.kind='rating/1')");
        }

        ResolvedSubjects ownSubjects;
        const auto visits = subjectVisits(db->sql, subjects, known ? *known : ownSubjects, cancel);
        std::map<RowId, ActiveRating> byCanonRid;
        for (const auto i : visits.order) {
            cancel.check();
            const auto *subject = visits.rows[i];
            if (!subject) continue;
            const RowId subjectRid = subject->row;
            const bool aliased = subject->canonical.has_value();
            const RowId canonRid = subject->canonical.value_or(subject->row);

            if (const auto cached = byCanonRid.find(canonRid); cached != byCanonRid.end()) {
                results[i] = cached->second;
                continue;
            }

            ActiveRating resolved;
            if (!aliased && singleHeadQuery) {
                singleHeadQuery->bindInteger(1, peopleRids.front());
                singleHeadQuery->bindInteger(2, subjectRid);
                int headCount = 0;
                musicdata::Bytes firstBody;
                while (singleHeadQuery->next()) {
                    ++headCount;
                    if (headCount == 1) {
                        const auto raw = singleHeadQuery->bytes(1);
                        firstBody.assign(raw.begin(), raw.end());
                    } else {
                        break;
                    }
                }
                singleHeadQuery->reset();
                if (headCount == 1) {
                    resolved = decodeSingleRatingHead(firstBody);
                } else if (headCount > 1) {
                    resolved = ensureView().activeRating(listener, subjects[i], selection);
                }
            } else {
                resolved = ensureView().activeRating(listener, subjects[i], selection);
            }

            byCanonRid.emplace(canonRid, resolved);
            results[i] = std::move(resolved);
        }
        return results;
    });
}

CoreResult<std::vector<ActivePreference>> CoreStore::activePreferences(std::string_view listener,
    std::span<const std::string> subjects, const CoreViewOptions &options,
    ResolvedSubjects *known) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < viewSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Core grouped views require a schema upgrade");
        checkTrust(options.trust);
        checkIdentity(listener, "listener");
        for (const auto &subject : subjects) checkCoreViewSubject(subject);

        std::vector<ActivePreference> results(subjects.size());
        if (subjects.empty()) return results;
        if (options.trust.scope == AssertionTrust::Scope::Selected && options.trust.origins.empty())
            return results;

        DirectoryReadCancellation cancel(db->sql, options.cancelled);
        cancel.check();
        std::optional<Transaction> snapshot;
        if (db->writable) {
            snapshot.emplace(db->sql, false);
            readInstallation(db->sql);
        }

        std::optional<CoreView> fallbackView;
        const auto ensureView = [&]() -> CoreView & {
            if (!fallbackView) fallbackView.emplace(db->sql, options);
            return *fallbackView;
        };

        if (options.trust.scope != AssertionTrust::Scope::Installation) {
            std::map<std::string_view, ActivePreference> cache;
            for (std::size_t i = 0; i < subjects.size(); ++i) {
                cancel.check();
                if (const auto it = cache.find(subjects[i]); it != cache.end()) {
                    results[i] = it->second;
                    continue;
                }
                const auto view = ensureView().preference(listener, subjects[i]);
                ActivePreference pref{view.state, view.value};
                cache.emplace(subjects[i], pref);
                results[i] = std::move(pref);
            }
            return results;
        }

        GraphBudget aliasBudget(options.cancelled, options.maxRows, options.maxBytes);
        const auto people = readCanonical(db->sql, AliasRelation::SameListener, listener, GraphTrust{}, aliasBudget);
        std::vector<RowId> peopleRids;
        peopleRids.reserve(people.members.size());
        for (const auto &member : people.members) {
            if (const auto rid = identityRow(db->sql, member)) peopleRids.push_back(*rid);
        }
        if (peopleRids.empty()) return results;

        std::optional<Query> singleHeadQuery;
        if (peopleRids.size() == 1) {
            singleHeadQuery.emplace(db->sql, R"(SELECT h.rid,r.body
                FROM annotation_key k
                JOIN annotation_head h ON h.k=k.k
                JOIN record r ON r.rid=h.rid
                WHERE k.listener_rid=?1 AND k.subject_rid=?2 AND k.kind='preference/1')");
        }

        ResolvedSubjects ownSubjects;
        const auto visits = subjectVisits(db->sql, subjects, known ? *known : ownSubjects, cancel);
        std::map<RowId, ActivePreference> byCanonRid;
        for (const auto i : visits.order) {
            cancel.check();
            const auto *subject = visits.rows[i];
            if (!subject) continue;
            const RowId subjectRid = subject->row;
            const bool aliased = subject->canonical.has_value();
            const RowId canonRid = subject->canonical.value_or(subject->row);

            if (const auto cached = byCanonRid.find(canonRid); cached != byCanonRid.end()) {
                results[i] = cached->second;
                continue;
            }

            ActivePreference resolved;
            if (!aliased && singleHeadQuery) {
                singleHeadQuery->bindInteger(1, peopleRids.front());
                singleHeadQuery->bindInteger(2, subjectRid);
                int headCount = 0;
                musicdata::Bytes firstBody;
                while (singleHeadQuery->next()) {
                    ++headCount;
                    if (headCount == 1) {
                        const auto raw = singleHeadQuery->bytes(1);
                        firstBody.assign(raw.begin(), raw.end());
                    } else {
                        break;
                    }
                }
                singleHeadQuery->reset();
                if (headCount == 1) {
                    resolved = decodeSinglePreferenceHead(firstBody);
                } else if (headCount > 1) {
                    const auto view = ensureView().preference(listener, subjects[i]);
                    resolved = ActivePreference{view.state, view.value};
                }
            } else {
                const auto view = ensureView().preference(listener, subjects[i]);
                resolved = ActivePreference{view.state, view.value};
            }

            byCanonRid.emplace(canonRid, resolved);
            results[i] = std::move(resolved);
        }
        return results;
    });
}

CoreResult<CoreStore::LegacyAlbumRatings> CoreStore::legacyAlbumRatings() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        LegacyAlbumRatings ratings;
        Query rows(db->sql, R"(SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid
            WHERE e.subject_rid=(SELECT rid FROM identity WHERE public_id=?1) AND e.kind=?2
            AND EXISTS(SELECT 1 FROM principal_trust t WHERE t.origin_rid=e.origin_rid AND t.basis='predecessor')
            ORDER BY e.rid)", readInstallation(db->sql).listener, legacyAlbumRatingKind);
        while (rows.next()) {
            const auto body = musicdata::decodeRecord(rows.bytes(0));
            const auto *fact = musicdata::member(body, "value");
            const auto *score = fact ? musicdata::get<std::uint64_t>(musicdata::member(*fact, "rating")) : nullptr;
            if (!score || *score > 100) continue;
            ratings.insert_or_assign({std::string(musicdata::textMember(*fact, "album_artist")), std::string(musicdata::textMember(*fact, "album"))},
                static_cast<unsigned>(*score));
        }
        return ratings;
    });
}

CoreResult<std::map<std::string, ActiveRating, std::less<>>> CoreStore::allActiveRatings(std::string_view listener,
    const ActiveRatingPolicy &selection, const CoreViewOptions &options, std::string_view subjectKind) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < viewSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Core grouped views require a schema upgrade");
        checkTrust(options.trust);
        checkIdentity(listener, "listener");
        checkRatingPolicy(selection);

        std::map<std::string, ActiveRating, std::less<>> results;
        if (options.trust.scope == AssertionTrust::Scope::Selected && options.trust.origins.empty())
            return results;

        DirectoryReadCancellation cancel(db->sql, options.cancelled);
        cancel.check();
        std::optional<Transaction> snapshot;
        if (db->writable) {
            snapshot.emplace(db->sql, false);
            readInstallation(db->sql);
        }

        std::optional<CoreView> fallbackView;
        const auto ensureView = [&]() -> CoreView & {
            if (!fallbackView) fallbackView.emplace(db->sql, options);
            return *fallbackView;
        };

        const auto wanted = [&](std::string_view subject) {
            const auto kind = musicdata::prefix(subject);
            return coreCatalogueOwnerKind(kind) && (subjectKind.empty() || kind == subjectKind);
        };
        if (options.trust.scope != AssertionTrust::Scope::Installation) {
            Query subjects(db->sql, R"(SELECT DISTINCT s.public_id
                FROM annotation_key k JOIN identity s ON s.rid=k.subject_rid
                WHERE k.kind='rating/1')");
            std::set<std::string, std::less<>> seen;
            while (subjects.next()) {
                cancel.check();
                const std::string id(subjects.text(0));
                if (!wanted(id) || seen.contains(id)) continue;
                auto &view = ensureView();
                const auto group = readCanonical(db->sql, AliasRelation::SameAs, id, GraphTrust(options.trust), view.budget);
                for (const auto &member : group.members) seen.insert(member);
                const auto rating = view.activeRating(listener, id, selection);
                if (rating.state == PersonalState::Unobserved) continue;
                for (const auto &member : group.members) results.emplace(member, rating);
            }
            return results;
        }

        GraphBudget aliasBudget(options.cancelled, options.maxRows, options.maxBytes);
        const auto people = readCanonical(db->sql, AliasRelation::SameListener, listener, GraphTrust{}, aliasBudget);
        std::vector<RowId> peopleRids;
        peopleRids.reserve(people.members.size());
        for (const auto &member : people.members) {
            if (const auto rid = identityRow(db->sql, member)) peopleRids.push_back(*rid);
        }
        if (peopleRids.empty()) return results;

        struct RatingGroup {
            std::string sampleSubject;
            RowId firstKey = 0;
            bool multiKey = false;
            bool hasAliasRow = false;
            int headCount = 0;
            musicdata::Bytes singleHeadBody;
        };
        std::map<RowId, RatingGroup> groups;

        Query scan(db->sql, R"(SELECT k.k,k.subject_rid,s.public_id,a.canon_rid,h.rid,r.body
            FROM annotation_key k
            JOIN identity s ON s.rid=k.subject_rid
            LEFT JOIN alias a ON a.relation='same-as' AND a.member_rid=k.subject_rid
            LEFT JOIN annotation_head h ON h.k=k.k
            LEFT JOIN record r ON r.rid=h.rid
            WHERE k.listener_rid=?1 AND k.kind='rating/1')");
        for (const RowId listenerRid : peopleRids) {
            cancel.check();
            scan.bindInteger(1, listenerRid);
            while (scan.next()) {
                cancel.check();
                const auto subjectId = scan.text(2);
                if (!wanted(subjectId)) continue;
                const RowId keyId = scan.integer(0);
                const RowId subjectRid = scan.integer(1);
                const bool hasAlias = !scan.null(3);
                const RowId canonRid = hasAlias ? scan.integer(3) : subjectRid;

                auto [it, inserted] = groups.try_emplace(canonRid);
                auto &group = it->second;
                if (inserted) {
                    group.sampleSubject.assign(subjectId);
                    group.firstKey = keyId;
                } else if (group.firstKey != keyId) {
                    group.multiKey = true;
                    group.singleHeadBody.clear();
                }
                group.hasAliasRow = group.hasAliasRow || hasAlias;
                if (!scan.null(4)) {
                    ++group.headCount;
                    if (!group.multiKey && group.headCount == 1) {
                        const auto raw = scan.bytes(5);
                        group.singleHeadBody.assign(raw.begin(), raw.end());
                    } else {
                        group.singleHeadBody.clear();
                    }
                }
            }
            scan.reset();
        }

        std::optional<Query> aliasMembers;
        for (auto &[canonRid, group] : groups) {
            cancel.check();
            if (!group.multiKey && group.headCount == 0) continue;
            ActiveRating rating;
            if (!group.multiKey && group.headCount == 1) {
                rating = decodeSingleRatingHead(group.singleHeadBody);
            } else {
                rating = ensureView().activeRating(listener, group.sampleSubject, selection);
            }
            if (rating.state == PersonalState::Unobserved) continue;
            if (!group.hasAliasRow) {
                results.emplace(std::move(group.sampleSubject), std::move(rating));
            } else {
                if (!aliasMembers) {
                    aliasMembers.emplace(db->sql, R"(SELECT i.public_id FROM alias a
                        JOIN identity i ON i.rid=a.member_rid
                        WHERE a.relation='same-as' AND a.canon_rid=?1)");
                }
                aliasMembers->bindInteger(1, canonRid);
                bool emitted = false;
                while (aliasMembers->next()) {
                    results.emplace(std::string(aliasMembers->text(0)), rating);
                    emitted = true;
                }
                aliasMembers->reset();
                if (!emitted) results.emplace(std::move(group.sampleSubject), std::move(rating));
            }
        }
        return results;
    });
}

CoreResult<CoreStore::ActiveRadioFlags> CoreStore::allActiveRadioFlags(std::string_view listener,
    const CoreViewOptions &options) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < viewSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Core grouped views require a schema upgrade");
        checkTrust(options.trust);
        checkIdentity(listener, "listener");

        ActiveRadioFlags flags;
        if (options.trust.scope == AssertionTrust::Scope::Selected && options.trust.origins.empty())
            return flags;

        DirectoryReadCancellation cancel(db->sql, options.cancelled);
        cancel.check();
        std::optional<Transaction> snapshot;
        if (db->writable) {
            snapshot.emplace(db->sql, false);
            readInstallation(db->sql);
        }

        const auto resolveListenerSet = [&]() -> std::pair<std::optional<RowId>, std::vector<RowId>> {
            GraphBudget aliasBudget(options.cancelled, options.maxRows, options.maxBytes);
            const auto ownRid = identityRow(db->sql, listener);
            const auto people = readCanonical(db->sql, AliasRelation::SameListener, listener,
                options.trust.scope == AssertionTrust::Scope::Installation ? GraphTrust{} : GraphTrust(options.trust),
                aliasBudget);
            std::vector<RowId> inherited;
            for (const auto &member : people.members) {
                if (member == listener) continue;
                if (const auto rid = identityRow(db->sql, member)) inherited.push_back(*rid);
            }
            return {ownRid, std::move(inherited)};
        };
        const auto [ownRid, inheritedRids] = resolveListenerSet();

        // Track own-listener decisions separately from inherited listeners so
        // an explicit own-listener head (even state='cleared' or value=false)
        // overrides inherited SameListener values, matching SelectedRadioLibrary::readFlag.
        struct FlagState {
            bool hasOwnHead = false;
            bool ownTrue = false;
            bool inheritedTrue = false;
        };
        std::array<std::map<std::string, FlagState, std::less<>>, 3> states;
        const auto kindIndex = [](std::string_view kind) -> int {
            if (kind == radioAnnotationKind(RadioAnnotation::NeverRadio)) return 0;
            if (kind == radioAnnotationKind(RadioAnnotation::NoLearn)) return 1;
            if (kind == radioAnnotationKind(RadioAnnotation::ContentPin)) return 2;
            return -1;
        };
        const auto headIsSetTrue = [](musicdata::ByteView raw) -> bool {
            const auto body = musicdata::decodeRecord(raw);
            const auto *value = musicdata::get<bool>(musicdata::member(body, "value"));
            return musicdata::textMember(body, "state") == "set" && value && *value;
        };

        Query scan(db->sql, R"(SELECT k.kind, s.public_id, r.body
            FROM annotation_key k
            JOIN identity s ON s.rid=k.subject_rid
            JOIN annotation_head h ON h.k=k.k
            JOIN record r ON r.rid=h.rid
            WHERE k.listener_rid=?1
              AND k.kind IN ('org.muzaiten.never-radio/1','org.muzaiten.no-learn/1','org.muzaiten.content-pin/1'))");

        const auto visitListener = [&](RowId listenerRid, bool isOwn) {
            cancel.check();
            scan.bindInteger(1, listenerRid);
            while (scan.next()) {
                cancel.check();
                const int idx = kindIndex(scan.text(0));
                if (idx < 0) continue;
                auto &entry = states[static_cast<std::size_t>(idx)][std::string(scan.text(1))];
                const bool truth = headIsSetTrue(scan.bytes(2));
                if (isOwn) {
                    entry.hasOwnHead = true;
                    entry.ownTrue = entry.ownTrue || truth;
                } else {
                    entry.inheritedTrue = entry.inheritedTrue || truth;
                }
            }
            scan.reset();
        };

        if (ownRid) visitListener(*ownRid, true);
        for (const RowId rid : inheritedRids) visitListener(rid, false);

        const auto finalize = [](const std::map<std::string, FlagState, std::less<>> &map,
                                 std::set<std::string, std::less<>> &out) {
            for (const auto &[subject, st] : map) {
                const bool active = st.hasOwnHead ? st.ownTrue : st.inheritedTrue;
                if (active) out.insert(subject);
            }
        };
        finalize(states[0], flags.neverRadio);
        finalize(states[1], flags.noLearn);
        finalize(states[2], flags.contentPin);
        return flags;
    });
}

CoreResult<std::map<std::string, std::string, std::less<>>> CoreStore::allRecordingAliases(
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        std::map<std::string, std::string, std::less<>> result;
        if (db->version < assertionSchemaVersion) return result;
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        Query rows(db->sql, R"(SELECT m.public_id,c.public_id FROM identity m
            CROSS JOIN alias a ON a.relation='same-as' AND a.member_rid=m.rid AND a.canon_rid<>m.rid
            CROSS JOIN identity c ON c.rid=a.canon_rid
            WHERE m.public_id>='recording_' AND m.public_id<'recording`')");
        while (rows.next()) {
            cancel.check();
            result.emplace(std::string(rows.text(0)), std::string(rows.text(1)));
        }
        return result;
    });
}

CoreResult<std::string> CoreStore::sameAsAliasStamp(const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < assertionSchemaVersion) return std::string("0");
        DirectoryReadCancellation cancel(db->sql, cancelled);
        cancel.check();
        // Sums and maxima cannot tell two groups that exchanged a member apart.
        musicdata::Sha256 pairs;
        RowId count = 0;
        Query rows(db->sql, R"(SELECT member_rid,canon_rid FROM alias
            WHERE relation='same-as' AND member_rid<>canon_rid ORDER BY member_rid)");
        for (; rows.next(); ++count) {
            cancel.check();
            pairs.addIndex(static_cast<std::uint64_t>(rows.integer(0)));
            pairs.addIndex(static_cast<std::uint64_t>(rows.integer(1)));
        }
        return std::to_string(count) + ':' + native::toHex(pairs.finish());
    });
}

CoreResult<CitationBasis> CoreStore::citationBasis(std::string_view revision, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.citations(revision); });
}

CoreResult<IdentifierLookup> CoreStore::identifierLookup(std::string_view key, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.identifier(key); });
}

CoreResult<SubjectIdentifiers> CoreStore::subjectIdentifiers(std::string_view subject, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.subjectIdentifiers(subject); });
}

CoreResult<PreferredIdentifier> CoreStore::preferredIdentifier(std::string_view subject,
    std::span<const std::string> namespaces, std::span<const std::string> keys, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.preferred(subject, namespaces, keys); });
}

CoreResult<MetadataView> CoreStore::metadataView(std::string_view subject, std::span<const MetadataSource> priorities,
    const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) {
        view.prioritizeMetadata(priorities);
        return view.metadataView(subject);
    });
}

CoreResult<PublicCatalogueDisplay> CoreStore::publicListingCatalogueDisplay(std::string_view listingId,
    std::string_view fallbackRecordingId, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) {
        return view.publicListingCatalogueDisplay(listingId, fallbackRecordingId);
    });
}

CoreResult<std::vector<RecordingSource>> CoreStore::recordingSources(std::string_view recording,
    const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.recordingSources(recording); });
}

namespace detail {
namespace {
std::optional<std::pair<std::string_view, std::string_view>> parseAccountInstanceOwner(std::string_view instance)
{
    const auto firstSlash = instance.find('/');
    if (firstSlash == std::string_view::npos || firstSlash == 0) return std::nullopt;
    const auto ext = instance.substr(0, firstSlash);
    const auto rest = instance.substr(firstSlash + 1);
    const auto secondSlash = rest.find('/');
    const auto acct = secondSlash == std::string_view::npos ? rest : rest.substr(0, secondSlash);
    if (acct.empty()) return std::nullopt;
    return std::pair{ext, acct};
}
} // namespace

bool listingOwnedBy(const Database &db, std::string_view extension, std::string_view connection,
    std::string_view listing, std::span<const std::string> allowedServices, bool boundedRead)
{
    if (extension.empty() || listing.empty() || musicdata::prefix(listing) != "listing")
        return false;
    if (connection == extensionOwnerAccountTokenUtf8)
        return false;

    Query rec(db, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
        WHERE i.public_id=?1 AND e.kind='listing')", listing);
    if (!rec.next()) return false;
    const auto bytes = rec.bytes(0);
    if (boundedRead && bytes.size() > 64 * 1024)
        fail(CoreErrorCode::ResourceRefused, "Listing exceeds the projection limit");
    const auto body = musicdata::decodeRecord(bytes, boundedRead ? 256 * 1024 : CatalogueBatch::maxBytes);
    const auto scope = musicdata::textMember(body, "scope");
    const auto service = musicdata::textMember(body, "service");
    const auto instance = musicdata::textMember(body, "instance");

    if (scope == "public") {
        if (!instance.empty() || service.empty()) return false;
        return std::ranges::find(allowedServices, service) != allowedServices.end();
    }
    if (scope != "account") return false;

    const auto parsed = parseAccountInstanceOwner(instance);
    if (!parsed) return false;
    const auto [instExt, instAcct] = *parsed;
    if (instExt != extension) return false;
    const bool extensionOwned = instAcct == extensionOwnerAccountTokenUtf8;
    if (!extensionOwned && (connection.empty() || instAcct != connection))
        return false;

    const auto version = pragma(db, "PRAGMA user_version");
    const auto verifyRows = [&](Query &rows) -> bool {
        while (rows.next()) {
            if (rows.text(0) != instExt || rows.text(1) != instAcct)
                return false;
        }
        return true;
    };
    if (version >= observationCoordinateSchemaVersion) {
        Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
            WHERE scope=1 AND public_id=?1 AND record_kind='listing')", listing);
        if (!verifyRows(obs)) return false;
        Query legacy(db, R"(SELECT extension,account FROM ops_observation_identity_v29
            WHERE public_id=?1 AND record_kind='listing')", listing);
        if (!verifyRows(legacy)) return false;
        if (version >= observationRetirementSchemaVersion) {
            Query retired(db, "SELECT extension,account FROM ops_retired_listing_owner WHERE public_id=?1", listing);
            if (!verifyRows(retired)) return false;
        }
    } else if (version >= observationSchemaVersion) {
        Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
            WHERE public_id=?1 AND record_kind='listing')", listing);
        if (!verifyRows(obs)) return false;
    }
    return true;
}

std::optional<ListingObservationOwner> readListingObservationOwner(
    const Database &db, std::string_view listing)
{
    const auto version = pragma(db, "PRAGMA user_version");
    if (version < observationSchemaVersion) return std::nullopt;
    std::optional<ListingObservationOwner> found;
    const auto merge = [&](std::string_view ext, std::string_view acct) -> bool {
        if (ext.empty() || acct.empty()) return true;
        if (!found) {
            found = ListingObservationOwner{std::string(ext), std::string(acct)};
            return true;
        }
        if (found->extension != ext || found->account != acct) {
            found.reset();
            return false;
        }
        return true;
    };
    if (version >= observationCoordinateSchemaVersion) {
        Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
            WHERE scope=1 AND public_id=?1 AND record_kind='listing')", listing);
        while (obs.next()) {
            if (!merge(obs.text(0), obs.text(1))) return std::nullopt;
        }
        Query legacy(db, R"(SELECT extension,account FROM ops_observation_identity_v29
            WHERE public_id=?1 AND record_kind='listing')", listing);
        while (legacy.next()) {
            if (!merge(legacy.text(0), legacy.text(1))) return std::nullopt;
        }
        if (version >= observationRetirementSchemaVersion) {
            Query retired(db, "SELECT extension,account FROM ops_retired_listing_owner WHERE public_id=?1", listing);
            while (retired.next()) {
                if (!merge(retired.text(0), retired.text(1))) return std::nullopt;
            }
        }
        return found;
    }
    Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
        WHERE public_id=?1 AND record_kind='listing')", listing);
    while (obs.next()) {
        if (!merge(obs.text(0), obs.text(1))) return std::nullopt;
    }
    return found;
}

bool accountOwnsSubject(const Database &db, std::string_view extension, std::string_view account,
    std::string_view subject, GraphBudget &budget)
{
    if (extension.empty() || account.empty() || subject.empty()) return false;
    const auto version = pragma(db, "PRAGMA user_version");
    const GraphTrust trust{};
    std::vector<std::string> members;
    if (version >= assertionSchemaVersion) {
        members = readCanonical(db, AliasRelation::SameAs, subject, trust, budget).members;
    } else {
        members.emplace_back(subject);
    }

    const auto checkListingOwned = [&](std::string_view listingId, musicdata::ByteView bodyBytes) -> bool {
        const auto body = musicdata::decodeRecord(bodyBytes, CatalogueBatch::maxBytes);
        if (musicdata::textMember(body, "scope") != "account") return false;
        const auto parsed = parseAccountInstanceOwner(musicdata::textMember(body, "instance"));
        if (!parsed || parsed->first != extension || parsed->second != account) return false;
        if (version >= observationCoordinateSchemaVersion) {
            Query obs(db, R"(SELECT scope,extension,account FROM ops_observation_identity
                WHERE public_id=?1 AND record_kind='listing')", listingId);
            while (obs.next()) {
                budget.step();
                if (obs.integer(0) == 0 || obs.text(1) != extension || obs.text(2) != account)
                    return false;
            }
            Query legacy(db, R"(SELECT extension,account FROM ops_observation_identity_v29
                WHERE public_id=?1 AND record_kind='listing')", listingId);
            while (legacy.next()) {
                budget.step();
                if (legacy.text(0) != extension || legacy.text(1) != account)
                    return false;
            }
        } else if (version >= observationSchemaVersion) {
            Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
                WHERE public_id=?1 AND record_kind='listing')", listingId);
            while (obs.next()) {
                budget.step();
                if (obs.text(0) != extension || obs.text(1) != account)
                    return false;
            }
        }
        return true;
    };

    const auto checkListingIdOwned = [&](std::string_view listingId) -> bool {
        if (listingId.empty() || musicdata::prefix(listingId) != "listing") return false;
        Query rec(db, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
            WHERE i.public_id=?1 AND e.kind='listing')", listingId);
        if (!rec.next()) return false;
        return checkListingOwned(listingId, rec.bytes(0));
    };

    const auto checkSubjectEvidence = [&](RowId targetRid) -> bool {
        Query pubEv(db, R"(SELECT 1 FROM evidence
            WHERE subject_rid=?1 AND kind IN ('catalogue-metadata/1','claim/1','authority-resolution/1')
            LIMIT 1)", targetRid);
        if (pubEv.next()) return false;

        Query privEv(db, R"(SELECT r.body FROM evidence e JOIN record r USING(rid)
            WHERE e.subject_rid=?1 AND e.kind='private-metadata/1')", targetRid);
        while (privEv.next()) {
            budget.step();
            const auto body = musicdata::decodeRecord(privEv.bytes(0), CatalogueBatch::maxBytes);
            const auto *val = musicdata::member(body, "value");
            const auto *src = val ? musicdata::member(*val, "source") : nullptr;
            if (!src) return false;
            if (musicdata::member(*src, "file")) return false;
            if (const auto srcListing = musicdata::textMember(*src, "listing"); !srcListing.empty()) {
                if (!checkListingIdOwned(srcListing)) return false;
            } else if (const auto srcKey = musicdata::textMember(*src, "key"); !srcKey.empty()) {
                const auto parsed = parseAccountInstanceOwner(srcKey);
                if (!parsed || parsed->first != extension || parsed->second != account) return false;
            } else {
                return false;
            }
        }
        return true;
    };

    bool hasOwnedClaim = false;
    for (const auto &memberId : members) {
        budget.step();
        if (version >= observationCoordinateSchemaVersion) {
            Query obs(db, R"(SELECT scope,extension,account FROM ops_observation_identity
                WHERE public_id=?1)", memberId);
            while (obs.next()) {
                budget.step();
                if (obs.integer(0) == 0) return false;
                if (obs.text(1) != extension || obs.text(2) != account) return false;
                hasOwnedClaim = true;
            }
            Query legacy(db, R"(SELECT extension,account FROM ops_observation_identity_v29
                WHERE public_id=?1)", memberId);
            while (legacy.next()) {
                budget.step();
                if (legacy.text(0) != extension || legacy.text(1) != account) return false;
                hasOwnedClaim = true;
            }
        } else if (version >= observationSchemaVersion) {
            Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
                WHERE public_id=?1)", memberId);
            while (obs.next()) {
                budget.step();
                if (obs.text(0) != extension || obs.text(1) != account) return false;
                hasOwnedClaim = true;
            }
        }

        const auto memberRid = identityRow(db, memberId);
        if (!memberRid) continue;
        if (!checkSubjectEvidence(*memberRid)) return false;

        if (version >= assertionSchemaVersion) {
            Query idLinks(db, R"(SELECT 1 FROM link_key
                WHERE from_rid=?1 AND relation='identified-by' AND state IN (1, 3, 4) LIMIT 1)", *memberRid);
            if (idLinks.next()) return false;

            std::set<RowId> targets;
            targets.insert(*memberRid);
            Query plays(db, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.from_rid
                WHERE k.to_rid=?1 AND k.relation='plays-recording' AND k.state=3)", *memberRid);
            while (plays.next()) {
                budget.step();
                const auto trackGroup = readCanonical(db, AliasRelation::SameAs, plays.text(0), trust, budget);
                for (const auto &trackMember : trackGroup.members) {
                    budget.step();
                    const auto trackRid = identityRow(db, trackMember);
                    if (!trackRid) continue;
                    if (!checkSubjectEvidence(*trackRid)) return false;
                    targets.insert(*trackRid);
                }
            }
            for (const RowId targetRid : targets) {
                Query fileLinks(db, R"(SELECT 1 FROM link_key
                    WHERE to_rid=?1 AND relation='file-of' AND state=3 LIMIT 1)", targetRid);
                if (fileLinks.next()) return false;

                Query listings(db, R"(SELECT i.public_id, r.body
                    FROM link_key k
                    JOIN identity i ON i.rid=k.from_rid
                    JOIN entity e ON e.rid=k.from_rid
                    JOIN record r ON r.rid=k.from_rid
                    WHERE k.to_rid=?1 AND k.relation='listing-of' AND k.state=3 AND e.kind='listing')", targetRid);
                while (listings.next()) {
                    budget.step();
                    if (!checkListingOwned(listings.text(0), listings.bytes(1)))
                        return false;
                    hasOwnedClaim = true;
                }
            }
        }
    }
    return hasOwnedClaim;
}
} // namespace detail

CoreResult<bool> CoreStore::ownsListing(std::string_view extension, std::string_view connection,
    std::string_view listing, std::span<const std::string> allowedServices) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        return detail::listingOwnedBy(db->sql, extension, connection, listing, allowedServices, bool(db->readCancelled));
    });
}

CoreResult<bool> CoreStore::accountOwnsSubject(std::string_view extension, std::string_view account,
    std::string_view subject, const CoreViewOptions &options) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        GraphBudget budget(options.cancelled, options.maxRows, options.maxBytes);
        return detail::accountOwnsSubject(db->sql, extension, account, subject, budget);
    });
}

CoreResult<std::optional<CoreStore::ListingObservationOwner>> CoreStore::listingObservationOwner(
    std::string_view listing) const
{
    return storeResult([&]() -> std::optional<ListingObservationOwner> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (listing.empty() || musicdata::prefix(listing) != "listing")
            return std::nullopt;
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        return db->version >= observationSchemaVersion
            ? readListingObservationOwner(db->sql, listing) : std::nullopt;
    });
}

CoreResult<std::vector<std::string>> CoreStore::listingCandidates(std::string_view after, unsigned limit) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (limit == 0 || limit > 129) fail(CoreErrorCode::Rejected, "Invalid listing read window");
        // Seek on public_id across both portable and observed listings.
        Query rows(db->sql, R"(SELECT i.public_id FROM identity i CROSS JOIN entity e USING(rid)
            WHERE i.public_id>?1 AND i.public_id>='listing_' AND i.public_id<'listing`'
                AND e.kind='listing' ORDER BY i.public_id LIMIT ?2)", after, static_cast<RowId>(limit));
        std::vector<std::string> listings;
        while (rows.next()) listings.emplace_back(rows.text(0));
        return listings;
    });
}

CoreResult<std::optional<std::string>> CoreStore::listingForResolvedSubject(std::string_view extension,
    std::string_view connection, std::string_view subject, const CoreViewOptions &options,
    std::span<const std::string> allowedServices) const
{
    return storeResult([&]() -> std::optional<std::string> {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        if (extension.empty() || !coreCatalogueOwnerKind(musicdata::prefix(subject))) return std::nullopt;
        checkIdentity(subject);
        GraphBudget budget(options.cancelled, options.maxRows, options.maxBytes);
        const auto group = readCanonical(db->sql, AliasRelation::SameAs, subject, GraphTrust(options.trust), budget);
        std::set<RowId> targets;
        const bool bounded = bool(db->readCancelled);
        for (const auto &member : group.members) {
            budget.step();
            const auto row = identityRow(db->sql, member);
            if (!row) continue;
            targets.insert(*row);
            if (musicdata::prefix(member) == "recording") {
                Query tracks(db->sql, R"(SELECT from_rid FROM link_key
                    WHERE to_rid=?1 AND relation='plays-recording' AND state=3)", *row);
                while (tracks.next()) {
                    budget.step();
                    targets.insert(tracks.integer(0));
                }
            }
        }
        for (const auto target : targets) {
            Query listings(db->sql, R"(SELECT i.public_id FROM link_key k JOIN identity i ON i.rid=k.from_rid
                WHERE k.to_rid=?1 AND k.relation='listing-of' AND k.state=3)", target);
            while (listings.next()) {
                budget.step();
                const std::string id(listings.text(0));
                if (!detail::listingOwnedBy(db->sql, extension, connection, id, allowedServices, bounded))
                    continue;
                Query rec(db->sql, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
                    WHERE i.public_id=?1 AND e.kind='listing')", id);
                if (rec.next() && musicdata::textMember(musicdata::decodeRecord(rec.bytes(0)), "scope") == "public") {
                    const auto canon = readCanonical(db->sql, AliasRelation::SameAs, id,
                        GraphTrust(options.trust), budget).canonical;
                    if (canon != id && detail::listingOwnedBy(db->sql, extension, connection, canon, allowedServices, bounded)) {
                        Query cRec(db->sql, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
                            WHERE i.public_id=?1 AND e.kind='listing')", canon);
                        if (cRec.next() && musicdata::textMember(musicdata::decodeRecord(cRec.bytes(0)), "scope") == "public")
                            return canon;
                    }
                }
                return id;
            }
        }
        for (const auto &member : group.members) {
            budget.step();
            if (db->version >= observationCoordinateSchemaVersion) {
                Query sibling(db->sql, R"(SELECT l.public_id FROM ops_observation_identity s
                    JOIN ops_observation_identity l ON l.scope=1 AND l.extension=s.extension AND l.account=s.account
                      AND l.service=s.service AND l.item=s.item AND l.opaque_key=s.opaque_key
                      AND l.record_kind='listing'
                    WHERE s.scope=1 AND s.public_id=?1 AND s.extension=?2
                      AND (s.account=?3 OR s.account=?4) AND s.record_kind<>'listing')",
                    member, extension, connection, extensionOwnerAccountTokenUtf8);
                while (sibling.next()) {
                    budget.step();
                    const std::string id(sibling.text(0));
                    if (detail::listingOwnedBy(db->sql, extension, connection, id, allowedServices, bounded))
                        return id;
                }
                const bool hasRetirement = db->version >= observationRetirementSchemaVersion;
                Query legacy(db->sql, hasRetirement ? R"(SELECT l.public_id FROM ops_observation_identity_v29 s
                    JOIN ops_observation_identity_v29 l ON l.extension=s.extension AND l.account=s.account
                      AND l.service=s.service AND l.item=s.item AND l.opaque_key=s.opaque_key
                      AND l.subject_kind=s.subject_kind AND l.record_kind='listing'
                    WHERE s.public_id=?1 AND s.extension=?2
                      AND (s.account=?3 OR s.account=?4) AND s.record_kind<>'listing'
                      AND NOT EXISTS (
                          SELECT 1 FROM ops_observation_identity_v29_retired rs
                          WHERE rs.extension=s.extension AND rs.account=s.account
                            AND rs.service=s.service AND rs.item=s.item
                            AND rs.opaque_key=s.opaque_key AND rs.subject_kind=s.subject_kind
                            AND rs.record_kind=s.record_kind
                      )
                      AND NOT EXISTS (
                          SELECT 1 FROM ops_observation_identity_v29_retired rl
                          WHERE rl.extension=l.extension AND rl.account=l.account
                            AND rl.service=l.service AND rl.item=l.item
                            AND rl.opaque_key=l.opaque_key AND rl.subject_kind=l.subject_kind
                            AND rl.record_kind=l.record_kind
                      ))" : R"(SELECT l.public_id FROM ops_observation_identity_v29 s
                    JOIN ops_observation_identity_v29 l ON l.extension=s.extension AND l.account=s.account
                      AND l.service=s.service AND l.item=s.item AND l.opaque_key=s.opaque_key
                      AND l.subject_kind=s.subject_kind AND l.record_kind='listing'
                    WHERE s.public_id=?1 AND s.extension=?2
                      AND (s.account=?3 OR s.account=?4) AND s.record_kind<>'listing')",
                    member, extension, connection, extensionOwnerAccountTokenUtf8);
                while (legacy.next()) {
                    budget.step();
                    const std::string id(legacy.text(0));
                    if (detail::listingOwnedBy(db->sql, extension, connection, id, allowedServices, bounded))
                        return id;
                }
            } else if (db->version >= observationSchemaVersion) {
                Query sibling(db->sql, R"(SELECT l.public_id FROM ops_observation_identity s
                    JOIN ops_observation_identity l ON l.extension=s.extension AND l.account=s.account
                      AND l.service=s.service AND l.item=s.item AND l.opaque_key=s.opaque_key
                      AND l.subject_kind=s.subject_kind AND l.record_kind='listing'
                    WHERE s.public_id=?1 AND s.extension=?2 AND s.account=?3 AND s.record_kind<>'listing')",
                    member, extension, connection);
                while (sibling.next()) {
                    budget.step();
                    const std::string id(sibling.text(0));
                    if (detail::listingOwnedBy(db->sql, extension, connection, id, allowedServices, bounded))
                        return id;
                }
            }
        }
        return std::nullopt;
    });
}

CoreResult<std::vector<std::string>> CoreStore::listingResolvedSubjects(std::string_view extension,
    std::string_view connection, std::string_view listing, const CoreViewOptions &options,
    std::span<const std::string> allowedServices) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        if (extension.empty() || musicdata::prefix(listing) != "listing")
            fail(CoreErrorCode::Rejected, "Invalid listing identifier");
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        const bool owned = detail::listingOwnedBy(db->sql, extension, connection, listing, allowedServices,
            bool(db->readCancelled));
        if (!owned) fail(CoreErrorCode::Rejected, "scope_denied");
        checkTrust(options.trust);
        GraphBudget budget(options.cancelled, options.maxRows, options.maxBytes);
        const GraphTrust trust(options.trust);
        std::set<std::string> subjects;
        const auto addCanonical = [&](std::string_view id) {
            if (id.empty()) return;
            const auto group = readCanonical(db->sql, AliasRelation::SameAs, id, trust, budget);
            subjects.insert(group.canonical);
            for (const auto &member : group.members) subjects.insert(member);
        };
        const auto rid = identityRow(db->sql, listing);
        bool accountScoped = false;
        bool publicScoped = false;
        if (rid) {
            Query rec(db->sql, "SELECT r.body FROM entity e JOIN record r USING(rid) WHERE e.rid=?1 AND e.kind='listing'", *rid);
            if (rec.next()) {
                const auto listingBody = musicdata::decodeRecord(rec.bytes(0));
                const auto scope = musicdata::textMember(listingBody, "scope");
                accountScoped = scope == "account";
                publicScoped = scope == "public";
            }
        }
        const auto collectListingSubjects = [&](RowId memberRid) {
            Query targets(db->sql, R"(SELECT i.public_id,k.to_rid FROM link_key k JOIN identity i ON i.rid=k.to_rid
                WHERE k.from_rid=?1 AND k.relation='listing-of' AND k.state=3 AND k.to_rid IS NOT NULL
                ORDER BY i.public_id)", memberRid);
            while (targets.next()) {
                budget.step();
                const std::string target(targets.text(0));
                addCanonical(target);
                if (musicdata::prefix(target) == "track") {
                    Query plays(db->sql, R"(SELECT r.public_id FROM link_key k JOIN identity r ON r.rid=k.to_rid
                        WHERE k.from_rid=?1 AND k.relation='plays-recording' AND k.state=3 AND k.to_rid IS NOT NULL)",
                        targets.integer(1));
                    while (plays.next()) {
                        budget.step();
                        addCanonical(plays.text(0));
                    }
                }
            }
        };
        if (rid) {
            if (publicScoped) {
                const auto listingGroup = readCanonical(db->sql, AliasRelation::SameAs, listing, trust, budget);
                for (const auto &memberId : listingGroup.members) {
                    budget.step();
                    if (musicdata::prefix(memberId) != "listing") continue;
                    const auto memberRid = identityRow(db->sql, memberId);
                    if (!memberRid) continue;
                    if (memberId != listing) {
                        Query mRec(db->sql, "SELECT r.body FROM entity e JOIN record r USING(rid) WHERE e.rid=?1 AND e.kind='listing'", *memberRid);
                        if (!mRec.next() || musicdata::textMember(musicdata::decodeRecord(mRec.bytes(0)), "scope") != "public")
                            continue;
                    }
                    collectListingSubjects(*memberRid);
                }
            } else {
                collectListingSubjects(*rid);
            }
        }
        if (accountScoped) {
            if (db->version >= observationCoordinateSchemaVersion) {
                Query sibling(db->sql, R"(SELECT s.public_id FROM ops_observation_identity l
                    JOIN ops_observation_identity s ON s.scope=1 AND s.extension=l.extension AND s.account=l.account
                        AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                        AND s.record_kind<>'listing'
                    WHERE l.scope=1 AND l.public_id=?1 AND l.record_kind='listing' AND l.extension=?2
                        AND (l.account=?3 OR l.account=?4))",
                    listing, extension, connection, extensionOwnerAccountTokenUtf8);
                while (sibling.next()) {
                    budget.step();
                    addCanonical(sibling.text(0));
                }
                const bool hasRetirement = db->version >= observationRetirementSchemaVersion;
                Query legacy(db->sql, hasRetirement ? R"(SELECT s.public_id FROM ops_observation_identity_v29 l
                    JOIN ops_observation_identity_v29 s ON s.extension=l.extension AND s.account=l.account
                        AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                        AND s.subject_kind=l.subject_kind AND s.record_kind<>'listing'
                    WHERE l.public_id=?1 AND l.record_kind='listing' AND l.extension=?2
                        AND (l.account=?3 OR l.account=?4)
                        AND NOT EXISTS (
                            SELECT 1 FROM ops_observation_identity_v29_retired rl
                            WHERE rl.extension=l.extension AND rl.account=l.account
                              AND rl.service=l.service AND rl.item=l.item
                              AND rl.opaque_key=l.opaque_key AND rl.subject_kind=l.subject_kind
                              AND rl.record_kind=l.record_kind
                        )
                        AND NOT EXISTS (
                            SELECT 1 FROM ops_observation_identity_v29_retired rs
                            WHERE rs.extension=s.extension AND rs.account=s.account
                              AND rs.service=s.service AND rs.item=s.item
                              AND rs.opaque_key=s.opaque_key AND rs.subject_kind=s.subject_kind
                              AND rs.record_kind=s.record_kind
                        ))" : R"(SELECT s.public_id FROM ops_observation_identity_v29 l
                    JOIN ops_observation_identity_v29 s ON s.extension=l.extension AND s.account=l.account
                        AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                        AND s.subject_kind=l.subject_kind AND s.record_kind<>'listing'
                    WHERE l.public_id=?1 AND l.record_kind='listing' AND l.extension=?2
                        AND (l.account=?3 OR l.account=?4))",
                    listing, extension, connection, extensionOwnerAccountTokenUtf8);
                while (legacy.next()) {
                    budget.step();
                    addCanonical(legacy.text(0));
                }
            } else if (db->version >= observationSchemaVersion) {
                Query sibling(db->sql, R"(SELECT s.public_id FROM ops_observation_identity l
                    JOIN ops_observation_identity s ON s.extension=l.extension AND s.account=l.account
                        AND s.service=l.service AND s.item=l.item AND s.opaque_key=l.opaque_key
                        AND s.subject_kind=l.subject_kind AND s.record_kind<>'listing'
                    WHERE l.public_id=?1 AND l.record_kind='listing' AND l.extension=?2 AND (?3='' OR l.account=?3))",
                    listing, extension, connection);
                while (sibling.next()) {
                    budget.step();
                    addCanonical(sibling.text(0));
                }
            }
        }
        return std::vector<std::string>(subjects.begin(), subjects.end());
    });
}

namespace {

std::optional<std::string> readFileLocatorUnlocked(const Database &sql, int version, std::string_view fileId)
{
    if (version >= placementSchemaVersion) {
        Query placed(sql, R"(SELECT r.absolute_path,p.relative_path FROM identity i
            JOIN ops_file_placement p ON p.file_rid=i.rid
            JOIN ops_file_root r ON r.root=p.root
            WHERE i.public_id=?1 AND p.present=1 LIMIT 1)", fileId);
        if (placed.next()) {
            std::string full(placed.text(0));
            const auto rel = placed.text(1);
            if (!rel.empty()) {
                if (!full.empty() && full.back() != '/') full.push_back('/');
                full.append(rel);
            }
            return full;
        }
    }
    Query rec(sql, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
        WHERE i.public_id=?1 AND e.kind='file')", fileId);
    if (!rec.next()) return std::nullopt;
    const auto body = musicdata::decodeRecord(rec.bytes(0));
    const auto locator = musicdata::textMember(body, "locator");
    if (locator.empty()) return std::nullopt;
    return std::string(locator);
}

std::string sha256BlobToHex(musicdata::ByteView blob)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(blob.size() * 2);
    for (const std::uint8_t b : blob) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0FU]);
    }
    return hex;
}

} // namespace

CoreResult<std::optional<std::string>> CoreStore::fileLocator(std::string_view fileId) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        checkIdentity(fileId, "file");
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        return readFileLocatorUnlocked(db->sql, db->version, fileId);
    });
}

CoreResult<std::vector<CoreStore::LocalChromaprintCandidate>> CoreStore::localFilesForFingerprinting(
    std::optional<std::string_view> fileFilter,
    std::optional<std::string_view> pathFilter) const
{
    return storeResult([&] {
        std::vector<LocalChromaprintCandidate> result;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (fileFilter) checkIdentity(*fileFilter, "file");
        if (pathFilter) checkScanPath(*pathFilter, true);
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);

        if (db->version >= scannerSourceSchemaVersion) {
            // A carried file waits for the scan that reads it.
            const char *managedSql = db->version >= bindingSchemaVersion
                ? R"(SELECT i.public_id, r.absolute_path, p.relative_path,
                        COALESCE(c.recording, ''), COALESCE(w.duration, 0),
                        EXISTS(SELECT 1 FROM evidence e WHERE e.subject_rid=i.rid AND e.kind='chromaprint/1')
                    FROM ops_file_placement p
                    JOIN identity i ON i.rid=p.file_rid
                    JOIN ops_file_root r ON r.root=p.root
                    LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid AND (c.version=p.version OR c.observed_at=0)
                    LEFT JOIN ops_binding_content w ON w.file_rid=p.file_rid AND w.version=p.version
                    WHERE p.present=1 AND c.observed_at IS NOT 0
                      AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)
                    ORDER BY r.absolute_path, p.relative_path)"
                : R"(SELECT i.public_id, r.absolute_path, p.relative_path,
                        COALESCE(c.recording, ''), 0,
                        EXISTS(SELECT 1 FROM evidence e WHERE e.subject_rid=i.rid AND e.kind='chromaprint/1')
                    FROM ops_file_placement p
                    JOIN identity i ON i.rid=p.file_rid
                    JOIN ops_file_root r ON r.root=p.root
                    LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid AND (c.version=p.version OR c.observed_at=0)
                    WHERE p.present=1 AND c.observed_at IS NOT 0
                      AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)
                    ORDER BY r.absolute_path, p.relative_path)";
            Query managed(db->sql, managedSql);
            while (managed.next()) {
                const std::string fileId(managed.text(0));
                const std::string nativePath = nativeFilePath(managed.text(1), managed.text(2));
                if (fileFilter && fileId != *fileFilter) continue;
                if (pathFilter && nativePath != *pathFilter) continue;
                result.push_back(LocalChromaprintCandidate{
                    fileId, nativePath, std::string(managed.text(3)),
                    managed.integer(4), managed.integer(5) != 0, false});
            }
        }
        if (db->version >= adHocFileSchemaVersion) {
            Query adHoc(db->sql, R"(SELECT i.public_id, a.native_path, a.recording, a.duration_ms,
                    EXISTS(SELECT 1 FROM evidence e WHERE e.subject_rid=i.rid AND e.kind='chromaprint/1')
                FROM ops_adhoc_file a
                JOIN identity i ON i.rid=a.file_rid
                ORDER BY a.native_path)");
            while (adHoc.next()) {
                const std::string fileId(adHoc.text(0));
                const std::string nativePath(adHoc.text(1));
                if (fileFilter && fileId != *fileFilter) continue;
                if (pathFilter && nativePath != *pathFilter) continue;
                result.push_back(LocalChromaprintCandidate{
                    fileId, nativePath, std::string(adHoc.text(2)),
                    adHoc.integer(3), adHoc.integer(4) != 0, true});
            }
        }
        return result;
    });
}

CoreResult<std::vector<CoreStore::IndexedChromaprint>> CoreStore::indexedChromaprints(
    std::optional<std::string_view> fileFilter) const
{
    return storeResult([&] {
        std::vector<IndexedChromaprint> result;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < chromaprintMatchSchemaVersion) return result;
        if (fileFilter) {
            const auto parsed = musicdata::TypeId::parse(*fileFilter);
            if (parsed.prefix != "file" && parsed.prefix != "listing")
                fail(CoreErrorCode::Rejected, "Expected file or listing identity");
        }
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);

        auto collect = [&](Query &rows) {
            while (rows.next()) {
                const std::string fileId(rows.text(0));
                const std::string recordingId(rows.text(5));
                if (recordingId.empty()) continue;
                const auto fpView = rows.bytes(4);
                result.push_back(IndexedChromaprint{
                    fileId, std::string(rows.text(1)), recordingId,
                    static_cast<std::uint32_t>(rows.integer(2)),
                    static_cast<std::uint64_t>(rows.integer(3)),
                    musicdata::Bytes(fpView.begin(), fpView.end())});
            }
        };
        if (fileFilter) {
            const auto filterRid = identityRow(db->sql, *fileFilter);
            if (!filterRid) return result;
            Query rows(db->sql, R"(SELECT fi.public_id, ei.public_id, ci.algorithm, ci.duration_ms, ci.fingerprint,
                    COALESCE(
                        (SELECT c.recording FROM ops_file_placement p
                            JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
                            WHERE p.file_rid=ci.file_rid AND p.present=1
                              AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)),
                        (SELECT a.recording FROM ops_adhoc_file a WHERE a.file_rid=ci.file_rid),
                        (SELECT ri.public_id FROM link_key lk
                            JOIN identity ri ON ri.rid=lk.to_rid
                            WHERE lk.from_rid=ci.file_rid AND lk.relation='listing-of' AND lk.state=3
                            LIMIT 1),
                        '')
                FROM ops_chromaprint_index ci
                JOIN identity fi ON fi.rid=ci.file_rid
                JOIN identity ei ON ei.rid=ci.evidence_rid
                WHERE ci.file_rid=?1)", *filterRid);
            collect(rows);
        } else {
            Query rows(db->sql, R"(SELECT fi.public_id, ei.public_id, ci.algorithm, ci.duration_ms, ci.fingerprint,
                    COALESCE(
                        (SELECT c.recording FROM ops_file_placement p
                            JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
                            WHERE p.file_rid=ci.file_rid AND p.present=1
                              AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)),
                        (SELECT a.recording FROM ops_adhoc_file a WHERE a.file_rid=ci.file_rid),
                        (SELECT ri.public_id FROM link_key lk
                            JOIN identity ri ON ri.rid=lk.to_rid
                            WHERE lk.from_rid=ci.file_rid AND lk.relation='listing-of' AND lk.state=3
                            LIMIT 1),
                        '')
                FROM ops_chromaprint_index ci
                JOIN identity fi ON fi.rid=ci.file_rid
                JOIN identity ei ON ei.rid=ci.evidence_rid
                ORDER BY fi.public_id)");
            collect(rows);
        }
        return result;
    });
}

CoreResult<bool> CoreStore::hasIndexedChromaprint(std::string_view fileOrListingId) const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < chromaprintMatchSchemaVersion) return false;
        const auto parsed = musicdata::TypeId::parse(fileOrListingId);
        if (parsed.prefix != "file" && parsed.prefix != "listing")
            fail(CoreErrorCode::Rejected, "Expected file or listing identity");
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);

        const auto filterRid = identityRow(db->sql, fileOrListingId);
        if (!filterRid) return false;

        Query row(db->sql, R"(SELECT 1 FROM ops_chromaprint_index ci
            WHERE ci.file_rid=?1 AND (
                EXISTS (SELECT 1 FROM ops_file_placement p
                    JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
                    WHERE p.file_rid=ci.file_rid AND p.present=1 AND c.recording<>''
                      AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root))
                OR EXISTS (SELECT 1 FROM ops_adhoc_file a WHERE a.file_rid=ci.file_rid AND a.recording<>'')
                OR EXISTS (SELECT 1 FROM link_key lk WHERE lk.from_rid=ci.file_rid AND lk.relation='listing-of' AND lk.state=3)
            ) LIMIT 1)", *filterRid);
        return row.next();
    });
}

CoreResult<std::vector<CoreStore::IndexedChromaprint>> CoreStore::chromaprintLshCandidates(
    std::string_view fileId, unsigned limit) const
{
    return storeResult([&] {
        std::vector<IndexedChromaprint> result;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < chromaprintMatchSchemaVersion) return result;
        {
            const auto parsed = musicdata::TypeId::parse(fileId);
            if (parsed.prefix != "file" && parsed.prefix != "listing")
                fail(CoreErrorCode::Rejected, "Expected file or listing identity");
        }
        if (limit == 0 || limit > 256) limit = 64;
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);

        const auto fileRid = identityRow(db->sql, fileId);
        if (!fileRid) return result;

        Query rows(db->sql, R"(SELECT fi.public_id, ei.public_id, ci.algorithm, ci.duration_ms, ci.fingerprint,
                COALESCE(
                    (SELECT c.recording FROM ops_file_placement p
                        JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
                        WHERE p.file_rid=ci.file_rid AND p.present=1
                          AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)),
                    (SELECT a.recording FROM ops_adhoc_file a WHERE a.file_rid=ci.file_rid),
                    (SELECT ri.public_id FROM link_key lk
                        JOIN identity ri ON ri.rid=lk.to_rid
                        WHERE lk.from_rid=ci.file_rid AND lk.relation='listing-of' AND lk.state=3
                        LIMIT 1),
                    '')
            FROM (
                SELECT b2.file_rid, COUNT(*) AS hits
                FROM ops_chromaprint_band b1
                JOIN ops_chromaprint_band b2 ON b2.band=b1.band AND b2.hash=b1.hash
                WHERE b1.file_rid=?1 AND b2.file_rid<>?1
                GROUP BY b2.file_rid
                HAVING hits>=2
                ORDER BY hits DESC, b2.file_rid ASC
                LIMIT ?2
            ) cand
            JOIN ops_chromaprint_index ci ON ci.file_rid=cand.file_rid
            JOIN identity fi ON fi.rid=ci.file_rid
            JOIN identity ei ON ei.rid=ci.evidence_rid)",
            *fileRid, static_cast<RowId>(limit));
        while (rows.next()) {
            const std::string recordingId(rows.text(5));
            if (recordingId.empty()) continue;
            const auto fpView = rows.bytes(4);
            result.push_back(IndexedChromaprint{
                std::string(rows.text(0)), std::string(rows.text(1)), recordingId,
                static_cast<std::uint32_t>(rows.integer(2)),
                static_cast<std::uint64_t>(rows.integer(3)),
                musicdata::Bytes(fpView.begin(), fpView.end())});
        }
        return result;
    });
}

CoreResult<std::vector<CoreStore::AudioMatchSummary>> CoreStore::audioMatchLinks(
    std::optional<std::string_view> stateFilter) const
{
    return storeResult([&] {
        std::vector<AudioMatchSummary> result;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);

        Query rows(db->sql, R"(SELECT fi.public_id, ti.public_id, li.public_id, l.state, r.body
            FROM link_head h
            JOIN link l ON l.rid=h.rid
            JOIN link_key k ON k.k=l.k
            JOIN identity li ON li.rid=l.rid
            JOIN identity fi ON fi.rid=k.from_rid
            JOIN identity ti ON ti.rid=k.to_rid
            JOIN record r ON r.rid=l.rid
            WHERE k.relation='same-as' AND k.to_rid IS NOT NULL
            ORDER BY fi.public_id, ti.public_id, li.public_id)");
        while (rows.next()) {
            const std::string state(rows.text(3));
            if (stateFilter && !stateFilter->empty() && *stateFilter != "all" && state != *stateFilter)
                continue;
            const auto body = musicdata::decodeRecord(rows.bytes(4), CatalogueBatch::maxRecordBytes);
            const auto rule = musicdata::textMember(body, "rule");

            std::string matchEvidenceId;
            std::string fileA, fileB;
            std::uint32_t score = 0;
            std::uint64_t overlapMs = 0;
            std::int64_t offsetMs = 0;
            bool citesAudioMatch = false;

            const auto inspectEvidence = [&](std::string_view evId) {
                Query evRow(db->sql, R"(SELECT e.kind, r.body FROM identity i
                    JOIN evidence e ON e.rid=i.rid JOIN record r ON r.rid=e.rid
                    WHERE i.public_id=?1)", evId);
                if (!evRow.next() || evRow.text(0) != "audio-match/1") return false;
                const auto evBody = musicdata::decodeRecord(evRow.bytes(1), CatalogueBatch::maxRecordBytes);
                const auto *val = musicdata::member(evBody, "value");
                if (!val) return false;
                matchEvidenceId = std::string(evId);
                fileA = std::string(musicdata::textMember(evBody, "subject"));
                fileB = std::string(musicdata::textMember(*val, "other"));
                if (const auto *s = musicdata::get<std::uint64_t>(musicdata::member(val, "score")))
                    score = static_cast<std::uint32_t>(*s);
                if (const auto *ov = musicdata::get<std::uint64_t>(musicdata::member(val, "overlap_ms")))
                    overlapMs = *ov;
                if (const auto *off = musicdata::get<std::uint64_t>(musicdata::member(val, "offset_ms")))
                    offsetMs = static_cast<std::int64_t>(*off);
                else if (const auto *neg = musicdata::get<musicdata::Negative>(musicdata::member(val, "offset_ms")))
                    offsetMs = -static_cast<std::int64_t>(neg->argument) - 1;
                return true;
            };

            for (const auto &cite : musicdata::items(musicdata::member(body, "cites"))) {
                if (inspectEvidence(musicdata::asText(cite))) {
                    citesAudioMatch = true;
                    break;
                }
            }
            if (!citesAudioMatch && rule != localAudioMatchRule) continue;

            result.push_back(AudioMatchSummary{
                std::string(rows.text(0)), std::string(rows.text(1)),
                std::move(fileA), std::move(fileB),
                std::string(rows.text(2)), std::move(matchEvidenceId),
                state, std::string(rule), score, overlapMs, offsetMs});
        }
        return result;
    });
}

CoreResult<CoreStore::AuthorityStatus> CoreStore::authorityStatus() const
{
    return storeResult([&] {
        AuthorityStatus status;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);

        Query evRows(db->sql, R"(SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid
            WHERE e.kind='authority-resolution/1')");
        while (evRows.next()) {
            const auto body = musicdata::decodeRecord(evRows.bytes(0), CatalogueBatch::maxRecordBytes);
            const auto *val = musicdata::member(body, "value");
            const auto outcome = val ? musicdata::textMember(*val, "outcome") : std::string_view{};
            if (outcome == "same") ++status.resolvedSame;
            else if (outcome == "redirect") ++status.resolvedRedirect;
            else if (outcome == "not-found") ++status.resolvedNotFound;
            else if (outcome == "unavailable") ++status.resolvedUnavailable;
        }
        if (db->version >= chromaprintMatchSchemaVersion) {
            Query fpCount(db->sql, "SELECT count(*) FROM ops_chromaprint_index");
            if (fpCount.next()) status.fingerprintedFiles = static_cast<std::size_t>(fpCount.integer(0));
        }
        // Count candidate links minted by acoustIdLookupRule.
        {
            Query rows(db->sql, R"(SELECT r.body FROM link_head h
                JOIN link l ON l.rid=h.rid JOIN record r ON r.rid=l.rid
                WHERE l.state='candidate')");
            while (rows.next()) {
                const auto body = musicdata::decodeRecord(rows.bytes(0), CatalogueBatch::maxRecordBytes);
                if (musicdata::textMember(body, "rule") == acoustIdLookupRule) ++status.candidateAcoustIdLinks;
            }
        }
        if (db->version >= scannerSourceSchemaVersion) {
            Query roots(db->sql, R"(SELECT r.absolute_path FROM ops_file_root r
                WHERE NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root)
                ORDER BY r.absolute_path)");
            while (roots.next()) status.enabledRoots.emplace_back(roots.text(0));
        }
        const auto pending = checkedResult(pendingAuthorityRecordingKeys(10000));
        status.pendingRecordingMbids = pending.size();
        return status;
    });
}

CoreResult<std::vector<std::string>> CoreStore::pendingAuthorityRecordingKeys(unsigned limit) const
{
    return storeResult([&] {
        std::vector<std::string> result;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        db->requireAssertions();
        if (limit == 0 || limit > 10000) limit = 100;
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);

        std::set<std::string> keys;
        Query linked(db->sql, R"(SELECT DISTINCT to_term FROM link_key
            WHERE relation='identified-by' AND state IN (1,3)
              AND to_term >= 'musicbrainz-recording:' AND to_term < 'musicbrainz-recording;'
            ORDER BY to_term)");
        while (linked.next()) {
            const auto normalized = musicdata::normalizeIdentifier(linked.text(0), true);
            if (normalized && normalized->starts_with("musicbrainz-recording:"))
                keys.insert(*normalized);
        }
        if (db->version >= bindingSchemaVersion) {
            Query members(db->sql, R"(SELECT DISTINCT key FROM ops_binding_member
                WHERE current=1 AND key >= 'musicbrainz-recording:' AND key < 'musicbrainz-recording;'
                ORDER BY key)");
            while (members.next()) {
                const auto normalized = musicdata::normalizeIdentifier(members.text(0), true);
                if (normalized && normalized->starts_with("musicbrainz-recording:"))
                    keys.insert(*normalized);
            }
        }

        for (const auto &key : keys) {
            if (result.size() >= limit) break;
            std::string authorityId;
            try {
                authorityId = musicdata::TypeId::forAuthorityRecord(key).format();
            } catch (const musicdata::CodecError &) {
                continue;
            }
            bool settled = false;
            if (const auto authRid = identityRow(db->sql, authorityId)) {
                Query ev(db->sql, R"(SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid
                    WHERE e.subject_rid=?1 AND e.kind='authority-resolution/1')", *authRid);
                while (ev.next()) {
                    const auto body = musicdata::decodeRecord(ev.bytes(0), CatalogueBatch::maxRecordBytes);
                    const auto *val = musicdata::member(body, "value");
                    const auto outcome = val ? musicdata::textMember(*val, "outcome") : std::string_view{};
                    if (outcome == "same" || outcome == "redirect" || outcome == "not-found") {
                        settled = true;
                        break;
                    }
                }
            }
            if (!settled) result.push_back(key);
        }
        return result;
    });
}

CoreResult<std::vector<CoreStore::IndexedChromaprint>> CoreStore::filesPendingAcoustIdLookup(
    std::optional<std::string_view> fileFilter, unsigned limit) const
{
    return storeResult([&] {
        std::vector<IndexedChromaprint> result;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < chromaprintMatchSchemaVersion) return result;
        if (limit == 0 || limit > 1000) limit = 100;
        const auto all = checkedResult(indexedChromaprints(fileFilter));
        std::optional<Transaction> snapshot;
        if (db->writable) snapshot.emplace(db->sql, false);
        GraphBudget budget;
        for (const auto &entry : all) {
            if (result.size() >= limit) break;
            if (fileFilter) {
                result.push_back(entry);
                continue;
            }
            const auto group = readCanonical(db->sql, AliasRelation::SameAs, entry.recordingId, GraphTrust{}, budget);
            bool hasAcceptedMbid = false;
            for (const auto &memberId : group.members) {
                const auto rid = identityRow(db->sql, memberId);
                if (!rid) continue;
                Query check(db->sql, R"(SELECT 1 FROM link_key
                    WHERE from_rid=?1 AND relation='identified-by' AND state=3
                      AND to_term >= 'musicbrainz-recording:' AND to_term < 'musicbrainz-recording;'
                    LIMIT 1)", *rid);
                if (check.next()) {
                    hasAcceptedMbid = true;
                    break;
                }
            }
            if (!hasAcceptedMbid) result.push_back(entry);
        }
        return result;
    });
}

CoreResult<std::vector<std::string>> CoreStore::localPathsForContentProof(
    std::string_view wholeSha256,
    std::optional<std::tuple<std::string_view, std::int64_t, std::int64_t>> pcmKey) const
{
    return storeResult([&] {
        std::vector<std::string> paths;
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        if (db->version < bindingSchemaVersion) return paths;
        const auto collect = [&](Query &rows) {
            while (rows.next()) {
                std::string full = nativeFilePath(rows.text(0), rows.text(1));
                if (std::ranges::find(paths, full) == paths.end()) {
                    paths.push_back(std::move(full));
                }
            }
        };
        if (!wholeSha256.empty()) {
            Query rows(db->sql, R"(SELECT r.absolute_path,p.relative_path
                FROM ops_binding_content w
                JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
                JOIN ops_file_placement p ON p.file_rid=w.file_rid AND p.version=w.version
                JOIN ops_file_root r ON r.root=p.root
                WHERE w.whole=?1 AND p.present=1 AND p.pending=0
                  AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)
                ORDER BY r.absolute_path,p.relative_path)", wholeSha256);
            collect(rows);
        }
        if (pcmKey) {
            const auto &[pcm, rate, frames] = *pcmKey;
            Query rows(db->sql, R"(SELECT r.absolute_path,p.relative_path
                FROM ops_binding_content w
                JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
                JOIN ops_file_placement p ON p.file_rid=w.file_rid AND p.version=w.version
                JOIN ops_file_root r ON r.root=p.root
                WHERE w.pcm=?1 AND w.rate=?2 AND w.frames=?3 AND p.present=1 AND p.pending=0
                  AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=p.root)
                ORDER BY r.absolute_path,p.relative_path)",
                pcm, static_cast<RowId>(rate), static_cast<RowId>(frames));
            collect(rows);
        }
        return paths;
    });
}

CoreResult<std::vector<std::string>> CoreStore::similarCovers(std::string_view artwork, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.covers(artwork); });
}

CoreResult<CoreStore::SubjectArtworkResolution> CoreStore::resolveArtworkForSubject(
    std::string_view recordingId,
    std::string_view releaseId,
    bool preferRelease,
    const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) {
        if (!recordingId.empty()) checkIdentity(recordingId, "recording");
        if (!releaseId.empty()) checkIdentity(releaseId, "release");

        SubjectArtworkResolution out;

        const auto appendArtworkRows = [&](RowId artworkRid, const std::string &artworkId,
                                           std::vector<ResolvedCoreArtwork> &dest,
                                           std::set<std::pair<std::string, std::string>> &seenPairs) {
            if (db->version >= artworkIndexSchemaVersion) {
                Query rows(db->sql, R"(SELECT sha256,width,height,placeholder,palette
                    FROM ops_artwork_index
                    WHERE artwork_rid=?1
                    ORDER BY (placeholder IS NOT NULL) DESC, (palette IS NOT NULL) DESC, evidence_rid DESC)",
                    artworkRid);
                while (rows.next()) {
                    const auto shaView = rows.bytes(0);
                    if (shaView.size() != 32) continue;
                    std::string shaHex = sha256BlobToHex(shaView);
                    if (!seenPairs.emplace(artworkId, shaHex).second) continue;
                    ResolvedCoreArtwork item;
                    item.sha256Hex = std::move(shaHex);
                    if (!rows.null(3)) {
                        const auto ph = rows.bytes(3);
                        item.placeholderBytes.assign(ph.begin(), ph.end());
                    }
                    if (!rows.null(4)) {
                        const auto pal = rows.bytes(4);
                        item.paletteBytes.assign(pal.begin(), pal.end());
                    }
                    item.artworkId = artworkId;
                    item.width = static_cast<int>(rows.integer(1));
                    item.height = static_cast<int>(rows.integer(2));
                    dest.push_back(std::move(item));
                }
                return;
            }
            // Read-only fallback on un-upgraded (< v33) stores.
            Query rows(db->sql, R"(SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid
                WHERE e.subject_rid=?1 AND e.kind IN ('catalogue-image/1','private-image/1')
                ORDER BY e.rid DESC)", artworkRid);
            while (rows.next()) {
                const auto body = musicdata::decodeRecord(rows.bytes(0), CatalogueBatch::maxRecordBytes);
                const auto *val = musicdata::member(body, "value");
                const auto *sha = musicdata::get<musicdata::Bytes>(musicdata::member(val, "sha256"));
                if (!sha || sha->size() != 32) continue;
                std::string shaHex = sha256BlobToHex(*sha);
                if (!seenPairs.emplace(artworkId, shaHex).second) continue;
                ResolvedCoreArtwork item;
                item.sha256Hex = std::move(shaHex);
                const auto *sigs = musicdata::member(val, "signatures");
                if (const auto *ph = musicdata::get<musicdata::Bytes>(musicdata::member(sigs, "placeholder/1")))
                    item.placeholderBytes = *ph;
                if (const auto *pal = musicdata::get<musicdata::Bytes>(musicdata::member(sigs, "palette/1")))
                    item.paletteBytes = *pal;
                item.artworkId = artworkId;
                if (const auto *w = musicdata::get<std::uint64_t>(musicdata::member(val, "width")))
                    item.width = static_cast<int>(*w);
                if (const auto *h = musicdata::get<std::uint64_t>(musicdata::member(val, "height")))
                    item.height = static_cast<int>(*h);
                dest.push_back(std::move(item));
            }
        };

        std::set<std::pair<std::string, std::string>> seenDirectPairs;
        std::vector<std::string> directArtworkOrder;
        std::set<std::string> seenDirectArtworks;

        const auto collectForSubject = [&](std::string_view subjectId) {
            if (subjectId.empty()) return;
            for (const auto &artId : view.depictedArtworks(subjectId)) {
                const auto artRid = identityRow(db->sql, artId);
                if (!artRid) continue;
                if (seenDirectArtworks.insert(artId).second)
                    directArtworkOrder.push_back(artId);
                appendArtworkRows(*artRid, artId, out.direct, seenDirectPairs);
            }
        };

        if (preferRelease) {
            collectForSubject(releaseId);
            collectForSubject(recordingId);
        } else {
            collectForSubject(recordingId);
            collectForSubject(releaseId);
        }

        if (!recordingId.empty()) {
            std::set<std::string> seenPaths;
            for (const auto &src : view.recordingSources(recordingId)) {
                if (src.kind != RecordingSourceKind::File) continue;
                if (const auto locator = readFileLocatorUnlocked(db->sql, db->version, src.id);
                    locator && !locator->empty() && seenPaths.insert(*locator).second) {
                    out.localFilePaths.push_back(*locator);
                }
            }
        }

        std::set<std::string> seenNeighborArtworks = seenDirectArtworks;
        std::set<std::pair<std::string, std::string>> seenNeighborPairs = seenDirectPairs;
        for (const auto &artId : directArtworkOrder) {
            for (const auto &neighborId : view.covers(artId)) {
                if (!seenNeighborArtworks.insert(neighborId).second) continue;
                const auto neighborRid = identityRow(db->sql, neighborId);
                if (!neighborRid) continue;
                appendArtworkRows(*neighborRid, neighborId, out.similarNeighbors, seenNeighborPairs);
            }
        }

        return out;
    });
}

CoreResult<std::vector<CatalogueView>> CoreStore::catalogueViews(std::span<const std::string> subjects,
    std::span<const MetadataSource> priorities, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) {
        if (subjects.size() > maxCoreViewPage)
            fail(CoreErrorCode::ResourceRefused, "Core catalogue page exceeds the subject limit");
        view.prioritizeMetadata(priorities);
        std::vector<CatalogueView> page;
        page.reserve(subjects.size());
        for (const auto &subject : subjects) page.push_back(view.catalogue(subject));
        return page;
    });
}

CoreResult<binding::RecordingPreview> CoreStore::previewRecordingBinding(const binding::RecordingBucket &bucket,
    const std::function<bool()> &cancelled) const
{
    return queryView(CoreViewOptions{{}, cancelled}, [&](CoreView &view) {
        return view.recordingBinding(bucket, readInstallation(db->sql).frontier);
    });
}

CoreResult<CatalogueCommit> CoreStore::setUserTrust(std::string_view origin, UserTrust decision,
    const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::Unopened, "Core writer is unopened");
        Transaction tx(db->sql);
        auto outcome = changeUserTrust(db->sql, origin, decision, cancelled);
        commitSources(tx, outcome, cancelled);
        return outcome;
    });
}

}
