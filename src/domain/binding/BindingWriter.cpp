#include "domain/binding/BindingWriter.h"

#include "domain/CoreViewsInternal.h"
#include "domain/FilePlacementsSql.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalFileBinding.h"
#include "domain/binding/LocalBindingRestore.h"
#include "domain/binding/PlayedRecordings.h"
#include "core/MetadataBlob.h"
#include "core/ScanReadWitness.h"
#include "core/StereoWave.h"
#include "domain/binding/RecordingBinding.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "native/Utf8.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Utf8.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <linux/openat2.h>
#include <map>
#include <ranges>
#include <set>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using namespace binding;
constexpr std::string_view recordingNamespace = "musicbrainz-recording";
constexpr std::string_view fileJob = "file";
constexpr std::string_view bucketJob = "recording";
constexpr std::size_t bindingWorkPage = 128;

void enqueue(const Database &db, std::string_view scope, std::string_view key)
{
    write(db, R"(INSERT INTO ops_binding_work(scope,subject,pending,reason) VALUES(?1,?2,1,'pending')
        ON CONFLICT(scope,subject) DO UPDATE SET pending=1,reason='pending' WHERE pending<>1)", scope, key);
}

// Each page settles proven no-effects and stages jobs with proposed effects.
// Withheld jobs stay visible and are reconsidered after a changed input.
enum class Work : RowId { Settled, Queued, Staged, Withheld };

void mark(const Database &db, std::string_view scope, std::string_view key, Work state, std::string_view reason)
{
    write(db, R"(UPDATE ops_binding_work SET pending=?3,reason=?4 WHERE scope=?1 AND subject=?2
        AND (pending<>?3 OR reason<>?4))", scope, key, static_cast<RowId>(state), reason);
}

struct Action {
    std::string_view rule;
    std::string subject;
    LinkKey key;
    std::vector<std::string> parents;
    std::vector<std::string> cites;
    bool accept;
    std::optional<RowId> scannerFile = {};
};

std::string_view endpoint(const LinkKey &key)
{
    if (const auto *entity = std::get_if<EntityTarget>(&key.to)) return entity->id;
    return std::get<LiteralTarget>(key.to).text;
}

std::vector<GraphHead> heads(const Database &db, const LinkKey &key, GraphBudget &budget)
{
    const auto coordinate = exactLinkKey(db, key);
    return coordinate ? storedHeads(db, {RecordKind::Link, *coordinate}, budget) : std::vector<GraphHead>{};
}

bool owned(const Database &db, std::string_view rule, std::string_view subject, RowId revision)
{
    return Query(db, R"(SELECT 1 FROM ops_binding_revision
        WHERE revision=?1 AND rule=?2 AND subject=?3)", revision, rule, subject).next();
}

// A new acceptance may replace our own withdrawal. A withdrawal cannot
// introduce a live negative beside an independently accepted head.
std::optional<Action> action(const Database &db, std::string_view rule, std::string_view subject,
    const LinkKey &key, bool accept, std::vector<std::string> cites, GraphBudget &budget)
{
    Action result{rule, std::string(subject), key, {}, std::move(cites), accept};
    bool accepted = false;
    bool independent = false;
    for (const auto &head : heads(db, key, budget)) {
        if (head.state == "accepted") {
            accepted = true;
            independent |= !owned(db, rule, subject, head.row);
        }
        if (owned(db, rule, subject, head.row))
            result.parents.push_back(head.id);
        else if (accept && head.state != "candidate" && head.state != "accepted")
            return {};
    }
    if (accept ? accepted : independent || !accepted || result.parents.empty()) return {};
    std::ranges::sort(result.parents);
    std::ranges::sort(result.cites);
    auto duplicateCites = std::ranges::unique(result.cites);
    result.cites.erase(duplicateCites.begin(), duplicateCites.end());
    return result;
}

std::vector<std::string> ownedAccepted(const Database &db, std::string_view rule, std::string_view subject)
{
    Query rows(db, R"(SELECT i.public_id FROM ops_binding_revision own
        JOIN link_head h ON h.rid=own.revision JOIN link l ON l.rid=h.rid
        JOIN identity i ON i.rid=l.rid WHERE own.rule=?1 AND own.subject=?2 AND l.state='accepted'
        LIMIT ?3)", rule, subject, static_cast<RowId>(maxBucketEntries + 1));
    std::vector<std::string> result;
    while (rows.next()) result.emplace_back(rows.text(0));
    return result;
}

Value identifiers(std::span<const std::string> ids)
{
    Value::Array terms;
    for (const auto &id : ids) terms.push_back(stringValue(id));
    return {std::move(terms)};
}

std::vector<std::string> emitActions(const Database &db, std::string_view command, std::span<const Action> actions,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    const auto installation = readInstallation(db);
    commit = {installation.frontier, false, {}, {}};
    commit.changedReleases.emplace();
    if (actions.empty()) return {};
    std::vector<Bytes> bodies;
    std::vector<std::string> revisions;
    const auto at = static_cast<std::uint64_t>(std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()));
    for (const auto &item : actions) {
        auto body = object();
        revisions.push_back(TypeId::mint("link").format());
        for (const auto &[key, value] : {std::pair{"id", std::string_view(revisions.back())},
                 {"origin", std::string_view(installation.writerOrigin)}, {"from", std::string_view(item.key.from)},
                 {"to", endpoint(item.key)}, {"relation", std::string_view(item.key.relation)}, {"rule", item.rule},
                 {"state", std::string_view(item.accept ? "accepted" : "retracted")}})
            setMember(body, key, stringValue(value));
        setMember(body, "at", Value{at});
        setMember(body, "supersedes", identifiers(item.parents));
        if (!item.cites.empty()) setMember(body, "cites", identifiers(item.cites));
        bodies.push_back(encodeRecord(body));
    }
    std::vector<CatalogueRecord> records;
    for (const auto &body : bodies) records.push_back({RecordKind::Link, body});
    commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    for (std::size_t i = 0; i < actions.size(); ++i) {
        const auto revision = *identityRow(db, revisions[i]);
        const auto &action = actions[i];
        write(db, "INSERT INTO ops_binding_revision VALUES(?1,?2,?3,?4)",
            revision, action.rule, action.subject, command);
        // A verified move can retire a scanner-owned head. The new head
        // remains in that scanner's ledger for a later affirmative return.
        if (action.scannerFile) {
            const auto target = endpoint(action.key);
            if (prefix(target) == "track")
                write(db, "UPDATE ops_file_slot_assertion SET revision_rid=?3 WHERE file_rid=?1 AND track_rid=?2",
                    *action.scannerFile, *identityRow(db, target), revision);
            else
                write(db, "UPDATE ops_binding_scan_recording SET revision_rid=?2 WHERE file_rid=?1",
                    *action.scannerFile, revision);
        }
    }
    return revisions;
}

bool currentRoot(std::string_view path, std::string_view device, std::string_view inode);

bool unsettled(const Database &db, RowId root)
{
    return Query(db, "SELECT 1 FROM ops_file_placement WHERE root=?1 AND present=1 AND pending=1 LIMIT 1", root).next()
        || Query(db, R"(SELECT 1 FROM ops_binding_failed f JOIN ops_file_placement p ON p.file_rid=f.file_rid
            WHERE f.root=?1 AND p.present=1 LIMIT 1)", root).next();
}

class RootCoverage {
public:
    explicit RootCoverage(const Database &database) : db(database) {}

    bool complete(RowId root)
    {
        auto [entry, inserted] = checked.try_emplace(root, false);
        if (inserted) {
            Query walk(db, R"(SELECT r.absolute_path,w.device,w.inode FROM ops_file_root r
                JOIN ops_binding_root w ON w.root=r.root AND w.epoch=r.epoch AND w.overflow=0
                JOIN ops_file_scan_result s ON s.root=r.root AND s.epoch=r.epoch AND s.succeeded=1
                WHERE r.root=?1 AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root))", root);
            entry->second = walk.next() && currentRoot(walk.text(0), walk.text(1), walk.text(2)) && !unsettled(db, root);
        }
        return entry->second;
    }

    bool played(std::string_view recording)
    {
        if (!history) history.emplace(db);
        return history->contains(recording);
    }

    struct Lookalikes {
        std::vector<RowId> found, lost;
    };

    // The files with the size and the modification time of a file: those that
    // appeared since the first pending loss, and those that are lost. The tables
    // have no index on either, so one pass serves every move of a commit.
    const Lookalikes &lookalikes(RowId file)
    {
        if (!stamps) {
            stamps.emplace();
            Query found(db, std::string("SELECT c.file_rid,") + stamp + R"( FROM ops_file_capture c
                JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
                JOIN ops_file_placement p ON p.file_rid=c.file_rid AND p.present=1
                WHERE w.first_serial>=(SELECT min(serial) FROM ops_binding_loss WHERE reason='pending'))");
            while (found.next())
                if (!found.null(1)) (*stamps)[std::string(found.text(1))].found.push_back(found.integer(0));
            Query lost(db, std::string("SELECT c.file_rid,") + stamp + R"( FROM ops_binding_loss l
                JOIN ops_file_capture c ON c.file_rid=l.file_rid WHERE l.reason<>'qualified')");
            while (lost.next())
                if (!lost.null(1)) (*stamps)[std::string(lost.text(1))].lost.push_back(lost.integer(0));
        }
        static const Lookalikes none;
        Query own(db, std::string("SELECT ") + stamp + " FROM ops_file_capture c WHERE c.file_rid=?1", file);
        if (!own.next() || own.null(0)) return none;
        const auto entry = stamps->find(std::string(own.text(0)));
        return entry == stamps->end() ? none : entry->second;
    }

private:
    const Database &db;
    std::map<RowId, bool> checked;
    std::optional<PlayedRecordings> history;
    static constexpr auto stamp = "c.byte_size||' '||c.mtime_seconds||' '||c.mtime_nanoseconds";
    std::optional<std::unordered_map<std::string, Lookalikes>> stamps;
};

std::string locator(std::string_view root, std::string_view path);
bool missing(const std::string &path);

bool captureSignature(Query &row, int start, const std::string &path)
{
    const auto live = scanPathWitness(path);
    if (!live || live->signature.size != row.integer(start)
        || live->signature.mtimeSeconds != row.integer(start + 1)
        || live->signature.mtimeNanoseconds != row.integer(start + 2)) return false;
    // A populated predecessor can attest its admitted signature. New
    // captures also retain the exact inode and change time of the read.
    return row.null(start + 3)
        || (muzaiten::fs_identity::deviceStringsMatchPersisted(row.text(start + 3), std::to_string(live->device))
            && std::to_string(live->inode) == row.text(start + 4)
            && live->ctimeSeconds == row.integer(start + 5) && live->ctimeNanoseconds == row.integer(start + 6));
}


std::vector<std::string> jobs(const Database &db, std::string_view scope, Work state, std::size_t limit)
{
    Query rows(db, "SELECT subject FROM ops_binding_work WHERE scope=?1 AND pending=?2 ORDER BY subject LIMIT ?3",
        scope, static_cast<RowId>(state), static_cast<RowId>(limit));
    std::vector<std::string> result;
    while (rows.next()) result.emplace_back(rows.text(0));
    return result;
}

std::set<std::string> checkedFileTagIdentifiers(const Value &body, GraphBudget &budget)
{
    const auto *value = member(body, "value");
    const auto *field = member(member(value, "fields"), "identifiers");
    const auto *capture = member(member(value, "extensions"), "org.muzaiten.file-tags");
    const auto *tags = member(capture, "tags");
    const auto *version = get<std::uint64_t>(member(capture, "version"));
    // All requested IDs come from the checked native capture, including
    // credit observations whose raw tag map belongs to the parent recording.
    if (marked(field) || (capture && (!version || *version != 1 || !get<Value::Map>(tags)
        || textMember(*capture, "capture") != "taglib-property-map"))) return {};
    std::set<std::string> result;
    for (const auto &code : items(field)) {
        budget.step();
        const auto spelling = asText(code);
        if (normalizeIdentifier(spelling, true) == spelling) result.emplace(spelling);
    }
    std::set<std::string> recording;
    bool malformed = false;
    for (const auto &id : result)
        if (identifierNamespace(id) == recordingNamespace) recording.insert(id);
    for (const auto name : {"MUSICBRAINZ_TRACKID", "MUSICBRAINZ_RECORDINGID"}) {
        if (const auto *frame = member(tags, name)) {
            for (const auto &code : items(frame)) {
                budget.step();
                const std::string trimmed(native::trim(asText(code)));
                if (auto normalized = normalizeIdentifier(std::string(recordingNamespace) + ':' + trimmed, true))
                    recording.insert(std::move(*normalized));
                else
                    malformed = true;
            }
        }
    }
    if (malformed || recording.size() > 1)
        std::erase_if(result, [](const auto &key) { return identifierNamespace(key) == recordingNamespace; });
    return result;
}

struct FileClaim {
    LinkKey key;
    std::string evidence;
};

std::vector<FileClaim> fileClaims(const Database &db, std::string_view file, GraphBudget &budget)
{
    Query row(db, R"(SELECT c.subject_evidence FROM identity i JOIN ops_file_capture c ON c.file_rid=i.rid
        WHERE i.public_id=?1)", file);
    std::vector<FileClaim> result;
    if (!row.next()) return result;
    const auto ids = budget.decode(row.bytes(0));
    const auto *entries = get<Value::Map>(&ids);
    if (!entries) fail(CoreErrorCode::Storage, "Invalid file capture evidence map");
    for (const auto &[who, id] : *entries) {
        budget.step();
        Query raw(db, R"(SELECT r.body FROM identity i JOIN evidence e ON e.rid=i.rid
            JOIN record r ON r.rid=e.rid JOIN principal_trust t ON t.origin_rid=e.origin_rid
            WHERE i.public_id=?1 AND e.kind='private-metadata/1' AND t.basis='own-origin')", asText(id));
        if (!raw.next()) continue;
        const auto evidence = budget.decode(raw.bytes(0));
        const auto *value = member(evidence, "value");
        if (text(member(member(value, "source"), "file")) != file || textMember(evidence, "subject") != asText(who))
            continue;
        auto claims = checkedFileTagIdentifiers(evidence, budget);
        for (auto &claim : claims)
            result.push_back({{std::string(asText(who)), "identified-by", LiteralTarget{std::move(claim)}},
                std::string(asText(id))});
    }
    return result;
}

bool bridgeCandidate(const Database &db, std::string_view key)
{
    // A converted library row needs a local restoration witness before it
    // can qualify as a current copy. A carrier-only row keeps the group open.
    return Query(db, R"(SELECT 1 FROM identifier_link ids JOIN link_key k ON k.k=ids.k
        JOIN evidence e ON e.subject_rid=k.from_rid AND e.kind='org.muzaiten.library-row/1'
        WHERE ids.normalized=?1 AND NOT EXISTS (SELECT 1 FROM identity i JOIN ops_binding_restore b
            ON b.recording=i.public_id AND b.status='qualified' WHERE i.rid=k.from_rid) LIMIT 1)", key).next();
}

struct BucketInputs {
    std::vector<CopyWitness> copies;
    std::vector<HumanDecision> human;
    std::set<RowId> blockedRoots;
    bool complete = true;
    bool inputLimit = false;
};

