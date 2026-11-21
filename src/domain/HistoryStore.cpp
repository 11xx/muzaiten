#include "domain/HistoryStore.h"

#include "domain/CoreGraph.h"
#include "domain/GenerationLease.h"
#include "domain/HistoryCountSchema.h"
#include "domain/HistoryCountsInternal.h"
#include "domain/HistoryRecords.h"
#include "domain/HistorySchema.h"
#include "domain/PairProtocol.h"
#include "domain/PairSchema.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QFile>

#include <algorithm>
#include <set>
#include <thread>

namespace muzaiten::domain {
namespace {

using namespace detail;
using namespace musicdata;
namespace fs = std::filesystem;

void checkFiles(const fs::path &file, const fs::path &root)
{
    StorePaths::checkDatabase(QFile::decodeName(file.c_str()), root, true);
    for (const auto *suffix : {"", "-wal", "-shm", "-journal", ".lock"})
        privateFileExists(file.native() + suffix);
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

unsigned verifySchema(const Database &sql)
{
    if (pragma(sql, "PRAGMA application_id") != historyApplicationId)
        fail(CoreErrorCode::WrongApplication, "File belongs to another SQLite application");
    const auto version = pragma(sql, "PRAGMA user_version");
    if (version < initialHistorySchemaVersion || version > historySchemaVersion)
        fail(CoreErrorCode::UnknownSchema, "Unsupported History schema");
    std::set<std::string_view> definitions(std::begin(historySchema), std::end(historySchema));
    if (version >= pairedHistorySchemaVersion)
        definitions.insert(std::begin(historyPairSchema), std::end(historyPairSchema));
    if (version >= componentHistorySchemaVersion)
        definitions.insert(std::begin(historyCountSchema), std::end(historyCountSchema));
    if (version == componentHistorySchemaVersion) {
        definitions.insert(historyCountComponentV3);
        definitions.insert(historyCountScopeV3);
    }
    if (version >= historySchemaVersion)
        definitions.insert(std::begin(historySingletonCountSchema), std::end(historySingletonCountSchema));
    Query objects(sql, R"(SELECT sql FROM sqlite_master WHERE sql IS NOT NULL
        AND NOT (type='table' AND name GLOB 'sqlite_stat[1-4]'))");
    while (objects.next())
        if (!definitions.erase(objects.text(0)))
            fail(CoreErrorCode::UnknownSchema, "Unexpected History schema object");
    if (!definitions.empty()) fail(CoreErrorCode::UnknownSchema, "Incomplete History schema");
    return static_cast<unsigned>(version);
}

void installPairSchema(const Database &sql)
{
    for (const auto *definition : historyPairSchema) sql.exec(definition);
    Query records(sql, "SELECT kind,body FROM history_record");
    while (records.next())
        indexHistoryProvenance(sql, recordKind(records.text(0)),
            decodeRecord(records.bytes(1), CatalogueBatch::maxBytes));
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
        const auto body = decodeRecord(annotations.bytes(1), CatalogueBatch::maxRecordBytes * 4);
        const auto edit = textMember(body, "edit");
        if (!edit.empty()) write(sql, "INSERT INTO history_count_edit VALUES(?1,?2)", edit, annotations.integer(0));
    }
    sql.exec("INSERT INTO history_count_cut VALUES(1,0,0,1)");
    sql.exec(("PRAGMA user_version=" + std::to_string(historySchemaVersion)).c_str());
}

void upgradeCountSchema(const Database &sql)
{
    sql.exec("DELETE FROM history_count_target");
    sql.exec("DELETE FROM history_count_member");
    sql.exec("DROP TABLE history_count_component");
    for (const auto *definition : historySingletonCountSchema) sql.exec(definition);
    sql.exec("UPDATE history_count_cut SET dirty=1 WHERE singleton=1");
    sql.exec(("PRAGMA user_version=" + std::to_string(historySchemaVersion)).c_str());
}

void initialize(const Database &sql, const CoreInstallation &partner)
{
    Transaction tx(sql);
    for (const auto *definition : historySchema) sql.exec(definition);
    installPairSchema(sql);
    installCountSchema(sql);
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
    checkIdentity(command.recording, "recording");
    auto body = object();
    setMember(body, "recording", stringValue(command.recording));
    setMember(body, "at", boundedMap(command.at));
    if (!command.source.empty()) setMember(body, "source", boundedMap(command.source));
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

}

struct HistoryStore::Connection {
    Connection(const HistoryPath &selected, std::shared_ptr<GenerationLease> owner)
        : path(selected), lease(std::move(owner)),
          snapshot(lease ? nullptr : std::make_unique<LocalSnapshot>(path.core)),
          sql(path.file, bool(lease), !lease), thread(std::this_thread::get_id()), writable(bool(lease)) {}
    HistoryPath path;
    std::shared_ptr<GenerationLease> lease;
    std::unique_ptr<LocalSnapshot> snapshot;
    Database sql;
    std::thread::id thread;
    bool writable;
    mutable std::optional<WriteWitness> nativeWitnessPending;
};

CoreResult<HistoryPath> HistoryPath::checked(const AppPaths::Profile &profile, const GenerationId &generation,
    const QString &explicitFile)
{
    return storeResult([&] {
        auto core = checkedResult(CorePath::checked(profile, generation));
        const auto file = core.file.parent_path() / "history.sqlite";
        if (!explicitFile.isEmpty() && explicitFile != QFile::decodeName(file.c_str()))
            fail(CoreErrorCode::UnsafePath, "Explicit History path differs from the selected generation");
        const auto root = StorePaths::absolute(profile.data);
        checkFiles(core.file, root);
        checkFiles(file, root);
        return HistoryPath(std::move(core), file);
    });
}

HistoryStore::HistoryStore(std::unique_ptr<Connection> connection) : db(std::move(connection)) {}
HistoryStore::~HistoryStore() = default;
HistoryStore::HistoryStore(HistoryStore &&) noexcept = default;
HistoryStore &HistoryStore::operator=(HistoryStore &&) noexcept = default;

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
        if (owner != bool(lease) || (owner && (!lease->covers(path.core) || !partner)))
            fail(CoreErrorCode::WrongOwner, "History write requires the selected generation lease");
        checkedResult(HistoryPath::checked(path.core.profile, path.core.generation, QFile::decodeName(path.file.c_str())));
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

