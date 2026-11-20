#include "AdapterIndex.h"

#include "RecordReferences.h"

namespace muzaiten::musicdata {

HoldingIndex::HoldingIndex(AdapterDatabase &db)
    : remove(db, "DELETE FROM holding_index WHERE key=?1"),
      insert(db, "INSERT OR IGNORE INTO holding_index VALUES(?1,?2,?3)")
{
}

void HoldingIndex::update(RecordKind kind, ByteView raw, TransformContext &context)
{
    using enum RecordKind;
    using enum HoldingRole;
    if (kind < History || kind > Ext)
        return;
    const auto named = decodeNamed(raw, context);
    const auto &body = named.second;
    const auto id = textMember(body, "id");
    Digest keyDigest{};
    if (id.empty()) {
        Sha256 anonymous;
        anonymous.add(raw);
        keyDigest = anonymous.finish();
    }
    const auto bindKey = [&](AdapterQuery &query, int index) {
        if (id.empty())
            query.bind(index, keyDigest);
        else
            query.bind(index, id);
    };
    bindKey(remove, 1);
    remove.write();
    const auto add = [&](HoldingRole role, const auto &anchor) {
        insert.bind(1, anchor);
        insert.bind(2, static_cast<sqlite3_int64>(role));
        bindKey(insert, 3);
        insert.write();
    };

    switch (kind) {
    case History: add(OwnedHistory, textMember(body, "listener")); break;
    case Listen: add(ListenIn, textMember(body, "history")); break;
    case Annotation: add(AnnotationOf, textMember(body, "listener")); break;
    case Evidence: {
        const auto subject = textMember(body, "subject");
        const auto name = textMember(body, "kind");
        add(SelectedDependent, subject);
        if (catalogueEntity(prefix(subject)) && oneOf(name, "claim/1|catalogue-metadata/1|private-metadata/1"))
            add(ContextDependent, subject);
        if (oneOf(name, "chromaprint/1|audio-match/1"))
            add(AudioObservation, subject);
        break;
    }
    case Link: {
        const auto from = textMember(body, "from"), to = textMember(body, "to");
        const auto relation = textMember(body, "relation");
        if (!aliasRelation(relation))
            add(SelectedDependent, from);
        if (relation == "same-listener") {
            add(ListenerAlias, from);
            add(ListenerAlias, to);
        } else if (relation == "same-listen") {
            add(SelectedDependent, from);
            add(SelectedDependent, to);
        } else if (relation == "same-as" && catalogueEntity(prefix(from))) {
            add(ContextDependent, from);
            add(ContextDependent, to);
        } else if (relation == "identified-by") {
            add(ContextDependent, from);
        }
        add(LinkRevision, linkKey(body));
        if (const auto derived = textMember(body, "private_derived"); !derived.empty())
            add(PrivateOrigin, derived);
        break;
    }
    case Ext:
        for (const auto &target : items(member(body, "about")))
            add(ExtensionAbout, asText(target));
        break;
    default: break;
    }
}

void createHoldingIndex(AdapterDatabase &db)
{
    static_assert(static_cast<int>(RecordKind::Release) == 4);
    db.execute(R"sql(
        CREATE TABLE holding_index(
            anchor NOT NULL, role INTEGER NOT NULL, key NOT NULL REFERENCES holdings(key),
            PRIMARY KEY(role,anchor,key)
        ) WITHOUT ROWID;
        CREATE INDEX holding_index_key ON holding_index(key);
        CREATE INDEX source_release_observations ON source_records(id,document) WHERE kind=4;
    )sql");
}

void ensureHoldingIndex(AdapterDatabase &db, TransformContext &context)
{
    if (db.schemaVersion() == 3)
        return;
    AdapterTransaction transaction(db, true);
    // Another opener may have completed the backfill while this connection waited.
    const auto version = db.schemaVersion();
    if (version < 3) {
        if (version == 1)
            createHoldingIndex(db);
        HoldingIndex index(db);
        AdapterQuery records(db, version == 1
            ? "SELECT h.raw FROM holdings h LEFT JOIN identities i ON i.id=h.key "
              "WHERE typeof(h.key)='blob' OR i.kind IN ('history','listen','evidence','link','annotation','ext')"
            : "SELECT h.raw FROM identities i JOIN holdings h ON h.key=i.id "
              "WHERE i.kind='ext' AND i.id NOT GLOB 'ext_*'");
        while (records.next()) {
            context.checkpoint();
            const auto raw = records.bytes(0);
            index.update(decodeNamed(raw, context).first, raw, context);
        }
        db.execute("PRAGMA user_version=3");
    }
    transaction.commit();
}

ExportNames knownPrivateOrigins(AdapterDatabase &db, Carrier carrier, const TransformRecords &records,
    TransformContext &context)
{
    ExportNames derived(&context.memory);
    const auto privateOrigin = static_cast<sqlite3_int64>(HoldingRole::PrivateOrigin);
    AdapterQuery any(db, "SELECT 1 FROM holding_index WHERE role=?1 LIMIT 1");
    any.bind(1, privateOrigin);
    if (!any.next())
        return derived;
    any.reset();
    AdapterQuery found(db, "SELECT 1 FROM holding_index WHERE anchor=?1 AND role=?2 LIMIT 1");
    ExportNames visited(&context.memory);
    const auto check = [&](std::string_view id) {
        if (!id.empty() && visited.emplace(id).second) {
            found.bind(1, id);
            found.bind(2, privateOrigin);
            if (found.next())
                derived.emplace(id);
            found.reset();
        }
    };
    for (const auto &record : records) {
        context.checkpoint();
        const auto [kind, body] = decodeNamed(record.bytes, context);
        check(textMember(body, "id"));
        if (kind == RecordKind::Release)
            releaseTracks(body, [&](const Value &track) { check(textMember(track, "id")); });
        recordReferences(carrier, kind, body, [&](std::string_view id, ReferenceSlot) { check(id); });
    }
    return derived;
}

}