BucketInputs membership(const Database &db, std::string_view key, RootCoverage &coverage, GraphBudget &budget)
{
    BucketInputs result;
    Query rows(db, R"(SELECT i.public_id,c.recording,c.evidence,r.absolute_path,p.relative_path,p.root,
            p.present,p.pending,p.byte_size=c.byte_size AND p.mtime_seconds=c.mtime_seconds
                AND p.mtime_nanoseconds IS c.mtime_nanoseconds,m.current,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,
            w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds
        FROM ops_binding_member m JOIN identity i ON i.rid=m.file_rid
        JOIN ops_file_capture c ON c.file_rid=i.rid JOIN ops_file_placement p ON p.file_rid=i.rid
        JOIN ops_file_root r ON r.root=p.root
        LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid
        WHERE m.key=?1 LIMIT ?2)", key, static_cast<RowId>(maxBucketEntries + 1));
    std::set<std::string> members;
    std::size_t scanned = 0;
    while (rows.next()) {
        if (++scanned > maxBucketEntries) {
            result.inputLimit = true;
            return result;
        }
        budget.step();
        const auto path = locator(rows.text(3), rows.text(4));
        if (!coverage.complete(rows.integer(5)) || (rows.integer(6)
                ? rows.integer(7) || !rows.integer(8) || !captureSignature(rows, 10, path) : !missing(path))) {
            result.blockedRoots.insert(rows.integer(5));
            continue;
        }
        if (!rows.integer(6) || !rows.integer(9)) continue;
        result.copies.push_back({std::string(rows.text(0)), std::string(rows.text(1)), std::string(rows.text(2))});
        members.emplace(rows.text(1));
    }
    result.complete = !bridgeCandidate(db, key);
    Query restored(db, R"(SELECT DISTINCT old.public_id,b.recording,b.evidence,r.absolute_path,p.relative_path,p.root,
            c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,
            p.present,p.pending,c.evidence=s.capture_evidence AND w.whole=s.digest AND w.version=c.version
                AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds AND c.mtime_nanoseconds IS p.mtime_nanoseconds,
            accepted.state
        FROM identifier_observation x JOIN identity e ON e.rid=x.rid JOIN ops_binding_restore b ON b.evidence=e.public_id
        JOIN identity old ON old.rid=b.file_rid
        JOIN ops_binding_source s ON s.former_rid=b.file_rid AND s.target=b.target AND s.rule=?2
        LEFT JOIN ops_binding_content w ON w.file_rid=s.file_rid
        JOIN ops_file_capture c ON c.file_rid=s.file_rid
        JOIN ops_file_placement p ON p.file_rid=c.file_rid JOIN ops_file_root r ON r.root=p.root
        JOIN identity live ON live.rid=s.file_rid
        JOIN link_key accepted ON accepted.from_rid=live.rid AND accepted.relation='file-of'
            AND accepted.to_term=s.target
        WHERE x.literal=?1 AND x.kind=0 AND b.status='qualified'
        LIMIT ?3)", key, restoredBindingRule, static_cast<RowId>(maxBucketEntries + 1));
    while (restored.next()) {
        if (++scanned > maxBucketEntries) {
            result.inputLimit = true;
            return result;
        }
        budget.step();
        if (!coverage.complete(restored.integer(5)) || restored.integer(14)) {
            result.blockedRoots.insert(restored.integer(5));
            continue;
        }
        if (!restored.integer(13) || restored.integer(16) != static_cast<RowId>(LinkState::Accepted)) continue;
        if (!restored.integer(15) || !captureSignature(restored, 6, locator(restored.text(3), restored.text(4)))) {
            result.blockedRoots.insert(restored.integer(5));
            continue;
        }
        if (std::ranges::none_of(result.copies, [&](const auto &copy) { return copy.file == restored.text(0); }))
            result.copies.push_back({std::string(restored.text(0)), std::string(restored.text(1)), std::string(restored.text(2))});
        members.emplace(restored.text(1));
    }
    if (!result.complete || !result.blockedRoots.empty()) return result;
    std::set<std::string> seen;
    for (const auto &recording : members) {
        const auto subject = *identityRow(db, recording);
        for (const auto *sql : {
                 "SELECT k,to_rid FROM link_key WHERE from_rid=?1 AND relation='same-as' AND to_rid IS NOT NULL",
                 "SELECT k,from_rid FROM link_key WHERE to_rid=?1 AND relation='same-as' AND to_rid IS NOT NULL"}) {
            Query aliases(db, sql, subject);
            while (aliases.next()) {
                budget.step();
                const auto destination = publicId(db, aliases.integer(1));
                if (members.contains(destination)) continue;
                GraphTrust trust;
                trust.ignoredBindingRule = recordingMbidRule;
                const auto decisions = keyHeads(db, {RecordKind::Link, aliases.integer(0)}, trust, budget);
                if (summarize(decisions).state != LinkState::Accepted) continue;
                for (const auto &head : decisions) {
                    Query act(db, "SELECT body FROM record WHERE rid=?1", head.row);
                    if (!act.next() || member(budget.decode(act.bytes(0)), "rule")) continue;
                    if (head.privateDerived || !seen.insert(head.id).second) continue;
                    result.human.push_back({head.id, destination});
                    if (result.human.size() > maxBucketEntries) return result;
                }
            }
        }
    }
    return result;
}

std::string tagJob(const LinkKey &key)
{
    return key.from + ' ' + std::string(endpoint(key));
}

std::string_view planTag(const Database &db, std::string_view subject, GraphBudget &budget,
    std::vector<Action> &actions)
{
    const auto space = subject.find(' ');
    if (space == std::string_view::npos) fail(CoreErrorCode::Storage, "Malformed binding tag job");
    const LinkKey key{std::string(subject.substr(0, space)), "identified-by", LiteralTarget{std::string(subject.substr(space + 1))}};
    Query readings(db, R"(SELECT t.evidence,r.absolute_path,p.relative_path,
            p.present=1 AND p.pending=0 AND p.byte_size=c.byte_size AND p.mtime_seconds=c.mtime_seconds
            AND p.mtime_nanoseconds IS c.mtime_nanoseconds
            AND NOT EXISTS (SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version),
            c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds
        FROM ops_binding_tag_value t JOIN ops_file_capture c ON c.file_rid=t.file_rid
        JOIN ops_file_placement p ON p.file_rid=t.file_rid JOIN ops_file_root r ON r.root=p.root
        LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid
        WHERE t.claim=?1 LIMIT ?2)", subject, static_cast<RowId>(maxBucketEntries + 1));
    std::vector<std::string> cites;
    std::size_t seen = 0;
    while (readings.next()) {
        if (++seen > maxBucketEntries) return "input-limit";
        if (readings.integer(3) && captureSignature(readings, 4, locator(readings.text(1), readings.text(2))))
            cites.emplace_back(readings.text(0));
    }
    if (cites.empty() && seen != 0) return "incomplete";
    const bool accepted = !cites.empty();
    if (auto change = action(db, fileTagRule, subject, key, accepted, std::move(cites), budget))
        actions.push_back(std::move(*change));
    return "evaluated";
}

std::string_view planBucket(const Database &db, std::string_view key, RootCoverage &coverage, GraphBudget &budget,
    std::vector<Action> &actions, const std::function<bool()> &cancelled)
{
    const auto members = membership(db, key, coverage, budget);
    write(db, "DELETE FROM ops_binding_blocked_root WHERE key=?1", key);
    for (const auto root : members.blockedRoots)
        write(db, "INSERT INTO ops_binding_blocked_root VALUES(?1,?2)", root, key);
    if (members.inputLimit) return "input-limit";
    if (!members.complete || !members.blockedRoots.empty()) return "incomplete";
    // An affirmative replacement retires the historical key from the
    // working set after the old root proves the departure.
    write(db, "DELETE FROM ops_binding_member WHERE key=?1 AND current=0", key);
    const auto previous = ownedAccepted(db, recordingMbidRule, key);
    if (previous.size() > maxBucketEntries || members.human.size() > maxBucketEntries)
        return "input-limit";
    CoreView view(db, {{}, cancelled});
    auto result = view.recordingBinding({key, members.copies, previous, members.human, true, true, true,
        maxBindingRunChanges, true}, readInstallation(db).frontier);
    for (const auto &retraction : result.retractions)
        if (auto change = action(db, recordingMbidRule, key, retraction.key, false, {}, budget))
            actions.push_back(std::move(*change));
    for (const auto &keyToAdd : result.additions) {
        std::vector<std::string> cites;
        for (const auto &copy : result.copies) {
            if (copy.witness.recording == keyToAdd.from || copy.witness.recording == endpoint(keyToAdd))
                cites.push_back(copy.witness.evidence);
        }
        for (const auto &destination : result.destinations) {
            if (destination.recording == keyToAdd.from || destination.recording == endpoint(keyToAdd))
                cites.insert(cites.end(), destination.authorityEvidence.begin(), destination.authorityEvidence.end());
        }
        if (auto change = action(db, recordingMbidRule, key, keyToAdd, true, std::move(cites), budget))
            actions.push_back(std::move(*change));
    }
    if (!result.deferredWithdrawals.empty()) return "independent-support";
    return result.reasons.empty() ? "qualified" : reasonName(result.reasons.front());
}

struct PlannedWork {
    std::vector<Action> actions;
    std::string_view reason;
};

struct WorkOutcome {
    bool more = false;
    bool limited = false;
};

bool refusedWork(std::string_view reason)
{
    return reason == "input-limit" || reason == reasonName(Reason::ChangeLimit);
}

template<class Plan>
WorkOutcome planWork(const Database &db, std::string_view scope, std::size_t limit,
    const std::vector<std::string> *selected, Plan plan, std::vector<Action> &actions)
{
    std::map<std::string, PlannedWork> planned;
    const auto evaluate = [&](const std::string &subject) -> PlannedWork & {
        auto [entry, fresh] = planned.try_emplace(subject);
        if (fresh) entry->second.reason = plan(subject, entry->second.actions);
        return entry->second;
    };

    std::vector<std::string> effects;
    if (selected) {
        for (const auto &key : *selected) {
            if (!Query(db, "SELECT 1 FROM ops_binding_work WHERE scope=?1 AND subject=?2", scope, key).next())
                fail(CoreErrorCode::Rejected, "The selected binding job is unknown");
        }
        effects = *selected;
    } else {
        const auto queued = jobs(db, scope, Work::Queued, bindingWorkPage + 1);
        const auto page = std::span(queued).first(std::min(queued.size(), bindingWorkPage));
        for (const auto &subject : page) {
            const auto &work = evaluate(subject);
            const bool willChange = !work.actions.empty() || refusedWork(work.reason);
            mark(db, scope, subject, willChange ? Work::Staged : Work::Settled, work.reason);
        }
        if (queued.size() > page.size()) return {.more = true};

        effects = jobs(db, scope, Work::Staged, maxBindingRunChanges + 1);
        if (effects.empty() && page.empty()) return {};
        const auto withheld = jobs(db, scope, Work::Withheld, maxBindingRunChanges + 1 - effects.size());
        effects.append_range(withheld);
    }

    if (effects.size() <= maxBindingRunChanges) {
        const auto start = actions.size();
        bool limited = false;
        for (const auto &subject : effects) {
            auto &work = evaluate(subject);
            actions.append_range(work.actions | std::views::as_rvalue);
            if (refusedWork(work.reason) || actions.size() - start > limit) {
                limited = true;
                break;
            }
        }
        if (!limited) {
            for (const auto &subject : effects) mark(db, scope, subject, Work::Settled, evaluate(subject).reason);
            return {};
        }
        actions.resize(start);
    }

    if (!selected)
        write(db, "UPDATE ops_binding_work SET pending=3,reason='change-limit' WHERE scope=?1 AND pending=2", scope);
    return {.limited = true};
}

struct VerifiedSource {
    RowId file, former;
    std::string target, evidence, digest;
    std::string_view rule;
    bool published = false;
};

std::string locator(std::string_view root, std::string_view path)
{
    return std::string(root) + (root == "/" ? "" : "/") + std::string(path);
}

bool currentRoot(std::string_view path, std::string_view device, std::string_view inode)
{
    const std::string pathStr(path);
    struct stat info {};
    if (lstat(pathStr.c_str(), &info) != 0 || !S_ISDIR(info.st_mode)
        || std::to_string(info.st_ino) != inode)
        return false;
    const auto fsid = muzaiten::fs_identity::filesystemIdForPath(pathStr.c_str());
    return muzaiten::fs_identity::volumeTokenMatches(device, static_cast<std::uint64_t>(info.st_dev), fsid);
}

bool currentRootExact(std::string_view path, std::uint64_t device, std::uint64_t inode)
{
    struct stat info {};
    return lstat(std::string(path).c_str(), &info) == 0 && S_ISDIR(info.st_mode)
        && static_cast<std::uint64_t>(info.st_dev) == device
        && static_cast<std::uint64_t>(info.st_ino) == inode;
}

bool missing(const std::string &path)
{
    struct stat info {};
    return lstat(path.c_str(), &info) != 0 && errno == ENOENT;
}

bool unchanged(const std::string &path, std::string_view device, std::string_view inode, RowId ctime, RowId nanos)
{
    const auto now = scanPathWitness(path);
    return now && muzaiten::fs_identity::deviceStringsMatchPersisted(device, std::to_string(now->device))
        && std::to_string(now->inode) == inode
        && now->ctimeSeconds == ctime && now->ctimeNanoseconds == nanos;
}

bool corroborates(ByteView oldBytes, ByteView newBytes, bool exact)
{
    const auto old = decodeRecord(oldBytes);
    const auto current = decodeRecord(newBytes);
    const auto &from = items(&old);
    const auto &to = items(&current);
    if (from.size() != 9 || to.size() != 9) return false;
    for (std::size_t i = 0; i < from.size(); ++i) {
        const auto first = asText(from[i]);
        const auto second = asText(to[i]);
        if ((!first.empty() && !second.empty() && first != second)
            || (!exact && i < 5 && (first.empty() || second.empty()))) return false;
    }
    return true;
}

constexpr std::string_view liveProofs = R"(SELECT w.file_rid,w.first_serial,w.whole,w.description,
    w.duration, r.absolute_path, p.relative_path, c.evidence, i.public_id, w.file_device, w.file_inode,
    w.ctime_seconds,w.ctime_nanoseconds,walked.root,w.root_device,w.root_inode,walked.device
    FROM ops_binding_content w JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
    JOIN ops_file_placement p ON p.file_rid=w.file_rid JOIN ops_file_root r ON r.root=p.root
    LEFT JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
        AND walked.inode=w.root_inode
    JOIN identity i ON i.rid=w.file_rid
    WHERE p.present=1 AND p.pending=0 AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
        AND c.mtime_nanoseconds IS p.mtime_nanoseconds AND )";

std::string audioContentKey(std::string_view basis, std::string_view digest, RowId rate, RowId frames,
    RowId channels, RowId bitDepth)
{
    return "audio:" + std::string(basis) + ':' + std::string(digest) + ':' + std::to_string(rate) + ':'
        + std::to_string(frames) + ':' + std::to_string(channels) + ':' + std::to_string(bitDepth);
}

std::string wholeContentKey(std::string_view whole)
{
    return "whole:" + std::string(whole);
}

std::string foldSimpleAscii(std::string_view input)
{
    return native::caseFold(native::trim(input));
}

struct ParsedAudioKey {
    std::string basis, digest;
    RowId rate = 0, frames = 0, channels = 0, bitDepth = 0;
};

std::optional<ParsedAudioKey> parseAudioContentKey(std::string_view key)
{
    if (!key.starts_with("audio:")) return {};
    key.remove_prefix(6);
    std::array<std::string_view, 6> parts{};
    for (std::size_t i = 0; i < 6; ++i) {
        const auto pos = key.find(':');
        if (i < 5 ? pos == key.npos : pos != key.npos) return {};
        parts[i] = i < 5 ? key.substr(0, pos) : key;
        if (parts[i].empty()) return {};
        if (i < 5) key.remove_prefix(pos + 1);
    }
    const auto parseNum = [](std::string_view text) -> std::optional<RowId> {
        RowId out = 0;
        for (char c : text) {
            if (c < '0' || c > '9') return {};
            if (out > (std::numeric_limits<RowId>::max() - (c - '0')) / 10) return {};
            out = out * 10 + (c - '0');
        }
        return out;
    };
    const auto rate = parseNum(parts[2]);
    const auto frames = parseNum(parts[3]);
    const auto channels = parseNum(parts[4]);
    const auto bitDepth = parseNum(parts[5]);
    if (!rate || !frames || !channels || !bitDepth) return {};
    return ParsedAudioKey{std::string(parts[0]), std::string(parts[1]), *rate, *frames, *channels, *bitDepth};
}

bool hasTable(const Database &db, std::string_view name)
{
    return Query(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1", name).next();
}

std::optional<std::string> currentContentKey(const Database &db, RowId file)
{
    if (hasTable(db, "ops_binding_audio_proof")) {
        Query ap(db, R"(SELECT ap.audio_basis,ap.audio_digest,ap.rate,ap.frames,ap.channels,ap.bit_depth
            FROM ops_binding_audio_proof ap JOIN ops_binding_content w
                ON w.file_rid=ap.file_rid AND w.version=ap.version
            WHERE ap.file_rid=?1)", file);
        if (ap.next()) {
            return audioContentKey(ap.text(0), ap.text(1), ap.integer(2), ap.integer(3), ap.integer(4), ap.integer(5));
        }
    }
    Query w(db, "SELECT whole FROM ops_binding_content WHERE file_rid=?1 AND whole IS NOT NULL", file);
    if (w.next()) return wholeContentKey(w.text(0));
    return {};
}

void enqueueContentKey(const Database &db, std::string_view contentKey)
{
    if (contentKey.empty() || !hasTable(db, "ops_binding_content_work")) return;
    write(db, R"(INSERT INTO ops_binding_content_work(content_key,pending,reason) VALUES(?1,1,'pending')
        ON CONFLICT(content_key) DO UPDATE SET pending=1,reason='pending' WHERE pending<>1)", contentKey);
}

bool provisionalScannerEvidence(const Database &db, RowId subjectRid, RowId writerOriginRid, std::string_view formerId)
{
    Query rows(db, R"(SELECT e.kind,e.origin_rid,r.body FROM evidence e
        JOIN record r ON r.rid=e.rid WHERE e.subject_rid=?1)", subjectRid);
    while (rows.next()) {
        if (rows.text(0) != "private-metadata/1" || rows.null(1) || rows.integer(1) != writerOriginRid)
            return false;
        const auto body = decodeRecord(rows.bytes(2));
        if (text(member(member(member(body, "value"), "source"), "file")) != formerId)
            return false;
    }
    return true;
}

bool scannerPlaysRecordingHead(const Database &db, RowId writerOriginRid, std::string_view formerId,
    RowId trackRid, RowId keyId, RowId headRid)
{
    if (Query(db, "SELECT 1 FROM link_head WHERE k=?1 AND rid<>?2 LIMIT 1", keyId, headRid).next())
        return false;
    Query linkRow(db, R"(SELECT l.state,l.origin_rid,l.private_derived,r.body,
            EXISTS(SELECT 1 FROM link_parent p WHERE p.child=l.rid),
            EXISTS(SELECT 1 FROM cites c WHERE c.revision_rid=l.rid)
        FROM link l JOIN record r ON r.rid=l.rid WHERE l.rid=?1)", headRid);
    if (!linkRow.next() || linkRow.text(0) != "accepted" || linkRow.integer(1) != writerOriginRid
        || linkRow.integer(2) != 0 || linkRow.integer(4) != 0 || linkRow.integer(5) != 0)
        return false;
    const auto body = decodeRecord(linkRow.bytes(3));
    if (member(body, "rule")) return false;
    const auto *linkAt = get<std::uint64_t>(member(body, "at"));
    if (!linkAt) return false;
    // One origin makes every private record of a library, so only the subject may
    // choose the index.
    Query trackEvidence(db, R"(SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid
        WHERE e.subject_rid=?1 AND +e.kind='private-metadata/1' AND +e.origin_rid=?2)",
        trackRid, writerOriginRid);
    while (trackEvidence.next()) {
        const auto ev = decodeRecord(trackEvidence.bytes(0));
        const auto *evAt = get<std::uint64_t>(member(ev, "at"));
        if (evAt && *evAt == *linkAt
            && text(member(member(member(ev, "value"), "source"), "file")) == formerId)
            return true;
    }
    return false;
}

