#include "domain/SourceIndexWriter.h"

#include "domain/CoreViewsInternal.h"
#include "musicdata/ReaderRules.h"

#include <algorithm>
#include <array>
#include <map>

namespace muzaiten::domain {

struct SourceIndex::Data {
    using Entry = std::shared_ptr<const IndexedRecordingSources>;
    using Shard = std::map<std::string, Entry, std::less<>>;

    static constexpr std::size_t shardCount = 256;
    static std::size_t shardFor(std::string_view id)
    {
        return std::hash<std::string_view>{}(id) % shardCount;
    }

    std::uint64_t revision = 0;
    std::array<std::shared_ptr<const Shard>, shardCount> shards;
};

std::shared_ptr<const IndexedRecordingSources> SourceIndex::find(std::string_view recording) const
{
    const auto &shard = data->shards[Data::shardFor(recording)];
    if (!shard) return {};
    const auto entry = shard->find(recording);
    return entry != shard->end() ? entry->second : nullptr;
}

std::uint64_t SourceIndex::revision() const { return data->revision; }

namespace detail {
namespace {

using namespace musicdata;

void checkCancelled(const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Source index update cancelled");
}

// Work back from changed original endpoints. Alias invalidations include
// members of both sides of any split, including the former canonical ID.
class AffectedRecordings {
public:
    AffectedRecordings(const Database &database, const std::function<bool()> &stop)
        : db(database), cancelled(stop) {}

    void target(std::string_view id)
    {
        checkCancelled(cancelled);
        const auto kind = prefix(id);
        if (kind == "recording") {
            ids.emplace(id);
        } else if (kind == "track") {
            const auto row = identityRow(db, id);
            if (!row) return;
            Query canonical(db, "SELECT canon_rid FROM alias WHERE relation='same-as' AND member_rid=?1", *row);
            const auto root = canonical.next() ? canonical.integer(0) : *row;
            if (!tracks.insert(root).second) return;

            Query recordings(db, R"(SELECT i.public_id FROM (
                SELECT ?1 AS rid UNION SELECT member_rid FROM alias WHERE relation='same-as' AND canon_rid=?1
            ) AS member CROSS JOIN link_key k ON k.from_rid=member.rid
            JOIN identity i ON i.rid=k.to_rid WHERE k.relation='plays-recording' AND k.state=?2)",
                root, static_cast<RowId>(LinkState::Accepted));
            while (recordings.next()) {
                checkCancelled(cancelled);
                ids.emplace(recordings.text(0));
            }
        }
    }

    void listing(std::string_view id)
    {
        Query rows(db, R"(SELECT k.to_term FROM identity i CROSS JOIN link_key k ON k.from_rid=i.rid
            WHERE i.public_id=?1 AND k.relation='listing-of' AND k.state=?2)",
            id, static_cast<RowId>(LinkState::Accepted));
        while (rows.next()) target(rows.text(0));
    }

    std::set<std::string, std::less<>> ids;

private:
    const Database &db;
    std::function<bool()> cancelled;
    std::set<RowId> tracks;
};

bool bindingLink(std::string_view relation)
{
    return relation == "plays-recording" || relation == "listing-of" || relation == "file-of";
}

