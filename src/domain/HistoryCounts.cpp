#include "domain/HistoryCountsInternal.h"
#include "domain/CoreStore.h"

#include "domain/DomainCoordinator.h"
#include "domain/HistoryCountGraph.h"
#include "domain/HistoryRecords.h"
#include "domain/HistorySchema.h"
#include "domain/PairProtocol.h"

#include <algorithm>

namespace muzaiten::domain {
namespace detail {
namespace {

void checkProjection(const Database &db, const PairedCut &cut)
{
    if (!cut.complete())
        fail(CoreErrorCode::RecoveryRequired, "Listen counts require a complete Core/History cut");
    if (pragma(db, "PRAGMA user_version") < historySchemaVersion)
        fail(CoreErrorCode::MigrationRequired, "Listen counts require the History count schema");
    Query stamp(db, "SELECT sequence,frontier,dirty FROM history_count_cut WHERE singleton=1");
    if (!stamp.next() || stamp.integer(2) || stamp.integer(0) != static_cast<RowId>(cut.applied)
        || stamp.integer(1) != static_cast<RowId>(cut.historyFrontier)
        || pragma(db, "SELECT EXISTS(SELECT 1 FROM history_count_dirty)"))
        fail(CoreErrorCode::RecoveryRequired, "History count index has not reached the paired cut");
}

enum class SingletonBucket : RowId { Counted = 0, Ambiguous = 1, Unbound = 2, Excluded = 3, ExclusionConflict = 4 };

void addSingletonDelta(const Database &db, RowId history, std::string_view raw, Exclusion exclusion, bool ambiguous,
    const std::set<std::string> &targets, RowId direction)
{
    if (exclusion == Exclusion::None && !ambiguous
        && (raw.empty() ? targets.empty() : targets.size() == 1 && *targets.begin() == raw)) return;

    // Empty recording keys hold lineage-wide adjustments.
    const auto add = [&](std::string_view recording, SingletonBucket bucket, RowId change) {
        write(db, R"(INSERT INTO history_count_singleton_delta VALUES(?1,?2,?3,?4)
            ON CONFLICT(history_rid,recording,bucket) DO UPDATE SET entries=entries+excluded.entries)",
            history, recording, static_cast<RowId>(bucket), change);
    };
    add(raw, raw.empty() ? SingletonBucket::Unbound : SingletonBucket::Counted, -direction);
    if (exclusion != Exclusion::None) {
        add({}, exclusion == Exclusion::Excluded ? SingletonBucket::Excluded : SingletonBucket::ExclusionConflict,
            direction);
    } else if (targets.empty()) {
        add({}, SingletonBucket::Unbound, direction);
    } else {
        for (const auto &target : targets)
            add(target, ambiguous ? SingletonBucket::Ambiguous : SingletonBucket::Counted, direction);
    }
}

std::set<std::string> componentTargets(const Database &db, RowId root)
{
    std::set<std::string> targets;
    Query entries(db, "SELECT recording FROM history_count_target WHERE root=?1", root);
    while (entries.next()) targets.emplace(entries.text(0));
    return targets;
}

void retractSingleton(const Database &db, RowId root)
{
    Query prior(db, R"(SELECT l.history_rid,c.singleton_recording,c.exclusion,c.ambiguous
        FROM history_count_component c JOIN history_listen l ON l.rid=c.root
        WHERE c.root=?1 AND c.singleton_recording IS NOT NULL)", root);
    if (prior.next())
        addSingletonDelta(db, prior.integer(0), prior.text(1), static_cast<Exclusion>(prior.integer(2)),
            prior.integer(3) != 0, componentTargets(db, root), -1);
}

void saveComponent(const Database &db, const PlayComponent &component, std::string_view owner, std::string_view neighbourhood)
{
    const auto &first = *component.members.front();
    const auto root = first.rid;
    const bool singleton = component.members.size() == 1;
    const auto raw = singleton ? std::optional<std::string_view>(first.recording) : std::nullopt;
    write(db, "INSERT INTO history_count_component VALUES(?1,?2,?3,?4,?5,?6)", root, owner,
        static_cast<RowId>(component.exclusion), static_cast<RowId>(component.ambiguous), component.rule, raw);
    if (singleton)
        addSingletonDelta(db, first.history, first.recording, component.exclusion, component.ambiguous, component.targets, 1);
    for (const auto *member : component.members)
        write(db, "INSERT INTO history_count_member VALUES(?1,?2,?3)", member->rid, root, neighbourhood);
    for (const auto &target : component.targets)
        write(db, "INSERT INTO history_count_target VALUES(?1,?2)", root, target);
}

class CountView {
public:
    CountView(const CoreStore &core, const Database &store, const CountSelection &selection,
        std::string_view recording, bool whole, const std::function<bool()> &stop)
        : db(store), request(selection), cancelled(stop), graph(core, db, request.trust, stop), bulk(whole)
    {
        checkIdentity(request.listener, "listener");
        if (!recording.empty()) checkIdentity(recording, "recording");
        if (request.policy.empty()) fail(CoreErrorCode::Rejected, "Count qualification policy is empty");
        if (request.histories) {
            if (request.histories->size() > CatalogueBatch::maxRecords)
                fail(CoreErrorCode::ResourceRefused, "Count history selection exceeds the limit");
            for (const auto &id : *request.histories) {
                checkIdentity(id, "history");
                wantedHistories.insert(id);
            }
        }
        owner = &graph.aliases(AliasRelation::SameListener, request.listener);
        if (!recording.empty()) wanted = &graph.aliases(AliasRelation::SameAs, recording);
    }

