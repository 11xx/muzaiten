#include "domain/binding/BindingWriter.h"

#include "domain/CoreViewsInternal.h"
#include "domain/FilePlacementsSql.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalFileBinding.h"
#include "domain/binding/LocalBindingRestore.h"
#include "core/ScanReadWitness.h"
#include "domain/binding/RecordingBinding.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QDateTime>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <map>
#include <set>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using namespace binding;
constexpr std::string_view recordingNamespace = "musicbrainz-recording";
constexpr std::string_view fileJob = "file";
constexpr std::string_view bucketJob = "recording";

void enqueue(const Database &db, std::string_view scope, std::string_view key)
{
    write(db, R"(INSERT INTO ops_binding_work(scope,subject,pending,reason) VALUES(?1,?2,1,'pending')
        ON CONFLICT(scope,subject) DO UPDATE SET pending=1 WHERE pending=0)", scope, key);
}

void mark(const Database &db, std::string_view scope, std::string_view key, std::string_view reason)
{
    write(db, "UPDATE ops_binding_work SET pending=0,reason=?3 WHERE scope=?1 AND subject=?2", scope, key, reason);
}

struct Action {
    std::string_view rule;
    std::string subject;
    LinkKey key;
    std::vector<std::string> parents;
    std::vector<std::string> cites;
    bool accept;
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
    if (actions.empty()) return {};
    std::vector<Bytes> bodies;
    std::vector<std::string> revisions;
    const auto at = static_cast<std::uint64_t>(QDateTime::currentMSecsSinceEpoch());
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
    for (std::size_t i = 0; i < actions.size(); ++i)
        write(db, "INSERT INTO ops_binding_revision VALUES(?1,?2,?3,?4)",
            *identityRow(db, revisions[i]), actions[i].rule, actions[i].subject, command);
    return revisions;
}

bool currentRoot(std::string_view path, std::string_view device, std::string_view inode);

bool unsettled(const Database &db, RowId root)
{
    return Query(db, "SELECT 1 FROM ops_file_placement WHERE root=?1 AND present=1 AND pending=1 LIMIT 1", root).next()
        || Query(db, R"(SELECT 1 FROM ops_binding_failed f JOIN ops_file_placement p ON p.file_rid=f.file_rid
            WHERE f.root=?1 AND p.present=1 LIMIT 1)", root).next();
}

bool currentScope(const Database &db, const ApplyFileBindings &command)
{
    if (command.roots.empty()) return false;
    for (const auto &root : command.roots) {
        auto scan = findFileRoot(db, root);
        if (!scan) return false;
        Query coverage(db, R"(SELECT w.device,w.inode FROM ops_binding_root w
            JOIN ops_file_scan_result s ON s.root=w.root AND s.epoch=w.epoch AND s.succeeded=1
            WHERE w.root=?1 AND w.epoch=?2)", scan->root, scan->epoch);
        if (!coverage.next() || !currentRoot(root, coverage.text(0), coverage.text(1))) return false;
        if (unsettled(db, scan->root)) return false;
    }
    return true;
}

std::vector<std::string> jobs(const Database &db, std::string_view scope)
{
    Query rows(db, "SELECT subject FROM ops_binding_work WHERE scope=?1 AND pending=1 ORDER BY subject LIMIT ?2",
        scope, static_cast<RowId>(maxBindingRunChanges + 1));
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
                const auto trimmed = QString::fromUtf8(QByteArrayView(asText(code))).trimmed().toStdString();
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
        JOIN ops_file_placement p ON p.file_rid=i.rid
        WHERE i.public_id=?1 AND p.present=1 AND p.pending=0 AND p.byte_size=c.byte_size AND p.mtime_seconds=c.mtime_seconds AND p.mtime_nanoseconds IS c.mtime_nanoseconds)", file);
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
    bool complete = true;
};

