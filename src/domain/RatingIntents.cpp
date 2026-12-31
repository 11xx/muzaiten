#include "domain/RatingIntentsSql.h"
#include "domain/RatingPublicationProof.h"

#include "domain/CoreViewsInternal.h"
#include "core/ScanReadWitness.h"
#include "domain/FilePlacementsSql.h"
#include "domain/binding/BindingWriter.h"
#include "domain/binding/LocalFileBinding.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "native/Crypto.h"

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstring>
#include <map>
#include <limits>

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using State = RatingIntentState;

std::uint64_t readU64BE(const std::uint8_t *p) noexcept
{
    std::uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if constexpr (std::endian::native == std::endian::little) {
        v = std::byteswap(v);
    }
    return v;
}

void writeU64BE(std::uint64_t v, std::uint8_t *p) noexcept
{
    if constexpr (std::endian::native == std::endian::little) {
        v = std::byteswap(v);
    }
    std::memcpy(p, &v, sizeof(v));
}

auto witnessBytes(const ScanReadWitness &witness)
{
    const auto signedBits = [](std::int64_t n) { return std::bit_cast<std::uint64_t>(n); };
    const std::array values{signedBits(witness.signature.size), signedBits(witness.signature.mtimeSeconds),
        static_cast<std::uint64_t>(witness.signature.mtimeNanoseconds.value_or(-1)), witness.device, witness.inode,
        signedBits(witness.ctimeSeconds), static_cast<std::uint64_t>(witness.ctimeNanoseconds)};
    std::array<std::uint8_t, sizeof values> buffer;
    for (std::size_t i = 0; i < values.size(); ++i)
        writeU64BE(values[i], buffer.data() + i * sizeof(std::uint64_t));
    return buffer;
}

Value strings(std::span<const std::string> items)
{
    Value::Array values;
    for (const auto &item : items) values.push_back(Value{item});
    return Value{std::move(values)};
}

Bytes groupBasis(const AliasGroup &listeners, const AliasGroup &recordings)
{
    Value::Array basis;
    basis.push_back(strings(listeners.members));
    basis.push_back(strings(recordings.members));
    return encodeRecord(Value{std::move(basis)});
}

Bytes bindingBasis(std::span<const SourceBinding> bindings)
{
    Value::Array values;
    for (const auto &binding : bindings) {
        Value::Array row;
        row.push_back(Value{binding.target});
        row.push_back(strings(binding.links));
        row.push_back(strings(binding.playsRecording));
        row.push_back(Value{binding.release.value_or("")});
        values.push_back(Value{std::move(row)});
    }
    return encodeRecord(Value{std::move(values)});
}

struct FileContext {
    explicit FileContext(const Database &db, RowId file)
        : row(db, R"(SELECT p.version,p.present,p.pending,root.absolute_path,p.relative_path,
            c.version,c.recording,c.evidence,c.archive,c.archive_size,
            NOT EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=root.root),
            w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,
            c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,w.whole,c.track,
            c.observed_at=0 AND c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds
            FROM ops_file_placement p JOIN ops_file_root root ON root.root=p.root
            LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
            LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            WHERE p.file_rid=?1)", file), found(row.next()) {}

    bool present() const { return found && row.integer(1) && row.integer(10); }
    // A carried capture stands for its file until a scan reads it.
    bool captured() const
    {
        return present() && (row.integer(20) || (!row.integer(2) && row.integer(0) == row.integer(5)));
    }
    RowId version() const { return row.integer(0); }
    std::string_view recording() const { return row.text(6); }
    std::optional<std::string_view> track() const
    {
        return !found || row.null(19) ? std::nullopt : std::optional<std::string_view>(row.text(19));
    }
    std::string_view evidence() const { return found ? row.text(7) : std::string_view{}; }
    std::optional<ScanReadWitness> native() const
    {
        if (!found || row.null(17)) return {};
        return readNativeCapture(row, 11, {row.integer(15), row.integer(16), static_cast<int>(row.integer(17))});
    }

    // What a selection compares with the live file. A carried file has its
    // recorded size and time, and a tag write still requires native().
    std::optional<ScanReadWitness> recorded() const
    {
        if (!found || !row.integer(20)) return native();
        return ScanReadWitness{{row.integer(15), row.integer(16), std::nullopt}, 0, 0, 0, 0};
    }

    Bytes witness() const
    {
        const auto coordinates = native();
        if (!coordinates) return {};
        return encodeRatingWitness(*coordinates);
    }

    std::optional<std::string> content() const
    {
        return row.null(18) ? std::nullopt : std::optional(std::string(row.text(18)));
    }

    std::string path() const
    {
        std::string path(row.text(3));
        if (path != "/") path += '/';
        path += row.text(4);
        return path;
    }

    MetadataBlob::FullMetadata metadata(GraphBudget &budget) const
    {
        const auto raw = row.bytes(8);
        budget.bytes(raw.size() + static_cast<std::size_t>(row.integer(9)));
        const auto archive = MetadataBlob::decodeChecked(raw, row.integer(9), 256 * 1024);
        if (!archive) fail(CoreErrorCode::Storage, "Invalid current file archive");
        return *archive;
    }

    Query row;
    bool found;
};

std::string_view databasePath(const Database &db)
{
    return sqlite3_db_filename(db.get(), "main");
}

// Restored and moved placements can retain an older selected identity beside a
// fresh scanner-owned recording and edition. Resolve the single inherited
// recording group across qualified restored-binding/1 and local-move/1 links.
// Unrelated accepted or contested links still prevent a write.
std::optional<std::string> restoredRecording(const Database &db, CoreView &view, RowId file, const FileContext &capture)
{
    if (!capture.captured() || !capture.native()) return {};
    const auto installation = readInstallation(db);
    const auto witness = capture.witness();
    Query rows(db, R"(SELECT source.rule,source.target,previous.recording,
            source.capture_evidence=?2,source.digest
        FROM ops_binding_source source
        LEFT JOIN ops_binding_restore previous ON source.rule=?3
            AND previous.file_rid=source.former_rid AND previous.target=source.target
            AND previous.status='qualified'
        JOIN link_key k ON k.from_rid=source.file_rid AND k.relation='file-of' AND k.to_term=source.target
        WHERE source.file_rid=?1 AND source.rule IN (?3,?4) AND k.state=3
        ORDER BY source.target)", file, capture.evidence(),
        binding::restoredBindingRule, binding::localMoveRule);
    const auto content = currentSourceProof(db, file);
    const auto delivered = [&](std::string_view recording) {
        Query acts(db, R"(SELECT a.recording,i.delivered_native FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
            JOIN ops_rating_publication p ON p.intent=i.intent
            WHERE i.file_rid=?1 AND i.disposition=12 AND p.settled=1
              AND i.delivered_native IS NOT NULL AND a.generation=?2 AND a.installation=?3)",
            file, installation.localGeneration, databasePath(db));
        const auto &group = view.sourceGroup(recording);
        while (acts.next()) {
            view.budget.step();
            if (!ratingWitnessBytesMatchPersisted(acts.bytes(1), witness)) continue;
            if (view.sourceGroup(acts.text(0)).canonical == group.canonical) return true;
        }
        return false;
    };
    std::optional<std::string> inherited;
    const auto accept = [&](std::string_view recording) {
        if (!inherited) {
            inherited.emplace(recording);
            return true;
        }
        return view.sourceGroup(*inherited).canonical == view.sourceGroup(recording).canonical;
    };
    while (rows.next()) {
        view.budget.step();
        const auto rule = rows.text(0);
        const auto target = rows.text(1);
        const bool currentProof = rows.integer(3) != 0 && content.matches(rows.text(4));
        if (rule == binding::restoredBindingRule) {
            if (rows.null(2)) continue;
            const auto recording = rows.text(2);
            if (!currentProof && !delivered(recording)) continue;
            if (!accept(recording)) return {};
            continue;
        }
        if (prefix(target) == "recording") {
            if (!currentProof && !delivered(target)) continue;
            if (!accept(target)) return {};
            continue;
        }
        if (prefix(target) == "track") {
            const auto trackGroup = readCanonical(db, AliasRelation::SameAs, target, GraphTrust{}, view.budget);
            std::vector<std::string> candidates;
            for (const auto &trackMember : trackGroup.members) {
                Query plays(db, R"(SELECT k.to_term,k.state FROM identity i JOIN link_key k ON k.from_rid=i.rid
                    WHERE i.public_id=?1 AND k.relation='plays-recording' AND k.state IN (3,4)
                    ORDER BY k.to_term)", trackMember);
                while (plays.next()) {
                    view.budget.step();
                    if (plays.integer(1) == static_cast<RowId>(LinkState::Conflicted)) return {};
                    candidates.emplace_back(plays.text(0));
                }
            }
            std::ranges::sort(candidates);
            const auto tail = std::ranges::unique(candidates);
            candidates.erase(tail.begin(), tail.end());
            bool matched = false;
            for (const auto &recording : candidates) {
                if (!currentProof && !delivered(recording)) continue;
                matched = true;
                if (!accept(recording)) return {};
            }
            if (!matched && currentProof) return {};
        }
    }
    return inherited;
}

