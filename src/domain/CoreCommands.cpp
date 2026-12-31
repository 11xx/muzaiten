#include "domain/DomainCommands.h"

#include "app/StorePathChecks.h"
#include "core/GenreTags.h"
#include "core/ScanReadWitness.h"
#include "domain/CatalogueObservationInterface.h"
#include "domain/CoreViewsInternal.h"
#include "domain/CorePlaylists.h"
#include "domain/FileCapturesSql.h"
#include "domain/binding/BindingWriter.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalBindingRestore.h"
#include "domain/binding/LocalFileBinding.h"
#include "domain/FilePlacementsSql.h"
#include "domain/PairProtocol.h"
#include "domain/PublicListingIdentity.h"
#include "domain/RatingIntentsSql.h"
#include "domain/SourceIndexWriter.h"
#include "features/ArtworkPdq.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"
#include "scanner/FileTagObservation.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <linux/openat2.h>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>

namespace muzaiten::domain {
namespace {
std::mutex g_legacyIdentityCommitHookMutex;
LegacyIdentityCommitHook g_legacyIdentityCommitHook;
std::atomic_bool g_hasLegacyIdentityCommitHook{false};
std::mutex g_adHocFileCommitHookMutex;
AdHocFileCommitHook g_adHocFileCommitHook;
std::atomic_bool g_hasAdHocFileCommitHook{false};

void invokeLegacyIdentityCommitHook(LegacyIdentityCommitStage stage)
{
    if (!g_hasLegacyIdentityCommitHook.load(std::memory_order_acquire)) return;
    LegacyIdentityCommitHook hook;
    {
        std::lock_guard<std::mutex> guard(g_legacyIdentityCommitHookMutex);
        hook = g_legacyIdentityCommitHook;
    }
    if (hook) hook(stage);
}

void invokeAdHocFileCommitHook()
{
    if (!g_hasAdHocFileCommitHook.load(std::memory_order_acquire)) return;
    AdHocFileCommitHook hook;
    {
        std::lock_guard<std::mutex> guard(g_adHocFileCommitHookMutex);
        hook = g_adHocFileCommitHook;
    }
    if (hook) hook();
}
}

LegacyIdentityCommitHook setLegacyIdentityCommitHookForTesting(LegacyIdentityCommitHook hook)
{
    std::lock_guard<std::mutex> guard(g_legacyIdentityCommitHookMutex);
    auto previous = std::exchange(g_legacyIdentityCommitHook, std::move(hook));
    g_hasLegacyIdentityCommitHook.store(static_cast<bool>(g_legacyIdentityCommitHook), std::memory_order_release);
    return previous;
}

AdHocFileCommitHook setAdHocFileCommitHookForTesting(AdHocFileCommitHook hook)
{
    std::lock_guard<std::mutex> guard(g_adHocFileCommitHookMutex);
    auto previous = std::exchange(g_adHocFileCommitHook, std::move(hook));
    g_hasAdHocFileCommitHook.store(static_cast<bool>(g_adHocFileCommitHook), std::memory_order_release);
    return previous;
}

std::string_view radioAnnotationKind(RadioAnnotation key)
{
    switch (key) {
    case RadioAnnotation::NeverRadio: return "org.muzaiten.never-radio/1";
    case RadioAnnotation::NoLearn: return "org.muzaiten.no-learn/1";
    case RadioAnnotation::ContentPin: return "org.muzaiten.content-pin/1";
    }
    return {};
}
}

namespace muzaiten::domain::detail {
namespace {

using namespace musicdata;
using enum RecordKind;

void checkCancelled(const std::function<bool()> &cancelled)
{
    if (cancelled && cancelled()) fail(CoreErrorCode::Cancelled, "Core command cancelled");
}

Value idArray(const auto &ids)
{
    Value::Array array;
    array.reserve(ids.size());
    for (const auto &id : ids) array.push_back(stringValue(id));
    return Value{std::move(array)};
}

Value signedInteger(std::int64_t n)
{
    return n >= 0 ? Value{static_cast<std::uint64_t>(n)} : Value{Negative{static_cast<std::uint64_t>(-(n + 1))}};
}

void requireReachable(bool reachable)
{
    if (!reachable) fail(CoreErrorCode::Rejected, "WRITE-EDIT-REUSED");
}

void checkAnnotationSubject(const Database &db, std::string_view subject)
{
    checkCoreViewSubject(subject);
    Query row(db, "SELECT 1 FROM identity i JOIN ext e USING(rid) WHERE i.public_id=?1", subject);
    if (row.next()) fail(CoreErrorCode::Rejected, "ID-KIND");
}

Value annotationAct(const EditAnnotation &command, std::string_view origin)
{
    auto act = object();
    setMember(act, "origin", stringValue(origin));
    setMember(act, "at", signedInteger(command.at));
    const auto *rating = std::get_if<RatingEdit>(&command.value);
    setMember(act, "kind", stringValue(rating ? "rating/1" : "preference/1"));
    bool set = false;
    if (rating) {
        if (rating->score) {
            set = true;
            setMember(act, "value", Value{std::uint64_t(*rating->score)});
        }
    } else if (const auto preference = std::get<PreferenceEdit>(command.value).preference) {
        if (*preference != Preference::Like && *preference != Preference::Dislike)
            fail(CoreErrorCode::Rejected, "Invalid preference");
        set = true;
        setMember(act, "value", stringValue(*preference == Preference::Like ? "like" : "dislike"));
    }
    setMember(act, "state", stringValue(set ? "set" : "cleared"));
    return act;
}

struct EditGroup {
    AliasGroup listeners, subjects;

    bool reaches(std::string_view listener, std::string_view subject) const
    {
        return std::ranges::binary_search(listeners.members, listener)
            && std::ranges::binary_search(subjects.members, subject);
    }
};

EditGroup editGroup(const Database &db, const EditAnnotation &edit, GraphBudget &budget)
{
    checkAnnotationSubject(db, edit.subject);
    return {readCanonical(db, AliasRelation::SameListener, edit.listener, GraphTrust{}, budget),
        readCanonical(db, AliasRelation::SameAs, edit.subject, GraphTrust{}, budget)};
}

using EditHeads = std::map<AnnotationKey, std::vector<std::string>>;

EditHeads originalHeads(const Database &db, const EditGroup &group, std::string_view kind, GraphBudget &budget)
{
    EditHeads result;
    for (const auto &subject : group.subjects.members) {
        budget.step();
        Query keys(db, R"(SELECT k.k,i.public_id FROM identity s CROSS JOIN annotation_key k
            JOIN identity i ON i.rid=k.listener_rid WHERE s.public_id=?1 AND k.subject_rid=s.rid AND k.kind=?2)",
            subject, kind);
        while (keys.next()) {
            budget.step();
            const auto listener = keys.text(1);
            if (!group.reaches(listener, subject)) continue;
            auto heads = storedHeads(db, {Annotation, keys.integer(0)}, budget);
            if (heads.empty()) continue;
            auto &ids = result[{std::string(listener), subject, std::string(kind)}];
            for (auto &head : heads) ids.push_back(std::move(head.id));
            std::ranges::sort(ids);
        }
    }
    return result;
}

void citeGroup(const Database &db, const AliasGroup &group, std::string_view relation,
    std::set<std::string> &cites, GraphBudget &budget)
{
    if (group.members.size() < 2) return;
    for (const auto &id : group.members) {
        budget.step();
        Query keys(db, R"(SELECT k.k,t.public_id FROM identity i CROSS JOIN link_key k
            JOIN identity t ON t.rid=k.to_rid
            WHERE i.public_id=?1 AND k.from_rid=i.rid AND k.relation=?2 AND k.state=3)",
            id, relation);
        while (keys.next()) {
            budget.step();
            if (!std::ranges::binary_search(group.members, keys.text(1))) continue;
            for (auto &head : storedHeads(db, {Link, keys.integer(0)}, budget))
                cites.insert(std::move(head.id));
        }
    }
}

CoreCommandOutcome mintEdit(const Database &db, std::string_view id, const EditAnnotation &edit,
    Value act, const EditGroup &group, const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    GraphBudget budget(cancelled);
    const auto kind = textMember(act, "kind");
    auto keys = originalHeads(db, group, kind, budget);
    if (edit.expectedHeads) {
        std::vector<std::string> current;
        for (const auto &[_, parents] : keys)
            current.insert(current.end(), parents.begin(), parents.end());
        std::ranges::sort(current);
        auto expected = *edit.expectedHeads;
        std::ranges::sort(expected);
        if (current != expected)
            fail(CoreErrorCode::StaleRevision, "Personal annotations changed before the edit");
    }
    if (keys.empty()) {
        Query held(db, R"(SELECT 1 FROM identity i JOIN entity e USING(rid) WHERE i.public_id=?1
            UNION ALL SELECT 1 FROM identity i JOIN track t ON t.track_rid=i.rid WHERE i.public_id=?1)", edit.subject);
        const auto &acting = held.next() ? edit.subject : group.subjects.canonical;
        keys.try_emplace({edit.listener, acting, std::string(kind)});
    }
    if (keys.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "Annotation fanout exceeds the record limit");
    std::set<std::string> cites;
    citeGroup(db, group.subjects, "same-as", cites, budget);
    citeGroup(db, group.listeners, "same-listener", cites, budget);

    std::vector<std::string> ids;
    ids.reserve(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        budget.step();
        auto revision = TypeId::mint("annotation").format();
        if (identityRow(db, revision)) fail(CoreErrorCode::Rejected, "WRITE-ID-COLLISION");
        ids.push_back(std::move(revision));
    }
    std::ranges::sort(ids);
    if (std::ranges::adjacent_find(ids) != ids.end()) fail(CoreErrorCode::Rejected, "WRITE-ID-COLLISION");

    if (const auto category = registeredValueClass(Annotation, kind, ValueProfile::Muzaiten); !category.empty())
        setMember(act, "class", stringValue(category));
    setMember(act, "edit", stringValue(id));

    const auto mintTemplate = encodeRecord(act);
    std::size_t i = 0;
    std::vector<Bytes> bodies;
    std::vector<CatalogueRecord> records;
    bodies.reserve(keys.size());
    records.reserve(keys.size());
    for (const auto &[key, parents] : keys) {
        budget.step();
        checkAnnotationSubject(db, key.subject);
        auto body = decodeRecord(mintTemplate);
        setMember(body, "id", stringValue(ids[i]));
        setMember(body, "listener", stringValue(key.listener));
        setMember(body, "subject", stringValue(key.subject));
        setMember(body, "supersedes", idArray(parents));
        if (i != 0) setMember(body, "cites", idArray(std::span(ids).first(1)));
        else if (!cites.empty()) setMember(body, "cites", idArray(cites));
        bodies.push_back(encodeRecord(body));
        budget.bytes(bodies.back().size());
        records.push_back({Annotation, bodies.back()});
        ++i;
    }
    commit = acceptCatalogue(db, {{Carrier::Mhm, {}, {}, {}}, records}, cancelled);
    return {commit.frontier, commit.changed, false, std::move(ids)};
}

CoreCommandOutcome rateReleases(const Database &db, const RateReleases &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    if (command.listener != readInstallation(db).listener)
        fail(CoreErrorCode::Rejected, "Invalid album rating listener");
    GraphBudget budget(cancelled);
    EditHeads keys;
    for (const auto &release : command.releases) {
        checkCancelled(cancelled);
        checkIdentity(release, "release");
        if (!identityRow(db, release)) fail(CoreErrorCode::Unheld, "Rated release is not held");
        const auto group = editGroup(db, {command.listener, release, command.at, command.rating}, budget);
        auto held = originalHeads(db, group, "rating/1", budget);
        if (held.empty()) held.try_emplace({command.listener, release, "rating/1"});
        keys.merge(held);
    }
    if (keys.size() > CatalogueBatch::maxRecords)
        fail(CoreErrorCode::ResourceRefused, "Album rating exceeds the record limit");

    auto act = annotationAct({command.listener, {}, command.at, command.rating}, readInstallation(db).writerOrigin);
    if (const auto category = registeredValueClass(Annotation, "rating/1", ValueProfile::Muzaiten); !category.empty())
        setMember(act, "class", stringValue(category));
    const auto shared = encodeRecord(act);
    std::vector<std::string> ids;
    std::vector<Bytes> bodies;
    std::vector<CatalogueRecord> records;
    bodies.reserve(keys.size());
    for (const auto &[key, parents] : keys) {
        auto body = decodeRecord(shared);
        ids.push_back(TypeId::mint("annotation").format());
        setMember(body, "id", stringValue(ids.back()));
        setMember(body, "listener", stringValue(key.listener));
        setMember(body, "subject", stringValue(key.subject));
        setMember(body, "supersedes", idArray(parents));
        bodies.push_back(encodeRecord(body));
        records.push_back({Annotation, bodies.back()});
    }
    commit = acceptCatalogue(db, {{Carrier::Mhm, {}, {}, {}}, records}, cancelled);
    return {commit.frontier, commit.changed, false, std::move(ids)};
}

// The release that a file states for its album, from its current capture.
std::string capturedRelease(const Database &db, RowId file)
{
    Query capture(db, "SELECT subject_evidence FROM ops_file_capture WHERE file_rid=?1", file);
    if (!capture.next()) return {};
    const auto references = decodeRecord(capture.bytes(0));
    if (const auto *map = get<Value::Map>(&references)) {
        for (const auto &[subject, evidence] : *map) {
            if (prefix(asText(subject)) == "release") return std::string(asText(subject));
        }
    }
    return {};
}

// A moved song is a new file with a release of its own. The album rating that
// its former file held goes with it, unless the new release has one already.
void carryAlbumRatings(const Database &db, std::string_view command, const std::function<bool()> &cancelled,
    CatalogueCommit &commit, CoreCommandOutcome &outcome)
{
    const auto listener = readInstallation(db).listener;
    std::map<std::pair<std::uint64_t, std::optional<unsigned>>, std::set<std::string>> carried;
    {
        CoreView view(db, {.cancelled = cancelled});
        Query moves(db, "SELECT file_rid,former_rid FROM ops_binding_source WHERE command=?1 AND rule=?2",
            command, binding::localMoveRule);
        while (moves.next()) {
            const auto former = capturedRelease(db, moves.integer(1)), release = capturedRelease(db, moves.integer(0));
            if (former.empty() || release.empty() || former == release) continue;
            const auto rating = view.activeRating(listener, former, {});
            if ((rating.state != PersonalState::Set && rating.state != PersonalState::Cleared)
                || view.activeRating(listener, release, {}).state != PersonalState::Unobserved)
                continue;
            carried[{rating.at, rating.score}].insert(release);
        }
    }
    for (const auto &[act, releases] : carried) {
        CatalogueCommit ratings;
        rateReleases(db, {listener, {releases.begin(), releases.end()}, static_cast<std::int64_t>(act.first), {act.second}},
            cancelled, ratings);
        commit.frontier = ratings.frontier;
        commit.changed |= ratings.changed;
        std::ranges::move(ratings.invalidation.annotations, std::back_inserter(commit.invalidation.annotations));
        std::ranges::move(ratings.invalidation.holdings, std::back_inserter(commit.invalidation.holdings));
        outcome.acceptedFrontier = commit.frontier;
        outcome.changed = true;
    }
}

CatalogueCommit writeRadioAnnotations(const Database &db, const EditRadioAnnotations &edit,
    const std::function<bool()> &cancelled)
{
    const auto installation = readInstallation(db);
    const auto kind = radioAnnotationKind(edit.key);
    std::set<std::string_view> subjects;
    std::vector<Bytes> bodies;
    std::vector<CatalogueRecord> records;
    bodies.reserve(edit.values.size());
    records.reserve(edit.values.size());
    for (const auto &[subject, enabled] : edit.values) {
        checkCancelled(cancelled);
        checkIdentity(subject, edit.key == RadioAnnotation::ContentPin ? "file" : "recording");
        if (!subjects.insert(subject).second || !identityRow(db, subject))
            fail(CoreErrorCode::Rejected, "Invalid radio annotation subject");

        std::vector<std::string> parents;
        GraphBudget budget(cancelled);
        Query key(db, R"(SELECT k.k FROM annotation_key k
            JOIN identity l ON l.rid=k.listener_rid JOIN identity s ON s.rid=k.subject_rid
            WHERE l.public_id=?1 AND s.public_id=?2 AND k.kind=?3)", installation.listener, subject, kind);
        if (key.next())
            for (auto &head : storedHeads(db, {Annotation, key.integer(0)}, budget))
                parents.push_back(std::move(head.id));

        auto body = object();
        setMember(body, "id", stringValue(TypeId::mint("annotation").format()));
        setMember(body, "listener", stringValue(installation.listener));
        setMember(body, "subject", stringValue(subject));
        setMember(body, "origin", stringValue(installation.writerOrigin));
        setMember(body, "at", signedInteger(edit.at));
        setMember(body, "kind", stringValue(kind));
        setMember(body, "class", stringValue("personal"));
        setMember(body, "state", stringValue("set"));
        setMember(body, "value", Value{enabled});
        setMember(body, "supersedes", idArray(parents));
        bodies.push_back(encodeRecord(body));
        records.push_back({Annotation, bodies.back()});
    }
    return acceptCatalogue(db, {{Carrier::Mhm, {}, {}, {}}, records}, cancelled);
}

CoreCommandOutcome readHeldEdit(const Database &db, RowId editId, const EditGroup &group,
    const Value &act, const std::function<bool()> &cancelled)
{
    GraphBudget budget(cancelled);
    Query prior(db, R"(SELECT r.body,l.public_id,s.public_id,i.public_id FROM annotation a
        JOIN record r ON r.rid=a.rid JOIN identity i ON i.rid=a.rid JOIN annotation_key k ON k.k=a.k
        JOIN identity l ON l.rid=k.listener_rid JOIN identity s ON s.rid=k.subject_rid
        WHERE a.edit_rid=?1 ORDER BY l.public_id,s.public_id,k.kind)", editId);
    bool reached = false;
    std::set<std::pair<std::string, std::string>> keys;
    CoreCommandOutcome result{std::nullopt, false, true, {}};
    while (prior.next()) {
        budget.step();
        const auto raw = prior.bytes(0);
        budget.bytes(raw.size());
        const auto body = decodeRecord(raw, CatalogueBatch::maxBytes);
        for (const auto field : {"origin", "at", "kind", "state", "value"}) {
            const auto *original = member(body, field);
            const auto *requested = member(act, field);
            requireReachable(original ? requested && encodeRecord(*original) == encodeRecord(*requested) : !requested);
        }
        requireReachable(keys.emplace(prior.text(1), prior.text(2)).second);
        checkAnnotationSubject(db, prior.text(2));
        reached |= group.reaches(prior.text(1), prior.text(2));
        result.revisions.emplace_back(prior.text(3));
    }
    if (!result.revisions.empty()) requireReachable(reached);
    return result;
}

// The receipt table groups hashed command bodies under the catalogue kind.
enum class HashedAct : std::uint8_t { Observation = 1, FileScan = 2, FilePlacements = 3, RereadPlacements = 4,
    FileCapture = 5, DeferCapture = 6, FinishScan = 7, FileBindings = 8, FileContent = 9, CompleteBindingWalk = 10, BindingRestore = 11,
    LocalRating = 12, RatingIntent = 13, RatingDifference = 14, RatingSplit = 15, Playlist = 16, Queue = 17, RadioAnnotation = 18, ProposeListingLink = 19,
    FileRootCapture = 20, RootFilePlacements = 21, RootRereadPlacements = 22, ReconcileLegacyIdentities = 23, AdHocFile = 24,
    FileChromaprint = 25, AudioMatch = 26, ResolveAudioMatch = 27, AuthorityResolution = 28, AcoustIdCandidates = 29,
    ArtworkObservation = 30, ListingChromaprint = 31, ObservationAnnotation = 32, ClearPendingCaptures = 33,
    ArtworkObservations = 34, ConvertExtensionObservations = 35, CarryLegacyFiles = 36,
    AlbumRating = 37 };

std::int64_t nowEpochMilliseconds()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

class CommandFingerprint {
public:
    void add(std::uint64_t n)
    {
        if constexpr (std::endian::native == std::endian::little) {
            n = std::byteswap(n);
        }
        std::uint8_t bytes[sizeof n];
        std::memcpy(bytes, &n, sizeof bytes);
        hash.update(std::span<const std::uint8_t>(bytes, sizeof bytes));
    }

    void add(std::string_view text)
    {
        add(static_cast<std::uint64_t>(text.size()));
        hash.update(text);
    }

    void add(std::span<const std::uint8_t> bytes)
    {
        add(static_cast<std::uint64_t>(bytes.size()));
        hash.update(bytes);
    }

    Bytes result(std::optional<HashedAct> act = {}) const
    {
        auto copy = hash;
        const auto digest = copy.finalizeBytes();
        Bytes body;
        body.reserve(digest.size() + act.has_value());
        if (act) body.push_back(static_cast<std::uint8_t>(*act));
        body.insert(body.end(), digest.begin(), digest.end());
        return body;
    }

private:
    native::Sha256Hasher hash;
};

Bytes fingerprint(const AdmitCatalogue &batch, const std::function<bool()> &cancelled)
{
    CommandFingerprint body;
    switch (batch.carrier) {
    case Carrier::Mzt: body.add("mzt"); break;
    case Carrier::Mhm: body.add("mhm"); break;
    case Carrier::Mlb: body.add("mlb"); break;
    default: fail(CoreErrorCode::Rejected, "Unknown catalogue source carrier");
    }
    switch (batch.profile) {
    case ValueProfile::Core: body.add("core"); break;
    case ValueProfile::Muzaiten: body.add("muzaiten"); break;
    default: fail(CoreErrorCode::Rejected, "Unknown catalogue value profile");
    }
    for (const auto *part : {&batch.origin, &batch.exportGeneration, &batch.playlist})
        body.add(std::string_view(*part));
    body.add(batch.records.size());
    for (const auto &record : batch.records) {
        checkCancelled(cancelled);
        if (static_cast<unsigned>(record.kind) >= static_cast<unsigned>(RecordKind::Count))
            fail(CoreErrorCode::Rejected, "Unknown catalogue record kind");
        body.add(recordName(record.kind));
        body.add(std::span<const std::uint8_t>(record.body));
    }
    return body.result();
}

Bytes fingerprint(const PreparedCatalogueObservation &observation)
{
    const auto act = observation.domainEncodeAct();
    CommandFingerprint hash;
    hash.add(std::span<const std::uint8_t>(act));
    return hash.result(HashedAct::Observation);
}

std::string mintUnused(const Database &db, std::string_view kind)
{
    for (;;) {
        auto id = TypeId::mint(kind).format();
        if (!identityRow(db, id)) return id;
    }
}

struct ObservationCoordinate {
    explicit ObservationCoordinate(const ObservationIdentity &key)
        : raw(key),
          scope(static_cast<RowId>(key.scope)),
          extension(key.extension), account(key.account),
          service(key.service), item(key.item), opaqueKey(key.key),
          recordKind(recordName(key.recordKind))
    {}

    std::optional<std::string> find(const Database &db) const
    {
        Query row(db, R"(SELECT public_id FROM ops_observation_identity
            WHERE scope=?1 AND extension=?2 AND account=?3 AND service=?4 AND item=?5 AND opaque_key=?6
                AND record_kind=?7)", scope, extension, account, service, item, opaqueKey, recordKind);
        if (row.next()) return std::string(row.text(0));
        if (raw.scope == ObservationScope::Account) {
            return lookupActiveV29Observation(
                db, raw, "admit", true, extension, account, service, item, opaqueKey, recordKind);
        }
        return std::nullopt;
    }

    void insert(const Database &db, std::string_view id) const
    {
        write(db, R"(INSERT INTO ops_observation_identity(
                scope,extension,account,service,item,opaque_key,record_kind,public_id)
            VALUES(?1,?2,?3,?4,?5,?6,?7,?8))",
            scope, extension, account, service, item, opaqueKey, recordKind, id);
    }

    ObservationIdentity raw;
    RowId scope;
    std::string extension, account, service, item, opaqueKey;
    std::string_view recordKind;
};

std::set<std::string> acceptedListingOfRecordings(const Database &db, std::string_view listingId, GraphBudget &budget)
{
    std::set<std::string> targets;
    const auto listingRid = identityRow(db, listingId);
    if (!listingRid) return targets;
    const GraphTrust trust{};
    Query rows(db, R"(SELECT i.public_id, k.to_rid FROM link_key k JOIN identity i ON i.rid=k.to_rid
        WHERE k.from_rid=?1 AND k.relation='listing-of' AND k.state=3 AND k.to_rid IS NOT NULL
        ORDER BY i.public_id)", *listingRid);
    while (rows.next()) {
        budget.step();
        const std::string target(rows.text(0));
        const auto kind = prefix(target);
        if (kind == "recording") {
            const auto group = readCanonical(db, AliasRelation::SameAs, target, trust, budget);
            targets.insert(group.canonical);
        } else if (kind == "track") {
            Query plays(db, R"(SELECT r.public_id FROM link_key k JOIN identity r ON r.rid=k.to_rid
                WHERE k.from_rid=?1 AND k.relation='plays-recording' AND k.state=3 AND k.to_rid IS NOT NULL)",
                rows.integer(1));
            while (plays.next()) {
                budget.step();
                const auto group = readCanonical(db, AliasRelation::SameAs, plays.text(0), trust, budget);
                targets.insert(group.canonical);
            }
        }
    }
    return targets;
}