bool retireScannerMembership(const Database &db, RowId file, const LinkKey &key, GraphBudget &budget,
    std::vector<Action> &actions)
{
    const auto target = endpoint(key);
    Query ledger(db, prefix(target) == "track"
        ? "SELECT revision_rid FROM ops_file_slot_assertion WHERE file_rid=?1 AND track_rid=?2"
        : "SELECT revision_rid FROM ops_binding_scan_recording WHERE file_rid=?1 AND ?2 IS NOT NULL",
        file, *identityRow(db, target));
    if (!ledger.next()) return false;
    const auto opinions = heads(db, key, budget);
    const auto parent = std::ranges::find(opinions, ledger.integer(0), &GraphHead::row);
    if (parent == opinions.end() || parent->state != "accepted") return false;
    if (std::ranges::any_of(opinions, [&](const auto &head) {
        return head.row != parent->row && head.state == "accepted";
    })) return true;
    actions.push_back({localMoveRule, key.from, key, {parent->id}, {}, false, file});
    return false;
}

// A new copy can be scanned before the folder it left. That it is the same file
// shows in the inode, which a rename into another folder keeps.
bool renamedAcrossRoots(const Database &db, RowId former, RowId candidate)
{
    Query same(db, R"(SELECT f.file_device,c.file_device FROM ops_binding_content f, ops_binding_content c
        WHERE f.file_rid=?1 AND c.file_rid=?2 AND f.file_inode=c.file_inode
            AND (SELECT root FROM ops_file_placement WHERE file_rid=?1)<>(SELECT root FROM ops_file_placement WHERE file_rid=?2))",
        former, candidate);
    return same.next() && !same.null(0) && !same.null(1)
        && muzaiten::fs_identity::deviceStringsMatchPersisted(same.text(0), same.text(1));
}

// Content matching decides about copies that a scan saw side by side, so a move
// takes over an earlier copy only where no such decision exists.
bool comparedCopies(const Database &db, const std::string &former, RowId candidate, GraphBudget &budget)
{
    Query capture(db, "SELECT recording FROM ops_file_capture WHERE file_rid=?1", candidate);
    if (!capture.next() || !hasTable(db, "ops_binding_content_work")) return true;
    const std::string recording(capture.text(0));
    if (recording == former) return true;
    const LinkKey link{std::min(former, recording), "same-as", EntityTarget{std::max(former, recording)}};
    if (exactLinkKey(db, link)) return true;
    const auto key = currentContentKey(db, candidate);
    return !key || Query(db, R"(SELECT 1 FROM ops_binding_content_work WHERE content_key=?1
            AND reason IN ('conflicting-metadata','standing-negative','silence'))", *key).next()
        || std::ranges::contains(
            readCanonical(db, AliasRelation::SameAs, former, GraphTrust{}, budget).members, recording);
}

// The same tags, length and stream format. The callers compare size and time.
bool sameDescription(const Database &db, RowId left, RowId right)
{
    return Query(db, R"(SELECT 1 FROM ops_file_capture a JOIN ops_file_capture b ON b.file_rid=?2
        WHERE a.file_rid=?1 AND a.archive_size=b.archive_size AND a.archive=b.archive
            AND a.comparable=b.comparable)", left, right).next();
}

struct Rename {
    std::optional<RowId> file;
    bool doubt = false;
};

// A rename keeps the inode, the size and the modification time of a file. The
// number can be given to a new file later, so the tags, the length and the
// stream format must be the same as well, and the song must have a title. Any
// other lost or new file with the same description leaves the move in doubt.
Rename renamedFile(const Database &db, RowId former, RootCoverage &coverage, GraphBudget &budget)
{
    Query old(db, R"(SELECT w.file_inode,w.file_device,c.archive,c.archive_size,w.whole FROM ops_binding_content w
        JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
        WHERE w.file_rid=?1 AND w.file_inode IS NOT NULL)", former);
    if (!old.next()) return {};
    const auto &[found, lost] = coverage.lookalikes(former);
    std::optional<RowId> only;
    for (const auto file : found) {
        budget.step();
        if (file == former || !sameDescription(db, former, file)
            || !Query(db, R"(SELECT 1 FROM ops_binding_content n JOIN ops_binding_loss l ON l.file_rid=?1
                WHERE n.file_rid=?2 AND n.first_serial>=l.serial)", former, file).next()) continue;
        if (only) return {.doubt = true};
        only = file;
    }
    if (!only) return {};
    for (const auto file : lost) {
        budget.step();
        if (file != former && sameDescription(db, former, file)) return {.doubt = true};
    }
    Query same(db, "SELECT file_device,whole FROM ops_binding_content WHERE file_rid=?1 AND file_inode=?2",
        *only, old.text(0));
    if (!same.next() || same.null(0) || old.null(1)
        || !muzaiten::fs_identity::deviceStringsMatchPersisted(old.text(1), same.text(0))) return {};
    // A checksum that both files have outweighs everything else.
    if (!old.null(4) && !same.null(1) && old.text(4) != same.text(1)) return {};
    if (hasTable(db, "ops_binding_audio_proof")
        && Query(db, R"(SELECT 1 FROM ops_binding_audio_proof a, ops_binding_audio_proof b
            WHERE a.file_rid=?1 AND b.file_rid=?2 AND (a.audio_basis<>b.audio_basis OR a.audio_digest<>b.audio_digest))",
            former, *only).next()) return {};
    const auto tags = MetadataBlob::decodeChecked(old.bytes(2), old.integer(3), 256 * 1024);
    if (!tags) return {};
    const auto title = tags->tags.find("TITLE");
    if (title == tags->tags.end()
        || std::ranges::all_of(title->second, [](const auto &value) { return native::trim(value).empty(); }))
        return {};
    return {.file = only};
}

std::string_view planMove(const Database &db, RowId former, const ApplyFileBindings &command, RootCoverage &coverage, GraphBudget &budget,
    std::vector<Action> &actions, std::vector<VerifiedSource> &sources)
{
    const bool hasAudioProof = hasTable(db, "ops_binding_audio_proof");
    Query old(db, hasAudioProof
        ? R"(SELECT p.relative_path, r.absolute_path, l.serial, w.whole, w.pcm,
            w.rate,w.frames,w.description,w.duration,i.public_id,c.recording,c.track,w.root_device,w.root_inode,r.root,
            ap.audio_basis,ap.audio_digest,ap.rate,ap.frames,ap.channels,ap.bit_depth,walked.device
            FROM ops_binding_loss l JOIN ops_file_placement p ON p.file_rid=l.file_rid AND p.version=l.version
            JOIN ops_file_root r ON r.root=p.root AND r.epoch>=l.epoch
            JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
            JOIN ops_binding_content w ON w.file_rid=p.file_rid
                AND walked.inode=w.root_inode
            LEFT JOIN ops_binding_audio_proof ap ON ap.file_rid=w.file_rid AND ap.version=w.version
            JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=w.version
            JOIN identity i ON i.rid=p.file_rid
            WHERE l.file_rid=?1 AND p.present=0 AND r.root=l.root
                AND (w.whole IS NOT NULL OR ap.file_rid IS NOT NULL OR w.file_inode IS NOT NULL))"
        : R"(SELECT p.relative_path, r.absolute_path, l.serial, w.whole, w.pcm,
            w.rate,w.frames,w.description,w.duration,i.public_id,c.recording,c.track,w.root_device,w.root_inode,r.root,
            NULL,NULL,NULL,NULL,NULL,NULL,walked.device
            FROM ops_binding_loss l JOIN ops_file_placement p ON p.file_rid=l.file_rid AND p.version=l.version
            JOIN ops_file_root r ON r.root=p.root AND r.epoch>=l.epoch
            JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
            JOIN ops_binding_content w ON w.file_rid=p.file_rid AND w.whole IS NOT NULL
                AND walked.inode=w.root_inode
            JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=w.version
            JOIN identity i ON i.rid=p.file_rid
            WHERE l.file_rid=?1 AND p.present=0 AND r.root=l.root)", former);
    if (!old.next() || !std::ranges::binary_search(command.roots, old.text(1))
        || old.null(12) || old.null(21)
        || !muzaiten::fs_identity::deviceStringsMatchPersisted(old.text(12), old.text(21))
        || !coverage.complete(old.integer(14))
        || !missing(locator(old.text(1), old.text(0)))) return "source-unverified";

    const std::string oldAudioSourceDigest = !old.null(15) && !old.null(16)
        ? std::string(old.text(15)) + ':' + std::string(old.text(16))
        : std::string{};
    const std::string oldSourceDigest = !old.null(3) ? std::string(old.text(3)) : oldAudioSourceDigest;

    std::set<RowId> seen;
    std::optional<VerifiedSource> winner;
    std::string candidateId;
    unsigned plausible = 0;
    const auto match = [&](Query &candidates, bool matchedByAudioProof) {
        while (candidates.next()) {
            budget.step();
            const auto file = candidates.integer(0);
            if (!std::ranges::binary_search(command.roots, candidates.text(5))) continue;
            if (matchedByAudioProof && !corroborates(old.bytes(7), candidates.bytes(3), false))
                continue;
            if (!seen.insert(file).second) continue;
            ++plausible;
            const bool sameWhole = !old.null(3) && !candidates.null(2) && old.text(3) == candidates.text(2);
            const bool exact = sameWhole || (matchedByAudioProof && std::ranges::equal(old.bytes(7), candidates.bytes(3)));
            const auto duration = candidates.integer(4);
            if (candidates.null(13) || candidates.null(16)
                || !muzaiten::fs_identity::deviceStringsMatchPersisted(candidates.text(14), candidates.text(16))
                || !coverage.complete(candidates.integer(13))
                || !currentRoot(candidates.text(5), candidates.text(14), candidates.text(15))
                || (candidates.integer(1) < old.integer(2)
                    && (!command.localContentMatch || !renamedAcrossRoots(db, former, file)
                        || comparedCopies(db, std::string(old.text(10)), file, budget)))
                || !corroborates(old.bytes(7), candidates.bytes(3), exact)
                || std::max(old.integer(8), duration) - std::min(old.integer(8), duration)
                    > std::max<RowId>(3000, std::min(old.integer(8), duration) / 50)
                || !unchanged(locator(candidates.text(5), candidates.text(6)), candidates.text(9), candidates.text(10),
                    candidates.integer(11), candidates.integer(12))) continue;
            std::string candidateDigest = !candidates.null(2) ? std::string(candidates.text(2)) : oldAudioSourceDigest;
            winner = VerifiedSource{file, former, {}, std::string(candidates.text(7)),
                std::move(candidateDigest), localMoveRule};
            candidateId = candidates.text(8);
        }
    };
    const auto cap = static_cast<RowId>(maxLocalBindingChanges + 1);
    const bool proven = !old.null(3) || !old.null(15);
    const auto rename = renamedFile(db, former, coverage, budget);
    if (rename.doubt && !proven) return "ambiguous";
    if (rename.file) {
        Query candidate(db, std::string(liveProofs) + "w.file_rid=?1", *rename.file);
        if (candidate.next() && std::ranges::binary_search(command.roots, candidate.text(5))
            && !candidate.null(13) && !candidate.null(16)
            && muzaiten::fs_identity::deviceStringsMatchPersisted(candidate.text(14), candidate.text(16))
            && coverage.complete(candidate.integer(13))
            && currentRoot(candidate.text(5), candidate.text(14), candidate.text(15))
            && unchanged(locator(candidate.text(5), candidate.text(6)), candidate.text(9), candidate.text(10),
                candidate.integer(11), candidate.integer(12))) {
            winner = VerifiedSource{candidate.integer(0), former, {}, std::string(candidate.text(7)),
                !candidate.null(2) ? std::string(candidate.text(2)) : inodeDigest(candidate.text(10)),
                localMoveRule};
            candidateId = candidate.text(8);
            // Another file with the same checksum still makes the move ambiguous.
            seen.insert(candidate.integer(0));
            plausible = 1;
        } else if (!proven) {
            return "source-unverified";
        }
    }
    const bool renamed = winner.has_value();
    if (!renamed && !proven) return "no-verified-candidate";
    Query missingProof(db, hasAudioProof
        ? R"(SELECT r.absolute_path,w.duration FROM ops_binding_content w
            JOIN ops_file_placement p ON p.file_rid=w.file_rid AND p.present=1
            JOIN ops_file_root r ON r.root=p.root
            WHERE w.whole IS NULL AND w.first_serial>=?1
                AND NOT EXISTS (SELECT 1 FROM ops_binding_audio_proof ap
                    WHERE ap.file_rid=w.file_rid AND ap.version=w.version)
            LIMIT ?2)"
        : R"(SELECT r.absolute_path,w.duration FROM ops_binding_content w
            JOIN ops_file_placement p ON p.file_rid=w.file_rid AND p.present=1
            JOIN ops_file_root r ON r.root=p.root WHERE w.whole IS NULL AND w.first_serial>=?1 LIMIT ?2)",
        old.integer(2), cap);
    unsigned unchecked = 0;
    while (!renamed && missingProof.next()) {
        if (++unchecked >= cap) return "input-limit";
        if (!std::ranges::binary_search(command.roots, missingProof.text(0))) continue;
        const auto duration = missingProof.integer(1);
        const auto longer = std::max(duration, old.integer(8));
        const auto shorter = std::min(duration, old.integer(8));
        if (duration <= 0 || longer - shorter <= std::max<RowId>(3000, shorter / 50)) return "unverified-candidate";
    }
    if (!old.null(3)) {
        Query sameBytes(db, std::string(liveProofs) + "w.whole=?1 LIMIT ?2", old.text(3), cap);
        match(sameBytes, false);
    }
    if (!old.null(4) && plausible <= 1) {
        Query samePcm(db, std::string(liveProofs) + "w.pcm=?1 AND w.rate=?2 AND w.frames=?3 LIMIT ?4",
            old.text(4), old.integer(5), old.integer(6), cap);
        match(samePcm, false);
    }
    if (hasAudioProof && !old.null(15) && !old.null(16) && (!winner || renamed) && plausible <= 1) {
        Query sameAudio(db, R"(SELECT w.file_rid,w.first_serial,w.whole,w.description,
            w.duration, r.absolute_path, p.relative_path, c.evidence, i.public_id, w.file_device, w.file_inode,
            w.ctime_seconds,w.ctime_nanoseconds,walked.root,w.root_device,w.root_inode,walked.device
            FROM ops_binding_audio_proof ap
            JOIN ops_binding_content w ON w.file_rid=ap.file_rid AND w.version=ap.version
            JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
            JOIN ops_file_placement p ON p.file_rid=w.file_rid JOIN ops_file_root r ON r.root=p.root
            LEFT JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
                AND walked.inode=w.root_inode
            JOIN identity i ON i.rid=w.file_rid
            WHERE p.present=1 AND p.pending=0 AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
                AND c.mtime_nanoseconds IS p.mtime_nanoseconds
                AND ap.audio_basis=?1 AND ap.audio_digest=?2 AND ap.rate=?3 AND ap.frames=?4
                AND ap.channels=?5 AND ap.bit_depth=?6 ORDER BY w.first_serial DESC LIMIT ?7)",
            old.text(15), old.text(16), old.integer(17), old.integer(18), old.integer(19), old.integer(20), cap);
        match(sameAudio, true);
    }
    if (plausible > 1 || seen.size() >= static_cast<std::size_t>(cap)) return "ambiguous";
    if (!winner) return plausible ? "conflicting-evidence" : "no-verified-candidate";

    std::vector<std::string> targets;
    std::set<std::string> inheritedSet, transfer;
    Query inherited(db, R"(SELECT target,rule FROM ops_binding_source
        WHERE file_rid=?1 AND digest<>'' AND (digest=?2 OR (digest=?4 AND capture_evidence=(
            SELECT evidence FROM ops_file_capture WHERE file_rid=?1)))
        ORDER BY target LIMIT ?3)", former, oldSourceDigest, RowId(maxLocalBindingChanges + 1),
        currentSourceProof(db, former).inode);
    while (inherited.next()) {
        if (targets.size() >= maxLocalBindingChanges) return "input-limit";
        std::string target(inherited.text(0));
        if (inherited.text(1) == localMoveRule) transfer.insert(target);
        inheritedSet.insert(target);
        targets.push_back(std::move(target));
    }
    const auto hasLiveTarget = [&](const std::string &target) {
        const LinkKey oldLink{std::string(old.text(9)), "file-of", EntityTarget{target}};
        if (summarize(heads(db, oldLink, budget)).state == LinkState::Accepted) return true;
        const bool already = Query(db, R"(SELECT 1 FROM ops_binding_source
            WHERE file_rid=?1 AND target=?2 AND former_rid=?3 AND rule=?4
                AND capture_evidence=?5 AND digest=?6)", winner->file, target, former, localMoveRule,
            winner->evidence, winner->digest).next();
        if (!already) return false;
        const LinkKey newLink{candidateId, "file-of", EntityTarget{target}};
        return summarize(heads(db, newLink, budget)).state == LinkState::Accepted;
    };
    const bool hasInheritedLineage = std::ranges::any_of(inheritedSet, [&](const std::string &target) {
        if (prefix(target) == "recording") return hasLiveTarget(target);
        if (prefix(target) != "track" || !hasLiveTarget(target)) return false;
        const auto row = identityRow(db, target);
        return row && Query(db, R"(SELECT 1 FROM link_key
            WHERE from_rid=?1 AND relation='plays-recording' AND state=3 LIMIT 1)", *row).next();
    });
    const std::string captureRecording(old.text(10));
    const std::optional<std::string_view> captureTrack = old.null(11)
        ? std::nullopt : std::optional<std::string_view>(old.text(11));
    std::vector<LinkKey> provisionalRetire;
    // Skip forwarding a purely provisional intermediate scanner recording/track
    // once an authoritative inherited lineage already anchors the moved file.
    const bool skipCaptureRecording = hasInheritedLineage && !inheritedSet.contains(captureRecording)
        && provisionalScannerRecording(db, former, captureRecording, captureTrack)
        && !coverage.played(captureRecording);
    if (skipCaptureRecording) {
        provisionalRetire.push_back({std::string(old.text(9)), "file-of", EntityTarget{captureRecording}});
    } else {
        if (targets.size() >= maxLocalBindingChanges) return "input-limit";
        targets.push_back(captureRecording);
    }
    if (captureTrack) {
        const std::string trackId(*captureTrack);
        const bool skipCaptureTrack = skipCaptureRecording && !inheritedSet.contains(trackId)
            && provisionalScannerTrack(db, former, trackId, captureRecording);
        if (skipCaptureTrack) {
            provisionalRetire.push_back({std::string(old.text(9)), "file-of", EntityTarget{trackId}});
        } else {
            if (targets.size() >= maxLocalBindingChanges) return "input-limit";
            targets.push_back(trackId);
        }
    }
    std::ranges::sort(targets);
    const auto tail = std::ranges::unique(targets);
    targets.erase(tail.begin(), tail.end());
    bool deferred = false;
    for (const auto &target : targets) {
        const LinkKey oldLink{std::string(old.text(9)), "file-of", EntityTarget{target}};
        auto source = *winner;
        source.target = target;
        source.published = Query(db, R"(SELECT 1 FROM ops_binding_source
            WHERE file_rid=?1 AND target=?2 AND former_rid=?3 AND rule=?4
                AND capture_evidence=?5 AND digest=?6)", source.file, target, former, localMoveRule,
            source.evidence, source.digest).next();
        const LinkKey newLink{candidateId, "file-of", EntityTarget{target}};
        const bool oldAccepted = summarize(heads(db, oldLink, budget)).state == LinkState::Accepted;
        if (oldAccepted) {
            if (auto addition = action(db, localMoveRule, old.text(9), newLink, true, {source.evidence}, budget))
                actions.push_back(std::move(*addition));
            else if (summarize(heads(db, newLink, budget)).state != LinkState::Accepted)
                continue;
        } else if (!source.published || summarize(heads(db, newLink, budget)).state != LinkState::Accepted) {
            continue;
        }
        sources.push_back(std::move(source));
        deferred |= retireScannerMembership(db, former, oldLink, budget, actions);
        if (!transfer.contains(target) || (!actions.empty() && actions.back().scannerFile
                && actions.back().key == oldLink)) continue;
        const auto key = exactLinkKey(db, oldLink);
        if (!key) continue;
        Query previous(db, R"(SELECT DISTINCT a.subject FROM ops_binding_revision a
            JOIN link_head h ON h.rid=a.revision JOIN link l ON l.rid=h.rid
            WHERE h.k=?1 AND a.rule=?2 AND l.state='accepted' LIMIT 2)", *key, localMoveRule);
        if (!previous.next()) continue;
        const auto scope = std::string(previous.text(0));
        if (previous.next()) continue;
        if (auto retired = action(db, localMoveRule, scope, oldLink, false, {}, budget)) {
            actions.push_back(std::move(*retired));
        } else {
            const auto active = heads(db, oldLink, budget);
            deferred |= std::ranges::any_of(active, [&](const auto &head) {
                return head.state == "accepted" && !owned(db, localMoveRule, scope, head.row);
            });
        }
    }
    const bool movedAny = std::ranges::any_of(sources, [&](const auto &source) { return source.former == former; });
    if (movedAny) {
        for (const auto &oldLink : provisionalRetire)
            deferred |= retireScannerMembership(db, former, oldLink, budget, actions);
    }
    return movedAny ? (deferred ? "independent-support" : "qualified") : "source-unverified";
}

