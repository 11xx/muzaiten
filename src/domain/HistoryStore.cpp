#include "domain/HistoryStore.h"
#include "core/StartupTiming.h"

#include "domain/CoreGraph.h"
#include "domain/GenerationLease.h"
#include "domain/HistoryCountSchema.h"
#include "domain/HistoryCountsInternal.h"
#include "domain/HistoryRecords.h"
#include "domain/HistorySchema.h"
#include "domain/PairProtocol.h"
#include "domain/PairSchema.h"
#include "domain/SqliteWalHeader.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Fs.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
namespace fs = std::filesystem;

bool sameChangeTime(const struct stat &before, const struct stat &after)
{
    return before.st_ctim.tv_sec == after.st_ctim.tv_sec && before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
}

struct HistoryFiles {
    std::optional<struct stat> main, journal, wal, shm, accepted;

    static HistoryFiles inspect(const fs::path &file)
    {
        return {StorePaths::privateFile(file), StorePaths::privateFile(file.native() + "-journal"),
            StorePaths::privateFile(file.native() + "-wal"), StorePaths::privateFile(file.native() + "-shm"),
            StorePaths::privateFile(file.native() + ".accepted")};
    }

    void copyWalSnapshot(const fs::path &file, const fs::path &snapshot) const
    {
        if (accepted && accepted->st_size > maxWitnessBytes)
            fail(CoreErrorCode::RecoveryRequired, "Oversized acknowledged write witness");
        const auto copy = [&](const char *suffix, const struct stat &expected) {
            return StorePaths::copyStoreFileToScratch(file.native() + suffix, expected, snapshot.native() + suffix);
        };
        const bool copied = main && wal && copy("", *main) && copy("-wal", *wal)
            && (!accepted || copy(".accepted", *accepted));
        recheck(file);
        if (!copied) fail(CoreErrorCode::Storage, "Cannot copy History files for WAL inspection");
    }

    void recheck(const fs::path &file, bool inspectedLiveWal = false) const
    {
        const auto now = inspect(file);
        const auto same = [](const auto &a, const auto &b, bool allowChown = false) {
            if (!a || !b) return a.has_value() == b.has_value();
            return StorePaths::statUnchanged(*a, *b) && (allowChown || sameChangeTime(*a, *b));
        };
        // SQLite's Unix VFS calls fchown on mapped sidecars as root. Reapplying
        // the same UID and GID advances ctime without changing their contents.
        const bool allowChown = inspectedLiveWal && ::geteuid() == 0;
        if (!same(main, now.main) || !same(journal, now.journal) || !same(wal, now.wal, allowChown)
            || !same(shm, now.shm, allowChown) || !same(accepted, now.accepted))
            fail(CoreErrorCode::Busy, "History files changed during startup inspection");
    }
};

unsigned inspectWalHeader(const fs::path &file, const struct stat &expected)
{
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) fail(CoreErrorCode::Storage, "Cannot open History WAL header");
    struct FdGuard {
        int fd;
        ~FdGuard() { if (fd >= 0) ::close(fd); }
    } closeFd{fd};
    struct stat opened{};
    if (::fstat(fd, &opened) != 0 || !StorePaths::statUnchanged(expected, opened) || !sameChangeTime(expected, opened))
        fail(CoreErrorCode::Busy, "History WAL changed during startup inspection");

    std::array<std::uint8_t, SqliteWalHeader::size> header;
    ssize_t count;
    do {
        count = ::pread(fd, header.data(), header.size(), 0);
    } while (count < 0 && errno == EINTR);
    if (count != static_cast<ssize_t>(SqliteWalHeader::size)) fail(CoreErrorCode::Storage, "Cannot read complete History WAL header");

    const auto parsed = SqliteWalHeader::parse(header);
    if (!parsed) fail(CoreErrorCode::RecoveryRequired, "Invalid History WAL header");
    return parsed->pageSize;
}

HistoryInstallation readHistoryInstallation(const Database &sql)
{
    Query row(sql, R"(SELECT local_generation,listener_id,writer_origin,core_writer_origin,frontier
        FROM history_meta WHERE singleton=1)");
    if (!row.next() || row.integer(4) < 0)
        fail(CoreErrorCode::UnknownSchema, "Incomplete History installation");
    return {std::string(row.text(0)), std::string(row.text(1)), std::string(row.text(2)),
        std::string(row.text(3)), static_cast<std::uint64_t>(row.integer(4))};
}

void verifyPair(const HistoryInstallation &meta, const CoreInstallation &partner)
{
    if (meta.localGeneration != partner.localGeneration || meta.listener != partner.listener
        || meta.coreWriterOrigin != partner.writerOrigin || meta.writerOrigin == meta.coreWriterOrigin)
        fail(CoreErrorCode::UnknownSchema, "Core and History installation identities differ");
    try {
        const auto origin = TypeId::parse(meta.writerOrigin);
        if (origin.prefix == "origin" && origin.uuid[6] >> 4 == 7 && origin.uuid[8] >> 6 == 2
            && origin.format() == meta.writerOrigin)
            return;
    } catch (const CodecError &) {
    }
    fail(CoreErrorCode::UnknownSchema, "Invalid History writer identity");
}

const std::vector<std::string_view> &expectedHistorySchemaDefinitions(RowId version)
{
    static std::mutex cacheMutex;
    static std::map<RowId, std::vector<std::string_view>> cache;
    std::scoped_lock lock(cacheMutex);
    if (const auto it = cache.find(version); it != cache.end()) return it->second;
    std::vector<std::string_view> definitions(std::begin(historySchema), std::end(historySchema));
    const auto appendRange = [&](const auto &range) {
        definitions.insert(definitions.end(), std::begin(range), std::end(range));
    };
    if (version >= pairedHistorySchemaVersion) appendRange(historyPairSchema);
    if (version >= componentHistorySchemaVersion) appendRange(historyCountSchema);
    if (version >= componentHistorySchemaVersion && version < historySchemaVersion)
        definitions.push_back(historyCountSubjectV3);
    if (version == componentHistorySchemaVersion) {
        definitions.push_back(historyCountComponentV3);
        definitions.push_back(historyCountScopeV3);
    }
    if (version >= singletonHistorySchemaVersion) appendRange(historySingletonCountSchema);
    if (version >= runtimeHistorySchemaVersion) appendRange(historyRuntimeSchema);
    if (version >= timelineHistorySchemaVersion) appendRange(historyTimelineSchema);
    if (version >= selectionHistorySchemaVersion) appendRange(historySelectionIndexes);
    if (version >= recoveryOccurrenceHistorySchemaVersion) definitions.push_back(recoveryOccurrenceSchema);
    if (version >= historySchemaVersion) definitions.push_back(historyCountEditOriginSchema);
    std::sort(definitions.begin(), definitions.end());
    definitions.erase(std::unique(definitions.begin(), definitions.end()), definitions.end());
    return cache.emplace(version, std::move(definitions)).first->second;
}