CoreCommandOutcome admitObservation(const Database &db, const PreparedCatalogueObservation &observation,
    const std::function<bool()> &cancelled, CatalogueCommit &commit, bool &listingOnly)
{
    ObservationAssignments assignments;
    std::vector<std::pair<ObservationCoordinate, std::string>> fresh;
    std::set<std::string> mintedInBatch;
    const auto mintDistinct = [&](std::string_view kind) {
        for (;;) {
            auto id = mintUnused(db, kind);
            if (mintedInBatch.insert(id).second) return id;
        }
    };

    GraphBudget budget(cancelled);
    const auto keys = observation.domainRequiredIdentities();
    if (keys.empty()) fail(CoreErrorCode::Rejected, "Invalid prepared catalogue observation");
    const auto subjectKey = observation.domainSubjectIdentity();
    const auto listingKey = observation.domainListingIdentity();

    std::optional<std::string> legacySubjectId;
    std::optional<std::string> legacyListingId;
    bool reuseExistingListing = false;
    bool omitListing = false;
    bool skipListingOf = false;
    std::optional<std::string> reusedListingId;
    std::optional<std::string> existingSubjectId;
    if (observation.domainEmitsListingOf() && listingKey && subjectKey.recordKind == RecordKind::Recording) {
        checkCancelled(cancelled);
        if (!listingKey->valid() || !subjectKey.valid())
            fail(CoreErrorCode::Rejected, "Invalid observation coordinate");
        ObservationCoordinate listingCoordinate(*listingKey);
        if (auto existingListing = listingCoordinate.find(db)) {
            const auto heldTargets = acceptedListingOfRecordings(db, *existingListing, budget);
            if (heldTargets.size() > 1) {
                // Held listing already maps to distinct non-equivalent recordings;
                // refuse only the conflicting listing pair and still admit subject metadata.
                omitListing = true;
                skipListingOf = true;
            } else if (heldTargets.size() == 1) {
                const std::string &heldCanon = *heldTargets.begin();
                ObservationCoordinate subjectCoordinate(subjectKey);
                if (const auto existingSubject = subjectCoordinate.find(db)) {
                    const auto subjCanon = readCanonical(db, AliasRelation::SameAs, *existingSubject, GraphTrust{}, budget);
                    if (subjCanon.canonical != heldCanon) {
                        // Established subject and held listing belong to distinct recordings;
                        // refuse only the conflicting listing pair without rewriting held IDs
                        // or adding a second accepted listing-of edge.
                        omitListing = true;
                        skipListingOf = true;
                    } else {
                        reusedListingId = *existingListing;
                        existingSubjectId = *existingSubject;
                        assignments[*listingKey] = std::move(*existingListing);
                        assignments[subjectKey] = *existingSubject;
                        skipListingOf = true;
                    }
                } else {
                    reusedListingId = *existingListing;
                    existingSubjectId = heldCanon;
                    if (subjectKey.scope == ObservationScope::Public)
                        fresh.emplace_back(std::move(subjectCoordinate), heldCanon);
                    assignments[*listingKey] = std::move(*existingListing);
                    assignments[subjectKey] = heldCanon;
                    skipListingOf = true;
                }
            }
        } else if (observation.domainEffectiveScope() == ObservationScope::Public
                   && listingKey->scope == ObservationScope::Public) {
            const auto foundPair = findUniquePublicListingPair(
                db, listingCoordinate.service, listingCoordinate.opaqueKey, budget);
            if (foundPair.status == PublicPairLookupStatus::Ambiguous) {
                // Ambiguous or conflicting held public listing pair on this delivering coordinate;
                // refuse only the conflicting listing pair without adopting one half or minting a duplicate.
                omitListing = true;
                skipListingOf = true;
            } else if (foundPair.status == PublicPairLookupStatus::Unique && foundPair.pair) {
                const auto &pair = *foundPair.pair;
                ObservationCoordinate subjectCoordinate(subjectKey);
                if (const auto existingSubject = subjectCoordinate.find(db)) {
                    const auto subjCanon = readCanonical(db, AliasRelation::SameAs, *existingSubject, GraphTrust{}, budget);
                    if (subjCanon.canonical != pair.canonicalRecording) {
                        omitListing = true;
                        skipListingOf = true;
                    } else {
                        reusedListingId = pair.listingId;
                        existingSubjectId = *existingSubject;
                        fresh.emplace_back(std::move(listingCoordinate), pair.listingId);
                        assignments[*listingKey] = pair.listingId;
                        assignments[subjectKey] = *existingSubject;
                        skipListingOf = true;
                    }
                } else {
                    reusedListingId = pair.listingId;
                    existingSubjectId = pair.recordingId;
                    fresh.emplace_back(std::move(listingCoordinate), pair.listingId);
                    fresh.emplace_back(std::move(subjectCoordinate), pair.recordingId);
                    assignments[*listingKey] = pair.listingId;
                    assignments[subjectKey] = pair.recordingId;
                    skipListingOf = true;
                }
            }
        }
    }

    if (!assignments.contains(subjectKey)
        && observation.domainAllowsLegacyMediaReuse()
        && observation.domainEffectiveScope() == ObservationScope::Account
        && subjectKey.recordKind == RecordKind::Recording
        && subjectKey.valid()) {
        checkCancelled(cancelled);
        const auto existingSubject = ObservationCoordinate(subjectKey).find(db);
        if (!existingSubject) {
            // A v29 playback pair is keyed by what played: the delivering listing's key
            // when the observation names one, otherwise the subject's own key. Lookup
            // resolves migrated pairs by the same key.
            const std::string &legacyKey = (listingKey && listingKey->valid() && !listingKey->key.empty())
                ? listingKey->key
                : subjectKey.key;
            const auto legacySubCoord = ObservationIdentity::accountCoordinate(
                subjectKey.extension, "media", subjectKey.extension, "recording", legacyKey, RecordKind::Recording);
            if (auto foundRec = ObservationCoordinate(legacySubCoord).find(db)) {
                legacySubjectId = std::move(*foundRec);
                if (!omitListing && listingKey && listingKey->valid()) {
                    const auto existingListing = ObservationCoordinate(*listingKey).find(db);
                    if (!existingListing) {
                        const auto legacyLstCoord = ObservationIdentity::accountCoordinate(
                            subjectKey.extension, "media", subjectKey.extension, "recording", legacyKey, RecordKind::Listing);
                        if (auto foundLst = ObservationCoordinate(legacyLstCoord).find(db)) {
                            legacyListingId = std::move(*foundLst);
                            reuseExistingListing = true;
                        }
                    }
                }
            }
        }
    }

    if (!assignments.contains(subjectKey)
        && !existingSubjectId
        && !legacySubjectId
        && observation.domainEffectiveScope() == ObservationScope::Account
        && subjectKey.valid()) {
        checkCancelled(cancelled);
        if (!ObservationCoordinate(subjectKey).find(db)) {
            const auto publicSubCoord = ObservationIdentity::publicCoordinate(
                subjectKey.service, subjectKey.item, subjectKey.key, subjectKey.recordKind);
            if (publicSubCoord.valid()) {
                if (auto foundPubRec = ObservationCoordinate(publicSubCoord).find(db)) {
                    existingSubjectId = std::move(*foundPubRec);
                    if (!omitListing && listingKey && listingKey->valid()) {
                        const auto publicLstCoord = ObservationIdentity::publicCoordinate(
                            listingKey->service, listingKey->item, listingKey->key, RecordKind::Listing);
                        // Only the delivering service can supply the listing. A
                        // recording can have the same item key on other services.
                        if (publicLstCoord.valid()) {
                            const ObservationCoordinate delivery(publicLstCoord);
                            if (auto listing = delivery.find(db)) {
                                const auto proof = inspectHeldPublicListing(
                                    db, *listing, delivery.service, delivery.opaqueKey, budget);
                                const auto group = readCanonical(db, AliasRelation::SameAs,
                                    *existingSubjectId, GraphTrust{}, budget);
                                if (proof.pair && proof.pair->canonicalRecording == group.canonical) {
                                    reusedListingId = std::move(*listing);
                                    reuseExistingListing = true;
                                } else {
                                    omitListing = true;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Account observations write metadata only onto subjects owned by that account.
    // When the reachable subject is public or owned elsewhere, reuse the held IDs
    // without storing private-metadata/1, local credits, or candidate identifiers.
    if (observation.domainEffectiveScope() == ObservationScope::Account) {
        if (!existingSubjectId) {
            if (!subjectKey.valid()) fail(CoreErrorCode::Rejected, "Invalid observation coordinate");
            ObservationCoordinate subjectCoordinate(subjectKey);
            if (auto found = subjectCoordinate.find(db))
                existingSubjectId = std::move(*found);
        }
        const std::optional<std::string> &targetSubjectId = existingSubjectId ? existingSubjectId : legacySubjectId;
        const std::string checkAccount = existingSubjectId
            ? subjectKey.account
            : std::string("media");
        if (targetSubjectId
            && !accountOwnsSubject(db, subjectKey.extension,
                                   checkAccount, *targetSubjectId, budget)) {
            std::string listingId = reusedListingId.value_or(legacyListingId.value_or(std::string{}));
            if (listingId.empty() && !omitListing && listingKey && listingKey->valid()) {
                if (auto foundListing = ObservationCoordinate(*listingKey).find(db))
                    listingId = std::move(*foundListing);
            }
            commit.frontier = readInstallation(db).frontier;
            commit.changed = false;
            return {commit.frontier, false, false, {},
                ObservationAdmission{*targetSubjectId, std::move(listingId), {}, {}}};
        }
    }

    for (const auto &key : keys) {
        checkCancelled(cancelled);
        if (omitListing && listingKey && key == *listingKey) continue;
        if (assignments.contains(key)) continue;
        if (!key.valid()) fail(CoreErrorCode::Rejected, "Invalid observation coordinate");
        if (legacySubjectId && key == subjectKey) {
            assignments[key] = *legacySubjectId;
            continue;
        }
        if (legacyListingId && listingKey && key == *listingKey) {
            assignments[key] = *legacyListingId;
            continue;
        }
        ObservationCoordinate coordinate(key);
        auto id = coordinate.find(db);
        if (!id && key.scope == ObservationScope::Account) {
            const auto publicCoord = ObservationIdentity::publicCoordinate(
                key.service, key.item, key.key, key.recordKind);
            if (publicCoord.valid()) {
                if (auto pubId = ObservationCoordinate(publicCoord).find(db)) {
                    if (listingKey && key == *listingKey) reuseExistingListing = true;
                    assignments[key] = std::move(*pubId);
                    continue;
                }
            }
        }
        if (!id) {
            id = mintDistinct(coordinate.recordKind);
            fresh.emplace_back(std::move(coordinate), *id);
        }
        assignments[key] = std::move(*id);
    }

    const std::string &subjectId = assignments.at(subjectKey);
    const std::string listingId = (!omitListing && listingKey && assignments.contains(*listingKey))
        ? assignments.at(*listingKey) : std::string{};

    std::unordered_map<std::size_t, std::string> localCreditArtists;
    std::vector<std::tuple<std::string, RowId, std::string, std::string>> freshLocalCredits;
    const auto localSlots = observation.domainLocalCreditSlots();
    for (const auto &slot : localSlots) {
        checkCancelled(cancelled);
        Query existing(db, R"(SELECT artist_id FROM ops_local_credit_artist
            WHERE subject_id=?1 AND slot_index=?2 AND credit_name=?3)",
            subjectId, static_cast<RowId>(slot.slotIndex), slot.name);
        std::string artistId;
        if (existing.next()) {
            artistId = std::string(existing.text(0));
        } else {
            artistId = mintDistinct("artist");
            freshLocalCredits.emplace_back(subjectId, static_cast<RowId>(slot.slotIndex), slot.name, artistId);
        }
        localCreditArtists[slot.slotIndex] = std::move(artistId);
    }

    std::optional<ObservationLinkAssignment> listingOfLink;
    if (!skipListingOf && observation.domainEmitsListingOf() && !listingId.empty()) {
        const LinkKey listKey{listingId, "listing-of", EntityTarget{subjectId}};
        bool linkPresent = false;
        std::vector<std::string> parents;
        if (const auto keyRow = exactLinkKey(db, listKey)) {
            const auto heads = storedHeads(db, {Link, *keyRow}, budget);
            if (heads.size() > 1) {
                linkPresent = true;
            } else {
                for (const auto &head : heads) {
                    if (head.state == "accepted" || head.state == "rejected"
                        || head.state == "retracted" || head.state == "disputed") {
                        linkPresent = true;
                        break;
                    }
                    parents.push_back(head.id);
                }
            }
        }
        if (!linkPresent) {
            std::ranges::sort(parents);
            listingOfLink = ObservationLinkAssignment{
                mintDistinct("link"), std::move(parents)};
        }
    }

    std::vector<ObservationIdentifiedByAssignment> identifiedByLinks;
    if (observation.domainEffectiveScope() == ObservationScope::Public) {
        for (const auto &desired : observation.domainDesiredIdentifiedBy()) {
            checkCancelled(cancelled);
            if (omitListing && listingKey && desired.from == *listingKey) continue;
            const auto fromIt = assignments.find(desired.from);
            if (fromIt == assignments.end()) continue;
            const LinkKey key{fromIt->second, "identified-by", LiteralTarget{desired.key}};
            if (const auto keyRow = exactLinkKey(db, key)) {
                if (!storedHeads(db, {Link, *keyRow}, budget).empty()) continue;
            }
            identifiedByLinks.push_back(ObservationIdentifiedByAssignment{
                fromIt->second, desired.key, mintDistinct("link")});
        }
    }

    const auto evidence = mintDistinct("evidence");
    const auto at = nowEpochMilliseconds();
    const auto installation = readInstallation(db);
    ObservationFact fact{
        evidence, installation.writerOrigin, at,
        localCreditArtists, std::move(listingOfLink), std::move(identifiedByLinks), reuseExistingListing, omitListing};
    const auto batch = observation.domainMaterialize(assignments, fact);
    if (!batch) fail(CoreErrorCode::Rejected, "Invalid prepared catalogue observation");
    // Browse credits can fall back to the held artist name. Reused named
    // artists must already have the exact body supplied by this observation.
    listingOnly = subjectKey.recordKind == RecordKind::Recording && !listingId.empty()
        && observation.domainEmitsListingOf() && !reuseExistingListing
        && std::ranges::all_of(batch->records, [&](const CatalogueItem &item) {
            if (item.kind != RecordKind::Artist)
                return item.kind == RecordKind::Recording || item.kind == RecordKind::Listing
                    || item.kind == RecordKind::Evidence || item.kind == RecordKind::Link;
            checkCancelled(cancelled);
            const auto body = decodeRecord(item.body, CatalogueBatch::maxRecordBytes);
            const auto id = textMember(body, "id");
            if (!member(body, "name") || mintedInBatch.contains(std::string(id))) return true;
            Query held(db, "SELECT r.body FROM identity i JOIN record r USING(rid) WHERE i.public_id=?1", id);
            return held.next() && std::ranges::equal(held.bytes(0), item.body);
        });
    commit = acceptBatch(db, *batch, cancelled);
    for (const auto &[key, id] : fresh) key.insert(db, id);
    commit.changed |= !fresh.empty();
    for (const auto &[subj, slotIdx, name, artistId] : freshLocalCredits) {
        write(db, R"(INSERT INTO ops_local_credit_artist(subject_id,slot_index,credit_name,artist_id)
            VALUES(?1,?2,?3,?4))", subj, slotIdx, name, artistId);
    }

    ObservationAdmission result{subjectId, listingId, evidence, {}};
    for (const auto &key : keys) {
        if (key == subjectKey) continue;
        if (listingKey && key == *listingKey) continue;
        if (const auto it = assignments.find(key); it != assignments.end()) {
            result.artists.push_back(it->second);
        }
    }
    for (const auto &slot : localSlots) {
        if (const auto it = localCreditArtists.find(slot.slotIndex); it != localCreditArtists.end()) {
            result.artists.push_back(it->second);
        }
    }
    return {commit.frontier, commit.changed, false, {}, std::move(result)};
}

void addScan(CommandFingerprint &body, const FileScanToken &scan)
{
    body.add(scan.root);
    body.add(scan.epoch);
    body.add(std::string_view(scan.generation));
}

void addSignature(CommandFingerprint &body, const ScanFileSignature &signature)
{
    body.add(signature.size);
    body.add(signature.mtimeSeconds);
    body.add(signature.mtimeNanoseconds.has_value());
    if (signature.mtimeNanoseconds) body.add(static_cast<std::uint64_t>(*signature.mtimeNanoseconds));
}

void addTarget(CommandFingerprint &body, const FileCaptureTarget &target)
{
    addScan(body, target.scan);
    body.add(std::string_view(target.relativePath));
    body.add(std::string_view(target.handle.file));
    body.add(target.handle.version);
    addSignature(body, target.signature);
}

Bytes fingerprint(const CompleteFileCapture &command)
{
    CommandFingerprint body;
    addTarget(body, command.target);
    addSignature(body, command.witness.signature);
    body.add(command.witness.device);
    body.add(command.witness.inode);
    body.add(command.witness.ctimeSeconds);
    body.add(static_cast<std::uint64_t>(command.witness.ctimeNanoseconds));
    const auto &tags = command.tags;
    body.add(std::string_view(tags.path));
    body.add(tags.size);
    body.add(tags.modified);
    body.add(tags.duration);
    body.add(static_cast<std::uint64_t>(tags.bitrate));
    body.add(static_cast<std::uint64_t>(tags.sampleRate));
    body.add(static_cast<std::uint64_t>(tags.channels));
    body.add(static_cast<std::uint64_t>(tags.bitDepth));
    body.add(std::string_view(tags.codec));
    body.add(ByteView(tags.archive.data(), tags.archive.size()));
    body.add(tags.archiveSize);
    if (const auto &proof = command.content) {
        body.add(proof->root().device);
        body.add(proof->root().inode);
        body.add(proof->whole().has_value());
        if (const auto &whole = proof->whole()) body.add(std::string_view(whole->sha256));
        body.add(proof->pcm().has_value());
        if (const auto &pcm = proof->pcm()) {
            body.add(std::string_view(pcm->sha256));
            body.add(pcm->sampleRate);
            body.add(pcm->frames);
        }
        body.add(proof->audio().has_value());
        if (const auto &audio = proof->audio()) {
            body.add(binding::audioBasisName(audio->basis));
            body.add(std::string_view(audio->sha256));
            body.add(audio->sampleRate);
            body.add(audio->frames);
            body.add(audio->channels);
            body.add(audio->bitDepth);
        }
        body.add(proof->duration());
        for (const auto &field : proof->description()) body.add(std::string_view(field));
        return body.result(HashedAct::FileContent);
    }
    if (const auto &root = command.rootIdentity) {
        body.add(root->device);
        body.add(root->inode);
        return body.result(HashedAct::FileRootCapture);
    }
    return body.result(HashedAct::FileCapture);
}

Bytes fingerprint(const AdmitAdHocLocalFile &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.nativePath));
    addSignature(body, command.witness.signature);
    body.add(command.witness.device);
    body.add(command.witness.inode);
    body.add(static_cast<std::uint64_t>(command.witness.ctimeSeconds));
    body.add(static_cast<std::uint64_t>(command.witness.ctimeNanoseconds));
    const auto &tags = command.tags;
    body.add(std::string_view(tags.path));
    body.add(static_cast<std::uint64_t>(tags.size));
    body.add(static_cast<std::uint64_t>(tags.modified));
    body.add(static_cast<std::uint64_t>(tags.duration));
    body.add(static_cast<std::uint64_t>(tags.bitrate));
    body.add(static_cast<std::uint64_t>(tags.sampleRate));
    body.add(static_cast<std::uint64_t>(tags.channels));
    body.add(static_cast<std::uint64_t>(tags.bitDepth));
    body.add(std::string_view(tags.codec));
    body.add(ByteView(tags.archive.data(), tags.archive.size()));
    body.add(static_cast<std::uint64_t>(tags.archiveSize));
    body.add(command.enabledRoots.has_value());
    if (command.enabledRoots) {
        body.add(command.enabledRoots->size());
        for (const auto &root : *command.enabledRoots) body.add(std::string_view(root));
    }
    body.add(command.content.has_value());
    if (const auto &proof = command.content) {
        body.add(proof->whole.has_value());
        if (proof->whole) body.add(std::string_view(*proof->whole));
        body.add(proof->audio.has_value());
        if (proof->audio) {
            body.add(binding::audioBasisName(proof->audio->basis));
            body.add(std::string_view(proof->audio->sha256));
            body.add(proof->audio->sampleRate);
            body.add(proof->audio->frames);
            body.add(proof->audio->channels);
            body.add(proof->audio->bitDepth);
        }
    }
    return body.result(HashedAct::AdHocFile);
}

Bytes fingerprint(const AdmitFileChromaprint &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.file));
    addSignature(body, command.witness.signature);
    body.add(command.witness.device);
    body.add(command.witness.inode);
    body.add(static_cast<std::uint64_t>(command.witness.ctimeSeconds));
    body.add(static_cast<std::uint64_t>(command.witness.ctimeNanoseconds));
    body.add(static_cast<std::uint64_t>(command.algorithm));
    body.add(command.durationMs);
    body.add(std::span<const std::uint8_t>(command.fingerprint));
    body.add(static_cast<std::uint64_t>(command.at));
    return body.result(HashedAct::FileChromaprint);
}

Bytes fingerprint(const AdmitAudioMatch &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.subjectFile));
    body.add(std::string_view(command.otherFile));
    body.add(std::string_view(command.subjectFingerprintEvidence));
    body.add(std::string_view(command.otherFingerprintEvidence));
    body.add(std::string_view(command.method));
    body.add(static_cast<std::uint64_t>(command.score));
    body.add(command.overlapMs);
    body.add(static_cast<std::uint64_t>(command.offsetMs));
    body.add(command.allowAutoLink);
    body.add(static_cast<std::uint64_t>(command.at));
    return body.result(HashedAct::AudioMatch);
}

Bytes fingerprint(const ResolveAudioMatch &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.recordingA));
    body.add(std::string_view(command.recordingB));
    body.add(static_cast<std::uint64_t>(command.decision));
    body.add(static_cast<std::uint64_t>(command.at));
    return body.result(HashedAct::ResolveAudioMatch);
}

Bytes fingerprint(const AdmitAuthorityResolution &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.requested));
    body.add(std::string_view(command.outcome));
    body.add(command.resolved.has_value());
    if (command.resolved) body.add(std::string_view(*command.resolved));
    body.add(command.metadata.has_value());
    if (const auto &meta = command.metadata) {
        body.add(meta->title.has_value());
        if (meta->title) body.add(std::string_view(*meta->title));
        body.add(meta->durationMs.has_value());
        if (meta->durationMs) body.add(*meta->durationMs);
        body.add(meta->isrcs.size());
        for (const auto &isrc : meta->isrcs) body.add(std::string_view(isrc));
    }
    body.add(static_cast<std::uint64_t>(command.at));
    return body.result(HashedAct::AuthorityResolution);
}

Bytes fingerprint(const AdmitAcoustIdCandidates &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.file));
    body.add(command.acoustIdTracks.size());
    for (const auto &id : command.acoustIdTracks) body.add(std::string_view(id));
    body.add(command.recordingMbids.size());
    for (const auto &mbid : command.recordingMbids) body.add(std::string_view(mbid));
    body.add(static_cast<std::uint64_t>(command.at));
    return body.result(HashedAct::AcoustIdCandidates);
}

Bytes fingerprint(const ConvertExtensionObservations &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.confirmDigest));
    auto manifests = command.manifests;
    std::ranges::sort(manifests, {}, &ExtensionConversionManifest::id);
    body.add(manifests.size());
    for (const auto &m : manifests) {
        body.add(std::string_view(m.id));
        body.add(m.services.size());
        for (const auto &svc : m.services) body.add(std::string_view(svc));
        auto items = m.serviceItems;
        std::ranges::sort(items, [](const auto &a, const auto &b) {
            return std::tie(a.subjectKind, a.service, a.item) < std::tie(b.subjectKind, b.service, b.item);
        });
        body.add(items.size());
        for (const auto &si : items) {
            body.add(std::string_view(si.subjectKind));
            body.add(std::string_view(si.service));
            body.add(std::string_view(si.item));
            body.add(si.playable.has_value());
            if (si.playable) body.add(*si.playable);
        }
    }
    return body.result(HashedAct::ConvertExtensionObservations);
}

Bytes fingerprint(const UpdateFilePlacements &command)
{
    CommandFingerprint body;
    addScan(body, command.scan);
    if (const auto &root = command.enumeratedRoot) {
        body.add(root->device);
        body.add(root->inode);
    }
    const bool rereads = std::ranges::any_of(command.files, &ScanFileChange::reread);
    body.add(command.files.size());
    for (const auto &file : command.files) {
        body.add(std::string_view(file.relativePath));
        body.add(file.expectedVersion.has_value());
        if (file.expectedVersion) body.add(*file.expectedVersion);
        body.add(file.signature.has_value());
        if (file.signature) addSignature(body, *file.signature);
        if (rereads) body.add(file.reread);
    }
    if (command.enumeratedRoot)
        return body.result(rereads ? HashedAct::RootRereadPlacements : HashedAct::RootFilePlacements);
    return body.result(rereads ? HashedAct::RereadPlacements : HashedAct::FilePlacements);
}

Value positiveInteger(RowId number)
{
    return Value{static_cast<std::uint64_t>(number)};
}

RowId receiptNumber(const Value *value)
{
    const auto *number = musicdata::get<std::uint64_t>(value);
    if (!number || *number == 0 || *number > static_cast<std::uint64_t>(std::numeric_limits<RowId>::max()))
        fail(CoreErrorCode::Storage, "Invalid Core file placement receipt");
    return static_cast<RowId>(*number);
}

