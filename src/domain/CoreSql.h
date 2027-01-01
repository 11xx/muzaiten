#pragma once

#include "domain/CoreStore.h"
#include "domain/binding/FileContentProof.h"
#include "app/StorePathChecks.h"
#include "musicdata/CodecError.h"

#include <list>
#include <memory>
#include <mutex>
#include <sqlite3.h>
#include <string_view>
#include <sys/types.h>
#include <type_traits>
#include <unordered_map>

namespace muzaiten::domain {
struct AdmitCatalogue;
struct ConvertExtensionObservations;
struct ExtensionConversionManifest;
struct ExtensionConversionReport;
struct ReconcileLegacyIdentities;
}

namespace muzaiten::domain::detail {

struct Failure {
    CoreError error;
};

[[noreturn]] inline void fail(CoreErrorCode code, std::string message, int sqliteResult = 0)
{
    throw Failure{{code, std::move(message), sqliteResult}};
}

using RowId = sqlite3_int64;

template<class Call>
auto storeResult(Call call) -> CoreResult<decltype(call())>
{
    try {
        if constexpr (std::is_void_v<decltype(call())>) {
            call();
            return {};
        } else {
            return call();
        }
    } catch (const Failure &failure) {
        return std::unexpected(failure.error);
    } catch (const StorePaths::Refusal &refusal) {
        return std::unexpected(CoreError{CoreErrorCode::UnsafePath, refusal.what()});
    } catch (const musicdata::CodecError &error) {
        return std::unexpected(CoreError{CoreErrorCode::Rejected, error.what()});
    }
}

template<class T>
T checkedResult(CoreResult<T> result)
{
    if (!result) throw Failure{std::move(result.error())};
    if constexpr (!std::is_void_v<T>)
        return std::move(*result);
}

// ops_file_capture.observed_at of a capture carried from an older library.
// Core has not read that file. The scan that reads it replaces the row.
inline constexpr RowId carriedCapture = 0;

// Whether capture c describes placement p. A carried capture keeps describing
// its file until a scan has read it, while size and modification time agree.
inline constexpr std::string_view currentCapture = R"((c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
    AND ((p.pending=0 AND c.mtime_nanoseconds IS p.mtime_nanoseconds
        AND (c.version=p.version OR EXISTS (SELECT 1 FROM ops_binding_content prior
            WHERE prior.file_rid=c.file_rid AND prior.version=c.version AND prior.file_device IS NOT NULL)))
        OR c.observed_at=0)))";

// The same rule for a schema without native witnesses.
inline constexpr std::string_view unwitnessedCurrentCapture = R"((c.byte_size=p.byte_size
    AND c.mtime_seconds=p.mtime_seconds AND p.pending=0 AND c.mtime_nanoseconds IS p.mtime_nanoseconds
    AND c.version=p.version))";

struct DiskHeader {
    unsigned application, version;
    bool empty = false;
};

std::optional<DiskHeader> readDiskHeader(const std::filesystem::path &file);
bool privateFileExists(const std::filesystem::path &file);
bool databaseFootprint(const std::filesystem::path &file);
void createPrivateDirectories(const std::filesystem::path &path);
std::uint64_t walFileBytes(const std::filesystem::path &file);
void seedDatabase(const std::filesystem::path &file, bool exclusive = false);

enum class CacheProfile { WritableOwner, WritableNoMmap, ReusableReader, TransientReader };

enum class DatabaseAccess { ReadOnly, ReadOnlyWal, Immutable, Write };

/**
 * Idle compiled statements of one connection, keyed by SQL text.
 *
 * Compiling a statement costs more than running a typical point query or
 * insert. take() removes a statement from the cache, so nested queries with
 * equal text each own a separate one. give() accepts only statements that
 * reset cleanly. SQLite recompiles a cached statement after a schema change.
 * The lock matches SQLite's own serialized use of a connection.
 */
class StatementCache {
public:
    static constexpr std::size_t maxIdle = 128;

    StatementCache() = default;
    ~StatementCache() { close(); }
    StatementCache(const StatementCache &) = delete;
    StatementCache &operator=(const StatementCache &) = delete;

    // PRAGMA and transaction statements can act while they compile.
    static bool reusable(std::string_view sql);
    sqlite3_stmt *take(std::string_view sql);
    void give(sqlite3_stmt *statement);
    void clear();
    // Statements returned after close() are finalized.
    void close();

private:
    using Idle = std::list<sqlite3_stmt *>;

    std::mutex m_mutex;
    Idle m_idle; // Most recently used first.
    std::unordered_multimap<std::string_view, Idle::iterator> m_bySql; // Keys point at sqlite3_sql().
    bool m_closed = false;
};

