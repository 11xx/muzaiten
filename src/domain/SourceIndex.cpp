#include "domain/SourceIndexWriter.h"

#include "domain/CoreViewsInternal.h"
#include "musicdata/ReaderRules.h"

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <utility>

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
    std::shared_ptr<const std::set<std::int64_t>> unavailableRoots;
};

std::shared_ptr<const IndexedRecordingSources> SourceIndex::find(std::string_view recording) const
{
    const auto &shard = data->shards[Data::shardFor(recording)];
    if (!shard) return {};
    const auto entry = shard->find(recording);
    return entry != shard->end() ? entry->second : nullptr;
}

std::uint64_t SourceIndex::revision() const { return data->revision; }

bool SourceIndex::rootAvailable(std::int64_t root) const
{
    return root == 0 || !data->unavailableRoots->contains(root);
}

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
    bool scannerManaged, bool bindingManaged, bool adHocManaged)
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
                        AND f.version=p.version), r.absolute_path,p.relative_path,p.root
                    FROM identity i JOIN ops_file_placement p ON p.file_rid=i.rid
                    JOIN ops_file_root r ON r.root=p.root LEFT JOIN ops_file_capture c ON c.file_rid=i.rid
                    WHERE i.public_id=?1)", source.accepted.id);
                if (placement.next()) {
                    const auto root = placement.text(1);
                    address.locator = std::string(root);
                    if (root != "/") address.locator += '/';
                    address.locator += placement.text(2);
                    address.managedPresent = placement.integer(0) != 0;
                    address.scanRoot = placement.integer(3);
                    if (bindingManaged && address.managedPresent == true) {
                        // A checked move or restore uses the admitted capture. Independent
                        // file-to-track and file-to-recording decisions keep their own scope.
                        Query stale(db, R"(SELECT s.target FROM identity i JOIN ops_binding_source s ON s.file_rid=i.rid
                            JOIN link_key k ON k.from_rid=i.rid AND k.relation='file-of' AND k.to_term=s.target
                            WHERE i.public_id=?1 AND NOT EXISTS (
                                SELECT 1 FROM ops_file_capture c JOIN ops_binding_content w ON w.file_rid=c.file_rid
                                WHERE c.file_rid=i.rid AND c.evidence=s.capture_evidence
                                    AND w.version=c.version AND w.whole=s.digest
                            ) AND NOT EXISTS (
                                SELECT 1 FROM link_head h JOIN link l ON l.rid=h.rid
                                WHERE h.k=k.k AND l.state='accepted'
                                    AND NOT EXISTS (SELECT 1 FROM ops_binding_revision own WHERE own.revision=h.rid)
                            ))", source.accepted.id);
                        while (stale.next())
                            std::erase_if(source.accepted.bindings, [&](const auto &binding) {
                                return binding.target == stale.text(0);
                            });
                        if (source.accepted.bindings.empty()) continue;
                    }
                } else if (adHocManaged) {
                    Query adHoc(db, R"(SELECT a.native_path
                        FROM identity i JOIN ops_adhoc_file a ON a.file_rid=i.rid
                        WHERE i.public_id=?1)", source.accepted.id);
                    if (adHoc.next()) {
                        address.locator = std::string(adHoc.text(0));
                        address.managedPresent = true;
                        address.scanRoot = 0;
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
    const bool bindingManaged = Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_binding_source'").next();
    const bool adHocManaged = Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_file'").next();
    std::set<std::string, std::less<>> visited;
    for (const auto &recording : affected.ids) {
        if (visited.contains(recording)) continue;
        CoreView view(db, {{}, cancelled});
        const auto &group = view.sourceGroup(recording);
        visited.insert(group.members.begin(), group.members.end());
        visit(group, indexedSources(db, view, recording, scannerManaged, bindingManaged, adHocManaged));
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
                return value.managedPresent ? pack(value.locator, *value.managedPresent, static_cast<std::uint64_t>(value.scanRoot)) : pack(value.locator);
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
            if (address.size() != 1 && address.size() != 3) invalidProjection();
            LocalSourceAddress local{std::move(field<std::string>(address[0]))};
            if (address.size() == 3) {
                const auto root = field<std::uint64_t>(address[2]);
                if (!std::in_range<RowId>(root)) invalidProjection();
                local.managedPresent = field<bool>(address[1]);
                local.scanRoot = static_cast<RowId>(root);
                if (local.scanRoot == 0 && local.managedPresent != true) invalidProjection();
            }
            indexed.address = std::move(local);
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

void SourceIndexWriter::backfill(const Database &db, const std::function<bool()> &cancelled, bool placementsOnly)
{
    AffectedRecordings affected(db, cancelled);
    const auto sql = placementsOnly ? R"(SELECT k.to_term FROM ops_file_placement p
        CROSS JOIN link_key k ON k.from_rid=p.file_rid WHERE k.relation='file-of' AND k.state=?1)"
        : R"(SELECT DISTINCT to_term FROM link_key WHERE relation IN ('file-of','listing-of') AND state=?1)";
    Query rows(db, sql, static_cast<RowId>(LinkState::Accepted));
    while (rows.next()) affected.target(rows.text(0));
    project(db, affected, cancelled, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
        if (!sources.empty()) persistGroup(db, {group.canonical, std::move(sources), group.members});
    });
    checkCancelled(cancelled);
}

std::optional<IndexedRecordingSources> readSourceGroup(const Database &db, std::string_view canonical)
{
    Query row(db, "SELECT body FROM ops_source_group WHERE canonical=?1", canonical);
    if (!row.next()) return std::nullopt;
    return decodeGroup(canonical, row.bytes(0));
}

void visitSourceGroups(const Database &db, const std::function<void(IndexedRecordingSources)> &visit,
    const std::function<bool()> &cancelled)
{
    Query rows(db, "SELECT canonical,body FROM ops_source_group");
    while (rows.next()) {
        checkCancelled(cancelled);
        visit(decodeGroup(rows.text(0), rows.bytes(1)));
    }
}

void visitManagedLocalSourceGroups(const Database &db, const std::function<void(IndexedRecordingSources)> &visit,
    const std::function<bool()> &cancelled)
{
    if (!Query(db, "SELECT 1 FROM ops_file_placement WHERE present=1 AND pending=0 LIMIT 1").next())
        return;
    const bool hasSameAs = Query(db, "SELECT 1 FROM alias WHERE relation='same-as' LIMIT 1").next();
    // Resolve canonical source groups reachable from present captured local
    // placements so non-present bridged rows are never scanned or decoded.
    const char *sql = hasSameAs ? R"(
        WITH bound_target(to_rid) AS (
            SELECT DISTINCT k.to_rid
            FROM ops_file_root r
            CROSS JOIN ops_file_placement p ON p.root=r.root
            CROSS JOIN link_key k ON k.from_rid=p.file_rid AND k.relation='file-of'
            CROSS JOIN ops_file_capture c ON c.file_rid=p.file_rid
            WHERE p.present=1 AND p.pending=0
              AND k.state=3 AND k.to_rid IS NOT NULL
              AND c.byte_size=p.byte_size
              AND c.mtime_seconds=p.mtime_seconds
              AND c.mtime_nanoseconds IS p.mtime_nanoseconds
              AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root)
              AND NOT EXISTS (SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version)
        ),
        bound_recording(rec_rid) AS (
            SELECT b.to_rid
            FROM bound_target b
            JOIN identity i ON i.rid=b.to_rid
            WHERE i.public_id>='recording_' AND i.public_id<'recording`'
            UNION
            SELECT pr.to_rid
            FROM bound_target b
            LEFT JOIN alias ta ON ta.relation='same-as' AND ta.member_rid=b.to_rid
            LEFT JOIN alias tm ON tm.relation='same-as' AND tm.canon_rid=ta.canon_rid
            JOIN track t ON t.track_rid=COALESCE(tm.member_rid, b.to_rid)
            JOIN link_key pr ON pr.from_rid=t.track_rid AND pr.relation='plays-recording'
                AND pr.state=3 AND pr.to_rid IS NOT NULL
        ),
        canonical_recording(public_id) AS (
            SELECT DISTINCT i.public_id
            FROM bound_recording r
            LEFT JOIN alias ra ON ra.relation='same-as' AND ra.member_rid=r.rec_rid
            JOIN identity i ON i.rid=COALESCE(ra.canon_rid, r.rec_rid)
        )
        SELECT g.canonical, g.body
        FROM canonical_recording cr
        JOIN ops_source_group g ON g.canonical=cr.public_id
        ORDER BY g.canonical
    )" : R"(
        WITH bound_target(to_rid) AS (
            SELECT DISTINCT k.to_rid
            FROM ops_file_root r
            CROSS JOIN ops_file_placement p ON p.root=r.root
            CROSS JOIN link_key k ON k.from_rid=p.file_rid AND k.relation='file-of'
            CROSS JOIN ops_file_capture c ON c.file_rid=p.file_rid
            WHERE p.present=1 AND p.pending=0
              AND k.state=3 AND k.to_rid IS NOT NULL
              AND c.byte_size=p.byte_size
              AND c.mtime_seconds=p.mtime_seconds
              AND c.mtime_nanoseconds IS p.mtime_nanoseconds
              AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root)
              AND NOT EXISTS (SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version)
        ),
        bound_recording(rec_rid) AS (
            SELECT b.to_rid
            FROM bound_target b
            JOIN identity i ON i.rid=b.to_rid
            WHERE i.public_id>='recording_' AND i.public_id<'recording`'
            UNION
            SELECT pr.to_rid
            FROM bound_target b
            JOIN track t ON t.track_rid=b.to_rid
            JOIN link_key pr ON pr.from_rid=t.track_rid AND pr.relation='plays-recording'
                AND pr.state=3 AND pr.to_rid IS NOT NULL
        )
        SELECT g.canonical, g.body
        FROM bound_recording r
        JOIN identity i ON i.rid=r.rec_rid
        JOIN ops_source_group g ON g.canonical=i.public_id
        ORDER BY g.canonical
    )";
    Query rows(db, sql);
    while (rows.next()) {
        checkCancelled(cancelled);
        visit(decodeGroup(rows.text(0), rows.bytes(1)));
    }
}