State bindingState(const Database &db, CoreView &view, RowId file, const RecordingSource &source,
    const AliasGroup &recordings, const FileContext &capture, bool restored)
{
    Query other(db, R"(SELECT to_term,state,k FROM link_key
        WHERE from_rid=?1 AND relation='file-of' AND state IN (2,3,4))", file);
    bool rejected = false;
    std::map<std::string, RowId, std::less<>> acceptedKeys;
    while (other.next()) {
        view.budget.step();
        const auto state = static_cast<LinkState>(other.integer(1));
        if (state == LinkState::Rejected) {
            rejected = true;
            continue;
        }
        if (state == LinkState::Conflicted) return State::BindingConflict;
        const auto target = other.text(0);
        if (std::ranges::none_of(source.bindings, [&](const auto &binding) { return binding.target == target; })) {
            const bool provisional = restored && (prefix(target) == "recording"
                ? target == capture.recording() && provisionalScannerRecording(db, file, target, capture.track())
                : prefix(target) == "track" && capture.track() && target == *capture.track()
                    && provisionalScannerTrack(db, file, target, capture.recording()));
            if (!provisional) return State::BindingConflict;
        } else {
            acceptedKeys.emplace(target, other.integer(2));
        }
    }
    if (source.bindings.empty()) return rejected ? State::Ineligible : State::Candidate;
    std::optional<std::string_view> edition;
    for (const auto &binding : source.bindings) {
        if (prefix(binding.target) != "track") continue;
        if (restored && capture.track() && binding.target == *capture.track()
            && acceptedKeys.contains(binding.target)
            && provisionalScannerTrack(db, file, binding.target, capture.recording()))
            continue;
        if (!binding.release || (edition && *edition != *binding.release))
            return State::BindingConflict;
        edition = *binding.release;
        const auto trackGroup = readCanonical(db, AliasRelation::SameAs, binding.target, GraphTrust{}, view.budget);
        bool hasAcceptedPlay = false;
        for (const auto &trackMember : trackGroup.members) {
            Query plays(db, R"(SELECT k.to_term,k.state FROM identity i JOIN link_key k ON k.from_rid=i.rid
                WHERE i.public_id=?1 AND k.relation='plays-recording' AND k.state IN (3,4))", trackMember);
            while (plays.next()) {
                view.budget.step();
                if (plays.integer(1) == static_cast<RowId>(LinkState::Conflicted)
                    || !std::ranges::binary_search(recordings.members, plays.text(0)))
                    return State::BindingConflict;
                hasAcceptedPlay = true;
            }
        }
        if (!hasAcceptedPlay) return State::BindingConflict;
    }
    return State::Pending;
}

bool unsettledFile(const Database &db, RowId file)
{
    return Query(db, R"(SELECT 1 FROM ops_binding_loss WHERE file_rid=?1 AND reason='pending'
        UNION ALL SELECT 1 FROM ops_binding_member m JOIN ops_binding_work w ON w.subject=m.key
        WHERE m.file_rid=?1 AND w.scope='recording' AND (w.pending<>0 OR w.reason='incomplete') LIMIT 1)", file).next();
}

bool unsettledRecordings(const Database &db, CoreView &view, const AliasGroup &recordings)
{
    return std::ranges::any_of(recordings.members, [&](const auto &recording) {
        view.budget.step();
        return Query(db, R"(SELECT 1 FROM ops_binding_work w WHERE w.scope='recording'
            AND (w.pending<>0 OR w.reason='incomplete') AND w.subject IN (
                SELECT m.key FROM ops_file_capture c JOIN ops_binding_member m USING(file_rid) WHERE c.recording=?1
                UNION SELECT x.normalized FROM identity i JOIN link_key k ON k.from_rid=i.rid
                    JOIN identifier_link x ON x.k=k.k WHERE i.public_id=?1) LIMIT 1)", recording).next();
    });
}

State targetState(const Database &db, CoreView &view, RowId file, const RecordingSource &source,
    const AliasGroup &recordings, const FileContext &capture, bool selected)
{
    const auto inherited = restoredRecording(db, view, file, capture);
    const auto subject = inherited ? std::string_view(*inherited) : capture.recording();
    const bool restored = inherited && std::ranges::binary_search(recordings.members, subject);
    const auto binding = bindingState(db, view, file, source, recordings, capture, restored);
    if (binding != State::Pending) return binding;
    if (capture.found && !capture.present()) return State::Offline;
    if (!capture.captured() || capture.witness().empty()) return State::CaptureRequired;
    if (!std::ranges::binary_search(recordings.members, subject)) return State::BindingConflict;
    const auto metadata = capture.metadata(view.budget);
    const auto rating = observeFileRating(metadata);
    if (!metadata.rawRatingFields || rating.state == FileRatingObservation::State::Scoped)
        return State::Unsupported;
    if (!selected && (rating.state == FileRatingObservation::State::Ambiguous
        || rating.state == FileRatingObservation::State::Invalid || rating.state == FileRatingObservation::State::Unsupported))
        return State::NeedsApply;
    return State::Pending;
}

State overwriteState(const Database &db, RowId file, const AliasGroup &listeners,
    const FileContext &capture, ByteView binding, bool previousRating, bool selected, GraphBudget &budget)
{
    Query prior(db, R"(SELECT a.listener,i.binding,COALESCE(i.delivered_native,i.native),i.disposition
        FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
        WHERE i.file_rid=?1 ORDER BY i.intent DESC)", file);
    while (prior.next()) {
        budget.step();
        if (!std::ranges::binary_search(listeners.members, prior.text(0))) continue;
        if (!std::ranges::equal(prior.bytes(1), binding)
            || !ratingWitnessBytesMatchPersisted(prior.bytes(2), capture.witness())
            || (prior.integer(3) != static_cast<RowId>(State::Pending)
                && prior.integer(3) != static_cast<RowId>(State::Matching)
                && prior.integer(3) != static_cast<RowId>(State::Published)
                && prior.integer(3) != static_cast<RowId>(State::Superseded)))
            return State::NeedsApply;
        return State::Pending;
    }
    return previousRating && !selected ? State::NeedsApply : State::Pending;
}

[[noreturn]] void staleClaim()
{
    fail(CoreErrorCode::StaleRevision, "Rating intent no longer matches its local authorization");
}

struct IntentCut {
    std::string generation, file, path, evidence;
    RowId version;
    std::uint64_t frontier;
    ScanReadWitness witness;
    std::optional<unsigned> score;
    std::optional<std::string> content;
    std::optional<FileRatingFields> correction;
};

constexpr std::string_view splitRule = "org.muzaiten.rating-split/1";

std::optional<RatingSplitChoice> splitLink(const Database &db, std::string_view id, const CoreInstallation &installation)
{
    Query row(db, R"(SELECT leftid.public_id,k.to_term,l.state,k.state,r.body,
         EXISTS(SELECT 1 FROM link_head h2 JOIN link l2 ON l2.rid=h2.rid
             WHERE h2.k=k.k AND h2.rid<>l.rid AND l2.state='accepted')
        FROM identity i JOIN link l ON l.rid=i.rid JOIN record r ON r.rid=l.rid
        JOIN link_key k ON k.k=l.k JOIN link_head h ON h.k=k.k AND h.rid=l.rid
        JOIN identity leftid ON leftid.rid=k.from_rid JOIN identity origin ON origin.rid=l.origin_rid
        WHERE i.public_id=?1 AND k.relation='same-as' AND origin.public_id=?2)",
        id, installation.writerOrigin);
    if (!row.next() || prefix(row.text(0)) != "recording" || prefix(row.text(1)) != "recording" || row.integer(5))
        return {};
    const bool withdrawn = row.text(2) == "retracted";
    if (withdrawn ? textMember(decodeRecord(row.bytes(4)), "rule") != splitRule
                  : row.text(2) != "accepted" || row.integer(3) != static_cast<RowId>(LinkState::Accepted))
        return {};
    return RatingSplitChoice{std::string(id), std::string(row.text(0)), std::string(row.text(1)), withdrawn};
}

