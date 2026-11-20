#include "domain/CoreViewsInternal.h"

#include "domain/CoreSchema.h"
#include "musicdata/ReaderRules.h"

namespace muzaiten::domain::detail {

using namespace musicdata;

void indexIdentifierLink(const Database &db, RowId key, std::string_view literal)
{
    // A raw candidate may use a registered spelling that differs from the
    // canonical key. Keep normalization separate from the original key.
    if (const auto normalized = normalizeIdentifier(literal, false))
        write(db, "INSERT OR IGNORE INTO identifier_link VALUES(?1,?2)", *normalized, key);
}

void indexIdentifierEvidence(const Database &db, RowId evidence, const Value &body)
{
    constexpr int stated = 0;
    constexpr int resolution = 1;
    const auto insert = [&](std::string_view literal, int kind) {
        if (!literal.empty())
            write(db, "INSERT OR IGNORE INTO identifier_observation VALUES(?1,?2,?3)", literal, evidence,
                static_cast<RowId>(kind));
    };
    const auto kind = textMember(body, "kind");
    const auto *value = member(body, "value");
    if (kind == "authority-resolution/1") {
        insert(text(member(value, "requested")), resolution);
        insert(text(member(value, "resolved")), resolution);
    } else if (oneOf(kind, "catalogue-metadata/1|private-metadata/1")) {
        for (const auto &code : items(member(member(value, "fields"), "identifiers")))
            insert(asText(code), stated);
    }
}

void installViewIndexes(const Database &db)
{
    for (const auto *definition : viewSchema) db.exec(definition);
    Query links(db, "SELECT k,to_term FROM link_key WHERE relation='identified-by'");
    while (links.next())
        indexIdentifierLink(db, links.integer(0), links.text(1));

    // Old installations hold the same immutable evidence bodies. The
    // migration visits only indexable kinds and retains one record at a time.
    for (const auto kind : {"authority-resolution/1", "catalogue-metadata/1", "private-metadata/1"}) {
        Query evidence(db, "SELECT e.rid,r.body FROM evidence e JOIN record r ON r.rid=e.rid WHERE e.kind=?1", kind);
        while (evidence.next())
            indexIdentifierEvidence(db, evidence.integer(0), decodeRecord(evidence.bytes(1), 16 * 1024 * 1024));
    }
}

}