BucketInputs membership(const Database &db, std::string_view key, std::span<const std::string> roots,
    GraphBudget &budget)
{
    BucketInputs result;
    Query rows(db, R"(SELECT i.public_id,c.recording,c.evidence,r.absolute_path,p.present,p.pending,p.byte_size=c.byte_size AND p.mtime_seconds=c.mtime_seconds AND p.mtime_nanoseconds IS c.mtime_nanoseconds
        FROM ops_binding_member m JOIN identity i ON i.rid=m.file_rid
        JOIN ops_file_capture c ON c.file_rid=i.rid JOIN ops_file_placement p ON p.file_rid=i.rid
        JOIN ops_file_root r ON r.root=p.root
        WHERE m.key=?1 LIMIT ?2)", key, static_cast<RowId>(maxBucketEntries + 1));
    std::set<std::string> members;
    std::size_t scanned = 0;
    while (rows.next()) {
        if (++scanned > maxBucketEntries) {
            result.complete = false;
            return result;
        }
        if (!rows.integer(4)) continue;
        if (!std::ranges::binary_search(roots, rows.text(3))) {
            result.complete = false;
            return result;
        }
        result.complete &= !rows.integer(5) && rows.integer(6);
        result.copies.push_back({std::string(rows.text(0)), std::string(rows.text(1)), std::string(rows.text(2))});
        members.emplace(rows.text(1));
    }
    result.complete &= !bridgeCandidate(db, key);
    Query restored(db, R"(SELECT DISTINCT old.public_id,b.recording,b.evidence,r.absolute_path
        FROM identifier_observation x JOIN identity e ON e.rid=x.rid JOIN ops_binding_restore b ON b.evidence=e.public_id
        JOIN identity old ON old.rid=b.file_rid
        JOIN ops_binding_source s ON s.former_rid=b.file_rid AND s.target=b.target AND s.rule=?2
        JOIN ops_binding_content w ON w.file_rid=s.file_rid AND w.whole=s.digest
        JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version AND c.evidence=s.capture_evidence
        JOIN ops_file_placement p ON p.file_rid=c.file_rid JOIN ops_file_root r ON r.root=p.root
        JOIN identity live ON live.rid=s.file_rid
        JOIN link_key accepted ON accepted.from_rid=live.rid AND accepted.relation='file-of'
            AND accepted.to_term=s.target AND accepted.state=3
        WHERE x.literal=?1 AND x.kind=0 AND b.status='qualified' AND p.present=1 AND p.pending=0
            AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds AND c.mtime_nanoseconds IS p.mtime_nanoseconds
        LIMIT ?3)", key, restoredBindingRule, static_cast<RowId>(maxBucketEntries + 1));
    while (restored.next()) {
        if (++scanned > maxBucketEntries || !std::ranges::binary_search(roots, restored.text(3))) {
            result.complete = false;
            return result;
        }
        result.copies.push_back({std::string(restored.text(0)), std::string(restored.text(1)), std::string(restored.text(2))});
        members.emplace(restored.text(1));
    }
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
    Query readings(db, "SELECT DISTINCT evidence FROM ops_binding_tag_value WHERE claim=?1 ORDER BY evidence LIMIT ?2",
        subject, static_cast<RowId>(maxBucketEntries + 1));
    std::vector<std::string> cites;
    while (readings.next()) cites.emplace_back(readings.text(0));
    if (cites.size() > maxBucketEntries) return "input-limit";
    const bool accepted = !cites.empty();
    if (auto change = action(db, fileTagRule, subject, key, accepted, std::move(cites), budget))
        actions.push_back(std::move(*change));
    return "evaluated";
}