// Another departed file can claim the same new copy. Rivals are found by content
// and description because their moves can settle in a later commit. An earlier
// name of the same song is no rival, unless it holds more than the file that was
// lost last.
bool contestedMove(const Database &db, RowId former, std::span<const VerifiedSource> claim, const ApplyFileBindings &command,
    RootCoverage &coverage, GraphBudget &budget)
{
    const auto destination = claim.front().file;
    const auto earlierName = [&](RowId rival, std::span<const VerifiedSource> other) {
        const auto recording = [](const auto &source) { return prefix(source.target) == "recording"; };
        return std::ranges::any_of(other, recording)
            && std::ranges::all_of(other, [&](const auto &source) {
                return !recording(source) || std::ranges::contains(claim, source.target, &VerifiedSource::target);
            })
            && Query(db, R"(SELECT 1 FROM ops_binding_loss mine, ops_binding_loss theirs
                WHERE mine.file_rid=?1 AND theirs.file_rid=?2 AND mine.serial>theirs.serial)", former, rival).next();
    };
    Query rivals(db, hasTable(db, "ops_binding_audio_proof")
        ? R"(SELECT l.file_rid FROM ops_binding_content d JOIN ops_binding_content w ON w.whole=d.whole
                JOIN ops_binding_loss l ON l.file_rid=w.file_rid
                WHERE d.file_rid=?1 AND l.file_rid<>?2 AND l.reason<>'qualified'
            UNION SELECT l.file_rid FROM ops_binding_content d JOIN ops_binding_content w
                ON w.pcm=d.pcm AND w.rate=d.rate AND w.frames=d.frames
                JOIN ops_binding_loss l ON l.file_rid=w.file_rid
                WHERE d.file_rid=?1 AND l.file_rid<>?2 AND l.reason<>'qualified'
            UNION SELECT l.file_rid FROM ops_binding_audio_proof d JOIN ops_binding_audio_proof w
                ON w.audio_basis=d.audio_basis AND w.audio_digest=d.audio_digest AND w.rate=d.rate
                    AND w.frames=d.frames AND w.channels=d.channels AND w.bit_depth=d.bit_depth
                JOIN ops_binding_loss l ON l.file_rid=w.file_rid
                WHERE d.file_rid=?1 AND l.file_rid<>?2 AND l.reason<>'qualified' LIMIT ?3)"
        : R"(SELECT l.file_rid FROM ops_binding_content d JOIN ops_binding_content w ON w.whole=d.whole
                JOIN ops_binding_loss l ON l.file_rid=w.file_rid
                WHERE d.file_rid=?1 AND l.file_rid<>?2 AND l.reason<>'qualified'
            UNION SELECT l.file_rid FROM ops_binding_content d JOIN ops_binding_content w
                ON w.pcm=d.pcm AND w.rate=d.rate AND w.frames=d.frames
                JOIN ops_binding_loss l ON l.file_rid=w.file_rid
                WHERE d.file_rid=?1 AND l.file_rid<>?2 AND l.reason<>'qualified' LIMIT ?3)",
        destination, former, static_cast<RowId>(maxLocalBindingChanges + 1));
    std::size_t scanned = 0;
    const auto claims = [&](RowId rival) {
        if (++scanned > maxLocalBindingChanges) return true;
        std::vector<Action> actions;
        std::vector<VerifiedSource> sources;
        planMove(db, rival, command, coverage, budget, actions, sources);
        return std::ranges::contains(sources, destination, &VerifiedSource::file) && !earlierName(rival, sources);
    };
    while (rivals.next())
        if (claims(rivals.integer(0))) return true;
    // A lost file without a checksum can claim the copy as a rename.
    return std::ranges::any_of(coverage.lookalikes(destination).lost, [&](RowId rival) {
        return rival != former && sameDescription(db, rival, destination) && claims(rival);
    });
}

// Each commit settles the moves that fit its limit. The rest stay pending for
// the next commit, so a large folder settles without a larger transaction.
WorkOutcome planMoves(const Database &db, const ApplyFileBindings &command, RootCoverage &coverage, GraphBudget &budget,
    std::vector<Action> &actions, std::vector<VerifiedSource> &sources)
{
    if (!command.localMoves || command.roots.empty()) return {};
    Query pending(db, "SELECT file_rid FROM ops_binding_loss WHERE reason='pending' ORDER BY file_rid LIMIT ?1",
        static_cast<RowId>(maxLocalBindingChanges + 1));
    std::vector<RowId> files;
    while (pending.next()) files.push_back(pending.integer(0));
    WorkOutcome result{.more = files.size() > maxLocalBindingChanges};
    if (result.more) files.resize(maxLocalBindingChanges);

    const auto firstAction = actions.size();
    std::size_t newSources = 0;
    std::vector<std::pair<RowId, std::string_view>> settled;
    for (const auto file : files) {
        const auto actionStart = actions.size();
        const auto sourceStart = sources.size();
        auto reason = planMove(db, file, command, coverage, budget, actions, sources);
        const auto moved = std::span(sources).subspan(sourceStart);
        const auto added = static_cast<std::size_t>(std::ranges::count(moved, false, &VerifiedSource::published));
        const auto withdraw = [&] {
            actions.resize(actionStart);
            sources.resize(sourceStart);
        };
        if (!moved.empty() && contestedMove(db, file, moved, command, coverage, budget)) {
            withdraw();
            reason = "ambiguous-former";
        } else if (actions.size() - firstAction > command.changeLimit || newSources + added > command.changeLimit) {
            withdraw();
            if (actionStart != firstAction || newSources != 0) {
                result.more = true;
                break;
            }
            result.limited = true;
            reason = "change-limit";
        } else {
            newSources += added;
        }
        settled.emplace_back(file, reason);
    }
    for (const auto &[file, reason] : settled)
        write(db, "UPDATE ops_binding_loss SET reason=?2 WHERE file_rid=?1 AND reason<>?2", file, reason);
    return result;
}

void planRestores(const Database &db, const ApplyFileBindings &command, RootCoverage &coverage, GraphBudget &budget,
    std::vector<Action> &actions, std::vector<VerifiedSource> &sources)
{
    if (!command.restoredBindings || command.roots.empty()) return;
    Query rows(db, R"(SELECT pending.file_rid,pending.target,pending.evidence,pending.root,pending.relative_path,
        pending.root_device,pending.root_inode,pending.digest,pending.heads,old.public_id,pending.recording,pending.play_heads
        FROM ops_binding_restore pending JOIN identity old ON old.rid=pending.file_rid
        WHERE pending.status='pending' ORDER BY pending.file_rid,pending.target LIMIT ?1)",
        static_cast<RowId>(maxLocalBindingChanges + 1));
    std::vector<std::pair<RowId, std::string>> evaluated, qualified;
    const auto firstAction = actions.size();
    const auto firstSource = sources.size();
    unsigned count = 0;
    while (rows.next()) {
        if (++count > maxLocalBindingChanges) break;
        const auto former = rows.integer(0);
        const auto target = std::string(rows.text(1));
        evaluated.emplace_back(former, target);
        const auto root = rows.text(3);
        if (!std::ranges::binary_search(command.roots, root) || !currentRoot(root, rows.text(5), rows.text(6))) continue;
        const LinkKey previous{std::string(rows.text(9)), "file-of", EntityTarget{target}};
        const auto held = readLinkHeads(db, previous, {AssertionTrust::Scope::All, {}});
        const auto affirmed = decodeRecord(rows.bytes(8));
        if (held.state != LinkState::Accepted || held.negative
            || !std::ranges::equal(held.heads.ids, items(&affirmed), {}, std::identity{}, asText)) continue;
        Query candidates(db, std::string(liveProofs) + "w.whole=?1 LIMIT ?2", rows.text(7),
            static_cast<RowId>(maxLocalBindingChanges + 1));
        std::optional<VerifiedSource> source;
        std::string candidate;
        unsigned plausible = 0, scanned = 0;
        while (candidates.next()) {
            ++scanned;
            budget.step();
            if (!std::ranges::binary_search(command.roots, candidates.text(5))) continue;
            ++plausible;
            if (candidates.null(13) || candidates.null(16)
                || !muzaiten::fs_identity::deviceStringsMatchPersisted(candidates.text(14), candidates.text(16))
                || !coverage.complete(candidates.integer(13)) || candidates.text(5) != root || candidates.text(6) != rows.text(4)
                || !unchanged(locator(root, rows.text(4)), candidates.text(9), candidates.text(10),
                    candidates.integer(11), candidates.integer(12))) continue;
            source = VerifiedSource{candidates.integer(0), former, target, std::string(candidates.text(7)),
                std::string(candidates.text(2)), restoredBindingRule};
            candidate = candidates.text(8);
        }
        if (scanned > maxLocalBindingChanges || plausible != 1 || !source) continue;
        const LinkKey key{candidate, "file-of", EntityTarget{target}};
        const auto first = actions.size();
        if (target != rows.text(10)) {
            const LinkKey play{target, "plays-recording", EntityTarget{std::string(rows.text(10))}};
            const auto received = readLinkHeads(db, play, {AssertionTrust::Scope::All, {}});
            const auto exact = decodeRecord(rows.bytes(11));
            if (received.negative || received.state != LinkState::Accepted
                || !std::ranges::equal(received.heads.ids, items(&exact), {}, std::identity{}, asText)) continue;
            if (auto addition = action(db, restoredBindingRule, previous.from, play, true, {source->evidence}, budget))
                actions.push_back(std::move(*addition));
            else if (summarize(heads(db, play, budget)).state != LinkState::Accepted)
                continue;
        }
        if (auto addition = action(db, restoredBindingRule, previous.from, key, true,
                {source->evidence, std::string(rows.text(2))}, budget))
            actions.push_back(std::move(*addition));
        else if (summarize(heads(db, key, budget)).state != LinkState::Accepted) {
            actions.resize(first);
            continue;
        }
        sources.push_back(std::move(*source));
        qualified.emplace_back(former, target);
    }
    if (count > maxLocalBindingChanges || actions.size() - firstAction > command.changeLimit
        || sources.size() - firstSource > command.changeLimit) {
        actions.resize(firstAction);
        sources.resize(firstSource);
        write(db, "UPDATE ops_binding_restore SET status='candidate' WHERE status='pending'");
        return;
    }
    for (const auto &[file, target] : evaluated)
        write(db, "UPDATE ops_binding_restore SET status='candidate' WHERE file_rid=?1 AND target=?2", file, target);
    for (const auto &[file, target] : qualified)
        write(db, "UPDATE ops_binding_restore SET status='qualified' WHERE file_rid=?1 AND target=?2", file, target);
}

struct ContentCopy {
    RowId fileRid = 0;
    std::string recording;
    std::string evidence;
    RowId duration = 0;
    std::string titleFold;
    std::string performerFold;
    std::string recordingMbidFold;
    std::string nativePath;
    std::set<std::string> acceptedMbids;
    std::set<std::string> acceptedIsrcs;
};

void collectAcceptedIdentifiers(const Database &db, std::string_view recording,
    std::set<std::string> &mbids, std::set<std::string> &isrcs)
{
    Query rows(db, R"(SELECT x.normalized FROM identity i JOIN link_key k ON k.from_rid=i.rid
        JOIN identifier_link x ON x.k=k.k
        WHERE i.public_id=?1 AND k.relation='identified-by' AND k.state=3)", recording);
    while (rows.next()) {
        const auto id = rows.text(0);
        if (id.starts_with("musicbrainz-recording:")) mbids.emplace(id);
        else if (id.starts_with("isrc:")) isrcs.emplace(id);
    }
}

bool copiesCompatible(const ContentCopy &left, const ContentCopy &right)
{
    if (left.duration <= 0 || right.duration <= 0) return false;
    const auto longer = std::max(left.duration, right.duration);
    const auto shorter = std::min(left.duration, right.duration);
    if (longer - shorter > std::max<RowId>(3000, shorter / 50)) return false;
    if (!left.titleFold.empty() && !right.titleFold.empty() && left.titleFold != right.titleFold) return false;
    if (!left.performerFold.empty() && !right.performerFold.empty() && left.performerFold != right.performerFold) return false;
    if (!left.recordingMbidFold.empty() && !right.recordingMbidFold.empty() && left.recordingMbidFold != right.recordingMbidFold)
        return false;
    const auto disjoint = [](const std::set<std::string> &a, const std::set<std::string> &b) {
        if (a.empty() || b.empty()) return false;
        return std::ranges::none_of(a, [&](const auto &item) { return b.contains(item); });
    };
    if (disjoint(left.acceptedMbids, right.acceptedMbids) || disjoint(left.acceptedIsrcs, right.acceptedIsrcs))
        return false;
    return true;
}

