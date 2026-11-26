#include "domain/DomainCommands.h"

#include "domain/CoreViewsInternal.h"
#include "domain/CorePlaylists.h"
#include "domain/FileCapturesSql.h"
#include "domain/binding/BindingWriter.h"
#include "domain/binding/FileContentProof.h"
#include "domain/binding/LocalBindingRestore.h"
#include "domain/FilePlacementsSql.h"
#include "domain/PairProtocol.h"
#include "domain/RatingIntentsSql.h"
#include "extensions/CatalogueObservation.h"
#include "musicdata/ReaderRules.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QtEndian>

#include <algorithm>
#include <limits>
#include <map>
#include <set>

namespace muzaiten::domain {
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
    FileRootCapture = 20, RootFilePlacements = 21, RootRereadPlacements = 22 };

class CommandFingerprint {
public:
    void add(std::uint64_t n)
    {
        char bytes[sizeof n];
        qToBigEndian(n, bytes);
        hash.addData(QByteArrayView(bytes, sizeof bytes));
    }

    void add(QByteArrayView bytes)
    {
        add(static_cast<std::uint64_t>(bytes.size()));
        hash.addData(bytes);
    }

    Bytes result(std::optional<HashedAct> act = {}) const
    {
        const auto digest = hash.resultView();
        Bytes body;
        body.reserve(static_cast<std::size_t>(digest.size()) + act.has_value());
        if (act) body.push_back(static_cast<std::uint8_t>(*act));
        body.insert(body.end(), digest.begin(), digest.end());
        return body;
    }

private:
    QCryptographicHash hash{QCryptographicHash::Sha256};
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
        body.add(QByteArrayView(*part));
    body.add(batch.records.size());
    for (const auto &record : batch.records) {
        checkCancelled(cancelled);
        if (static_cast<unsigned>(record.kind) >= static_cast<unsigned>(RecordKind::Count))
            fail(CoreErrorCode::Rejected, "Unknown catalogue record kind");
        const auto name = recordName(record.kind);
        body.add(QByteArrayView(name.data(), static_cast<qsizetype>(name.size())));
        body.add(QByteArrayView(reinterpret_cast<const char *>(record.body.data()),
            static_cast<qsizetype>(record.body.size())));
    }
    return body.result();
}

Bytes fingerprint(const ExtensionCatalogue::PreparedObservation &observation)
{
    const auto act = observation.encodeAct();
    CommandFingerprint hash;
    hash.add(QByteArrayView(reinterpret_cast<const char *>(act.data()), static_cast<qsizetype>(act.size())));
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
    explicit ObservationCoordinate(const ExtensionCatalogue::ObservationIdentity &key)
        : extension(key.extension.toStdString()), account(key.account.toStdString()),
          service(key.ref.service.toStdString()), item(key.ref.item.toStdString()), opaqueKey(key.ref.key.toStdString()),
          subjectKind(static_cast<RowId>(key.subjectKind)), recordKind(recordName(key.recordKind))
    {}

    std::optional<std::string> find(const Database &db) const
    {
        Query row(db, R"(SELECT public_id FROM ops_observation_identity
            WHERE extension=?1 AND account=?2 AND service=?3 AND item=?4 AND opaque_key=?5
                AND subject_kind=?6 AND record_kind=?7)", extension, account, service, item, opaqueKey, subjectKind, recordKind);
        if (!row.next()) return {};
        return std::string(row.text(0));
    }

    void insert(const Database &db, std::string_view id) const
    {
        write(db, "INSERT INTO ops_observation_identity VALUES(?1,?2,?3,?4,?5,?6,?7,?8)",
            extension, account, service, item, opaqueKey, subjectKind, recordKind, id);
    }

    std::string extension, account, service, item, opaqueKey;
    RowId subjectKind;
    std::string_view recordKind;
};