std::vector<IndexedSource> indexedSources(const Database &db, CoreView &view, std::string_view recording,
    bool scannerManaged)
{
    std::vector<IndexedSource> result;
    for (auto &accepted : view.recordingSources(recording)) {
        const auto held = view.entity(accepted.id);
        if (!held) fail(CoreErrorCode::Storage, "Accepted source body is missing");
        IndexedSource source{std::move(accepted), LocalSourceAddress{}};
        if (source.accepted.kind == RecordingSourceKind::File) {
            LocalSourceAddress address{std::string(textMember(*held, "locator"))};
            if (scannerManaged) {
                Query placement(db, R"(SELECT p.present=1 AND p.pending=0 AND c.file_rid IS NOT NULL
                    AND p.byte_size=c.byte_size AND p.mtime_seconds=c.mtime_seconds
                    AND p.mtime_nanoseconds IS c.mtime_nanoseconds
                    AND NOT EXISTS (SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid
                        AND f.version=p.version), c.recording,c.track,r.absolute_path,p.relative_path
                    FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid
                    JOIN ops_file_root r ON r.root=p.root LEFT JOIN ops_file_capture c ON c.file_rid=i.rid
                    WHERE i.public_id=?1)", source.accepted.id);
                if (placement.next()) {
                    const auto root = placement.text(3);
                    address.locator = std::string(root);
                    if (root != "/") address.locator += '/';
                    address.locator += placement.text(4);
                    address.managedPresent = placement.integer(0) != 0;
                    if (!placement.null(1)) {
                        const auto bound = placement.text(1);
                        const auto slot = placement.text(2);
                        std::erase_if(source.accepted.bindings, [&](const auto &binding) {
                            return binding.target != bound && binding.target != slot;
                        });
                        if (source.accepted.bindings.empty()) continue;
                    }
                }
            }
            source.address = std::move(address);
        } else {
            const auto *instance = get<std::string>(member(*held, "instance"));
            source.address = ListingSourceAddress{std::string(textMember(*held, "service")),
                std::string(textMember(*held, "key")), source.accepted.privateSource,
                instance ? std::optional(*instance) : std::nullopt};
        }

        result.push_back(std::move(source));
    }
    return result;
}

template<class Visit>
void project(const Database &db, const AffectedRecordings &affected,
    const std::function<bool()> &cancelled, Visit visit)
{
    const bool scannerManaged = Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_file_capture'").next();
    std::set<std::string, std::less<>> visited;
    for (const auto &recording : affected.ids) {
        if (visited.contains(recording)) continue;
        CoreView view(db, {{}, cancelled});
        const auto &group = view.sourceGroup(recording);
        visited.insert(group.members.begin(), group.members.end());
        visit(group, indexedSources(db, view, recording, scannerManaged));
    }
}

template<class... Field>
Value pack(Field... field)
{
    Value::Array array;
    array.reserve(sizeof...(Field));
    (array.emplace_back(std::move(field)), ...);
    return {std::move(array)};
}

template<class Range, class Encode>
Value::Array encodeArray(const Range &range, Encode encode)
{
    Value::Array array;
    array.reserve(range.size());
    for (const auto &item : range) array.push_back(encode(item));
    return array;
}

Value::Array strings(const std::vector<std::string> &values)
{
    return encodeArray(values, [](const auto &value) { return Value{value}; });
}

Value optionalString(const std::optional<std::string> &value)
{
    return value ? Value{*value} : Value{};
}

// A row owns one group's members and ordered sources. The concrete bindings
// keep both sets of witness IDs and the original edition coordinate.
Bytes encodeGroup(const IndexedRecordingSources &entry)
{
    auto sources = encodeArray(entry.sources, [](const IndexedSource &source) {
        auto address = std::visit([](const auto &value) {
            if constexpr (std::is_same_v<std::decay_t<decltype(value)>, LocalSourceAddress>)
                return value.managedPresent ? pack(value.locator, *value.managedPresent) : pack(value.locator);
            else
                return pack(value.service, value.key, value.accountScoped, optionalString(value.instance));
        }, source.address);
        auto bindings = encodeArray(source.accepted.bindings, [](const SourceBinding &bind) {
            return pack(bind.target, strings(bind.links), strings(bind.playsRecording), optionalString(bind.release));
        });
        return pack(source.accepted.id, std::move(address), std::move(bindings));
    });
    return encodeRecord(pack(strings(entry.members), std::move(sources)));
}

[[noreturn]] void invalidProjection()
{
    fail(CoreErrorCode::Storage, "Invalid persisted source group");
}

template<class T>
T &field(Value &value)
{
    if (auto *typed = std::get_if<T>(&value.data)) return *typed;
    invalidProjection();
}

Value::Array &fields(Value &value, std::size_t size)
{
    auto &array = field<Value::Array>(value);
    if (array.size() != size) invalidProjection();
    return array;
}

std::vector<std::string> readStrings(Value &value)
{
    auto &array = field<Value::Array>(value);
    std::vector<std::string> result;
    result.reserve(array.size());
    for (auto &item : array) result.push_back(std::move(field<std::string>(item)));
    return result;
}