WorkOutcome planContentMatches(const Database &db, const ApplyFileBindings &command, RootCoverage &coverage,
    GraphBudget &budget, std::vector<Action> &actions)
{
    if (!hasTable(db, "ops_binding_content_work") || !hasTable(db, "ops_binding_content_match_policy")
        || !hasTable(db, "ops_binding_audio_proof"))
        return {};
    const bool policyChanged = !Query(db, R"(SELECT 1 FROM ops_binding_content_match_policy
        WHERE singleton=1 AND local_content_match=?1)", RowId(command.localContentMatch)).next();
    if (policyChanged && command.selection)
        fail(CoreErrorCode::Rejected, "The binding selection must use the current isolated policy");
    if (policyChanged) {
        write(db, R"(INSERT INTO ops_binding_content_match_policy VALUES(1,?1)
            ON CONFLICT(singleton) DO UPDATE SET local_content_match=excluded.local_content_match)",
            RowId(command.localContentMatch));
        if (command.localContentMatch) {
            Query audioRows(db, R"(SELECT DISTINCT ap.audio_basis,ap.audio_digest,ap.rate,ap.frames,ap.channels,ap.bit_depth
                FROM ops_binding_audio_proof ap JOIN ops_binding_content w
                    ON w.file_rid=ap.file_rid AND w.version=ap.version)");
            while (audioRows.next()) {
                enqueueContentKey(db, audioContentKey(audioRows.text(0), audioRows.text(1),
                    audioRows.integer(2), audioRows.integer(3), audioRows.integer(4), audioRows.integer(5)));
            }
            Query wholeRows(db, R"(SELECT DISTINCT w.whole FROM ops_binding_content w
                WHERE w.whole IS NOT NULL AND NOT EXISTS (SELECT 1 FROM ops_binding_audio_proof ap
                    WHERE ap.file_rid=w.file_rid AND ap.version=w.version))");
            while (wholeRows.next()) enqueueContentKey(db, wholeContentKey(wholeRows.text(0)));
        }
        write(db, "UPDATE ops_binding_content_work SET pending=1,reason='pending' WHERE pending<>1");
    }
    if (!command.localContentMatch || command.roots.empty() || command.selection) return {};

    Query queuedRows(db, R"(SELECT content_key FROM ops_binding_content_work
        WHERE pending IN (1,2) ORDER BY content_key LIMIT ?1)", static_cast<RowId>(bindingWorkPage + 1));
    std::vector<std::string> keys;
    while (queuedRows.next()) keys.emplace_back(queuedRows.text(0));
    const bool more = keys.size() > bindingWorkPage;
    if (more) keys.resize(bindingWorkPage);
    if (keys.empty()) return {};

    // The limit bounds one commit. Keys that do not fit stay queued for the
    // next one, and only a key over the limit by itself is withheld.
    const auto startActions = actions.size();
    std::vector<std::pair<std::string, std::string_view>> evaluated;
    evaluated.reserve(keys.size());
    bool limited = false;
    bool full = false;
    const auto cap = static_cast<RowId>(maxBucketEntries + 1);

    for (const auto &contentKey : keys) {
        budget.step();
        std::optional<ParsedAudioKey> parsedAudio;
        std::string wholeDigest;
        if (contentKey.starts_with("audio:")) {
            parsedAudio = parseAudioContentKey(contentKey);
            if (!parsedAudio) {
                evaluated.emplace_back(contentKey, "malformed");
                continue;
            }
        } else if (contentKey.starts_with("whole:") && contentKey.size() == 70) {
            wholeDigest = contentKey.substr(6);
        } else {
            evaluated.emplace_back(contentKey, "malformed");
            continue;
        }

        std::optional<Query> rows;
        if (parsedAudio) {
            rows.emplace(db, R"(SELECT w.file_rid,c.recording,c.evidence,w.duration,w.description,
                r.absolute_path,p.relative_path,w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,
                walked.root,w.root_device,w.root_inode,p.root,walked.device
                FROM ops_binding_audio_proof ap
                JOIN ops_binding_content w ON w.file_rid=ap.file_rid AND w.version=ap.version
                JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
                JOIN ops_file_placement p ON p.file_rid=w.file_rid JOIN ops_file_root r ON r.root=p.root
                LEFT JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
                    AND walked.inode=w.root_inode
                WHERE p.present=1 AND p.pending=0 AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
                    AND c.mtime_nanoseconds IS p.mtime_nanoseconds
                    AND ap.audio_basis=?1 AND ap.audio_digest=?2 AND ap.rate=?3 AND ap.frames=?4
                    AND ap.channels=?5 AND ap.bit_depth=?6
                ORDER BY c.recording, w.file_rid LIMIT ?7)",
                parsedAudio->basis, parsedAudio->digest, parsedAudio->rate, parsedAudio->frames,
                parsedAudio->channels, parsedAudio->bitDepth, cap);
        } else {
            rows.emplace(db, R"(SELECT w.file_rid,c.recording,c.evidence,w.duration,w.description,
                r.absolute_path,p.relative_path,w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,
                walked.root,w.root_device,w.root_inode,p.root,walked.device
                FROM ops_binding_content w
                JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
                JOIN ops_file_placement p ON p.file_rid=w.file_rid JOIN ops_file_root r ON r.root=p.root
                LEFT JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
                    AND walked.inode=w.root_inode
                WHERE p.present=1 AND p.pending=0 AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
                    AND c.mtime_nanoseconds IS p.mtime_nanoseconds
                    AND w.whole=?1 AND NOT EXISTS (SELECT 1 FROM ops_binding_audio_proof ap
                        WHERE ap.file_rid=w.file_rid AND ap.version=w.version)
                ORDER BY c.recording, w.file_rid LIMIT ?2)",
                wholeDigest, cap);
        }

        std::vector<ContentCopy> copies;
        std::set<std::string> seenRecordings;
        bool incomplete = false;
        bool inputLimit = false;
        std::size_t scanned = 0;
        while (rows->next()) {
            budget.step();
            if (++scanned > maxBucketEntries) {
                inputLimit = true;
                break;
            }
            const auto rootPath = rows->text(5);
            if (!std::ranges::binary_search(command.roots, rootPath)) continue;
            const auto path = locator(rootPath, rows->text(6));
            if (rows->null(11) || rows->null(15)
                || !muzaiten::fs_identity::deviceStringsMatchPersisted(rows->text(12), rows->text(15))
                || !coverage.complete(rows->integer(14))
                || !currentRoot(rootPath, rows->text(12), rows->text(13))
                || !unchanged(path, rows->text(7), rows->text(8), rows->integer(9), rows->integer(10))) {
                incomplete = true;
                continue;
            }
            const std::string rec(rows->text(1));
            if (!seenRecordings.insert(rec).second) continue;
            ContentCopy copy;
            copy.fileRid = rows->integer(0);
            copy.recording = rec;
            copy.evidence = std::string(rows->text(2));
            copy.duration = rows->integer(3);
            copy.nativePath = path;
            if (!rows->null(4)) {
                const auto desc = decodeRecord(rows->bytes(4));
                const auto &arr = items(&desc);
                if (arr.size() == 9) {
                    copy.titleFold = foldSimpleAscii(asText(arr[0]));
                    copy.performerFold = foldSimpleAscii(asText(arr[1]));
                    copy.recordingMbidFold = foldSimpleAscii(asText(arr[6]));
                }
            }
            collectAcceptedIdentifiers(db, copy.recording, copy.acceptedMbids, copy.acceptedIsrcs);
            copies.push_back(std::move(copy));
        }

        if (inputLimit) {
            evaluated.emplace_back(contentKey, "input-limit");
            continue;
        }
        if (incomplete) {
            evaluated.emplace_back(contentKey, "incomplete");
            continue;
        }
        if (copies.size() < 2) {
            evaluated.emplace_back(contentKey, "single");
            continue;
        }

        // Digital silence guard: do not auto-merge silent audio files.
        bool silent = false;
        if (parsedAudio && parsedAudio->basis == audioBasisName(ContentBasis::FlacStreamInfoMd5)) {
            const auto bytesPerSample = static_cast<std::uint64_t>((parsedAudio->bitDepth + 7) / 8);
            const auto samples = static_cast<std::uint64_t>(parsedAudio->frames) * static_cast<std::uint64_t>(parsedAudio->channels);
            const auto uncompressedBytes = bytesPerSample > 0 && samples <= std::numeric_limits<std::uint64_t>::max() / bytesPerSample
                ? samples * bytesPerSample : std::numeric_limits<std::uint64_t>::max();
            silent = FileContentProof::isZeroMd5(parsedAudio->digest, uncompressedBytes);
        } else {
            silent = FileContentProof::isSilentWaveFile(copies.front().nativePath);
        }
        if (silent) {
            evaluated.emplace_back(contentKey, "silence");
            continue;
        }

        // Partition into mutually compatible clusters (sorted by recording id).
        std::vector<std::vector<const ContentCopy *>> clusters;
        for (const auto &copy : copies) {
            bool placed = false;
            for (auto &cluster : clusters) {
                if (std::ranges::all_of(cluster, [&](const ContentCopy *member) {
                        return copiesCompatible(*member, copy);
                    })) {
                    cluster.push_back(&copy);
                    placed = true;
                    break;
                }
            }
            if (!placed) clusters.push_back({&copy});
        }

        const auto keyActions = actions.size();
        bool overLimit = false;
        bool linkedAny = false;
        bool blockedByConflict = false;
        for (const auto &cluster : clusters) {
            if (cluster.size() < 2) continue;
            const auto &anchor = *cluster.front();
            const auto component = readCanonical(db, AliasRelation::SameAs, anchor.recording, GraphTrust{}, budget);
            for (std::size_t i = 1; i < cluster.size(); ++i) {
                const auto &other = *cluster[i];
                if (std::ranges::find(component.members, other.recording) != component.members.end()) {
                    linkedAny = true;
                    continue;
                }
                const auto [first, second] = std::minmax(anchor.recording, other.recording);
                const LinkKey link{first, "same-as", EntityTarget{second}};
                if (auto change = action(db, localContentMatchRule, contentKey, link, true,
                        {anchor.evidence, other.evidence}, budget)) {
                    actions.push_back(std::move(*change));
                    linkedAny = true;
                    if (actions.size() - startActions > command.changeLimit) {
                        overLimit = true;
                        break;
                    }
                } else {
                    blockedByConflict = true;
                }
            }
            if (overLimit) break;
        }
        if (overLimit) {
            actions.resize(keyActions);
            if (keyActions != startActions) {
                full = true;
                break;
            }
            limited = true;
            evaluated.emplace_back(contentKey, "change-limit");
            continue;
        }
        evaluated.emplace_back(contentKey, linkedAny ? "qualified"
            : (blockedByConflict ? "standing-negative" : "conflicting-metadata"));
    }

    for (const auto &[key, reason] : evaluated) {
        const Work state = reason == "incomplete" || reason == "input-limit" || reason == "change-limit"
            ? Work::Withheld : Work::Settled;
        write(db, "UPDATE ops_binding_content_work SET pending=?2,reason=?3 WHERE content_key=?1",
            key, static_cast<RowId>(state), reason);
    }
    return {.more = more || full, .limited = limited};
}

}

void setBindingInstallation(const Database &db)
{
    const auto *path = sqlite3_db_filename(db.get(), "main");
    struct stat info {};
    if (!path || lstat(path, &info) != 0 || !S_ISREG(info.st_mode))
        fail(CoreErrorCode::Storage, "Unable to identify the local binding installation");
    const auto fsid = muzaiten::fs_identity::filesystemIdForPath(path);
    const auto volume = muzaiten::fs_identity::stableVolumeToken(static_cast<std::uint64_t>(info.st_dev), fsid);
    write(db, "INSERT INTO ops_binding_installation VALUES(1,?1,?2)",
        volume, std::to_string(info.st_ino));
}

bool checkBindingInstallation(const Database &db)
{
    const auto *path = sqlite3_db_filename(db.get(), "main");
    struct stat info {};
    if (!path || lstat(path, &info) != 0 || !S_ISREG(info.st_mode)) return false;
    Query row(db, "SELECT device,inode FROM ops_binding_installation WHERE singleton=1");
    if (!row.next() || row.text(1) != std::to_string(info.st_ino)) return false;
    const auto fsid = muzaiten::fs_identity::filesystemIdForPath(path);
    return muzaiten::fs_identity::volumeTokenMatches(row.text(0), static_cast<std::uint64_t>(info.st_dev), fsid);
}

CoreCommandOutcome stageBindingRestore(const Database &db, const StageFileBindingRestore &command)
{
    const auto current = readInstallation(db);
    const auto &proof = command.proof;
    if (!proof || proof->destination() != current.localGeneration || !checkBindingInstallation(db))
        fail(CoreErrorCode::StaleRevision, "Local restore proof belongs to another installation");
    for (const auto &source : proof->sources()) {
        const auto uid = identityRow(db, source.file);
        if (!uid || !identityRow(db, source.target) || !identityRow(db, source.recording) || !identityRow(db, source.evidence))
            fail(CoreErrorCode::Unheld, "The private bundle did not admit the restored source");
        const auto accepted = readLinkHeads(db, {source.file, "file-of", EntityTarget{source.target}},
            {AssertionTrust::Scope::All, {}});
        if (accepted.state != LinkState::Accepted || accepted.negative || accepted.heads.ids != source.heads)
            fail(CoreErrorCode::Rejected, "The restored binding differs from its local provenance");
        const auto parents = encodeRecord(identifiers(source.heads));
        const auto plays = encodeRecord(identifiers(source.playHeads));
        write(db, R"(INSERT INTO ops_binding_restore VALUES(
            ?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,'pending')
            ON CONFLICT(file_rid,target) DO NOTHING)", *uid, source.target, source.recording, source.evidence,
            source.root, source.relative, source.rootDevice, source.rootInode, source.digest,
            proof->generation(), proof->origin(), proof->stamp(), proof->bundleDigest(), ByteView(parents), ByteView(plays));
    }
    return {current.frontier, !proof->sources().empty(), false, {}};
}

// Whether a scan found the file at both tracks with the same disc number.
bool sameDisc(const Database &db, RowId file, std::string_view left, std::string_view right)
{
    Query capture(db, "SELECT assignments FROM ops_file_capture WHERE file_rid=?1", file);
    if (!capture.next()) return false;
    const auto assignments = decodeRecord(capture.bytes(0));
    const auto *slots = get<Value::Map>(&assignments);
    if (!slots) return false;
    constexpr std::string_view track = "track/";
    std::set<std::string_view> discs[2];
    for (const auto &[key, value] : *slots) {
        const auto *name = get<std::string>(&key), *id = get<std::string>(&value);
        if (!name || !id || !name->starts_with(track)) continue;
        const auto place = std::string_view(*name).substr(track.size());
        const auto disc = place.substr(0, place.find('/'));
        if (*id == left) discs[0].insert(disc);
        if (*id == right) discs[1].insert(disc);
    }
    return discs[0].size() == 1 && discs[0] == discs[1];
}