std::int64_t receiptSigned(const Value *value)
{
    if (const auto *number = musicdata::get<std::uint64_t>(value)) {
        if (*number <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            return static_cast<std::int64_t>(*number);
    } else if (const auto *neg = musicdata::get<Negative>(value)) {
        if (neg->argument <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
            return -static_cast<std::int64_t>(neg->argument) - 1;
    }
    fail(CoreErrorCode::Storage, "Invalid signed integer in Core command receipt");
}

struct ConversionChunkRow {
    std::string clientId;
    Bytes body;
    Bytes result;
};

struct EncodedOutcome {
    Bytes result;
    std::vector<ConversionChunkRow> chunks;
};

std::string sha256HexString(std::string_view text)
{
    return native::sha256Hex(text);
}

void requireWithinReceiptBudget(ByteView encoded)
{
    static_assert(conversionReceiptMaxDecodedBytes == CatalogueBatch::maxBytes);
    try {
        (void)decodeRecord(encoded, conversionReceiptMaxDecodedBytes);
    } catch (const CodecError &) {
        fail(CoreErrorCode::ResourceRefused, "Core command receipt exceeds size budget");
    }
}

void requireValidConversionReportJson(std::string_view jsonText, std::string_view digest,
    std::uint64_t before, std::uint64_t after, std::uint64_t actions, bool changed)
{
    if (jsonText.empty() || jsonText.size() > conversionReceiptMaxTotalReportBytes)
        fail(CoreErrorCode::Storage, "Invalid Core identity conversion receipt payload size");
    const auto parsed = native::parseJson(jsonText, conversionReceiptMaxTotalReportBytes);
    if (!parsed || !parsed->is_object())
        fail(CoreErrorCode::Storage, "Malformed JSON in Core identity conversion receipt");
    const auto &report = *parsed;
    const auto matches = [&](std::string_view field, std::uint64_t expected) {
        const auto *val = native::findField(report, field);
        if (!val) return false;
        const auto n = native::getInt64(*val);
        return n.has_value() && *n >= 0 && static_cast<std::uint64_t>(*n) == expected;
    };
    const auto *changedField = native::findField(report, "changed");
    if (native::getString(report, "schema") != identityConversionSchema
        || native::getString(report, "mode") != "apply"
        || native::getString(report, "plan_digest") != digest
        || !changedField || !changedField->is_boolean() || changedField->get<bool>() != changed
        || !matches("frontier_before", before) || !matches("frontier_after", after)
        || !matches("planned_actions", actions) || native::getObject(report, "counts") == nullptr)
        fail(CoreErrorCode::Storage, "Mismatched identity conversion report");
}

EncodedOutcome encodeOutcome(const CoreCommandOutcome &outcome)
{
    EncodedOutcome encoded;
    auto body = object();
    setMember(body, "changed", Value{outcome.changed});
    setMember(body, "revisions", idArray(outcome.revisions));
    if (const auto &observation = outcome.observation) {
        auto value = object();
        setMember(value, "subject", stringValue(observation->subject));
        if (!observation->listing.empty()) setMember(value, "listing", stringValue(observation->listing));
        if (!observation->evidence.empty()) setMember(value, "evidence", stringValue(observation->evidence));
        setMember(value, "artists", idArray(observation->artists));
        setMember(body, "observation", std::move(value));
    }
    if (const auto &scan = outcome.fileScan) {
        auto value = object();
        setMember(value, "root", positiveInteger(scan->root));
        setMember(value, "epoch", positiveInteger(scan->epoch));
        setMember(value, "generation", stringValue(scan->generation));
        setMember(body, "file-scan", std::move(value));
    }
    if (const auto &capture = outcome.fileCapture) {
        auto value = object();
        setMember(value, "file", stringValue(capture->handle.file));
        setMember(value, "version", positiveInteger(capture->handle.version));
        setMember(value, "recording", stringValue(capture->recording));
        setMember(value, "evidence", stringValue(capture->evidence));
        setMember(body, "file-capture", std::move(value));
    }
    if (const auto &adHoc = outcome.adHocFile) {
        auto value = object();
        setMember(value, "file", stringValue(adHoc->file));
        setMember(value, "version", positiveInteger(adHoc->version));
        setMember(value, "recording", stringValue(adHoc->recording));
        setMember(value, "canonical-recording", stringValue(adHoc->canonicalRecording));
        setMember(value, "evidence", stringValue(adHoc->evidence));
        setMember(value, "managed", Value{adHoc->managed});
        setMember(value, "byte-size", positiveInteger(adHoc->witness.signature.size));
        setMember(value, "mtime-seconds", signedInteger(adHoc->witness.signature.mtimeSeconds));
        setMember(value, "mtime-nanoseconds",
            Value{static_cast<std::uint64_t>(adHoc->witness.signature.mtimeNanoseconds.value_or(0))});
        setMember(value, "file-device", Value{adHoc->witness.device});
        setMember(value, "file-inode", Value{adHoc->witness.inode});
        setMember(value, "ctime-seconds", signedInteger(adHoc->witness.ctimeSeconds));
        setMember(value, "ctime-nanoseconds", Value{static_cast<std::uint64_t>(adHoc->witness.ctimeNanoseconds)});
        setMember(body, "ad-hoc-file", std::move(value));
    }
    if (const auto &binding = outcome.bindings) {
        auto value = object();
        setMember(value, "scan-run", Value{binding->scanRun});
        setMember(value, "additions", Value{static_cast<std::uint64_t>(binding->additions)});
        setMember(value, "withdrawals", Value{static_cast<std::uint64_t>(binding->withdrawals)});
        setMember(value, "sources", Value{static_cast<std::uint64_t>(binding->sources)});
        setMember(value, "pending", Value{binding->pending});
        setMember(value, "more-work", Value{binding->moreWork});
        setMember(value, "change-limited", Value{binding->changeLimited});
        setMember(body, "bindings", std::move(value));
    }
    if (!outcome.ratingTargets.empty()) {
        Value::Array targets;
        for (const auto &target : outcome.ratingTargets) {
            Value::Array row;
            row.push_back(positiveInteger(target.id));
            row.push_back(stringValue(target.file));
            row.push_back(Value{static_cast<std::uint64_t>(target.state)});
            targets.push_back(Value{std::move(row)});
        }
        setMember(body, "rating-targets", Value{std::move(targets)});
    }
    if (!outcome.filePlacements.empty()) {
        Value::Array files;
        files.reserve(outcome.filePlacements.size());
        for (const auto &file : outcome.filePlacements) {
            auto value = object();
            setMember(value, "file", stringValue(file.file));
            setMember(value, "version", positiveInteger(file.version));
            files.push_back(std::move(value));
        }
        setMember(body, "file-placements", Value{std::move(files)});
    }
    if (outcome.playlistId) {
        setMember(body, "playlist", stringValue(*outcome.playlistId));
        setMember(body, "occurrences", idArray(outcome.occurrenceIds));
    }
    if (const auto &proposal = outcome.linkProposal) {
        auto value = object();
        setMember(value, "link", stringValue(proposal->link));
        setMember(value, "evidence", stringValue(proposal->evidence));
        setMember(value, "state", stringValue(proposal->state));
        setMember(body, "link-proposal", std::move(value));
    }
    if (outcome.evidenceId)
        setMember(body, "evidence-id", stringValue(*outcome.evidenceId));
    if (!outcome.evidenceIds.empty())
        setMember(body, "evidence-ids", idArray(outcome.evidenceIds));
    if (const auto &match = outcome.audioMatch) {
        auto value = object();
        setMember(value, "evidence", stringValue(match->evidenceId));
        if (match->linkId) setMember(value, "link", stringValue(*match->linkId));
        setMember(value, "disposition", stringValue(match->disposition));
        setMember(value, "from", stringValue(match->recordingFrom));
        setMember(value, "to", stringValue(match->recordingTo));
        setMember(body, "audio-match", std::move(value));
    }
    if (const auto &auth = outcome.authorityResolution) {
        auto value = object();
        setMember(value, "requested-entity", stringValue(auth->requestedEntity));
        if (auth->resolvedEntity) setMember(value, "resolved-entity", stringValue(*auth->resolvedEntity));
        setMember(value, "evidence", stringValue(auth->evidenceId));
        if (auth->linkId) setMember(value, "link", stringValue(*auth->linkId));
        if (auth->redirectLinkId) setMember(value, "redirect-link", stringValue(*auth->redirectLinkId));
        if (auth->metadataEvidenceId) setMember(value, "metadata-evidence", stringValue(*auth->metadataEvidenceId));
        setMember(value, "outcome", stringValue(auth->outcome));
        setMember(body, "authority-resolution", std::move(value));
    }
    if (const auto &conv = outcome.conversion) {
        if (!isValidConversionDigest(conv->planDigest) || conv->reportJson.empty()
            || conv->reportJson.size() > conversionReceiptMaxTotalReportBytes) {
            fail(CoreErrorCode::ResourceRefused, "Core identity conversion receipt exceeds total size budget");
        }
        auto value = object();
        setMember(value, "plan-digest", stringValue(conv->planDigest));
        setMember(value, "frontier-before", Value{conv->frontierBefore});
        setMember(value, "frontier-after", Value{conv->frontierAfter});
        setMember(value, "planned-actions", Value{conv->plannedActions});
        if (conv->reportJson.size() <= conversionReceiptChunkTargetBytes) {
            setMember(value, "report-json", stringValue(conv->reportJson));
        } else {
            const std::size_t total = conv->reportJson.size();
            const std::size_t chunkCount = (total + conversionReceiptChunkTargetBytes - 1) / conversionReceiptChunkTargetBytes;
            if (chunkCount == 0 || chunkCount > conversionReceiptMaxChunkCount) {
                fail(CoreErrorCode::ResourceRefused, "Core identity conversion receipt exceeds chunk limit");
            }
            encoded.chunks.reserve(chunkCount);
            for (std::size_t i = 0; i < chunkCount; ++i) {
                const std::size_t offset = i * conversionReceiptChunkTargetBytes;
                const std::size_t len = std::min(conversionReceiptChunkTargetBytes, total - offset);
                Bytes slice(len);
                std::copy_n(reinterpret_cast<const std::uint8_t *>(conv->reportJson.data() + offset), len, slice.begin());

                auto chunkBodyObj = object();
                setMember(chunkBodyObj, "plan-digest", stringValue(conv->planDigest));
                setMember(chunkBodyObj, "index", Value{static_cast<std::uint64_t>(i)});

                auto chunkVal = object();
                setMember(chunkVal, "plan-digest", stringValue(conv->planDigest));
                setMember(chunkVal, "index", Value{static_cast<std::uint64_t>(i)});
                setMember(chunkVal, "data", Value{std::move(slice)});

                auto chunkWrap = object();
                setMember(chunkWrap, "conversion-chunk", std::move(chunkVal));

                Bytes chunkResult = encodeRecord(chunkWrap);
                requireWithinReceiptBudget(ByteView(chunkResult));

                encoded.chunks.push_back(ConversionChunkRow{
                    std::string(identityConversionChunkPrefix) + conv->planDigest + ":" + std::to_string(i),
                    encodeRecord(chunkBodyObj),
                    std::move(chunkResult),
                });
            }
            setMember(value, "report-chunks", Value{static_cast<std::uint64_t>(chunkCount)});
            setMember(value, "report-bytes", Value{static_cast<std::uint64_t>(total)});
            setMember(value, "report-sha256", stringValue(sha256HexString(conv->reportJson)));
        }
        setMember(body, "conversion", std::move(value));
    }
    encoded.result = encodeRecord(body);
    requireWithinReceiptBudget(ByteView(encoded.result));
    return encoded;
}

CoreCommandOutcome previousOutcome(const Database &db, const Query &row)
{
    using musicdata::get;
    Value body;
    try {
        body = decodeRecord(row.bytes(3), conversionReceiptMaxDecodedBytes);
    } catch (const CodecError &) {
        fail(CoreErrorCode::Storage, "Corrupt Core command receipt");
    }
    const auto *changed = get<bool>(member(body, "changed"));
    const auto *ids = get<Value::Array>(member(body, "revisions"));
    if (!changed || !ids || row.integer(2) < 0) fail(CoreErrorCode::Storage, "Invalid Core command receipt");
    CoreCommandOutcome outcome{static_cast<std::uint64_t>(row.integer(2)), *changed, true, {}};
    for (const auto &id : *ids) outcome.revisions.emplace_back(asText(id));
    if (const auto *value = member(body, "observation")) {
        const auto subject = textMember(*value, "subject");
        const auto *listingValue = member(*value, "listing");
        const auto listing = listingValue ? asText(*listingValue) : std::string_view{};
        const auto *evidenceValue = member(*value, "evidence");
        const auto evidence = evidenceValue ? asText(*evidenceValue) : std::string_view{};
        const auto *artists = get<Value::Array>(member(*value, "artists"));
        if (subject.empty() || (listingValue && listing.empty())
            || (evidenceValue && evidence.empty()) || !artists)
            fail(CoreErrorCode::Storage, "Invalid Core observation receipt");
        auto &observation = outcome.observation.emplace(std::string(subject), std::string(listing), std::string(evidence));
        for (const auto &artist : *artists) observation.artists.emplace_back(asText(artist));
    }
    if (const auto *value = member(body, "file-scan")) {
        const auto generation = textMember(*value, "generation");
        if (generation.empty()) fail(CoreErrorCode::Storage, "Invalid generation in Core file scan receipt");
        outcome.fileScan = FileScanToken{receiptNumber(member(*value, "root")),
            receiptNumber(member(*value, "epoch")), std::string(generation)};
    }
    if (const auto *value = member(body, "file-capture")) {
        const auto file = textMember(*value, "file");
        const auto recording = textMember(*value, "recording");
        const auto evidence = textMember(*value, "evidence");
        if (prefix(file) != "file" || prefix(recording) != "recording" || prefix(evidence) != "evidence")
            fail(CoreErrorCode::Storage, "Invalid Core capture receipt");
        outcome.fileCapture = FileCaptureAdmission{{std::string(file), receiptNumber(member(*value, "version"))},
            std::string(recording), std::string(evidence)};
    }
    if (const auto *value = member(body, "ad-hoc-file")) {
        const auto file = textMember(*value, "file");
        const auto recording = textMember(*value, "recording");
        const auto canonical = textMember(*value, "canonical-recording");
        const auto evidence = textMember(*value, "evidence");
        const auto *managed = get<bool>(member(*value, "managed"));
        const auto *mtimeNs = get<std::uint64_t>(member(*value, "mtime-nanoseconds"));
        const auto *device = get<std::uint64_t>(member(*value, "file-device"));
        const auto *inode = get<std::uint64_t>(member(*value, "file-inode"));
        const auto *ctimeNs = get<std::uint64_t>(member(*value, "ctime-nanoseconds"));
        if (prefix(file) != "file" || prefix(recording) != "recording" || prefix(canonical) != "recording"
            || prefix(evidence) != "evidence" || !managed || !mtimeNs || *mtimeNs >= 1000000000
            || !device || !inode || !ctimeNs || *ctimeNs >= 1000000000)
            fail(CoreErrorCode::Storage, "Invalid Core ad-hoc file receipt");
        ScanReadWitness witness{
            {receiptNumber(member(*value, "byte-size")), receiptSigned(member(*value, "mtime-seconds")),
                static_cast<int>(*mtimeNs)},
            *device, *inode, receiptSigned(member(*value, "ctime-seconds")), static_cast<int>(*ctimeNs)};
        outcome.adHocFile = AdHocFileAdmission{std::string(file), receiptNumber(member(*value, "version")),
            std::string(recording), std::string(canonical), std::string(evidence), *managed, witness};
    }
    if (const auto *value = member(body, "bindings")) {
        const auto integer = [&](std::string_view name) {
            const auto *field = get<std::uint64_t>(member(*value, name));
            if (!field) fail(CoreErrorCode::Storage, "Invalid binding effect count");
            return *field;
        };
        const auto flag = [&](std::string_view name) {
            const auto *field = get<bool>(member(*value, name));
            if (!field) fail(CoreErrorCode::Storage, "Invalid binding status");
            return *field;
        };
        outcome.bindings = BindingRunOutcome{integer("scan-run"), integer("additions"),
            integer("withdrawals"), integer("sources"), flag("pending"), flag("more-work"), flag("change-limited")};
    }
    if (const auto *value = member(body, "rating-targets")) {
        const auto *targets = get<Value::Array>(value);
        if (!targets || targets->size() > CatalogueBatch::maxRecords)
            fail(CoreErrorCode::Storage, "Invalid Core rating target receipt");
        for (const auto &entry : *targets) {
            const auto *target = get<Value::Array>(&entry);
            if (!target || target->size() != 3)
                fail(CoreErrorCode::Storage, "Invalid Core rating target");
            const auto *state = get<std::uint64_t>(&(*target)[2]);
            if (!state || *state > static_cast<unsigned>(RatingIntentState::ExternalConflict))
                fail(CoreErrorCode::Storage, "Invalid Core rating target state");
            outcome.ratingTargets.push_back({receiptNumber(&target->front()), std::string(asText((*target)[1])),
                static_cast<RatingIntentState>(*state)});
        }
    }
    if (const auto *value = member(body, "file-placements")) {
        const auto *files = get<Value::Array>(value);
        if (!files || files->empty() || files->size() > maxScanFileChanges)
            fail(CoreErrorCode::Storage, "Invalid Core file placement receipt");
        for (const auto &file : *files) {
            const auto id = textMember(file, "file");
            if (id.empty()) fail(CoreErrorCode::Storage, "Invalid file identifier in Core receipt");
            outcome.filePlacements.push_back({std::string(id), receiptNumber(member(file, "version"))});
        }
    }
    if (const auto id = textMember(body, "playlist"); !id.empty()) {
        outcome.playlistId = std::string(id);
        for (const auto &occurrence : items(member(body, "occurrences")))
            outcome.occurrenceIds.emplace_back(asText(occurrence));
    }
    if (const auto *value = member(body, "link-proposal")) {
        const auto link = textMember(*value, "link");
        const auto evidence = textMember(*value, "evidence");
        const auto state = textMember(*value, "state");
        if (prefix(link) != "link" || prefix(evidence) != "evidence" || state.empty())
            fail(CoreErrorCode::Storage, "Invalid Core link proposal receipt");
        outcome.linkProposal = LinkProposalOutcome{std::string(link), std::string(evidence), std::string(state)};
    }
    if (const auto evidenceId = textMember(body, "evidence-id"); !evidenceId.empty()) {
        if (prefix(evidenceId) != "evidence")
            fail(CoreErrorCode::Storage, "Invalid Core evidence receipt");
        outcome.evidenceId = std::string(evidenceId);
    }
    if (const auto *evIds = get<Value::Array>(member(body, "evidence-ids"))) {
        if (evIds->empty() || evIds->size() > AdmitArtworkObservations::maxBatchSize)
            fail(CoreErrorCode::Storage, "Invalid Core evidence batch receipt");
        for (const auto &entry : *evIds) {
            const auto id = asText(entry);
            if (prefix(id) != "evidence")
                fail(CoreErrorCode::Storage, "Invalid Core evidence batch receipt");
            outcome.evidenceIds.emplace_back(id);
        }
    }
    if (const auto *value = member(body, "audio-match")) {
        const auto ev = textMember(*value, "evidence");
        const auto disp = textMember(*value, "disposition");
        const auto from = textMember(*value, "from");
        const auto to = textMember(*value, "to");
        if (prefix(ev) != "evidence" || disp.empty())
            fail(CoreErrorCode::Storage, "Invalid Core audio match receipt");
        std::optional<std::string> linkId;
        if (const auto link = textMember(*value, "link"); !link.empty()) {
            if (prefix(link) != "link")
                fail(CoreErrorCode::Storage, "Invalid Core audio match link receipt");
            linkId = std::string(link);
        }
        outcome.audioMatch = AudioMatchOutcome{
            std::string(ev), std::move(linkId), std::string(disp), std::string(from), std::string(to)};
    }
    if (const auto *value = member(body, "authority-resolution")) {
        const auto reqEnt = textMember(*value, "requested-entity");
        const auto ev = textMember(*value, "evidence");
        const auto out = textMember(*value, "outcome");
        if (prefix(reqEnt) != "recording" || prefix(ev) != "evidence" || out.empty())
            fail(CoreErrorCode::Storage, "Invalid Core authority resolution receipt");
        std::optional<std::string> resEnt, linkId, redirectLinkId, metaEvId;
        if (const auto v = textMember(*value, "resolved-entity"); !v.empty()) resEnt = std::string(v);
        if (const auto v = textMember(*value, "link"); !v.empty()) linkId = std::string(v);
        if (const auto v = textMember(*value, "redirect-link"); !v.empty()) redirectLinkId = std::string(v);
        if (const auto v = textMember(*value, "metadata-evidence"); !v.empty()) metaEvId = std::string(v);
        outcome.authorityResolution = AuthorityResolutionOutcome{
            std::string(reqEnt), std::move(resEnt), std::string(ev),
            std::move(linkId), std::move(redirectLinkId), std::move(metaEvId), std::string(out)};
    }
    if (const auto *value = member(body, "conversion")) {
        const auto digest = textMember(*value, "plan-digest");
        const auto *fBefore = get<std::uint64_t>(member(*value, "frontier-before"));
        const auto *fAfter = get<std::uint64_t>(member(*value, "frontier-after"));
        const auto *actions = get<std::uint64_t>(member(*value, "planned-actions"));
        if (!isValidConversionDigest(digest) || !fBefore || !fAfter || !actions)
            fail(CoreErrorCode::Storage, "Invalid Core identity conversion receipt");
        const auto *inlineMember = member(*value, "report-json");
        const auto *chunksMember = member(*value, "report-chunks");
        if ((inlineMember != nullptr) == (chunksMember != nullptr))
            fail(CoreErrorCode::Storage, "Ambiguous or missing payload in Core identity conversion receipt");
        std::string reportJson;
        if (inlineMember) {
            const auto inlineJson = text(inlineMember);
            if (inlineJson.empty() || inlineJson.size() > conversionReceiptMaxDecodedBytes)
                fail(CoreErrorCode::Storage, "Invalid inline Core identity conversion receipt");
            reportJson.assign(inlineJson);
        } else {
            const auto *chunkCount = get<std::uint64_t>(chunksMember);
            const auto *expectedBytes = get<std::uint64_t>(member(*value, "report-bytes"));
            const auto expectedSha = textMember(*value, "report-sha256");
            if (!chunkCount || *chunkCount == 0 || *chunkCount > conversionReceiptMaxChunkCount
                || !expectedBytes || *expectedBytes == 0 || *expectedBytes > conversionReceiptMaxTotalReportBytes
                || !isValidConversionDigest(expectedSha)
                || (*expectedBytes + conversionReceiptMaxDecodedBytes - 1) / conversionReceiptMaxDecodedBytes > *chunkCount) {
                fail(CoreErrorCode::Storage, "Invalid chunked Core identity conversion receipt");
            }
            reportJson.reserve(static_cast<std::size_t>(*expectedBytes));
            for (std::uint64_t i = 0; i < *chunkCount; ++i) {
                const std::string chunkId = std::string(identityConversionChunkPrefix)
                    + std::string(digest) + ":" + std::to_string(i);
                Query chunkRow(db, "SELECT kind,result FROM ops_command WHERE client_id=?1", chunkId);
                if (!chunkRow.next() || chunkRow.text(0) != "catalogue")
                    fail(CoreErrorCode::Storage, "Missing Core identity conversion receipt chunk");
                Value chunkDoc;
                try {
                    chunkDoc = decodeRecord(chunkRow.bytes(1), conversionReceiptMaxDecodedBytes);
                } catch (const CodecError &) {
                    fail(CoreErrorCode::Storage, "Corrupt Core identity conversion receipt chunk");
                }
                const auto *chunk = member(chunkDoc, "conversion-chunk");
                const auto *chunkIndex = chunk ? get<std::uint64_t>(member(*chunk, "index")) : nullptr;
                const auto *chunkData = chunk ? get<Bytes>(member(*chunk, "data")) : nullptr;
                if (!chunk || textMember(*chunk, "plan-digest") != digest
                    || !chunkIndex || *chunkIndex != i || !chunkData || chunkData->empty()
                    || chunkData->size() > *expectedBytes - reportJson.size()) {
                    fail(CoreErrorCode::Storage, "Invalid Core identity conversion receipt chunk");
                }
                reportJson.append(reinterpret_cast<const char *>(chunkData->data()), chunkData->size());
            }
            if (reportJson.size() != *expectedBytes || sha256HexString(reportJson) != expectedSha) {
                fail(CoreErrorCode::Storage, "Core identity conversion receipt chunk checksum mismatch");
            }
        }
        requireValidConversionReportJson(reportJson, digest, *fBefore, *fAfter, *actions, *changed);
        outcome.conversion = ConversionReceipt{
            std::string(digest), *fBefore, *fAfter, *actions, std::move(reportJson)};
    }
    return outcome;
}

void checkSafeProposalEvidence(const Value &value, int depth = 0)
{
    if (depth > 8) fail(CoreErrorCode::Rejected, "Link proposal evidence is too deeply nested");
    if (const auto *text = get<std::string>(&value)) {
        if (text->contains("://")) fail(CoreErrorCode::Rejected, "Link proposal evidence cannot contain URLs");
    } else if (const auto *map = get<Value::Map>(&value)) {
        for (const auto &[key, entry] : *map) {
            checkSafeProposalEvidence(key, depth + 1);
            const auto field = asText(key);
            if (field == "token" || field == "access_token" || field == "refresh_token"
                || field == "credentials" || field == "authorization" || field == "password"
                || field == "secret" || field == "lease_id" || field == "url")
                fail(CoreErrorCode::Rejected, "Link proposal evidence cannot contain secrets or URLs");
            checkSafeProposalEvidence(entry, depth + 1);
        }
    } else if (const auto *array = get<Value::Array>(&value)) {
        for (const auto &entry : *array) checkSafeProposalEvidence(entry, depth + 1);
    }
}

CoreCommandOutcome proposeListingLink(const Database &db, const ProposeListingLink &proposal,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    if (proposal.extension.empty() || proposal.evidence.empty() || proposal.evidence.size() > 16384)
        fail(CoreErrorCode::Rejected, "Invalid link proposal");
    checkIdentity(proposal.listing, "listing");
    checkIdentity(proposal.recording, "recording");
    auto evidenceValue = decodeRecord(proposal.evidence, 16384);
    if (!get<Value::Map>(&evidenceValue))
        fail(CoreErrorCode::Rejected, "Link proposal evidence must be a map");
    checkSafeProposalEvidence(evidenceValue);

    if (!listingOwnedBy(db, proposal.extension, proposal.connection, proposal.listing, proposal.allowedServices))
        fail(CoreErrorCode::Rejected, "scope_denied");
    Query heldListing(db, R"(SELECT 1 FROM identity i JOIN entity e USING(rid)
        WHERE i.public_id=?1 AND e.kind='listing')", proposal.listing);
    if (!heldListing.next()) fail(CoreErrorCode::Unheld, "Listing is not held");
    Query heldRecording(db, R"(SELECT 1 FROM identity i JOIN entity e USING(rid)
        WHERE i.public_id=?1 AND e.kind='recording')", proposal.recording);
    if (!heldRecording.next()) fail(CoreErrorCode::Unheld, "Recording is not held");

    const auto installation = readInstallation(db);
    const auto evidenceId = mintUnused(db, "evidence");
    const auto linkId = mintUnused(db, "link");
    const auto nowMs = static_cast<std::uint64_t>(std::max<std::int64_t>(0, nowEpochMilliseconds()));

    auto attribution = object();
    setMember(attribution, "scope", stringValue("private"));
    setMember(attribution, "label", stringValue(proposal.extension));

    auto evidence = object();
    setMember(evidence, "id", stringValue(evidenceId));
    setMember(evidence, "subject", stringValue(proposal.listing));
    setMember(evidence, "kind", stringValue("org.muzaiten.extension-link/1"));
    setMember(evidence, "class", stringValue("private"));
    setMember(evidence, "method", stringValue("observed"));
    setMember(evidence, "at", Value{nowMs});
    setMember(evidence, "origin", stringValue(installation.writerOrigin));
    setMember(evidence, "attribution", std::move(attribution));
    setMember(evidence, "value", std::move(evidenceValue));
    checkRecordShape(Evidence, evidence, Carrier::Mlb, ValueProfile::Muzaiten);
    checkSemanticRecord(Evidence, evidence);
    const auto evidenceBytes = encodeRecord(evidence);

    auto link = object();
    setMember(link, "id", stringValue(linkId));
    setMember(link, "origin", stringValue(installation.writerOrigin));
    setMember(link, "from", stringValue(proposal.listing));
    setMember(link, "relation", stringValue("listing-of"));
    setMember(link, "to", stringValue(proposal.recording));
    // Extension-proposed links MUST land strictly as candidate; never auto-accepted.
    setMember(link, "state", stringValue("candidate"));
    setMember(link, "rule", stringValue("org.muzaiten.extension-proposal/1"));
    setMember(link, "at", Value{nowMs});
    setMember(link, "supersedes", Value{Value::Array{}});
    Value::Array cites;
    cites.push_back(stringValue(evidenceId));
    setMember(link, "cites", Value{std::move(cites)});
    checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
    checkSemanticRecord(Link, link);
    const auto linkBytes = encodeRecord(link);

    const std::array<CatalogueRecord, 2> records{{
        {Evidence, evidenceBytes},
        {Link, linkBytes},
    }};
    commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    CoreCommandOutcome outcome{commit.frontier, commit.changed, false, {linkId}};
    outcome.linkProposal = LinkProposalOutcome{linkId, evidenceId, "candidate"};
    return outcome;
}

bool directRootMatches(const std::string &rootPath, std::string_view expectedDevice, std::string_view expectedInode)
{
    const open_how how{O_PATH | O_DIRECTORY | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
    const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, rootPath.c_str(), &how, sizeof how));
    if (fd < 0) return false;
    struct stat info{};
    const bool ok = ::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode)
        && (expectedDevice.empty()
            || muzaiten::fs_identity::volumeTokenMatches(
                expectedDevice, static_cast<std::uint64_t>(info.st_dev),
                muzaiten::fs_identity::filesystemIdForFd(fd)))
        && (expectedInode.empty() || std::to_string(static_cast<std::uint64_t>(info.st_ino)) == expectedInode);
    ::close(fd);
    return ok;
}

bool pathWithinRoots(std::string_view path, const std::vector<std::string> &roots)
{
    return std::ranges::any_of(roots, [&](const std::string &root) {
        return path.starts_with(root == "/" ? std::string("/") : root + '/');
    });
}

std::string localFileLocator(std::string_view path)
{
    return native::fileUrlFromLocalPath(path);
}