    void run()
    {
        for (const auto &listener : owner->members) {
            Query lineages(db, R"(SELECT h.rid,i.public_id,COALESCE(n.entries,0) FROM history_lineage h
                JOIN history_identity i USING(rid) LEFT JOIN history_count_lineage n ON n.history_rid=h.rid
                WHERE h.listener_id=?1)", listener);
            while (lineages.next()) {
                checkCancelled(cancelled);
                const bool selected = !request.histories || wantedHistories.erase(std::string(lineages.text(1)));
                const auto size = amount(lineages, 2);
                result.universe += size;
                if (selected) {
                    histories.insert(lineages.integer(0));
                    ordinary(lineages.integer(0), size);
                    if (indexed()) singletons(lineages.integer(0));
                } else {
                    result.buckets.outOfScope += size;
                }
            }
        }
        result.ignoredHistories.assign(wantedHistories.begin(), wantedHistories.end());

        if (indexed()) {
            materialized();
        } else {
            for (const auto &id : graph.seeds(*owner, request.policy != "none")) {
                const auto &entry = *graph.play(id);
                if (graph.members(entry).front() != id) continue;
                adjust(graph.component(entry, request.policy));
            }
        }
        if (!bulk) {
            if (wanted) {
                // The remaining plays have claims only for other recordings.
                auto &buckets = result.buckets;
                buckets.boundElsewhere = result.universe - buckets.counted - buckets.merged - buckets.ambiguousBinding
                    - buckets.unqualified - buckets.unknownQualification - buckets.unbound - buckets.excluded
                    - buckets.exclusionConflict - buckets.outOfScope;
            }
            graph.diagnostics(*owner, request.listener, [&](std::string_view root) {
                return counted.contains(root) || (indexed() && singletonCounted(root));
            }, result);
        }
    }

    RecordingCounts whole()
    {
        RecordingCounts answer{result.universe, {}};
        answer.recordings.reserve(rows.size());
        for (auto &[recording, row] : rows) {
            if (row.counted || row.merged || row.ambiguousBinding || row.unqualified || row.unknownQualification)
                answer.recordings.push_back({recording, row});
        }
        return answer;
    }

    ListenCount result;

private:
    bool indexed() const
    {
        return request.trust.scope == AssertionTrust::Scope::Installation && request.policy == "none";
    }

    static std::uint64_t amount(const Query &row, int index)
    {
        return static_cast<std::uint64_t>(row.integer(index));
    }

    std::uint64_t &unmarked(RecordingBuckets &buckets) const
    {
        return request.policy == "none" ? buckets.counted : buckets.unknownQualification;
    }

    std::uint64_t base(RowId history, std::string_view recording) const
    {
        Query row(db, "SELECT entries FROM history_count_base WHERE history_rid=?1 AND recording=?2", history, recording);
        return row.next() ? amount(row, 0) : 0;
    }

