#include "AdapterStore.h"

#include "AdapterDatabase.h"
#include "AdapterIndex.h"
#include "AdapterMerge.h"
#include "RecordReferences.h"
#include "TypeId.h"

#include <algorithm>
#include <chrono>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;
using RowId = sqlite3_int64;
enum class Passage { Join, Keep, Replace };

constexpr auto schema = R"sql(
    CREATE TABLE documents(
        number INTEGER PRIMARY KEY, digest BLOB NOT NULL UNIQUE,
        carrier INTEGER NOT NULL, playlist TEXT NOT NULL, revision BLOB NOT NULL, proposal INTEGER NOT NULL
    );
    CREATE INDEX documents_playlists ON documents(playlist, revision);
    CREATE TABLE source_records(
        document INTEGER NOT NULL REFERENCES documents(number), position INTEGER NOT NULL,
        kind INTEGER NOT NULL, id TEXT NOT NULL, raw BLOB NOT NULL, PRIMARY KEY(document, position)
    ) WITHOUT ROWID;
    CREATE INDEX source_orders ON source_records(document, kind, position, id);
    CREATE TABLE playlists(
        id TEXT PRIMARY KEY, document INTEGER NOT NULL REFERENCES documents(number),
        header BLOB NOT NULL
    ) WITHOUT ROWID;
    CREATE TABLE holdings(key PRIMARY KEY, raw BLOB NOT NULL) WITHOUT ROWID;
    CREATE TABLE playlist_records(
        playlist TEXT NOT NULL, key NOT NULL, raw BLOB NOT NULL, PRIMARY KEY(playlist, key)
    ) WITHOUT ROWID;
    CREATE TABLE places(
        playlist TEXT NOT NULL, id TEXT NOT NULL, raw BLOB NOT NULL, PRIMARY KEY(playlist, id)
    ) WITHOUT ROWID;
    CREATE TABLE identities(
        id TEXT PRIMARY KEY, kind TEXT NOT NULL, owner TEXT NOT NULL, meaning BLOB NOT NULL
    ) WITHOUT ROWID;
    CREATE TABLE assertions(id TEXT PRIMARY KEY, raw BLOB NOT NULL) WITHOUT ROWID;
    CREATE TABLE claims(signature BLOB PRIMARY KEY, id TEXT NOT NULL) WITHOUT ROWID;
    PRAGMA application_id=1296321857;
    PRAGMA user_version=2;
)sql";

constexpr auto staging = R"sql(
    CREATE TEMP TABLE incoming(
        position INTEGER PRIMARY KEY, kind INTEGER NOT NULL, id TEXT NOT NULL, raw BLOB NOT NULL
    );
    CREATE INDEX temp.incoming_order ON incoming(kind, position, id);
    CREATE TEMP TABLE meanings(id TEXT PRIMARY KEY, digest BLOB NOT NULL) WITHOUT ROWID;
)sql";

bool sharedRecord(RecordKind kind)
{
    return kind >= Artist && kind <= Ext;
}

void bindKey(AdapterQuery &query, int index, std::string_view id, ByteView raw)
{
    if (id.empty()) {
        Sha256 hash;
        hash.add(raw);
        query.bind(index, hash.finish());
    } else {
        query.bind(index, id);
    }
}

bool sameBytes(ByteView a, ByteView b)
{
    return std::ranges::equal(a, b);
}

bool concrete(const Value *value)
{
    return value && !marked(value) && !std::holds_alternative<std::monostate>(value->data);
}

bool sameValue(const Value *one, const Value *two)
{
    return one && two ? encodeRecord(*one) == encodeRecord(*two) : one == two;
}

class IncomingDocument final : public RecordVisitor {
public:
    IncomingDocument(AdapterDatabase &db, TransformInput &reader, const AdapterOptions &settings)
        : input(reader), options(settings), rows(db, "INSERT INTO incoming VALUES(?1,?2,?3,?4)"),
          meanings(db, "INSERT INTO meanings VALUES(?1,?2)") {}