struct CorrectionKey {
    std::string split;
    RowId prior;
};

Bytes groupLinkBasis(const Database &db, const AliasGroup &recordings, GraphBudget &budget)
{
    std::vector<std::string> links;
    for (const auto &recording : recordings.members) {
        Query rows(db, R"(SELECT revision.public_id FROM identity source
            JOIN link_key k ON k.from_rid=source.rid JOIN link_head h ON h.k=k.k
            JOIN link l ON l.rid=h.rid JOIN identity revision ON revision.rid=l.rid
            WHERE source.public_id=?1 AND k.relation='same-as' AND k.state=3 AND l.state='accepted')", recording);
        while (rows.next()) {
            budget.step();
            if (links.size() == CatalogueBatch::maxRecords)
                fail(CoreErrorCode::ResourceRefused, "Too many links in the recording rating basis");
            links.emplace_back(rows.text(0));
        }
    }
    std::ranges::sort(links);
    return encodeRecord(strings(links));
}

Bytes freshGroupBasis(ByteView group, ByteView links, const std::optional<CorrectionKey> &correction = {})
{
    Value::Array basis;
    basis.push_back(Value{Bytes(group.begin(), group.end())});
    basis.push_back(Value{Bytes(links.begin(), links.end())});
    if (correction) {
        basis.push_back(stringValue(correction->split));
        basis.push_back(Value{static_cast<std::uint64_t>(correction->prior)});
    }
    return encodeRecord(Value{std::move(basis)});
}

std::optional<RatingPublicationProof> attributableCorrection(const Database &db, CoreView &view,
    const CoreInstallation &installation, const CorrectionKey &key, RowId file, const FileContext &capture,
    const RecordingSource &source, ByteView heads, std::string_view ownEdit = {})
{
    const auto split = splitLink(db, key.split, installation);
    if (!split || !split->split || !capture.captured() || !capture.native()) return {};
    Query old(db, R"(SELECT a.recording,p.manifest,i.binding,i.delivered_native,a.revisions,a.basis
        FROM ops_rating_publication p JOIN ops_rating_intent i ON i.intent=p.intent
        JOIN ops_rating_act a ON a.edit=i.edit
        WHERE i.intent=?1 AND i.file_rid=?2 AND i.disposition=12 AND p.settled=1
            AND a.generation=?3 AND a.installation=?4 AND a.listener=?5
            AND NOT EXISTS(SELECT 1 FROM ops_rating_intent newer
                JOIN ops_rating_act b ON b.edit=newer.edit WHERE newer.file_rid=i.file_rid
                AND newer.intent>i.intent AND b.listener=a.listener AND newer.edit<>?6))",
        key.prior, file, installation.localGeneration, databasePath(db), installation.listener, ownEdit);
    if (!old.next() || !ratingWitnessBytesMatchPersisted(old.bytes(3), capture.witness())
        || !std::ranges::equal(old.bytes(2), bindingBasis(source.bindings))) return {};
    const auto &original = view.sourceGroup(old.text(0));
    const auto &current = view.sourceGroup(capture.recording());
    const auto includes = [](const AliasGroup &group, const std::string &recording) {
        return std::ranges::binary_search(group.members, recording);
    };
    if (original.canonical == current.canonical ||
        !((includes(original, split->left) && includes(current, split->right))
          || (includes(original, split->right) && includes(current, split->left))))
        return {};

    const auto active = decodeRecord(heads), recorded = decodeRecord(old.bytes(4));
    const auto *now = get<Value::Array>(&active), *then = get<Value::Array>(&recorded);
    if (!now || !then
        || !std::ranges::all_of(*now, [&](const Value &head) { return std::ranges::any_of(*then, [&](const Value &earlier) { return asText(earlier) == asText(head); }); }))
        return {};
    const auto splitRow = *identityRow(db, key.split);
    bool cited = false;
    for (const auto &revision : *then) {
        view.budget.step();
        if (Query(db, R"(SELECT 1 FROM identity i JOIN cites c ON c.revision_rid=i.rid
            JOIN link_parent p ON p.parent=c.cited_rid WHERE i.public_id=?1 AND p.child=?2)",
            asText(revision), splitRow).next()) {
            cited = true;
            break;
        }
    }
    if (!cited) {
        const auto originalBasis = decodeRecord(old.bytes(5));
        const auto *originalFields = get<Value::Array>(&originalBasis);
        if (!originalFields || originalFields->size() != 2) return {};
        const auto *originalLinks = get<Bytes>(&(*originalFields)[1]);
        if (!originalLinks) return {};
        const auto links = decodeRecord(*originalLinks);
        const auto *list = get<Value::Array>(&links);
        if (!list) return {};
        for (const auto &link : *list) {
            view.budget.step();
            if (Query(db, R"(SELECT 1 FROM link_parent p JOIN identity i ON i.rid=p.parent
                WHERE p.child=?1 AND i.public_id=?2)", splitRow, asText(link)).next()) {
                cited = true;
                break;
            }
        }
        if (!cited) return {};
    }
    const auto manifest = old.bytes(1);
    auto proof = RatingPublicationProof::restore(
        std::string_view(reinterpret_cast<const char *>(manifest.data()), manifest.size()));
    if (!proof || proof->sideName.empty() || proof->sourcePath != capture.path()
        || !muzaiten::fs_identity::devicesMatchPersisted(proof->output.device, capture.native()->device)
        || proof->output.inode != capture.native()->inode
        || proof->output.signature != capture.native()->signature
        || observeFileRating(capture.metadata(view.budget)).fields != proof->intendedFields)
        return {};
    return std::move(*proof);
}

struct RatingAuthorization {
    CoreInstallation installation;
    AliasGroup recordings;
    std::optional<unsigned> score;
    std::vector<RecordingSource> files;
    std::optional<CorrectionKey> correction = {};
    Bytes heads = {};
    std::string edit = {};
};

RatingAuthorization activeAct(const Database &db, CoreView &view, std::string_view edit)
{
    const auto installation = readInstallation(db);
    Query row(db, R"(SELECT listener,recording,score,generation,installation,basis,revisions
        FROM ops_rating_act WHERE edit=?1)", edit);
    if (!row.next() || row.text(3) != installation.localGeneration || row.text(4) != databasePath(db)
        || !checkBindingInstallation(db))
        staleClaim();
    const auto &recordings = view.sourceGroup(row.text(1));
    const auto listeners = readCanonical(db, AliasRelation::SameListener, row.text(0), GraphTrust{}, view.budget);
    const auto original = decodeRecord(row.bytes(5));
    const auto *basis = get<Value::Array>(&original);
    if (!basis || basis->empty()) staleClaim();
    const auto *fresh = get<Bytes>(&basis->front());
    const auto group = groupBasis(listeners, recordings);
    if (!std::ranges::equal(group, fresh ? ByteView(*fresh) : row.bytes(5))) staleClaim();
    std::optional<CorrectionKey> correction;
    if (fresh) {
        if (basis->size() != 2 && basis->size() != 4) staleClaim();
        const auto *links = get<Bytes>(&(*basis)[1]);
        if (!links || *links != groupLinkBasis(db, recordings, view.budget)) staleClaim();
    }
    if (fresh && basis->size() == 4) {
        const auto prior = get<std::uint64_t>(&basis->back());
        if (!prior || !*prior || *prior > static_cast<std::uint64_t>(std::numeric_limits<RowId>::max())) staleClaim();
        correction = CorrectionKey{std::string(asText((*basis)[2])), static_cast<RowId>(*prior)};
    }
    const auto ratings = view.annotations(row.text(0), row.text(1), "rating/1");
    std::vector<std::string> heads;
    for (const auto &head : ratings.heads) heads.push_back(head.id);
    std::ranges::sort(heads);
    if (ratings.conflict() || (!correction && (!ratings.current || heads.empty()))
        || !std::ranges::equal(encodeRecord(strings(heads)), row.bytes(6)))
        staleClaim();

    if (!fresh) {
        // The first revision of a local edit carries the grouping citations.
        // At least one originally cited acceptance must still support each edge.
        Query lostBasis(db, R"(SELECT 1 FROM cites c
            JOIN link l ON l.rid=c.cited_rid
            JOIN link_key k ON k.k=l.k
            LEFT JOIN link_head h ON h.k=l.k AND h.rid=l.rid
            WHERE c.revision_rid=?1 AND l.state='accepted' AND k.relation IN ('same-as','same-listener')
            GROUP BY l.k,k.state HAVING k.state<>?2 OR count(h.rid)=0 LIMIT 1)",
            *identityRow(db, heads.front()), static_cast<RowId>(LinkState::Accepted));
        if (lostBasis.next()) staleClaim();
    }

    auto files = view.ratingFiles(row.text(1));
    return {installation, recordings,
        row.null(2) ? std::nullopt : std::optional(static_cast<unsigned>(row.integer(2))), std::move(files),
        std::move(correction), encodeRecord(strings(heads)), std::string(edit)};
}