    void ordinary(RowId history, std::uint64_t size)
    {
        if (bulk) {
            Query entries(db, "SELECT recording,entries FROM history_count_base WHERE history_rid=?1 AND recording<>''", history);
            while (entries.next()) {
                checkCancelled(cancelled);
                unmarked(rows[canon(entries.text(0))]) += amount(entries, 1);
            }
        } else if (wanted) {
            const auto unbound = base(history, {});
            std::uint64_t matched = 0;
            for (const auto &id : wanted->members) matched += base(history, id);
            unmarked(result.buckets) += matched;
            result.buckets.unbound += unbound;
        } else {
            unmarked(result.buckets) += size;
        }
    }

    static void addDelta(std::uint64_t &bucket, RowId delta)
    {
        if (delta < 0) bucket -= static_cast<std::uint64_t>(-delta);
        else bucket += static_cast<std::uint64_t>(delta);
    }

    static void recordingDelta(RecordingBuckets &buckets, const Query &row)
    {
        const auto kind = static_cast<SingletonBucket>(row.integer(0));
        addDelta(kind == SingletonBucket::Counted ? buckets.counted : buckets.ambiguousBinding, row.integer(1));
    }

    void singletons(RowId history)
    {
        if (bulk) {
            Query deltas(db, R"(SELECT bucket,entries,recording FROM history_count_singleton_delta
                WHERE history_rid=?1 AND recording<>'')", history);
            while (deltas.next()) {
                checkCancelled(cancelled);
                recordingDelta(rows[canon(deltas.text(2))], deltas);
            }
            return;
        }

        constexpr auto atRecording = R"(SELECT bucket,entries FROM history_count_singleton_delta
            WHERE history_rid=?1 AND recording=?2)";
        auto &buckets = result.buckets;
        Query lineage(db, atRecording, history, std::string_view{});
        while (lineage.next()) {
            const auto kind = static_cast<SingletonBucket>(lineage.integer(0));
            const auto delta = lineage.integer(1);
            if (kind == SingletonBucket::Unbound) {
                if (wanted) addDelta(buckets.unbound, delta);
            } else {
                addDelta(kind == SingletonBucket::Excluded ? buckets.excluded : buckets.exclusionConflict, delta);
                if (!wanted) addDelta(buckets.counted, -delta);
            }
        }
        if (wanted) {
            for (const auto &id : wanted->members) {
                checkCancelled(cancelled);
                Query deltas(db, atRecording, history, id);
                while (deltas.next()) recordingDelta(buckets, deltas);
            }
        }
    }

    bool singletonCounted(std::string_view root)
    {
        Query row(db, R"(SELECT l.history_rid FROM history_identity i JOIN history_count_component c ON c.root=i.rid
            JOIN history_listen l ON l.rid=c.root
            WHERE i.public_id=?1 AND c.singleton_recording IS NOT NULL AND c.exclusion=0
                AND (?2='' OR (c.ambiguous=0 AND EXISTS(
                    SELECT 1 FROM history_count_target t WHERE t.root=c.root AND t.recording=?2
                ))))", root, wanted ? std::string_view(wanted->canonical) : std::string_view{});
        return row.next() && histories.contains(row.integer(0));
    }

    const std::string &canon(std::string_view recording)
    {
        return graph.aliases(AliasRelation::SameAs, recording).canonical;
    }

    void subtractOriginal(std::string_view recording)
    {
        if (bulk) {
            if (!recording.empty()) --unmarked(rows[canon(recording)]);
        } else if (wanted && recording.empty()) {
            --result.buckets.unbound;
        } else if (!wanted || canon(recording) == wanted->canonical) {
            --unmarked(result.buckets);
        }
    }

    void add(RecordingBuckets &buckets, bool ambiguous, unsigned qualification, std::uint64_t size)
    {
        if (ambiguous) buckets.ambiguousBinding += size;
        else if (request.policy != "none" && qualification != 1) {
            (qualification == 2 ? buckets.unqualified : buckets.unknownQualification) += size;
        } else {
            ++buckets.counted;
            buckets.merged += size - 1;
        }
    }