    void begin(Carrier format) override
    {
        requireRule(format != Carrier::Mlb, "ADAPTER-CARRIER");
        if (format == Carrier::Mzt)
            input.restrictTo(std::min(options.mztBytes, mztRouteSerializedLimit));
    }

    void record(Carrier, RecordKind kind, const Value &body, ByteView raw) override
    {
        rows.bind(1, position++);
        rows.bind(2, static_cast<RowId>(kind));
        rows.bind(3, textMember(body, "id"));
        rows.bind(4, raw);
        rows.write();
    }

    void historyMeaning(std::string_view id, const Digest &meaning) override
    {
        meanings.bind(1, id);
        meanings.bind(2, meaning);
        meanings.write();
    }

    void finish(const Digest &trailerDigest) override { digest = trailerDigest; }

    Digest digest{};

private:
    TransformInput &input;
    const AdapterOptions &options;
    AdapterQuery rows, meanings;
    RowId position = 0;
};

class Absorption {
public:
    Absorption(AdapterDatabase &database, TransformContext &transform, std::string_view owner, const Value &header,
        Carrier carrier)
        : db(database), context(transform), playlist(owner),
          origin(textMember(header, "origin")), generation(textMember(header, "generation")), format(carrier), index(db) {}

    void identity(std::string_view id, std::string_view kind, std::string_view owner = {}, ByteView meaning = {});
    void rememberAssertions();
    void absorbRecords(bool includePlaylist, bool mergePlaces, Passage passage);
    void claim(std::string_view id, std::string_view field, const Value &value, bool includePlaylist);

private:
    void rememberPlaylist(std::string_view id, ByteView raw);
    void shared(RecordKind kind, Value &body, std::string_view id, ByteView raw, bool includePlaylist);
    void place(Value &body, std::string_view id, Passage passage);

    AdapterDatabase &db;
    TransformContext &context;
    const std::string_view playlist, origin, generation;
    Carrier format;
    HoldingIndex index;
};

void Absorption::identity(std::string_view id, std::string_view kind, std::string_view owner, ByteView meaning)
{
    AdapterQuery held(db, "SELECT kind,owner,meaning FROM identities WHERE id=?1");
    held.bind(1, id);
    if (held.next()) {
        if (held.text(0) != kind)
            throw CodecError("ID-KIND " + std::string(id));
        if (held.text(1) != owner || (!meaning.empty() && !held.bytes(2).empty() && !sameBytes(meaning, held.bytes(2))))
            throw CodecError("HISTORY-IDENTITY " + std::string(id));
        if (meaning.empty() || !held.bytes(2).empty())
            return;
    }
    held.reset();
    AdapterQuery put(db, "INSERT INTO identities VALUES(?1,?2,?3,?4) ON CONFLICT(id) DO UPDATE SET meaning=excluded.meaning");
    put.bind(1, id);
    put.bind(2, kind);
    put.bind(3, owner);
    put.bind(4, meaning);
    put.write();
}

void Absorption::rememberAssertions()
{
    AdapterQuery asserted(db, "SELECT kind,id,raw FROM incoming WHERE id<>'' ORDER BY position");
    AdapterQuery held(db, "SELECT raw FROM assertions WHERE id=?1");
    AdapterQuery put(db, "INSERT INTO assertions VALUES(?1,?2) ON CONFLICT(id) DO UPDATE SET raw=excluded.raw");
    // The global constraint includes proposals. Their disclosure joins are not
    // applied to the active holdings by this pass.
    while (asserted.next()) {
        context.checkpoint();
        const auto kind = static_cast<RecordKind>(asserted.integer(0));
        const auto id = asserted.text(1);
        const auto raw = asserted.bytes(2);
        if (kind == Occurrence || kind == Former)
            identity(id, "occurrence", playlist);
        else if (sharedRecord(kind))
            identity(id, recordName(kind));
        if (kind == Release) {
            const auto [recordKind, body] = decodeNamed(raw, context);
            releaseTracks(body, [&](const Value &track) { identity(textMember(track, "id"), "track", id); });
        }
        if (!immutableRecord(kind))
            continue;
        held.bind(1, id);
        Bytes merged;
        if (held.next()) {
            const auto old = held.bytes(0);
            if (!sameBytes(raw, old)) {
                auto [oldKind, previous] = decodeNamed(old, context);
                auto [newKind, incoming] = decodeNamed(raw, context);
                requireRule(oldKind == newKind, "ID-KIND");
                joinAdapterAssertion(kind, previous, incoming);
                merged = encodeNamed(kind, previous);
            }
            if (merged.empty() || sameBytes(merged, old)) {
                held.reset();
                continue;
            }
        }
        held.reset();
        put.bind(1, id);
        put.bind(2, merged.empty() ? raw : ByteView(merged));
        put.write();
    }
}