std::string_view planBucket(const Database &db, std::string_view key, const ApplyFileBindings &command, GraphBudget &budget,
    bool complete, std::vector<Action> &actions, const std::function<bool()> &cancelled)
{
    if (!command.recordingMbids) return "disabled";
    if (!complete) return "incomplete";
    const auto members = membership(db, key, command.roots, budget);
    if (!members.complete) return "incomplete";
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

struct VerifiedSource {
    RowId file, former;
    std::string target, evidence, digest;
    std::string_view rule;
};

std::string locator(std::string_view root, std::string_view path)
{
    return std::string(root) + (root == "/" ? "" : "/") + std::string(path);
}

bool currentRoot(std::string_view path, std::string_view device, std::string_view inode)
{
    struct stat info {};
    return lstat(std::string(path).c_str(), &info) == 0 && S_ISDIR(info.st_mode)
        && std::to_string(info.st_dev) == device && std::to_string(info.st_ino) == inode;
}

bool missing(const std::string &path)
{
    struct stat info {};
    return lstat(path.c_str(), &info) != 0 && errno == ENOENT;
}

bool unchanged(const std::string &path, std::string_view device, std::string_view inode, RowId ctime, RowId nanos)
{
    const auto now = scanPathWitness(path);
    return now && std::to_string(now->device) == device && std::to_string(now->inode) == inode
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
    w.ctime_seconds,w.ctime_nanoseconds,walked.root,w.root_device,w.root_inode
    FROM ops_binding_content w JOIN ops_file_capture c ON c.file_rid=w.file_rid AND c.version=w.version
    JOIN ops_file_placement p ON p.file_rid=w.file_rid JOIN ops_file_root r ON r.root=p.root
    LEFT JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
        AND walked.device=w.root_device AND walked.inode=w.root_inode
    JOIN identity i ON i.rid=w.file_rid
    WHERE p.present=1 AND p.pending=0 AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
        AND c.mtime_nanoseconds IS p.mtime_nanoseconds AND )";

std::string_view planMove(const Database &db, RowId former, const ApplyFileBindings &command, GraphBudget &budget,
    std::vector<Action> &actions, std::vector<VerifiedSource> &sources)
{
    Query old(db, R"(SELECT p.relative_path, r.absolute_path, l.serial, w.whole, w.pcm,
        w.rate,w.frames,w.description,w.duration,i.public_id,c.recording,c.track,w.root_device,w.root_inode,r.root
        FROM ops_binding_loss l JOIN ops_file_placement p ON p.file_rid=l.file_rid AND p.version=l.version
        JOIN ops_file_root r ON r.root=p.root AND r.epoch>=l.epoch
        JOIN ops_binding_root walked ON walked.root=r.root AND walked.epoch=r.epoch AND walked.overflow=0
        JOIN ops_binding_content w ON w.file_rid=p.file_rid AND walked.device=w.root_device AND walked.inode=w.root_inode
        JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=w.version
        JOIN identity i ON i.rid=p.file_rid
        WHERE l.file_rid=?1 AND p.present=0 AND r.root=l.root)", former);
    if (!old.next() || !std::ranges::binary_search(command.roots, old.text(1))
        || !currentRoot(old.text(1), old.text(12), old.text(13)) || unsettled(db, old.integer(14))
        || !missing(locator(old.text(1), old.text(0)))) return "source-unverified";

    std::set<RowId> seen;
    std::optional<VerifiedSource> winner;
    std::string candidateId;
    unsigned plausible = 0;
    const auto match = [&](Query &candidates) {
        while (candidates.next()) {
            budget.step();
            const auto file = candidates.integer(0);
            if (!seen.insert(file).second || !std::ranges::binary_search(command.roots, candidates.text(5))) continue;
            ++plausible;
            const bool exact = old.text(3) == candidates.text(2);
            const auto duration = candidates.integer(4);
            if (candidates.null(13) || unsettled(db, candidates.integer(13))
                || !currentRoot(candidates.text(5), candidates.text(14), candidates.text(15)) || candidates.integer(1) < old.integer(2) || !corroborates(old.bytes(7), candidates.bytes(3), exact)
                || std::max(old.integer(8), duration) - std::min(old.integer(8), duration)
                    > std::max<RowId>(3000, std::min(old.integer(8), duration) / 50)
                || !unchanged(locator(candidates.text(5), candidates.text(6)), candidates.text(9), candidates.text(10),
                    candidates.integer(11), candidates.integer(12))) continue;
            winner = VerifiedSource{file, former, {}, std::string(candidates.text(7)),
                std::string(candidates.text(2)), localMoveRule};
            candidateId = candidates.text(8);
        }
    };
    const auto cap = static_cast<RowId>(maxLocalBindingChanges + 1);
    Query missingProof(db, R"(SELECT r.absolute_path,w.duration FROM ops_binding_content w
        JOIN ops_file_placement p ON p.file_rid=w.file_rid AND p.present=1
        JOIN ops_file_root r ON r.root=p.root WHERE w.whole IS NULL AND w.first_serial>=?1 LIMIT ?2)", old.integer(2), cap);
    unsigned unchecked = 0;
    while (missingProof.next()) {
        if (++unchecked >= cap) return "input-limit";
        if (!std::ranges::binary_search(command.roots, missingProof.text(0))) continue;
        const auto duration = missingProof.integer(1);
        const auto longer = std::max(duration, old.integer(8));
        const auto shorter = std::min(duration, old.integer(8));
        if (duration <= 0 || longer - shorter <= std::max<RowId>(3000, shorter / 50)) return "unverified-candidate";
    }
    Query sameBytes(db, std::string(liveProofs) + "w.whole=?1 LIMIT ?2", old.text(3), cap);
    match(sameBytes);
    if (!old.null(4) && plausible <= 1) {
        Query samePcm(db, std::string(liveProofs) + "w.pcm=?1 AND w.rate=?2 AND w.frames=?3 LIMIT ?4",
            old.text(4), old.integer(5), old.integer(6), cap);
        match(samePcm);
    }
    if (plausible > 1 || seen.size() >= static_cast<std::size_t>(cap)) return "ambiguous";
    if (!winner) return plausible ? "conflicting-evidence" : "no-verified-candidate";

    std::vector<std::string> targets{std::string(old.text(10))};
    if (!old.null(11)) targets.emplace_back(old.text(11));
    Query inherited(db, R"(SELECT target,rule FROM ops_binding_source
        WHERE file_rid=?1 AND digest=?2 ORDER BY target LIMIT ?3)", former, old.text(3), RowId(maxLocalBindingChanges + 1));
    std::set<std::string> transfer;
    while (inherited.next()) {
        if (targets.size() >= maxLocalBindingChanges) return "input-limit";
        std::string target(inherited.text(0));
        if (inherited.text(1) == localMoveRule) transfer.insert(target);
        targets.push_back(std::move(target));
    }
    std::ranges::sort(targets);
    const auto tail = std::ranges::unique(targets);
    targets.erase(tail.begin(), tail.end());
    for (const auto &target : targets) {
        const LinkKey oldLink{std::string(old.text(9)), "file-of", EntityTarget{target}};
        if (summarize(heads(db, oldLink, budget)).state != LinkState::Accepted) continue;
        const LinkKey newLink{candidateId, "file-of", EntityTarget{target}};
        if (auto addition = action(db, localMoveRule, old.text(9), newLink, true, {winner->evidence}, budget))
            actions.push_back(std::move(*addition));
        else if (summarize(heads(db, newLink, budget)).state != LinkState::Accepted)
            continue;
        auto source = *winner;
        source.target = target;
        sources.push_back(std::move(source));
        if (!transfer.contains(target)) continue;
        const auto key = exactLinkKey(db, oldLink);
        if (!key) continue;
        Query previous(db, R"(SELECT DISTINCT a.subject FROM ops_binding_revision a
            JOIN link_head h ON h.rid=a.revision WHERE h.k=?1 AND a.rule=?2 LIMIT 2)", *key, localMoveRule);
        if (previous.next()) {
            const auto scope = std::string(previous.text(0));
            if (!previous.next())
                if (auto retired = action(db, localMoveRule, scope, oldLink, false, {}, budget))
                    actions.push_back(std::move(*retired));
        }
    }
    return std::ranges::any_of(sources, [&](const auto &source) { return source.former == former; })
        ? "qualified" : "source-unverified";
}

void planMoves(const Database &db, const ApplyFileBindings &command, GraphBudget &budget,
    std::vector<Action> &actions, std::vector<VerifiedSource> &sources)
{
    if (!command.localMoves || command.roots.empty()) return;
    Query pending(db, "SELECT file_rid FROM ops_binding_loss WHERE reason<>'qualified' ORDER BY file_rid LIMIT ?1",
        static_cast<RowId>(maxLocalBindingChanges + 1));
    std::vector<RowId> files;
    while (pending.next()) files.push_back(pending.integer(0));
    if (files.size() > maxLocalBindingChanges) return;
    std::vector<std::string_view> reasons;
    const auto previous = actions.size();
    for (auto file : files) reasons.push_back(planMove(db, file, command, budget, actions, sources));
    std::map<RowId, RowId> byDestination;
    const bool competingFormer = std::ranges::any_of(sources, [&](const VerifiedSource &source) {
        return byDestination.try_emplace(source.file, source.former).first->second != source.former;
    });
    if (competingFormer || actions.size() - previous > command.changeLimit || sources.size() > command.changeLimit) {
        actions.resize(previous);
        sources.clear();
        return;
    }
    for (std::size_t i = 0; i < files.size(); ++i) {
        write(db, "UPDATE ops_binding_loss SET reason=?2 WHERE file_rid=?1 AND reason<>?2", files[i], reasons[i]);
    }
}


void planRestores(const Database &db, const ApplyFileBindings &command, GraphBudget &budget,
    std::vector<Action> &actions, std::vector<VerifiedSource> &sources)
{
    if (!command.restoredBindings || command.roots.empty()) return;
    Query rows(db, R"(SELECT pending.file_rid,pending.target,pending.evidence,pending.root,pending.relative_path,
        pending.root_device,pending.root_inode,pending.digest,pending.heads,old.public_id,pending.recording,pending.play_heads
        FROM ops_binding_restore pending JOIN identity old ON old.rid=pending.file_rid
        WHERE pending.status='pending' ORDER BY pending.file_rid,pending.target LIMIT ?1)",
        static_cast<RowId>(maxLocalBindingChanges + 1));
    std::vector<std::pair<RowId, std::string>> qualified;
    const auto firstAction = actions.size();
    const auto firstSource = sources.size();
    unsigned count = 0;
    while (rows.next()) {
        if (++count > maxLocalBindingChanges) break;
        const auto former = rows.integer(0);
        const auto target = std::string(rows.text(1));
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
            if (candidates.null(13) || unsettled(db, candidates.integer(13)) || candidates.text(5) != root || candidates.text(6) != rows.text(4)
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
        return;
    }
    for (const auto &[file, target] : qualified)
        write(db, "UPDATE ops_binding_restore SET status='qualified' WHERE file_rid=?1 AND target=?2", file, target);
}

}