IntentCut activeFile(const Database &db, CoreView &view, const RatingAuthorization &act, RowId intent)
{
    Query row(db, R"(SELECT file_rid,version,evidence,binding,native,disposition
        FROM ops_rating_intent WHERE intent=?1)", intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    if (row.integer(5) != static_cast<RowId>(State::Pending)) staleClaim();

    const auto fileRow = row.integer(0);
    FileContext capture(db, fileRow);
    if (!capture.captured() || capture.version() != row.integer(1) || capture.evidence() != row.text(2)
        || !ratingWitnessBytesMatchPersisted(row.bytes(4), capture.witness()))
        staleClaim();

    const auto file = publicId(db, fileRow);
    const auto source = std::ranges::lower_bound(act.files, file, {}, &RecordingSource::id);
    const auto inherited = restoredRecording(db, view, fileRow, capture);
    if (source == act.files.end() || source->id != file
        || bindingState(db, view, fileRow, *source, act.recordings, capture,
            inherited && std::ranges::binary_search(act.recordings.members, *inherited)) != State::Pending
        || !std::ranges::equal(bindingBasis(source->bindings), row.bytes(3)))
        staleClaim();
    std::optional<FileRatingFields> correction;
    if (act.correction) {
        const auto proof = attributableCorrection(db, view, act.installation, *act.correction,
            fileRow, capture, *source, act.heads, act.edit);
        if (!proof) staleClaim();
        correction = proof->previousFields;
    }
    return {act.installation.localGeneration, file, capture.path(), std::string(capture.evidence()), capture.version(),
        act.installation.frontier, *capture.native(), act.score, capture.content(), std::move(correction)};
}

IntentCut activeIntent(const Database &db, RowId intent)
{
    Query row(db, "SELECT edit FROM ops_rating_intent WHERE intent=?1", intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    CoreView view(db, {});
    return activeFile(db, view, activeAct(db, view, row.text(0)), intent);
}

std::optional<RatingAuthorization> currentRating(const Database &db, CoreView &view, std::string_view recording,
    Bytes &heads, bool forCorrection = false)
{
    const auto installation = readInstallation(db);
    if (!checkBindingInstallation(db)) return {};
    const auto personal = view.personal(installation.listener, recording, {});
    if (personal.ratings.conflict() || (!forCorrection && (!personal.ratings.current
        || (personal.active.state != PersonalState::Set && personal.active.state != PersonalState::Cleared))))
        return {};
    std::vector<std::string> revisions;
    for (const auto &head : personal.ratings.heads) revisions.push_back(head.id);
    std::ranges::sort(revisions);
    heads = encodeRecord(strings(revisions));
    const auto &recordings = view.sourceGroup(recording);
    return RatingAuthorization{installation, recordings, personal.active.score, view.ratingFiles(recording)};
}

std::string differenceBasis(const RatingAuthorization &act, const AliasGroup &listeners,
    const FileContext &capture, ByteView binding, ByteView heads, ByteView links, State state,
    std::string_view recording, std::string_view file,
    std::optional<std::string_view> correction = {})
{
    Value::Array fields;
    fields.push_back(stringValue(act.installation.localGeneration));
    fields.push_back(stringValue(recording));
    fields.push_back(stringValue(file));
    fields.push_back(Value{std::uint64_t(capture.found ? capture.version() : 0)});
    fields.push_back(stringValue(capture.evidence()));
    fields.push_back(Value{capture.captured() ? capture.witness() : Bytes{}});
    fields.push_back(Value{Bytes(binding.begin(), binding.end())});
    fields.push_back(Value{Bytes(heads.begin(), heads.end())});
    fields.push_back(Value{Bytes(links.begin(), links.end())});
    fields.push_back(Value{groupBasis(listeners, act.recordings)});
    fields.push_back(Value{static_cast<std::uint64_t>(state)});
    if (correction) fields.push_back(stringValue(*correction));
    const auto encoded = encodeRecord(Value{std::move(fields)});
    const auto digest = native::sha256Bytes(std::span<const std::uint8_t>(encoded.data(), encoded.size()));
    return std::string(reinterpret_cast<const char *>(digest.data()), digest.size());
}

std::string bindingLabel(const RecordingSource &source)
{
    std::vector<std::string> locations;
    for (const auto &binding : source.bindings) {
        const std::string &loc = binding.release ? *binding.release : binding.target;
        if (std::ranges::find(locations, loc) == locations.end()) {
            locations.push_back(loc);
        }
    }
    std::string out;
    for (std::size_t i = 0; i < locations.size(); ++i) {
        if (i > 0) out.append(", ");
        out.append(locations[i]);
    }
    return out;
}

std::string fileDecisionBasis(const FileContext &capture, ByteView binding)
{
    Value::Array basis;
    basis.push_back(stringValue(capture.evidence()));
    basis.push_back(Value{capture.witness()});
    basis.push_back(Value{Bytes(binding.begin(), binding.end())});
    const auto encoded = encodeRecord(Value{std::move(basis)});
    const auto digest = native::sha256Bytes(std::span<const std::uint8_t>(encoded.data(), encoded.size()));
    return std::string(reinterpret_cast<const char *>(digest.data()), digest.size());
}

std::string joinStrings(const std::vector<std::string> &items, std::string_view sep)
{
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out.append(sep);
        out.append(items[i]);
    }
    return out;
}

std::string rawRatingLabel(const FileRatingFields &fields)
{
    std::vector<std::string> labels;
    if (fields.rating) labels.push_back("RATING = " + joinStrings(*fields.rating, " | "));
    if (fields.fmps) labels.push_back("FMPS_RATING = " + joinStrings(*fields.fmps, " | "));
    return joinStrings(labels, "\n");
}

void describeRatingFile(RatingReviewRow &item, const MetadataBlob::FullMetadata &metadata)
{
    if (const auto it = metadata.tags.find("TITLE"); it != metadata.tags.end() && !it->second.empty()) {
        item.title = it->second.front();
    }
    const auto observed = observeFileRating(metadata);
    item.observed = observed.value;
    using Observation = FileRatingObservation::State;
    item.observedMissing = observed.state == Observation::Missing;
    switch (observed.state) {
    case Observation::Scoped: item.observation = "Partial stream evidence"; break;
    case Observation::Ambiguous: item.observation = "Conflicting rating tags"; break;
    case Observation::Invalid: item.observation = "Invalid rating tag"; break;
    case Observation::Unsupported: item.observation = "Unknown rating format"; break;
    case Observation::Exact:
    case Observation::Missing: break;
    }
    const auto raw = rawRatingLabel(observed.fields);
    if (!raw.empty()) {
        if (!item.observation.empty()) item.observation += '\n';
        item.observation += raw;
    }
}