std::vector<std::string> readLiveEnabledRoots(const std::filesystem::path &path)
{
    const std::string rootsDatabasePath = path.native();
    checkScanPath(rootsDatabasePath, true);
    const auto wal = path.native() + "-wal";
    const auto shm = path.native() + "-shm";
    const auto journal = path.native() + "-journal";
    if (StorePaths::privateFile(journal))
        fail(CoreErrorCode::StaleRevision, "Enabled library roots database is updating");

    const auto walInfo = StorePaths::privateFile(wal);
    const auto shmInfo = StorePaths::privateFile(shm);
    std::vector<std::string> roots;
    constexpr auto select = "SELECT path FROM scan_roots WHERE library_enabled=1 ORDER BY path";
    if (shmInfo || (walInfo && walInfo->st_size > 0)) {
        if (!shmInfo)
            fail(CoreErrorCode::Busy, "Enabled library roots database requires WAL recovery");
        const Database config(path, false, true);
        Query enabled(config, select);
        while (enabled.next()) roots.emplace_back(enabled.text(0));
    } else {
        const auto before = directDiskWitness(rootsDatabasePath);
        if (!before)
            fail(CoreErrorCode::StaleRevision, "Enabled library roots database is unavailable");
        const std::string uri = native::fileUrlFromLocalPath(rootsDatabasePath) + "?immutable=1";
        sqlite3 *raw = nullptr;
        const int opened = sqlite3_open_v2(
            uri.c_str(), &raw, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI | SQLITE_OPEN_NOFOLLOW, nullptr);
        const std::unique_ptr<sqlite3, decltype(&sqlite3_close_v2)> config(raw, sqlite3_close_v2);
        if (opened != SQLITE_OK
            || sqlite3_db_config(config.get(), SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr) != SQLITE_OK
            || sqlite3_exec(config.get(), select, [](void *output, int, char **row, char **) {
                if (row[0]) static_cast<std::vector<std::string> *>(output)->emplace_back(row[0]);
                return 0;
            }, &roots, nullptr) != SQLITE_OK)
            fail(CoreErrorCode::StaleRevision, "Cannot read live enabled library roots");
        const auto afterWal = StorePaths::privateFile(wal);
        if (directDiskWitness(rootsDatabasePath) != before
            || (afterWal && afterWal->st_size > 0)
            || StorePaths::privateFile(journal))
            fail(CoreErrorCode::StaleRevision, "Enabled library roots changed during reconciliation");
    }
    std::ranges::sort(roots);
    const auto dup = std::ranges::unique(roots);
    roots.erase(dup.begin(), dup.end());
    return roots;
}

void verifyLiveEnabledRoots(const std::filesystem::path &rootsDatabasePath, const ReconcileLegacyIdentities &command)
{
    if (rootsDatabasePath.empty())
        fail(CoreErrorCode::Rejected, "Missing authoritative enabled library roots database");
    const auto liveRoots = readLiveEnabledRoots(rootsDatabasePath);
    for (const auto &proof : command.links) {
        if (!pathWithinRoots(proof.path, liveRoots))
            fail(CoreErrorCode::StaleRevision, "Legacy identity file is no longer under an enabled library root");
    }
}

constexpr RowId legacyWitnessApplicationId = 1297763408; // MZLP

struct WitnessColumnSpec {
    std::string_view name;
    std::string_view type;
    RowId pk;
};

constexpr std::array<WitnessColumnSpec, 11> originalWitnessColumns{{
    {"file", "TEXT", 1},
    {"recording", "TEXT", 2},
    {"path", "TEXT", 0},
    {"device", "TEXT", 0},
    {"inode", "TEXT", 0},
    {"bytes", "INTEGER", 0},
    {"mtime", "INTEGER", 0},
    {"mtime_ns", "INTEGER", 0},
    {"ctime", "INTEGER", 0},
    {"ctime_ns", "INTEGER", 0},
    {"duration", "INTEGER", 0},
}};

constexpr std::string_view originalWitnessTableDdl =
    "CREATE TABLE witness(file TEXT NOT NULL,recording TEXT NOT NULL,path TEXT NOT NULL,"
    "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
    "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
    "PRIMARY KEY(file,recording)) WITHOUT ROWID";

bool equalAsciiIgnoreCase(std::string_view a, std::string_view b)
{
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const auto lower = [](unsigned char c) {
            return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c - 'A' + 'a') : c;
        };
        if (lower(static_cast<unsigned char>(a[i])) != lower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

std::optional<std::string> normalizeWitnessDdl(std::string_view sql)
{
    std::string out;
    out.reserve(sql.size());
    bool pendingSpace = false;
    for (const char ch : sql) {
        const auto byte = static_cast<unsigned char>(ch);
        if (byte == 0) return std::nullopt;
        if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r' || byte == '\f' || byte == '\v') {
            if (!out.empty() && out.back() != '(' && out.back() != ',') pendingSpace = true;
            continue;
        }
        if (byte == '(' || byte == ',' || byte == ')') {
            pendingSpace = false;
        } else if (pendingSpace) {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(ch);
    }
    return out;
}

std::unique_ptr<Database> openOriginalAdoptionWitness(const std::filesystem::path &witnessDbPath)
{
    if (witnessDbPath.empty())
        fail(CoreErrorCode::Rejected, "Legacy adoption playback witness database is unavailable");
    const auto info = StorePaths::privateFile(witnessDbPath);
    if (!info)
        fail(CoreErrorCode::Rejected, "Legacy adoption playback witness database is unavailable");
    if (info->st_mode & 077)
        fail(CoreErrorCode::UnsafePath, "Playback witness database must be private");
    for (const auto *suffix : {"-journal", "-wal", "-shm"}) {
        const auto sidecar = StorePaths::privateFile(witnessDbPath.native() + suffix);
        if (sidecar && (sidecar->st_mode & 077))
            fail(CoreErrorCode::UnsafePath, "Playback witness database must be private");
    }
    auto witnessDb = std::make_unique<Database>(witnessDbPath, false, true);
    if (pragma(*witnessDb, "PRAGMA application_id") != legacyWitnessApplicationId)
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
    return witnessDb;
}

void validateOriginalAdoptionWitnessSchema(const Database &witnessDb)
{
    Query unexpected(witnessDb, R"(SELECT 1 FROM sqlite_master
        WHERE NOT (type='table' AND (name IN ('witness','reviewed_witness') OR name GLOB 'sqlite_stat[1-4]')))");
    if (unexpected.next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    Query ddl(witnessDb, "SELECT sql FROM sqlite_master WHERE type='table' AND name='witness'");
    if (!ddl.next() || ddl.null(0))
        fail(CoreErrorCode::Rejected, "Original legacy adoption witness table is absent");
    const auto normalized = normalizeWitnessDdl(ddl.text(0));
    if (!normalized || !equalAsciiIgnoreCase(*normalized, originalWitnessTableDdl))
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    {
        constexpr std::string_view rowidProbe = "SELECT _rowid_ FROM witness LIMIT 0";
        sqlite3_stmt *raw = nullptr;
        const int status = sqlite3_prepare_v2(witnessDb.get(), rowidProbe.data(),
            static_cast<int>(rowidProbe.size()), &raw, nullptr);
        const std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> statement(raw, sqlite3_finalize);
        if (status == SQLITE_OK)
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        if ((status & 0xff) != SQLITE_ERROR) witnessDb.check(status);
    }

    Query columns(witnessDb, "PRAGMA table_xinfo(witness)");
    std::size_t index = 0;
    while (columns.next()) {
        if (index >= originalWitnessColumns.size())
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        const auto &spec = originalWitnessColumns[index];
        if (columns.integer(0) != static_cast<RowId>(index)
            || columns.text(1) != spec.name
            || !equalAsciiIgnoreCase(columns.text(2), spec.type)
            || columns.integer(3) != 1
            || !columns.null(4)
            || columns.integer(5) != spec.pk
            || columns.integer(6) != 0)
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        ++index;
    }
    if (index != originalWitnessColumns.size())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    if (Query(witnessDb, "PRAGMA foreign_key_list(witness)").next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    Query indexes(witnessDb, "PRAGMA index_list(witness)");
    if (!indexes.next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
    const auto indexName = std::string(indexes.text(1));
    const bool validPrimaryIndex = indexes.integer(2) == 1 && indexes.text(3) == "pk" && indexes.integer(4) == 0
        && !indexName.empty()
        && indexName.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_") == std::string::npos;
    if (!validPrimaryIndex || indexes.next())
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");

    Query keyInfo(witnessDb, "PRAGMA index_xinfo(\"" + indexName + "\")");
    int keyColumns = 0;
    while (keyInfo.next()) {
        if (keyInfo.integer(5) == 0) continue;
        if ((keyColumns == 0 && (keyInfo.integer(0) != 0 || keyInfo.integer(1) != 0
                || keyInfo.text(2) != "file" || keyInfo.integer(3) != 0 || keyInfo.text(4) != "BINARY"))
            || (keyColumns == 1 && (keyInfo.integer(0) != 1 || keyInfo.integer(1) != 1
                || keyInfo.text(2) != "recording" || keyInfo.integer(3) != 0 || keyInfo.text(4) != "BINARY"))
            || keyColumns >= 2)
            fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
        ++keyColumns;
    }
    if (keyColumns != 2)
        fail(CoreErrorCode::WrongApplication, "Invalid playback witness database");
}

constexpr std::string_view originalAdoptionWitnessSql =
    "SELECT path,device,inode,ctime,ctime_ns,bytes,mtime,mtime_ns,duration "
    "FROM witness WHERE file=?1 AND recording=?2";

constexpr std::string_view legacyProofRootInfoSql = R"(SELECT r.absolute_path,w.root_device,w.root_inode
        FROM identity i
        JOIN ops_file_placement p ON p.file_rid=i.rid
        JOIN ops_file_root r ON r.root=p.root
        JOIN ops_file_capture c ON c.file_rid=p.file_rid
        LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
        WHERE i.public_id=?1)";

void verifyOriginalAdoptionWitnessRow(Query &row, const LegacyIdentityLinkProof &proof)
{
    if (proof.witnessDurationMs < 0)
        fail(CoreErrorCode::Rejected, "Invalid legacy identity witness duration");
    row.reset();
    row.bindText(1, proof.legacyFile);
    row.bindText(2, proof.legacyRecording);
    if (!row.next())
        fail(CoreErrorCode::Rejected, "Legacy identity proof has no matching original adoption witness");
    if (row.text(0) != proof.path)
        fail(CoreErrorCode::Rejected, "Legacy identity proof path disagrees with original adoption witness");
    const RowId witnessBytes = row.integer(5);
    const RowId witnessMtime = row.integer(6);
    const RowId witnessMtimeNs = row.integer(7);
    const RowId witnessDuration = row.integer(8);
    if (witnessBytes <= 0 || witnessMtimeNs < 0 || witnessMtimeNs >= 1000000000 || witnessDuration < 0)
        fail(CoreErrorCode::Rejected, "Original legacy adoption witness row is invalid");
    const auto expectedWitness = readNativeCapture(
        row, 1, {witnessBytes, witnessMtime, static_cast<int>(witnessMtimeNs)});
    if (!expectedWitness || !scanWitnessMatchesPersisted(*expectedWitness, proof.witness))
        fail(CoreErrorCode::Rejected, "Legacy identity proof witness disagrees with original adoption witness");
    if (proof.witnessDurationMs != witnessDuration)
        fail(CoreErrorCode::Rejected, "Legacy identity proof duration disagrees with original adoption witness");
    row.reset();
}

void verifyLegacyProofLocationAndDisk(Query &rootInfo, const std::vector<std::string> &enabledRoots,
    const LegacyIdentityLinkProof &proof)
{
    if (!pathWithinRoots(proof.path, enabledRoots))
        fail(CoreErrorCode::StaleRevision, "Legacy identity file is no longer under an enabled library root");
    if (!scanWitnessMatchesPersisted(proof.witness, directDiskWitness(proof.path)))
        fail(CoreErrorCode::StaleRevision, "Legacy identity media witness changed before commit");
    rootInfo.reset();
    rootInfo.bindText(1, proof.scannerFile);
    if (!rootInfo.next())
        fail(CoreErrorCode::StaleRevision, "Legacy identity scanner placement vanished before commit");
    const std::string rootPath(rootInfo.text(0));
    const std::string_view rootDev = rootInfo.null(1) ? std::string_view{} : rootInfo.text(1);
    const std::string_view rootIno = rootInfo.null(2) ? std::string_view{} : rootInfo.text(2);
    if (!directRootMatches(rootPath, rootDev, rootIno))
        fail(CoreErrorCode::StaleRevision, "Legacy identity scan root changed before commit");
    rootInfo.reset();
}

CoreCommandOutcome admitLegacyIdentityReconciliation(const Database &db, const ReconcileLegacyIdentities &command,
    const LegacyReconciliationContext *context, const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    if (!context)
        fail(CoreErrorCode::Rejected, "Legacy identity reconciliation requires an adopted generation");
    if (command.enabledRoots.empty() || command.enabledRoots.size() > maxBindingRoots
        || command.links.empty() || command.links.size() > CatalogueBatch::maxRecords || command.at < 0)
        fail(CoreErrorCode::Rejected, "Invalid legacy identity reconciliation batch");
    for (const auto &root : command.enabledRoots) checkScanPath(root, true);
    {
        const auto initialRootsLock = StorePaths::lockLibraryRoots(context->rootsDbPath);
        verifyLiveEnabledRoots(context->rootsDbPath, command);
    }

    const auto witnessDb = openOriginalAdoptionWitness(context->witnessDbPath);
    const Transaction witnessSnapshot(*witnessDb, false);
    validateOriginalAdoptionWitnessSchema(*witnessDb);

    Query witnessQuery(*witnessDb, originalAdoptionWitnessSql);
    Query rootInfoQuery(db, legacyProofRootInfoSql);
    Query legacyFile(db, R"(SELECT r.body,
                EXISTS(SELECT 1 FROM ops_file_placement p WHERE p.file_rid=e.rid)
            FROM identity i JOIN entity e ON e.rid=i.rid JOIN record r ON r.rid=e.rid
            WHERE i.public_id=?1 AND e.kind='file')");
    Query capture(db, R"(SELECT r.absolute_path,p.relative_path,p.present,p.pending,
                c.recording,c.evidence,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds,
                c.comparable,c.archive_size,
                w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,
                NOT EXISTS(SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root),
                NOT EXISTS(SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version),
                (c.byte_size=p.byte_size AND c.mtime_seconds=p.mtime_seconds AND c.mtime_nanoseconds IS p.mtime_nanoseconds)
            FROM identity i
            JOIN ops_file_placement p ON p.file_rid=i.rid
            JOIN ops_file_root r ON r.root=p.root
            JOIN ops_file_capture c ON c.file_rid=p.file_rid
            JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            WHERE i.public_id=?1)");
    Query captureEvidenceQuery(db, R"(SELECT 1 FROM identity i JOIN evidence e ON e.rid=i.rid WHERE i.public_id=?1)");

    const auto installation = readInstallation(db);
    GraphBudget budget(cancelled);
    std::set<std::pair<std::string, std::string>> plannedPairs;
    std::vector<Bytes> bodies;
    std::vector<std::string> linkIds;
    bodies.reserve(command.links.size());
    linkIds.reserve(command.links.size());

    for (const auto &proof : command.links) {
        checkCancelled(cancelled);
        checkIdentity(proof.legacyFile, "file");
        checkIdentity(proof.legacyRecording, "recording");
        checkIdentity(proof.scannerFile, "file");
        checkIdentity(proof.scannerRecording, "recording");
        checkIdentity(proof.captureEvidence, "evidence");
        checkScanPath(proof.path, true);
        if (proof.legacyFile == proof.scannerFile || proof.legacyRecording == proof.scannerRecording
            || !proof.witness.signature.mtimeNanoseconds)
            fail(CoreErrorCode::Rejected, "Invalid legacy identity link proof");

        verifyOriginalAdoptionWitnessRow(witnessQuery, proof);
        verifyLegacyProofLocationAndDisk(rootInfoQuery, command.enabledRoots, proof);

        // Verify the unmanaged bridged legacy file, its locator, and its accepted binding.
        legacyFile.reset();
        legacyFile.bindText(1, proof.legacyFile);
        if (!legacyFile.next() || legacyFile.integer(1) != 0
            || textMember(decodeRecord(legacyFile.bytes(0)), "locator") != localFileLocator(proof.path))
            fail(CoreErrorCode::StaleRevision, "Legacy file locator or placement changed");
        legacyFile.reset();
        const auto legacyBinding = readLinkHeads(db, {proof.legacyFile, "file-of", EntityTarget{proof.legacyRecording}}, {});
        if (legacyBinding.state != LinkState::Accepted || legacyBinding.negative)
            fail(CoreErrorCode::StaleRevision, "Legacy file binding is no longer accepted");

        // Verify the current scanner placement, capture evidence, native witness, and binding.
        capture.reset();
        capture.bindText(1, proof.scannerFile);
        if (!capture.next() || !capture.integer(2) || capture.integer(3) || !capture.integer(15)
            || !capture.integer(16) || !capture.integer(17) || capture.integer(10) <= 0)
            fail(CoreErrorCode::StaleRevision, "Scanner file placement or capture is not current");
        std::string placedPath(capture.text(0));
        if (placedPath != "/") placedPath += '/';
        placedPath += capture.text(1);
        if (placedPath != proof.path || capture.text(4) != proof.scannerRecording || capture.text(5) != proof.captureEvidence)
            fail(CoreErrorCode::StaleRevision, "Scanner capture no longer matches reconciliation proof");
        const auto capturedWitness = readNativeCapture(capture, 11,
            {capture.integer(6), capture.integer(7), static_cast<int>(capture.integer(8))});
        if (!capturedWitness || !scanWitnessMatchesPersisted(*capturedWitness, proof.witness))
            fail(CoreErrorCode::StaleRevision, "Scanner capture witness no longer matches disk");
        if (proof.witnessDurationMs > 0) {
            const auto comparable = capture.bytes(9);
            const auto measurements = comparable.empty() ? Value{} : decodeRecord(comparable);
            const auto *duration = get<std::uint64_t>(member(measurements, "duration"));
            const RowId captureDuration = duration ? static_cast<RowId>(*duration) : 0;
            if (captureDuration <= 0
                || std::max<RowId>(proof.witnessDurationMs, captureDuration)
                    - std::min<RowId>(proof.witnessDurationMs, captureDuration) > 50)
                fail(CoreErrorCode::StaleRevision, "Scanner capture duration disagrees with adoption witness");
        }
        capture.reset();
        const auto scannerBinding = readLinkHeads(db, {proof.scannerFile, "file-of", EntityTarget{proof.scannerRecording}}, {});
        if (scannerBinding.state != LinkState::Accepted || scannerBinding.negative)
            fail(CoreErrorCode::StaleRevision, "Scanner file binding is no longer accepted");
        captureEvidenceQuery.reset();
        captureEvidenceQuery.bindText(1, proof.captureEvidence);
        if (!captureEvidenceQuery.next())
            fail(CoreErrorCode::StaleRevision, "Scanner capture evidence is missing");
        captureEvidenceQuery.reset();

        // Ensure neither recording pair is already linked nor has any standing head
        // (including candidate, rejected, retracted, or conflicted) in either direction.
        const auto [first, second] = std::minmax(proof.scannerRecording, proof.legacyRecording);
        if (!plannedPairs.emplace(first, second).second)
            fail(CoreErrorCode::Rejected, "Duplicate recording pair in legacy identity batch");
        const auto group = readCanonical(db, AliasRelation::SameAs, first, GraphTrust{}, budget);
        if (std::ranges::binary_search(group.members, second))
            fail(CoreErrorCode::StaleRevision, "Legacy identity pair is already unified");
        const auto forward = readLinkHeads(db, {first, "same-as", EntityTarget{second}}, {});
        const auto reverse = readLinkHeads(db, {second, "same-as", EntityTarget{first}}, {});
        if (!forward.heads.ids.empty() || forward.negative || forward.state != LinkState::Inactive
            || !reverse.heads.ids.empty() || reverse.negative || reverse.state != LinkState::Inactive)
            fail(CoreErrorCode::StaleRevision, "Standing same-as link heads block legacy identity reconciliation");

        const auto linkId = mintUnused(db, "link");
        auto body = object();
        for (const auto &[field, value] : {std::pair{"id", std::string_view(linkId)},
                 {"origin", std::string_view(installation.writerOrigin)},
                 {"from", std::string_view(first)},
                 {"to", std::string_view(second)},
                 {"relation", std::string_view("same-as")},
                 {"rule", legacyAdoptionIdentityRule},
                 {"state", std::string_view("accepted")}}) {
            setMember(body, field, stringValue(value));
        }
        setMember(body, "at", Value{static_cast<std::uint64_t>(command.at)});
        setMember(body, "supersedes", Value{Value::Array{}});
        Value::Array cites;
        cites.push_back(stringValue(proof.captureEvidence));
        setMember(body, "cites", Value{std::move(cites)});
        checkRecordShape(Link, body, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Link, body);
        bodies.push_back(encodeRecord(body));
        linkIds.push_back(linkId);
    }

    std::vector<CatalogueRecord> records;
    records.reserve(bodies.size());
    for (const auto &raw : bodies) records.push_back({Link, raw});
    commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);

    for (const auto &[first, second] : plannedPairs) {
        const auto heads = readLinkHeads(db, {first, "same-as", EntityTarget{second}}, {});
        const auto unified = readCanonical(db, AliasRelation::SameAs, first, GraphTrust{}, budget);
        if (heads.state != LinkState::Accepted || heads.negative
            || !std::ranges::binary_search(unified.members, second))
            fail(CoreErrorCode::StaleRevision, "Admitted legacy identity link did not unify recordings");
    }
    return {commit.frontier, commit.changed, false, std::move(linkIds)};
}

bool reachesReceipt(const Database &db, const EditGroup &group, const std::vector<std::string> &ids,
    GraphBudget &budget)
{
    for (const auto &id : ids) {
        budget.step();
        Query key(db, R"(SELECT l.public_id,s.public_id FROM identity i
            JOIN annotation a ON a.rid=i.rid JOIN annotation_key k ON k.k=a.k
            JOIN identity l ON l.rid=k.listener_rid JOIN identity s ON s.rid=k.subject_rid
            WHERE i.public_id=?1)", id);
        if (!key.next()) fail(CoreErrorCode::Storage, "Core edit receipt is missing its revision");
        if (group.reaches(key.text(0), key.text(1))) return true;
    }
    return false;
}

CoreCommandOutcome admitAdHocLocalFile(const Database &db, const AdmitAdHocLocalFile &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    checkCancelled(cancelled);
    checkScanPath(command.nativePath, true);
    if (!command.witness.signature.mtimeNanoseconds
        || command.witness.signature.size <= 0
        || *command.witness.signature.mtimeNanoseconds < 0
        || *command.witness.signature.mtimeNanoseconds >= 1000000000
        || command.witness.ctimeNanoseconds < 0
        || command.witness.ctimeNanoseconds >= 1000000000)
        fail(CoreErrorCode::Rejected, "Invalid ad-hoc file witness");

    const auto &tags = command.tags;
    constexpr std::size_t maxArchiveBytes = 256 * 1024;
    if (!native::isValidUtf8(tags.path) || !native::isValidUtf8(tags.codec)
        || tags.path != command.nativePath
        || tags.size != command.witness.signature.size
        || tags.modified != command.witness.signature.mtimeSeconds
        || tags.duration < 0
        || (tags.sampleRate <= 0 && tags.channels <= 0)
        || tags.archiveSize < 0
        || tags.archive.size() > maxArchiveBytes
        || tags.archiveSize > static_cast<std::int64_t>(maxArchiveBytes)
        || tags.archive.empty() != (tags.archiveSize == 0))
        fail(CoreErrorCode::Rejected, "Invalid ad-hoc file tag capture");

    const auto prepared = scanner::prepareFileObservation(tags);
    if (!prepared) fail(CoreErrorCode::Rejected, "Invalid ad-hoc file observation");

    verifyAdHocDiskWitness(command.nativePath, command.witness, false);
    const auto observedContent = binding::readAdHocContentProof(command.nativePath, command.witness);
    if (command.content && (!observedContent || *command.content != *observedContent))
        fail(CoreErrorCode::StaleRevision, "Ad-hoc file content proof does not match disk");
    const auto effectiveContent = command.content ? command.content : observedContent;

    const auto installation = readInstallation(db);
    GraphBudget budget(cancelled);

    if (command.enabledRoots) {
        if (command.enabledRoots->size() > maxBindingRoots)
            fail(CoreErrorCode::Rejected, "Invalid enabled roots for ad-hoc file admission");
        for (const auto &root : *command.enabledRoots) checkScanPath(root, true);
    }
    const bool allowManagedDedup = !command.enabledRoots
        || pathWithinRoots(command.nativePath, *command.enabledRoots);

    // Prefer an already captured, available managed placement at this path
    // when the path is within the currently enabled library roots.
    const std::string_view nativeView(command.nativePath);
    for (auto slash = allowManagedDedup ? nativeView.rfind('/') : nativeView.npos; slash != nativeView.npos;
         slash = slash ? nativeView.rfind('/', slash - 1) : nativeView.npos) {
        checkCancelled(cancelled);
        Query managed(db, std::string(R"(SELECT i.public_id,p.version,p.byte_size,p.mtime_seconds,p.mtime_nanoseconds,
            w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,c.recording,c.evidence
            FROM ops_file_root r
            CROSS JOIN ops_file_placement p ON p.root=r.root
            JOIN identity i ON i.rid=p.file_rid
            JOIN ops_file_capture c ON c.file_rid=p.file_rid AND )") + std::string(currentCapture) + R"(
            LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            WHERE r.absolute_path=?1 AND p.relative_path=?2 AND p.present=1
                AND NOT EXISTS (SELECT 1 FROM ops_file_failure f WHERE f.file_rid=p.file_rid AND f.version=p.version)
                AND NOT EXISTS (SELECT 1 FROM ops_file_root_unavailable u WHERE u.root=r.root))",
            nativeView.substr(0, slash ? slash : 1), nativeView.substr(slash + 1));
        if (!managed.next()) continue;
        if (managed.integer(2) != command.witness.signature.size
            || managed.integer(3) != command.witness.signature.mtimeSeconds
            || (!managed.null(4) && managed.integer(4) != *command.witness.signature.mtimeNanoseconds))
            continue;
        if (const auto stored = storedFileWitness(managed, 5, command.witness.signature);
            stored && !scanWitnessMatchesPersisted(*stored, command.witness))
            continue;
        const std::string recording(managed.text(9));
        const auto canonical = readCanonical(db, AliasRelation::SameAs, recording, GraphTrust{}, budget);
        commit.frontier = installation.frontier;
        commit.changed = false;
        CoreCommandOutcome outcome{installation.frontier, false, false, {}};
        outcome.adHocFile = AdHocFileAdmission{
            std::string(managed.text(0)), managed.integer(1), recording, canonical.canonical,
            std::string(managed.text(10)), true, command.witness};
        return outcome;
    }

    RowId nextVersion = 1;
    bool replacingExisting = false;
    {
        Query existing(db, R"(SELECT a.file_rid,i.public_id,a.version,a.byte_size,a.mtime_seconds,a.mtime_nanoseconds,
            a.file_device,a.file_inode,a.ctime_seconds,a.ctime_nanoseconds,a.recording,a.evidence
            FROM ops_adhoc_file a JOIN identity i ON i.rid=a.file_rid WHERE a.native_path=?1)", command.nativePath);
        if (existing.next()) {
            const ScanFileSignature storedSig{existing.integer(3), existing.integer(4), static_cast<int>(existing.integer(5))};
            const auto storedWitness = storedFileWitness(existing, 6, storedSig);
            if (storedWitness && scanWitnessMatchesPersisted(*storedWitness, command.witness)) {
                const std::string recording(existing.text(10));
                const auto canonical = readCanonical(db, AliasRelation::SameAs, recording, GraphTrust{}, budget);
                commit.frontier = installation.frontier;
                commit.changed = false;
                CoreCommandOutcome outcome{installation.frontier, false, false, {}};
                outcome.adHocFile = AdHocFileAdmission{
                    std::string(existing.text(1)), existing.integer(2), recording, canonical.canonical,
                    std::string(existing.text(11)), false, command.witness};
                return outcome;
            }
            const RowId oldVersion = existing.integer(2);
            if (oldVersion == std::numeric_limits<RowId>::max())
                fail(CoreErrorCode::ResourceRefused, "Ad-hoc file version exhausted");
            nextVersion = oldVersion + 1;
            replacingExisting = true;
        }
    }

    const auto mintSubject = [&](std::string_view kind) {
        return scanner::FileSubjectIds{mintUnused(db, kind), mintUnused(db, "evidence")};
    };
    const auto mintCredits = [&](const scanner::PreparedFileObservation::CreditList &list) {
        std::vector<std::optional<scanner::FileArtistIds>> bound;
        if (list.credits.empty() || list.unusableNames) return bound;
        bound.reserve(list.credits.size());
        for (std::size_t i = 0; i < list.credits.size(); ++i) {
            bound.emplace_back(scanner::FileArtistIds{
                mintUnused(db, "artist"),
                i == 0 && list.statedIdentifier ? mintUnused(db, "evidence") : std::string()});
        }
        return bound;
    };

    scanner::FileObservationIds ids;
    ids.file = mintUnused(db, "file");
    ids.origin = installation.writerOrigin;
    ids.at = std::max<std::int64_t>(0, nowEpochMilliseconds());
    ids.recording = mintSubject("recording");
    if (prepared->releaseFields()) ids.release = mintSubject("release");
    if (prepared->trackFields()) ids.releaseTrack = mintSubject("track");
    if (prepared->releaseGroupFields()) ids.releaseGroup = mintSubject("release_group");
    if (prepared->workFields()) ids.work = mintSubject("work");
    ids.performers = mintCredits(prepared->performers());
    if (ids.release) ids.albumArtists = mintCredits(prepared->albumArtists());

    auto batch = prepared->materialize(ids);
    if (!batch) fail(CoreErrorCode::Rejected, "Unable to materialize ad-hoc file observation");

    for (auto &record : batch->records) {
        if (record.kind != RecordKind::File) continue;
        auto fileBody = decodeRecord(record.body);
        setMember(fileBody, "locator", stringValue(localFileLocator(command.nativePath)));
        checkRecordShape(File, fileBody, batch->carrier, batch->profile);
        checkSemanticRecord(File, fileBody);
        record.body = encodeRecord(fileBody);
        break;
    }

    const auto appendLink = [&](std::string_view from, std::string_view relation, std::string_view to) {
        auto link = object();
        setMember(link, "id", stringValue(mintUnused(db, "link")));
        setMember(link, "origin", stringValue(ids.origin));
        setMember(link, "from", stringValue(from));
        setMember(link, "relation", stringValue(relation));
        setMember(link, "to", stringValue(to));
        setMember(link, "state", stringValue("accepted"));
        setMember(link, "at", signedInteger(ids.at));
        setMember(link, "supersedes", Value{Value::Array{}});
        checkRecordShape(Link, link, batch->carrier, batch->profile);
        checkSemanticRecord(Link, link);
        batch->records.push_back({Link, encodeRecord(link)});
    };
    appendLink(ids.file, "file-of", ids.recording.subject);
    if (ids.releaseTrack) {
        appendLink(ids.file, "file-of", ids.releaseTrack->subject);
        appendLink(ids.releaseTrack->subject, "plays-recording", ids.recording.subject);
    }

    std::vector<std::string> retiredFiles;
    std::optional<RetiredAdHocFile> retired;
    if (replacingExisting)
        retired = retireAdHocFileAtPath(db, *batch, ids.origin, ids.at, command.nativePath, retiredFiles);
    if (retired && effectiveContent
        && adHocContentMatches(*retired, *effectiveContent, tags.duration, command.nativePath)) {
        appendAdHocSameAsLink(db, *batch, ids.origin, ids.at, retired->recording, ids.recording.subject,
            binding::adHocContentContinuityRule, retired->evidence, ids.recording.evidence);
    }

    auto evidenceBySubject = object();
    for (const auto &record : batch->records) {
        if (record.kind == RecordKind::Evidence) {
            const auto body = decodeRecord(record.body);
            setMember(evidenceBySubject, textMember(body, "subject"), stringValue(textMember(body, "id")));
        }
    }
    const auto references = encodeRecord(evidenceBySubject);

    commit = acceptBatch(db, *batch, cancelled);
    const auto fileRid = identityRow(db, ids.file);
    if (!fileRid) fail(CoreErrorCode::Storage, "Missing admitted ad-hoc file identity");
    const ByteView archiveBytes(tags.archive.data(), tags.archive.size());
    write(db, R"(INSERT INTO ops_adhoc_file(
            file_rid,native_path,version,byte_size,mtime_seconds,mtime_nanoseconds,
            file_device,file_inode,ctime_seconds,ctime_nanoseconds,
            recording,evidence,duration_ms,archive,archive_size,subject_evidence)
        VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16))",
        *fileRid, command.nativePath, nextVersion, command.witness.signature.size,
        command.witness.signature.mtimeSeconds, static_cast<RowId>(*command.witness.signature.mtimeNanoseconds),
        std::to_string(command.witness.device), std::to_string(command.witness.inode),
        command.witness.ctimeSeconds, static_cast<RowId>(command.witness.ctimeNanoseconds),
        ids.recording.subject, ids.recording.evidence, static_cast<RowId>(tags.duration),
        archiveBytes, static_cast<RowId>(tags.archiveSize), ByteView(references));
    if (effectiveContent && Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_content'").next()) {
        const auto &audio = effectiveContent->audio;
        write(db, R"(INSERT INTO ops_adhoc_content(
                file_rid,whole,audio_basis,audio_digest,rate,frames,channels,bit_depth)
            VALUES(?1,?2,?3,?4,?5,?6,?7,?8))",
            *fileRid, effectiveContent->whole,
            audio ? std::optional<std::string>(binding::audioBasisName(audio->basis)) : std::nullopt,
            audio ? std::optional<std::string>(audio->sha256) : std::nullopt,
            audio ? std::optional<RowId>(audio->sampleRate) : std::nullopt,
            audio ? std::optional<RowId>(static_cast<RowId>(audio->frames)) : std::nullopt,
            audio ? std::optional<RowId>(audio->channels) : std::nullopt,
            audio ? std::optional<RowId>(audio->bitDepth) : std::nullopt);
    }
    for (auto &retiredId : retiredFiles) commit.changedLocalFiles.push_back(std::move(retiredId));
    commit.changedLocalFiles.push_back(ids.file);

    const auto canonical = readCanonical(db, AliasRelation::SameAs, ids.recording.subject, GraphTrust{}, budget);
    CoreCommandOutcome outcome{commit.frontier, true, false, {}};
    outcome.adHocFile = AdHocFileAdmission{
        ids.file, nextVersion, ids.recording.subject, canonical.canonical,
        ids.recording.evidence, false, command.witness};
    return outcome;
}