CoreCommandOutcome admitObservation(const Database &db, const ExtensionCatalogue::PreparedObservation &observation,
    const std::function<bool()> &cancelled, CatalogueCommit &commit)
{
    ExtensionCatalogue::ObservationAssignments assignments;
    std::vector<std::pair<ObservationCoordinate, std::string>> fresh;
    const auto &keys = observation.requiredIdentities();
    for (const auto &key : keys) {
        checkCancelled(cancelled);
        ObservationCoordinate coordinate(key);
        auto id = coordinate.find(db);
        if (!id) {
            id = mintUnused(db, coordinate.recordKind);
            fresh.emplace_back(std::move(coordinate), *id);
        }
        assignments.insert(key, std::move(*id));
    }
    const auto evidence = mintUnused(db, "evidence");
    const auto at = QDateTime::currentMSecsSinceEpoch();
    const auto batch = observation.materialize(assignments, {evidence, readInstallation(db).writerOrigin, at});
    if (!batch) fail(CoreErrorCode::Rejected, "Invalid prepared catalogue observation");
    commit = acceptBatch(db, *batch, cancelled);
    for (const auto &[key, id] : fresh) key.insert(db, id);

    ObservationAdmission result{assignments.value(keys[0]), assignments.value(keys[1]), evidence, {}};
    for (qsizetype index = 2; index < keys.size(); ++index)
        result.artists.push_back(assignments.value(keys[index]));
    return {commit.frontier, commit.changed, false, {}, std::move(result)};
}