bool alreadyDecided(const Database &db, const RatingAuthorization &act, const FileContext &capture,
    RowId file, ByteView binding, ByteView heads, ByteView group, ByteView links)
{
    const auto native = capture.captured() ? capture.witness() : Bytes{};
    Query rows(db, R"(SELECT i.native FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
        WHERE i.file_rid=?1 AND a.listener=?2 AND a.generation=?3 AND a.installation=?4
          AND a.revisions=?5 AND a.basis IN (?6,?10) AND i.binding=?7
          AND i.version IS ?8 AND i.evidence IS ?9 AND i.disposition IN (0,6,9,11,12,13,14,15))",
        file, act.installation.listener, act.installation.localGeneration, databasePath(db),
        heads, group, binding, capture.found ? std::optional(capture.version()) : std::nullopt,
        capture.evidence().empty() ? std::nullopt : std::optional(capture.evidence()),
        ByteView(freshGroupBasis(group, links)));
    while (rows.next()) {
        if (native.empty()) {
            if (rows.null(0)) return true;
        } else if (!rows.null(0) && ratingWitnessBytesMatchPersisted(rows.bytes(0), native)) {
            return true;
        }
    }
    return false;
}

std::optional<RatingReviewRow> fileDifference(const Database &db, CoreView &view, std::string_view recording,
    const RatingAuthorization &act, const AliasGroup &listeners, const RecordingSource &source, ByteView heads, ByteView links)
{
    const auto file = *identityRow(db, source.id);
    const FileContext capture(db, file);
    const auto binding = bindingBasis(source.bindings);
    const auto group = groupBasis(listeners, act.recordings);
    const auto state = targetState(db, view, file, source, act.recordings, capture, true);
    if (source.bindings.empty() || !capture.found
        || alreadyDecided(db, act, capture, file, binding, heads, group, links))
        return {};
    std::optional<MetadataBlob::FullMetadata> metadata;
    if (capture.captured()) {
        metadata = capture.metadata(view.budget);
        const auto observed = observeFileRating(*metadata);
        if ((act.score && observed.value == static_cast<int>(*act.score))
            || (!act.score && observed.state == FileRatingObservation::State::Missing))
            return {};
    }
    RatingReviewRow row{{-file, source.id, state == State::Pending ? State::NeedsApply : state}, {},
        capture.path(), std::string(recording), {}, act.score ? std::optional(static_cast<int>(*act.score)) : std::nullopt,
        {}, {}, false, {}, {}, bindingLabel(source)};
    if (state == State::Pending) row.version = capture.version();
    if (metadata) describeRatingFile(row, *metadata);
    row.difference = RatingDifference{std::string(recording), source.id,
        differenceBasis(act, listeners, capture, binding, heads, links, state, recording, source.id)};
    return row;
}

RatingTargetDecision keepDifference(const Database &db, std::string_view edit, std::string_view recording,
    const RatingAuthorization &act, const FileContext &capture, RowId file, std::string_view fileId,
    ByteView binding, ByteView heads, ByteView group, bool apply)
{
    const auto native = capture.captured() ? capture.witness() : Bytes{};
    if (const auto expected = capture.native();
        capture.captured() && expected && !scanWitnessMatchesPersisted(*expected, scanPathWitness(capture.path())))
        staleClaim();
    write(db, "INSERT INTO identity(public_id,required_kind) VALUES(?1,'edit')", edit);
    write(db, "INSERT INTO ops_rating_act VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
        edit, act.installation.listener, recording, act.score ? std::optional(static_cast<RowId>(*act.score)) : std::nullopt,
        act.installation.localGeneration, databasePath(db), group, heads);
    const auto state = apply ? State::Pending : State::Cancelled;
    if (apply) {
        write(db, R"(UPDATE ops_rating_intent SET disposition=?3,attempt=NULL,claimed_frontier=NULL
            WHERE file_rid=?1 AND disposition=0 AND EXISTS (
                SELECT 1 FROM ops_rating_act a WHERE a.edit=ops_rating_intent.edit AND a.listener=?2))",
            file, act.installation.listener, static_cast<RowId>(State::Superseded));
    }
    write(db, R"(INSERT INTO ops_rating_intent(edit,file_rid,disposition,version,evidence,binding,native)
        VALUES(?1,?2,?3,?4,?5,?6,?7))", edit, file, static_cast<RowId>(state),
        capture.found ? std::optional(capture.version()) : std::nullopt,
        capture.evidence().empty() ? std::nullopt : std::optional(capture.evidence()),
        binding, native.empty() ? std::nullopt : std::optional(ByteView(native)));
    const auto intent = db.inserted();
    if (apply) (void)activeIntent(db, intent);
    return {intent, std::string(fileId), state};
}

struct CorrectionRow {
    RatingReviewRow row;
    std::optional<unsigned> score;
    Bytes binding, group;
};

std::optional<CorrectionRow> correctionRow(const Database &db, CoreView &view,
    std::string_view split, const RecordingSource &source, std::string_view recording,
    const RatingAuthorization &act, ByteView heads, ByteView links)
{
    const auto file = *identityRow(db, source.id);
    Query recent(db, R"(SELECT i.intent FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit
        WHERE i.file_rid=?1 AND a.listener=?2 AND a.generation=?3 AND a.installation=?4
        ORDER BY i.intent DESC LIMIT 1)", file, act.installation.listener, act.installation.localGeneration, databasePath(db));
    if (!recent.next()) return {};
    CorrectionKey key{std::string(split), recent.integer(0)};
    const FileContext capture(db, file);
    if (targetState(db, view, file, source, act.recordings, capture, true) != State::Pending) return {};
    const auto proof = attributableCorrection(db, view, act.installation, key, file, capture, source, heads);
    if (!proof) return {};
    const auto original = observeRatingFields(proof->previousFields);
    const auto supported = original.state == FileRatingObservation::State::Exact
        || original.state == FileRatingObservation::State::Missing;
    const auto state = supported ? State::NeedsApply : State::Unsupported;
    const auto listeners = readCanonical(db, AliasRelation::SameListener, act.installation.listener, GraphTrust{}, view.budget);
    auto binding = bindingBasis(source.bindings);
    RatingReviewRow row{{-file, source.id, state}, {}, capture.path(), std::string(recording), {}, original.value,
        {}, supported ? std::optional(capture.version()) : std::nullopt, false, {}, {}, bindingLabel(source)};
    describeRatingFile(row, capture.metadata(view.budget));
    row.intendedFields = original.state == FileRatingObservation::State::Missing ? std::string("No rating tags")
        : rawRatingLabel(original.fields);
    row.difference = RatingDifference{std::string(recording), source.id,
        differenceBasis(act, listeners, capture, binding, heads, links, state, recording, source.id, key.split + "/" + std::to_string(key.prior)),
        key.split};
    const auto score = original.value ? std::optional(static_cast<unsigned>(*original.value)) : std::nullopt;
    auto group = freshGroupBasis(groupBasis(listeners, act.recordings), links, key);
    return CorrectionRow{std::move(row), score, std::move(binding), std::move(group)};
}