CoreCommandOutcome admitFileChromaprint(const Database &db, const AdmitFileChromaprint &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    checkIdentity(command.file, "file");
    if (!command.witness.signature.mtimeNanoseconds || command.algorithm != 2 || command.durationMs == 0
        || command.at < 0 || command.fingerprint.size() < 4 || command.fingerprint.size() % 4 != 0
        || command.fingerprint.size() > 64 * 1024)
        fail(CoreErrorCode::Rejected, "Invalid chromaprint evidence command");

    RowId fileRid = 0;
    std::string nativePath;
    {
        Query managed(db, R"(SELECT i.rid, r.absolute_path, p.relative_path, c.observed_at IS 0,
                w.file_device,w.file_inode,w.ctime_seconds,w.ctime_nanoseconds,c.byte_size,c.mtime_seconds,c.mtime_nanoseconds
            FROM identity i
            JOIN ops_file_placement p ON p.file_rid=i.rid
            JOIN ops_file_root r ON r.root=p.root
            LEFT JOIN ops_file_capture c ON c.file_rid=p.file_rid
            LEFT JOIN ops_binding_content w ON w.file_rid=c.file_rid AND w.version=c.version
            WHERE i.public_id=?1 AND p.present=1)", command.file);
        if (managed.next()) {
            const auto captured = readNativeCapture(managed, 4,
                {managed.integer(8), managed.integer(9), static_cast<int>(managed.integer(10))});
            if (managed.integer(3) || (captured && !scanWitnessMatchesPersisted(*captured, command.witness)))
                fail(CoreErrorCode::StaleRevision, "A scan has not read this version of the audio file");
            fileRid = managed.integer(0);
            nativePath = std::string(managed.text(1));
            const auto rel = managed.text(2);
            if (!rel.empty()) {
                if (!nativePath.empty() && nativePath.back() != '/') nativePath.push_back('/');
                nativePath.append(rel);
            }
        }
    }
    if (fileRid == 0 && Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_file'").next()) {
        Query adHoc(db, R"(SELECT i.rid, a.native_path
            FROM identity i
            JOIN ops_adhoc_file a ON a.file_rid=i.rid
            WHERE i.public_id=?1)", command.file);
        if (adHoc.next()) {
            fileRid = adHoc.integer(0);
            nativePath = std::string(adHoc.text(1));
        }
    }
    if (fileRid == 0 || nativePath.empty())
        fail(CoreErrorCode::Unheld, "File is not an active local file");

    {
        const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
        const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, nativePath.c_str(), &how, sizeof how));
        if (fd < 0) {
            if (errno == ELOOP) fail(CoreErrorCode::UnsafePath, "Audio file path uses a symbolic link");
            fail(CoreErrorCode::StaleRevision, "Audio file is unavailable on disk");
        }
        struct stat info{};
        const auto live = ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
        ::close(fd);
        if (!live || *live != command.witness)
            fail(CoreErrorCode::StaleRevision, "Audio file witness changed before chromaprint admission");
    }

    {
        Query existing(db, R"(SELECT i.public_id, r.body
            FROM evidence e
            JOIN identity i ON i.rid=e.rid
            JOIN record r ON r.rid=e.rid
            WHERE e.subject_rid=?1 AND e.kind='chromaprint/1'
            ORDER BY e.rid DESC)", fileRid);
        while (existing.next()) {
            checkCancelled(cancelled);
            const auto body = decodeRecord(existing.bytes(1), CatalogueBatch::maxRecordBytes);
            const auto *val = member(body, "value");
            const auto *alg = get<std::uint64_t>(member(val, "algorithm"));
            const auto *dur = get<std::uint64_t>(member(val, "duration_ms"));
            const auto *fp = get<Bytes>(member(val, "fingerprint"));
            if (alg && *alg == command.algorithm && dur && *dur == command.durationMs
                && fp && *fp == command.fingerprint) {
                const std::string existingId(existing.text(0));
                if (const auto existingRid = identityRow(db, existingId)) {
                    upsertChromaprintIndex(db, fileRid, *existingRid, command.algorithm, command.durationMs,
                        ByteView(command.fingerprint));
                }
                CoreCommandOutcome outcome{readInstallation(db).frontier, false, false, {}};
                outcome.evidenceId = existingId;
                return outcome;
            }
        }
    }

    const auto installation = readInstallation(db);
    const auto evidenceId = mintUnused(db, "evidence");
    const auto atMs = command.at > 0
        ? command.at
        : std::max<std::int64_t>(0, nowEpochMilliseconds());
    auto value = object();
    setMember(value, "algorithm", Value{static_cast<std::uint64_t>(command.algorithm)});
    setMember(value, "duration_ms", Value{command.durationMs});
    setMember(value, "fingerprint", Value{command.fingerprint});

    auto body = object();
    setMember(body, "id", stringValue(evidenceId));
    setMember(body, "subject", stringValue(command.file));
    setMember(body, "kind", stringValue("chromaprint/1"));
    setMember(body, "method", stringValue("derived"));
    setMember(body, "at", signedInteger(atMs));
    setMember(body, "origin", stringValue(installation.writerOrigin));
    setMember(body, "attribution", object());
    setMember(body, "value", std::move(value));
    checkRecordShape(Evidence, body, Carrier::Mlb, ValueProfile::Muzaiten);
    checkSemanticRecord(Evidence, body);
    const auto encoded = encodeRecord(body);
    const std::array<CatalogueRecord, 1> records{{{Evidence, encoded}}};
    commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    if (const auto evRid = identityRow(db, evidenceId)) {
        upsertChromaprintIndex(db, fileRid, *evRid, command.algorithm, command.durationMs,
            ByteView(command.fingerprint));
    }
    CoreCommandOutcome outcome{commit.frontier, commit.changed, false, {}};
    outcome.evidenceId = evidenceId;
    return outcome;
}

struct ActiveLocalFileInfo {
    RowId fileRid = 0;
    std::string recording;
};

std::optional<ActiveLocalFileInfo> lookupActiveLocalFile(const Database &db, std::string_view fileId)
{
    Query managed(db, R"(SELECT i.rid, c.recording
        FROM identity i
        JOIN ops_file_placement p ON p.file_rid=i.rid
        JOIN ops_file_capture c ON c.file_rid=p.file_rid AND c.version=p.version
        WHERE i.public_id=?1 AND p.present=1)", fileId);
    if (managed.next()) {
        return ActiveLocalFileInfo{managed.integer(0), std::string(managed.text(1))};
    }
    if (Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_file'").next()) {
        Query adHoc(db, R"(SELECT i.rid, a.recording
            FROM identity i
            JOIN ops_adhoc_file a ON a.file_rid=i.rid
            WHERE i.public_id=?1)", fileId);
        if (adHoc.next()) {
            return ActiveLocalFileInfo{adHoc.integer(0), std::string(adHoc.text(1))};
        }
    }
    return std::nullopt;
}

struct StoredChromaprintProof {
    std::uint64_t durationMs = 0;
    std::size_t frameCount = 0;
};

std::optional<StoredChromaprintProof> verifyChromaprintEvidence(
    const Database &db, RowId fileRid, std::string_view evidenceId)
{
    Query row(db, R"(SELECT r.body FROM identity i
        JOIN evidence e ON e.rid=i.rid
        JOIN record r ON r.rid=e.rid
        WHERE i.public_id=?1 AND e.subject_rid=?2 AND e.kind='chromaprint/1')", evidenceId, fileRid);
    if (!row.next()) return std::nullopt;
    const auto body = decodeRecord(row.bytes(0), CatalogueBatch::maxRecordBytes);
    const auto *val = member(body, "value");
    const auto *dur = get<std::uint64_t>(member(val, "duration_ms"));
    const auto *fp = get<Bytes>(member(val, "fingerprint"));
    if (!dur || *dur == 0 || !fp || fp->size() < 4 || fp->size() % 4 != 0) return std::nullopt;
    return StoredChromaprintProof{*dur, fp->size() / 4};
}

std::string normalizeComparisonText(std::string_view input)
{
    return GenreTags::folded(input);
}

struct RecordingGuardMetadata {
    std::string title;
    std::string performer;
    std::set<std::string> mbids;
    std::set<std::string> isrcs;
};

RecordingGuardMetadata readRecordingGuardMetadata(const Database &db, std::string_view recordingId, GraphBudget &budget)
{
    RecordingGuardMetadata meta;
    const auto group = readCanonical(db, AliasRelation::SameAs, recordingId, GraphTrust{}, budget);
    for (const auto &memberId : group.members) {
        const auto rid = identityRow(db, memberId);
        if (!rid) continue;
        Query ids(db, R"(SELECT k.to_term FROM link_key k
            WHERE k.from_rid=?1 AND k.relation='identified-by' AND k.state=3 AND k.to_term IS NOT NULL)", *rid);
        while (ids.next()) {
            const auto term = ids.text(0);
            if (term.starts_with("musicbrainz-recording:")) meta.mbids.emplace(term);
            else if (term.starts_with("isrc:")) meta.isrcs.emplace(term);
        }
        if (meta.title.empty() || meta.performer.empty()) {
            Query ev(db, R"(SELECT r.body FROM evidence e JOIN record r ON r.rid=e.rid
                WHERE e.subject_rid=?1 AND e.kind IN ('private-metadata/1','catalogue-metadata/1')
                ORDER BY e.rid DESC LIMIT 4)", *rid);
            while (ev.next() && (meta.title.empty() || meta.performer.empty())) {
                const auto body = decodeRecord(ev.bytes(0), CatalogueBatch::maxRecordBytes);
                const auto *fields = member(member(body, "value"), "fields");
                if (!fields) continue;
                if (meta.title.empty()) {
                    const auto title = textMember(*fields, "title");
                    if (!title.empty()) meta.title = normalizeComparisonText(title);
                }
                if (meta.performer.empty()) {
                    for (const auto &credit : items(member(fields, "credits"))) {
                        const auto name = textMember(credit, "name");
                        if (!name.empty()) {
                            meta.performer = normalizeComparisonText(name);
                            break;
                        }
                    }
                    if (meta.performer.empty()) {
                        const auto *ext = member(member(member(body, "value"), "extensions"), "org.muzaiten.file-tags");
                        const auto *tags = member(ext, "tags");
                        for (const auto key : {"ARTIST", "ALBUMARTIST"}) {
                            for (const auto &entry : items(member(tags, key))) {
                                const auto name = asText(entry);
                                if (!name.empty()) {
                                    meta.performer = normalizeComparisonText(name);
                                    break;
                                }
                            }
                            if (!meta.performer.empty()) break;
                        }
                    }
                }
            }
        }
    }
    return meta;
}

bool disjointNonEmpty(const std::set<std::string> &left, const std::set<std::string> &right)
{
    if (left.empty() || right.empty()) return false;
    for (const auto &item : left) {
        if (right.contains(item)) return false;
    }
    return true;
}

std::optional<ActiveLocalFileInfo> lookupActiveAudioSubject(const Database &db, std::string_view subjectId)
{
    if (subjectId.starts_with("file_")) {
        return lookupActiveLocalFile(db, subjectId);
    }
    if (subjectId.starts_with("listing_")) {
        Query listing(db, R"(SELECT i.rid, COALESCE(
                (SELECT ri.public_id FROM link_key lk
                    JOIN identity ri ON ri.rid=lk.to_rid
                    WHERE lk.from_rid=i.rid AND lk.relation='listing-of' AND lk.state=3
                    LIMIT 1),
                '')
            FROM identity i WHERE i.public_id=?1)", subjectId);
        if (listing.next()) {
            const std::string rec(listing.text(1));
            if (!rec.empty()) return ActiveLocalFileInfo{listing.integer(0), rec};
        }
    }
    return std::nullopt;
}

CoreCommandOutcome admitAudioMatch(const Database &db, const AdmitAudioMatch &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    const auto checkAudioSubject = [](std::string_view id) {
        const auto parsed = TypeId::parse(id);
        if (parsed.prefix != "file" && parsed.prefix != "listing")
            fail(CoreErrorCode::Rejected, "Audio match subject must be a file or listing");
    };
    checkAudioSubject(command.subjectFile);
    checkAudioSubject(command.otherFile);
    checkIdentity(command.subjectFingerprintEvidence, "evidence");
    checkIdentity(command.otherFingerprintEvidence, "evidence");
    if (command.subjectFile == command.otherFile || command.score > 10000
        || command.overlapMs == 0 || command.at < 0 || !isKindName(command.method))
        fail(CoreErrorCode::Rejected, "Invalid audio match command");

    const auto subjectInfo = lookupActiveAudioSubject(db, command.subjectFile);
    const auto otherInfo = lookupActiveAudioSubject(db, command.otherFile);
    if (!subjectInfo || !otherInfo)
        fail(CoreErrorCode::Unheld, "Audio match subjects must be active local files or admitted listings");

    const auto subjectFp = verifyChromaprintEvidence(db, subjectInfo->fileRid, command.subjectFingerprintEvidence);
    const auto otherFp = verifyChromaprintEvidence(db, otherInfo->fileRid, command.otherFingerprintEvidence);
    if (!subjectFp || !otherFp)
        fail(CoreErrorCode::Rejected, "Audio match requires valid chromaprint/1 evidence on both files");

    const auto installation = readInstallation(db);
    const auto atMs = command.at > 0
        ? command.at
        : std::max<std::int64_t>(0, nowEpochMilliseconds());

    std::string evidenceId;
    bool needEvidence = true;
    {
        Query existing(db, R"(SELECT i.public_id, r.body
            FROM evidence e
            JOIN identity i ON i.rid=e.rid
            JOIN record r ON r.rid=e.rid
            WHERE e.subject_rid=?1 AND e.kind='audio-match/1'
            ORDER BY e.rid DESC)", subjectInfo->fileRid);
        while (existing.next()) {
            checkCancelled(cancelled);
            const auto body = decodeRecord(existing.bytes(1), CatalogueBatch::maxRecordBytes);
            const auto *val = member(body, "value");
            if (!val) continue;
            const auto other = textMember(*val, "other");
            const auto method = textMember(*val, "method");
            const auto *score = get<std::uint64_t>(member(val, "score"));
            const auto *overlap = get<std::uint64_t>(member(val, "overlap_ms"));
            std::int64_t offset = 0;
            bool hasOffset = false;
            if (const auto *pos = get<std::uint64_t>(member(val, "offset_ms"))) {
                offset = static_cast<std::int64_t>(*pos);
                hasOffset = true;
            } else if (const auto *neg = get<Negative>(member(val, "offset_ms"))) {
                offset = -static_cast<std::int64_t>(neg->argument) - 1;
                hasOffset = true;
            }
            if (other == command.otherFile && method == command.method
                && score && *score == command.score && overlap && *overlap == command.overlapMs
                && hasOffset && offset == command.offsetMs) {
                evidenceId = std::string(existing.text(0));
                needEvidence = false;
                break;
            }
        }
    }

    std::vector<Bytes> encodedRecords;
    std::vector<CatalogueRecord> records;
    if (needEvidence) {
        evidenceId = mintUnused(db, "evidence");
        auto val = object();
        setMember(val, "other", stringValue(command.otherFile));
        setMember(val, "method", stringValue(command.method));
        setMember(val, "score", Value{static_cast<std::uint64_t>(command.score)});
        setMember(val, "overlap_ms", Value{command.overlapMs});
        setMember(val, "offset_ms", signedInteger(command.offsetMs));

        auto body = object();
        setMember(body, "id", stringValue(evidenceId));
        setMember(body, "subject", stringValue(command.subjectFile));
        setMember(body, "kind", stringValue("audio-match/1"));
        setMember(body, "method", stringValue("derived"));
        setMember(body, "at", signedInteger(atMs));
        setMember(body, "origin", stringValue(installation.writerOrigin));
        setMember(body, "attribution", object());
        setMember(body, "value", std::move(val));
        checkRecordShape(Evidence, body, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Evidence, body);
        encodedRecords.push_back(encodeRecord(body));
    }

    const std::string recA = subjectInfo->recording;
    const std::string recB = otherInfo->recording;
    const auto [fromRec, toRec] = std::minmax(recA, recB);

    std::string disposition = "evidence-only";
    std::optional<std::string> linkId;
    if (recA == recB) {
        disposition = "already-unified";
    } else {
        GraphBudget budget(cancelled);
        const auto group = readCanonical(db, AliasRelation::SameAs, fromRec, GraphTrust{}, budget);
        if (std::ranges::binary_search(group.members, toRec)) {
            disposition = "already-unified";
        } else {
            const LinkKey key{fromRec, "same-as", EntityTarget{toRec}};
            // Joining two recordings joins their groups, so a decision against any
            // pair of their members stands.
            bool blocked = sameAsPairBlockedByStandingState(db, fromRec, toRec, budget, /*rejectCandidate=*/false);
            bool hasCandidate = false;
            std::vector<std::string> candidateParents;
            if (const auto keyRow = exactLinkKey(db, key)) {
                for (const auto &head : storedHeads(db, {Link, *keyRow}, budget)) {
                    // An accepted pair that is not unified waits on another decision.
                    if (head.state != "candidate") {
                        blocked = true;
                        break;
                    }
                    hasCandidate = true;
                    candidateParents.push_back(head.id);
                }
            }
            if (blocked) {
                disposition = "blocked";
            } else {
                const std::uint64_t shorterDur = std::min(subjectFp->durationMs, otherFp->durationMs);
                const std::uint64_t longerDur = std::max(subjectFp->durationMs, otherFp->durationMs);
                const bool durationClose = (longerDur - shorterDur) <= std::max<std::uint64_t>(3000, shorterDur / 50);

                constexpr double frameDurationMs = (4096.0 / 3.0) * 1000.0 / 11025.0;
                const std::size_t shorterFrames = std::min(subjectFp->frameCount, otherFp->frameCount);
                const auto expectedSpanMs = static_cast<std::uint64_t>(
                    static_cast<double>(shorterFrames) * frameDurationMs);
                const bool overlapStrong = command.overlapMs >= 3000
                    && command.overlapMs * 100 >= expectedSpanMs * 90;
                const bool offsetSmall = std::llabs(command.offsetMs) <= 1500;

                const auto metaA = readRecordingGuardMetadata(db, fromRec, budget);
                const auto metaB = readRecordingGuardMetadata(db, toRec, budget);
                const bool idConflict = disjointNonEmpty(metaA.mbids, metaB.mbids)
                    || disjointNonEmpty(metaA.isrcs, metaB.isrcs);
                const bool titleConflict = !metaA.title.empty() && !metaB.title.empty() && metaA.title != metaB.title;
                const bool performerConflict = !metaA.performer.empty() && !metaB.performer.empty()
                    && metaA.performer != metaB.performer;

                const bool highConfidence = command.allowAutoLink && command.score >= 9500
                    && durationClose && overlapStrong && offsetSmall
                    && !idConflict && !titleConflict && !performerConflict;
                const bool mediumCandidate = command.score >= 8500 && command.overlapMs >= 3000;

                if (highConfidence || (mediumCandidate && !hasCandidate)) {
                    const auto mintedLink = mintUnused(db, "link");
                    std::ranges::sort(candidateParents);
                    std::vector<std::string> cites{
                        evidenceId, command.subjectFingerprintEvidence, command.otherFingerprintEvidence};
                    std::ranges::sort(cites);
                    auto dup = std::ranges::unique(cites);
                    cites.erase(dup.begin(), dup.end());

                    auto link = object();
                    setMember(link, "id", stringValue(mintedLink));
                    setMember(link, "origin", stringValue(installation.writerOrigin));
                    setMember(link, "from", stringValue(fromRec));
                    setMember(link, "relation", stringValue("same-as"));
                    setMember(link, "to", stringValue(toRec));
                    setMember(link, "rule", stringValue(localAudioMatchRule));
                    setMember(link, "state", stringValue(highConfidence ? "accepted" : "candidate"));
                    setMember(link, "at", signedInteger(atMs));
                    setMember(link, "supersedes", idArray(highConfidence ? candidateParents : std::vector<std::string>{}));
                    setMember(link, "cites", idArray(cites));
                    checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
                    checkSemanticRecord(Link, link);
                    encodedRecords.push_back(encodeRecord(link));
                    linkId = mintedLink;
                    disposition = highConfidence ? "auto-accepted" : "candidate";
                } else if (mediumCandidate && hasCandidate) {
                    disposition = "candidate";
                }
            }
        }
    }

    records.reserve(encodedRecords.size());
    std::size_t idx = 0;
    if (needEvidence) {
        records.push_back({Evidence, encodedRecords[idx++]});
    }
    if (linkId) {
        records.push_back({Link, encodedRecords[idx++]});
    }

    if (!records.empty()) {
        commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    } else {
        commit = {installation.frontier, false, {}, {}};
    }

    CoreCommandOutcome outcome{commit.frontier, commit.changed, false, {}};
    if (linkId) outcome.revisions.push_back(*linkId);
    outcome.audioMatch = AudioMatchOutcome{evidenceId, linkId, disposition, fromRec, toRec};
    return outcome;
}