void addScan(CommandFingerprint &body, const FileScanToken &scan)
{
    body.add(scan.root);
    body.add(scan.epoch);
    body.add(QByteArrayView(scan.generation));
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
    body.add(QByteArrayView(target.relativePath));
    body.add(QByteArrayView(target.handle.file));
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
    body.add(tags.path.toUtf8());
    body.add(tags.size);
    body.add(tags.modified);
    body.add(tags.duration);
    body.add(static_cast<std::uint64_t>(tags.bitrate));
    body.add(static_cast<std::uint64_t>(tags.sampleRate));
    body.add(static_cast<std::uint64_t>(tags.channels));
    body.add(static_cast<std::uint64_t>(tags.bitDepth));
    body.add(tags.codec.toUtf8());
    body.add(tags.archive);
    body.add(tags.archiveSize);
    if (const auto &proof = command.content) {
        body.add(proof->root().device);
        body.add(proof->root().inode);
        body.add(QByteArrayView(proof->whole().sha256));
        body.add(proof->pcm().has_value());
        if (const auto &pcm = proof->pcm()) {
            body.add(QByteArrayView(pcm->sha256));
            body.add(pcm->sampleRate);
            body.add(pcm->frames);
        }
        body.add(proof->duration());
        for (const auto &field : proof->description()) body.add(QByteArrayView(field));
        return body.result(HashedAct::FileContent);
    }
    if (const auto &root = command.rootIdentity) {
        body.add(root->device);
        body.add(root->inode);
        return body.result(HashedAct::FileRootCapture);
    }
    return body.result(HashedAct::FileCapture);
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
        body.add(QByteArrayView(file.relativePath));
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

Bytes encodeOutcome(const CoreCommandOutcome &outcome)
{
    auto body = object();
    setMember(body, "changed", Value{outcome.changed});
    setMember(body, "revisions", idArray(outcome.revisions));
    if (const auto &observation = outcome.observation) {
        auto value = object();
        setMember(value, "subject", stringValue(observation->subject));
        setMember(value, "listing", stringValue(observation->listing));
        setMember(value, "evidence", stringValue(observation->evidence));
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
    return encodeRecord(body);
}

CoreCommandOutcome previousOutcome(const Query &row)
{
    using musicdata::get;
    const auto body = decodeRecord(row.bytes(3), CatalogueBatch::maxBytes);
    const auto *changed = get<bool>(member(body, "changed"));
    const auto *ids = get<Value::Array>(member(body, "revisions"));
    if (!changed || !ids || row.integer(2) < 0) fail(CoreErrorCode::Storage, "Invalid Core command receipt");
    CoreCommandOutcome outcome{static_cast<std::uint64_t>(row.integer(2)), *changed, true, {}};
    for (const auto &id : *ids) outcome.revisions.emplace_back(asText(id));
    if (const auto *value = member(body, "observation")) {
        const auto subject = textMember(*value, "subject");
        const auto listing = textMember(*value, "listing");
        const auto evidence = textMember(*value, "evidence");
        const auto *artists = get<Value::Array>(member(*value, "artists"));
        if (subject.empty() || listing.empty() || evidence.empty() || !artists)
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

bool listingOwnedByExtension(const Database &db, std::string_view extension, std::string_view connection,
    std::string_view listing)
{
    if (extension.empty() || prefix(listing) != "listing") return false;
    Query obs(db, R"(SELECT extension,account FROM ops_observation_identity
        WHERE public_id=?1 AND record_kind='listing')", listing);
    if (obs.next()) return obs.text(0) == extension && obs.text(1) == connection;
    Query rec(db, R"(SELECT r.body FROM identity i JOIN entity e USING(rid) JOIN record r USING(rid)
        WHERE i.public_id=?1 AND e.kind='listing')", listing);
    if (!rec.next()) return false;
    const auto body = decodeRecord(rec.bytes(0));
    const auto instance = textMember(body, "instance");
    if (instance.empty() || (connection.empty() && textMember(body, "scope") == "account")) return false;
    std::string expected(extension);
    expected.push_back('/');
    if (!connection.empty()) {
        expected.append(connection);
        expected.push_back('/');
    }
    return instance.starts_with(expected);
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

    if (!listingOwnedByExtension(db, proposal.extension, proposal.connection, proposal.listing))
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
    const auto nowMs = static_cast<std::uint64_t>(std::max<qint64>(0, QDateTime::currentMSecsSinceEpoch()));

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

}

CoreCommandOutcome executeCoreCommand(const Database &db, const CoreCommand &command,
    const std::function<bool()> &cancelled, bool &invalidated,
    const std::function<void(Transaction &, const CatalogueCommit &)> &commitSources)
{
    if (command.id.empty() || command.id.size() > 128)
        fail(CoreErrorCode::Rejected, "Invalid Core command ID");
    checkCancelled(cancelled);
    const auto *radio = std::get_if<EditRadioAnnotations>(&command.body);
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
    const auto *observation = std::get_if<AdmitObservation>(&command.body);
    const auto *scan = std::get_if<BeginFileScan>(&command.body);
    const auto *placements = std::get_if<UpdateFilePlacements>(&command.body);
    const auto *capture = std::get_if<CompleteFileCapture>(&command.body);
    const auto *defer = std::get_if<DeferFileCapture>(&command.body);
    const auto *finish = std::get_if<FinishFileScan>(&command.body);
    const auto *bindings = std::get_if<ApplyFileBindings>(&command.body);
    const auto *restore = std::get_if<StageFileBindingRestore>(&command.body);
    const auto *proposeLink = std::get_if<ProposeListingLink>(&command.body);
    const std::string_view kind = edit ? "annotation" : trust ? "trust" : "catalogue";

    auto act = object();
    Bytes body;
    if (radio) {
        const auto key = radioAnnotationKind(radio->key);
        if (key.empty() || radio->values.empty() || radio->values.size() > CatalogueBatch::maxRecords)
            fail(CoreErrorCode::Rejected, "Invalid radio annotations");
        CommandFingerprint hash;
        hash.add(QByteArrayView(key.data(), key.size()));
        hash.add(radio->at);
        for (const auto &[subject, value] : radio->values) {
            hash.add(QByteArrayView(subject));
            hash.add(value);
        }
        body = hash.result(HashedAct::RadioAnnotation);
    } else if (playlist || queue) {
        const auto input = queue ? queueFingerprint(*queue, command.expectedFrontier)
                                 : playlistFingerprint(*playlist, command.expectedFrontier);
        CommandFingerprint hash;
        hash.add(QByteArrayView(reinterpret_cast<const char *>(input.data()), static_cast<qsizetype>(input.size())));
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
            hash.add(QByteArrayView(reinterpret_cast<const char *>(body.data()), static_cast<qsizetype>(body.size())));
            for (const auto *id : {&edit->listener, &edit->subject, &local->selected.file})
                hash.add(QByteArrayView(*id));
            hash.add(local->selected.version);
            if (local->selected.selectedSource) {
                const auto native = encodeRatingWitness(*local->selected.selectedSource);
                hash.add(QByteArrayView(reinterpret_cast<const char *>(native.data()), static_cast<qsizetype>(native.size())));
            }
            if (local->expectedSubject) {
                hash.add("expected-subject");
                hash.add(QByteArrayView(*local->expectedSubject));
            }
            body = hash.result(HashedAct::LocalRating);
        }
    } else if (intent) {
        if (intent->intent <= 0 || (intent->action != ChangeRatingIntent::Action::Claim
            && intent->action != ChangeRatingIntent::Action::Cancel && intent->action != ChangeRatingIntent::Action::Apply)
            || (intent->action == ChangeRatingIntent::Action::Apply
                ? intent->observedVersion.value_or(0) <= 0 || (!intent->observedBasis.isEmpty() && intent->observedBasis.size() != 32)
                : intent->observedVersion.has_value() || !intent->observedBasis.isEmpty()))
            fail(CoreErrorCode::Rejected, "Invalid rating intent operation");
        CommandFingerprint hash;
        hash.add(intent->intent);
        hash.add(static_cast<std::uint64_t>(intent->action));
        hash.add(intent->previousAttempt.has_value());
        if (intent->previousAttempt) {
            if (intent->previousAttempt->empty()) fail(CoreErrorCode::Rejected, "Empty rating attempt");
            hash.add(QByteArrayView(*intent->previousAttempt));
        }
        if (intent->observedVersion) hash.add(*intent->observedVersion);
        if (!intent->observedBasis.isEmpty()) hash.add(QByteArrayView(intent->observedBasis));
        body = hash.result(HashedAct::RatingIntent);
    } else if (split) {
        checkIdentity(command.id, "link");
        checkIdentity(split->acceptedLink, "link");
        CommandFingerprint hash;
        hash.add(QByteArrayView(split->acceptedLink));
        body = hash.result(HashedAct::RatingSplit);
    } else if (difference) {
        checkIdentity(command.id, "edit");
        checkIdentity(difference->selection.file, "file");
        checkIdentity(difference->selection.recording, "recording");
        if (difference->selection.basis.size() != 32)
            fail(CoreErrorCode::Rejected, "Invalid rating decision witness");
        CommandFingerprint hash;
        hash.add(QByteArrayView(difference->selection.recording));
        hash.add(QByteArrayView(difference->selection.file));
        if (difference->selection.split) {
            checkIdentity(*difference->selection.split, "link");
            hash.add(QByteArrayView(*difference->selection.split));
        }
        hash.add(QByteArrayView(difference->selection.basis));
        hash.add(difference->apply);
        body = hash.result(HashedAct::RatingDifference);
    } else if (batch) {
        body = fingerprint(*batch, cancelled);
    } else if (observation) {
        if (!observation->selection()) fail(CoreErrorCode::Rejected, "Missing checked catalogue observation");
        body = fingerprint(*observation->selection());
    } else if (scan) {
        CommandFingerprint root;
        root.add(QByteArrayView(scan->absoluteRoot));
        body = root.result(HashedAct::FileScan);
    } else if (placements) {
        body = fingerprint(*placements);
    } else if (capture) {
        body = fingerprint(*capture);
    } else if (defer) {
        CommandFingerprint hash;
        addTarget(hash, defer->target);
        body = hash.result(HashedAct::DeferCapture);
    } else if (finish) {
        CommandFingerprint hash;
        addScan(hash, finish->scan);
        hash.add(finish->succeeded);
        // The unobserved body retains its schema-9 receipt identity.
        if (finish->availability != ScanRootAvailability::Unobserved)
            hash.add(static_cast<std::uint64_t>(finish->availability));
        if (const auto &walk = finish->walk) {
            addScan(hash, walk->scan());
            hash.add(QByteArrayView(walk->root()));
            hash.add(walk->identity().device);
            hash.add(walk->identity().inode);
            hash.add(walk->overLimit());
            hash.add(walk->changes().size());
            for (const auto &change : walk->changes()) {
                hash.add(QByteArrayView(change.relativePath));
                hash.add(change.expectedVersion.value_or(0));
                hash.add(change.signature.has_value());
                if (change.signature) addSignature(hash, *change.signature);
                hash.add(change.reread);
            }
        }
        body = hash.result(finish->walk ? HashedAct::CompleteBindingWalk : HashedAct::FinishScan);
    } else if (bindings) {
        CommandFingerprint hash;
        hash.add(QByteArrayView(bindings->generation));
        hash.add(QByteArrayView(bindings->stamp));
        hash.add(command.expectedFrontier.has_value());
        if (command.expectedFrontier) hash.add(*command.expectedFrontier);
        hash.add(bindings->scanRun);
        hash.add(bindings->fileTags);
        hash.add(bindings->recordingMbids);
        hash.add(bindings->localMoves);
        hash.add(bindings->restoredBindings);
        hash.add(bindings->changeLimit);
        hash.add(bindings->roots.size());
        for (const auto &root : bindings->roots) hash.add(QByteArrayView(root));
        if (const auto &selection = bindings->selection) {
            for (const auto &subjects : {&selection->fileClaims, &selection->recordingKeys}) {
                hash.add(subjects->size());
                for (const auto &subject : *subjects) hash.add(QByteArrayView(subject));
            }
        }
        body = hash.result(HashedAct::FileBindings);
    } else if (restore) {
        if (!restore->proof) fail(CoreErrorCode::Rejected, "Missing local restore proof");
        CommandFingerprint hash;
        const auto &proof = *restore->proof;
        for (const auto *part : {&proof.destination(), &proof.generation(), &proof.origin(), &proof.stamp(), &proof.bundleDigest()})
            hash.add(QByteArrayView(*part));
        hash.add(proof.sources().size());
        for (const auto &source : proof.sources()) {
            for (const auto *part : {&source.file, &source.target, &source.recording, &source.evidence, &source.root,
                     &source.relative, &source.rootDevice, &source.rootInode, &source.digest})
                hash.add(QByteArrayView(*part));
            hash.add(source.heads.size());
            for (const auto &head : source.heads) hash.add(QByteArrayView(head));
            hash.add(source.playHeads.size());
            for (const auto &head : source.playHeads) hash.add(QByteArrayView(head));
        }
        body = hash.result(HashedAct::BindingRestore);
    } else if (proposeLink) {
        CommandFingerprint hash;
        hash.add(QByteArrayView(proposeLink->extension));
        hash.add(QByteArrayView(proposeLink->connection));
        hash.add(QByteArrayView(proposeLink->listing));
        hash.add(QByteArrayView(proposeLink->recording));
        hash.add(QByteArrayView(reinterpret_cast<const char *>(proposeLink->evidence.data()),
            static_cast<qsizetype>(proposeLink->evidence.size())));
        hash.add(command.expectedFrontier.has_value());
        if (command.expectedFrontier) hash.add(*command.expectedFrontier);
        body = hash.result(HashedAct::ProposeListingLink);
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
                fail(CoreErrorCode::Rejected, edit ? "WRITE-EDIT-REUSED" : "CORE-COMMAND-ID-REUSED");
            auto outcome = previousOutcome(prior);
            if (bool(outcome.bindings) != bool(bindings) || bool(outcome.fileCapture) != bool(capture) || bool(outcome.observation) != bool(observation) || bool(outcome.fileScan) != bool(scan)
                || bool(outcome.linkProposal) != bool(proposeLink)
                || outcome.filePlacements.size() != (placements ? placements->files.size() : 0))
                fail(CoreErrorCode::Storage, "Core receipt result does not match the command");
            if (edit && !local) {
                const auto current = editGroup(db, *edit, budget);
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
    if (command.expectedFrontier && *command.expectedFrontier != readInstallation(db).frontier)
        fail(CoreErrorCode::StaleRevision, "Core frontier does not match the command");
    CoreCommandOutcome outcome;
    CatalogueCommit commit{};
    if (radio) {
        commit = writeRadioAnnotations(db, *radio, cancelled);
        outcome = {commit.frontier, commit.changed, false, {}};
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
        outcome = admitObservation(db, *observation->selection(), cancelled, commit);
    } else if (scan) {
        outcome = {readInstallation(db).frontier, true, false, {}};
        outcome.fileScan = beginFileScan(db, *scan);
    } else if (placements) {
        auto written = updateFilePlacements(db, *placements, cancelled);
        outcome = {readInstallation(db).frontier, written.changed, false, {}};
        outcome.filePlacements = std::move(written.handles);
        commit.changedLocalFiles = std::move(written.changedLocalFiles);
    } else if (capture) {
        auto admitted = admitFileCapture(db, *capture, cancelled, commit);
        outcome = {commit.frontier, true, false, {}};
        outcome.fileCapture = std::move(admitted);
    } else if (defer) {
        deferFileCapture(db, *defer);
        commit.changedLocalFiles.push_back(defer->target.handle.file);
        outcome = {readInstallation(db).frontier, true, false, {}};
    } else if (finish) {
        commit.changedFileRoot = finishFileScan(db, *finish);
        outcome = {readInstallation(db).frontier, true, false, {}};
    } else if (bindings) {
        outcome = applyFileBindings(db, command.id, *bindings, cancelled, commit);
    } else if (restore) {
        outcome = stageBindingRestore(db, *restore);
    } else if (proposeLink) {
        outcome = proposeListingLink(db, *proposeLink, cancelled, commit);
    } else {
        commit = changeUserTrust(db, trust->origin, trust->decision, cancelled);
        outcome = {commit.frontier, commit.changed, false, {}};
    }
    const bool ratingContextOnly = batch && !batch->records.empty()
        && std::ranges::all_of(batch->records, [](const CatalogueItem &item) {
            if (item.kind != RecordKind::Evidence) return false;
            const auto decoded = decodeRecord(item.body);
            return textMember(decoded, "kind") == "rating-context/1";
        });
    if (!bindings) {
        if ((batch && !ratingContextOnly) || observation || trust || capture || split || proposeLink)
            queueBindingChanges(db, commit.invalidation);
        if (placements)
            for (const auto &file : commit.changedLocalFiles) queueBindingFile(db, file);
    }
    outcome.catalogueChanged = capture || defer || commit.changedFileRoot
        || ((placements || bindings) && outcome.changed)
        || ((radio || split || (batch && !ratingContextOnly) || trust || observation || proposeLink) && commit.changed);
    if (outcome.catalogueChanged)
        db.exec("UPDATE ops_catalogue_revision SET revision=revision+1 WHERE singleton=1");
    const auto result = encodeOutcome(outcome);
    write(db, "INSERT INTO ops_command VALUES(?1,?2,?3,?4,?5)", command.id, kind, ByteView(body),
        ByteView(result), static_cast<RowId>(*outcome.acceptedFrontier));
    const bool obligation = recordInvalidation(db, commit);
    recordStamp(db);
    checkCancelled(cancelled);
    commitSources(tx, commit);
    invalidated = obligation;
    return outcome;
}

}