    void contribute(std::string_view root, std::uint64_t size, Exclusion exclusion, bool ambiguous,
        unsigned qualification, const std::set<std::string> &targets, std::string_view rule)
    {
        if (!size) return;
        if (bulk) {
            if (exclusion == Exclusion::None)
                for (const auto &target : targets) add(rows[target], ambiguous, qualification, size);
            return;
        }
        auto &buckets = result.buckets;
        if (exclusion != Exclusion::None) {
            (exclusion == Exclusion::Excluded ? buckets.excluded : buckets.exclusionConflict) += size;
        } else if (wanted && targets.empty()) {
            buckets.unbound += size;
        } else if (!wanted || targets.contains(wanted->canonical)) {
            const auto previous = buckets.counted;
            add(buckets, wanted && ambiguous, qualification, size);
            if (buckets.counted != previous) {
                counted.emplace(root);
                if (size > 1) result.mergedByRule[std::string(rule)] += size - 1;
            }
        }
    }

    void adjust(const PlayComponent &component)
    {
        std::uint64_t size = 0;
        for (const auto *entry : component.members) {
            if (!histories.contains(entry->history)) continue;
            subtractOriginal(entry->recording);
            ++size;
        }
        contribute(component.members.front()->id, size, component.exclusion, component.ambiguous,
            component.qualification, component.targets, component.rule);
    }

    void materialized()
    {
        Query components(db, R"(SELECT c.root,l.public_id,c.exclusion,c.ambiguous,c.rule
            FROM history_count_component c JOIN history_listen l ON l.rid=c.root
            WHERE c.listener=?1 AND c.singleton_recording IS NULL)", owner->canonical);
        while (components.next()) {
            checkCancelled(cancelled);
            const auto root = components.integer(0);
            Query members(db, R"(SELECT l.history_rid,l.recording_id FROM history_count_member m
                JOIN history_listen l USING(rid) WHERE m.root=?1)", root);
            std::uint64_t size = 0;
            while (members.next()) {
                checkCancelled(cancelled);
                if (!histories.contains(members.integer(0))) continue;
                subtractOriginal(members.text(1));
                ++size;
            }
            if (!size) continue;
            const auto targets = bulk || wanted ? componentTargets(db, root) : std::set<std::string>{};
            contribute(components.text(1), size, static_cast<Exclusion>(components.integer(2)),
                components.integer(3) != 0, 0, targets, components.text(4));
        }
    }

    const Database &db;
    const CountSelection &request;
    const std::function<bool()> &cancelled;
    HistoryCountGraph graph;
    const AliasGroup *owner, *wanted = nullptr;
    bool bulk;
    std::set<RowId> histories;
    std::set<std::string> wantedHistories;
    std::set<std::string, std::less<>> counted;
    std::map<std::string, RecordingBuckets> rows;
};

}