std::optional<std::string> readOptionalString(Value &value)
{
    if (std::holds_alternative<std::monostate>(value.data)) return {};
    return std::move(field<std::string>(value));
}

IndexedRecordingSources decodeGroup(std::string_view canonical, ByteView bytes)
{
    Value value;
    try {
        value = decodeRecord(bytes);
    } catch (const CodecError &) {
        invalidProjection();
    }
    auto &group = fields(value, 2);
    IndexedRecordingSources entry{std::string(canonical), {}, readStrings(group[0])};
    if (!std::ranges::is_sorted(entry.members) || !std::ranges::binary_search(entry.members, canonical))
        invalidProjection();

    auto &sources = field<Value::Array>(group[1]);
    if (sources.empty()) invalidProjection();
    entry.sources.reserve(sources.size());
    for (auto &item : sources) {
        auto &source = fields(item, 3);
        auto &id = field<std::string>(source[0]);
        if (!entry.sources.empty() && entry.sources.back().accepted.id >= id) invalidProjection();
        const bool file = prefix(id) == "file";
        IndexedSource indexed{{std::move(id), RecordingSourceKind::File, true, {}}, LocalSourceAddress{}};
        if (file) {
            auto &address = field<Value::Array>(source[1]);
            if (address.empty() || address.size() > 2) invalidProjection();
            indexed.address = LocalSourceAddress{std::move(field<std::string>(address[0])),
                address.size() == 2 ? std::optional(field<bool>(address[1])) : std::nullopt};
        } else {
            if (prefix(indexed.accepted.id) != "listing") invalidProjection();
            auto &address = fields(source[1], 4);
            indexed.accepted.kind = RecordingSourceKind::Listing;
            indexed.accepted.privateSource = field<bool>(address[2]);
            indexed.address = ListingSourceAddress{std::move(field<std::string>(address[0])),
                std::move(field<std::string>(address[1])), indexed.accepted.privateSource, readOptionalString(address[3])};
        }
        auto &bindings = field<Value::Array>(source[2]);
        if (bindings.empty()) invalidProjection();
        indexed.accepted.bindings.reserve(bindings.size());
        for (auto &binding : bindings) {
            auto &bind = fields(binding, 4);
            indexed.accepted.bindings.push_back({std::move(field<std::string>(bind[0])),
                readStrings(bind[1]), readStrings(bind[2]), readOptionalString(bind[3])});
        }
        entry.sources.push_back(std::move(indexed));
    }
    return entry;
}

void persistGroup(const Database &db, const IndexedRecordingSources &entry)
{
    write(db, R"(INSERT INTO ops_source_group VALUES(?1,?2)
        ON CONFLICT(canonical) DO UPDATE SET body=excluded.body WHERE body!=excluded.body)",
        entry.canonical, ByteView(encodeGroup(entry)));
}

void eraseGroup(const Database &db, std::string_view canonical)
{
    write(db, "DELETE FROM ops_source_group WHERE canonical=?1", canonical);
}

}

void SourceIndexWriter::backfill(const Database &db, const std::function<bool()> &cancelled)
{
    AffectedRecordings affected(db, cancelled);
    Query rows(db, R"(SELECT DISTINCT to_term FROM link_key
        WHERE relation IN ('file-of','listing-of') AND state=?1)", static_cast<RowId>(LinkState::Accepted));
    while (rows.next()) affected.target(rows.text(0));
    project(db, affected, cancelled, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
        if (!sources.empty()) persistGroup(db, {group.canonical, std::move(sources), group.members});
    });
    checkCancelled(cancelled);
}

