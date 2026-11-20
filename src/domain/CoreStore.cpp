#include "domain/CoreStore.h"

#include "app/StorePathChecks.h"
#include "domain/CoreSchema.h"
#include "domain/CoreViewsInternal.h"
#include "musicdata/CodecError.h"
#include "musicdata/TypeId.h"

#include <QFile>
#include <QUrl>

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

namespace muzaiten::domain {
namespace detail {

Database::Database(const std::filesystem::path &file, bool writable, bool readOnlyWal)
{
    sqlite3 *connection = nullptr;
    int flags = writable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
#ifdef SQLITE_OPEN_NOFOLLOW
    flags |= SQLITE_OPEN_NOFOLLOW;
#endif
    std::string name = file.native();
    if (readOnlyWal) {
        // URI paths need escaping independently of the host path encoding.
        const auto encoded = QUrl::toPercentEncoding(QFile::decodeName(file.c_str()), "/");
        name = "file:" + encoded.toStdString() + "?readonly_shm=1";
        flags |= SQLITE_OPEN_URI;
    }
    const int status = sqlite3_open_v2(name.c_str(), &connection, flags, nullptr);
    handle.reset(connection);
    check(status);
    check(sqlite3_busy_timeout(get(), 1500));
    exec("PRAGMA trusted_schema=OFF; PRAGMA foreign_keys=ON");
}

void Database::check(int status) const
{
    if (status == SQLITE_OK) return;
    if ((status & 0xff) == SQLITE_BUSY || (status & 0xff) == SQLITE_LOCKED)
        fail(CoreErrorCode::Busy, "Domain store is busy");
    if (status == SQLITE_NOTADB) fail(CoreErrorCode::WrongApplication, "File is not a domain database");
    fail(CoreErrorCode::Storage, get() ? sqlite3_errmsg(get()) : sqlite3_errstr(status));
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

static std::optional<struct stat> privateFile(const fs::path &file)
{
    struct stat info {};
    if (::lstat(file.c_str(), &info) != 0) {
        if (errno == ENOENT) return std::nullopt;
        fail(CoreErrorCode::UnsafePath, "Cannot verify domain store file");
    }
    if (!S_ISREG(info.st_mode) || info.st_uid != geteuid()
        || (info.st_mode & (S_IWGRP | S_IWOTH)) || info.st_nlink != 1)
        fail(CoreErrorCode::UnsafePath, "Unsafe domain store file");
    return info;
}

bool privateFileExists(const fs::path &file)
{
    return privateFile(file).has_value();
}

bool databaseFootprint(const fs::path &file)
{
    for (const auto *suffix : {"", "-journal", "-wal", "-shm", ".lock"})
        if (privateFileExists(file.native() + suffix)) return true;
    return false;
}

std::optional<DiskHeader> readDiskHeader(const fs::path &file)
{
    const auto info = privateFile(file);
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
    if (vfs->xOpen(vfs, name.c_str(), raw.get(), flags, nullptr) != SQLITE_OK)
        fail(CoreErrorCode::Storage, "Cannot open the domain store file header");
    std::array<unsigned char, 100> header{};
    const auto read = raw->pMethods->xRead(raw.get(), header.data(), static_cast<int>(header.size()), 0);
    if (read != SQLITE_OK && read != SQLITE_IOERR_SHORT_READ)
        fail(CoreErrorCode::Storage, "Cannot read the domain store file header");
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

enum class FileState { Missing, Empty, Catalogue, Assertions, Views };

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
    case schemaVersion: return FileState::Views;
    default: fail(CoreErrorCode::UnknownSchema, "Unsupported Core schema");
    }
}

int verifyInstallation(const Database &db, const GenerationId &generation)
{
    if (pragma(db, "PRAGMA application_id") != applicationId)
        fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
    const auto version = pragma(db, "PRAGMA user_version");
    if (version < catalogueSchemaVersion || version > schemaVersion)
        fail(CoreErrorCode::UnknownSchema, "Unsupported Core schema");
    std::set<std::string_view> definitions(std::begin(catalogueSchema), std::end(catalogueSchema));
    if (version >= assertionSchemaVersion)
        definitions.insert(std::begin(assertionSchema), std::end(assertionSchema));
    if (version >= schemaVersion)
        definitions.insert(std::begin(viewSchema), std::end(viewSchema));
    Query objects(db, R"(SELECT sql FROM sqlite_master WHERE sql IS NOT NULL
        AND NOT (type='table' AND name GLOB 'sqlite_stat[1-4]'))");
    while (objects.next()) {
        if (!definitions.erase(objects.text(0)))
            fail(CoreErrorCode::UnknownSchema, "Unexpected Core schema object");
    }
    if (!definitions.empty()) fail(CoreErrorCode::UnknownSchema, "Incomplete Core schema");
    const auto meta = readInstallation(db);
    const auto validLocalId = [](std::string_view value, std::string_view prefix) {
        try {
            const auto id = TypeId::parse(value);
            return id.prefix == prefix && id.uuid[6] >> 4 == 7 && id.uuid[8] >> 6 == 2;
        } catch (const musicdata::CodecError &) {
            return false;
        }
    };
    if (meta.localGeneration != generation.text() || !validLocalId(meta.listener, "listener")
        || !validLocalId(meta.writerOrigin, "origin")) {
        fail(CoreErrorCode::UnknownSchema, "Invalid Core installation identity");
    }
    Query basis(db, R"(SELECT 1 FROM identity i JOIN principal_trust t ON t.origin_rid=i.rid
        WHERE i.public_id=?1 AND t.basis='own-origin')", meta.writerOrigin);
    if (!basis.next()) fail(CoreErrorCode::UnknownSchema, "Missing local writer basis");
    return static_cast<int>(version);
}

void installAssertions(const Database &db)
{
    for (const auto *definition : assertionSchema) db.exec(definition);
}

void upgrade(const Database &db, const GenerationId &generation)
{
    Transaction tx(db);
    // A concurrent writer can complete the upgrade between transactions.
    const auto version = verifyInstallation(db, generation);
    if (version == catalogueSchemaVersion) installAssertions(db);
    if (version < schemaVersion) {
        installViewIndexes(db);
        db.exec(("PRAGMA user_version=" + std::to_string(schemaVersion)).c_str());
    }
    tx.commit();
}

void initialize(const Database &db, const GenerationId &generation)
{
    Transaction tx(db);
    const auto marker = pragma(db, "PRAGMA application_id");
    if (marker == 0) {
        if (pragma(db, "PRAGMA user_version") != 0 || pragma(db, "SELECT count(*) FROM sqlite_master") != 0)
            fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
        for (const auto *definition : catalogueSchema) db.exec(definition);
        installAssertions(db);
        installViewIndexes(db);
        db.exec(("PRAGMA user_version=" + std::to_string(schemaVersion)).c_str());
        const auto listener = TypeId::mint("listener").format();
        const auto origin = TypeId::mint("origin").format();
        write(db, "INSERT INTO core_meta VALUES(1,?1,?2,?3,0)", generation.text(), listener, origin);
        write(db, "INSERT INTO identity(public_id,required_kind) VALUES(?1,'listener'),(?2,'origin')", listener, origin);
        write(db, "INSERT INTO principal_trust VALUES(?1,'own-origin')", db.inserted());
        db.exec(("PRAGMA application_id=" + std::to_string(applicationId)).c_str());
    } else {
        // A second initializer may have opened the same empty seed.
        const auto version = verifyInstallation(db, generation);
        if (version != schemaVersion)
            fail(CoreErrorCode::UnknownSchema, "Core initialization raced an incompatible schema");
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

struct CoreStore::Connection {
    Connection(const std::filesystem::path &file, bool canWrite, bool readOnlyWal)
        : sql(file, canWrite, readOnlyWal), writable(canWrite) {}
    void requireAssertions() const
    {
        if (version == catalogueSchemaVersion)
            fail(CoreErrorCode::MigrationRequired, "Core assertion views require a schema upgrade");
    }
    detail::Database sql;
    bool writable;
    int version = schemaVersion;
};

CoreStore::CoreStore(std::unique_ptr<Connection> connection) : db(std::move(connection)) {}
CoreStore::~CoreStore() = default;
CoreStore::CoreStore(CoreStore &&) noexcept = default;
CoreStore &CoreStore::operator=(CoreStore &&) noexcept = default;

CoreResult<CoreStore> CoreStore::open(const CorePath &path, CoreOpen mode)
{
    return open(path, mode, false);
}

CoreResult<CoreStore> CoreStore::open(const CorePath &path, CoreOpen mode, bool creatingPair)
{
    return storeResult([&] {
        const auto recheck = [&] {
            const auto checked = CorePath::checked(path.profile, path.generation, QFile::decodeName(path.file.c_str()));
            if (!checked) throw Failure{checked.error()};
        };
        recheck();
        const auto history = path.file.parent_path() / "history.sqlite";
        const bool paired = creatingPair || privateFileExists(history);
        const auto state = [&] {
            // Close a newly created seed before another connection in this
            // process can start taking SQLite locks on its inode.
            static std::mutex seedMutex;
            const std::scoped_lock lock(seedMutex);
            auto existing = diskFile(path.file);
            if (mode == CoreOpen::Initialize && (existing == FileState::Missing || existing == FileState::Empty)
                && databaseFootprint(history))
                fail(CoreErrorCode::Unopened, "History has no complete Core partner");
            if (mode == CoreOpen::Initialize && existing == FileState::Missing) {
                createPrivateDirectories(path.file.parent_path());
                recheck();
                seedDatabase(path.file);
                existing = diskFile(path.file);
            }
            return existing;
        }();
        if (state == FileState::Missing || (state == FileState::Empty && mode != CoreOpen::Initialize))
            fail(CoreErrorCode::Unopened, "Core has not been initialized");

        const bool writable = mode != CoreOpen::ReadSnapshot;
        const bool readOnlyWal = paired && !writable;
        if (readOnlyWal && privateFileExists(path.file.native() + "-journal"))
            fail(CoreErrorCode::Busy, "Core requires journal recovery by its owner");
        auto connection = std::make_unique<Connection>(path.file, writable, readOnlyWal);
        const auto &sql = connection->sql;
        if (state == FileState::Empty) {
            initialize(sql, path.generation);
        } else {
            sql.exec("BEGIN");
            connection->version = verifyInstallation(sql, path.generation);
            if ((state == FileState::Assertions && connection->version < assertionSchemaVersion)
                || (state == FileState::Views && connection->version < schemaVersion))
                fail(CoreErrorCode::UnknownSchema, "Core WAL predates its checkpointed schema");
            if (writable) sql.exec("COMMIT");
        }
        if (writable) {
            sql.exec("PRAGMA synchronous=FULL");
            if (connection->version < schemaVersion) {
                upgrade(sql, path.generation);
                connection->version = schemaVersion;
            }
            sql.configureWal(paired);
            if (creatingPair) pragma(sql, "SELECT frontier FROM core_meta WHERE singleton=1");
        }
        return CoreStore(std::move(connection));
    });
}

CoreResult<CoreInstallation> CoreStore::installation() const
{
    return storeResult([&] {
        if (!db) fail(CoreErrorCode::Unopened, "Core is unopened");
        return readInstallation(db->sql);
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
        return acceptCatalogue(db->sql, batch, cancelled);
    });
}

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
        if (db->version < schemaVersion)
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

CoreResult<std::vector<RecordingSource>> CoreStore::recordingSources(std::string_view recording,
    const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.recordingSources(recording); });
}

CoreResult<std::vector<std::string>> CoreStore::similarCovers(std::string_view artwork, const CoreViewOptions &options) const
{
    return queryView(options, [&](CoreView &view) { return view.covers(artwork); });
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

CoreResult<CatalogueCommit> CoreStore::setUserTrust(std::string_view origin, UserTrust decision,
    const std::function<bool()> &cancelled)
{
    return storeResult([&] {
        if (!db || !db->writable) fail(CoreErrorCode::Unopened, "Core writer is unopened");
        return changeUserTrust(db->sql, origin, decision, cancelled);
    });
}

}