bool isVerifiedLegacySurrogate(const Database &db, const CoreInstallation &installation, RowId fileRid,
    const RecordingSource &source, const AliasGroup &subjects, std::span<const RecordingSource> files,
    GraphBudget &budget)
{
    if (source.bindings.size() != 1) return false;
    const auto &binding = source.bindings.front();
    if (binding.release || prefix(binding.target) != "recording" || binding.links.empty())
        return false;

    Query locator(db, "SELECT native_path FROM ops_file_locator WHERE file_rid=?1", fileRid);
    if (!locator.next()) return false;
    const std::string nativePath(locator.text(0));
    if (nativePath.empty()) return false;

    const std::string &recordingL = binding.target;
    Query fileHeads(db, R"(SELECT l.state,r.body FROM link_key k
        JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid JOIN record r ON r.rid=l.rid
        WHERE k.from_rid=?1 AND k.relation='file-of' AND k.to_term=?2 AND k.state=3 AND k.negative=0)",
        fileRid, recordingL);
    bool hasBridgeHead = false;
    while (fileHeads.next()) {
        budget.step();
        if (fileHeads.text(0) != "accepted"
            || textMember(decodeRecord(fileHeads.bytes(1)), "rule") != legacyBridgeRule)
            return false;
        hasBridgeHead = true;
    }
    if (!hasBridgeHead) return false;

    Query legacyRows(db, R"(SELECT r.body FROM identity i
        JOIN evidence e ON e.subject_rid=i.rid JOIN record r ON r.rid=e.rid
        WHERE i.public_id=?1 AND e.kind='org.muzaiten.library-row/1')", recordingL);
    bool hasTrackRow = false;
    while (legacyRows.next()) {
        budget.step();
        const auto body = decodeRecord(legacyRows.bytes(0));
        const auto *value = member(body, "value");
        const auto *columns = value && textMember(*value, "table") == "library.tracks"
            ? member(*value, "columns") : nullptr;
        if (columns && textMember(*columns, "path") == nativePath) {
            hasTrackRow = true;
            break;
        }
    }
    if (!hasTrackRow) return false;

    for (const auto &other : files) {
        budget.step();
        if (other.id == source.id || other.bindings.empty()) continue;
        const auto managedRid = identityRow(db, other.id);
        if (!managedRid) continue;
        const FileContext managed(db, *managedRid);
        if (!managed.found || managed.recording().empty() || managed.path() != nativePath) continue;
        const std::string recordingS(managed.recording());
        if (recordingS == recordingL || !std::ranges::binary_search(subjects.members, recordingS))
            continue;
        const auto [first, second] = std::minmax(recordingL, recordingS);
        Query sameAs(db, R"(SELECT h.rid,r.body FROM identity leftid
            JOIN link_key k ON k.from_rid=leftid.rid AND k.relation='same-as' AND k.to_term=?2
            JOIN link_head h ON h.k=k.k JOIN link l ON l.rid=h.rid
            JOIN identity origin ON origin.rid=l.origin_rid JOIN record r ON r.rid=l.rid
            WHERE leftid.public_id=?1 AND k.state=3 AND k.negative=0
              AND l.state='accepted' AND origin.public_id=?3)",
            first, second, installation.writerOrigin);
        while (sameAs.next()) {
            budget.step();
            if (textMember(decodeRecord(sameAs.bytes(1)), "rule") != legacyAdoptionIdentityRule)
                continue;
            Query cited(db, R"(SELECT subj.public_id,r.body FROM cites c
                JOIN evidence e ON e.rid=c.cited_rid
                JOIN identity subj ON subj.rid=e.subject_rid
                JOIN record r ON r.rid=e.rid
                WHERE c.revision_rid=?1 AND e.kind='private-metadata/1')", sameAs.integer(0));
            while (cited.next()) {
                budget.step();
                if (cited.text(0) != recordingS) continue;
                const auto evBody = decodeRecord(cited.bytes(1));
                const auto *evSource = member(member(evBody, "value"), "source");
                if (evSource && textMember(*evSource, "file") == other.id)
                    return true;
            }
        }
    }
    return false;
}

}

musicdata::Bytes encodeRatingWitness(const ScanReadWitness &witness)
{
    const auto bytes = witnessBytes(witness);
    return {bytes.begin(), bytes.end()};
}

bool ratingWitnessBytesMatchPersisted(musicdata::ByteView stored, musicdata::ByteView live) noexcept
{
    if (std::ranges::equal(stored, live)) return true;
    constexpr std::size_t expectedBytes = 7 * sizeof(std::uint64_t);
    if (stored.size() != expectedBytes || live.size() != expectedBytes) return false;
    // Compare all 7 packed fields: [size, mtimeSec, mtimeNsec, device, inode, ctimeSec, ctimeNsec].
    for (std::size_t i = 0; i < 7; ++i) {
        if (i == 3) continue;
        const auto offset = i * sizeof(std::uint64_t);
        if (!std::ranges::equal(stored.subspan(offset, sizeof(std::uint64_t)),
                live.subspan(offset, sizeof(std::uint64_t))))
            return false;
    }
    const auto storedDevice = readU64BE(stored.data() + 3 * sizeof(std::uint64_t));
    const auto liveDevice = readU64BE(live.data() + 3 * sizeof(std::uint64_t));
    return muzaiten::fs_identity::devicesMatchPersisted(storedDevice, liveDevice);
}

bool localRatingInstallation(const Database &db)
{
    return checkBindingInstallation(db);
}

std::optional<ScanReadWitness> readNativeCapture(const Query &row, int offset, ScanFileSignature signature)
{
    for (int column = offset; column != offset + 4; ++column)
        if (row.null(column)) return {};
    const auto coordinate = [&](int column) {
        const auto text = row.text(column);
        std::uint64_t value;
        const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
            fail(CoreErrorCode::Storage, "Invalid native file capture coordinate");
        return value;
    };
    const auto nanoseconds = row.integer(offset + 3);
    if (nanoseconds < 0 || nanoseconds >= 1000000000)
        fail(CoreErrorCode::Storage, "Invalid native file capture timestamp");
    return ScanReadWitness{signature, coordinate(offset), coordinate(offset + 1),
        row.integer(offset + 2), static_cast<int>(nanoseconds)};
}

void checkLocalRatingSelection(const Database &db, const RatingSelection &selected, const AliasGroup &subjects,
    const std::function<bool()> &cancelled)
{
    const auto file = identityRow(db, selected.file);
    if (!file) staleClaim();
    FileContext capture(db, *file);
    if (!capture.captured() || capture.version() != selected.version
        || (selected.selectedSource && (!scanWitnessMatchesPersisted(capture.recorded(), *selected.selectedSource)
            || scanPathWitness(capture.path()) != selected.selectedSource)))
        staleClaim();
    CoreView view(db, {{}, cancelled});
    const auto inherited = restoredRecording(db, view, *file, capture);
    if ((inherited ? std::string_view(*inherited) : capture.recording()) != selected.recording) staleClaim();
    const auto files = view.ratingFiles(selected.recording);
    const auto source = std::ranges::find(files, selected.file, &RecordingSource::id);
    if (source == files.end() || bindingState(db, view, *file, *source, subjects, capture, inherited.has_value()) != State::Pending)
        staleClaim();
}

std::optional<RatingSelection> selectFileRating(const Database &db, std::string_view path)
{
    checkScanPath(path, true);
    for (auto slash = path.rfind('/'); slash != path.npos; slash = slash ? path.rfind('/', slash - 1) : path.npos) {
        Query file(db, R"(SELECT p.file_rid,i.public_id FROM ops_file_root root
            JOIN ops_file_placement p ON p.root=root.root JOIN identity i ON i.rid=p.file_rid
            WHERE root.absolute_path=?1 AND p.relative_path=?2)", path.substr(0, slash ? slash : 1),
            path.substr(slash + 1));
        if (!file.next()) continue;
        const auto fileRow = file.integer(0);
        FileContext capture(db, fileRow);
        if (!capture.captured()) return {};
        CoreView view(db, {});
        const auto inherited = restoredRecording(db, view, fileRow, capture);
        const auto subject = inherited ? std::string_view(*inherited) : capture.recording();
        const auto &recordings = view.sourceGroup(subject);
        const auto files = view.ratingFiles(subject);
        const auto source = std::ranges::find(files, file.text(1), &RecordingSource::id);
        if (source == files.end() || bindingState(db, view, fileRow, *source, recordings, capture, inherited.has_value()) != State::Pending)
            return {};
        return RatingSelection{readInstallation(db).listener, std::string(subject),
            std::string(file.text(1)), capture.version(), observeFileRating(capture.metadata(view.budget)).value, capture.recorded()};
    }
    return {};
}

