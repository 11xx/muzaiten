#include "DocumentStructure.h"

#include "CodecError.h"
#include "DocumentTraversal.h"
#include "RecordShape.h"

#include <algorithm>
#include <array>
#include <glib.h>
#include <limits>

namespace muzaiten::musicdata {
namespace {

using enum RecordKind;

constexpr RecordKind mztOrder[]{
    Header, Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File,
    Artwork, Mark, Evidence, Link, Annotation, Occurrence, Former, Version, Revision, Trace,
    Baseline, Proposal, Binding, Ext, Trailer
};
constexpr RecordKind mhmOrder[]{
    Header, Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File,
    Artwork, Mark, History, Listen, Evidence, Link, Annotation, Ext, Trailer
};
constexpr RecordKind mlbOrder[]{
    Header, Artist, Work, ReleaseGroup, Release, Recording, Listing, Connection, File,
    Artwork, Mark, Collection, Member, History, Listen, Evidence, Link, Annotation, Ext, Section, Trailer
};
constexpr RecordKind sectionOrder[]{
    Occurrence, Former, Version, Revision, Trace, Baseline, Proposal, Binding
};

using Counts = std::array<std::uint64_t, static_cast<unsigned>(Count)>;

void require(bool condition, const char *rule)
{
    if (!condition)
        throw CodecError(rule);
}

std::size_t rank(std::span<const RecordKind> order, RecordKind kind)
{
    const auto found = std::ranges::find(order, kind);
    require(found != order.end(), "REC-KIND");
    return static_cast<std::size_t>(found - order.begin());
}

class Ordering {
public:
    explicit Ordering(Carrier kind) : carrier(kind) {}

    void advance(RecordKind kind, const Value &body)
    {
        switch (carrier) {
        case Carrier::Mzt:
            advanceRank(global, rank(mztOrder, kind));
            break;
        case Carrier::Mhm:
            advanceRank(global, rank(mhmOrder, kind));
            break;
        case Carrier::Mlb:
            bundle(kind, body);
            break;
        }
    }

private:
    static void advanceRank(std::size_t &previous, std::size_t current)
    {
        require(current >= previous, "REC-ORDER");
        previous = current;
    }

    void bundle(RecordKind kind, const Value &body)
    {
        if (std::ranges::find(sectionOrder, kind) != std::end(sectionOrder)) {
            require(!playlist.empty() && (!retired || kind == Former), "MLB-SECTION");
            advanceRank(local, rank(sectionOrder, kind));
            return;
        }
        advanceRank(global, rank(mlbOrder, kind));
        if (kind == Section) {
            const auto next = textMember(body, "playlist");
            require(next > playlist, "MLB-SECTION");
            playlist = next;
            const auto *flag = member(body, "retired");
            retired = flag && std::get<bool>(flag->data);
            if (retired) {
                const auto *history = member(body, "history");
                require(!history || std::holds_alternative<std::monostate>(history->data)
                    || isWithheld(*history), "MLB-SECTION");
            }
            local = 0;
        }
    }

    Carrier carrier;
    std::size_t global = 0;
    std::size_t local = 0;
    std::string playlist;
    bool retired = false;
};

void checkTrailer(const Value &body, const Counts &counts, GChecksum *hash)
{
    const auto *map = std::get_if<Value::Map>(&body.data);
    require(map && map->size() == 2, "REC-SCHEMA");
    const auto *declared = member(body, "counts");
    const auto *entries = declared ? std::get_if<Value::Map>(&declared->data) : nullptr;
    require(entries && std::ssize(*entries) == std::ranges::count_if(counts, [](auto n) { return n > 0; }),
            "TRAILER-COUNT");
    for (std::size_t i = 0; i < counts.size(); ++i) {
        if (counts[i] == 0)
            continue;
        const auto *entry = member(*declared, recordName(static_cast<RecordKind>(i)));
        const auto *count = entry ? std::get_if<std::uint64_t>(&entry->data) : nullptr;
        require(count && *count == counts[i], "TRAILER-COUNT");
    }
    const auto *sha = member(body, "sha256");
    const auto *bytes = sha ? std::get_if<Bytes>(&sha->data) : nullptr;
    Digest digest;
    gsize size = digest.size();
    g_checksum_get_digest(hash, digest.data(), &size);
    require(bytes && std::ranges::equal(*bytes, digest), "TRAILER-DIGEST");
}

}

Carrier traverseDocument(std::istream &input, StructureOptions options, RecordVisitor *visitor,
    std::optional<std::uint64_t> *remaining)
try {
    FrameReader reader(input, options.decodedBudget);
    struct BudgetReport {
        FrameReader &reader;
        std::optional<std::uint64_t> *remaining;
        ~BudgetReport() { if (remaining) *remaining = reader.remainingDecodedBudget(); }
    } budget{reader, remaining};
    if (visitor)
        visitor->begin(reader.carrier());
    Ordering ordering(reader.carrier());
    Counts counts{};
    std::unique_ptr<GChecksum, decltype(&g_checksum_free)> hash(g_checksum_new(G_CHECKSUM_SHA256),
                                                               g_checksum_free);
    require(bool(hash), "RESOURCE-REFUSED");
    bool trailer = false;
    while (const auto frame = reader.nextFrame()) {
        auto pending = ByteView(*frame);
        while (!pending.empty()) {
            require(!trailer, "REC-AFTER-TRAILER");
            const auto [record, size] = decodeNextRecord(pending, options.recordValueBudget);
            const auto raw = pending.first(size);
            pending = pending.subspan(raw.size());
            const auto *outer = std::get_if<Value::Map>(&record.data);
            require(outer && outer->size() == 1, "REC-KIND");
            const auto &[name, body] = outer->front();
            const auto kind = recordKind(asText(name));
            if (kind == Trailer) {
                checkTrailer(body, counts, hash.get());
                if (visitor)
                    visitor->record(reader.carrier(), kind, body, raw);
                trailer = true;
                continue;
            }
            if (kind == Header)
                require(counts[static_cast<unsigned>(Header)] == 0, "REC-ORDER");
            checkRecordShape(kind, body, reader.carrier(), options.profile);
            ordering.advance(kind, body);
            if (visitor)
                visitor->record(reader.carrier(), kind, body, raw);
            auto &count = counts[static_cast<unsigned>(kind)];
            require(count != std::numeric_limits<std::uint64_t>::max(), "RESOURCE-REFUSED");
            ++count;
            g_checksum_update(hash.get(), raw.data(), static_cast<gssize>(raw.size()));
        }
    }
    require(trailer, "REC-NO-TRAILER");
    if (visitor) {
        Digest digest;
        gsize size = digest.size();
        g_checksum_get_digest(hash.get(), digest.data(), &size);
        visitor->finish(digest);
    }
    return reader.carrier();
} catch (const std::bad_alloc &) {
    throw CodecError("RESOURCE-REFUSED");
}

Carrier checkDocumentStructure(std::istream &input, StructureOptions options)
{
    return traverseDocument(input, options, nullptr);
}

}