void SourceIndexWriter::publish(std::shared_ptr<PublishedSources> published, const std::function<bool()> &cancelled)
{
    using Data = SourceIndex::Data;
    auto contents = std::make_shared<Data>();
    std::array<std::shared_ptr<Data::Shard>, Data::shardCount> shards;
    Transaction read(db, false);
    visitSourceGroups(db, [&](IndexedRecordingSources group) {
        auto entry = std::make_shared<const IndexedRecordingSources>(std::move(group));
        for (const auto &member : entry->members) {
            auto &shard = shards[Data::shardFor(member)];
            if (!shard) shard = std::make_shared<Data::Shard>();
            if (prefix(member) != "recording" || !shard->emplace(member, entry).second) invalidProjection();
        }
    }, cancelled);
    std::ranges::move(shards, contents->shards.begin());
    auto unavailable = std::make_shared<std::set<std::int64_t>>();
    Query roots(db, "SELECT root FROM ops_file_root_unavailable");
    while (roots.next()) {
        checkCancelled(cancelled);
        unavailable->insert(roots.integer(0));
    }
    contents->unavailableRoots = std::move(unavailable);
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

    const auto old = output ? output->load() : nullptr;
    std::array<std::shared_ptr<Data::Shard>, Data::shardCount> edits;
    bool changed = old && change.changedFileRoot.has_value();
    if (!affected.ids.empty()) {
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
    }
    std::shared_ptr<const SourceIndex> candidate;
    if (changed) {
        auto contents = std::make_shared<Data>(*old->data);
        ++contents->revision;
        for (std::size_t slot = 0; slot < edits.size(); ++slot)
            if (edits[slot]) contents->shards[slot] = std::move(edits[slot]);
        if (const auto root = change.changedFileRoot) {
            auto unavailable = std::make_shared<std::set<std::int64_t>>(*contents->unavailableRoots);
            if (Query(db, "SELECT 1 FROM ops_file_root_unavailable WHERE root=?1", *root).next())
                unavailable->insert(*root);
            else
                unavailable->erase(*root);
            contents->unavailableRoots = std::move(unavailable);
        }
        candidate.reset(new SourceIndex(std::move(contents)));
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