unsigned verifySchema(const Database &sql, const std::optional<struct stat> &fileInfo = std::nullopt,
    std::string_view generation = {}, bool allowCache = false)
{
    if (pragma(sql, "PRAGMA application_id") != historyApplicationId)
        fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
    const auto version = pragma(sql, "PRAGMA user_version");
    if (version < initialHistorySchemaVersion || version > historySchemaVersion)
        fail(CoreErrorCode::UnknownSchema, "Unsupported History schema");
    std::optional<VerifiedSchemaKey> cacheKey;
    if (fileInfo && !generation.empty()) {
        cacheKey = VerifiedSchemaKey{
            fileInfo->st_dev,
            fileInfo->st_ino,
            historyApplicationId,
            version,
            pragma(sql, "PRAGMA schema_version"),
            std::string(generation),
        };
    }
    if (allowCache && cacheKey && isSchemaVerifiedCached(*cacheKey))
        return static_cast<unsigned>(version);
    const auto &expected = expectedHistorySchemaDefinitions(version);
    std::vector<std::uint8_t> seen(expected.size(), 0);
    std::size_t remaining = expected.size();
    Query objects(sql, R"(SELECT sql FROM sqlite_master WHERE sql IS NOT NULL
        AND NOT (type='table' AND name GLOB 'sqlite_stat[1-4]'))");
    while (objects.next()) {
        const auto text = objects.text(0);
        const auto it = std::lower_bound(expected.begin(), expected.end(), text);
        if (it == expected.end() || *it != text)
            fail(CoreErrorCode::UnknownSchema, "Unexpected History schema object");
        const auto index = static_cast<std::size_t>(it - expected.begin());
        if (seen[index])
            fail(CoreErrorCode::UnknownSchema, "Unexpected History schema object");
        seen[index] = 1;
        --remaining;
    }
    if (remaining != 0) fail(CoreErrorCode::UnknownSchema, "Incomplete History schema");
    if (cacheKey) markSchemaVerified(std::move(*cacheKey));
    return static_cast<unsigned>(version);
}

void installPairSchema(const Database &sql)
{
    for (const auto *definition : historyPairSchema) sql.exec(definition);
    Query records(sql, "SELECT kind,body FROM history_record");
    while (records.next())
        indexHistoryProvenance(sql, recordKind(records.text(0)),
            decodeRecord(records.bytes(1), historyRecordDecodeBudget));
    sql.exec(("PRAGMA user_version=" + std::to_string(pairedHistorySchemaVersion)).c_str());
}

void installCountSchema(const Database &sql)
{
    for (const auto *definition : historySingletonCountSchema) sql.exec(definition);
    for (const auto *definition : historyCountSchema) sql.exec(definition);
    sql.exec(R"(INSERT INTO history_count_base
        SELECT history_rid,COALESCE(recording_id,''),count(*) FROM history_listen GROUP BY 1,2)");
    sql.exec("INSERT INTO history_count_lineage SELECT history_rid,sum(entries) FROM history_count_base GROUP BY 1");
    Query annotations(sql, R"(SELECT r.rid,r.body FROM history_assertion_key k
        JOIN history_revision v USING(k) JOIN history_record r USING(rid) WHERE k.kind='annotation')");
    while (annotations.next()) {
        const auto body = decodeRecord(annotations.bytes(1), historyRecordDecodeBudget);
        const auto edit = textMember(body, "edit");
        if (!edit.empty()) write(sql, "INSERT INTO history_count_edit VALUES(?1,?2)", edit, annotations.integer(0));
    }
    sql.exec("INSERT INTO history_count_cut VALUES(1,0,0,1)");
    sql.exec(("PRAGMA user_version=" + std::to_string(singletonHistorySchemaVersion)).c_str());
}

void upgradeCountSchema(const Database &sql)
{
    sql.exec("DELETE FROM history_count_target");
    sql.exec("DELETE FROM history_count_member");
    sql.exec("DROP TABLE history_count_component");
    for (const auto *definition : historySingletonCountSchema) sql.exec(definition);
    sql.exec("UPDATE history_count_cut SET dirty=1 WHERE singleton=1");
    sql.exec(("PRAGMA user_version=" + std::to_string(singletonHistorySchemaVersion)).c_str());
}

void installRuntimeSchema(const Database &sql)
{
    for (const auto *definition : historyRuntimeSchema) sql.exec(definition);
    sql.exec(("PRAGMA user_version=" + std::to_string(runtimeHistorySchemaVersion)).c_str());
}

void installTimelineIndex(const Database &sql)
{
    for (const auto *definition : historyTimelineSchema) sql.exec(definition);
    sql.exec(R"(INSERT INTO history_timeline SELECT l.rid,l.utc_order,l.public_id,1
        FROM ops_command n JOIN history_listen l ON l.public_id=n.listen_id WHERE n.kind='native-listen')");
    sql.exec(("PRAGMA user_version=" + std::to_string(timelineHistorySchemaVersion)).c_str());
}

void installSelectionIndexes(const Database &sql)
{
    for (const auto *definition : historySelectionIndexes) sql.exec(definition);
    sql.exec(("PRAGMA user_version=" + std::to_string(selectionHistorySchemaVersion)).c_str());
}

void installRecoveryOccurrence(const Database &sql)
{
    sql.exec(recoveryOccurrenceSchema);
    sql.exec(("PRAGMA user_version=" + std::to_string(recoveryOccurrenceHistorySchemaVersion)).c_str());
}

void upgradeCountEditOrigin(const Database &sql)
{
    sql.exec("DROP INDEX IF EXISTS history_count_subject");
    sql.exec(historyCountEditOriginSchema);
    Query edits(sql, "SELECT e.edit,r.body FROM history_count_edit e JOIN history_record r USING(rid)");
    while (edits.next()) {
        const auto body = decodeRecord(edits.bytes(1), historyRecordDecodeBudget);
        if (const auto origin = textMember(body, "origin"); !origin.empty())
            write(sql, "INSERT OR IGNORE INTO history_count_edit_origin VALUES(?1,?2)", origin, edits.text(0));
    }
    sql.exec(R"(INSERT OR IGNORE INTO history_count_dirty
        SELECT k.second FROM history_count_edit e JOIN history_revision v USING(rid)
        JOIN history_assertion_key k USING(k) WHERE k.kind='annotation' AND k.third='excluded/1')");
    if (sqlite3_changes(sql.get()) > 0)
        sql.exec("UPDATE history_count_cut SET dirty=1 WHERE singleton=1");
    sql.exec(("PRAGMA user_version=" + std::to_string(historySchemaVersion)).c_str());
}

void initialize(const Database &sql, const CoreInstallation &partner)
{
    Transaction tx(sql);
    for (const auto *definition : historySchema) sql.exec(definition);
    installPairSchema(sql);
    installCountSchema(sql);
    installRuntimeSchema(sql);
    installTimelineIndex(sql);
    installSelectionIndexes(sql);
    installRecoveryOccurrence(sql);
    upgradeCountEditOrigin(sql);
    write(sql, "INSERT INTO history_meta VALUES(1,?1,?2,?3,?4,0,NULL)",
        partner.localGeneration, partner.listener, TypeId::mint("origin").format(), partner.writerOrigin);
    sql.exec(("PRAGMA application_id=" + std::to_string(historyApplicationId)).c_str());
    tx.commit();
}

void checkHeld(const CoreStore &core, std::string_view id, std::string_view kind)
{
    checkIdentity(id, kind);
    const auto holding = checkedResult(core.find(id));
    if (!holding || holding->kind != kind) fail(CoreErrorCode::Unheld, "Native listen needs a held Core witness");
}