CoreCommandOutcome resolveAudioMatch(const Database &db, const ResolveAudioMatch &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    checkIdentity(command.recordingA, "recording");
    checkIdentity(command.recordingB, "recording");
    if (command.recordingA == command.recordingB || command.at < 0)
        fail(CoreErrorCode::Rejected, "Invalid audio match resolution");
    const auto [fromRec, toRec] = std::minmax(command.recordingA, command.recordingB);
    if (!identityRow(db, fromRec) || !identityRow(db, toRec))
        fail(CoreErrorCode::Unheld, "Recording is not held");

    GraphBudget budget(cancelled);
    const LinkKey key{fromRec, "same-as", EntityTarget{toRec}};
    std::vector<std::string> parents;
    bool hasAccepted = false;
    bool hasCandidate = false;
    if (const auto keyRow = exactLinkKey(db, key)) {
        for (const auto &head : storedHeads(db, {Link, *keyRow}, budget)) {
            parents.push_back(head.id);
            if (head.state == "accepted") hasAccepted = true;
            if (head.state == "candidate") hasCandidate = true;
        }
    }
    std::ranges::sort(parents);

    std::string_view nextState;
    switch (command.decision) {
    case ResolveAudioMatch::Decision::Accept:
        nextState = "accepted";
        break;
    case ResolveAudioMatch::Decision::Reject:
        if (!hasCandidate && parents.empty())
            fail(CoreErrorCode::Rejected, "No candidate audio match link to reject");
        nextState = "rejected";
        break;
    case ResolveAudioMatch::Decision::Retract:
        if (!hasAccepted)
            fail(CoreErrorCode::Rejected, "No accepted audio match link to retract");
        nextState = "retracted";
        break;
    }

    const auto installation = readInstallation(db);
    const auto linkId = mintUnused(db, "link");
    const auto atMs = command.at > 0
        ? command.at
        : std::max<std::int64_t>(0, nowEpochMilliseconds());
    auto link = object();
    setMember(link, "id", stringValue(linkId));
    setMember(link, "origin", stringValue(installation.writerOrigin));
    setMember(link, "from", stringValue(fromRec));
    setMember(link, "relation", stringValue("same-as"));
    setMember(link, "to", stringValue(toRec));
    setMember(link, "state", stringValue(nextState));
    setMember(link, "at", signedInteger(atMs));
    setMember(link, "supersedes", idArray(parents));
    checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
    checkSemanticRecord(Link, link);
    const auto encoded = encodeRecord(link);
    const std::array<CatalogueRecord, 1> records{{{Link, encoded}}};
    commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    return {commit.frontier, commit.changed, false, {linkId}};
}

bool isValidCanonicalUuid(std::string_view value)
{
    if (value.size() != 36 || value == "00000000-0000-0000-0000-000000000000") return false;
    for (std::size_t i = 0; i < value.size(); ++i) {
        const char ch = value[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-') return false;
        } else if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) {
            return false;
        }
    }
    return true;
}

CoreCommandOutcome admitAuthorityResolution(const Database &db, const AdmitAuthorityResolution &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    const auto normalizedReq = normalizeIdentifier(command.requested, false);
    if (!normalizedReq || *normalizedReq != command.requested
        || !command.requested.starts_with("musicbrainz-recording:") || command.at < 0) {
        fail(CoreErrorCode::Rejected, "Invalid MusicBrainz recording authority key");
    }
    const bool isSame = command.outcome == "same";
    const bool isRedirect = command.outcome == "redirect";
    const bool isNegative = command.outcome == "not-found" || command.outcome == "unavailable";
    if (!isSame && !isRedirect && !isNegative) {
        fail(CoreErrorCode::Rejected, "Invalid authority resolution outcome");
    }
    if (isSame) {
        if (!command.resolved || *command.resolved != command.requested) {
            fail(CoreErrorCode::Rejected, "Authority same outcome requires resolved == requested");
        }
    } else if (isRedirect) {
        if (!command.resolved || *command.resolved == command.requested) {
            fail(CoreErrorCode::Rejected, "Authority redirect outcome requires a distinct resolved key");
        }
        const auto normalizedRes = normalizeIdentifier(*command.resolved, false);
        if (!normalizedRes || *normalizedRes != *command.resolved
            || !command.resolved->starts_with("musicbrainz-recording:")) {
            fail(CoreErrorCode::Rejected, "Authority redirect target must be canonical in musicbrainz-recording");
        }
    } else if (command.resolved) {
        fail(CoreErrorCode::Rejected, "Authority negative outcome must omit resolved");
    }

    const auto installation = readInstallation(db);
    const auto atMs = command.at > 0
        ? command.at
        : std::max<std::int64_t>(0, nowEpochMilliseconds());
    const std::string requestedEntity = TypeId::forAuthorityRecord(command.requested).format();
    std::optional<std::string> resolvedEntity;
    if (isRedirect) {
        resolvedEntity = TypeId::forAuthorityRecord(*command.resolved).format();
    }

    GraphBudget budget(cancelled);
    std::vector<std::pair<RecordKind, Bytes>> pendingRecords;
    std::set<std::string> emittedEntities;

    const auto ensureRecordingEntity = [&](const std::string &entityId, const AuthorityRecordingMetadata *meta) {
        // A link can name the authority recording before any record holds it.
        if (Query(db, "SELECT 1 FROM identity i JOIN entity e USING(rid) WHERE i.public_id=?1", entityId).next()
            || !emittedEntities.insert(entityId).second) return;
        auto rec = object();
        setMember(rec, "id", stringValue(entityId));
        if (meta) {
            if (meta->title && !meta->title->empty()) {
                setMember(rec, "title", stringValue(*meta->title));
            }
            if (meta->durationMs && *meta->durationMs > 0) {
                setMember(rec, "duration_ms", Value{*meta->durationMs});
            }
        }
        checkRecordShape(Recording, rec, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Recording, rec);
        pendingRecords.emplace_back(Recording, encodeRecord(rec));
    };

    const auto ensureAuthorityEvidence = [&](const std::string &entityId, const std::string &reqKey,
        std::string_view outName, const std::optional<std::string> &resKey) -> std::string {
        if (const auto entityRid = identityRow(db, entityId)) {
            Query existing(db, R"(SELECT i.public_id, r.body FROM evidence e
                JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
                WHERE e.subject_rid=?1 AND e.kind='authority-resolution/1'
                ORDER BY e.rid DESC)", *entityRid);
            while (existing.next()) {
                checkCancelled(cancelled);
                const auto body = decodeRecord(existing.bytes(1), CatalogueBatch::maxRecordBytes);
                const auto *val = member(body, "value");
                if (!val) continue;
                if (textMember(*val, "requested") != reqKey || textMember(*val, "outcome") != outName) continue;
                const auto *existingRes = get<std::string>(member(val, "resolved"));
                if (resKey ? (existingRes && *existingRes == *resKey) : !existingRes) {
                    return std::string(existing.text(0));
                }
            }
        }
        const std::string evId = mintUnused(db, "evidence");
        auto val = object();
        setMember(val, "requested", stringValue(reqKey));
        setMember(val, "outcome", stringValue(outName));
        if (resKey) setMember(val, "resolved", stringValue(*resKey));

        auto attr = object();
        setMember(attr, "scope", stringValue("public"));
        setMember(attr, "key", stringValue(reqKey));

        auto body = object();
        setMember(body, "id", stringValue(evId));
        setMember(body, "subject", stringValue(entityId));
        setMember(body, "kind", stringValue("authority-resolution/1"));
        setMember(body, "method", stringValue("observed"));
        setMember(body, "at", signedInteger(atMs));
        setMember(body, "origin", stringValue(installation.writerOrigin));
        setMember(body, "attribution", std::move(attr));
        setMember(body, "value", std::move(val));
        checkRecordShape(Evidence, body, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Evidence, body);
        pendingRecords.emplace_back(Evidence, encodeRecord(body));
        return evId;
    };

    const auto ensureIdentifiedByLink = [&](const std::string &entityId, const std::string &targetKey,
        const std::string &citesEvidenceId) -> std::optional<std::string> {
        const LinkKey key{entityId, "identified-by", LiteralTarget{targetKey}};
        std::vector<std::string> parents;
        if (const auto keyRow = exactLinkKey(db, key)) {
            for (const auto &head : storedHeads(db, {Link, *keyRow}, budget)) {
                if (head.state == "accepted") return head.id;
                if (head.state == "rejected" || head.state == "retracted" || head.state == "disputed") {
                    return std::nullopt;
                }
                parents.push_back(head.id);
            }
        }
        std::ranges::sort(parents);
        const std::string linkId = mintUnused(db, "link");
        auto link = object();
        setMember(link, "id", stringValue(linkId));
        setMember(link, "origin", stringValue(installation.writerOrigin));
        setMember(link, "from", stringValue(entityId));
        setMember(link, "relation", stringValue("identified-by"));
        setMember(link, "to", stringValue(targetKey));
        setMember(link, "rule", stringValue(authorityResolverRule));
        setMember(link, "state", stringValue("accepted"));
        setMember(link, "at", signedInteger(atMs));
        setMember(link, "supersedes", idArray(parents));
        setMember(link, "cites", idArray(std::array{citesEvidenceId}));
        checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Link, link);
        pendingRecords.emplace_back(Link, encodeRecord(link));
        return linkId;
    };

    const auto ensureCatalogueMetadata = [&](const std::string &entityId, const std::string &targetKey,
        const AuthorityRecordingMetadata &meta) -> std::optional<std::string> {
        auto fields = object();
        if (meta.title && !meta.title->empty()) {
            setMember(fields, "title", stringValue(*meta.title));
        }
        if (meta.durationMs && *meta.durationMs > 0) {
            setMember(fields, "duration_ms", Value{*meta.durationMs});
        }
        std::set<std::string> isrcs;
        for (const auto &raw : meta.isrcs) {
            if (const auto canonical = normalizeIdentifier(raw, false);
                canonical && canonical->starts_with("isrc:")) {
                isrcs.insert(*canonical);
            }
        }
        if (!isrcs.empty()) {
            setMember(fields, "identifiers", idArray(isrcs));
        }
        if (std::get<Value::Map>(fields.data).empty()) return std::nullopt;

        const std::string uuidPart = targetKey.substr(std::string_view("musicbrainz-recording:").size());
        auto val = object();
        setMember(val, "service", stringValue("musicbrainz"));
        setMember(val, "item", stringValue("recording"));
        setMember(val, "key", stringValue(uuidPart));
        setMember(val, "fields", std::move(fields));
        const Bytes encodedVal = encodeRecord(val);

        if (const auto entityRid = identityRow(db, entityId)) {
            Query existing(db, R"(SELECT i.public_id, r.body FROM evidence e
                JOIN identity i ON i.rid=e.rid JOIN record r ON r.rid=e.rid
                WHERE e.subject_rid=?1 AND e.kind='catalogue-metadata/1'
                ORDER BY e.rid DESC)", *entityRid);
            while (existing.next()) {
                checkCancelled(cancelled);
                const auto body = decodeRecord(existing.bytes(1), CatalogueBatch::maxRecordBytes);
                if (const auto *existingVal = member(body, "value");
                    existingVal && encodeRecord(*existingVal) == encodedVal) {
                    return std::string(existing.text(0));
                }
            }
        }

        const std::string metaEvId = mintUnused(db, "evidence");
        auto attr = object();
        setMember(attr, "scope", stringValue("public"));
        setMember(attr, "key", stringValue(targetKey));

        auto body = object();
        setMember(body, "id", stringValue(metaEvId));
        setMember(body, "subject", stringValue(entityId));
        setMember(body, "kind", stringValue("catalogue-metadata/1"));
        setMember(body, "method", stringValue("observed"));
        setMember(body, "at", signedInteger(atMs));
        setMember(body, "origin", stringValue(installation.writerOrigin));
        setMember(body, "attribution", std::move(attr));
        setMember(body, "value", std::move(val));
        checkRecordShape(Evidence, body, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Evidence, body);
        pendingRecords.emplace_back(Evidence, encodeRecord(body));
        return metaEvId;
    };

    std::string evidenceId;
    std::optional<std::string> linkId;
    std::optional<std::string> redirectLinkId;
    std::optional<std::string> metadataEvidenceId;

    if (isSame) {
        ensureRecordingEntity(requestedEntity, command.metadata ? &*command.metadata : nullptr);
        evidenceId = ensureAuthorityEvidence(requestedEntity, command.requested, "same", command.resolved);
        linkId = ensureIdentifiedByLink(requestedEntity, command.requested, evidenceId);
        if (command.metadata) {
            metadataEvidenceId = ensureCatalogueMetadata(requestedEntity, command.requested, *command.metadata);
        }
    } else if (isRedirect) {
        ensureRecordingEntity(requestedEntity, nullptr);
        ensureRecordingEntity(*resolvedEntity, command.metadata ? &*command.metadata : nullptr);
        evidenceId = ensureAuthorityEvidence(requestedEntity, command.requested, "redirect", command.resolved);
        const std::string resolvedEvId = ensureAuthorityEvidence(*resolvedEntity, *command.resolved, "same", command.resolved);
        linkId = ensureIdentifiedByLink(*resolvedEntity, *command.resolved, resolvedEvId);
        if (command.metadata) {
            metadataEvidenceId = ensureCatalogueMetadata(*resolvedEntity, *command.resolved, *command.metadata);
        }
        const auto [fromRec, toRec] = std::minmax(requestedEntity, *resolvedEntity);
        bool alreadyUnified = false;
        if (identityRow(db, fromRec) && identityRow(db, toRec)) {
            const auto group = readCanonical(db, AliasRelation::SameAs, fromRec, GraphTrust{}, budget);
            alreadyUnified = std::ranges::binary_search(group.members, toRec);
        }
        if (!alreadyUnified) {
            const LinkKey sameKey{fromRec, "same-as", EntityTarget{toRec}};
            bool blocked = false;
            std::vector<std::string> parents;
            if (const auto keyRow = exactLinkKey(db, sameKey)) {
                for (const auto &head : storedHeads(db, {Link, *keyRow}, budget)) {
                    if (head.state == "rejected" || head.state == "retracted" || head.state == "disputed") {
                        blocked = true;
                        break;
                    }
                    parents.push_back(head.id);
                }
            }
            if (!blocked) {
                std::ranges::sort(parents);
                std::vector<std::string> cites{evidenceId, resolvedEvId};
                std::ranges::sort(cites);
                auto dup = std::ranges::unique(cites);
                cites.erase(dup.begin(), dup.end());
                const std::string redirId = mintUnused(db, "link");
                auto link = object();
                setMember(link, "id", stringValue(redirId));
                setMember(link, "origin", stringValue(installation.writerOrigin));
                setMember(link, "from", stringValue(fromRec));
                setMember(link, "relation", stringValue("same-as"));
                setMember(link, "to", stringValue(toRec));
                setMember(link, "rule", stringValue(authorityRedirectRule));
                setMember(link, "state", stringValue("accepted"));
                setMember(link, "at", signedInteger(atMs));
                setMember(link, "supersedes", idArray(parents));
                setMember(link, "cites", idArray(cites));
                checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
                checkSemanticRecord(Link, link);
                pendingRecords.emplace_back(Link, encodeRecord(link));
                redirectLinkId = redirId;
            }
        }
    } else {
        ensureRecordingEntity(requestedEntity, nullptr);
        evidenceId = ensureAuthorityEvidence(requestedEntity, command.requested, command.outcome, std::nullopt);
    }

    if (!pendingRecords.empty()) {
        std::vector<CatalogueRecord> records;
        records.reserve(pendingRecords.size());
        for (const auto &[kind, bytes] : pendingRecords) {
            records.push_back({kind, bytes});
        }
        commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    } else {
        commit = {installation.frontier, false, {}, {}};
    }

    if ((isSame || isRedirect) && Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_binding_work'").next()) {
        write(db, "UPDATE ops_binding_work SET pending=1,reason='pending' WHERE scope='recording' AND subject=?1 AND pending<>1",
            command.requested);
        if (command.resolved && *command.resolved != command.requested) {
            write(db, "UPDATE ops_binding_work SET pending=1,reason='pending' WHERE scope='recording' AND subject=?1 AND pending<>1",
                *command.resolved);
        }
    }

    CoreCommandOutcome outcome{commit.frontier, commit.changed, false, {}};
    if (linkId) outcome.revisions.push_back(*linkId);
    if (redirectLinkId) outcome.revisions.push_back(*redirectLinkId);
    outcome.authorityResolution = AuthorityResolutionOutcome{
        requestedEntity, std::move(resolvedEntity), std::move(evidenceId),
        std::move(linkId), std::move(redirectLinkId), std::move(metadataEvidenceId), command.outcome};
    return outcome;
}

CoreCommandOutcome admitAcoustIdCandidates(const Database &db, const AdmitAcoustIdCandidates &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    const auto parsed = TypeId::parse(command.file);
    if (parsed.prefix != "file" && parsed.prefix != "listing")
        fail(CoreErrorCode::Rejected, "AcoustID lookup target must be a file or listing");
    if (command.at < 0) fail(CoreErrorCode::Rejected, "Invalid AcoustID candidate timestamp");
    const auto fileInfo = lookupActiveAudioSubject(db, command.file);
    if (!fileInfo) fail(CoreErrorCode::Unheld, "AcoustID lookup target must be an active file or listing");

    std::set<std::string> candidateKeys;
    constexpr std::string_view acoustPrefix = "acoustid/track:";
    for (const auto &entry : command.acoustIdTracks) {
        if (!entry.starts_with(acoustPrefix) || !isValidCanonicalUuid(std::string_view(entry).substr(acoustPrefix.size()))) {
            fail(CoreErrorCode::Rejected, "Invalid AcoustID track identifier");
        }
        candidateKeys.insert(entry);
    }
    for (const auto &entry : command.recordingMbids) {
        const auto normalized = normalizeIdentifier(entry, false);
        if (!normalized || *normalized != entry || !entry.starts_with("musicbrainz-recording:")) {
            fail(CoreErrorCode::Rejected, "Invalid MusicBrainz recording candidate identifier");
        }
        candidateKeys.insert(entry);
    }

    const auto installation = readInstallation(db);
    const auto atMs = command.at > 0
        ? command.at
        : std::max<std::int64_t>(0, nowEpochMilliseconds());
    GraphBudget budget(cancelled);
    std::vector<Bytes> encodedLinks;
    std::vector<std::string> mintedIds;

    for (const auto &targetKey : candidateKeys) {
        checkCancelled(cancelled);
        const LinkKey key{fileInfo->recording, "identified-by", LiteralTarget{targetKey}};
        if (const auto keyRow = exactLinkKey(db, key)) {
            if (!storedHeads(db, {Link, *keyRow}, budget).empty()) continue;
        }
        const std::string linkId = mintUnused(db, "link");
        auto link = object();
        setMember(link, "id", stringValue(linkId));
        setMember(link, "origin", stringValue(installation.writerOrigin));
        setMember(link, "from", stringValue(fileInfo->recording));
        setMember(link, "relation", stringValue("identified-by"));
        setMember(link, "to", stringValue(targetKey));
        setMember(link, "rule", stringValue(acoustIdLookupRule));
        setMember(link, "state", stringValue("candidate"));
        setMember(link, "at", signedInteger(atMs));
        setMember(link, "supersedes", Value{Value::Array{}});
        checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Link, link);
        encodedLinks.push_back(encodeRecord(link));
        mintedIds.push_back(linkId);
    }

    if (!encodedLinks.empty()) {
        std::vector<CatalogueRecord> records;
        records.reserve(encodedLinks.size());
        for (const auto &bytes : encodedLinks) records.push_back({Link, bytes});
        commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    } else {
        commit = {installation.frontier, false, {}, {}};
    }
    return {commit.frontier, commit.changed, false, std::move(mintedIds)};
}

void addArtworkObservationFingerprint(CommandFingerprint &body, const AdmitArtworkObservation &command)
{
    body.add(std::string_view(command.recording));
    body.add(std::string_view(command.release));
    body.add(static_cast<std::uint64_t>(command.sourceKind));
    body.add(std::string_view(command.service));
    body.add(std::string_view(command.artworkKey));
    body.add(std::string_view(command.listing));
    body.add(std::string_view(command.embeddedFile));
    body.add(static_cast<std::uint64_t>(command.embeddedPicture ? 1U : 0U));
    body.add(static_cast<std::uint64_t>(command.embeddedPicture.value_or(0U)));
    body.add(std::string_view(command.sidecarLocator));
    body.add(std::string_view(command.url));
    body.add(std::span<const std::uint8_t>(command.sha256));
    body.add(static_cast<std::uint64_t>(command.width));
    body.add(static_cast<std::uint64_t>(command.height));
    body.add(std::string_view(command.format));
    body.add(static_cast<std::uint64_t>(command.hasPdq ? 1U : 0U));
    body.add(std::span<const std::uint8_t>(command.pdq));
    body.add(std::span<const std::uint8_t>(command.placeholder));
    body.add(std::span<const std::uint8_t>(command.palette));
    body.add(static_cast<std::uint64_t>(command.at));
}

Bytes fingerprint(const AdmitArtworkObservation &command)
{
    CommandFingerprint body;
    addArtworkObservationFingerprint(body, command);
    return body.result(HashedAct::ArtworkObservation);
}

Bytes fingerprint(const AdmitArtworkObservations &command)
{
    if (command.observations.empty() || command.observations.size() > AdmitArtworkObservations::maxBatchSize)
        fail(CoreErrorCode::Rejected, "Invalid artwork observations batch size");
    CommandFingerprint body;
    body.add(static_cast<std::uint64_t>(command.observations.size()));
    for (const auto &obs : command.observations)
        addArtworkObservationFingerprint(body, obs);
    return body.result(HashedAct::ArtworkObservations);
}

Bytes fingerprint(const AdmitListingChromaprint &command)
{
    CommandFingerprint body;
    body.add(std::string_view(command.listing));
    body.add(std::string_view(command.recording));
    body.add(static_cast<std::uint64_t>(command.algorithm));
    body.add(command.durationMs);
    body.add(std::span<const std::uint8_t>(command.fingerprint));
    body.add(static_cast<std::uint64_t>(command.at));
    return body.result(HashedAct::ListingChromaprint);
}

bool artworkLocatorIsUrl(const std::string &locator)
{
    const std::string_view token = native::trim(locator);
    if (token.starts_with("//") || token.find("://") != std::string_view::npos) return true;
    const auto colon = token.find(':');
    if (colon == std::string_view::npos || colon == 0) return false;
    const std::string scheme = native::toLowerAscii(token.substr(0, colon));
    return scheme == "http" || scheme == "https" || scheme == "file" || scheme == "data"
        || scheme == "blob" || scheme == "ftp";
}