void Absorption::rememberPlaylist(std::string_view id, ByteView raw)
{
    AdapterQuery put(db, "INSERT OR IGNORE INTO playlist_records VALUES(?1,?2,?3)");
    put.bind(1, playlist);
    bindKey(put, 2, id, raw);
    put.bind(3, raw);
    put.write();
}

void Absorption::claim(std::string_view id, std::string_view field, const Value &value, bool includePlaylist)
{
    // The attributed origin is evidence about the input. It does not become
    // the writer of the claim, and source indexes remain in their documents.
    const auto lineage = !origin.empty() ? origin : playlist;
    Sha256 hash;
    hash.addText(id);
    hash.addText(field);
    hash.add(valueDigest(value));
    hash.addText(lineage);
    hash.addIndex(static_cast<unsigned>(format));
    const auto signature = hash.finish();
    AdapterQuery previous(db, "SELECT id FROM claims WHERE signature=?1");
    previous.bind(1, signature);
    if (previous.next()) {
        if (includePlaylist) {
            AdapterQuery held(db, "SELECT raw FROM holdings WHERE key=?1");
            held.bind(1, previous.text(0));
            requireRule(held.next(), "ADAPTER-STATE");
            rememberPlaylist(previous.text(0), held.bytes(0));
        }
        return;
    }
    const auto claimId = TypeId::mint("evidence").format();
    identity(claimId, "evidence");
    auto payload = object();
    setMember(payload, "member", stringValue(field));
    setMember(payload, "value", decodeRecord(encodeRecord(value), context.options.reader.structure.recordValueBudget));
    auto attribution = object();
    // A generation identifies this observation but does not turn another
    // export of the same value from an unspecified lineage into a new claim.
    const auto label = lineage.empty() ? generation : lineage;
    if (!label.empty())
        setMember(attribution, "label", stringValue(label));
    auto evidence = object();
    setMember(evidence, "id", stringValue(claimId));
    setMember(evidence, "subject", stringValue(id));
    setMember(evidence, "kind", stringValue("claim/1"));
    setMember(evidence, "value", std::move(payload));
    setMember(evidence, "attribution", std::move(attribution));
    setMember(evidence, "method", stringValue("import"));
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    setMember(evidence, "at", Value{static_cast<std::uint64_t>(now)});
    const auto raw = encodeNamed(Evidence, evidence);
    AdapterQuery put(db, "INSERT INTO holdings VALUES(?1,?2)");
    put.bind(1, claimId);
    put.bind(2, raw);
    put.write();
    index.update(Evidence, raw, context);
    AdapterQuery constrain(db, "INSERT INTO assertions VALUES(?1,?2)");
    constrain.bind(1, claimId);
    constrain.bind(2, raw);
    constrain.write();
    AdapterQuery deduplicate(db, "INSERT INTO claims VALUES(?1,?2)");
    deduplicate.bind(1, signature);
    deduplicate.bind(2, claimId);
    deduplicate.write();
    if (includePlaylist)
        rememberPlaylist(claimId, raw);
}