void setBindingInstallation(const Database &db)
{
    const auto *path = sqlite3_db_filename(db.get(), "main");
    struct stat info {};
    if (!path || lstat(path, &info) != 0 || !S_ISREG(info.st_mode))
        fail(CoreErrorCode::Storage, "Unable to identify the local binding installation");
    write(db, "INSERT INTO ops_binding_installation VALUES(1,?1,?2)",
        std::to_string(info.st_dev), std::to_string(info.st_ino));
}

bool checkBindingInstallation(const Database &db)
{
    const auto *path = sqlite3_db_filename(db.get(), "main");
    struct stat info {};
    return path && lstat(path, &info) == 0 && S_ISREG(info.st_mode)
        && Query(db, "SELECT 1 FROM ops_binding_installation WHERE singleton=1 AND device=?1 AND inode=?2",
            std::to_string(info.st_dev), std::to_string(info.st_ino)).next();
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

void saveBindingContent(const Database &db, RowId file, RowId version, const CompleteFileCapture &command)
{
    Query current(db, R"(SELECT file_device,file_inode,ctime_seconds,ctime_nanoseconds
        FROM ops_binding_content WHERE file_rid=?1)", file);
    if (current.next() && current.text(0) == std::to_string(command.witness.device)
        && current.text(1) == std::to_string(command.witness.inode)
        && current.integer(2) == command.witness.ctimeSeconds
        && current.integer(3) == command.witness.ctimeNanoseconds) {
        write(db, "UPDATE ops_binding_content SET version=?2 WHERE file_rid=?1", file, version);
        return;
    }
    write(db, R"(INSERT INTO ops_binding_content(file_rid,first_serial,version,duration)
        VALUES(?1,(SELECT COALESCE(max(serial),0)+1 FROM ops_stamp),?2,?3)
        ON CONFLICT(file_rid) DO UPDATE SET version=excluded.version,root_device=NULL,root_inode=NULL,
        file_device=NULL,file_inode=NULL,ctime_seconds=NULL,ctime_nanoseconds=NULL,whole=NULL,pcm=NULL,
        rate=NULL,frames=NULL,duration=excluded.duration,description=NULL)", file, version, command.tags.duration);
    const auto &proof = command.content;
    if (!proof) return;
    if (proof->witness() != command.witness || proof->duration() != command.tags.duration)
        fail(CoreErrorCode::Rejected, "Content proof is for another file read");
    const auto fields = encodeRecord(identifiers(proof->description()));
    const auto &pcm = proof->pcm();
    write(db, R"(UPDATE ops_binding_content SET root_device=?2,root_inode=?3,file_device=?4,file_inode=?5,
        ctime_seconds=?6,ctime_nanoseconds=?7,whole=?8,pcm=?9,rate=?10,frames=?11,duration=?12,description=?13
        WHERE file_rid=?1)", file, std::to_string(proof->root().device), std::to_string(proof->root().inode),
        std::to_string(command.witness.device), std::to_string(command.witness.inode),
        command.witness.ctimeSeconds, RowId(command.witness.ctimeNanoseconds), proof->whole().sha256,
        pcm ? std::optional(pcm->sha256) : std::nullopt,
        pcm ? std::optional<RowId>(pcm->sampleRate) : std::nullopt,
        pcm ? std::optional<RowId>(static_cast<RowId>(pcm->frames)) : std::nullopt, proof->duration(), ByteView(fields));
}