Value boundedMap(ByteView raw)
{
    if (raw.size() > CatalogueBatch::maxRecordBytes)
        fail(CoreErrorCode::ResourceRefused, "Native listen member exceeds the byte limit");
    auto value = decodeRecord(raw, CatalogueBatch::maxBytes);
    if (!get<Value::Map>(&value)) fail(CoreErrorCode::Rejected, "Expected a native listen map");
    return value;
}

Value nativeBody(const NativeListen &command)
{
    checkIdentity(command.id, "listen");
    auto body = object();
    if (!command.recording.empty()) {
        checkIdentity(command.recording, "recording");
        setMember(body, "recording", stringValue(command.recording));
    }
    setMember(body, "at", boundedMap(command.at));
    if (!command.source.empty()) setMember(body, "source", boundedMap(command.source));
    if (!command.display.empty()) setMember(body, "display", boundedMap(command.display));
    if (!command.occurrence.empty()) setMember(body, "occurrence", stringValue(command.occurrence));
    return body;
}

std::optional<NativeListenOutcome> previousListen(const Database &sql, std::string_view id, ByteView body)
{
    Query row(sql, "SELECT kind,body,listen_id,history_id,accepted_frontier FROM ops_command WHERE client_id=?1", id);
    if (!row.next()) return std::nullopt;
    if (row.text(0) != "native-listen" || !std::ranges::equal(row.bytes(1), body))
        fail(CoreErrorCode::Rejected, "LISTEN-ID-REUSED");
    return NativeListenOutcome{std::string(row.text(2)), std::string(row.text(3)),
        static_cast<std::uint64_t>(row.integer(4)), true};
}

constexpr std::string_view associationKind = "native-listen-association";
constexpr std::string_view associationPrefix = "native-listen-association/";

Value associationBody(const NativeListenAssociation &scope)
{
    if (scope.extension.empty() || scope.session.empty())
        fail(CoreErrorCode::Rejected, "Missing private native listen association scope");
    auto body = object();
    const auto put = [&](std::string_view key, const std::string &value) {
        if (value.size() > 256) fail(CoreErrorCode::ResourceRefused, "Native listen association exceeds its limit");
        setMember(body, key, stringValue(value));
    };
    put("extension", scope.extension);
    put("session", scope.session);
    put("recording", scope.recording);
    put("occurrence", scope.occurrence);
    put("connection", scope.connection);
    return body;
}

std::string nativeHistory(const Database &sql, const HistoryInstallation &meta)
{
    Query row(sql, "SELECT native_history FROM history_meta WHERE singleton=1");
    if (!row.next()) fail(CoreErrorCode::Storage, "Missing History metadata");
    if (!row.null(0)) return std::string(row.text(0));
    auto body = object();
    const auto id = TypeId::mint("history").format();
    setMember(body, "id", stringValue(id));
    setMember(body, "kind", stringValue("native"));
    setMember(body, "listener", stringValue(meta.listener));
    recordNativeHistory(sql, RecordKind::History, body);
    write(sql, "UPDATE history_meta SET native_history=?1 WHERE singleton=1", id);
    return id;
}

std::mutex resumableMutex;
std::map<fs::path, std::weak_ptr<GenerationLease>> resumableWriters;

// SQLite keeps one shared memory handle per file and process. The connection
// that opens it first decides whether every later one can write the WAL.
bool writerMayResume(const fs::path &file)
{
    const std::scoped_lock lock(resumableMutex);
    const auto found = resumableWriters.find(file);
    if (found == resumableWriters.end()) return false;
    if (!found->second.expired()) return true;
    resumableWriters.erase(found);
    return false;
}

}

struct HistoryStore::Connection {
    Connection(const HistoryPath &selected, std::shared_ptr<GenerationLease> owner)
        : path(selected), lease(std::move(owner)),
          snapshot(lease ? nullptr : std::make_unique<LocalSnapshot>(path.core)),
          sql(path.file, bool(lease), !lease && !writerMayResume(path.file),
              lease ? CacheProfile::WritableNoMmap : CacheProfile::TransientReader),
          thread(std::this_thread::get_id()), writable(bool(lease)) {}
    HistoryPath path;
    std::shared_ptr<GenerationLease> lease;
    std::unique_ptr<LocalSnapshot> snapshot;
    Database sql;
    std::thread::id thread;
    bool writable;
    mutable std::optional<WriteWitness> nativeWitnessPending;
};

HistoryStore::HistoryStore(std::unique_ptr<Connection> connection) : db(std::move(connection)) {}
HistoryStore::~HistoryStore() = default;
HistoryStore::HistoryStore(HistoryStore &&) noexcept = default;
HistoryStore &HistoryStore::operator=(HistoryStore &&) noexcept = default;

void HistoryStore::keepWriterResumable(const HistoryPath &path, const std::shared_ptr<GenerationLease> &lease)
{
    const std::scoped_lock lock(resumableMutex);
    resumableWriters.insert_or_assign(path.file, lease);
}

void HistoryStore::shrinkMemory() const
{
    if (db) db->sql.shrinkMemory();
}

const HistoryStore::Connection &HistoryStore::connection(bool writable) const
{
    if (!db || (writable && !db->writable)) fail(CoreErrorCode::Unopened, "History connection is unopened");
    if (db->thread != std::this_thread::get_id())
        fail(CoreErrorCode::Rejected, "History connection belongs to another thread");
    return *db;
}

CoreResult<HistoryStore> HistoryStore::open(const HistoryPath &path)
{
    return open(path, HistoryOpen::ReadSnapshot, {}, nullptr);
}