void Absorption::shared(RecordKind kind, Value &body, std::string_view id, ByteView raw, bool includePlaylist)
{
    AdapterQuery held(db, "SELECT raw FROM holdings WHERE key=?1");
    bindKey(held, 1, id, raw);
    Bytes merged;
    bool putRecord = true;
    if (held.next()) {
        const auto old = held.bytes(0);
        putRecord = false;
        if (!sameBytes(old, raw)) {
            requireRule(!id.empty(), "ADAPTER-DIGEST");
            auto [oldKind, previous] = decodeNamed(old, context);
            requireRule(oldKind == kind, "ID-KIND");
            if (immutableRecord(kind)) {
                joinAdapterAssertion(kind, previous, body);
                merged = encodeNamed(kind, previous);
            } else if (joinAdapterFields(previous, body, [&](std::string_view field, const Value &value) {
                claim(id, field, value, includePlaylist);
            }, {})) {
                merged = encodeNamed(kind, previous);
            }
            putRecord = !merged.empty() && !sameBytes(merged, old);
        }
    }
    held.reset();
    if (putRecord) {
        AdapterQuery put(db, "INSERT INTO holdings VALUES(?1,?2) ON CONFLICT(key) DO UPDATE SET raw=excluded.raw");
        bindKey(put, 1, id, raw);
        const auto chosen = merged.empty() ? raw : ByteView(merged);
        put.bind(2, chosen);
        put.write();
        index.update(kind, chosen, context);
    }
    if (includePlaylist)
        rememberPlaylist(id, raw);
}

void Absorption::place(Value &body, std::string_view id, Passage passage)
{
    AdapterQuery held(db, "SELECT raw FROM places WHERE playlist=?1 AND id=?2");
    held.bind(1, playlist);
    held.bind(2, id);
    if (held.next()) {
        auto [oldKind, previous] = decodeNamed(held.bytes(0), context);
        const auto observation = [&](std::string_view field, const Value &value) {
            claim(id, field, value, true);
        };
        // Recording and status are coupled. Their observations and the
        // original display stay tied to the occurrence's saved snapshot.
        for (const auto field : {"recording", "status", "display"}) {
            const auto *value = member(body, field);
            if (concrete(value) && !sameValue(value, member(previous, field)))
                observation(field, *value);
        }
        const bool changed = joinAdapterFields(previous, body, observation, passage == Passage::Join
            ? "recording|status|display" : "recording|status|display|source");
        // A source passage belongs to the document whose table it indexes.
        if (passage == Passage::Replace) {
            if (auto *incomingSource = editMember(body, "source"))
                setMember(previous, "source", std::move(*incomingSource));
            else
                eraseMember(previous, "source");
        } else if (!changed) {
            return;
        }
        body = std::move(previous);
    }
    held.reset();
    AdapterQuery put(db, "INSERT INTO places VALUES(?1,?2,?3) ON CONFLICT(playlist,id) DO UPDATE SET raw=excluded.raw");
    put.bind(1, playlist);
    put.bind(2, id);
    put.bind(3, encodeNamed(Occurrence, body));
    put.write();
}

void Absorption::absorbRecords(bool includePlaylist, bool mergePlaces, Passage passage)
{
    AdapterQuery rows(db, "SELECT kind,id,raw FROM incoming ORDER BY position");
    while (rows.next()) {
        context.checkpoint();
        const auto kind = static_cast<RecordKind>(rows.integer(0));
        if (sharedRecord(kind) || (mergePlaces && kind == Occurrence)) {
            const auto raw = rows.bytes(2);
            auto [recordKind, body] = decodeNamed(raw, context);
            if (kind == Occurrence)
                place(body, rows.text(1), passage);
            else
                shared(kind, body, rows.text(1), raw, includePlaylist);
        }
    }
}

bool sameOrder(AdapterDatabase &db, RowId document)
{
    AdapterQuery active(db, "SELECT id FROM source_records WHERE document=?1 AND kind=?2 ORDER BY position");
    active.bind(1, document);
    active.bind(2, static_cast<RowId>(Occurrence));
    AdapterQuery incoming(db, "SELECT id FROM incoming WHERE kind=?1 ORDER BY position");
    incoming.bind(1, static_cast<RowId>(Occurrence));
    while (incoming.next())
        if (!active.next() || active.text(0) != incoming.text(0))
            return false;
    return !active.next();
}