class Database {
public:
    // SQLite owns the local, delete-on-close backing file of a temporary database.
    Database() : Database({}, true) {}
    explicit Database(const std::filesystem::path &file, bool writable, bool readOnlyWal = false,
        std::optional<CacheProfile> profile = std::nullopt)
        : Database(file, writable ? DatabaseAccess::Write
            : readOnlyWal ? DatabaseAccess::ReadOnlyWal : DatabaseAccess::ReadOnly, profile) {}
    Database(const std::filesystem::path &file, DatabaseAccess access,
        std::optional<CacheProfile> profile = std::nullopt);
    void check(int status) const;
    void exec(const char *sql) const { check(sqlite3_exec(handle.get(), sql, nullptr, nullptr, nullptr)); }
    RowId inserted() const { return sqlite3_last_insert_rowid(handle.get()); }
    sqlite3 *get() const { return handle.get(); }
    void configureWal(bool persistent) const;
    const std::shared_ptr<StatementCache> &statements() const { return idle; }
    void shrinkMemory() const
    {
        if (!handle) return;
        idle->clear();
        sqlite3_db_release_memory(handle.get());
    }
    void close()
    {
        if (idle) idle->close();
        handle.reset();
    }
    ~Database() { close(); }
    Database(Database &&) = default;
    Database &operator=(Database &&) = delete;

private:
    std::shared_ptr<StatementCache> idle = std::make_shared<StatementCache>();
    std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> handle{nullptr, sqlite3_close_v2};
};

struct VerifiedSchemaKey {
    dev_t device = 0;
    ino_t inode = 0;
    RowId application = 0;
    RowId userVersion = 0;
    RowId schemaVersion = 0;
    std::string generation;
    bool operator==(const VerifiedSchemaKey &) const = default;
};

bool isSchemaVerifiedCached(const VerifiedSchemaKey &key);
void markSchemaVerified(VerifiedSchemaKey key);

RowId pragma(const Database &db, const char *sql);
std::optional<ListingObservationOwner> readListingObservationOwner(const Database &db, std::string_view listing);
bool listingOwnedBy(const Database &db, std::string_view extension, std::string_view connection,
    std::string_view listing, std::span<const std::string> allowedServices = {}, bool boundedRead = false);
std::uint64_t recordObservationCollisionRefusal(std::string_view context,
    const ObservationIdentity &key);

void verifyCoreSchemaObjects(const Database &db, RowId version);

class Query {
public:
    template<class... Args>
    Query(const Database &owner, std::string_view sql, const Args &...args) : db(owner)
    {
        const bool reusable = StatementCache::reusable(sql);
        if (reusable) {
            statement.get_deleter().cache = db.statements();
            statement.reset(db.statements()->take(sql));
        }
        if (!statement) {
            sqlite3_stmt *prepared = nullptr;
            const int status = sqlite3_prepare_v3(db.get(), sql.data(), static_cast<int>(sql.size()),
                reusable ? SQLITE_PREPARE_PERSISTENT : 0U, &prepared, nullptr);
            statement.reset(prepared);
            db.check(status);
        }
        [[maybe_unused]] int index = 0;
        (bind(++index, args), ...);
    }

    void bindText(int index, std::string_view value) { bind(index, value); }
    void bindInteger(int index, RowId value) { bind(index, value); }
    void bindBytes(int index, musicdata::ByteView value) { bind(index, value); }
    void reset() { db.check(sqlite3_reset(statement.get())); }
    int changes() const { return sqlite3_changes(db.get()); }

    bool next()
    {
        const int status = sqlite3_step(statement.get());
        if (status == SQLITE_ROW) return true;
        if (status != SQLITE_DONE) db.check(status);
        return false;
    }
    RowId integer(int col) const { return sqlite3_column_int64(statement.get(), col); }
    int type(int col) const { return sqlite3_column_type(statement.get(), col); }
    bool null(int col) const { return sqlite3_column_type(statement.get(), col) == SQLITE_NULL; }
    std::string_view text(int col) const
    {
        const auto *value = reinterpret_cast<const char *>(sqlite3_column_text(statement.get(), col));
        return value ? std::string_view(value, static_cast<std::size_t>(sqlite3_column_bytes(statement.get(), col)))
                     : std::string_view{};
    }
    musicdata::ByteView bytes(int col) const
    {
        return {static_cast<const std::uint8_t *>(sqlite3_column_blob(statement.get(), col)),
            static_cast<std::size_t>(sqlite3_column_bytes(statement.get(), col))};
    }

private:
    void bind(int index, RowId value)
    {
        db.check(sqlite3_bind_int64(statement.get(), index, value));
    }
    void bind(int index, std::string_view value)
    {
        db.check(sqlite3_bind_text64(statement.get(), index, value.empty() ? "" : value.data(),
            value.size(), SQLITE_TRANSIENT, SQLITE_UTF8));
    }
    void bind(int index, musicdata::ByteView value)
    {
        const void *data = value.empty() ? static_cast<const void *>("") : value.data();
        db.check(sqlite3_bind_blob64(statement.get(), index, data, value.size(), SQLITE_TRANSIENT));
    }
    template<class T>
    void bind(int index, const std::optional<T> &value)
    {
        if (value) bind(index, *value);
        else db.check(sqlite3_bind_null(statement.get(), index));
    }

    struct Release {
        std::shared_ptr<StatementCache> cache;
        void operator()(sqlite3_stmt *held) const
        {
            if (cache) cache->give(held);
            else sqlite3_finalize(held);
        }
    };