CoreResult<HistoryStore> HistoryStore::open(const HistoryPath &path, HistoryOpen mode,
    std::shared_ptr<GenerationLease> lease, const CoreInstallation *partner)
{
    return storeResult([&] {
        const bool fresh = mode == HistoryOpen::InitializePair;
        const bool owner = mode != HistoryOpen::ReadSnapshot;
        const bool resumed = mode == HistoryOpen::ResumeWriter;
        if (owner != bool(lease) || (owner && (!lease->covers(path.core) || !partner)))
            fail(CoreErrorCode::WrongOwner, "History write requires the selected generation lease");
        checkedResult(path.recheck());
        if (owner && !path.core.isStaging())
            checkedResult(HistoryPath::checkNotUnpublishedRestoreStage(path.core.profile, path.core.generation));
        // The lease has excluded other writers since the first inspection. A
        // resumed writer repeats the schema and witness checks on its own
        // connection, because local snapshots can map the WAL index meanwhile.
        const auto files = owner && !fresh && !resumed ? std::optional(HistoryFiles::inspect(path.file)) : std::nullopt;
        unsigned headerVersion = 0;
        if (!fresh) {
            const auto header = readDiskHeader(path.file);
            if (!header || header->empty) fail(CoreErrorCode::Unopened, "History is incomplete");
            if (header->application != historyApplicationId)
                fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
            if (header->version < initialHistorySchemaVersion || header->version > historySchemaVersion)
                fail(CoreErrorCode::UnknownSchema, "Unsupported History schema");
            headerVersion = header->version;
            if (!owner && privateFileExists(path.file.native() + "-journal"))
                fail(CoreErrorCode::Busy, "History requires journal recovery by its owner");
        }

        const auto statInfo = files ? files->main : fresh ? std::nullopt : StorePaths::privateFile(path.file);
        const auto pair = partner ? *partner : checkedResult(
            checkedResult(CoreStore::open(path.core)).installation());
        if (owner) StartupTiming::mark("history_header_checked");
        const auto verify = [&](const Database &sql, bool preflight, bool inspectWitness = false) {
            sql.exec("BEGIN");
            const auto version = verifySchema(sql, statInfo, path.core.generationId().text(), !owner);
            if (owner) StartupTiming::mark(preflight ? "history_preflight_schema_checked" : "history_writer_schema_checked");
            if (version < headerVersion)
                fail(CoreErrorCode::UnknownSchema, "History WAL predates its checkpointed schema");
            const auto installation = readHistoryInstallation(sql);
            if (owner && (version < historySchemaVersion || inspectWitness)) {
                if (version >= pairedHistorySchemaVersion) {
                    checkWitness(sql, installation.writerOrigin);
                    StartupTiming::mark("history_witness_checked");
                } else if (privateFileExists(path.file.native() + ".accepted"))
                    fail(CoreErrorCode::RecoveryRequired, "History schema predates its acknowledged write witness");
            }
            verifyPair(installation, pair);
            return version;
        };
        if (files) {
            auto inspected = storeResult([&] {
                const auto bytes = files->wal ? files->wal->st_size : 0;
                if (files->journal) {
                    if (bytes > 0)
                        fail(CoreErrorCode::RecoveryRequired, "History has both a rollback journal and a nonempty WAL");
                    files->recheck(path.file);
                    return;
                }
                const auto walHeaderSize = static_cast<off_t>(SqliteWalHeader::size);
                if (bytes > 0 && bytes < walHeaderSize)
                    fail(CoreErrorCode::RecoveryRequired, "Incomplete History WAL header");
                const auto pageSize = bytes == walHeaderSize
                    ? inspectWalHeader(path.file.native() + "-wal", *files->wal) : 0;
                checkedResult(path.recheck());
                files->recheck(path.file);
                if (bytes > walHeaderSize && !files->shm) {
                    // SQLite builds the missing index beside the private copy during its first read.
                    const auto cache = AppPaths::cacheDir(path.core.profile, true);
                    const auto scratch = native::ScopedTempDir::create(
                        StorePaths::absolute(cache), "history-inspection-");
                    if (!scratch || !scratch->isValid())
                        fail(CoreErrorCode::Storage, "Cannot create private History inspection directory");
                    const auto snapshot = scratch->path() / "history.sqlite";
                    files->copyWalSnapshot(path.file, snapshot);
                    StartupTiming::mark("history_wal_snapshot_copied");
                    const Database inspection(snapshot, DatabaseAccess::ReadOnly);
                    verify(inspection, true, true);
                } else if (pageSize || files->shm) {
                    const Database inspection(path.file, pageSize ? DatabaseAccess::Immutable : DatabaseAccess::ReadOnlyWal);
                    if (pageSize && pragma(inspection, "PRAGMA page_size") != pageSize)
                        fail(CoreErrorCode::RecoveryRequired, "History WAL page size differs from the database");
                    verify(inspection, true, pageSize != 0);
                }
                // The read connection closes before the writer establishes its WAL mapping.
                checkedResult(path.recheck());
                files->recheck(path.file, !pageSize && files->shm.has_value());
            });
            if (!inspected) {
                inspected.error().operation = StoreOperation::InspectHistory;
                throw Failure{std::move(inspected.error())};
            }
        }
        if (owner) StartupTiming::mark("history_preflight_done");
        if (fresh) seedDatabase(path.file, true);
        auto opened = std::make_unique<Connection>(path, std::move(lease));
        const auto &sql = opened->sql;
        if (owner) StartupTiming::mark("history_connection_open");
        if (fresh) {
            initialize(sql, pair);
            if (const auto freshStat = StorePaths::privateFile(path.file)) {
                markSchemaVerified({freshStat->st_dev, freshStat->st_ino, historyApplicationId,
                    historySchemaVersion, pragma(sql, "PRAGMA schema_version"),
                    path.core.generationId().text()});
            }
        } else {
            const auto version = verify(sql, false, resumed);
            if (owner) {
                sql.exec("COMMIT");
                if (version < historySchemaVersion) {
                    sql.exec("PRAGMA synchronous=FULL");
                    Transaction migration(sql);
                    if (version < pairedHistorySchemaVersion) installPairSchema(sql);
                    if (version < componentHistorySchemaVersion) installCountSchema(sql);
                    else if (version < singletonHistorySchemaVersion) upgradeCountSchema(sql);
                    if (version < runtimeHistorySchemaVersion) installRuntimeSchema(sql);
                    if (version < timelineHistorySchemaVersion) installTimelineIndex(sql);
                    if (version < selectionHistorySchemaVersion) installSelectionIndexes(sql);
                    if (version < recoveryOccurrenceHistorySchemaVersion) installRecoveryOccurrence(sql);
                    if (version < historySchemaVersion) upgradeCountEditOrigin(sql);
                    migration.commit();
                    if (statInfo) {
                        markSchemaVerified({statInfo->st_dev, statInfo->st_ino, historyApplicationId,
                            historySchemaVersion, pragma(sql, "PRAGMA schema_version"),
                            path.core.generationId().text()});
                    }
                }
            }
        }
        if (owner) {
            sql.configureWal(true);
            StartupTiming::mark("history_wal_configured");
        }
        return HistoryStore(std::move(opened));
    });
}

void HistoryStore::refreshCounts(std::uint64_t sequence, const std::function<bool()> &cancelled)
{
    const auto &opened = connection(true);
    refreshHistoryCounts(opened.sql, sequence, cancelled, [&] {
        // The paired writer fence primes Core's WAL before the History
        // projection opens a peer snapshot, including during startup.
        return checkedResult(CoreStore::open(opened.path.core, CoreOpen::PeerSnapshot, opened.lease));
    });
}

CoreResult<std::optional<std::string>> HistoryStore::listenOccurrence(std::string_view listen) const
{
    return storeResult([&]() -> std::optional<std::string> {
        checkIdentity(listen, "listen");
        const auto &sql = connection().sql;
        const auto held = findHistory(sql, listen);
        if (!held) return std::nullopt;
        const auto body = decodeRecord(held->body);
        const auto occurrence = textMember(body, "occurrence");
        if (!occurrence.empty()) return std::string(occurrence);
        if (pragma(sql, "PRAGMA user_version") < recoveryOccurrenceHistorySchemaVersion) return std::nullopt;
        Query retained(sql, "SELECT occurrence FROM history_recovery_occurrence WHERE listen=?1", listen);
        return retained.next() ? std::optional(std::string(retained.text(0))) : std::nullopt;
    });
}

CoreResult<HistoryInstallation> HistoryStore::installation() const
{
    return storeResult([&] { return readHistoryInstallation(connection().sql); });
}

CoreResult<std::optional<Holding>> HistoryStore::find(std::string_view id) const
{
    return storeResult([&] { return findHistory(connection().sql, id); });
}