        const auto pair = partner ? *partner : checkedResult(
            checkedResult(CoreStore::open(path.core)).installation());
        const auto verify = [&](const Database &sql) {
            sql.exec("BEGIN");
            const auto version = verifySchema(sql);
            if (version < headerVersion)
                fail(CoreErrorCode::UnknownSchema, "History WAL predates its checkpointed schema");
            const auto installation = readHistoryInstallation(sql);
            if (owner && version < historySchemaVersion) {
                if (version >= pairedHistorySchemaVersion) checkWitness(sql, installation.writerOrigin);
                else if (privateFileExists(path.file.native() + ".accepted"))
                    fail(CoreErrorCode::RecoveryRequired, "History schema predates its acknowledged write witness");
            }
            verifyPair(installation, pair);
            return version;
        };
        if (owner && !fresh && !privateFileExists(path.file.native() + "-journal")
            && privateFileExists(path.file.native() + "-shm")) {
            // Check the effective schema before a writable open can checkpoint
            // it. This private mapping closes before the owner maps the WAL.
            const Database inspection(path.file, false, true);
            verify(inspection);
        }
        if (fresh) seedDatabase(path.file, true);
        auto opened = std::make_unique<Connection>(path, std::move(lease));
        const auto &sql = opened->sql;
        if (fresh) {
            initialize(sql, pair);
        } else {
            const auto version = verify(sql);
            if (owner) {
                sql.exec("COMMIT");
                sql.exec("PRAGMA synchronous=FULL");
                if (version < historySchemaVersion) {
                    Transaction migration(sql);
                    if (version < pairedHistorySchemaVersion) installPairSchema(sql);
                    if (version < componentHistorySchemaVersion) installCountSchema(sql);
                    else upgradeCountSchema(sql);
                    migration.commit();
                }
            }
        }
        if (owner) {
            sql.configureWal(true);
            historyFrontier(sql);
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

CoreResult<HistoryInstallation> HistoryStore::installation() const
{
    return storeResult([&] { return readHistoryInstallation(connection().sql); });
}

CoreResult<std::optional<Holding>> HistoryStore::find(std::string_view id) const
{
    return storeResult([&] { return findHistory(connection().sql, id); });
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
        const auto act = encodeRecord(body);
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
        checkRecordShape(RecordKind::Listen, body, Carrier::Mhm, ValueProfile::Muzaiten);
        checkSemanticRecord(RecordKind::Listen, body);
        checkHeld(core, command.recording, "recording");
        for (const auto kind : {"file", "listing", "connection"}) {
            if (const auto *id = get<std::string>(member(member(body, "source"), kind)))
                checkHeld(core, *id, kind);
        }

        recordNativeHistory(owner.sql, RecordKind::Listen, body);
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

const Database &PairProtocol::sql(const HistoryStore &store) { return store.connection().sql; }

void PairProtocol::publish(const HistoryStore &store, const std::optional<WriteWitness> &peer)
{
    auto &pending = store.connection().nativeWitnessPending;
    publishWitness(sql(store), readHistoryInstallation(sql(store)).writerOrigin, peer ? peer : pending);
    pending.reset();
}

}