bool provisionalScannerRecording(const Database &db, RowId former, std::string_view recordingId,
    std::optional<std::string_view> captureTrack)
{
    const auto recordingRid = identityRow(db, recordingId);
    if (!recordingRid) return false;
    const auto writerOriginRid = identityRow(db, readInstallation(db).writerOrigin);
    if (!writerOriginRid) return false;
    const auto formerId = publicId(db, former);
    const auto captureTrackRid = captureTrack ? identityRow(db, *captureTrack) : std::optional<RowId>{};

    Query links(db, R"(SELECT k.k,k.from_rid,k.relation,k.to_rid,h.rid
        FROM link_key k JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid
        WHERE k.from_rid=?1 AND l.state<>'retracted'
        UNION ALL
        SELECT k.k,k.from_rid,k.relation,k.to_rid,h.rid
        FROM link_key k JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid
        WHERE k.to_rid=?1 AND k.from_rid<>?1 AND l.state<>'retracted')", *recordingRid);
    while (links.next()) {
        const auto keyId = links.integer(0);
        const auto fromRid = links.integer(1);
        const auto relation = links.text(2);
        const auto toRid = links.null(3) ? std::optional<RowId>{} : std::optional<RowId>(links.integer(3));
        const auto headRid = links.integer(4);
        if (relation == "file-of" && fromRid == former && toRid == *recordingRid) {
            if (!Query(db, "SELECT 1 FROM ops_binding_scan_recording WHERE file_rid=?1 AND revision_rid=?2",
                    former, headRid).next())
                return false;
        } else if (relation == "same-as") {
            if (!Query(db, "SELECT 1 FROM ops_binding_revision WHERE revision=?1 AND rule IN (?2,?3)",
                    headRid, recordingMbidRule, localContentMatchRule).next())
                return false;
        } else if (relation == "identified-by" && fromRid == *recordingRid) {
            if (!Query(db, "SELECT 1 FROM ops_binding_revision WHERE revision=?1 AND rule=?2",
                    headRid, fileTagRule).next())
                return false;
        } else if (relation == "plays-recording" && toRid == *recordingRid) {
            // A new track number gives the file another track. The one that the scan
            // gave it before still plays the recording. The same sound on another
            // disc can be another song.
            if (!captureTrackRid) return false;
            if (fromRid == *captureTrackRid
                    ? !scannerPlaysRecordingHead(db, *writerOriginRid, formerId, fromRid, keyId, headRid)
                    : !sameDisc(db, former, *captureTrack, publicId(db, fromRid))
                        || !provisionalScannerTrack(db, former, publicId(db, fromRid), recordingId))
                return false;
        } else {
            return false;
        }
    }
    if (Query(db, "SELECT 1 FROM annotation_key WHERE subject_rid=?1 LIMIT 1", *recordingRid).next())
        return false;
    if (Query(db, "SELECT 1 FROM ext_about WHERE target_rid=?1 LIMIT 1", *recordingRid).next())
        return false;
    if (Query(db, "SELECT 1 FROM cites WHERE cited_rid=?1 LIMIT 1", *recordingRid).next())
        return false;
    if (!provisionalScannerEvidence(db, *recordingRid, *writerOriginRid, formerId))
        return false;
    if (Query(db, "SELECT 1 FROM ops_file_capture WHERE recording=?1 AND file_rid<>?2 LIMIT 1",
            recordingId, former).next())
        return false;
    if (Query(db, R"(SELECT 1 FROM link_key k JOIN ops_binding_source s ON s.file_rid=k.from_rid AND s.target=k.to_term
            WHERE k.to_rid=?1 AND k.relation='file-of' LIMIT 1)", *recordingRid).next())
        return false;
    if (Query(db, "SELECT 1 FROM ops_binding_restore WHERE recording=?1 OR target=?1 LIMIT 1", recordingId).next())
        return false;
    if (Query(db, "SELECT 1 FROM ops_observation_identity WHERE public_id=?1 LIMIT 1", recordingId).next())
        return false;
    if (hasTable(db, "ops_observation_identity_v29")
        && Query(db, "SELECT 1 FROM ops_observation_identity_v29 WHERE public_id=?1 LIMIT 1", recordingId).next())
        return false;
    if (hasTable(db, "occurrence")
        && Query(db, "SELECT 1 FROM occurrence WHERE recording_rid=?1 OR bound_to_rid=?1 LIMIT 1", *recordingRid).next())
        return false;
    if (hasTable(db, "ops_rating_act")
        && Query(db, "SELECT 1 FROM ops_rating_act WHERE recording=?1 LIMIT 1", recordingId).next())
        return false;
    return true;
}

bool provisionalScannerTrack(const Database &db, RowId former, std::string_view trackId,
    std::string_view recordingId)
{
    const auto trackRid = identityRow(db, trackId);
    const auto recordingRid = identityRow(db, recordingId);
    const auto writerOriginRid = identityRow(db, readInstallation(db).writerOrigin);
    if (!trackRid || !recordingRid || !writerOriginRid) return false;
    Query owner(db, "SELECT release_rid FROM track WHERE track_rid=?1", *trackRid);
    if (!owner.next()) return false;
    const auto releaseRid = owner.integer(0);
    if (Query(db, "SELECT 1 FROM track WHERE release_rid=?1 AND track_rid<>?2 LIMIT 1", releaseRid, *trackRid).next())
        return false;
    if (Query(db, "SELECT 1 FROM track_owner WHERE release_rid=?1 AND track_rid<>?2 LIMIT 1", releaseRid, *trackRid).next())
        return false;
    const auto formerId = publicId(db, former);
    const auto releaseId = publicId(db, releaseRid);

    for (const auto subjectRid : {*trackRid, releaseRid}) {
        Query links(db, R"(SELECT k.k,k.from_rid,k.relation,k.to_rid,h.rid
            FROM link_key k JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid
            WHERE k.from_rid=?1 AND l.state<>'retracted'
            UNION ALL
            SELECT k.k,k.from_rid,k.relation,k.to_rid,h.rid
            FROM link_key k JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid
            WHERE k.to_rid=?1 AND k.from_rid<>?1 AND l.state<>'retracted')", subjectRid);
        while (links.next()) {
            const auto keyId = links.integer(0);
            const auto fromRid = links.integer(1);
            const auto relation = links.text(2);
            const auto toRid = links.null(3) ? std::optional<RowId>{} : std::optional<RowId>(links.integer(3));
            const auto headRid = links.integer(4);
            if (relation == "file-of" && fromRid == former && toRid == *trackRid) {
                if (!Query(db, "SELECT 1 FROM ops_file_slot_assertion WHERE file_rid=?1 AND track_rid=?2 AND revision_rid=?3",
                        former, *trackRid, headRid).next())
                    return false;
            } else if (relation == "identified-by" && (fromRid == *trackRid || fromRid == releaseRid)) {
                if (!Query(db, "SELECT 1 FROM ops_binding_revision WHERE revision=?1 AND rule=?2",
                        headRid, fileTagRule).next())
                    return false;
            } else if (relation == "plays-recording" && fromRid == *trackRid && toRid == *recordingRid) {
                if (!scannerPlaysRecordingHead(db, *writerOriginRid, formerId, *trackRid, keyId, headRid))
                    return false;
            } else {
                return false;
            }
        }
    }
    if (Query(db, "SELECT 1 FROM annotation_key WHERE subject_rid IN (?1,?2) LIMIT 1", *trackRid, releaseRid).next())
        return false;
    if (Query(db, "SELECT 1 FROM ext_about WHERE target_rid IN (?1,?2) LIMIT 1", *trackRid, releaseRid).next())
        return false;
    if (Query(db, "SELECT 1 FROM cites WHERE cited_rid IN (?1,?2) LIMIT 1", *trackRid, releaseRid).next())
        return false;
    if (!provisionalScannerEvidence(db, *trackRid, *writerOriginRid, formerId)
        || !provisionalScannerEvidence(db, releaseRid, *writerOriginRid, formerId))
        return false;
    // Each file that a scan captured with the track also has a link to it.
    if (Query(db, R"(SELECT 1 FROM link_key k JOIN ops_file_capture c ON c.file_rid=k.from_rid
            WHERE k.to_rid=?1 AND k.relation='file-of' AND k.from_rid<>?2 AND c.track=?3 LIMIT 1)",
            *trackRid, former, trackId).next())
        return false;
    if (Query(db, R"(SELECT 1 FROM link_key k JOIN ops_binding_source s ON s.file_rid=k.from_rid AND s.target=k.to_term
            WHERE k.to_rid=?1 AND k.relation='file-of' LIMIT 1)", *trackRid).next())
        return false;
    if (Query(db, "SELECT 1 FROM ops_binding_restore WHERE target=?1 LIMIT 1", trackId).next())
        return false;
    if (Query(db, "SELECT 1 FROM ops_observation_identity WHERE public_id IN (?1,?2) LIMIT 1",
            trackId, releaseId).next())
        return false;
    if (hasTable(db, "ops_observation_identity_v29")
        && Query(db, "SELECT 1 FROM ops_observation_identity_v29 WHERE public_id IN (?1,?2) LIMIT 1",
            trackId, releaseId).next())
        return false;
    if (hasTable(db, "occurrence")
        && Query(db, "SELECT 1 FROM occurrence WHERE bound_to_rid IN (?1,?2) LIMIT 1", *trackRid, releaseRid).next())
        return false;
    return true;
}

void saveBindingContent(const Database &db, RowId file, RowId version, const CompleteFileCapture &command)
{
    const auto &proof = command.content;
    const auto observedRoot = proof ? std::optional(proof->root()) : command.rootIdentity;
    const auto fileDevice = std::to_string(command.witness.device);
    const auto fileInode = std::to_string(command.witness.inode);
    const bool hasAudioTable = hasTable(db, "ops_binding_audio_proof");
    const auto priorContentKey = currentContentKey(db, file);
    Query current(db, R"(SELECT file_device,file_inode,ctime_seconds,ctime_nanoseconds,whole,root_device,root_inode
        FROM ops_binding_content WHERE file_rid=?1)", file);
    if (current.next() && muzaiten::fs_identity::deviceStringsMatchPersisted(current.text(0), fileDevice)
        && current.text(1) == fileInode
        && current.integer(2) == command.witness.ctimeSeconds
        && current.integer(3) == command.witness.ctimeNanoseconds) {
        const bool hasStoredAudio = hasAudioTable
            && Query(db, "SELECT 1 FROM ops_binding_audio_proof WHERE file_rid=?1", file).next();
        const bool hasStoredProof = !current.null(4) || hasStoredAudio;
        bool keepExisting = false;
        if (proof) {
            const bool audioSatisfied = !proof->audio() || hasStoredAudio;
            const bool wholeSatisfied = !proof->whole() || !current.null(4);
            keepExisting = hasStoredProof && audioSatisfied && wholeSatisfied
                && !current.null(5) && !current.null(6)
                && muzaiten::fs_identity::deviceStringsMatchPersisted(current.text(5), std::to_string(proof->root().device))
                && current.text(6) == std::to_string(proof->root().inode);
        } else if (observedRoot) {
            keepExisting = !current.null(5) && !current.null(6)
                && muzaiten::fs_identity::deviceStringsMatchPersisted(current.text(5), std::to_string(observedRoot->device))
                && current.text(6) == std::to_string(observedRoot->inode);
        } else if (!hasStoredProof && current.null(5) && current.null(6)) {
            keepExisting = true;
        } else if (hasStoredProof && !current.null(5) && !current.null(6)) {
            Query root(db, "SELECT absolute_path FROM ops_file_root WHERE root=?1", command.target.scan.root);
            keepExisting = root.next() && verifyAnchoredLocation(root.text(0), command.target.relativePath,
                current.text(5), current.text(6), command.witness, /*allowPersistedAnonymousRoot=*/true);
        }
        if (keepExisting) {
            const auto refreshedRootDevice = observedRoot
                ? std::optional(std::to_string(observedRoot->device))
                : (current.null(5) ? std::nullopt : std::optional(std::string(current.text(5))));
            write(db, "UPDATE ops_binding_content SET version=?2,file_device=?3,root_device=?4 WHERE file_rid=?1",
                file, version, fileDevice, refreshedRootDevice);
            if (hasAudioTable)
                write(db, "UPDATE ops_binding_audio_proof SET version=?2 WHERE file_rid=?1", file, version);
            return;
        }
    }
    const auto rootDevice = observedRoot ? std::optional(std::to_string(observedRoot->device)) : std::nullopt;
    const auto rootInode = observedRoot ? std::optional(std::to_string(observedRoot->inode)) : std::nullopt;
    write(db, R"(INSERT INTO ops_binding_content(file_rid,first_serial,version,duration,
            root_device,root_inode,file_device,file_inode,ctime_seconds,ctime_nanoseconds)
        VALUES(?1,(SELECT COALESCE(max(serial),0)+1 FROM ops_stamp),?2,?3,?4,?5,?6,?7,?8,?9)
        ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version,
        root_device=excluded.root_device,root_inode=excluded.root_inode,
        file_device=excluded.file_device,file_inode=excluded.file_inode,ctime_seconds=excluded.ctime_seconds,
        ctime_nanoseconds=excluded.ctime_nanoseconds,whole=NULL,pcm=NULL,
        rate=NULL,frames=NULL,duration=excluded.duration,description=NULL)", file, version, command.tags.duration,
        rootDevice, rootInode, fileDevice, fileInode, command.witness.ctimeSeconds, RowId(command.witness.ctimeNanoseconds));
    if (hasAudioTable)
        write(db, "DELETE FROM ops_binding_audio_proof WHERE file_rid=?1", file);
    if (!proof) {
        if (priorContentKey) enqueueContentKey(db, *priorContentKey);
        return;
    }
    if (proof->witness() != command.witness || proof->duration() != command.tags.duration)
        fail(CoreErrorCode::Rejected, "Content proof is for another file read");
    const auto fields = encodeRecord(identifiers(proof->description()));
    const auto &whole = proof->whole();
    const auto &pcm = proof->pcm();
    const auto &audio = proof->audio();
    write(db, R"(UPDATE ops_binding_content SET root_device=?2,root_inode=?3,file_device=?4,file_inode=?5,
        ctime_seconds=?6,ctime_nanoseconds=?7,whole=?8,pcm=?9,rate=?10,frames=?11,duration=?12,description=?13
        WHERE file_rid=?1)", file, std::to_string(proof->root().device), std::to_string(proof->root().inode),
        std::to_string(command.witness.device), std::to_string(command.witness.inode),
        command.witness.ctimeSeconds, RowId(command.witness.ctimeNanoseconds),
        whole ? std::optional(whole->sha256) : std::nullopt,
        pcm ? std::optional(pcm->sha256) : std::nullopt,
        pcm ? std::optional<RowId>(pcm->sampleRate) : std::nullopt,
        pcm ? std::optional<RowId>(static_cast<RowId>(pcm->frames)) : std::nullopt, proof->duration(), ByteView(fields));
    if (hasAudioTable && audio) {
        write(db, R"(INSERT INTO ops_binding_audio_proof(file_rid,version,audio_basis,audio_digest,rate,frames,channels,bit_depth)
            VALUES(?1,?2,?3,?4,?5,?6,?7,?8)
            ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version,audio_basis=excluded.audio_basis,
            audio_digest=excluded.audio_digest,rate=excluded.rate,frames=excluded.frames,
            channels=excluded.channels,bit_depth=excluded.bit_depth)",
            file, version, audioBasisName(audio->basis), audio->sha256,
            RowId(audio->sampleRate), static_cast<RowId>(audio->frames),
            RowId(audio->channels), RowId(audio->bitDepth));
    }
    if (whole) {
        write(db, R"(UPDATE ops_binding_loss SET reason='pending' WHERE reason NOT IN ('pending','qualified')
            AND file_rid IN (SELECT file_rid FROM ops_binding_content WHERE whole=?1))", whole->sha256);
        write(db, "UPDATE ops_binding_restore SET status='pending' WHERE digest=?1 AND status='candidate'",
            whole->sha256);
    }
    if (pcm) {
        write(db, R"(UPDATE ops_binding_loss SET reason='pending' WHERE reason NOT IN ('pending','qualified')
            AND file_rid IN (SELECT file_rid FROM ops_binding_content WHERE pcm=?1 AND rate=?2 AND frames=?3))",
            pcm->sha256, RowId(pcm->sampleRate), static_cast<RowId>(pcm->frames));
    }
    if (hasAudioTable && audio) {
        write(db, R"(UPDATE ops_binding_loss SET reason='pending' WHERE file_rid IN (
            SELECT l.file_rid FROM ops_binding_loss l
            JOIN ops_binding_audio_proof ap ON ap.file_rid=l.file_rid
            WHERE l.reason NOT IN ('pending','qualified')
              AND ap.audio_basis=?1 AND ap.audio_digest=?2 AND ap.rate=?3 AND ap.frames=?4
              AND ap.channels=?5 AND ap.bit_depth=?6
            ORDER BY l.serial DESC LIMIT 32))",
            audioBasisName(audio->basis), audio->sha256, RowId(audio->sampleRate),
            static_cast<RowId>(audio->frames), RowId(audio->channels), RowId(audio->bitDepth));
    }
    std::optional<std::string> newContentKey;
    if (hasAudioTable && audio) {
        newContentKey = audioContentKey(audioBasisName(audio->basis), audio->sha256,
            RowId(audio->sampleRate), static_cast<RowId>(audio->frames),
            RowId(audio->channels), RowId(audio->bitDepth));
    } else if (whole) {
        newContentKey = wholeContentKey(whole->sha256);
    }
    if (priorContentKey && priorContentKey != newContentKey) enqueueContentKey(db, *priorContentKey);
    if (newContentKey) enqueueContentKey(db, *newContentKey);
}

bool bindingMovesHold(const Database &db, RowId file, std::string_view evidence)
{
    const bool audio = hasTable(db, "ops_binding_audio_proof");
    return !Query(db, std::string("SELECT 1 FROM ops_binding_source s JOIN ops_binding_content w ON w.file_rid=s.file_rid ")
        + (audio ? "LEFT JOIN ops_binding_audio_proof ap ON ap.file_rid=s.file_rid " : "")
        + "WHERE s.file_rid=?1 AND s.capture_evidence=?2 AND s.rule=?3 AND (s.digest='' OR "
          "(s.digest IS NOT w.whole AND s.digest IS NOT 'inode:'||w.file_inode AND "
        + (audio ? "s.digest IS NOT ap.audio_basis||':'||ap.audio_digest AND COALESCE(w.whole,ap.audio_digest) IS NOT NULL))"
                 : "w.whole IS NOT NULL))"), file, evidence, localMoveRule).next();
}

// Settling a published rating looks for the move under the capture that the
// rating was authorized for, and advances it itself.
static bool settlesRating(const Database &db, RowId file)
{
    return Query(db, R"(SELECT 1 FROM ops_rating_intent i JOIN ops_rating_publication p ON p.intent=i.intent
            WHERE i.file_rid=?1 AND p.settled=0 LIMIT 1)", file).next();
}

void dropBindingMoves(const Database &db, RowId file, std::string_view evidence)
{
    if (settlesRating(db, file)) return;
    write(db, "UPDATE ops_binding_source SET digest='' WHERE file_rid=?1 AND capture_evidence=?2 AND rule=?3",
        file, evidence, localMoveRule);
}