CoreResult<bool> HistoryStore::hasNativeListenReceipt(std::string_view id) const
{
    return storeResult([&] {
        Query row(connection().sql, "SELECT 1 FROM ops_command WHERE client_id=?1 AND listen_id=?1 AND kind='native-listen'", id);
        return row.next();
    });
}

CoreResult<std::optional<PendingNativeListenAssociation>> HistoryStore::nextNativeListenAssociation(std::uint64_t through) const
{
    return storeResult([&]() -> std::optional<PendingNativeListenAssociation> {
        const auto &sql = connection().sql;
        if (pragma(sql, "PRAGMA user_version") < runtimeHistorySchemaVersion) return std::nullopt;
        Query row(sql, R"(SELECT c.listen_id,a.body FROM history_runtime a
            LEFT JOIN ops_command c ON substr(a.event_id,1,length(?1))=?1
                AND c.client_id=substr(a.event_id,length(?1)+1)
                AND c.client_id=c.listen_id AND c.kind='native-listen'
            WHERE a.kind=?2 AND (c.accepted_frontier<=?3 OR c.client_id IS NULL)
            ORDER BY a.sequence DESC LIMIT 1)", associationPrefix, associationKind, static_cast<RowId>(through));
        if (!row.next()) return std::nullopt;
        if (row.null(0)) fail(CoreErrorCode::Storage, "Private native listen association has no listen receipt");
        const auto body = decodeRecord(row.bytes(1), CatalogueBatch::maxRecordBytes);
        const auto read = [&](std::string_view key) { return std::string(textMember(body, key)); };
        NativeListenAssociation scope{read("extension"), read("session"), read("recording"), read("occurrence"), read("connection")};
        associationBody(scope);
        return PendingNativeListenAssociation{std::string(row.text(0)), std::move(scope)};
    });
}

CoreResult<ListenPage> HistoryStore::listens(std::string_view history, unsigned limit,
    const std::optional<ListenCursor> &after) const
{
    return storeResult([&] { return readListens(connection().sql, history, limit, after); });
}

CoreResult<std::vector<Holding>> HistoryStore::evidenceFor(std::string_view subject, std::string_view kind,
    unsigned limit) const
{
    return storeResult([&] { return readHistoryEvidence(connection().sql, subject, kind, limit); });
}

CoreResult<LinkHeads> HistoryStore::linkHeads(const LinkKey &key) const
{
    return storeResult([&] {
        const auto &opened = connection();
        std::optional<Transaction> snapshot;
        if (opened.writable) snapshot.emplace(opened.sql, false);
        return readHistoryHeads(opened.sql, key);
    });
}

CoreResult<AssertionHeads> HistoryStore::annotationHeads(const AnnotationKey &key) const
{
    return storeResult([&] {
        const auto &opened = connection();
        std::optional<Transaction> snapshot;
        if (opened.writable) snapshot.emplace(opened.sql, false);
        return readHistoryHeads(opened.sql, key);
    });
}

CoreResult<std::vector<std::string>> HistoryStore::citations(std::string_view revision, unsigned limit) const
{
    return storeResult([&] { return readHistoryCitations(connection().sql, revision, limit); });
}

CoreResult<HistoryCommit> HistoryStore::accept(const HistoryBatch &batch, const std::function<bool()> &cancelled)
{
    return storeResult([&] { return acceptHistory(connection(true).sql, batch, cancelled); });
}

CoreResult<NativeListenOutcome> HistoryStore::append(const NativeListen &command, const std::function<bool()> &cancelled,
    std::optional<std::uint64_t> expectedFrontier, bool witnessed, bool *retryCoreWitness)
{
    return storeResult([&] {
        const auto &owner = connection(true);
        auto body = nativeBody(command);
        auto actBody = nativeBody(command);
        if (!command.snapshot.empty())
            setMember(actBody, "snapshot", stringValue(command.snapshot));
        if (command.association)
            setMember(actBody, "private-association", associationBody(*command.association));
        const auto act = encodeRecord(actBody);
        checkCancelled(cancelled);
        // An exact retry usually needs only this point read in History.
        if (auto previous = previousListen(owner.sql, command.id, act)) {
            if (witnessed && owner.nativeWitnessPending) PairProtocol::publish(*this);
            return *previous;
        }

        Transaction tx(owner.sql);
        const auto meta = readHistoryInstallation(owner.sql);
        if (expectedFrontier && *expectedFrontier != meta.frontier)
            fail(CoreErrorCode::StaleRevision, "History frontier does not match the command");
        if (findHistory(owner.sql, command.id)) fail(CoreErrorCode::Rejected, "LISTEN-ID-REUSED");

        const auto core = checkedResult(CoreStore::open(owner.path.core));
        verifyPair(meta, checkedResult(core.installation()));
        const auto pin = witnessed ? PairProtocol::currentCoreWitness(core) : std::nullopt;
        if (witnessed && !pin) {
            if (retryCoreWitness) *retryCoreWitness = true;
            fail(CoreErrorCode::RecoveryRequired, "Core snapshot does not match its current acknowledged write witness");
        }
        const auto history = nativeHistory(owner.sql, meta);
        setMember(body, "id", stringValue(command.id));
        setMember(body, "origin", stringValue(meta.writerOrigin));
        setMember(body, "history", stringValue(history));
        setMember(body, "witness", stringValue("native-player"));
        checkRecordShape(RecordKind::Listen, body, command.occurrence.empty() ? Carrier::Mhm : Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(RecordKind::Listen, body);
        if (!command.recording.empty()) checkHeld(core, command.recording, "recording");
        if (!command.occurrence.empty()) {
            checkIdentity(command.occurrence, "occurrence");
            if (!checkedResult(core.holdsOccurrence(command.occurrence)))
                fail(CoreErrorCode::Unheld, "Native listen needs a held Core occurrence");
        }
        for (const auto kind : {"file", "listing", "connection"}) {
            if (const auto *id = get<std::string>(member(member(body, "source"), kind)))
                checkHeld(core, *id, kind);
        }

        recordNativeHistory(owner.sql, RecordKind::Listen, body);
        if (!command.snapshot.empty()) {
            const ByteView snapshot(reinterpret_cast<const std::uint8_t *>(command.snapshot.data()), command.snapshot.size());
            write(owner.sql, "INSERT INTO history_runtime(event_id,kind,body) VALUES(?1,'native-snapshot',?2)",
                command.id, snapshot);
        }
        if (command.association) {
            const auto pending = encodeRecord(*member(actBody, "private-association"));
            write(owner.sql, "INSERT INTO history_runtime(event_id,kind,body) VALUES(?1,?2,?3)",
                std::string(associationPrefix) + std::string(command.id), associationKind, ByteView(pending));
        }
        const auto frontier = historyFrontier(owner.sql, true);
        write(owner.sql, "INSERT INTO ops_command VALUES(?1,'native-listen',?2,?1,?3,?4)", command.id,
            ByteView(act), history, static_cast<RowId>(frontier));
        NativeListenOutcome outcome{std::string(command.id), history, frontier, false};
        if (witnessed) recordStamp(owner.sql);
        checkCancelled(cancelled);
        tx.commit();
        if (witnessed) {
            owner.nativeWitnessPending = pin;
            PairProtocol::publish(*this);
        }
        return outcome;
    });
}

CoreResult<void> HistoryStore::retireNativeListenAssociation(std::string_view id, const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        checkIdentity(id, "listen");
        const auto &sql = connection(true).sql;
        Transaction tx(sql);
        write(sql, "DELETE FROM history_runtime WHERE event_id=?1 AND kind=?2",
            std::string(associationPrefix) + std::string(id), associationKind);
        if (sqlite3_changes(sql.get())) recordStamp(sql);
        checkCancelled(cancelled);
        tx.commit();
        PairProtocol::publish(*this);
    });
}