std::vector<std::string> admitArtworkObservationsBatch(const Database &db,
    std::span<const AdmitArtworkObservation> observations,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    if (observations.empty() || observations.size() > AdmitArtworkObservations::maxBatchSize)
        fail(CoreErrorCode::Rejected, "Invalid artwork observation batch");

    const auto installation = readInstallation(db);

    struct IndexedPdqRow {
        std::string artworkId;
        std::string evidenceId;
        int width = 0;
        int height = 0;
        std::array<std::uint8_t, 33> pdq2{};
    };
    std::vector<IndexedPdqRow> indexedPdqs;
    {
        Query rows(db, R"(SELECT ai.public_id,ei.public_id,idx.width,idx.height,idx.pdq2
            FROM ops_artwork_index idx
            JOIN identity ai ON ai.rid=idx.artwork_rid
            JOIN identity ei ON ei.rid=idx.evidence_rid
            WHERE idx.pdq2 IS NOT NULL AND length(idx.pdq2)=33 AND idx.width>=100 AND idx.height>=100)");
        while (rows.next()) {
            checkCancelled(cancelled);
            const int w = static_cast<int>(rows.integer(2));
            const int h = static_cast<int>(rows.integer(3));
            if (!features::coverIsShaped(w, h)) continue;
            const auto pdqView = rows.bytes(4);
            if (pdqView.size() != 33) continue;
            std::array<std::uint8_t, 33> arr{};
            std::ranges::copy(pdqView, arr.begin());
            if (arr[32] < features::kPdqMinimumQuality || !features::pdqIsBalanced(arr)) continue;
            indexedPdqs.push_back({std::string(rows.text(0)), std::string(rows.text(1)), w, h, arr});
        }
    }

    // Pending observations share an artwork by digest. Reuse of evidence also
    // requires its class, source, listing attribution and supplied measurements.
    std::map<std::array<std::uint8_t, 32>, std::vector<Value>> batchBySha;
    std::vector<std::pair<RecordKind, Bytes>> pending;
    std::set<std::tuple<std::string, std::string, std::string>> pendingLinks;
    std::vector<std::string> resultEvidenceIds;
    resultEvidenceIds.reserve(observations.size());
    GraphBudget budget(cancelled);

    const auto ensureLink = [&](const std::string &fromId, std::string_view relation, const std::string &toId,
                                std::string_view rule, const std::vector<std::string> &cites, std::int64_t atMs) {
        const auto pendingKey = std::tuple(fromId, std::string(relation), toId);
        if (pendingLinks.contains(pendingKey)) return;
        const LinkKey key{fromId, std::string(relation), EntityTarget{toId}};
        std::vector<std::string> parents;
        if (const auto keyRow = exactLinkKey(db, key)) {
            for (const auto &head : storedHeads(db, {Link, *keyRow}, budget)) {
                if (head.state == "accepted") return;
                if (head.state == "rejected" || head.state == "retracted" || head.state == "disputed") return;
                parents.push_back(head.id);
            }
        }
        std::ranges::sort(parents);
        auto link = object();
        setMember(link, "id", stringValue(mintUnused(db, "link")));
        setMember(link, "origin", stringValue(installation.writerOrigin));
        setMember(link, "from", stringValue(fromId));
        setMember(link, "relation", stringValue(relation));
        setMember(link, "to", stringValue(toId));
        setMember(link, "rule", stringValue(rule));
        setMember(link, "state", stringValue("accepted"));
        setMember(link, "at", signedInteger(atMs));
        setMember(link, "supersedes", idArray(parents));
        setMember(link, "cites", idArray(cites));
        checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Link, link);
        pendingLinks.insert(pendingKey);
        pending.emplace_back(Link, encodeRecord(link));
    };

    for (const auto &command : observations) {
        checkCancelled(cancelled);
        if (command.recording.empty() && command.release.empty())
            fail(CoreErrorCode::Rejected, "Artwork observation requires a release or recording subject");
        if (!command.recording.empty()) {
            checkIdentity(command.recording, "recording");
            if (!identityRow(db, command.recording))
                fail(CoreErrorCode::Unheld, "Artwork observation recording is not held");
        }
        if (!command.release.empty()) {
            checkIdentity(command.release, "release");
            if (!identityRow(db, command.release))
                fail(CoreErrorCode::Unheld, "Artwork observation release is not held");
        }
        if (command.at < 0 || ((command.width == 0) != (command.height == 0))
            || (command.hasPdq && command.pdq[32] > 100))
            fail(CoreErrorCode::Rejected, "Invalid artwork observation payload");

        using Source = AdmitArtworkObservation::SourceKind;
        bool useCatalogue = false;
        auto attr = object();
        auto val = object();
        auto source = object();
        switch (command.sourceKind) {
        case Source::Account:
        case Source::Catalogue: {
            if (command.service.empty() || command.artworkKey.empty()
                || artworkLocatorIsUrl(command.service) || artworkLocatorIsUrl(command.artworkKey))
                fail(CoreErrorCode::Rejected, "Invalid artwork observation service/key payload");
            if (!command.listing.empty()) {
                checkIdentity(command.listing, "listing");
                Query listing(db, R"(SELECT r.body FROM identity i JOIN record r USING(rid)
                    WHERE i.public_id=?1 AND r.kind='listing')", command.listing);
                if (!listing.next())
                    fail(CoreErrorCode::Unheld, "Artwork observation listing is not held");
                useCatalogue = command.sourceKind == Source::Catalogue
                    && textMember(decodeRecord(listing.bytes(0), CatalogueBatch::maxRecordBytes), "scope") == "public";
                setMember(attr, "ref", stringValue(command.listing));
            }
            auto account = object();
            auto &coordinates = useCatalogue ? val : account;
            setMember(coordinates, "service", stringValue(command.service));
            setMember(coordinates, "key", stringValue(command.artworkKey));
            if (!useCatalogue) setMember(source, "account", std::move(account));
            break;
        }
        case Source::Embedded: {
            checkIdentity(command.embeddedFile, "file");
            if (!identityRow(db, command.embeddedFile))
                fail(CoreErrorCode::Unheld, "Artwork observation embedded file is not held");
            auto embedded = object();
            setMember(embedded, "file", stringValue(command.embeddedFile));
            if (command.embeddedPicture)
                setMember(embedded, "picture", Value{static_cast<std::uint64_t>(*command.embeddedPicture)});
            setMember(source, "embedded", std::move(embedded));
            break;
        }
        case Source::Sidecar: {
            if (command.sidecarLocator.empty() || artworkLocatorIsUrl(command.sidecarLocator))
                fail(CoreErrorCode::Rejected, "Invalid artwork observation sidecar locator");
            auto sidecar = object();
            setMember(sidecar, "locator", stringValue(command.sidecarLocator));
            setMember(source, "sidecar", std::move(sidecar));
            break;
        }
        case Source::Url:
            fail(CoreErrorCode::Rejected, "Artwork delivery URLs cannot be stored");
        }
        setMember(attr, "scope", stringValue(useCatalogue ? "public" : "private"));
        if (!useCatalogue) setMember(val, "source", std::move(source));

        const auto atMs = command.at > 0
            ? command.at
            : std::max<std::int64_t>(0, nowEpochMilliseconds());
        const Bytes shaBytes(command.sha256.begin(), command.sha256.end());

        std::string artworkId;
        std::string evidenceId;
        bool effectiveHasPdq = command.hasPdq;
        int effectiveWidth = static_cast<int>(command.width);
        int effectiveHeight = static_cast<int>(command.height);
        std::array<std::uint8_t, 33> effectivePdq = command.pdq;

        const auto attribution = encodeRecord(attr);
        const auto privateSource = useCatalogue ? Bytes{} : encodeRecord(*member(val, "source"));
        const auto match = [&](const Value &held) {
            if (artworkId.empty()) artworkId = textMember(held, "subject");
            if (textMember(held, "kind") != (useCatalogue ? "catalogue-image/1" : "private-image/1")
                || textMember(held, "class") != (useCatalogue ? "" : "private")
                || encodeRecord(*member(held, "attribution")) != attribution)
                return false;
            const auto *value = member(held, "value");
            if (useCatalogue) {
                if (textMember(*value, "service") != command.service || textMember(*value, "key") != command.artworkKey)
                    return false;
            } else if (encodeRecord(*member(value, "source")) != privateSource) {
                return false;
            }
            const auto *width = get<std::uint64_t>(member(value, "width"));
            const auto *height = get<std::uint64_t>(member(value, "height"));
            const auto *signatures = member(value, "signatures");
            const auto *pdq = get<Bytes>(member(signatures, "pdq/2"));
            const auto *placeholder = get<Bytes>(member(signatures, "placeholder/1"));
            const auto *palette = get<Bytes>(member(signatures, "palette/1"));
            if ((command.width && (!width || !height || *width != command.width || *height != command.height))
                || (!command.format.empty() && textMember(*value, "format") != command.format)
                || (command.hasPdq && (!pdq || !std::ranges::equal(*pdq, command.pdq)))
                || (!command.placeholder.empty() && (!placeholder || *placeholder != command.placeholder))
                || (!command.palette.empty() && (!palette || *palette != command.palette)))
                return false;
            artworkId = textMember(held, "subject");
            evidenceId = textMember(held, "id");
            if (pdq && pdq->size() == effectivePdq.size() && width && height) {
                effectiveHasPdq = true;
                std::ranges::copy(*pdq, effectivePdq.begin());
                effectiveWidth = static_cast<int>(*width);
                effectiveHeight = static_cast<int>(*height);
            }
            return true;
        };

        auto &batch = batchBySha[command.sha256];
        for (auto it = batch.rbegin(); it != batch.rend(); ++it)
            if (match(*it)) break;
        if (evidenceId.empty()) {
            Query existing(db, R"(SELECT r.body FROM ops_artwork_index idx
                JOIN record r ON r.rid=idx.evidence_rid WHERE idx.sha256=?1
                ORDER BY idx.evidence_rid DESC)", ByteView(shaBytes));
            while (existing.next()) {
                checkCancelled(cancelled);
                if (match(decodeRecord(existing.bytes(0), CatalogueBatch::maxRecordBytes))) break;
            }
        }

        if (artworkId.empty()) {
            artworkId = mintUnused(db, "artwork");
            auto artBody = object();
            setMember(artBody, "id", stringValue(artworkId));
            checkRecordShape(Artwork, artBody, Carrier::Mlb, ValueProfile::Muzaiten);
            checkSemanticRecord(Artwork, artBody);
            pending.emplace_back(Artwork, encodeRecord(artBody));
        }

        const bool needNewEvidence = evidenceId.empty();
        if (needNewEvidence) {
            evidenceId = mintUnused(db, "evidence");

            auto sigs = object();
            bool hasAnySig = false;
            if (command.hasPdq) {
                setMember(sigs, "pdq/2", Value{Bytes(command.pdq.begin(), command.pdq.end())});
                hasAnySig = true;
            }
            if (!command.placeholder.empty()) {
                setMember(sigs, "placeholder/1", Value{command.placeholder});
                hasAnySig = true;
            }
            if (!command.palette.empty()) {
                setMember(sigs, "palette/1", Value{command.palette});
                hasAnySig = true;
            }

            setMember(val, "sha256", Value{shaBytes});
            if (!command.format.empty()) setMember(val, "format", stringValue(command.format));
            if (command.width > 0) setMember(val, "width", Value{static_cast<std::uint64_t>(command.width)});
            if (command.height > 0) setMember(val, "height", Value{static_cast<std::uint64_t>(command.height)});
            if (hasAnySig) setMember(val, "signatures", std::move(sigs));

            auto evBody = object();
            setMember(evBody, "id", stringValue(evidenceId));
            if (!useCatalogue) setMember(evBody, "class", stringValue("private"));
            setMember(evBody, "subject", stringValue(artworkId));
            setMember(evBody, "kind", stringValue(useCatalogue ? "catalogue-image/1" : "private-image/1"));
            setMember(evBody, "method", stringValue("derived"));
            setMember(evBody, "at", signedInteger(atMs));
            setMember(evBody, "origin", stringValue(installation.writerOrigin));
            setMember(evBody, "attribution", std::move(attr));
            setMember(evBody, "value", std::move(val));
            try {
                checkRecordShape(Evidence, evBody, Carrier::Mlb, ValueProfile::Muzaiten);
                checkSemanticRecord(Evidence, evBody);
            } catch (const CodecError &error) {
                fail(CoreErrorCode::Rejected, std::string("Invalid artwork observation: ") + error.what());
            }
            pending.emplace_back(Evidence, encodeRecord(evBody));
            batch.push_back(std::move(evBody));
        }

        const std::string &depictedSubject = !command.release.empty() ? command.release : command.recording;
        ensureLink(depictedSubject, "depicted-by", artworkId, "org.muzaiten.artwork-observation/1", {evidenceId}, atMs);

        if (effectiveHasPdq && features::coverIsShaped(effectiveWidth, effectiveHeight)
            && effectivePdq[32] >= features::kPdqMinimumQuality && features::pdqIsBalanced(effectivePdq)) {
            std::set<std::string> matchedArtworks;
            for (const auto &other : indexedPdqs) {
                if (other.artworkId == artworkId || other.evidenceId == evidenceId) continue;
                if (matchedArtworks.contains(other.artworkId)) continue;
                if (!features::pdq2AreClose(effectivePdq, effectiveWidth, effectiveHeight,
                                            other.pdq2, other.width, other.height))
                    continue;
                matchedArtworks.insert(other.artworkId);
                const auto [fromArt, toArt] = std::minmax(artworkId, other.artworkId);
                std::vector<std::string> cites{evidenceId, other.evidenceId};
                std::ranges::sort(cites);
                ensureLink(fromArt, "similar-cover", toArt, "pdq-close/2", cites, atMs);
            }
            if (needNewEvidence) {
                indexedPdqs.push_back({artworkId, evidenceId, effectiveWidth, effectiveHeight, effectivePdq});
            }
        }

        resultEvidenceIds.push_back(evidenceId);
    }

    if (!pending.empty()) {
        std::vector<CatalogueRecord> records;
        records.reserve(pending.size());
        for (const auto &[recKind, bytes] : pending) records.push_back({recKind, bytes});
        commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    } else {
        commit.frontier = readInstallation(db).frontier;
        commit.changed = false;
    }

    return resultEvidenceIds;
}

CoreCommandOutcome admitArtworkObservation(const Database &db, const AdmitArtworkObservation &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    auto ids = admitArtworkObservationsBatch(db, std::span(&command, 1), cancelled, commit);
    CoreCommandOutcome outcome{commit.frontier, commit.changed, false, {}};
    outcome.evidenceId = std::move(ids.front());
    return outcome;
}

CoreCommandOutcome admitArtworkObservations(const Database &db, const AdmitArtworkObservations &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    auto ids = admitArtworkObservationsBatch(db, command.observations, cancelled, commit);
    CoreCommandOutcome outcome{commit.frontier, commit.changed, false, {}};
    outcome.evidenceIds = std::move(ids);
    return outcome;
}

CoreCommandOutcome admitListingChromaprint(const Database &db, const AdmitListingChromaprint &command,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    checkIdentity(command.listing, "listing");
    checkIdentity(command.recording, "recording");
    if (command.algorithm != 2 || command.durationMs == 0 || command.at < 0
        || command.fingerprint.size() < 4 || command.fingerprint.size() % 4 != 0
        || command.fingerprint.size() > 64 * 1024)
        fail(CoreErrorCode::Rejected, "Invalid listing chromaprint evidence payload");

    const auto listingRid = identityRow(db, command.listing);
    if (!listingRid || !identityRow(db, command.recording))
        fail(CoreErrorCode::Unheld, "Listing chromaprint subject or recording is not held");

    {
        Query existing(db, R"(SELECT i.public_id, r.body
            FROM evidence e
            JOIN identity i ON i.rid=e.rid
            JOIN record r ON r.rid=e.rid
            WHERE e.subject_rid=?1 AND e.kind='chromaprint/1'
            ORDER BY e.rid DESC)", *listingRid);
        while (existing.next()) {
            checkCancelled(cancelled);
            const auto body = decodeRecord(existing.bytes(1), CatalogueBatch::maxRecordBytes);
            const auto *val = member(body, "value");
            const auto *alg = get<std::uint64_t>(member(val, "algorithm"));
            const auto *dur = get<std::uint64_t>(member(val, "duration_ms"));
            const auto *fp = get<Bytes>(member(val, "fingerprint"));
            if (alg && *alg == command.algorithm && dur && *dur == command.durationMs
                && fp && *fp == command.fingerprint) {
                const std::string existingId(existing.text(0));
                if (const auto existingRid = identityRow(db, existingId)) {
                    upsertChromaprintIndex(db, *listingRid, *existingRid, command.algorithm, command.durationMs,
                        ByteView(command.fingerprint));
                }
                CoreCommandOutcome outcome{readInstallation(db).frontier, false, false, {}};
                outcome.evidenceId = existingId;
                return outcome;
            }
        }
    }

    const auto installation = readInstallation(db);
    const auto evidenceId = mintUnused(db, "evidence");
    const auto atMs = command.at > 0
        ? command.at
        : std::max<std::int64_t>(0, nowEpochMilliseconds());
    auto value = object();
    setMember(value, "algorithm", Value{static_cast<std::uint64_t>(command.algorithm)});
    setMember(value, "duration_ms", Value{command.durationMs});
    setMember(value, "fingerprint", Value{command.fingerprint});

    auto body = object();
    setMember(body, "id", stringValue(evidenceId));
    setMember(body, "subject", stringValue(command.listing));
    setMember(body, "kind", stringValue("chromaprint/1"));
    setMember(body, "method", stringValue("derived"));
    setMember(body, "at", signedInteger(atMs));
    setMember(body, "origin", stringValue(installation.writerOrigin));
    setMember(body, "attribution", object());
    setMember(body, "value", std::move(value));
    checkRecordShape(Evidence, body, Carrier::Mlb, ValueProfile::Muzaiten);
    checkSemanticRecord(Evidence, body);

    std::vector<std::pair<RecordKind, Bytes>> pending;
    pending.emplace_back(Evidence, encodeRecord(body));

    GraphBudget budget(cancelled);
    const auto heldTargets = acceptedListingOfRecordings(db, command.listing, budget);
    if (heldTargets.size() > 1)
        fail(CoreErrorCode::Rejected, "Held listing has conflicting recording targets");
    bool hasListingOf = false;
    if (heldTargets.size() == 1) {
        const std::string &heldCanon = *heldTargets.begin();
        const auto cmdCanon = readCanonical(db, AliasRelation::SameAs, command.recording, GraphTrust{}, budget);
        if (cmdCanon.canonical != heldCanon)
            fail(CoreErrorCode::Rejected, "Held listing already belongs to a different recording");
        hasListingOf = true;
    }
    const LinkKey listKey{command.listing, "listing-of", EntityTarget{command.recording}};
    std::vector<std::string> parents;
    if (!hasListingOf) {
        if (const auto keyRow = exactLinkKey(db, listKey)) {
            for (const auto &head : storedHeads(db, {Link, *keyRow}, budget)) {
                if (head.state == "accepted" || head.state == "rejected" || head.state == "retracted" || head.state == "disputed") {
                    hasListingOf = true;
                    break;
                }
                parents.push_back(head.id);
            }
        }
    }
    if (!hasListingOf) {
        std::ranges::sort(parents);
        auto link = object();
        setMember(link, "id", stringValue(mintUnused(db, "link")));
        setMember(link, "origin", stringValue(installation.writerOrigin));
        setMember(link, "from", stringValue(command.listing));
        setMember(link, "relation", stringValue("listing-of"));
        setMember(link, "to", stringValue(command.recording));
        setMember(link, "rule", stringValue("org.muzaiten.extension-observation/1"));
        setMember(link, "state", stringValue("accepted"));
        setMember(link, "at", signedInteger(atMs));
        setMember(link, "supersedes", idArray(parents));
        setMember(link, "cites", idArray(std::array{evidenceId}));
        checkRecordShape(Link, link, Carrier::Mlb, ValueProfile::Muzaiten);
        checkSemanticRecord(Link, link);
        pending.emplace_back(Link, encodeRecord(link));
    }

    std::vector<CatalogueRecord> records;
    records.reserve(pending.size());
    for (const auto &[recKind, bytes] : pending) records.push_back({recKind, bytes});
    commit = acceptCatalogue(db, {{Carrier::Mlb, installation.writerOrigin, {}, {}}, records}, cancelled);
    if (const auto evRid = identityRow(db, evidenceId)) {
        upsertChromaprintIndex(db, *listingRid, *evRid, command.algorithm, command.durationMs,
            ByteView(command.fingerprint));
    }
    CoreCommandOutcome outcome{commit.frontier, commit.changed, false, {}};
    outcome.evidenceId = evidenceId;
    return outcome;
}

}

std::optional<ScanReadWitness> directDiskWitness(const std::string &path)
{
    const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
    const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, path.c_str(), &how, sizeof how));
    if (fd < 0) return {};
    struct stat info{};
    const auto witness = ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
    ::close(fd);
    return witness;
}

void verifyAdHocDiskWitness(const std::string &nativePath, const ScanReadWitness &expected, bool invokeTestHook)
{
    if (invokeTestHook) invokeAdHocFileCommitHook();
    const open_how how{O_PATH | O_CLOEXEC, 0, RESOLVE_NO_SYMLINKS};
    const int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, nativePath.c_str(), &how, sizeof how));
    if (fd < 0) {
        if (errno == ELOOP) fail(CoreErrorCode::UnsafePath, "Ad-hoc file path uses a symbolic link");
        fail(CoreErrorCode::StaleRevision, "Ad-hoc file is unavailable on disk");
    }
    struct stat info{};
    const auto live = ::fstat(fd, &info) == 0 ? scanReadWitness(info) : std::nullopt;
    ::close(fd);
    if (!live || *live != expected)
        fail(CoreErrorCode::StaleRevision, "Ad-hoc file witness changed before commit");
}

void retractFileBindings(const Database &db, AdmitCatalogue &batch, std::string_view origin, std::int64_t at,
    RowId fileRid, std::string_view file)
{
    GraphBudget budget;
    Query links(db, R"(SELECT k.k,k.to_term FROM link_key k
        WHERE k.from_rid=?1 AND k.relation='file-of' AND k.state=3)", fileRid);
    while (links.next()) {
        const auto heads = storedHeads(db, {Link, links.integer(0)}, budget);
        if (heads.empty()) continue;
        Value::Array parents;
        parents.reserve(heads.size());
        for (const auto &head : heads) parents.push_back(stringValue(head.id));
        auto link = object();
        setMember(link, "id", stringValue(mintUnused(db, "link")));
        setMember(link, "origin", stringValue(origin));
        setMember(link, "from", stringValue(file));
        setMember(link, "relation", stringValue("file-of"));
        setMember(link, "to", stringValue(links.text(1)));
        setMember(link, "state", stringValue("retracted"));
        setMember(link, "at", signedInteger(at));
        setMember(link, "supersedes", Value{std::move(parents)});
        checkRecordShape(Link, link, batch.carrier, batch.profile);
        checkSemanticRecord(Link, link);
        batch.records.push_back({Link, encodeRecord(link)});
    }
}