void SourceIndexWriter::publish(std::shared_ptr<PublishedSources> published, const std::function<bool()> &cancelled)
{
    using Data = SourceIndex::Data;
    auto contents = std::make_shared<Data>();
    std::array<std::shared_ptr<Data::Shard>, Data::shardCount> shards;
    Transaction read(db, false);
    Query rows(db, "SELECT canonical,body FROM ops_source_group");
    while (rows.next()) {
        checkCancelled(cancelled);
        auto entry = std::make_shared<const IndexedRecordingSources>(decodeGroup(rows.text(0), rows.bytes(1)));
        for (const auto &member : entry->members) {
            auto &shard = shards[Data::shardFor(member)];
            if (!shard) shard = std::make_shared<Data::Shard>();
            if (prefix(member) != "recording" || !shard->emplace(member, entry).second) invalidProjection();
        }
    }
    std::ranges::move(shards, contents->shards.begin());
    read.commit();
    checkCancelled(cancelled);
    output = std::move(published);
    output->store(std::shared_ptr<const SourceIndex>(new SourceIndex(std::move(contents))));
}

SourceIndexWriter::~SourceIndexWriter()
{
    if (output) output->store({});
}

void SourceIndexWriter::commit(Transaction &tx, const CatalogueCommit &change,
    const std::function<bool()> &cancelled, const std::function<void()> &beforeCommit)
{
    using Data = SourceIndex::Data;
    AffectedRecordings affected(db, cancelled);
    for (const auto &link : change.invalidation.links)
        if (const auto *endpoint = std::get_if<EntityTarget>(&link.to); endpoint && bindingLink(link.relation))
            affected.target(endpoint->id);
    for (const auto &alias : change.invalidation.aliases)
        if (alias.relation == AliasRelation::SameAs) affected.target(alias.id);
    for (const auto &listing : change.changedListingInstances) affected.listing(listing);
    for (const auto &file : change.changedLocalFiles) {
        Query targets(db, R"(SELECT k.to_term FROM identity i CROSS JOIN link_key k
            WHERE i.public_id=?1 AND k.from_rid=i.rid AND k.relation='file-of' AND k.state=3)", file);
        while (targets.next()) affected.target(targets.text(0));
    }

    std::shared_ptr<const SourceIndex> candidate;
    if (!affected.ids.empty()) {
        const auto old = output ? output->load() : nullptr;
        std::array<std::shared_ptr<Data::Shard>, Data::shardCount> edits;
        bool changed = false;
        project(db, affected, cancelled, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
            IndexedRecordingSources fresh{group.canonical, std::move(sources), group.members};
            const auto previous = old ? old->find(group.canonical) : nullptr;
            if (previous && *previous == fresh) return;

            const bool hasSources = !fresh.sources.empty();
            if (hasSources) persistGroup(db, fresh);
            const Data::Entry entry = old && hasSources
                ? std::make_shared<const IndexedRecordingSources>(std::move(fresh)) : nullptr;
            for (const auto &member : group.members) {
                checkCancelled(cancelled);
                const auto prior = old ? old->find(member) : nullptr;
                if ((member != group.canonical || !hasSources)
                    && (!old || (prior && prior->canonical == member)))
                    eraseGroup(db, member);
                if (!old || (!prior && !entry)) continue;
                changed = true;
                const auto slot = Data::shardFor(member);
                auto &edit = edits[slot];
                if (!edit) {
                    const auto &original = old->data->shards[slot];
                    edit = original ? std::make_shared<Data::Shard>(*original) : std::make_shared<Data::Shard>();
                }
                if (entry) edit->insert_or_assign(member, entry);
                else edit->erase(member);
            }
        });
        if (changed) {
            auto contents = std::make_shared<Data>(*old->data);
            ++contents->revision;
            for (std::size_t slot = 0; slot < edits.size(); ++slot)
                if (edits[slot]) contents->shards[slot] = std::move(edits[slot]);
            candidate.reset(new SourceIndex(std::move(contents)));
        }
    }

    checkCancelled(cancelled);
    // Allocate retirement capacity before the commit. Rollback leaves both
    // the published index and its reclamation list intact.
    std::list<std::shared_ptr<const SourceIndex>> replacement;
    if (candidate) replacement.emplace_back();
    if (beforeCommit) beforeCommit();
    checkCancelled(cancelled);
    tx.commit();
    if (candidate) {
        replacement.front() = output->exchange(std::move(candidate));
        retired.splice(retired.end(), replacement);
    }
    retired.remove_if([](const auto &snapshot) { return snapshot.use_count() == 1; });
}

}
}