void advanceBindingMoves(const Database &db, RowId file, std::string_view priorEvidence, std::string_view evidence)
{
    if (settlesRating(db, file)) return;
    write(db, hasTable(db, "ops_binding_audio_proof")
        ? R"(UPDATE ops_binding_source SET capture_evidence=?3,
            digest=COALESCE((SELECT w.whole FROM ops_binding_content w WHERE w.file_rid=?1),
                (SELECT ap.audio_basis||':'||ap.audio_digest FROM ops_binding_audio_proof ap WHERE ap.file_rid=?1),digest)
            WHERE file_rid=?1 AND capture_evidence=?2 AND rule=?4)"
        : R"(UPDATE ops_binding_source SET capture_evidence=?3,
            digest=COALESCE((SELECT w.whole FROM ops_binding_content w WHERE w.file_rid=?1),digest)
            WHERE file_rid=?1 AND capture_evidence=?2 AND rule=?4)", file, priorEvidence, evidence, localMoveRule);
}

void recordBindingWalk(const Database &db, const FinishFileScan &command)
{
    if (!command.succeeded || !command.walk) {
        write(db, "DELETE FROM ops_binding_root WHERE root=?1", command.scan.root);
        return;
    }
    const bool firstCoverage = !Query(db, "SELECT 1 FROM ops_binding_root WHERE root=?1 AND overflow=0", command.scan.root).next();
    const auto &walk = *command.walk;
    if (walk.scan() != command.scan || findFileRoot(db, walk.root()) != command.scan)
        fail(CoreErrorCode::StaleRevision, "Completed walk belongs to another scan");
    if (!currentRootExact(walk.root(), walk.identity().device, walk.identity().inode))
        fail(CoreErrorCode::StaleRevision, "Completed walk scan root changed before acknowledgement");
    for (const auto &change : walk.changes()) {
        const auto placement = readFilePlacement(db, command.scan.root, change.relativePath);
        if (!placement || placement->handle.version <= change.expectedVersion.value_or(0)
            || placement->present != change.signature.has_value()
            || (change.signature && placement->signature != *change.signature))
            fail(CoreErrorCode::StaleRevision, "Completed walk lacks its placement receipt");
    }
    write(db, R"(INSERT INTO ops_binding_root VALUES(?1,?2,?3,?4,?5)
        ON CONFLICT(root) DO UPDATE SET epoch=excluded.epoch,device=excluded.device,
        inode=excluded.inode,overflow=excluded.overflow)", command.scan.root, command.scan.epoch,
        std::to_string(walk.identity().device), std::to_string(walk.identity().inode), RowId(walk.overLimit()));
    if (!walk.overLimit()) {
        wakeBindingRoot(db, command.scan.root);
        if (firstCoverage || !walk.changes().empty()) {
            write(db, "UPDATE ops_binding_loss SET reason='pending' WHERE root=?1 AND reason NOT IN ('pending','qualified')",
                command.scan.root);
            write(db, "UPDATE ops_binding_restore SET status='pending' WHERE root=?1 AND status='candidate'", walk.root());
        }
    }
}

bool retiredScannerBinding(const Database &db, std::string_view file)
{
    return Query(db, R"(SELECT 1 FROM identity i JOIN ops_binding_scan_recording s ON s.file_rid=i.rid
        JOIN link l ON l.rid=s.revision_rid WHERE i.public_id=?1 AND l.state='retracted'
        UNION ALL SELECT 1 FROM identity i JOIN ops_file_slot_assertion s ON s.file_rid=i.rid
        JOIN identity track ON track.rid=s.track_rid
        JOIN ops_file_capture c ON c.file_rid=s.file_rid AND c.track=track.public_id
        JOIN link l ON l.rid=s.revision_rid JOIN ops_binding_revision b ON b.revision=l.rid
        WHERE i.public_id=?1 AND l.state='retracted' AND b.rule=?2 LIMIT 1)", file, localMoveRule).next();
}

void recordBindingPlacement(const Database &db, const FileScanToken &scan, const FilePlacement &former,
    const FilePlacementHandle &current, bool present)
{
    const auto file = *identityRow(db, former.handle.file);
    if (present) {
        if (!former.present) write(db, "DELETE FROM ops_binding_loss WHERE file_rid=?1", file);
        return;
    }
    const bool hasAudioTable = hasTable(db, "ops_binding_audio_proof");
    if (!former.present || former.pending || !Query(db, hasAudioTable
        ? R"(SELECT 1 FROM ops_binding_content w
            JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
            WHERE w.file_rid=?1 AND (w.whole IS NOT NULL OR w.file_inode IS NOT NULL
                OR EXISTS (SELECT 1 FROM ops_binding_audio_proof ap
                    WHERE ap.file_rid=w.file_rid AND ap.version=w.version))
                AND c.byte_size=?2 AND c.mtime_seconds=?3 AND c.mtime_nanoseconds IS ?4)"
        : R"(SELECT 1 FROM ops_binding_content w
            JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
            WHERE w.file_rid=?1 AND w.whole IS NOT NULL AND c.byte_size=?2 AND c.mtime_seconds=?3 AND c.mtime_nanoseconds IS ?4)",
        file, former.signature.size, former.signature.mtimeSeconds,
        former.signature.mtimeNanoseconds ? std::optional<RowId>(*former.signature.mtimeNanoseconds) : std::nullopt).next())
        return;
    write(db, R"(INSERT INTO ops_binding_loss VALUES(
        ?1,?2,?3,?4,(SELECT COALESCE(max(serial),0)+1 FROM ops_stamp),'pending')
        ON CONFLICT(file_rid) DO UPDATE SET root=excluded.root,epoch=excluded.epoch,
        version=excluded.version,serial=excluded.serial,reason='pending')", file, scan.root, scan.epoch, current.version);
}

void indexBindingCapture(const Database &db, RowId file)
{
    Query copy(db, R"(SELECT i.public_id,c.evidence FROM ops_file_capture c JOIN identity i ON i.rid=c.file_rid
        WHERE c.file_rid=?1)", file);
    if (!copy.next()) return;
    GraphBudget budget;
    Query priorClaims(db, "SELECT claim FROM ops_binding_tag_value WHERE file_rid=?1", file);
    while (priorClaims.next()) enqueue(db, fileJob, priorClaims.text(0));
    write(db, "DELETE FROM ops_binding_tag_value WHERE file_rid=?1", file);
    for (const auto &claim : fileClaims(db, copy.text(0), budget)) {
        const auto job = tagJob(claim.key);
        write(db, "INSERT INTO ops_binding_tag_value VALUES(?1,?2,?3)", file, job, claim.evidence);
        enqueue(db, fileJob, job);
    }
    Query old(db, "SELECT key FROM ops_binding_member WHERE file_rid=?1", file);
    while (old.next()) enqueue(db, bucketJob, old.text(0));
    write(db, "UPDATE ops_binding_member SET current=0 WHERE file_rid=?1", file);
    Query observed(db, R"(SELECT x.literal FROM identity i JOIN identifier_observation x ON x.rid=i.rid
        WHERE i.public_id=?1 AND x.kind=0 AND x.literal GLOB 'musicbrainz-recording:*')", copy.text(1));
    while (observed.next()) {
        const auto key = normalizeIdentifier(observed.text(0), true);
        if (!key) continue;
        write(db, R"(INSERT INTO ops_binding_member VALUES(?1,?2,1)
            ON CONFLICT(key,file_rid) DO UPDATE SET current=1)", *key, file);
        enqueue(db, bucketJob, *key);
    }
}

void queueBindingChanges(const Database &db, const CoreInvalidation &changed)
{
    if (changed.trust) {
        // Trust can change any existing independent graph decision. Revisit
        // known buckets without re-reading media or recrawling the library.
        write(db, "UPDATE ops_binding_work SET pending=1,reason='pending' WHERE scope='recording' AND pending<>1");
    }
    const auto dirtySubject = [&](std::string_view id) {
        write(db, R"(UPDATE ops_binding_work SET pending=1,reason='pending' WHERE scope='recording' AND pending<>1
            AND subject IN (SELECT m.key FROM ops_file_capture c JOIN ops_binding_member m ON m.file_rid=c.file_rid
                WHERE c.recording=?1))", id);
        write(db, R"(UPDATE ops_binding_work SET pending=1,reason='pending' WHERE scope='recording' AND pending<>1
            AND subject IN (SELECT x.normalized FROM identity i JOIN link_key k ON k.from_rid=i.rid
                JOIN identifier_link x ON x.k=k.k WHERE i.public_id=?1))", id);
    };
    if (Query(db, "SELECT 1 FROM ops_binding_work WHERE scope='recording' LIMIT 1").next()) {
        for (const auto &member : changed.aliases) {
            if (member.relation == AliasRelation::SameAs) dirtySubject(member.id);
        }
        for (const auto &id : changed.holdings) {
            if (prefix(id) == "recording") dirtySubject(id);
        }
    }
    for (const auto &link : changed.links) {
        if (link.relation == "file-of")
            write(db, R"(UPDATE ops_binding_loss SET reason='pending'
                WHERE file_rid=(SELECT rid FROM identity WHERE public_id=?1)
                AND reason='independent-support')", link.from);
        if (link.relation == "identified-by") {
            const auto *term = std::get_if<LiteralTarget>(&link.to);
            if (!term) continue;
            if (identifierNamespace(term->text) == recordingNamespace) {
                if (auto normalized = normalizeIdentifier(term->text, true))
                    write(db, "UPDATE ops_binding_work SET pending=1,reason='pending' WHERE scope='recording' AND subject=?1 AND pending<>1",
                        *normalized);
            }
            write(db, "UPDATE ops_binding_work SET pending=1,reason='pending' WHERE scope='file' AND pending<>1 AND subject=?1",
                tagJob(link));
        }
    }
}

void verifyBindingSources(const Database &db, std::string_view command)
{
    Query rows(db, R"(SELECT newRoot.absolute_path,newFile.relative_path,w.file_device,w.file_inode,
        w.ctime_seconds,w.ctime_nanoseconds,oldRoot.absolute_path,oldFile.relative_path,w.root_device,w.root_inode,
        oldProof.root_device,oldProof.root_inode,s.rule
        FROM ops_binding_source s JOIN ops_binding_content w ON w.file_rid=s.file_rid
        JOIN ops_file_placement newFile ON newFile.file_rid=s.file_rid JOIN ops_file_root newRoot ON newRoot.root=newFile.root
        LEFT JOIN ops_file_placement oldFile ON oldFile.file_rid=s.former_rid LEFT JOIN ops_file_root oldRoot ON oldRoot.root=oldFile.root
        LEFT JOIN ops_binding_content oldProof ON oldProof.file_rid=s.former_rid WHERE s.command=?1)", command);
    while (rows.next()) {
        if (!currentRoot(rows.text(0), rows.text(8), rows.text(9))
            || !unchanged(locator(rows.text(0), rows.text(1)), rows.text(2), rows.text(3), rows.integer(4), rows.integer(5))
            || (rows.text(12) == localMoveRule
                && (!currentRoot(rows.text(6), rows.text(10), rows.text(11)) || !missing(locator(rows.text(6), rows.text(7))))))
            fail(CoreErrorCode::StaleRevision, "Verified file binding placement has changed");
    }
}

void wakeBindingRoot(const Database &db, RowId root)
{
    if (unsettled(db, root)) return;
    // A renamed file without a checksum wakes nothing else once it is read.
    write(db, "UPDATE ops_binding_loss SET reason='pending' WHERE reason='source-unverified'");
    write(db, R"(UPDATE ops_binding_work SET pending=1,reason='pending'
        WHERE scope='recording' AND pending<>1 AND reason='incomplete'
        AND subject IN (SELECT key FROM ops_binding_blocked_root WHERE root=?1))", root);
    if (hasTable(db, "ops_binding_content_work"))
        write(db, "UPDATE ops_binding_content_work SET pending=1,reason='pending' WHERE reason IN ('incomplete','change-limit')");
}

void queueBindingFile(const Database &db, std::string_view file)
{
    Query claims(db, R"(SELECT c.claim FROM identity i JOIN ops_binding_tag_value c ON c.file_rid=i.rid
        WHERE i.public_id=?1)", file);
    while (claims.next()) enqueue(db, fileJob, claims.text(0));
    Query keys(db, R"(SELECT m.key FROM identity i JOIN ops_binding_member m ON m.file_rid=i.rid WHERE i.public_id=?1)", file);
    while (keys.next()) enqueue(db, bucketJob, keys.text(0));
}

void backfillBindings(const Database &db, const std::function<bool()> &cancelled)
{
    Query captures(db, "SELECT file_rid FROM ops_file_capture");
    while (captures.next()) {
        if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Binding index migration cancelled");
        indexBindingCapture(db, captures.integer(0));
    }
}

CoreCommandOutcome applyFileBindings(const Database &db, std::string_view id, const ApplyFileBindings &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    const auto installation = readInstallation(db);
    Query stamp(db, "SELECT token FROM ops_stamp ORDER BY serial DESC LIMIT 1");
    if (!stamp.next() || command.stamp != stamp.text(0) || command.generation != installation.localGeneration
        || !checkBindingInstallation(db))
        fail(CoreErrorCode::StaleRevision, "File binding cut has changed");
    if (!std::ranges::is_sorted(command.roots) || std::ranges::adjacent_find(command.roots) != command.roots.end())
        fail(CoreErrorCode::Rejected, "Binding roots must be unique and sorted");

    const auto checkSelection = [](const auto &subjects, std::size_t maxLength) {
        if (subjects.size() > maxBindingRunChanges || !std::ranges::is_sorted(subjects)
            || std::ranges::adjacent_find(subjects) != subjects.end()
            || std::ranges::any_of(subjects, [maxLength](const auto &subject) {
                return subject.empty() || subject.size() > maxLength;
            }))
            fail(CoreErrorCode::Rejected, "Invalid binding selection");
    };
    if (command.selection) {
        checkSelection(command.selection->fileClaims, 512);
        checkSelection(command.selection->recordingKeys, 128);
    }

    const bool settingChanged = !Query(db, R"(SELECT 1 FROM ops_binding_policy WHERE singleton=1
        AND file_tags=?1 AND recording_mbids=?2 AND local_moves=?3 AND restored_bindings=?4 AND change_limit=?5)", RowId(command.fileTags), RowId(command.recordingMbids),
        RowId(command.localMoves), RowId(command.restoredBindings), static_cast<RowId>(command.changeLimit)).next();
    if (settingChanged && command.selection)
        fail(CoreErrorCode::Rejected, "The binding selection must use the current isolated policy");
    if (settingChanged) {
        write(db, R"(INSERT INTO ops_binding_policy VALUES(1,?1,?2,?3,?4,?5)
            ON CONFLICT(singleton) DO UPDATE SET file_tags=excluded.file_tags,recording_mbids=excluded.recording_mbids,
            local_moves=excluded.local_moves,restored_bindings=excluded.restored_bindings,
            change_limit=excluded.change_limit)", RowId(command.fileTags), RowId(command.recordingMbids),
            RowId(command.localMoves), RowId(command.restoredBindings), static_cast<RowId>(command.changeLimit));
        write(db, "UPDATE ops_binding_work SET pending=1,reason='pending' WHERE pending<>1");
        write(db, "UPDATE ops_binding_loss SET reason='pending' WHERE reason NOT IN ('pending','qualified')");
        write(db, "UPDATE ops_binding_restore SET status='pending' WHERE status='candidate'");
        if (hasTable(db, "ops_binding_content_work"))
            write(db, "UPDATE ops_binding_content_work SET pending=1,reason='pending' WHERE reason='change-limit'");
    }
    GraphBudget budget(cancelled);
    RootCoverage coverage(db);
    std::vector<Action> actions;
    const auto *selection = command.selection ? &*command.selection : nullptr;
    WorkOutcome tags, recordings;
    if (command.fileTags)
        tags = planWork(db, fileJob, command.changeLimit, selection ? &selection->fileClaims : nullptr,
            [&](const auto &claim, auto &planned) { return planTag(db, claim, budget, planned); }, actions);
    if (command.recordingMbids)
        recordings = planWork(db, bucketJob, command.changeLimit, selection ? &selection->recordingKeys : nullptr,
            [&](const auto &key, auto &planned) { return planBucket(db, key, coverage, budget, planned, cancelled); }, actions);
    std::vector<VerifiedSource> sources;
    WorkOutcome moves, contentMatches;
    bool more = tags.more || recordings.more;
    if (!more && !selection) {
        moves = planMoves(db, command, coverage, budget, actions, sources);
        planRestores(db, command, coverage, budget, actions, sources);
        contentMatches = planContentMatches(db, command, coverage, budget, actions);
        more |= moves.more || contentMatches.more;
    }
    auto revisions = emitActions(db, id, actions, cancelled, commit);
    std::size_t newSources = 0;
    for (const auto &source : sources) {
        if (source.published) {
            const bool withdrew = std::ranges::any_of(actions, [&](const auto &item) {
                return !item.accept && item.rule == localMoveRule && item.key.from == publicId(db, source.former)
                    && endpoint(item.key) == source.target;
            });
            if (withdrew) write(db, "UPDATE ops_binding_source SET command=?3 WHERE file_rid=?1 AND target=?2",
                source.file, source.target, id);
            continue;
        }
        ++newSources;
        write(db, R"(INSERT INTO ops_binding_source VALUES(?1,?2,?3,?4,?5,?6,?7)
            ON CONFLICT(file_rid,target) DO UPDATE SET capture_evidence=excluded.capture_evidence,
            digest=excluded.digest,former_rid=excluded.former_rid,rule=excluded.rule,command=excluded.command)",
            source.file, source.target, source.evidence, source.digest, source.former, source.rule, id);
        commit.changedLocalFiles.push_back(publicId(db, source.file));
        if (source.rule == restoredBindingRule) {
            Query restoredKeys(db, R"(SELECT DISTINCT x.literal FROM ops_binding_restore r
                JOIN identity i ON i.public_id=r.evidence JOIN identifier_observation x ON x.rid=i.rid AND x.kind=0
                WHERE r.file_rid=?1 AND r.target=?2 AND x.literal GLOB 'musicbrainz-recording:*')", source.former, source.target);
            while (restoredKeys.next()) {
                enqueue(db, bucketJob, restoredKeys.text(0));
                more |= command.recordingMbids;
            }
        }
    }
    const auto count = static_cast<std::size_t>(std::ranges::count(actions, true, &Action::accept));
    const bool pendingContent = hasTable(db, "ops_binding_content_work")
        && Query(db, "SELECT 1 FROM ops_binding_content_work WHERE pending<>0 LIMIT 1").next();
    const bool pending = pendingContent || Query(db, R"(SELECT 1 FROM ops_binding_work WHERE pending<>0
        UNION ALL SELECT 1 FROM ops_binding_work WHERE scope='recording' AND reason<>'qualified'
        UNION ALL SELECT 1 FROM ops_binding_work WHERE scope='file' AND reason='incomplete'
        UNION ALL SELECT 1 FROM ops_binding_loss WHERE reason<>'qualified'
        UNION ALL SELECT 1 FROM ops_binding_restore WHERE status<>'qualified' LIMIT 1)").next();
    CoreCommandOutcome result{commit.frontier, commit.changed || newSources != 0, false, std::move(revisions)};
    result.bindings = BindingRunOutcome{command.scanRun, count, actions.size() - count, newSources,
        pending, more, tags.limited || recordings.limited || moves.limited || contentMatches.limited};
    return result;
}

}