void recordBindingWalk(const Database &db, const FinishFileScan &command)
{
    if (!command.succeeded || !command.walk) {
        write(db, "DELETE FROM ops_binding_root WHERE root=?1", command.scan.root);
        return;
    }
    const auto &walk = *command.walk;
    if (walk.scan() != command.scan || findFileRoot(db, walk.root()) != command.scan)
        fail(CoreErrorCode::StaleRevision, "Completed walk belongs to another scan");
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
}

void recordBindingPlacement(const Database &db, const FileScanToken &scan, const FilePlacement &former,
    const FilePlacementHandle &current, bool present)
{
    const auto file = *identityRow(db, former.handle.file);
    if (present) {
        if (!former.present) write(db, "DELETE FROM ops_binding_loss WHERE file_rid=?1", file);
        return;
    }
    if (!former.present || former.pending || !Query(db, R"(SELECT 1 FROM ops_binding_content w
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
    write(db, "DELETE FROM ops_binding_member WHERE file_rid=?1", file);
    Query observed(db, R"(SELECT x.literal FROM identity i JOIN identifier_observation x ON x.rid=i.rid
        WHERE i.public_id=?1 AND x.kind=0 AND x.literal GLOB 'musicbrainz-recording:*')", copy.text(1));
    while (observed.next()) {
        const auto key = normalizeIdentifier(observed.text(0), true);
        if (!key) continue;
        write(db, "INSERT OR IGNORE INTO ops_binding_member VALUES(?1,?2)", *key, file);
        enqueue(db, bucketJob, *key);
    }
}

void queueBindingChanges(const Database &db, const CoreInvalidation &changed)
{
    if (changed.trust) {
        // Trust can change any existing independent graph decision. Revisit
        // known buckets without re-reading media or recrawling the library.
        write(db, "UPDATE ops_binding_work SET pending=1 WHERE scope='recording' AND pending=0");
    }
    const auto dirtySubject = [&](std::string_view id) {
        write(db, R"(UPDATE ops_binding_work SET pending=1 WHERE scope='recording' AND pending=0
            AND subject IN (SELECT m.key FROM ops_file_capture c JOIN ops_binding_member m ON m.file_rid=c.file_rid
                WHERE c.recording=?1))", id);
        write(db, R"(UPDATE ops_binding_work SET pending=1 WHERE scope='recording' AND pending=0
            AND subject IN (SELECT x.normalized FROM identity i JOIN link_key k ON k.from_rid=i.rid
                JOIN identifier_link x ON x.k=k.k WHERE i.public_id=?1))", id);
    };
    for (const auto &member : changed.aliases) {
        if (member.relation == AliasRelation::SameAs) dirtySubject(member.id);
    }
    for (const auto &id : changed.holdings) {
        if (prefix(id) == "recording") dirtySubject(id);
    }
    for (const auto &link : changed.links) {
        if (link.relation == "identified-by") {
            const auto *term = std::get_if<LiteralTarget>(&link.to);
            if (!term) continue;
            if (identifierNamespace(term->text) == recordingNamespace) {
                if (auto normalized = normalizeIdentifier(term->text, true))
                    write(db, "UPDATE ops_binding_work SET pending=1 WHERE scope='recording' AND subject=?1 AND pending=0",
                        *normalized);
            }
            write(db, "UPDATE ops_binding_work SET pending=1 WHERE scope='file' AND pending=0 AND subject=?1",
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

void queueBindingFile(const Database &db, std::string_view file)
{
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

    const bool settingChanged = !Query(db, R"(SELECT 1 FROM ops_binding_policy WHERE singleton=1
        AND file_tags=?1 AND recording_mbids=?2 AND local_moves=?3 AND restored_bindings=?4 AND change_limit=?5)", RowId(command.fileTags), RowId(command.recordingMbids),
        RowId(command.localMoves), RowId(command.restoredBindings), static_cast<RowId>(command.changeLimit)).next();
    if (settingChanged) {
        write(db, R"(INSERT INTO ops_binding_policy VALUES(1,?1,?2,?3,?4,?5)
            ON CONFLICT(singleton) DO UPDATE SET file_tags=excluded.file_tags,recording_mbids=excluded.recording_mbids,
            local_moves=excluded.local_moves,restored_bindings=excluded.restored_bindings,
            change_limit=excluded.change_limit)", RowId(command.fileTags), RowId(command.recordingMbids),
            RowId(command.localMoves), RowId(command.restoredBindings), static_cast<RowId>(command.changeLimit));
        write(db, "UPDATE ops_binding_work SET pending=1 WHERE pending=0");
    }
    GraphBudget budget(cancelled);
    std::vector<Action> actions;
    const auto complete = currentScope(db, command);
    const auto files = jobs(db, fileJob);
    const auto keys = complete ? jobs(db, bucketJob) : std::vector<std::string>{};
    // A numeric breaker applies to the complete selected rule plan. Keep
    // pending work when the full plan exceeds its bound.
    if (files.size() <= maxBindingRunChanges && command.fileTags) {
        std::vector<std::string_view> reasons;
        for (const auto &claim : files) reasons.push_back(planTag(db, claim, budget, actions));
        if (actions.size() <= command.changeLimit && std::ranges::find(reasons, std::string_view("input-limit")) == reasons.end()) {
            for (std::size_t i = 0; i < files.size(); ++i)
                mark(db, fileJob, files[i], reasons[i]);
        } else {
            actions.clear();
            write(db, "UPDATE ops_binding_work SET reason='change-limit' WHERE scope='file' AND pending=1");
        }
    }
    const auto fileChanges = actions.size();
    if (keys.size() <= maxBindingRunChanges && command.recordingMbids) {
        std::vector<std::string_view> reasons;
        for (const auto &key : keys)
            reasons.push_back(planBucket(db, key, command, budget, complete, actions, cancelled));
        if (actions.size() - fileChanges <= command.changeLimit
            && std::ranges::find(reasons, reasonName(Reason::ChangeLimit)) == reasons.end()) {
            for (std::size_t i = 0; i < keys.size(); ++i)
                mark(db, bucketJob, keys[i], reasons[i]);
        } else {
            actions.resize(fileChanges);
            write(db, "UPDATE ops_binding_work SET reason='change-limit' WHERE scope='recording' AND pending=1");
        }
    }
    if (!command.fileTags)
        write(db, "UPDATE ops_binding_work SET reason='disabled' WHERE scope='file' AND pending=1 AND reason<>'disabled'");
    if (!command.recordingMbids)
        write(db, "UPDATE ops_binding_work SET reason='disabled' WHERE scope='recording' AND pending=1 AND reason<>'disabled'");
    bool pending = (!complete && !jobs(db, bucketJob).empty())
        || files.size() > maxBindingRunChanges || keys.size() > maxBindingRunChanges;
    std::vector<VerifiedSource> sources;
    planMoves(db, command, budget, actions, sources);
    planRestores(db, command, budget, actions, sources);
    auto revisions = emitActions(db, id, actions, cancelled, commit);
    for (const auto &source : sources) {
        write(db, R"(INSERT INTO ops_binding_source VALUES(?1,?2,?3,?4,?5,?6,?7)
            ON CONFLICT(file_rid,target) DO UPDATE SET capture_evidence=excluded.capture_evidence,
            digest=excluded.digest,former_rid=excluded.former_rid,rule=excluded.rule,command=excluded.command)",
            source.file, source.target, source.evidence, source.digest, source.former, source.rule, id);
        commit.changedLocalFiles.push_back(publicId(db, source.file));
        if (source.rule == restoredBindingRule) {
            Query restoredKeys(db, R"(SELECT DISTINCT x.literal FROM ops_binding_restore r
                JOIN identity i ON i.public_id=r.evidence JOIN identifier_observation x ON x.rid=i.rid AND x.kind=0
                WHERE r.file_rid=?1 AND r.target=?2 AND x.literal GLOB 'musicbrainz-recording:*')", source.former, source.target);
            while (restoredKeys.next()) enqueue(db, bucketJob, restoredKeys.text(0));
        }
    }
    const auto count = static_cast<std::size_t>(std::ranges::count(actions, true, &Action::accept));
    pending |= Query(db, R"(SELECT 1 FROM ops_binding_work WHERE pending=1
        UNION ALL SELECT 1 FROM ops_binding_work WHERE scope='recording' AND reason<>'qualified'
        UNION ALL SELECT 1 FROM ops_binding_loss WHERE reason<>'qualified'
        UNION ALL SELECT 1 FROM ops_binding_restore WHERE status='pending' LIMIT 1)").next();
    CoreCommandOutcome result{commit.frontier, commit.changed || !sources.empty(), false, std::move(revisions)};
    result.bindings = BindingRunOutcome{command.scanRun, count, actions.size() - count, sources.size(), pending};
    return result;
}

}