CoreResult<std::vector<Holding>> HistoryStore::lineages(std::string_view kind, unsigned limit) const
{
    return storeResult([&] {
        if (limit == 0 || limit > 1000) fail(CoreErrorCode::Rejected, "Invalid History lookup limit");
        Query rows(connection().sql, R"(SELECT i.public_id,r.body FROM history_lineage l
            JOIN history_record r USING(rid) JOIN history_identity i USING(rid)
            WHERE l.kind=?1 ORDER BY l.rid DESC LIMIT ?2)", kind, static_cast<RowId>(limit));
        std::vector<Holding> found;
        auto remaining = CatalogueBatch::maxBytes;
        while (rows.next()) {
            const auto body = rows.bytes(1);
            if (body.size() > remaining) fail(CoreErrorCode::ResourceRefused, "History page exceeds the byte limit");
            remaining -= body.size();
            found.push_back({std::string(rows.text(0)), "history", Bytes(body.begin(), body.end()), {}});
        }
        return found;
    });
}

CoreResult<std::vector<NativeHistoryRow>> HistoryStore::nativeListens(const std::vector<std::string> &ids) const
{
    return storeResult([&] {
        if (ids.empty() || ids.size() > 5000) fail(CoreErrorCode::Rejected, "Invalid History selection size");
        const auto &sql = connection().sql;
        if (pragma(sql, "PRAGMA user_version") < timelineHistorySchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Listening history requires a timeline upgrade");
        Query row(sql, R"(SELECT r.body,s.body FROM history_identity i
            CROSS JOIN history_timeline l ON l.rid=i.rid AND l.public_id=i.public_id
            CROSS JOIN history_record r ON r.rid=i.rid
            CROSS JOIN history_runtime s ON s.event_id=i.public_id AND s.kind='native-snapshot'
            WHERE i.public_id=?1 AND l.locally_recorded=1)");
        auto remaining = CatalogueBatch::maxBytes;
        std::vector<NativeHistoryRow> found;
        for (const auto &id : ids) {
            row.bindText(1, id);
            if (!row.next()) fail(CoreErrorCode::Rejected, "Select only locally recorded listens with a track snapshot");
            const auto body = row.bytes(0), snapshot = row.bytes(1);
            if (body.size() + snapshot.size() > remaining)
                fail(CoreErrorCode::ResourceRefused, "History selection exceeds the byte limit");
            remaining -= body.size() + snapshot.size();
            found.push_back({{id, "listen", Bytes(body.begin(), body.end()), {}},
                std::string(reinterpret_cast<const char *>(snapshot.data()), snapshot.size())});
            row.reset();
        }
        return found;
    });
}

CoreResult<std::vector<NativeHistoryRow>> HistoryStore::recentNativeListens(unsigned limit) const
{
    return storeResult([&] {
        if (limit == 0 || limit > 5000) fail(CoreErrorCode::Rejected, "Invalid History lookup limit");
        const auto &sql = connection().sql;
        const auto version = pragma(sql, "PRAGMA user_version");
        const auto statement = version < runtimeHistorySchemaVersion
            ? R"(SELECT l.public_id,r.body,NULL FROM history_meta m JOIN history_identity i ON i.public_id=m.native_history
                CROSS JOIN history_listen l ON l.history_rid=i.rid JOIN history_record r ON r.rid=l.rid
                ORDER BY l.utc_order DESC,l.public_id DESC LIMIT ?1)"
            : R"(SELECT l.public_id,r.body,s.body FROM history_meta m JOIN history_identity i ON i.public_id=m.native_history
                CROSS JOIN history_listen l ON l.history_rid=i.rid JOIN history_record r ON r.rid=l.rid
                LEFT JOIN history_runtime s ON s.event_id=l.public_id AND s.kind='native-snapshot'
                ORDER BY l.utc_order DESC,l.public_id DESC LIMIT ?1)";
        Query rows(sql, statement, static_cast<RowId>(limit));
        std::vector<NativeHistoryRow> found;
        auto remaining = CatalogueBatch::maxBytes;
        while (rows.next()) {
            const auto body = rows.bytes(1);
            const auto snapshot = rows.bytes(2);
            if (body.size() + snapshot.size() > remaining)
                fail(CoreErrorCode::ResourceRefused, "History page exceeds the byte limit");
            remaining -= body.size() + snapshot.size();
            found.push_back({{std::string(rows.text(0)), "listen", Bytes(body.begin(), body.end()), {}},
                std::string(reinterpret_cast<const char *>(snapshot.data()), snapshot.size())});
        }
        return found;
    });
}