namespace muzaiten::domain {
namespace {

class ProofFd {
public:
    explicit ProofFd(int descriptor = -1) : value(descriptor) {}
    ~ProofFd() { if (value >= 0) close(value); }
    ProofFd(ProofFd &&other) noexcept : value(std::exchange(other.value, -1)) {}
    ProofFd &operator=(ProofFd &&other) noexcept
    {
        std::swap(value, other.value);
        return *this;
    }
    int get() const { return value; }
    explicit operator bool() const { return value >= 0; }

private:
    int value;
};

constexpr int proofRootFlags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

ProofFd openProofWithin(ProofFd parent, std::string_view path, int leafFlags)
{
    for (;;) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        if (part.empty() || part == "." || part == "..") return ProofFd();
        const auto name = std::string(part);
        const auto flags = slash == path.npos ? leafFlags : proofRootFlags;
        ProofFd child(openat(parent.get(), name.c_str(), flags));
        if (!child || slash == path.npos) return child;
        parent = std::move(child);
        path.remove_prefix(slash + 1);
    }
}

ProofFd openProofRoot(std::string_view path)
{
    ProofFd root(open("/", proofRootFlags));
    if (root && path != "/") root = openProofWithin(std::move(root), path.substr(1), proofRootFlags);
    return root;
}

bool verifyProofLocation(std::string_view rootPath, std::string_view relativePath,
    binding::RootIdentity expectedRoot, const ScanReadWitness &expectedWitness)
{
    if (rootPath.empty() || rootPath.front() != '/' || relativePath.empty() || relativePath.front() == '/')
        return false;
    auto root = openProofRoot(rootPath);
    struct stat rootStat {}, info {}, afterRoot {};
    if (!root || fstat(root.get(), &rootStat) != 0
        || binding::RootIdentity{rootStat.st_dev, rootStat.st_ino} != expectedRoot)
        return false;
    auto current = openProofWithin(std::move(root), relativePath, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (!current || fstat(current.get(), &info) != 0 || scanReadWitness(info) != expectedWitness)
        return false;
    auto again = openProofRoot(rootPath);
    return again && fstat(again.get(), &afterRoot) == 0
        && binding::RootIdentity{afterRoot.st_dev, afterRoot.st_ino} == expectedRoot;
}

}

std::optional<binding::AdHocContentProof> binding::readAdHocContentProof(std::string_view nativePath,
    const ScanReadWitness &expected)
{
    if (nativePath.empty() || nativePath.front() != '/' || expected.signature.size <= 0) return {};
    const open_how how{O_RDONLY | O_CLOEXEC | O_NONBLOCK, 0, RESOLVE_NO_SYMLINKS};
    ProofFd fd(static_cast<int>(syscall(SYS_openat2, AT_FDCWD, std::string(nativePath).c_str(), &how, sizeof how)));
    if (!fd) return {};
    struct stat before{}, after{};
    if (fstat(fd.get(), &before) != 0 || scanReadWitness(before) != expected) return {};
    const auto size = static_cast<std::uint64_t>(expected.signature.size);
    const auto readAt = [&](std::uint64_t offset, std::span<char> out) -> bool {
        if (offset > size || out.size() > size - offset) return false;
        while (!out.empty()) {
            const auto got = pread(fd.get(), out.data(), out.size(), static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            offset += static_cast<std::size_t>(got);
            out = out.subspan(static_cast<std::size_t>(got));
        }
        return true;
    };
    const auto sha256Range = [&](std::uint64_t offset, std::uint64_t length) -> std::optional<std::string> {
        native::Sha256Hasher hash;
        std::array<char, 65536> buf{};
        while (length > 0) {
            const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), length));
            if (!readAt(offset, std::span(buf).first(chunk))) return {};
            hash.update(std::string_view(buf.data(), chunk));
            offset += chunk;
            length -= chunk;
        }
        return hash.finalizeHex();
    };

    AdHocContentProof proof;
    proof.audio = FileContentProof::readFlacStreamInfoMd5(fd.get(), size);
    if (size <= maxLocalBindingBytes) {
        proof.whole = sha256Range(0, size);
        if (!proof.audio) {
            if (const auto payload = StereoWave::payload(size, readAt)) {
                if (auto digest = sha256Range(payload->offset, payload->bytes)) {
                    proof.audio = ContentMatch{ContentBasis::WaveStereoPcm16Sha256, std::move(*digest),
                        payload->rate, payload->bytes / 4, 2, 16};
                }
            }
        }
    }
    if (fstat(fd.get(), &after) != 0 || scanReadWitness(after) != expected) return {};
    if (!proof.whole && !proof.audio) return {};
    return proof;
}

bool binding::FileContentProof::verifyLocation(std::string_view rootPath, std::string_view relativePath) const
{
    return verifyProofLocation(rootPath, relativePath, m_root, m_witness);
}

std::optional<binding::ContentMatch> binding::FileContentProof::readFlacStreamInfoMd5(int fd, std::uint64_t size)
{
    if (size < 42) return {};
    const auto readAt = [&](std::uint64_t offset, std::span<char> out) -> bool {
        if (offset > size || out.size() > size - offset) return false;
        while (!out.empty()) {
            const auto got = pread(fd, out.data(), out.size(), static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            offset += static_cast<std::size_t>(got);
            out = out.subspan(static_cast<std::size_t>(got));
        }
        return true;
    };
    std::array<char, 10> prefix{};
    if (!readAt(0, prefix)) return {};
    std::uint64_t offset = 0;
    if (prefix[0] == 'I' && prefix[1] == 'D' && prefix[2] == '3') {
        const auto *u = reinterpret_cast<const std::uint8_t *>(prefix.data());
        if ((u[6] & 0x80u) || (u[7] & 0x80u) || (u[8] & 0x80u) || (u[9] & 0x80u)) return {};
        const std::uint64_t tagSize = (std::uint64_t(u[6]) << 21) | (std::uint64_t(u[7]) << 14)
            | (std::uint64_t(u[8]) << 7) | std::uint64_t(u[9]);
        offset = 10 + tagSize + ((u[5] & 0x10u) ? 10u : 0u);
    }
    if (offset > size || size - offset < 42) return {};
    std::array<char, 42> header{};
    if (!readAt(offset, header)) return {};
    if (header[0] != 'f' || header[1] != 'L' || header[2] != 'a' || header[3] != 'C') return {};
    const auto *u = reinterpret_cast<const std::uint8_t *>(header.data());
    if ((u[4] & 0x7fu) != 0) return {};
    const std::uint32_t blockLength = (std::uint32_t(u[5]) << 16) | (std::uint32_t(u[6]) << 8) | std::uint32_t(u[7]);
    if (blockLength != 34) return {};
    const std::uint8_t *p = u + 8;
    const std::uint32_t sampleRate = (std::uint32_t(p[10]) << 12) | (std::uint32_t(p[11]) << 4)
        | (std::uint32_t(p[12]) >> 4);
    const std::uint16_t channels = static_cast<std::uint16_t>(((p[12] >> 1) & 0x07u) + 1u);
    const std::uint16_t bitDepth = static_cast<std::uint16_t>((((p[12] & 0x01u) << 4) | (p[13] >> 4)) + 1u);
    const std::uint64_t totalSamples = (std::uint64_t(p[13] & 0x0fu) << 32)
        | (std::uint64_t(p[14]) << 24) | (std::uint64_t(p[15]) << 16)
        | (std::uint64_t(p[16]) << 8) | std::uint64_t(p[17]);
    if (sampleRate == 0 || totalSamples == 0) return {};
    bool nonZero = false;
    for (std::size_t i = 18; i < 34; ++i) nonZero |= p[i] != 0;
    if (!nonZero) return {};
    static constexpr char hexDigits[] = "0123456789abcdef";
    std::string digest;
    digest.reserve(32);
    for (std::size_t i = 18; i < 34; ++i) {
        digest.push_back(hexDigits[p[i] >> 4]);
        digest.push_back(hexDigits[p[i] & 0x0fu]);
    }
    return binding::ContentMatch{binding::ContentBasis::FlacStreamInfoMd5, std::move(digest),
        sampleRate, totalSamples, channels, bitDepth};
}

// Hashing more than this would hold up the store.
constexpr std::uint64_t maxSilenceBytes = 64ull * 1024 * 1024;

bool binding::FileContentProof::isZeroMd5(std::string_view hex, std::uint64_t byteCount)
{
    if (hex.size() != 32) return false;
    if (byteCount == 0) return true;
    if (byteCount > maxSilenceBytes) return false;
    static constexpr std::array<std::uint8_t, 65536> zeros{};
    native::Md5Hasher hash;
    std::uint64_t remaining = byteCount;
    while (remaining > 0) {
        const auto chunk = static_cast<std::size_t>(std::min<std::uint64_t>(zeros.size(), remaining));
        hash.update(std::span<const std::uint8_t>(zeros.data(), chunk));
        remaining -= chunk;
    }
    return hash.finalizeHex() == hex;
}

static std::uint64_t uncompressedBytes(const binding::ContentMatch &audio)
{
    const auto bytesPerSample = static_cast<std::uint64_t>((audio.bitDepth + 7) / 8);
    const auto samples = audio.frames * audio.channels;
    return bytesPerSample > 0 && samples <= std::numeric_limits<std::uint64_t>::max() / bytesPerSample
        ? samples * bytesPerSample : std::numeric_limits<std::uint64_t>::max();
}

bool binding::FileContentProof::isSilentFlac(const ContentMatch &audio)
{
    return audio.basis == ContentBasis::FlacStreamInfoMd5 && isZeroMd5(audio.sha256, uncompressedBytes(audio));
}

bool binding::FileContentProof::mayBeSilentFlac(const ContentMatch &audio, std::uint64_t fileSize)
{
    const auto bytes = uncompressedBytes(audio);
    if (bytes <= maxSilenceBytes) return isSilentFlac(audio);
    // Silence takes next to no space in a FLAC file, so a large file holds sound.
    return audio.basis == ContentBasis::FlacStreamInfoMd5 && fileSize < bytes / 4;
}

bool binding::FileContentProof::isSilentWaveFile(std::string_view path)
{
    if (path.empty() || path.front() != '/') return false;
    ProofFd fd(open(std::string(path).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (!fd) return false;
    struct stat info{};
    if (fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 44) return false;
    const auto size = static_cast<std::uint64_t>(info.st_size);
    const auto readAt = [&](std::uint64_t offset, std::span<char> out) -> bool {
        if (offset > size || out.size() > size - offset) return false;
        while (!out.empty()) {
            const auto got = pread(fd.get(), out.data(), out.size(), static_cast<off_t>(offset));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) return false;
            offset += static_cast<std::size_t>(got);
            out = out.subspan(static_cast<std::size_t>(got));
        }
        return true;
    };
    std::array<char, 12> riff{};
    if (!readAt(0, riff) || std::string_view(riff.data(), 4) != "RIFF"
        || std::string_view(riff.data() + 8, 4) != "WAVE")
        return false;
    std::uint64_t pos = 12;
    while (pos + 8 <= size) {
        std::array<char, 8> chunk{};
        if (!readAt(pos, chunk)) return false;
        const auto *u = reinterpret_cast<const std::uint8_t *>(chunk.data());
        const std::uint64_t chunkSize = std::uint64_t(u[4]) | (std::uint64_t(u[5]) << 8)
            | (std::uint64_t(u[6]) << 16) | (std::uint64_t(u[7]) << 24);
        pos += 8;
        if (chunkSize > size - pos) return false;
        if (std::string_view(chunk.data(), 4) == "data") {
            if (chunkSize == 0) return true;
            std::array<char, 65536> buf{};
            std::uint64_t offset = pos;
            std::uint64_t remaining = chunkSize;
            while (remaining > 0) {
                const auto len = static_cast<std::size_t>(std::min<std::uint64_t>(buf.size(), remaining));
                if (!readAt(offset, std::span(buf).first(len))) return false;
                for (std::size_t i = 0; i < len; ++i)
                    if (buf[i] != 0) return false;
                offset += len;
                remaining -= len;
            }
            return true;
        }
        pos += chunkSize + (chunkSize & 1u);
    }
    return false;
}

std::optional<binding::RootIdentity> binding::FileContentProof::observeRoot(std::string_view rootPath)
{
    if (rootPath.empty() || rootPath.front() != '/')
        return {};
    auto root = openProofRoot(rootPath);
    struct stat rootStat {};
    if (!root || fstat(root.get(), &rootStat) != 0 || !S_ISDIR(rootStat.st_mode))
        return {};
    return binding::RootIdentity{rootStat.st_dev, rootStat.st_ino};
}

std::optional<binding::RootIdentity> binding::FileContentProof::observeRoot(std::string_view rootPath,
    std::string_view relativePath, const ScanReadWitness &witness)
{
    if (rootPath.empty() || rootPath.front() != '/' || relativePath.empty() || relativePath.front() == '/')
        return {};
    auto root = openProofRoot(rootPath);
    struct stat rootStat {}, confirmStat {}, info {};
    if (!root || fstat(root.get(), &rootStat) != 0 || !S_ISDIR(rootStat.st_mode))
        return {};
    auto locator = openProofWithin(std::move(root), relativePath, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (!locator || fstat(locator.get(), &info) != 0 || scanReadWitness(info) != witness)
        return {};
    auto confirmRoot = openProofRoot(rootPath);
    if (!confirmRoot || fstat(confirmRoot.get(), &confirmStat) != 0
        || confirmStat.st_dev != rootStat.st_dev || confirmStat.st_ino != rootStat.st_ino)
        return {};
    return binding::RootIdentity{rootStat.st_dev, rootStat.st_ino};
}

std::optional<binding::RootIdentity> binding::FileContentProof::observeRoot(const PendingFileRead &file,
    const ScanReadWitness &witness)
{
    const auto &path = file.absolutePath;
    const auto &relative = file.target.relativePath;
    if (!path.ends_with(relative) || path.size() <= relative.size())
        return {};
    const auto prefix = std::string_view(path).substr(0, path.size() - relative.size());
    if (!prefix.ends_with('/'))
        return {};
    const auto rootPath = prefix.size() == 1 ? prefix : prefix.substr(0, prefix.size() - 1);
    return observeRoot(rootPath, relative, witness);
}

bool detail::verifyAnchoredLocation(std::string_view rootPath, std::string_view relativePath,
    std::string_view rootDevice, std::string_view rootInode, const ScanReadWitness &witness,
    bool allowPersistedAnonymousRoot)
{
    if (rootPath.empty() || rootPath.front() != '/' || relativePath.empty() || relativePath.front() == '/')
        return false;
    auto root = openProofRoot(rootPath);
    struct stat rootStat {}, info {}, afterRoot {};
    if (!root || fstat(root.get(), &rootStat) != 0 || std::to_string(rootStat.st_ino) != rootInode)
        return false;
    const bool rootDevMatches = allowPersistedAnonymousRoot
        ? muzaiten::fs_identity::volumeTokenMatches(
            rootDevice, static_cast<std::uint64_t>(rootStat.st_dev),
            muzaiten::fs_identity::filesystemIdForFd(root.get()))
        : (std::to_string(rootStat.st_dev) == rootDevice);
    if (!rootDevMatches)
        return false;
    auto current = openProofWithin(std::move(root), relativePath, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (!current || fstat(current.get(), &info) != 0 || scanReadWitness(info) != witness)
        return false;
    auto again = openProofRoot(rootPath);
    return again && fstat(again.get(), &afterRoot) == 0
        && afterRoot.st_dev == rootStat.st_dev && afterRoot.st_ino == rootStat.st_ino;
}

}