int historyDepth(const Value &header)
{
    const auto mode = textMember(header, "history");
    return mode == "full" ? 2 : mode == "orders" ? 1 : 0;
}

AdapterOptions boundedOptions(const AdapterOptions &options)
{
    auto result = options;
    auto &decoded = result.io.reader.structure.decodedBudget;
    decoded = std::min(decoded.value_or(options.decodedBytes), options.decodedBytes);
    result.io.reader.currentRevision.reset();
    return result;
}

}

void initAdapterStore(const std::filesystem::path &state, const AdapterOptions &options)
{
    AdapterDatabase db(state, options.io.cancelled, true);
    AdapterTransaction transaction(db, true);
    AdapterQuery existing(db, "SELECT (SELECT count(*) FROM main.sqlite_master), application_id, user_version "
        "FROM pragma_application_id, pragma_user_version");
    requireRule(existing.next(), "ADAPTER-STATE");
    const bool empty = existing.integer(0) == 0 && existing.integer(1) == 0 && existing.integer(2) == 0;
    existing.reset();
    if (empty) {
        db.execute(schema);
        createHoldingIndex(db);
    }
    transaction.commit();
    TransformContext context(options.io);
    ensureHoldingIndex(db, context);
}

ImportOutcome importAdapterDocument(const std::filesystem::path &state, const std::filesystem::path &input,
    const AdapterOptions &options)
{
    const auto settings = boundedOptions(options);
    TransformContext context(settings.io);
    AdapterDatabase db(state, settings.io.cancelled);
    ensureHoldingIndex(db, context);
    db.execute(staging);
    TransformInput source(context);
    IncomingDocument incoming(db, source, settings);
    const auto read = [&] {
        AdapterTransaction stage(db);
        auto result = source.read(input, {}, &incoming);
        stage.commit();
        return result;
    }();
    context.checkpoint();
    AdapterTransaction transaction(db, true);
    AdapterQuery duplicate(db, "SELECT proposal FROM documents WHERE digest=?1");
    duplicate.bind(1, incoming.digest);
    if (duplicate.next())
        return duplicate.integer(0) ? ImportOutcome::Proposal : ImportOutcome::Absorbed;

    AdapterQuery first(db, "SELECT raw FROM incoming WHERE position=0");
    requireRule(first.next(), "ADAPTER-STATE");
    auto [headerKind, header] = decodeNamed(first.bytes(0), context);
    first.reset();
    const auto playlist = std::string(textMember(header, "playlist"));
    const auto *revision = member(header, "revision");
    const auto revisionBytes = revision ? encodeRecord(*revision) : Bytes{};
    Absorption absorption(db, context, playlist, header, read.carrier);
    RowId selected = 0;
    bool proposal = false;
    bool sameRevision = false, upgrade = false;
    auto passage = Passage::Join;
    Bytes selectedHeader;
    if (read.carrier == Carrier::Mzt) {
        AdapterQuery active(db, "SELECT document,header FROM playlists WHERE id=?1");
        active.bind(1, playlist);
        if (active.next()) {
            selected = active.integer(0);
            auto [kind, held] = decodeNamed(active.bytes(1), context);
            const auto *oldRevision = member(held, "revision");
            const auto *base = member(header, "base_revision");
            requireRule(!concrete(base) || sameValue(base, oldRevision), "PRECONDITION-STALE");
            sameRevision = sameValue(revision, oldRevision);
            if (!sameOrder(db, selected)) {
                AdapterQuery known(db, "SELECT 1 FROM documents WHERE playlist=?1 AND revision=?2 "
                    "UNION ALL SELECT 1 FROM identities WHERE owner=?1 AND id=?3 LIMIT 1");
                known.bind(1, playlist);
                known.bind(2, revisionBytes);
                known.bind(3, text(revision));
                requireRule(historyDepth(header) || known.next(), "ADAPTER-ORDER-CHANGE");
                proposal = true;
            }
            if (!proposal && sameRevision) {
                const auto *ordering = member(held, "ordering");
                upgrade = historyDepth(header) > historyDepth(held)
                    && (!concrete(ordering) || sameValue(ordering, member(header, "ordering")));
                if (!sameValue(member(held, "sources"), member(header, "sources")))
                    passage = upgrade ? Passage::Replace : Passage::Keep;
                auto [newKind, observations] = decodeNamed(encodeNamed(Header, header), context);
                joinAdapterFields(held, observations, [&](std::string_view field, const Value &value) {
                    absorption.claim(playlist, field, value, true);
                }, "playlist|revision|base_revision|profile|projection|history|sources|partial|losses|origin|requires");
                if (upgrade) {
                    for (const auto field : {"history", "sources", "partial", "losses"}) {
                        if (auto *value = editMember(observations, field))
                            setMember(held, field, std::move(*value));
                        else
                            eraseMember(held, field);
                    }
                }
                selectedHeader = encodeNamed(Header, held);
            }
        } else {
            selectedHeader = encodeNamed(Header, header);
        }

        absorption.identity(playlist, "playlist");
        if (const auto id = text(revision); !id.empty())
            absorption.identity(id, "revision", playlist);
        AdapterQuery meanings(db, "SELECT id,digest FROM meanings ORDER BY id");
        while (meanings.next()) {
            context.checkpoint();
            absorption.identity(meanings.text(0), prefix(meanings.text(0)), playlist, meanings.bytes(1));
        }
    }

    absorption.rememberAssertions();
    AdapterQuery add(db, "INSERT INTO documents(digest,carrier,playlist,revision,proposal) VALUES(?1,?2,?3,?4,?5)");
    add.bind(1, incoming.digest);
    add.bind(2, static_cast<RowId>(read.carrier));
    add.bind(3, playlist);
    add.bind(4, revisionBytes);
    add.bind(5, proposal);
    add.write();
    const auto number = db.lastInsert();
    AdapterQuery persist(db, "INSERT INTO source_records SELECT ?1,position,kind,id,raw FROM incoming");
    persist.bind(1, number);
    persist.write();

    if (!proposal) {
        const bool mzt = read.carrier == Carrier::Mzt;
        absorption.absorbRecords(mzt, mzt && (!selected || sameRevision), passage);
        if (mzt && !selectedHeader.empty()) {
            AdapterQuery save(db, "INSERT INTO playlists VALUES(?1,?2,?3) "
                "ON CONFLICT(id) DO UPDATE SET document=excluded.document,header=excluded.header");
            save.bind(1, playlist);
            save.bind(2, !selected || upgrade ? number : selected);
            save.bind(3, selectedHeader);
            save.write();
        }
    }
    transaction.commit();
    return proposal ? ImportOutcome::Proposal : ImportOutcome::Absorbed;
}

void visitAdapterState(const std::filesystem::path &state, const AdapterSourceVisitor &source,
    const AdapterHoldingVisitor &holding, const AdapterOptions &options)
{
    AdapterDatabase db(state, options.io.cancelled);
    AdapterTransaction transaction(db);
    (void)db.schemaVersion();
    if (source) {
        AdapterQuery rows(db, "SELECT digest,carrier,proposal,raw FROM source_records "
            "JOIN documents ON number=document ORDER BY document,position");
        while (rows.next()) {
            db.checkpoint();
            AdapterDocument document{{}, static_cast<Carrier>(rows.integer(1)),
                rows.integer(2) ? ImportOutcome::Proposal : ImportOutcome::Absorbed};
            requireRule(rows.bytes(0).size() == document.digest.size(), "ADAPTER-STATE");
            std::ranges::copy(rows.bytes(0), document.digest.begin());
            source(document, rows.bytes(3));
        }
    }
    if (holding) {
        AdapterQuery rows(db, "SELECT raw FROM holdings ORDER BY key");
        while (rows.next()) {
            db.checkpoint();
            holding(rows.bytes(0));
        }
    }
    transaction.commit();
}

}