CoreResult<std::vector<HistoryDisplayRow>> HistoryStore::recentListens(unsigned limit) const
{
    return storeResult([&] {
        if (limit == 0 || limit > 5000) fail(CoreErrorCode::Rejected, "Invalid History lookup limit");
        const auto &sql = connection().sql;
        if (pragma(sql, "PRAGMA user_version") < timelineHistorySchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Listening history requires a timeline upgrade");
        Query rows(sql, R"(SELECT l.public_id,r.body,s.body,l.locally_recorded
            FROM history_timeline l INDEXED BY history_timeline_recent
            CROSS JOIN history_record r ON r.rid=l.rid
            LEFT JOIN history_runtime s ON l.locally_recorded=1 AND s.event_id=l.public_id AND s.kind='native-snapshot'
            ORDER BY (l.utc_order<X'02') DESC,l.utc_order DESC,l.public_id DESC LIMIT ?1)", RowId(limit));
        std::vector<HistoryDisplayRow> found;
        auto remaining = CatalogueBatch::maxBytes;
        while (rows.next()) {
            const auto body = rows.bytes(1), snapshot = rows.bytes(2);
            if (body.size() + snapshot.size() > remaining)
                fail(CoreErrorCode::ResourceRefused, "History page exceeds the byte limit");
            remaining -= body.size() + snapshot.size();
            found.push_back({{{std::string(rows.text(0)), "listen", Bytes(body.begin(), body.end()), {}},
                std::string(reinterpret_cast<const char *>(snapshot.data()), snapshot.size())}, rows.integer(3) != 0});
        }
        return found;
    });
}

CoreResult<void> HistoryStore::visitRecentListens(std::uint64_t offset, std::uint64_t limit,
    const std::function<bool(HistoryDisplayRow &&)> &visit) const
{
    return storeResult([&] {
        const auto &sql = connection().sql;
        if (pragma(sql, "PRAGMA user_version") < timelineHistorySchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Listening history requires a timeline upgrade");
        constexpr auto maxInt64 = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
        const RowId sqlLimit = limit > 0 ? RowId(static_cast<std::int64_t>(std::min(limit, maxInt64))) : RowId(-1);
        const RowId sqlOffset = RowId(static_cast<std::int64_t>(std::min(offset, maxInt64)));
        Query rows(sql, R"(SELECT l.public_id,r.body,s.body,l.locally_recorded
            FROM history_timeline l INDEXED BY history_timeline_recent
            CROSS JOIN history_record r ON r.rid=l.rid
            LEFT JOIN history_runtime s ON l.locally_recorded=1 AND s.event_id=l.public_id AND s.kind='native-snapshot'
            ORDER BY (l.utc_order<X'02') DESC,l.utc_order DESC,l.public_id DESC LIMIT ?1 OFFSET ?2)",
            sqlLimit, sqlOffset);
        while (rows.next()) {
            const auto body = rows.bytes(1), snapshot = rows.bytes(2);
            HistoryDisplayRow row{
                {{std::string(rows.text(0)), "listen", Bytes(body.begin(), body.end()), {}},
                 std::string(reinterpret_cast<const char *>(snapshot.data()), snapshot.size())},
                rows.integer(3) != 0,
            };
            if (visit && !visit(std::move(row))) {
                break;
            }
        }
    });
}

CoreResult<void> HistoryStore::visitListenText(const std::function<void(const ListenText &)> &visit,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        const auto &sql = connection().sql;
        if (pragma(sql, "PRAGMA user_version") < timelineHistorySchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Listening history requires a timeline upgrade");
        Query rows(sql, R"(SELECT l.rid,r.body,s.body
            FROM history_timeline l INDEXED BY history_timeline_recent
            CROSS JOIN history_record r ON r.rid=l.rid
            LEFT JOIN history_runtime s ON l.locally_recorded=1 AND s.event_id=l.public_id AND s.kind='native-snapshot'
            ORDER BY (l.utc_order<X'02') DESC,l.utc_order DESC,l.public_id DESC)");
        while (rows.next()) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "History listen scan cancelled");
            const auto snapshot = rows.bytes(2);
            visit({rows.integer(0), rows.bytes(1),
                std::string_view(reinterpret_cast<const char *>(snapshot.data()), snapshot.size())});
        }
    });
}

CoreResult<void> HistoryStore::visitListensAt(std::span<const std::int64_t> rows,
    const std::function<void(HistoryDisplayRow &&)> &visit) const
{
    return storeResult([&] {
        const auto &sql = connection().sql;
        if (pragma(sql, "PRAGMA user_version") < timelineHistorySchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Listening history requires a timeline upgrade");
        Query listen(sql, R"(SELECT l.public_id,r.body,s.body,l.locally_recorded
            FROM history_timeline l
            CROSS JOIN history_record r ON r.rid=l.rid
            LEFT JOIN history_runtime s ON l.locally_recorded=1 AND s.event_id=l.public_id AND s.kind='native-snapshot'
            WHERE l.rid=?1)");
        for (const auto row : rows) {
            listen.bindInteger(1, RowId(row));
            if (!listen.next()) fail(CoreErrorCode::Unheld, "History does not hold the selected listen");
            const auto body = listen.bytes(1), snapshot = listen.bytes(2);
            visit(HistoryDisplayRow{
                {{std::string(listen.text(0)), "listen", Bytes(body.begin(), body.end()), {}},
                 std::string(reinterpret_cast<const char *>(snapshot.data()), snapshot.size())},
                listen.integer(3) != 0,
            });
            listen.reset();
        }
    });
}

CoreResult<std::uint64_t> HistoryStore::listenCount() const
{
    return storeResult([&] {
        return static_cast<std::uint64_t>(pragma(connection().sql, "SELECT count(*) FROM history_timeline"));
    });
}

CoreResult<std::uint64_t> HistoryStore::nativeListenCount() const
{
    return storeResult([&] {
        Query count(connection().sql, R"(SELECT count(*) FROM history_meta m JOIN history_identity i
            ON i.public_id=m.native_history CROSS JOIN history_listen l ON l.history_rid=i.rid)");
        if (!count.next()) fail(CoreErrorCode::Storage, "History count is unavailable");
        return static_cast<std::uint64_t>(count.integer(0));
    });
}

CoreResult<std::uint64_t> HistoryStore::importedListenCount() const
{
    return storeResult([&] {
        Query count(connection().sql, R"(SELECT count(*) FROM history_lineage h
            CROSS JOIN history_listen l ON l.history_rid=h.rid WHERE h.kind='imported')");
        if (!count.next()) fail(CoreErrorCode::Storage, "Imported History count is unavailable");
        return static_cast<std::uint64_t>(count.integer(0));
    });
}

CoreResult<bool> HistoryStore::hasListenForRecording(std::string_view recordingId) const
{
    return storeResult([&] {
        if (recordingId.empty()) return false;
        const auto &sql = connection().sql;
        Query direct(sql, "SELECT 1 FROM history_listen WHERE recording_id=?1 LIMIT 1", recordingId);
        if (direct.next()) return true;
        Query linked(sql, R"(SELECT 1 FROM history_assertion_key k
            JOIN history_head h USING(k)
            JOIN history_revision v ON v.rid=h.rid
            WHERE k.kind='link' AND k.second='listen-of' AND k.third=?1 AND v.state='accepted'
            LIMIT 1)", recordingId);
        return linked.next();
    });
}

CoreResult<void> HistoryStore::visitRadioListens(
    const std::function<void(const musicdata::Value &, std::string_view)> &visit) const
{
    return storeResult([&] {
        Query rows(connection().sql, R"(SELECT r.body,h.kind FROM history_listen l
            JOIN history_lineage h ON h.rid=l.history_rid JOIN history_record r ON r.rid=l.rid
            WHERE h.kind IN ('native','imported','bridge'))");
        while (rows.next()) visit(musicdata::decodeRecord(rows.bytes(0)), rows.text(1));
    });
}

CoreResult<void> HistoryStore::visitRadioListenSummaries(
    const std::function<void(const RadioListenSummary &)> &visit,
    const std::function<bool()> &cancelled) const
{
    return storeResult([&] {
        const auto &sql = connection().sql;
        // Read indexed history_listen columns directly (avoiding CBOR decode of
        // history_record.body on native/imported listens). Bridge listens are
        // filtered to table='listens' via a lazy scalar subquery only when needed.
        Query rows(sql, R"(SELECT h.kind, l.recording_id, l.file_id, l.utc_order,
            CASE WHEN h.kind='bridge' THEN (
                SELECT er.body FROM history_evidence e
                JOIN history_record er ON er.rid=e.rid
                WHERE e.subject_rid=l.rid AND e.kind='org.muzaiten.native-row/1'
                LIMIT 1
            ) ELSE NULL END
            FROM history_listen l
            JOIN history_lineage h ON h.rid=l.history_rid
            WHERE h.kind IN ('native','imported','bridge'))");
        while (rows.next()) {
            if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "History listen scan cancelled");
            const std::string_view lineage = rows.text(0);
            if (lineage == "bridge") {
                if (rows.null(4)) continue;
                const auto native = musicdata::decodeRecord(rows.bytes(4));
                const auto *value = musicdata::member(native, "value");
                if (!value || musicdata::textMember(*value, "table") != "listens") continue;
            }
            std::int64_t atSecs = 0;
            const auto order = rows.bytes(3);
            if (order.size() == 9 && order[0] == 1) {
                std::uint64_t ms = 0;
                for (std::size_t i = 1; i < 9; ++i) ms = (ms << 8) | order[i];
                if (std::in_range<std::int64_t>(ms)) {
                    const auto signedMs = static_cast<std::int64_t>(ms);
                    atSecs = signedMs / 1000 + (signedMs % 1000 != 0 ? 1 : 0);
                }
            }
            RadioListenSummary summary;
            summary.lineage = lineage;
            if (!rows.null(1)) summary.recordingId = rows.text(1);
            if (!rows.null(2)) summary.fileId = rows.text(2);
            summary.atSecs = atSecs;
            visit(summary);
        }
    });
}