void refreshHistoryCounts(const Database &db, std::uint64_t sequence,
    const std::function<bool()> &cancelled, const std::function<CoreStore()> &openCore)
{
    constexpr RowId kRetainDirtyTail = 1024;
    const auto frontier = static_cast<RowId>(historyFrontier(db));
    const auto position = static_cast<RowId>(sequence);
    RowId previous;
    bool rebuild;
    bool pruneDirty = false;
    {
        Query cut(db, "SELECT sequence,frontier,dirty FROM history_count_cut WHERE singleton=1");
        if (!cut.next() || cut.integer(0) > position || cut.integer(1) > frontier)
            fail(CoreErrorCode::RecoveryRequired, "Invalid History count index position");
        previous = cut.integer(0);
        rebuild = cut.integer(2) != 0;
        if (position > kRetainDirtyTail) {
            pruneDirty = Query(db, "SELECT 1 FROM ops_dirty_listen WHERE seq<=?1 LIMIT 1",
                position - kRetainDirtyTail).next();
        }
        if (!rebuild && !pruneDirty && previous == position && cut.integer(1) == frontier
            && !pragma(db, "SELECT EXISTS(SELECT 1 FROM history_count_dirty)")) return;
    }
    Transaction tx(db);
    std::set<std::string> seeds;
    if (!rebuild) {
        const auto collect = [&](Query &rows) {
            while (rows.next()) {
                checkCancelled(cancelled);
                seeds.emplace(rows.text(0));
            }
        };
        Query own(db, "SELECT listen FROM history_count_dirty");
        collect(own);
        if (previous != position) {
            Query paired(db, R"(SELECT l.public_id FROM history_count_member m
                CROSS JOIN history_listen l USING(rid) CROSS JOIN ops_dirty_listen d ON d.listen_id=l.public_id
                WHERE d.seq>?1 AND d.seq<=?2)", previous, position);
            collect(paired);
        }
    }
    if (rebuild || !seeds.empty()) {
        const auto core = openCore();
        HistoryCountGraph graph(core, db, {}, cancelled);
        if (rebuild) {
            seeds.insert_range(graph.seeds(false));
            db.exec("DELETE FROM history_count_singleton_delta");
            db.exec("DELETE FROM history_count_link");
            db.exec("DELETE FROM history_count_target");
            db.exec("DELETE FROM history_count_member");
            db.exec("DELETE FROM history_count_component");
        } else {
            // Follow old and new accepted neighbourhoods, including those
            // whose effective component dissolved under a negative key.
            std::vector<std::string> pending(seeds.begin(), seeds.end());
            std::set<RowId> oldRoots;
            std::set<std::string> oldGroups, newGroups;
            while (!pending.empty()) {
                checkCancelled(cancelled);
                auto id = std::move(pending.back());
                pending.pop_back();
                const auto *entry = graph.play(id);
                if (!entry) continue;
                const auto enqueue = [&](std::string_view member) {
                    if (const auto [it, inserted] = seeds.emplace(member); inserted) pending.push_back(*it);
                };
                Query old(db, "SELECT neighbourhood FROM history_count_member WHERE rid=?1", entry->rid);
                if (old.next() && oldGroups.emplace(old.text(0)).second) {
                    Query previousMembers(db, R"(SELECT m.root,l.public_id FROM history_count_member m
                        JOIN history_listen l USING(rid) WHERE m.neighbourhood=?1)", old.text(0));
                    while (previousMembers.next()) {
                        checkCancelled(cancelled);
                        oldRoots.insert(previousMembers.integer(0));
                        enqueue(previousMembers.text(1));
                    }
                }
                const auto &neighbours = graph.neighbourhood(*entry);
                if (newGroups.insert(neighbours.front()).second)
                    for (const auto &member : neighbours) enqueue(member);
            }
            for (const auto root : oldRoots) {
                checkCancelled(cancelled);
                retractSingleton(db, root);
                write(db, "DELETE FROM history_count_target WHERE root=?1", root);
                write(db, "DELETE FROM history_count_member WHERE root=?1", root);
                write(db, "DELETE FROM history_count_component WHERE root=?1", root);
            }
        }
        for (const auto &id : seeds) {
            const auto *entry = graph.play(id);
            if (!entry || entry->listener.empty() || graph.members(*entry).front() != id) continue;
            saveComponent(db, graph.component(*entry, "none"),
                graph.aliases(AliasRelation::SameListener, entry->listener).canonical,
                graph.neighbourhood(*entry).front());
        }
        graph.saveLinks();
    }
    db.exec("DELETE FROM history_count_dirty");
    if (position > kRetainDirtyTail) {
        write(db, "DELETE FROM ops_dirty_listen WHERE seq<=?1", position - kRetainDirtyTail);
    }
    write(db, "UPDATE history_count_cut SET sequence=?1,frontier=?2,dirty=0 WHERE singleton=1", position, frontier);
    checkCancelled(cancelled);
    tx.commit();
}

}

CoreResult<ListenBinding> PairedRead::binding(std::string_view listen, const CoreViewOptions &options) const
{
    using namespace detail;
    return storeResult([&] {
        const auto &db = PairProtocol::sql(history);
        checkProjection(db, cut);
        checkIdentity(listen, "listen");
        HistoryCountGraph graph(core, db, options.trust, options.cancelled);
        const auto *entry = graph.play(listen);
        if (!entry) fail(CoreErrorCode::Unheld, "Listen binding requires a held listen");
        return graph.binding(*entry);
    });
}

CoreResult<ListenCount> PairedRead::count(const CountSelection &selection, std::string_view recording,
    const std::function<bool()> &cancelled) const
{
    using namespace detail;
    return storeResult([&] {
        const auto &db = PairProtocol::sql(history);
        checkProjection(db, cut);
        CountView view(core, db, selection, recording, false, cancelled);
        view.run();
        return std::move(view.result);
    });
}

CoreResult<RecordingCounts> PairedRead::recordingCounts(const CountSelection &selection,
    const std::function<bool()> &cancelled) const
{
    using namespace detail;
    return storeResult([&] {
        const auto &db = PairProtocol::sql(history);
        checkProjection(db, cut);
        CountView view(core, db, selection, {}, true, cancelled);
        view.run();
        return view.whole();
    });
}

}
