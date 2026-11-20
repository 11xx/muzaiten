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

// Work back from changed original endpoints. Alias invalidations include
// members of both sides of any split, including the former canonical ID.
class AffectedRecordings {
public:
    AffectedRecordings(const Database &database, const std::function<bool()> &stop)
        : db(database), cancelled(stop) {}

    void target(std::string_view id)
    {
        checkCancelled();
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
                checkCancelled();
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
    void checkCancelled() const
    {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Source index update cancelled");
    }

    const Database &db;
    std::function<bool()> cancelled;
    std::set<RowId> tracks;
};

bool bindingLink(std::string_view relation)
{
    return relation == "plays-recording" || relation == "listing-of" || relation == "file-of";
}

std::vector<IndexedSource> indexedSources(CoreView &view, std::string_view recording)
{
    std::vector<IndexedSource> result;
    for (auto &accepted : view.recordingSources(recording)) {
        const auto held = view.entity(accepted.id);
        if (!held) fail(CoreErrorCode::Storage, "Accepted source body is missing");
        IndexedSource source{std::move(accepted), LocalSourceAddress{}};
        if (source.accepted.kind == RecordingSourceKind::File) {
            source.address = LocalSourceAddress{std::string(textMember(*held, "locator"))};
        } else {
            const auto instance = textMember(*held, "instance");
            source.address = ListingSourceAddress{std::string(textMember(*held, "service")),
                std::string(textMember(*held, "key")), source.accepted.privateSource,
                instance.empty() ? std::nullopt : std::optional(std::string(instance))};
        }

        result.push_back(std::move(source));
    }
    return result;
}

template<class Visit>
void project(const Database &db, const AffectedRecordings &affected,
    const std::function<bool()> &cancelled, Visit visit)
{
    std::set<std::string, std::less<>> visited;
    for (const auto &recording : affected.ids) {
        if (visited.contains(recording)) continue;
        CoreView view(db, {{}, cancelled});
        const auto &group = view.sourceGroup(recording);
        visited.insert(group.members.begin(), group.members.end());
        visit(group, indexedSources(view, recording));
    }
}

}

SourceIndexWriter::SourceIndexWriter(const Database &database, std::shared_ptr<PublishedSources> published)
    : db(database), output(std::move(published))
{
    Transaction read(db, false);
    AffectedRecordings affected(db, {});
    Query rows(db, R"(SELECT DISTINCT to_term FROM link_key
        WHERE relation IN ('file-of','listing-of') AND state=?1)", static_cast<RowId>(LinkState::Accepted));
    while (rows.next()) affected.target(rows.text(0));

    using Data = SourceIndex::Data;
    auto contents = std::make_shared<Data>();
    std::array<std::shared_ptr<Data::Shard>, Data::shardCount> shards;
    project(db, affected, {}, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
        if (sources.empty()) return;
        auto entry = std::make_shared<const IndexedRecordingSources>(group.canonical, std::move(sources));
        for (const auto &member : group.members) {
            auto &shard = shards[Data::shardFor(member)];
            if (!shard) shard = std::make_shared<Data::Shard>();
            shard->emplace(member, entry);
        }
    });
    std::ranges::move(shards, contents->shards.begin());
    read.commit();
    output->store(std::shared_ptr<const SourceIndex>(new SourceIndex(std::move(contents))));
}

SourceIndexWriter::~SourceIndexWriter() { output->store({}); }

void SourceIndexWriter::commit(Transaction &tx, const CatalogueCommit &change,
    const std::function<bool()> &cancelled)
{
    using Data = SourceIndex::Data;
    AffectedRecordings affected(db, cancelled);
    for (const auto &link : change.invalidation.links)
        if (const auto *endpoint = std::get_if<EntityTarget>(&link.to); endpoint && bindingLink(link.relation))
            affected.target(endpoint->id);
    for (const auto &alias : change.invalidation.aliases)
        if (alias.relation == AliasRelation::SameAs) affected.target(alias.id);
    for (const auto &listing : change.changedListingInstances) affected.listing(listing);

    std::shared_ptr<const SourceIndex> candidate;
    if (!affected.ids.empty()) {
        const auto old = output->load();
        std::array<std::shared_ptr<Data::Shard>, Data::shardCount> edits;
        bool changed = false;
        project(db, affected, cancelled, [&](const AliasGroup &group, std::vector<IndexedSource> sources) {
            Data::Entry fresh;
            if (!sources.empty())
                fresh = std::make_shared<const IndexedRecordingSources>(group.canonical, std::move(sources));
            std::map<const IndexedRecordingSources *, bool> unchanged;
            for (const auto &member : group.members) {
                const auto prior = old->find(member);
                auto [same, inserted] = unchanged.try_emplace(prior.get());
                if (inserted) same->second = prior && fresh ? *prior == *fresh : !prior && !fresh;
                if (same->second) continue;
                changed = true;
                const auto slot = Data::shardFor(member);
                auto &edit = edits[slot];
                if (!edit) {
                    const auto &original = old->data->shards[slot];
                    edit = original ? std::make_shared<Data::Shard>(*original) : std::make_shared<Data::Shard>();
                }
                if (fresh) edit->insert_or_assign(member, fresh);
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

    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Source index update cancelled");
    // Allocate retirement capacity before the commit. Rollback leaves both
    // the published index and its reclamation list intact.
    std::list<std::shared_ptr<const SourceIndex>> replacement;
    if (candidate) replacement.emplace_back();
    tx.commit();
    if (candidate) {
        replacement.front() = output->exchange(std::move(candidate));
        retired.splice(retired.end(), replacement);
    }
    retired.remove_if([](const auto &snapshot) { return snapshot.use_count() == 1; });
}

}
}