std::optional<RetiredAdHocFile> retireAdHocFileAtPath(const Database &db, AdmitCatalogue &batch,
    std::string_view origin, std::int64_t at, std::string_view nativePath, std::vector<std::string> &changedLocalFiles)
{
    if (!Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_file'").next()) return {};
    RowId fileRid = 0;
    RetiredAdHocFile retired;
    {
        Query row(db, R"(SELECT a.file_rid,i.public_id,a.recording,a.evidence,
                a.byte_size,a.mtime_seconds,a.mtime_nanoseconds,
                a.file_device,a.file_inode,a.ctime_seconds,a.ctime_nanoseconds,a.duration_ms
            FROM ops_adhoc_file a
            JOIN identity i ON i.rid=a.file_rid WHERE a.native_path=?1)", nativePath);
        if (!row.next()) return {};
        fileRid = row.integer(0);
        retired.fileId = std::string(row.text(1));
        retired.recording = std::string(row.text(2));
        retired.evidence = std::string(row.text(3));
        const ScanFileSignature sig{row.integer(4), row.integer(5), static_cast<int>(row.integer(6))};
        if (const auto w = storedFileWitness(row, 7, sig)) retired.witness = *w;
        retired.durationMs = row.integer(11);
    }
    if (Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_content'").next()) {
        Query proof(db, R"(SELECT whole,audio_basis,audio_digest,rate,frames,channels,bit_depth
            FROM ops_adhoc_content WHERE file_rid=?1)", fileRid);
        if (proof.next()) {
            if (!proof.null(0)) retired.content.whole = std::string(proof.text(0));
            if (!proof.null(1) && !proof.null(2)) {
                const auto basisText = proof.text(1);
                std::optional<binding::ContentBasis> basis;
                if (basisText == binding::audioBasisName(binding::ContentBasis::FlacStreamInfoMd5))
                    basis = binding::ContentBasis::FlacStreamInfoMd5;
                else if (basisText == binding::audioBasisName(binding::ContentBasis::WaveStereoPcm16Sha256))
                    basis = binding::ContentBasis::WaveStereoPcm16Sha256;
                if (basis) {
                    retired.content.audio = binding::ContentMatch{*basis, std::string(proof.text(2)),
                        static_cast<std::uint32_t>(proof.integer(3)), static_cast<std::uint64_t>(proof.integer(4)),
                        static_cast<std::uint16_t>(proof.integer(5)), static_cast<std::uint16_t>(proof.integer(6))};
                }
            }
        }
    }
    retractFileBindings(db, batch, origin, at, fileRid, retired.fileId);
    if (Query(db, "SELECT 1 FROM sqlite_master WHERE name='ops_adhoc_content'").next())
        write(db, "DELETE FROM ops_adhoc_content WHERE file_rid=?1", fileRid);
    write(db, "DELETE FROM ops_adhoc_file WHERE file_rid=?1", fileRid);
    changedLocalFiles.push_back(retired.fileId);
    return retired;
}

bool adHocContentMatches(const RetiredAdHocFile &retired, const binding::AdHocContentProof &current,
    std::int64_t currentDurationMs, std::string_view currentNativePath)
{
    if (retired.durationMs <= 0 || currentDurationMs <= 0) return false;
    const auto longer = std::max(retired.durationMs, currentDurationMs);
    const auto shorter = std::min(retired.durationMs, currentDurationMs);
    if (longer - shorter > std::max<std::int64_t>(3000, shorter / 50)) return false;

    const bool sameAudio = retired.content.audio && current.audio && *retired.content.audio == *current.audio;
    const bool sameWhole = retired.content.whole && current.whole && *retired.content.whole == *current.whole;
    if (!sameAudio && !sameWhole) return false;
    if (sameAudio && current.audio->basis == binding::ContentBasis::FlacStreamInfoMd5) {
        if (binding::FileContentProof::isSilentFlac(*current.audio)) return false;
    } else if (binding::FileContentProof::isSilentWaveFile(currentNativePath)) {
        return false;
    }
    return true;
}

void appendAdHocSameAsLink(const Database &db, AdmitCatalogue &batch, std::string_view origin, std::int64_t at,
    std::string_view firstRecording, std::string_view secondRecording, std::string_view rule,
    std::string_view firstEvidence, std::string_view secondEvidence)
{
    if (firstRecording.empty() || secondRecording.empty() || firstRecording == secondRecording) return;
    const std::string a(firstRecording);
    const std::string b(secondRecording);
    const auto [from, to] = std::minmax(a, b);
    GraphBudget budget;
    if (identityRow(db, a) && identityRow(db, b)) {
        const auto group = readCanonical(db, AliasRelation::SameAs, a, GraphTrust{}, budget);
        if (std::ranges::find(group.members, b) != group.members.end()) return;
        const LinkKey key{from, "same-as", EntityTarget{to}};
        if (const auto row = exactLinkKey(db, key)) {
            const auto heads = storedHeads(db, {Link, *row}, budget);
            for (const auto &head : heads) {
                if (head.state != "candidate") return;
            }
        }
    }
    auto link = object();
    setMember(link, "id", stringValue(mintUnused(db, "link")));
    setMember(link, "origin", stringValue(origin));
    setMember(link, "from", stringValue(from));
    setMember(link, "relation", stringValue("same-as"));
    setMember(link, "to", stringValue(to));
    setMember(link, "rule", stringValue(rule));
    setMember(link, "state", stringValue("accepted"));
    setMember(link, "at", signedInteger(at));
    setMember(link, "supersedes", Value{Value::Array{}});
    std::vector<std::string> cites;
    if (!firstEvidence.empty()) cites.emplace_back(firstEvidence);
    if (!secondEvidence.empty() && secondEvidence != firstEvidence) cites.emplace_back(secondEvidence);
    if (!cites.empty()) {
        std::ranges::sort(cites);
        Value::Array arr;
        for (const auto &cid : cites) arr.push_back(stringValue(cid));
        setMember(link, "cites", Value{std::move(arr)});
    }
    checkRecordShape(Link, link, batch.carrier, batch.profile);
    checkSemanticRecord(Link, link);
    batch.records.push_back({Link, encodeRecord(link)});
}

StorePaths::LibraryRootsLock verifyLegacyIdentityProofs(const Database &db,
    const ReconcileLegacyIdentities &command, const LegacyReconciliationContext &context,
    const std::function<bool()> &cancelled)
{
    checkCancelled(cancelled);
    invokeLegacyIdentityCommitHook(LegacyIdentityCommitStage::BeforeRootsLock);
    checkCancelled(cancelled);
    auto rootsLock = StorePaths::lockLibraryRoots(context.rootsDbPath);
    checkCancelled(cancelled);
    Query rootInfoQuery(db, legacyProofRootInfoSql);
    for (const auto &proof : command.links) {
        checkCancelled(cancelled);
        verifyLegacyProofLocationAndDisk(rootInfoQuery, command.enabledRoots, proof);
    }
    verifyLiveEnabledRoots(context.rootsDbPath, command);
    invokeLegacyIdentityCommitHook(LegacyIdentityCommitStage::AfterVerification);
    checkCancelled(cancelled);
    return rootsLock;
}

CoreCommandOutcome executeCoreCommand(const Database &db, const CoreCommand &command,
    const std::function<bool()> &cancelled, bool &invalidated,
    const std::function<void(Transaction &, const CatalogueCommit &, bool)> &commitSources,
    const LegacyReconciliationContext *reconcileContext,
    const std::filesystem::path *coreFilePath)
{
    if (command.id.empty() || command.id.size() > 128)
        fail(CoreErrorCode::Rejected, "Invalid Core command ID");
    checkCancelled(cancelled);
    const auto *radio = std::get_if<EditRadioAnnotations>(&command.body);
    const auto *album = std::get_if<RateReleases>(&command.body);
    const auto *queue = std::get_if<QueueCommand>(&command.body);
    const auto *playlist = std::get_if<PlaylistCommand>(&command.body);
    const auto *local = std::get_if<EditLocalRating>(&command.body);
    const auto *intent = std::get_if<ChangeRatingIntent>(&command.body);
    const auto *difference = std::get_if<ResolveRatingDifference>(&command.body);
    const auto *split = std::get_if<SplitRatingBinding>(&command.body);
    const auto localEdit = local
        ? std::optional(EditAnnotation{local->selected.listener, local->selected.recording, local->at, local->value,
            local->expectedHeads})
        : std::nullopt;
    const auto *edit = localEdit ? &*localEdit : std::get_if<EditAnnotation>(&command.body);
    const auto *batch = std::get_if<AdmitCatalogue>(&command.body);
    const auto *trust = std::get_if<SetOriginTrust>(&command.body);
    const auto *observationEdit = std::get_if<AdmitObservationAnnotation>(&command.body);
    const auto *observation = observationEdit ? &observationEdit->observation : std::get_if<AdmitObservation>(&command.body);
    const auto *scan = std::get_if<BeginFileScan>(&command.body);
    const auto *placements = std::get_if<UpdateFilePlacements>(&command.body);
    const auto *capture = std::get_if<CompleteFileCapture>(&command.body);
    const auto *defer = std::get_if<DeferFileCapture>(&command.body);
    const auto *clearPending = std::get_if<ClearPendingFileCaptures>(&command.body);
    const auto *finish = std::get_if<FinishFileScan>(&command.body);
    const auto *bindings = std::get_if<ApplyFileBindings>(&command.body);
    const auto *restore = std::get_if<StageFileBindingRestore>(&command.body);
    const auto *proposeLink = std::get_if<ProposeListingLink>(&command.body);
    const auto *reconcile = std::get_if<ReconcileLegacyIdentities>(&command.body);
    const auto *carry = std::get_if<CarryLegacyFiles>(&command.body);
    const auto *adHoc = std::get_if<AdmitAdHocLocalFile>(&command.body);
    const auto *chromaprint = std::get_if<AdmitFileChromaprint>(&command.body);
    const auto *audioMatch = std::get_if<AdmitAudioMatch>(&command.body);
    const auto *resolveMatch = std::get_if<ResolveAudioMatch>(&command.body);
    const auto *authorityRes = std::get_if<AdmitAuthorityResolution>(&command.body);
    const auto *acoustIdCand = std::get_if<AdmitAcoustIdCandidates>(&command.body);
    const auto *artworkObs = std::get_if<AdmitArtworkObservation>(&command.body);
    const auto *artworkObsBatch = std::get_if<AdmitArtworkObservations>(&command.body);
    const auto *listingFp = std::get_if<AdmitListingChromaprint>(&command.body);
    const auto *convertObs = std::get_if<ConvertExtensionObservations>(&command.body);
    const std::string_view kind = (edit || observationEdit) ? "annotation" : trust ? "trust" : "catalogue";

    auto act = object();
    Bytes body;
    if (radio) {
        const auto key = radioAnnotationKind(radio->key);
        if (key.empty() || radio->values.empty() || radio->values.size() > CatalogueBatch::maxRecords)
            fail(CoreErrorCode::Rejected, "Invalid radio annotations");
        CommandFingerprint hash;
        hash.add(key);
        hash.add(radio->at);
        for (const auto &[subject, value] : radio->values) {
            hash.add(std::string_view(subject));
            hash.add(value);
        }
        body = hash.result(HashedAct::RadioAnnotation);
    } else if (album) {
        if (album->releases.empty() || album->releases.size() > CatalogueBatch::maxRecords
            || album->rating.score.value_or(0) > 100)
            fail(CoreErrorCode::Rejected, "Invalid album rating");
        CommandFingerprint hash;
        hash.add(std::string_view(album->listener));
        hash.add(album->at);
        hash.add(album->rating.score.has_value());
        hash.add(album->rating.score.value_or(0));
        for (const auto &release : album->releases) hash.add(std::string_view(release));
        body = hash.result(HashedAct::AlbumRating);
    } else if (playlist || queue) {
        const auto input = queue ? queueFingerprint(*queue, command.expectedFrontier)
                                 : playlistFingerprint(*playlist, command.expectedFrontier);
        CommandFingerprint hash;
        hash.add(std::span<const std::uint8_t>(input));
        body = hash.result(queue ? HashedAct::Queue : HashedAct::Playlist);
    } else if (edit) {
        checkIdentity(command.id, "edit");
        if (edit->expectedHeads) {
            if (edit->expectedHeads->size() > CatalogueBatch::maxRecords)
                fail(CoreErrorCode::ResourceRefused, "Expected annotation heads exceed the record limit");
            std::set<std::string_view> seen;
            for (const auto &head : *edit->expectedHeads) {
                checkIdentity(head, "annotation");
                if (!seen.insert(head).second)
                    fail(CoreErrorCode::Rejected, "Duplicate expected annotation head");
            }
        }
        act = annotationAct(*edit, readInstallation(db).writerOrigin);
        body = encodeRecord(act);
        if (local) {
            checkIdentity(local->selected.file, "file");
            checkIdentity(edit->listener, "listener");
            checkIdentity(edit->subject, "recording");
            if (local->expectedSubject) checkIdentity(*local->expectedSubject, "recording");
            CommandFingerprint hash;
            hash.add(std::span<const std::uint8_t>(body));
            for (const auto *id : {&edit->listener, &edit->subject, &local->selected.file})
                hash.add(std::string_view(*id));
            hash.add(local->selected.version);
            if (local->selected.selectedSource) {
                const auto native = encodeRatingWitness(*local->selected.selectedSource);
                hash.add(std::span<const std::uint8_t>(native));
            }
            if (local->expectedSubject) {
                hash.add("expected-subject");
                hash.add(std::string_view(*local->expectedSubject));
            }
            body = hash.result(HashedAct::LocalRating);
        }
    } else if (intent) {
        if (intent->intent <= 0 || (intent->action != ChangeRatingIntent::Action::Claim
            && intent->action != ChangeRatingIntent::Action::Cancel && intent->action != ChangeRatingIntent::Action::Apply)
            || (intent->action == ChangeRatingIntent::Action::Apply
                ? intent->observedVersion.value_or(0) <= 0 || (!intent->observedBasis.empty() && intent->observedBasis.size() != 32)
                : intent->observedVersion.has_value() || !intent->observedBasis.empty()))
            fail(CoreErrorCode::Rejected, "Invalid rating intent operation");
        CommandFingerprint hash;
        hash.add(intent->intent);
        hash.add(static_cast<std::uint64_t>(intent->action));
        hash.add(intent->previousAttempt.has_value());
        if (intent->previousAttempt) {
            if (intent->previousAttempt->empty()) fail(CoreErrorCode::Rejected, "Empty rating attempt");
            hash.add(std::string_view(*intent->previousAttempt));
        }
        if (intent->observedVersion) hash.add(*intent->observedVersion);
        if (!intent->observedBasis.empty()) hash.add(intent->observedBasis);
        body = hash.result(HashedAct::RatingIntent);
    } else if (split) {
        checkIdentity(command.id, "link");
        checkIdentity(split->acceptedLink, "link");
        CommandFingerprint hash;
        hash.add(std::string_view(split->acceptedLink));
        body = hash.result(HashedAct::RatingSplit);
    } else if (difference) {
        checkIdentity(command.id, "edit");
        checkIdentity(difference->selection.file, "file");
        checkIdentity(difference->selection.recording, "recording");
        if (difference->selection.basis.size() != 32)
            fail(CoreErrorCode::Rejected, "Invalid rating decision witness");
        CommandFingerprint hash;
        hash.add(std::string_view(difference->selection.recording));
        hash.add(std::string_view(difference->selection.file));
        if (difference->selection.split) {
            checkIdentity(*difference->selection.split, "link");
            hash.add(std::string_view(*difference->selection.split));
        }
        hash.add(difference->selection.basis);
        hash.add(difference->apply);
        body = hash.result(HashedAct::RatingDifference);
    } else if (batch) {
        body = fingerprint(*batch, cancelled);
    } else if (observation) {
        if (!observation->selection()) fail(CoreErrorCode::Rejected, "Missing checked catalogue observation");
        body = fingerprint(*observation->selection());
        if (observationEdit) {
            checkIdentity(command.id, "edit");
            if (observation->selection()->domainSubjectIdentity().recordKind != RecordKind::Recording)
                fail(CoreErrorCode::Rejected, "Select an accepted Core recording");
            const auto installation = readInstallation(db);
            const EditAnnotation pending{installation.listener, {}, observationEdit->at, observationEdit->value};
            if (const auto *rating = std::get_if<RatingEdit>(&pending.value); rating && rating->score.value_or(0) > 100)
                fail(CoreErrorCode::Rejected, "Invalid personal annotation");
            act = annotationAct(pending, installation.writerOrigin);
            const auto bytes = encodeRecord(act);
            CommandFingerprint hash;
            hash.add(std::span<const std::uint8_t>(body));
            hash.add(std::span<const std::uint8_t>(bytes));
            body = hash.result(HashedAct::ObservationAnnotation);
        }
    } else if (scan) {
        CommandFingerprint root;
        root.add(std::string_view(scan->absoluteRoot));
        body = root.result(HashedAct::FileScan);
    } else if (placements) {
        body = fingerprint(*placements);
    } else if (capture) {
        body = fingerprint(*capture);
    } else if (defer) {
        CommandFingerprint hash;
        addTarget(hash, defer->target);
        body = hash.result(HashedAct::DeferCapture);
    } else if (clearPending) {
        CommandFingerprint hash;
        hash.add(std::uint64_t{1});
        body = hash.result(HashedAct::ClearPendingCaptures);
    } else if (finish) {
        CommandFingerprint hash;
        addScan(hash, finish->scan);
        hash.add(finish->succeeded);
        // The unobserved body retains its schema-9 receipt identity.
        if (finish->availability != ScanRootAvailability::Unobserved)
            hash.add(static_cast<std::uint64_t>(finish->availability));
        if (const auto &walk = finish->walk) {
            addScan(hash, walk->scan());
            hash.add(std::string_view(walk->root()));
            hash.add(walk->identity().device);
            hash.add(walk->identity().inode);
            hash.add(walk->overLimit());
            hash.add(walk->changes().size());
            for (const auto &change : walk->changes()) {
                hash.add(std::string_view(change.relativePath));
                hash.add(change.expectedVersion.value_or(0));
                hash.add(change.signature.has_value());
                if (change.signature) addSignature(hash, *change.signature);
                hash.add(change.reread);
            }
        }
        body = hash.result(finish->walk ? HashedAct::CompleteBindingWalk : HashedAct::FinishScan);
    } else if (bindings) {
        CommandFingerprint hash;
        hash.add(std::string_view(bindings->generation));
        hash.add(std::string_view(bindings->stamp));
        hash.add(command.expectedFrontier.has_value());
        if (command.expectedFrontier) hash.add(*command.expectedFrontier);
        hash.add(bindings->scanRun);
        hash.add(bindings->fileTags);
        hash.add(bindings->recordingMbids);
        hash.add(bindings->localMoves);
        hash.add(bindings->restoredBindings);
        hash.add(bindings->localContentMatch);
        hash.add(bindings->changeLimit);
        hash.add(bindings->roots.size());
        for (const auto &root : bindings->roots) hash.add(std::string_view(root));
        if (const auto &selection = bindings->selection) {
            for (const auto &subjects : {&selection->fileClaims, &selection->recordingKeys}) {
                hash.add(subjects->size());
                for (const auto &subject : *subjects) hash.add(std::string_view(subject));
            }
        }
        body = hash.result(HashedAct::FileBindings);
    } else if (restore) {
        if (!restore->proof) fail(CoreErrorCode::Rejected, "Missing local restore proof");
        CommandFingerprint hash;
        const auto &proof = *restore->proof;
        for (const auto *part : {&proof.destination(), &proof.generation(), &proof.origin(), &proof.stamp(), &proof.bundleDigest()})
            hash.add(std::string_view(*part));
        hash.add(proof.sources().size());
        for (const auto &source : proof.sources()) {
            for (const auto *part : {&source.file, &source.target, &source.recording, &source.evidence, &source.root,
                     &source.relative, &source.rootDevice, &source.rootInode, &source.digest})
                hash.add(std::string_view(*part));
            hash.add(source.heads.size());
            for (const auto &head : source.heads) hash.add(std::string_view(head));
            hash.add(source.playHeads.size());
            for (const auto &head : source.playHeads) hash.add(std::string_view(head));
        }
        body = hash.result(HashedAct::BindingRestore);
    } else if (proposeLink) {
        CommandFingerprint hash;
        hash.add(std::string_view(proposeLink->extension));
        hash.add(std::string_view(proposeLink->connection));
        hash.add(std::string_view(proposeLink->listing));
        hash.add(std::string_view(proposeLink->recording));
        hash.add(std::span<const std::uint8_t>(proposeLink->evidence));
        hash.add(command.expectedFrontier.has_value());
        if (command.expectedFrontier) hash.add(*command.expectedFrontier);
        body = hash.result(HashedAct::ProposeListingLink);
    } else if (reconcile) {
        CommandFingerprint hash;
        hash.add(command.expectedFrontier.has_value());
        if (command.expectedFrontier) hash.add(*command.expectedFrontier);
        hash.add(static_cast<std::uint64_t>(reconcile->at));
        hash.add(reconcile->enabledRoots.size());
        for (const auto &root : reconcile->enabledRoots) hash.add(std::string_view(root));
        hash.add(reconcile->links.size());
        for (const auto &proof : reconcile->links) {
            for (const auto *part : {&proof.legacyFile, &proof.legacyRecording, &proof.scannerFile,
                     &proof.scannerRecording, &proof.captureEvidence, &proof.path})
                hash.add(std::string_view(*part));
            addSignature(hash, proof.witness.signature);
            hash.add(proof.witness.device);
            hash.add(proof.witness.inode);
            hash.add(static_cast<std::uint64_t>(proof.witness.ctimeSeconds));
            hash.add(static_cast<std::uint64_t>(proof.witness.ctimeNanoseconds));
            hash.add(static_cast<std::uint64_t>(proof.witnessDurationMs));
        }
        body = hash.result(HashedAct::ReconcileLegacyIdentities);
    } else if (carry) {
        CommandFingerprint hash;
        for (const auto *list : {&carry->enabledRoots, &carry->evidence}) {
            hash.add(list->size());
            for (const auto &item : *list) hash.add(std::string_view(item));
        }
        body = hash.result(HashedAct::CarryLegacyFiles);
    } else if (adHoc) {
        body = fingerprint(*adHoc);
    } else if (chromaprint) {
        body = fingerprint(*chromaprint);
    } else if (audioMatch) {
        body = fingerprint(*audioMatch);
    } else if (resolveMatch) {
        body = fingerprint(*resolveMatch);
    } else if (authorityRes) {
        body = fingerprint(*authorityRes);
    } else if (acoustIdCand) {
        body = fingerprint(*acoustIdCand);
    } else if (artworkObs) {
        body = fingerprint(*artworkObs);
    } else if (artworkObsBatch) {
        body = fingerprint(*artworkObsBatch);
    } else if (listingFp) {
        body = fingerprint(*listingFp);
    } else if (convertObs) {
        body = fingerprint(*convertObs);
    } else {
        if (trust->decision != UserTrust::Grant && trust->decision != UserTrust::Revoke)
            fail(CoreErrorCode::Rejected, "Invalid Core trust decision");
        setMember(act, "origin", stringValue(trust->origin));
        setMember(act, "grant", Value{trust->decision == UserTrust::Grant});
        body = encodeRecord(act);
    }

    GraphBudget budget(cancelled);
    std::optional<EditGroup> group;
    {
        Query prior(db, "SELECT kind,body,accepted_frontier,result FROM ops_command WHERE client_id=?1", command.id);
        if (prior.next()) {
            if (prior.text(0) != kind || !std::ranges::equal(prior.bytes(1), body))
                fail(CoreErrorCode::Rejected, (edit || observationEdit) ? "WRITE-EDIT-REUSED" : "CORE-COMMAND-ID-REUSED");
            auto outcome = previousOutcome(db, prior);
            if (bool(outcome.bindings) != bool(bindings) || bool(outcome.fileCapture) != bool(capture) || bool(outcome.observation) != bool(observation) || bool(outcome.fileScan) != bool(scan)
                || bool(outcome.linkProposal) != bool(proposeLink) || bool(outcome.adHocFile) != bool(adHoc)
                || bool(outcome.evidenceId) != bool(chromaprint || artworkObs || listingFp)
                || outcome.evidenceIds.size() != (artworkObsBatch ? artworkObsBatch->observations.size() : 0)
                || bool(outcome.audioMatch) != bool(audioMatch)
                || bool(outcome.authorityResolution) != bool(authorityRes)
                || bool(outcome.conversion) != bool(convertObs)
                || outcome.filePlacements.size() != (placements ? placements->files.size() : 0))
                fail(CoreErrorCode::Storage, "Core receipt result does not match the command");
            if (convertObs) {
                const auto &receipt = *outcome.conversion;
                Query applied(db, R"(SELECT frontier_after FROM ops_observation_identity_conversion
                    WHERE plan_digest=?1 AND sentinel_id=?2)", convertObs->confirmDigest,
                    std::string(identityConversionSentinelPrefix) + convertObs->confirmDigest);
                if (receipt.planDigest != convertObs->confirmDigest || !applied.next()
                    || applied.integer(0) != prior.integer(2)
                    || receipt.frontierAfter != *outcome.acceptedFrontier
                    || receipt.frontierBefore > receipt.frontierAfter)
                    fail(CoreErrorCode::Storage, "Identity conversion receipt does not match the applied plan");
            }
            if ((edit && !local) || observationEdit) {
                const auto replayedEdit = observationEdit
                    ? EditAnnotation{readInstallation(db).listener, outcome.observation->subject,
                        observationEdit->at, observationEdit->value}
                    : *edit;
                const auto current = editGroup(db, replayedEdit, budget);
                requireReachable(reachesReceipt(db, current, outcome.revisions, budget));
                // Locally minted act fields are immutable. Only additional held
                // revisions can make the original edit incoherent.
                Query extra(db, R"(SELECT a.edit_rid FROM identity i JOIN annotation a ON a.edit_rid=i.rid
                    WHERE i.public_id=?1 LIMIT 1 OFFSET ?2)", command.id, static_cast<RowId>(outcome.revisions.size()));
                if (extra.next()) readHeldEdit(db, extra.integer(0), current, act, cancelled);
            }
            if (queue && std::holds_alternative<AppendQueueOccurrences>(queue->body))
                projectReplayedQueueAppend(db, outcome);
            return outcome;
        }
    }
    if (edit) {
        if (!local) group.emplace(editGroup(db, *edit, budget));
        if (const auto id = identityRow(db, command.id)) {
            if (local) requireReachable(false);
            auto prior = readHeldEdit(db, *id, *group, act, cancelled);
            if (!prior.revisions.empty()) return prior;
        }
    }

    Transaction tx(db);
    if (command.queueRevision && !command.queueRevision->stillCurrent())
        fail(CoreErrorCode::StaleRevision, "Queue revision is stale or invalid");
    if (command.expectedFrontier && *command.expectedFrontier != readInstallation(db).frontier)
        fail(CoreErrorCode::StaleRevision, "Core frontier does not match the command");
    CoreCommandOutcome outcome;
    CatalogueCommit commit{};
    bool observationChanged = false;
    bool listingOnly = false;
    if (radio) {
        commit = writeRadioAnnotations(db, *radio, cancelled);
        outcome = {commit.frontier, commit.changed, false, {}};
    } else if (album) {
        outcome = rateReleases(db, *album, cancelled, commit);
    } else if (queue) {
        outcome = writeQueue(db, *queue, cancelled);
    } else if (playlist) {
        outcome = writePlaylist(db, *playlist, cancelled);
    } else if (edit) {
        bool previousRating = false;
        if (local) {
            const auto installation = readInstallation(db);
            if (edit->listener != installation.listener || (local->value.score && *local->value.score > 100))
                fail(CoreErrorCode::Rejected, "Invalid local recording rating");
            group.emplace(editGroup(db, *edit, budget));
            if (local->expectedSubject) {
                checkAnnotationSubject(db, *local->expectedSubject);
                if (!std::ranges::binary_search(group->subjects.members, *local->expectedSubject))
                    fail(CoreErrorCode::StaleRevision, "The selected recording binding changed");
            }
            checkLocalRatingSelection(db, local->selected, group->subjects, cancelled);
            previousRating = !originalHeads(db, *group, "rating/1", budget).empty();
        }
        outcome = mintEdit(db, command.id, *edit, std::move(act), *group, cancelled, commit);
        if (local)
            outcome.ratingTargets = keepRatingIntents(db, command.id, *edit, local->selected,
                group->listeners, group->subjects, previousRating, outcome.revisions, cancelled);
    } else if (intent) {
        changeRatingIntent(db, *intent, command.id);
        outcome = {readInstallation(db).frontier, true, false, {}};
    } else if (split) {
        commit = splitRatingBinding(db, split->acceptedLink, command.id, cancelled);
        outcome = {commit.frontier, commit.changed, false, {command.id}};
    } else if (difference) {
        const auto target = resolveRatingDifference(db, *difference, command.id);
        outcome = {readInstallation(db).frontier, true, false, {}};
        outcome.ratingTargets.push_back(target);
    } else if (batch) {
        commit = acceptBatch(db, *batch, cancelled);
        outcome = {commit.frontier, commit.changed, false, {}};
    } else if (observation) {
        if (observationEdit) requireReachable(!identityRow(db, command.id));
        outcome = admitObservation(db, *observation->selection(), cancelled, commit, listingOnly);
        observationChanged = commit.changed;
        if (observationEdit) {
            const auto installation = readInstallation(db);
            const EditAnnotation accepted{installation.listener, outcome.observation->subject,
                observationEdit->at, observationEdit->value};
            checkIdentity(accepted.subject, "recording");
            const auto targets = editGroup(db, accepted, budget);
            CatalogueCommit annotation;
            auto edited = mintEdit(db, command.id, accepted, std::move(act), targets, cancelled, annotation);
            commit.frontier = annotation.frontier;
            commit.changed |= annotation.changed;
            commit.invalidation.annotations = std::move(annotation.invalidation.annotations);
            if (commit.changedReleases && annotation.changedReleases)
                std::ranges::move(*annotation.changedReleases, std::back_inserter(*commit.changedReleases));
            else
                commit.changedReleases.reset();
            std::ranges::move(annotation.invalidation.holdings, std::back_inserter(commit.invalidation.holdings));
            outcome.acceptedFrontier = edited.acceptedFrontier;
            outcome.changed = commit.changed;
            outcome.revisions = std::move(edited.revisions);
        }
    } else if (scan) {
        outcome = {readInstallation(db).frontier, true, false, {}};
        outcome.fileScan = beginFileScan(db, *scan);
    } else if (placements) {
        auto written = updateFilePlacements(db, *placements, cancelled);
        outcome = {readInstallation(db).frontier, written.changed, false, {}};
        outcome.filePlacements = std::move(written.handles);
        commit.changedLocalFiles = std::move(written.changedLocalFiles);
        commit.changedReleases.emplace();
    } else if (capture) {
        auto admitted = admitFileCapture(db, *capture, cancelled, commit);
        outcome = {commit.frontier, true, false, {}};
        outcome.fileCapture = std::move(admitted);
    } else if (defer) {
        deferFileCapture(db, *defer);
        commit.changedLocalFiles.push_back(defer->target.handle.file);
        commit.changedReleases.emplace();
        outcome = {readInstallation(db).frontier, true, false, {}};
    } else if (clearPending) {
        const bool changed = clearPendingFileCaptures(db, commit.changedLocalFiles, cancelled);
        outcome = {readInstallation(db).frontier, changed, false, {}};
    } else if (finish) {
        commit.changedFileRoot = finishFileScan(db, *finish);
        commit.changedReleases.emplace();
        outcome = {readInstallation(db).frontier, true, false, {}};
    } else if (bindings) {
        outcome = applyFileBindings(db, command.id, *bindings, cancelled, commit);
        carryAlbumRatings(db, command.id, cancelled, commit, outcome);
    } else if (restore) {
        outcome = stageBindingRestore(db, *restore);
    } else if (proposeLink) {
        outcome = proposeListingLink(db, *proposeLink, cancelled, commit);
    } else if (reconcile) {
        outcome = admitLegacyIdentityReconciliation(db, *reconcile, reconcileContext, cancelled, commit);
    } else if (carry) {
        commit.changedLocalFiles = carryLegacyFiles(db, *carry, cancelled);
        outcome = {readInstallation(db).frontier, !commit.changedLocalFiles.empty(), false, {}};
    } else if (adHoc) {
        outcome = admitAdHocLocalFile(db, *adHoc, cancelled, commit);
    } else if (chromaprint) {
        outcome = admitFileChromaprint(db, *chromaprint, cancelled, commit);
    } else if (audioMatch) {
        outcome = admitAudioMatch(db, *audioMatch, cancelled, commit);
    } else if (resolveMatch) {
        outcome = resolveAudioMatch(db, *resolveMatch, cancelled, commit);
    } else if (authorityRes) {
        outcome = admitAuthorityResolution(db, *authorityRes, cancelled, commit);
    } else if (acoustIdCand) {
        outcome = admitAcoustIdCandidates(db, *acoustIdCand, cancelled, commit);
    } else if (artworkObs) {
        outcome = admitArtworkObservation(db, *artworkObs, cancelled, commit);
    } else if (artworkObsBatch) {
        outcome = admitArtworkObservations(db, *artworkObsBatch, cancelled, commit);
    } else if (listingFp) {
        outcome = admitListingChromaprint(db, *listingFp, cancelled, commit);
    } else if (convertObs) {
        outcome = executeExtensionObservationConversion(
            db, coreFilePath ? *coreFilePath : std::filesystem::path{}, *convertObs, cancelled, commit);
    } else {
        commit = changeUserTrust(db, trust->origin, trust->decision, cancelled);
        outcome = {commit.frontier, commit.changed, false, {}};
    }
    // These commands write catalogue rows outside the admitted batch, or change
    // how every row is read.
    if (reconcile || adHoc || convertObs || trust || clearPending) commit.changedReleases.reset();
    const bool ratingContextOnly = batch && !batch->records.empty()
        && std::ranges::all_of(batch->records, [](const CatalogueItem &item) {
            if (item.kind != RecordKind::Evidence) return false;
            const auto decoded = decodeRecord(item.body);
            return textMember(decoded, "kind") == "rating-context/1";
        });
    if (!bindings) {
        if ((batch && !ratingContextOnly) || observation || trust || capture || split || proposeLink || reconcile
            || audioMatch || resolveMatch || authorityRes || acoustIdCand || artworkObs || artworkObsBatch || listingFp || convertObs)
            queueBindingChanges(db, commit.invalidation);
        if (placements)
            for (const auto &file : commit.changedLocalFiles) queueBindingFile(db, file);
    }
    outcome.catalogueChanged = observationChanged || capture || defer || commit.changedFileRoot
        || ((placements || bindings || clearPending || convertObs || carry) && outcome.changed)
        || ((radio || split || (batch && !ratingContextOnly) || trust || proposeLink || reconcile
            || audioMatch || resolveMatch || authorityRes || acoustIdCand || artworkObs || artworkObsBatch || listingFp) && commit.changed);
    const auto encoded = encodeOutcome(outcome);
    write(db, "INSERT INTO ops_command VALUES(?1,?2,?3,?4,?5)", command.id, kind, ByteView(body),
        ByteView(encoded.result), static_cast<RowId>(*outcome.acceptedFrontier));
    for (const auto &chunk : encoded.chunks) {
        write(db, "INSERT INTO ops_command VALUES(?1,?2,?3,?4,?5)", chunk.clientId, kind,
            ByteView(chunk.body), ByteView(chunk.result), static_cast<RowId>(*outcome.acceptedFrontier));
    }
    const bool obligation = recordInvalidation(db, commit);
    recordStamp(db);
    checkCancelled(cancelled);
    // Keep notifications for playlist display, saved queues and routing. The
    // durable browse stamp covers captured files, editions, aliases and
    // personal state. Standalone service evidence has none of those inputs.
    bool advanceBrowse = outcome.catalogueChanged;
    const auto &scope = commit.invalidation;
    const bool artworkCommand = artworkObs || artworkObsBatch;
    if (advanceBrowse && !observationEdit && (listingOnly || listingFp || artworkCommand)
        && scope.aliases.empty() && scope.annotations.empty() && !scope.trust
        && commit.changedListingInstances.empty() && commit.changedLocalFiles.empty() && !commit.changedFileRoot
        && std::ranges::all_of(scope.links, [&](const LinkKey &link) {
            return artworkCommand ? link.relation == "depicted-by" || link.relation == "similar-cover"
                                  : link.relation == "listing-of";
        })) {
        if (artworkCommand) {
            advanceBrowse = false;
        } else {
            const auto &recording = listingFp ? listingFp->recording : outcome.observation->subject;
            const auto indexed = readSourceGroup(db, recording);
            advanceBrowse = Query(db, R"(SELECT 1 FROM identity i JOIN alias a ON a.member_rid=i.rid
                WHERE i.public_id=?1 AND a.relation='same-as')", recording).next()
                || (indexed && std::ranges::any_of(indexed->sources, [](const IndexedSource &source) {
                    return source.accepted.kind != RecordingSourceKind::Listing;
                }));
        }
    }
    commitSources(tx, commit, advanceBrowse);
    invalidated = obligation;
    return outcome;
}

}