    const Database &db;
    std::unique_ptr<sqlite3_stmt, Release> statement;
};

template<class... Args>
void write(const Database &db, std::string_view sql, const Args &...args)
{
    Query statement(db, sql, args...);
    if (statement.next()) fail(CoreErrorCode::Storage, "Unexpected result from domain store write");
}

class Transaction {
public:
    explicit Transaction(const Database &database, bool writable = true) : db(database)
    {
        db.exec(writable ? "BEGIN IMMEDIATE" : "BEGIN");
    }
    ~Transaction()
    {
        if (pending) sqlite3_exec(db.get(), "ROLLBACK", nullptr, nullptr, nullptr);
    }
    Transaction(const Transaction &) = delete;
    Transaction &operator=(const Transaction &) = delete;

    void commit()
    {
        db.exec("COMMIT");
        pending = false;
    }

private:
    const Database &db;
    bool pending = true;
};

void initializeCoreSchema(const Database &db, std::string_view generation, std::string_view listener,
    std::string_view origin, bool temporary = false);
void indexPortableListingKey(const Database &db, RowId listing, const musicdata::Value &body);
void indexFileLocator(const Database &db, RowId fileRid, const musicdata::Value &body);
CoreInstallation readInstallation(const Database &db);
CatalogueCommit acceptBatch(const Database &db, const AdmitCatalogue &batch,
    const std::function<bool()> &cancelled);
CatalogueCommit acceptCatalogue(const Database &db, const CatalogueBatch &batch,
    const std::function<bool()> &cancelled);
struct LegacyReconciliationContext {
    std::filesystem::path witnessDbPath;
    std::filesystem::path rootsDbPath;
};

StorePaths::LibraryRootsLock verifyLegacyIdentityProofs(const Database &db,
    const ReconcileLegacyIdentities &command, const LegacyReconciliationContext &context,
    const std::function<bool()> &cancelled);
struct RetiredAdHocFile {
    std::string fileId;
    std::string recording;
    std::string evidence;
    ScanReadWitness witness;
    std::int64_t durationMs = 0;
    binding::AdHocContentProof content;
};

// The content of a file in the forms that ops_binding_source.digest holds. A file
// that a scan did not read whole is known by the checksum of its audio, and a
// renamed file without any checksum by its inode.
struct SourceProof {
    std::optional<std::string> whole, audio, inode = {};

    bool matches(std::string_view digest) const { return whole == digest || audio == digest || inode == digest; }
};

std::string inodeDigest(std::string_view inode);
SourceProof sourceProof(const std::optional<std::string> &whole, const std::optional<binding::ContentMatch> &audio);
// The proof of the current capture. Empty when the capture has none.
SourceProof currentSourceProof(const Database &db, RowId file);

std::optional<ScanReadWitness> directDiskWitness(const std::string &path);
void verifyAdHocDiskWitness(const std::string &nativePath, const ScanReadWitness &expected, bool invokeTestHook = false);
void retractFileBindings(const Database &db, AdmitCatalogue &batch, std::string_view origin, std::int64_t at,
    RowId fileRid, std::string_view file);
std::optional<RetiredAdHocFile> retireAdHocFileAtPath(const Database &db, AdmitCatalogue &batch,
    std::string_view origin, std::int64_t at, std::string_view nativePath, std::vector<std::string> &changedLocalFiles);
bool adHocContentMatches(const RetiredAdHocFile &retired, const binding::AdHocContentProof &current,
    std::int64_t currentDurationMs, std::string_view currentNativePath);
void appendAdHocSameAsLink(const Database &db, AdmitCatalogue &batch, std::string_view origin, std::int64_t at,
    std::string_view firstRecording, std::string_view secondRecording, std::string_view rule,
    std::string_view firstEvidence, std::string_view secondEvidence);
void upsertChromaprintIndex(const Database &db, RowId fileRid, RowId evidenceRid,
    std::uint32_t algorithm, std::uint64_t durationMs, musicdata::ByteView fingerprint);
void upsertFileSummary(const Database &db, RowId fileRid, RowId version, std::string_view nativePath,
    std::int64_t durationMs, musicdata::ByteView archive, std::int64_t archiveSize);
ExtensionConversionReport planExtensionObservationConversion(
    const Database &db,
    const std::filesystem::path &coreFilePath,
    const std::vector<ExtensionConversionManifest> &manifests,
    bool liveInstanceDetected,
    const std::function<bool()> &cancelled = {});
CoreCommandOutcome executeExtensionObservationConversion(
    const Database &db,
    const std::filesystem::path &coreFilePath,
    const ConvertExtensionObservations &command,
    const std::function<bool()> &cancelled,
    CatalogueCommit &commit);
std::optional<std::string> lookupActiveV29Observation(
    const Database &db,
    const ObservationIdentity &key,
    const char *context,
    bool hasRetirementTable,
    std::string_view extension,
    std::string_view account,
    std::string_view service,
    std::string_view item,
    std::string_view opaqueKey,
    std::string_view recordKind);

}