std::vector<RatingTargetDecision> keepRatingIntents(const Database &db, std::string_view act,
    const EditAnnotation &edit, const RatingSelection &selected, const AliasGroup &listeners, const AliasGroup &subjects,
    bool previousRating, std::span<const std::string> revisions, const std::function<bool()> &cancelled)
{
    CoreView view(db, {{}, cancelled});
    const auto files = view.ratingFiles(edit.subject);
    if (files.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "Rating intent fanout exceeds the record limit");
    const auto installation = readInstallation(db);
    const auto score = std::get<RatingEdit>(edit.value).score;
    const auto basis = groupBasis(listeners, subjects);
    const auto original = encodeRecord(strings(revisions));
    write(db, "INSERT INTO ops_rating_act VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
        act, edit.listener, edit.subject, score ? std::optional(static_cast<RowId>(*score)) : std::nullopt,
        installation.localGeneration, databasePath(db), ByteView(basis), ByteView(original));

    std::vector<RatingTargetDecision> decisions;
    std::optional<bool> unsettled;
    for (const auto &source : files) {
        view.budget.step();
        const auto file = *identityRow(db, source.id);
        FileContext capture(db, file);
        const auto binding = bindingBasis(source.bindings);
        const auto native = capture.witness();
        const bool chosen = source.id == selected.file;
        auto state = targetState(db, view, file, source, subjects, capture, chosen);
        // Exempt verified bridged legacy surrogate files unified with a
        // managed placement at the same path, as well as ad-hoc Core files
        // outside managed roots; keep CaptureRequired and BindingConflict for
        // all other unmanaged sources.
        if (!capture.found && Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_file'").next()
            && Query(db, "SELECT 1 FROM ops_adhoc_file WHERE file_rid=?1", file).next())
            continue;
        if (!capture.found && state == State::CaptureRequired
            && isVerifiedLegacySurrogate(db, installation, file, source, subjects, files, view.budget))
            continue;
        if (state == State::Pending && !chosen && subjects.members.size() > 1) {
            if (!unsettled) unsettled = unsettledRecordings(db, view, subjects);
            if (*unsettled || unsettledFile(db, file)) state = State::NeedsApply;
        }
        if (state == State::Pending)
            state = overwriteState(db, file, listeners, capture, binding, previousRating, chosen, view.budget);

        for (const auto &listener : listeners.members) {
            view.budget.step();
            write(db, R"(UPDATE ops_rating_intent SET disposition=?3,attempt=NULL,claimed_frontier=NULL
                WHERE file_rid=?1 AND disposition=0 AND EXISTS (
                    SELECT 1 FROM ops_rating_act a WHERE a.edit=ops_rating_intent.edit AND a.listener=?2))",
                file, listener, static_cast<RowId>(State::Superseded));
        }
        write(db, R"(INSERT INTO ops_rating_intent(edit,file_rid,disposition,version,evidence,binding,native)
            VALUES(?1,?2,?3,?4,?5,?6,?7))", act, file, static_cast<RowId>(state),
            capture.found ? std::optional(capture.version()) : std::nullopt,
            capture.evidence().empty() ? std::nullopt : std::optional(capture.evidence()), ByteView(binding),
            native.empty() ? std::nullopt : std::optional(native));
        decisions.push_back({db.inserted(), source.id, state});
    }
    return decisions;
}

std::vector<RatingIntentStatus> readRatingIntents(const Database &db, std::string_view act, RowId after, unsigned limit)
{
    if (act.empty() && !localRatingInstallation(db)) return {};
    const auto sql = act.empty() ? R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,i.edit
        FROM ops_rating_intent i JOIN identity f ON f.rid=i.file_rid
        WHERE i.disposition=0 AND i.intent>?2 AND NOT EXISTS (
            SELECT 1 FROM ops_rating_publication p WHERE p.intent=i.intent) ORDER BY i.intent LIMIT ?3)"
        : R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,i.edit
        FROM ops_rating_intent i JOIN identity f ON f.rid=i.file_rid
        WHERE i.edit=?1 AND i.intent>?2 ORDER BY i.intent LIMIT ?3)";
    Query rows(db, sql, act, after, limit);
    std::vector<RatingIntentStatus> results;
    CoreView view(db, {});
    std::optional<RatingAuthorization> actBasis;
    std::string checked;
    while (rows.next()) {
        auto state = static_cast<State>(rows.integer(2));
        if (state == State::Pending) {
            try {
                if (checked != rows.text(4)) {
                    checked = rows.text(4);
                    actBasis.reset();
                    actBasis = activeAct(db, view, checked);
                }
                if (!actBasis) staleClaim();
                (void)activeFile(db, view, *actBasis, rows.integer(0));
            } catch (const Failure &error) {
                if (error.error.code != CoreErrorCode::StaleRevision) throw;
                state = State::Stale;
            }
        }
        results.push_back({{rows.integer(0), std::string(rows.text(1)), state},
            rows.null(3) ? std::nullopt : std::optional(std::string(rows.text(3)))});
    }
    return results;
}

std::vector<RatingReviewRow> readRatingReview(const Database &db, std::optional<RowId> before)
{
    Query rows(db, R"(SELECT i.intent,f.public_id,i.disposition,i.attempt,a.recording,a.edit,a.score,i.file_rid,
        p.settled,p.manifest
        FROM ops_rating_intent i JOIN ops_rating_act a ON a.edit=i.edit JOIN identity f ON f.rid=i.file_rid
        LEFT JOIN ops_rating_publication p ON p.intent=i.intent
        WHERE i.intent<?1 AND a.installation=?2 AND a.generation=?3 ORDER BY i.intent DESC LIMIT 32)",
        before.value_or(std::numeric_limits<RowId>::max()), databasePath(db), readInstallation(db).localGeneration);
    std::vector<RatingReviewRow> result;
    if (!localRatingInstallation(db)) return result;
    CoreView view(db, {});
    while (rows.next()) {
        FileContext capture(db, rows.integer(7));
        auto &item = result.emplace_back(RatingReviewRow{
            {rows.integer(0), std::string(rows.text(1)), static_cast<State>(rows.integer(2))},
            rows.null(3) ? std::nullopt : std::optional(std::string(rows.text(3))),
            capture.found ? capture.path() : std::string{},
            std::string(rows.text(4)), std::string(rows.text(5)),
            rows.null(6) ? std::nullopt : std::optional(static_cast<int>(rows.integer(6))), {}, {}, false, {}, {}});
        if (!rows.null(8) && rows.integer(8) != 0 && !rows.null(9)) {
            const auto raw = rows.bytes(9);
            if (item.target.state == State::Published) {
                item.retirementPending = raw.size() < 4 || raw[0] != 0 || raw[1] != 0 || raw[2] != 0 || raw[3] != 2;
            } else if (item.target.state == State::ExternalConflict) {
                if (const auto proof = RatingPublicationProof::restore(
                        std::string_view(reinterpret_cast<const char *>(raw.data()), raw.size()))) {
                    item.preservedOriginal = proof->preservedOriginalPath();
                }
            }
        }
        if (capture.captured()) describeRatingFile(item, capture.metadata(view.budget));
        try {
            const auto act = activeAct(db, view, item.edit);
            const auto source = std::ranges::lower_bound(act.files, item.target.file, {}, &RecordingSource::id);
            if (source != act.files.end() && source->id == item.target.file) {
                item.binding = bindingLabel(*source);
                if (targetState(db, view, rows.integer(7), *source, act.recordings, capture, true) == State::Pending) {
                    item.version = capture.version();
                    item.observedBasis = fileDecisionBasis(capture, bindingBasis(source->bindings));
                }
            }
            if (item.target.state == State::Pending) (void)activeFile(db, view, act, item.target.id);
        } catch (const Failure &error) {
            if (error.error.code != CoreErrorCode::StaleRevision) throw;
            if (item.target.state == State::Pending) item.target.state = State::Stale;
        }
    }
    return result;
}

std::vector<RatingSplitChoice> readRatingSplits(const Database &db, std::string_view recording)
{
    if (!localRatingInstallation(db)) return {};
    const auto file = identityRow(db, recording);
    if (!file) return {};
    const auto installation = readInstallation(db);
    Query heads(db, R"(WITH keys AS (
            SELECT k FROM link_key WHERE from_rid=?1 AND relation='same-as'
            UNION SELECT k FROM link_key WHERE to_rid=?1 AND relation='same-as')
        SELECT i.public_id FROM keys JOIN link_head h ON h.k=keys.k
        JOIN link l ON l.rid=h.rid JOIN identity o ON o.rid=l.origin_rid JOIN identity i ON i.rid=l.rid
        WHERE o.public_id=?2 AND l.state IN ('accepted','retracted')
        ORDER BY h.rid DESC LIMIT ?3)", *file, installation.writerOrigin, maxRatingIntentPage);
    std::vector<RatingSplitChoice> choices;
    while (heads.next()) {
        if (auto split = splitLink(db, heads.text(0), installation)) choices.push_back(std::move(*split));
    }
    return choices;
}

