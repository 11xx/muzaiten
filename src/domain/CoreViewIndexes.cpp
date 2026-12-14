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

void indexArtworkEvidence(const Database &db, RowId evidence, RowId artworkRid, const Value &body)
{
    const auto kind = textMember(body, "kind");
    if (kind != "catalogue-image/1" && kind != "private-image/1") return;
    const auto *value = member(body, "value");
    if (!value) return;
    const auto *sha256 = get<Bytes>(member(value, "sha256"));
    if (!sha256 || sha256->size() != 32) return;

    const auto *widthVal = get<std::uint64_t>(member(value, "width"));
    const auto *heightVal = get<std::uint64_t>(member(value, "height"));
    const RowId width = widthVal ? static_cast<RowId>(*widthVal) : 0;
    const RowId height = heightVal ? static_cast<RowId>(*heightVal) : 0;

    const auto *sigs = member(value, "signatures");
    const auto *pdq2 = get<Bytes>(member(sigs, "pdq/2"));
    const auto *placeholder = get<Bytes>(member(sigs, "placeholder/1"));
    const auto *palette = get<Bytes>(member(sigs, "palette/1"));

    std::string_view sourceKind = "private";
    if (kind == "catalogue-image/1") {
        sourceKind = "catalogue";
    } else if (const auto *src = member(value, "source")) {
        if (member(src, "embedded")) sourceKind = "embedded";
        else if (member(src, "sidecar")) sourceKind = "sidecar";
        else if (member(src, "account")) sourceKind = "account";
        else if (member(src, "url")) sourceKind = "url";
    }

    RowId updatedAt = 0;
    if (const auto *at = member(body, "at")) {
        if (const auto *u = get<std::uint64_t>(at)) updatedAt = static_cast<RowId>(*u);
        else if (const auto *neg = get<Negative>(at)) updatedAt = -1 - static_cast<RowId>(neg->argument);
    }

    const std::optional<ByteView> pdqView = (pdq2 && pdq2->size() == 33) ? std::optional<ByteView>(*pdq2) : std::nullopt;
    const std::optional<ByteView> placeholderView =
        (placeholder && !placeholder->empty()) ? std::optional<ByteView>(*placeholder) : std::nullopt;
    const std::optional<ByteView> paletteView =
        (palette && !palette->empty()) ? std::optional<ByteView>(*palette) : std::nullopt;

    write(db, R"(INSERT OR REPLACE INTO ops_artwork_index(
        evidence_rid,artwork_rid,sha256,width,height,pdq2,placeholder,palette,source_kind,updated_at)
        VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10))",
        evidence, artworkRid, ByteView(*sha256), width, height,
        pdqView, placeholderView, paletteView, sourceKind, updatedAt);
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