CoreResult<void> HistoryStore::visitRadioEvidence(std::string_view kind,
    const std::function<void(const musicdata::Value &)> &visit) const
{
    return storeResult([&] {
        Query rows(connection().sql, R"(SELECT r.body FROM history_evidence e
            JOIN history_record r ON r.rid=e.rid WHERE e.kind=?1)", kind);
        while (rows.next()) visit(musicdata::decodeRecord(rows.bytes(0)));
    });
}

CoreResult<void> HistoryStore::visitRuntimeRecords(std::string_view kind,
    const std::function<void(std::string_view)> &visit) const
{
    return storeResult([&] {
        const auto &sql = connection().sql;
        if (pragma(sql, "PRAGMA user_version") < runtimeHistorySchemaVersion) return;
        Query rows(sql, "SELECT body FROM history_runtime WHERE kind=?1 ORDER BY sequence", kind);
        while (rows.next()) {
            const auto body = rows.bytes(0);
            visit(std::string_view(reinterpret_cast<const char *>(body.data()), body.size()));
        }
    });
}

CoreResult<std::vector<HistoryRuntimeRecord>> HistoryStore::recentRuntimeRecords(std::string_view kind, unsigned limit) const
{
    return storeResult([&] {
        if (limit == 0 || limit > 1000) fail(CoreErrorCode::Rejected, "Invalid History lookup limit");
        const auto &sql = connection().sql;
        std::vector<HistoryRuntimeRecord> found;
        if (pragma(sql, "PRAGMA user_version") < runtimeHistorySchemaVersion) return found;
        Query rows(sql, "SELECT event_id,body FROM history_runtime WHERE kind=?1 ORDER BY sequence DESC LIMIT ?2",
            kind, static_cast<RowId>(limit));
        auto remaining = CatalogueBatch::maxBytes;
        while (rows.next()) {
            const auto body = rows.bytes(1);
            if (body.size() > remaining) fail(CoreErrorCode::ResourceRefused, "History page exceeds the byte limit");
            remaining -= body.size();
            found.push_back({std::string(rows.text(0)), std::string(kind),
                std::string(reinterpret_cast<const char *>(body.data()), body.size())});
        }
        return found;
    });
}

CoreResult<void> HistoryStore::appendRuntime(std::span<const RuntimeWrite> events)
{
    return storeResult([&] {
        const auto &sql = connection(true).sql;
        const auto written = [&] {
            Transaction tx(sql);
            std::vector<const RuntimeWrite *> inserted;
            for (const auto &entry : events) {
                const auto &[event, cancelled, result] = entry;
                result = {};
                const auto refuse = [&](CoreErrorCode code, const char *detail) {
                    result = std::unexpected(CoreError{code, detail});
                };
                if (event.id.empty() || !oneOf(event.kind, "play-event/1|org.muzaiten.queue-removal/1|org.muzaiten.radio-pick/1|org.muzaiten.forget-behavior/1")) {
                    refuse(CoreErrorCode::Rejected, "Invalid History event");
                    continue;
                }
                if (cancelled && cancelled()) {
                    refuse(CoreErrorCode::Cancelled, "History write cancelled");
                    continue;
                }
                const ByteView body(reinterpret_cast<const std::uint8_t *>(event.body.data()), event.body.size());
                Query previous(sql, "SELECT kind,body FROM history_runtime WHERE event_id=?1", event.id);
                if (previous.next()) {
                    if (previous.text(0) != event.kind || !std::ranges::equal(previous.bytes(1), body))
                        refuse(CoreErrorCode::Rejected, "History event ID reused");
                    continue;
                }
                write(sql, "INSERT INTO history_runtime(event_id,kind,body) VALUES(?1,?2,?3)", event.id, event.kind, body);
                historyFrontier(sql, true);
                inserted.push_back(&entry);
            }
            if (inserted.empty()) return true;
            if (std::ranges::any_of(inserted, [](const auto *entry) { return entry->cancelled && entry->cancelled(); })) return false;
            recordStamp(sql);
            tx.commit();
            return true;
        };
        // An event cancelled before the commit leaves no trace, so the others
        // are written again without it.
        while (!written()) {}
        PairProtocol::publish(*this);
    });
}

CoreResult<HistoryCommit> HistoryStore::appendObservations(std::span<const HistoryRecord> records,
    const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        const auto &sql = connection(true).sql;
        Transaction tx(sql);
        std::set<std::string> observations;
        const auto core = checkedResult(CoreStore::open(connection().path.core));
        const auto meta = readHistoryInstallation(sql);
        for (const auto &record : records) {
            checkCancelled(cancelled);
            const auto body = decodeRecord(record.body, CatalogueBatch::maxBytes);
            if (record.kind == RecordKind::History && textMember(body, "kind") == "imported"
                && textMember(body, "listener") == meta.listener) continue;
            const auto evidence = textMember(body, "kind");
            if (record.kind == RecordKind::Evidence && evidence == "provider-row/1") continue;
            if (record.kind != RecordKind::Listen && (record.kind != RecordKind::Evidence || evidence != "aggregate-count/1"))
                fail(CoreErrorCode::WrongOwner, "Expected a History import observation");
            if (record.kind == RecordKind::Listen && (textMember(body, "witness") != "provider-row"
                || textMember(body, "origin") != meta.writerOrigin))
                fail(CoreErrorCode::WrongOwner, "Expected an imported provider listen");
            const auto *fields = record.kind == RecordKind::Listen ? &body : member(body, "value");
            if (const auto *recording = get<std::string>(member(fields, "recording")))
                checkHeld(core, *recording, "recording");
            const auto id = textMember(body, "id");
            if (!findHistory(sql, id)) observations.emplace(id);
        }
        auto result = admitHistory(sql, {Carrier::Mhm, records}, cancelled);
        result.insertedObservations = static_cast<unsigned>(observations.size());
        if (result.changed) recordStamp(sql);
        checkCancelled(cancelled);
        tx.commit();
        PairProtocol::publish(*this);
        return result;
    });
}

const Database &PairProtocol::sql(const HistoryStore &store) { return store.connection().sql; }

void PairProtocol::publish(const HistoryStore &store, const std::optional<WriteWitness> &peer)
{
    auto &pending = store.connection().nativeWitnessPending;
    publishWitness(sql(store), readHistoryInstallation(sql(store)).writerOrigin, peer ? peer : pending);
    pending.reset();
}

}