CatalogueCommit splitRatingBinding(const Database &db, std::string_view accepted, std::string_view revision,
    const std::function<bool()> &cancelled)
{
    if (!localRatingInstallation(db)) staleClaim();
    const auto installation = readInstallation(db);
    const auto split = splitLink(db, accepted, installation);
    if (!split || split->split) staleClaim();
    auto body = object();
    for (const auto &[key, value] : {std::pair{"id", revision}, {"origin", std::string_view(installation.writerOrigin)},
             {"from", std::string_view(split->left)}, {"to", std::string_view(split->right)},
             {"relation", std::string_view("same-as")}, {"rule", splitRule}, {"state", std::string_view("retracted")}})
        setMember(body, key, stringValue(value));
    setMember(body, "at", Value{static_cast<std::uint64_t>(std::max<std::int64_t>(0,
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count()))});
    Value::Array supersedes;
    supersedes.push_back(stringValue(accepted));
    setMember(body, "supersedes", Value{std::move(supersedes)});
    const auto encoded = encodeRecord(body);
    const CatalogueRecord record{RecordKind::Link, encoded};
    return acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, std::span(&record, 1)}, cancelled);
}

std::vector<RatingReviewRow> readRatingDifferences(const Database &db, std::string_view recording,
    std::optional<std::string_view> split)
{
    CoreView view(db, {});
    if (split) {
        if (!localRatingInstallation(db)) return {};
        checkIdentity(*split, "link");
        const auto binding = splitLink(db, *split, readInstallation(db));
        if (!binding || !binding->split || (recording != binding->left && recording != binding->right))
            staleClaim();
        std::vector<RatingReviewRow> result;
        if (view.sourceGroup(binding->left).canonical == view.sourceGroup(binding->right).canonical) return result;
        for (const auto &side : {binding->left, binding->right}) {
            Bytes heads;
            const auto act = currentRating(db, view, side, heads, true);
            if (!act) continue;
            if (act->files.size() > CatalogueBatch::maxRecords)
                fail(CoreErrorCode::ResourceRefused, "Too many files in the split rating review");
            const auto links = groupLinkBasis(db, act->recordings, view.budget);
            for (const auto &source : act->files) {
                view.budget.step();
                const auto file = *identityRow(db, source.id);
                const FileContext capture(db, file);
                if (!capture.captured() || !std::ranges::binary_search(view.sourceGroup(side).members, capture.recording()))
                    continue;
                if (auto row = correctionRow(db, view, *split, source, capture.recording(), *act, heads, links))
                    result.push_back(std::move(row->row));
            }
        }
        return result;
    }
    Bytes heads;
    const auto act = currentRating(db, view, recording, heads);
    if (!act) return {};
    if (act->files.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "Too many files in the recording rating review");
    const auto listeners = readCanonical(db, AliasRelation::SameListener, act->installation.listener, GraphTrust{}, view.budget);
    const auto links = groupLinkBasis(db, act->recordings, view.budget);
    std::vector<RatingReviewRow> result;
    for (const auto &source : act->files) {
        view.budget.step();
        if (auto row = fileDifference(db, view, recording, *act, listeners, source, heads, links))
            result.push_back(std::move(*row));
    }
    return result;
}

RatingTargetDecision resolveRatingDifference(const Database &db, const ResolveRatingDifference &resolution,
    std::string_view edit)
{
    const auto &selected = resolution.selection;
    CoreView view(db, {});
    Bytes heads;
    auto act = currentRating(db, view, selected.recording, heads, selected.split.has_value());
    if (!act) staleClaim();
    const auto source = std::ranges::find(act->files, selected.file, &RecordingSource::id);
    if (source == act->files.end()) staleClaim();
    const auto links = groupLinkBasis(db, act->recordings, view.budget);
    if (selected.split) {
        const auto correction = correctionRow(db, view, *selected.split, *source, selected.recording, *act, heads, links);
        if (!correction || correction->row.difference->basis != selected.basis || (resolution.apply && !correction->row.version))
            staleClaim();
        const auto file = *identityRow(db, selected.file);
        act->score = correction->score;
        return keepDifference(db, edit, selected.recording, *act, FileContext(db, file), file, selected.file,
            correction->binding, heads, correction->group, resolution.apply);
    }
    const auto listeners = readCanonical(db, AliasRelation::SameListener, act->installation.listener, GraphTrust{}, view.budget);
    const auto current = fileDifference(db, view, selected.recording, *act, listeners, *source, heads, links);
    if (!current || current->difference->basis != selected.basis || (resolution.apply && !current->version))
        staleClaim();
    const auto file = *identityRow(db, selected.file);
    return keepDifference(db, edit, selected.recording, *act, FileContext(db, file), file, selected.file,
        bindingBasis(source->bindings), heads, freshGroupBasis(groupBasis(listeners, act->recordings), links), resolution.apply);
}

void changeRatingIntent(const Database &db, const ChangeRatingIntent &change, std::string_view attempt)
{
    Query row(db, R"(SELECT i.disposition,i.attempt,a.generation,a.installation,i.edit,i.file_rid,i.binding,i.native,i.evidence
        FROM ops_rating_intent i
        JOIN ops_rating_act a ON a.edit=i.edit WHERE i.intent=?1)", change.intent);
    if (!row.next()) fail(CoreErrorCode::Unheld, "Unknown rating intent");
    const auto prior = row.null(1) ? std::nullopt : std::optional(row.text(1));
    if (prior != change.previousAttempt || row.text(2) != readInstallation(db).localGeneration || row.text(3) != databasePath(db)
        || !checkBindingInstallation(db))
        staleClaim();
    using Action = ChangeRatingIntent::Action;
    const auto previous = static_cast<State>(row.integer(0));
    if (previous == State::Matching || previous == State::Published || previous == State::ExternalConflict
        || previous == State::Superseded || (change.action == Action::Claim && previous != State::Pending))
        staleClaim();
    if (change.action == Action::Cancel) {
        write(db, "UPDATE ops_rating_intent SET disposition=?2,attempt=NULL,claimed_frontier=NULL WHERE intent=?1",
            change.intent, static_cast<RowId>(State::Cancelled));
        return;
    }
    if (Query(db, "SELECT 1 FROM ops_rating_publication WHERE intent=?1", change.intent).next())
        staleClaim();
    if (change.action == Action::Apply) {
        CoreView view(db, {});
        const auto act = activeAct(db, view, row.text(4));
        const auto file = row.integer(5);
        const auto id = publicId(db, file);
        const auto source = std::ranges::lower_bound(act.files, id, {}, &RecordingSource::id);
        const FileContext capture(db, file);
        if (source == act.files.end() || source->id != id || change.observedVersion != capture.version()
            || targetState(db, view, file, *source, act.recordings, capture, true) != State::Pending)
            staleClaim();
        const auto basis = bindingBasis(source->bindings);
        const auto witness = capture.witness();
        const bool same = change.observedBasis.empty()
            ? std::ranges::equal(row.bytes(6), basis) && ratingWitnessBytesMatchPersisted(row.bytes(7), witness)
                && row.text(8) == capture.evidence()
            : change.observedBasis == fileDecisionBasis(capture, basis);
        if (!same || !scanWitnessMatchesPersisted(capture.native(), scanPathWitness(capture.path()))) staleClaim();
        write(db, R"(UPDATE ops_rating_intent SET disposition=0,version=?2,evidence=?3,binding=?4,
            native=?5,attempt=NULL,claimed_frontier=NULL WHERE intent=?1)", change.intent, capture.version(),
            capture.evidence(), ByteView(basis), ByteView(witness));
        return;
    }
    const auto cut = activeIntent(db, change.intent);
    write(db, "UPDATE ops_rating_intent SET attempt=?2,claimed_frontier=?3 WHERE intent=?1",
        change.intent, attempt, static_cast<RowId>(cut.frontier));
}

RatingMirrorClaim readRatingClaim(const Database &db, RowId intent, std::string_view attempt)
{
    Query row(db, "SELECT claimed_frontier FROM ops_rating_intent WHERE intent=?1 AND attempt=?2", intent, attempt);
    if (!row.next() || row.null(0)) staleClaim();
    const auto cut = activeIntent(db, intent);
    return {intent, std::string(attempt), cut.generation, cut.file, cut.path, cut.evidence, cut.version,
        static_cast<std::uint64_t>(row.integer(0)), cut.witness, cut.score, cut.content, cut.correction};
}

}
