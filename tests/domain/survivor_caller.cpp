#include "ProcessCoordinator.h"

#include "domain/Checkpoint.h"
#include "domain/CheckpointRestore.h"
#include "domain/CheckpointSurvivor.h"
#include "musicdata/TransformRecords.h"
#include "musicdata/TypeId.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTimer>

#include <csignal>
#include <iostream>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unistd.h>
#include <vector>

using namespace muzaiten::domain;
using namespace muzaiten::musicdata;
using enum RecordKind;

namespace {

constexpr auto recordingA = "recording_00000000000000000000000001";
constexpr auto recordingB = "recording_00000000000000000000000002";
constexpr auto recordingWal = "recording_00000000000000000000000003";
constexpr auto fileId = "file_00000000000000000000000001";
constexpr auto actorOrigin = "origin_00000000000000000000000001";
constexpr auto withheldListenId = "listen_00000000000000000000000041";
constexpr auto walListenId = "listen_00000000000000000000000042";

void require(bool condition, const char *detail)
{
    if (!condition) throw std::runtime_error(detail);
}

template<class T>
T take(CoreResult<T> value)
{
    if (!value) throw value.error();
    if constexpr (!std::is_void_v<T>) return std::move(*value);
}

template<class T, class Start>
CoreResult<T> await(Start start)
{
    QEventLoop loop;
    std::optional<CoreResult<T>> result;
    start([&](CoreResult<T> value) {
        result.emplace(std::move(value));
        loop.quit();
    });
    QTimer::singleShot(120'000, &loop, &QEventLoop::quit);
    if (!result) loop.exec();
    require(result.has_value(), "Survivor caller timed out");
    return std::move(*result);
}

template<class T, class Command>
T submit(DomainCoordinator &owner, Command command)
{
    return take(await<T>([&](auto done) { take(owner.submit(&owner, std::move(command), std::move(done))); }));
}

Value number(std::uint64_t n) { return {n}; }

CatalogueItem recordingItem(std::string_view id, std::string_view title = {})
{
    auto body = object();
    setMember(body, "id", stringValue(id));
    if (title.empty()) setMember(body, "title", withholding("public"));
    else setMember(body, "title", stringValue(title));
    return {Recording, encodeRecord(body)};
}

CatalogueItem fileItem()
{
    auto body = object();
    setMember(body, "id", stringValue(fileId));
    setMember(body, "locator", stringValue("file:///synthetic/survivor-fixture.flac"));
    return {File, encodeRecord(body)};
}

CatalogueItem evidenceItem(std::string_view id, std::string_view title, std::uint64_t at)
{
    auto body = object();
    setMember(body, "id", stringValue(id));
    setMember(body, "subject", stringValue(recordingA));
    setMember(body, "kind", stringValue("private-metadata/1"));
    setMember(body, "class", stringValue("private"));
    setMember(body, "method", stringValue("observed"));
    setMember(body, "origin", stringValue(actorOrigin));
    setMember(body, "at", number(at));
    setMember(body, "attribution", object());
    auto source = object();
    setMember(source, "file", stringValue(fileId));
    auto fields = object();
    setMember(fields, "title", stringValue(title));
    auto obs = object();
    setMember(obs, "source", std::move(source));
    setMember(obs, "fields", std::move(fields));
    setMember(body, "value", std::move(obs));
    return {Evidence, encodeRecord(body)};
}

CoreCommand admit(std::string id, std::vector<CatalogueItem> records)
{
    AdmitCatalogue batch;
    batch.records = std::move(records);
    return {std::move(id), std::move(batch), {}};
}

CoreCommandOutcome edit(DomainCoordinator &owner, std::string id, auto body)
{
    return submit<CoreCommandOutcome>(owner, CoreCommand{std::move(id), std::move(body), {}});
}

PlaylistOccurrenceInput occurrenceInput(std::string_view title, bool resolved)
{
    auto body = object();
    auto display = object();
    setMember(display, "title", stringValue(title));
    setMember(body, "display", std::move(display));
    setMember(body, "status", stringValue(resolved ? "resolved" : "missing"));
    setMember(body, "recording", resolved ? stringValue(recordingA) : Value{});
    return {encodeRecord(body)};
}

ListenCommand makeListen(std::uint64_t utc, std::string id = {}, std::string occ = {},
    std::optional<NativeListenAssociation> assoc = {})
{
    auto at = object();
    setMember(at, "utc", number(utc));
    setMember(at, "precision", stringValue("millisecond"));
    setMember(at, "anchor", stringValue("start"));
    return {.id = id.empty() ? TypeId::mint("listen").format() : std::move(id),
        .recording = recordingA, .at = encodeRecord(at), .source = {}, .expectedFrontier = {},
        .display = {}, .occurrence = std::move(occ), .snapshot = QByteArrayLiteral(R"({"title":"Synthetic"})"),
        .association = std::move(assoc)};
}

std::string hexDigest(const Digest &digest)
{
    return QByteArray(reinterpret_cast<const char *>(digest.data()),
        static_cast<qsizetype>(digest.size())).toHex().toStdString();
}

Digest parseDigest(std::string_view hex)
{
    const auto raw = QByteArray::fromHex(QByteArray::fromRawData(hex.data(), static_cast<qsizetype>(hex.size())));
    require(raw.size() == 32 && raw.toHex().toStdString() == hex, "Invalid SHA-256 digest hex");
    Digest out {};
    std::ranges::copy(raw, out.begin());
    return out;
}

const char *errorName(CoreErrorCode code)
{
    switch (code) {
    case CoreErrorCode::Unopened: return "unopened";
    case CoreErrorCode::UnsafePath: return "unsafe_path";
    case CoreErrorCode::Busy: return "busy";
    case CoreErrorCode::WrongApplication: return "wrong_application";
    case CoreErrorCode::UnknownSchema: return "unknown_schema";
    case CoreErrorCode::Rejected: return "rejected";
    case CoreErrorCode::Cancelled: return "cancelled";
    case CoreErrorCode::Storage: return "storage";
    case CoreErrorCode::MigrationRequired: return "migration_required";
    case CoreErrorCode::StaleRevision: return "stale_revision";
    case CoreErrorCode::WrongOwner: return "wrong_owner";
    case CoreErrorCode::Unheld: return "unheld";
    case CoreErrorCode::ResourceRefused: return "resource_refused";
    case CoreErrorCode::Unrouted: return "unrouted";
    case CoreErrorCode::RecoveryRequired: return "recovery_required";
    case CoreErrorCode::InvalidAncestry: return "invalid_ancestry";
    }
    return "unknown";
}

const char *storeName(SurvivorStoreKind kind)
{
    return kind == SurvivorStoreKind::Core ? "core" : "history";
}

const char *relationName(SurvivorCutRelation rel)
{
    switch (rel) {
    case SurvivorCutRelation::AtCut: return "at_cut";
    case SurvivorCutRelation::AheadOfCut: return "ahead_of_cut";
    case SurvivorCutRelation::BehindCut: return "behind_cut";
    case SurvivorCutRelation::ConflictingLineage: return "conflicting_lineage";
    case SurvivorCutRelation::Divergent: return "divergent";
    }
    return "unknown";
}

const char *witnessName(SurvivorWitnessStatus status)
{
    switch (status) {
    case SurvivorWitnessStatus::Matched: return "matched";
    case SurvivorWitnessStatus::BaselineAbsent: return "baseline_absent";
    case SurvivorWitnessStatus::UnacknowledgedCommits: return "unacknowledged_commits";
    case SurvivorWitnessStatus::Missing: return "missing";
    case SurvivorWitnessStatus::WitnessAheadOfStore: return "witness_ahead_of_store";
    case SurvivorWitnessStatus::TokenMismatch: return "token_mismatch";
    case SurvivorWitnessStatus::OriginMismatch: return "origin_mismatch";
    case SurvivorWitnessStatus::Malformed: return "malformed";
    }
    return "unknown";
}

const char *changeKindName(SurvivorChangeKind kind)
{
    switch (kind) {
    case SurvivorChangeKind::Added: return "added";
    case SurvivorChangeKind::Disclosed: return "disclosed";
    case SurvivorChangeKind::Changed: return "changed";
    case SurvivorChangeKind::Removed: return "removed";
    case SurvivorChangeKind::MissingFromSurvivor: return "missing_from_survivor";
    case SurvivorChangeKind::OlderInSurvivor: return "older_in_survivor";
    }
    return "unknown";
}

const char *categoryName(SurvivorItemCategory cat)
{
    switch (cat) {
    case SurvivorItemCategory::Holding: return "holding";
    case SurvivorItemCategory::Section: return "section";
    case SurvivorItemCategory::Trust: return "trust";
    case SurvivorItemCategory::PortablePassage: return "portable_passage";
    case SurvivorItemCategory::OrderProposal: return "order_proposal";
    case SurvivorItemCategory::RuntimeEvent: return "runtime_event";
    case SurvivorItemCategory::ListenOccurrenceWitness: return "listen_occurrence_witness";
    }
    return "unknown";
}

const char *uncertaintyName(SurvivorUncertaintyKind kind)
{
    switch (kind) {
    case SurvivorUncertaintyKind::PeerStoreUnavailable: return "peer_store_unavailable";
    case SurvivorUncertaintyKind::PeerFilePresentUninspected: return "peer_file_present_uninspected";
    case SurvivorUncertaintyKind::PeerWitnessUnverifiable: return "peer_witness_unverifiable";
    case SurvivorUncertaintyKind::InFlightPairWork: return "in_flight_pair_work";
    case SurvivorUncertaintyKind::QuarantinedPairWork: return "quarantined_pair_work";
    case SurvivorUncertaintyKind::UnsettledRatingPublication: return "unsettled_rating_publication";
    case SurvivorUncertaintyKind::PendingDeliveryAssociation: return "pending_delivery_association";
    case SurvivorUncertaintyKind::DerivedCountsNotCurrent: return "derived_counts_not_current";
    case SurvivorUncertaintyKind::UnacknowledgedLocalCommits: return "unacknowledged_local_commits";
    case SurvivorUncertaintyKind::UncommittedWalTail: return "uncommitted_wal_tail";
    case SurvivorUncertaintyKind::HotJournalRolledBack: return "hot_journal_rolled_back";
    case SurvivorUncertaintyKind::WitnessInconsistent: return "witness_inconsistent";
    case SurvivorUncertaintyKind::CheckpointPrefixSelected: return "checkpoint_prefix_selected";
    case SurvivorUncertaintyKind::CheckpointListenerUnknown: return "checkpoint_listener_unknown";
    case SurvivorUncertaintyKind::PeerOriginUnbound: return "peer_origin_unbound";
    case SurvivorUncertaintyKind::NonPortableChangesPossible: return "non_portable_changes_possible";
    }
    return "unknown";
}

QJsonObject manifestJson(const CheckpointManifest &m)
{
    QJsonArray segments;
    for (const auto &seg : m.segments) {
        segments.append(QJsonObject{{"generation", QString::fromStdString(seg.generation)},
            {"sha256", QString::fromStdString(hexDigest(seg.digest))}});
    }
    return QJsonObject{
        {"installation", QString::fromStdString(m.lineage.installation)},
        {"core_origin", QString::fromStdString(m.lineage.coreOrigin)},
        {"history_origin", QString::fromStdString(m.lineage.historyOrigin)},
        {"local_listener", m.localListener.empty() ? QJsonValue(QJsonValue::Null)
            : QJsonValue(QString::fromStdString(m.localListener))},
        {"core_frontier", qint64(m.cut.coreFrontier)},
        {"history_frontier", qint64(m.cut.historyFrontier)},
        {"applied", qint64(m.cut.applied)},
        {"segments", segments},
        {"tip", segments.last()},
    };
}

QJsonObject reportJson(const SurvivorInspectionReport &r)
{
    QJsonObject survivor{
        {"store", storeName(r.survivor.store)},
        {"installation", QString::fromStdString(r.survivor.installation)},
        {"local_listener", QString::fromStdString(r.survivor.localListener)},
        {"core_origin", QString::fromStdString(r.survivor.coreOrigin)},
        {"history_origin", r.survivor.historyOrigin
            ? QJsonValue(QString::fromStdString(*r.survivor.historyOrigin)) : QJsonValue(QJsonValue::Null)},
        {"frontier", qint64(r.survivor.frontier)},
        {"schema_version", r.survivor.schemaVersion},
    };
    QJsonObject witness{
        {"status", witnessName(r.witness.status)},
        {"file_present", r.witness.filePresent},
        {"committed_stamp_serial", qint64(r.witness.committedStampSerial)},
        {"acknowledged_serial", r.witness.acknowledgedSerial
            ? QJsonValue(qint64(*r.witness.acknowledgedSerial)) : QJsonValue(QJsonValue::Null)},
        {"detail", QString::fromStdString(r.witness.detail)},
    };
    if (r.witness.peerPin) {
        witness.insert("peer_pin", QJsonObject{
            {"origin", QString::fromStdString(r.witness.peerPin->origin)},
            {"serial", qint64(r.witness.peerPin->serial)},
            {"token", QString::fromStdString(r.witness.peerPin->token)},
        });
    }
    QJsonObject wal{
        {"wal_present", r.wal.walPresent},
        {"wal_bytes", qint64(r.wal.walBytes)},
        {"shm_present", r.wal.shmPresent},
        {"journal_present", r.wal.journalPresent},
        {"journal_bytes", qint64(r.wal.journalBytes)},
        {"committed_wal_frames", qint64(r.wal.committedWalFrames)},
        {"committed_wal_transactions", qint64(r.wal.committedWalTransactions)},
        {"uncommitted_wal_tail", r.wal.uncommittedWalTail},
        {"hot_journal_rolled_back", r.wal.hotJournalRolledBack},
    };
    QJsonObject pair{
        {"admitted", r.pair.admitted ? QJsonValue(qint64(*r.pair.admitted)) : QJsonValue(QJsonValue::Null)},
        {"settled", r.pair.settled ? QJsonValue(qint64(*r.pair.settled)) : QJsonValue(QJsonValue::Null)},
        {"quarantined", r.pair.quarantined ? QJsonValue(qint64(*r.pair.quarantined)) : QJsonValue(QJsonValue::Null)},
        {"applied", r.pair.applied ? QJsonValue(qint64(*r.pair.applied)) : QJsonValue(QJsonValue::Null)},
        {"max_receipt_core_frontier", r.pair.maxReceiptCoreFrontier
            ? QJsonValue(qint64(*r.pair.maxReceiptCoreFrontier)) : QJsonValue(QJsonValue::Null)},
        {"receipt_quarantined", r.pair.receiptQuarantined
            ? QJsonValue(qint64(*r.pair.receiptQuarantined)) : QJsonValue(QJsonValue::Null)},
        {"receipt_sequence_broken", r.pair.receiptSequenceBroken},
        {"counts_dirty", r.pair.countsDirty},
    };
    QJsonArray pendingEvents;
    for (const auto &ev : r.inFlight.pendingPairEvents) {
        QJsonArray listens;
        for (const auto &id : ev.pendingListenIds) listens.append(QString::fromStdString(id));
        pendingEvents.append(QJsonObject{
            {"sequence", qint64(ev.sequence)},
            {"core_frontier", qint64(ev.coreFrontier)},
            {"command_id", ev.commandId ? QJsonValue(QString::fromStdString(*ev.commandId)) : QJsonValue(QJsonValue::Null)},
            {"has_mixed_observation", ev.hasMixedObservation},
            {"pending_history_records", qint64(ev.pendingHistoryRecords)},
            {"pending_listen_ids", listens},
        });
    }
    QJsonObject inFlight{
        {"pending_pair_events", pendingEvents},
        {"unsettled_rating_publications", qint64(r.inFlight.unsettledRatingPublications)},
        {"pending_delivery_associations", qint64(r.inFlight.pendingDeliveryAssociations)},
    };
    QJsonArray changes;
    for (const auto &ch : r.changes) {
        changes.append(QJsonObject{
            {"category", categoryName(ch.category)},
            {"kind", changeKindName(ch.kind)},
            {"record_type", QString::fromStdString(ch.recordType)},
            {"id", QString::fromStdString(ch.id)},
            {"detail", QString::fromStdString(ch.detail)},
        });
    }
    QJsonArray uncertainties;
    for (const auto &u : r.uncertainties) {
        uncertainties.append(QJsonObject{
            {"kind", uncertaintyName(u.kind)},
            {"detail", QString::fromStdString(u.detail)},
        });
    }
    QJsonArray mismatches, divergences;
    for (const auto &s : r.lineageMismatches) mismatches.append(QString::fromStdString(s));
    for (const auto &s : r.divergenceReasons) divergences.append(QString::fromStdString(s));
    return QJsonObject{
        {"survivor", survivor},
        {"cut", manifestJson(r.cut.manifest)},
        {"cut_kind", r.cut.kind == CheckpointPointKind::Current ? "current"
            : r.cut.kind == CheckpointPointKind::Retained ? "retained" : "prefix"},
        {"relation", relationName(r.relation)},
        {"lineage_mismatches", mismatches},
        {"divergence_reasons", divergences},
        {"splice_permitted", r.splicePermitted},
        {"peer_file_present", r.peerFilePresent},
        {"closed_working_copy_used", r.closedWorkingCopyUsed},
        {"witness", witness},
        {"wal", wal},
        {"pair", pair},
        {"in_flight", inFlight},
        {"summary", QJsonObject{
            {"added", qint64(r.summary.added)},
            {"disclosed", qint64(r.summary.disclosed)},
            {"changed", qint64(r.summary.changed)},
            {"removed", qint64(r.summary.removed)},
            {"missing_from_survivor", qint64(r.summary.missingFromSurvivor)},
            {"older_in_survivor", qint64(r.summary.olderInSurvivor)},
            {"truncated", r.summary.truncated},
        }},
        {"changes", changes},
        {"uncertainties", uncertainties},
    };
}

void printJson(const QJsonObject &obj)
{
    std::cout << QJsonDocument(obj).toJson(QJsonDocument::Compact).constData() << '\n';
}

muzaiten::test::ProcessCoordinator openPair(const char *rootPath, const char *genText, DomainOpen mode)
{
    qputenv("MUZAITEN_STATE_ROOT", rootPath);
    const auto path = take(HistoryPath::checked(AppPaths::resolveProfile(), take(GenerationId::parse(genText))));
    muzaiten::test::ProcessCoordinator owner;
    take(await<void>([&](auto ready) {
        owner = muzaiten::test::makeProcessCoordinator(path, mode, std::move(ready));
    }));
    return owner;
}

int run(int argc, char **argv)
{
    require(argc >= 2, "Expected command");
    const std::string_view cmd(argv[1]);

    if (cmd == "mint") {
        std::cout << GenerationId::mint().text() << '\n';
        return 0;
    }

    if (cmd == "seed") {
        require(argc == 4, "Usage: seed <profile> <generation>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::InitializePair);
        submit<CoreCommandOutcome>(*owner, admit("seed-core", {
            recordingItem(recordingA), // title withheld!
            recordingItem(recordingB, "Second recording"),
            fileItem(),
            evidenceItem("evidence_00000000000000000000000001", "Initial obs", 1000),
        }));
        const auto active = edit(*owner, "make-active", PlaylistCommand{CreatePlaylist{
            .name = "Active list", .description = "Initial",
            .occurrences = {occurrenceInput("Track one", true), occurrenceInput("Unresolved slot", false)}}});
        const auto retiring = edit(*owner, "make-retiring", PlaylistCommand{CreatePlaylist{
            .name = "Retire later", .description = {},
            .occurrences = {occurrenceInput("Retiring slot", true)}}});
        QueueMetadata q{.key = "queue:current", .name = "Now playing", .currentIndex = 0, .playNextIndex = 1,
            .sourcePlaylist = {}, .sourceName = {}, .radioSession = {}};
        const auto currentQ = edit(*owner, "make-queue", QueueCommand{ReplaceCurrentQueue{
            q, {{{}, occurrenceInput("Queue item 1", true)}, {{}, occurrenceInput("Queue item 2", false)}}}});
        const auto firstListen = submit<NativeListenOutcome>(*owner, makeListen(100, {}, retiring.occurrenceIds.front()));

        // Seed a cross-store listen with a withheld occurrence for later History same-ID disclosure.
        auto lineage = object();
        const auto extHistory = TypeId::mint("history").format();
        setMember(lineage, "id", stringValue(extHistory));
        setMember(lineage, "listener", stringValue(TypeId::mint("listener").format()));
        setMember(lineage, "kind", stringValue("native"));
        auto at = object();
        setMember(at, "utc", number(101));
        setMember(at, "precision", stringValue("millisecond"));
        setMember(at, "anchor", stringValue("start"));
        auto withheld = object();
        setMember(withheld, "id", stringValue(withheldListenId));
        setMember(withheld, "at", std::move(at));
        setMember(withheld, "history", stringValue(extHistory));
        setMember(withheld, "origin", stringValue(actorOrigin));
        setMember(withheld, "recording", stringValue(recordingA));
        setMember(withheld, "witness", stringValue("native-player"));
        setMember(withheld, "occurrence", withholding("private"));
        AdmitCatalogue corr;
        corr.records.push_back(recordingItem(recordingA));
        const auto cross = submit<CrossStoreOutcome>(*owner, CrossStoreCommand{"seed-withheld-listen", {
            .catalogue = std::move(corr), .requiredRecording = recordingA,
            .history = {{History, encodeRecord(lineage)}, {Listen, encodeRecord(withheld)}}}});
        require(cross.historyChanged && !cross.quarantine, "Failed to seed withheld listen");

        submit<void>(*owner, HistoryRuntimeRecord{"seed-play-event", "play-event/1",
            QByteArrayLiteral(R"({"started_at":100,"track":{"title":"Seeded"}})")});

        printJson(QJsonObject{
            {"active_playlist", QString::fromStdString(*active.playlistId)},
            {"active_occ_0", QString::fromStdString(active.occurrenceIds.at(0))},
            {"active_occ_1", QString::fromStdString(active.occurrenceIds.at(1))},
            {"retiring_playlist", QString::fromStdString(*retiring.playlistId)},
            {"retiring_occ", QString::fromStdString(retiring.occurrenceIds.at(0))},
            {"current_queue", QString::fromStdString(*currentQ.playlistId)},
            {"first_listen", QString::fromStdString(firstListen.id)},
            {"ext_history", QString::fromStdString(extHistory)},
            {"withheld_listen", QString::fromLatin1(withheldListenId)},
        });
        return 0;
    }

    if (cmd == "checkpoint") {
        require(argc == 6, "Usage: checkpoint <profile> <generation> <dir> <advance|compact>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        const auto mode = std::string_view(argv[5]) == "compact" ? CheckpointMode::Compact : CheckpointMode::Advance;
        const auto outcome = take(await<CheckpointOutcome>([&](auto done) {
            take(checkpoint(*owner, owner.get(), argv[4], mode, std::move(done)));
        }));
        auto obj = manifestJson(outcome.manifest);
        obj.insert("published", outcome.published);
        printJson(obj);
        return 0;
    }

    if (cmd == "mutate-core") {
        require(argc == 7, "Usage: mutate-core <profile> <generation> <active_playlist> <active_occ_1> <retiring_playlist>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        // 1) Pure disclosure at existing recording ID + new evidence
        submit<CoreCommandOutcome>(*owner, admit("disclose-rec", {
            recordingItem(recordingA, "Disclosed Survivor Title"),
            evidenceItem("evidence_00000000000000000000000002", "Post-cut obs", 2000),
        }));
        // 2) Update existing occurrence ID in active playlist
        edit(*owner, "update-occ", PlaylistCommand{UpdatePlaylistOccurrence{
            argv[4], argv[5], occurrenceInput("Resolved at same ID", true)}});
        // 3) Retire existing playlist
        edit(*owner, "retire-list", PlaylistCommand{UpdatePlaylist{argv[6], {}, {}, true}});
        // 4) Update existing current queue cursor
        edit(*owner, "move-cursor", QueueCommand{UpdateQueueCursor{"queue:current", 1, 2}});
        // 5) Grant user trust
        edit(*owner, "grant-actor", SetOriginTrust{actorOrigin, UserTrust::Grant});
        printJson(QJsonObject{{"ok", true}});
        return 0;
    }

    if (cmd == "revoke-trust") {
        require(argc == 4, "Usage: revoke-trust <profile> <generation>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        edit(*owner, "revoke-actor", SetOriginTrust{actorOrigin, UserTrust::Revoke});
        printJson(QJsonObject{{"ok", true}});
        return 0;
    }

    if (cmd == "fork-core-only") {
        require(argc == 4, "Usage: fork-core-only <profile> <generation>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        submit<CoreCommandOutcome>(*owner, admit("fork-rec", {
            recordingItem("recording_00000000000000000000000099", "Forked recording"),
        }));
        printJson(QJsonObject{{"ok", true}});
        return 0;
    }

    if (cmd == "fork-playlist-only") {
        require(argc == 5, "Usage: fork-playlist-only <profile> <generation> <playlist>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        const auto added = edit(*owner, "fork-append-occ", PlaylistCommand{AppendPlaylistOccurrences{
            argv[4], {occurrenceInput("Forked slot", true)}}});
        printJson(QJsonObject{{"occ_id", QString::fromStdString(added.occurrenceIds.front())}});
        return 0;
    }

    if (cmd == "self-writer-refusal") {
        require(argc == 12, "Usage: self-writer-refusal <profile> <generation> <core|history> <ckpt_dir> <inst> <core_orig> <hist_orig> <gen> <sha256> <scratch>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        InspectSurvivor req;
        const std::filesystem::path dir = std::filesystem::path(argv[2]) / "data" / "generations" / argv[3];
        req.survivorFile = dir / (std::string_view(argv[4]) == "core" ? "core.sqlite" : "history.sqlite");
        req.checkpointDirectory = argv[5];
        req.lineage = {argv[6], argv[7], argv[8]};
        req.point = {argv[9], parseDigest(argv[10])};
        req.scratchDirectory = argv[11];
        const auto result = inspectSurvivor(req);
        require(!result && result.error().code == CoreErrorCode::Busy,
            "Same-process active writer was not refused with Busy");
        printJson(QJsonObject{{"code", errorName(result.error().code)},
            {"detail", QString::fromStdString(result.error().detail)}});
        return 0;
    }

    if (cmd == "mutate-history") {
        require(argc == 6, "Usage: mutate-history <profile> <generation> <ext_history> <active_occ_0>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        // 1) Disclose withheld occurrence on existing listen ID via CrossStoreCommand
        auto at = object();
        setMember(at, "utc", number(101));
        setMember(at, "precision", stringValue("millisecond"));
        setMember(at, "anchor", stringValue("start"));
        auto disclosed = object();
        setMember(disclosed, "id", stringValue(withheldListenId));
        setMember(disclosed, "at", std::move(at));
        setMember(disclosed, "history", stringValue(argv[4]));
        setMember(disclosed, "origin", stringValue(actorOrigin));
        setMember(disclosed, "recording", stringValue(recordingA));
        setMember(disclosed, "witness", stringValue("native-player"));
        setMember(disclosed, "occurrence", stringValue(argv[5]));
        AdmitCatalogue corr;
        corr.records.push_back(recordingItem(recordingA));
        const auto cross = submit<CrossStoreOutcome>(*owner, CrossStoreCommand{"disclose-listen-occ", {
            .catalogue = std::move(corr), .requiredRecording = recordingA,
            .history = {{Listen, encodeRecord(disclosed)}}}});
        require(cross.historyChanged && !cross.quarantine, "Failed to disclose listen occurrence");

        // 2) New native listen with pending delivery association
        const auto newer = submit<NativeListenOutcome>(*owner, makeListen(250, {}, argv[5],
            NativeListenAssociation{"ext.synthetic", "session-1", recordingA, argv[5], "conn-1"}));

        // 3) New checkpointed runtime event
        submit<void>(*owner, HistoryRuntimeRecord{"post-cut-play-event", "play-event/1",
            QByteArrayLiteral(R"({"started_at":250,"track":{"title":"Post-cut play"}})")});

        printJson(QJsonObject{{"new_listen", QString::fromStdString(newer.id)},
            {"applied_seq", qint64(cross.sequence)}});
        return 0;
    }

    if (cmd == "wal-crash-commit") {
        require(argc == 5 || argc == 7, "Usage: wal-crash-commit <profile> <generation> <core|history> [ext_history active_occ_0]");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        const std::string_view side(argv[4]);
        if (side == "core") {
            submit<CoreCommandOutcome>(*owner, admit("wal-core-commit", {
                recordingItem(recordingA, "WAL Disclosed Title"),
                recordingItem(recordingWal, "WAL Only Recording"),
            }));
        } else {
            if (argc == 7) {
                auto at = object();
                setMember(at, "utc", number(101));
                setMember(at, "precision", stringValue("millisecond"));
                setMember(at, "anchor", stringValue("start"));
                auto disclosed = object();
                setMember(disclosed, "id", stringValue(withheldListenId));
                setMember(disclosed, "at", std::move(at));
                setMember(disclosed, "history", stringValue(argv[5]));
                setMember(disclosed, "origin", stringValue(actorOrigin));
                setMember(disclosed, "recording", stringValue(recordingA));
                setMember(disclosed, "witness", stringValue("native-player"));
                setMember(disclosed, "occurrence", stringValue(argv[6]));
                AdmitCatalogue corr;
                corr.records.push_back(recordingItem(recordingA));
                const auto cross = submit<CrossStoreOutcome>(*owner, CrossStoreCommand{"wal-disclose-listen", {
                    .catalogue = std::move(corr), .requiredRecording = recordingA,
                    .history = {{Listen, encodeRecord(disclosed)}}}});
                require(cross.historyChanged && !cross.quarantine, "Failed WAL listen disclosure");
            }
            submit<NativeListenOutcome>(*owner, makeListen(999, walListenId));
        }
        // SIGKILL immediately after acknowledged commit so WAL frames remain uncheckpointed on disk.
        ::kill(::getpid(), SIGKILL);
        return 0;
    }

    if (cmd == "hot-journal-crash") {
        require(argc == 3, "Usage: hot-journal-crash <db-path>");
        sqlite3 *raw = nullptr;
        require(sqlite3_open_v2(argv[2], &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "sqlite3_open_v2 failed");
        require(sqlite3_exec(raw, "PRAGMA journal_mode=DELETE", nullptr, nullptr, nullptr) == SQLITE_OK, "DELETE journal failed");
        require(sqlite3_exec(raw, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK, "BEGIN failed");
        // Dirty enough data to force SQLite to materialize a real hot rollback journal on disk.
        require(sqlite3_exec(raw, "UPDATE core_meta SET frontier=frontier+999 WHERE singleton=1", nullptr, nullptr, nullptr) == SQLITE_OK, "UPDATE failed");
        require(sqlite3_exec(raw, "PRAGMA cache_size=1", nullptr, nullptr, nullptr) == SQLITE_OK, "cache_size failed");
        for (int i = 0; i < 64; ++i) {
            const auto sql = "INSERT INTO identity(public_id,required_kind) VALUES('recording_999999999999999999999999"
                + std::to_string(10 + i) + "','recording')";
            require(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK, "INSERT failed");
        }
        ::kill(::getpid(), SIGKILL);
        return 0;
    }

    if (cmd == "hold-writer") {
        require(argc == 4, "Usage: hold-writer <profile> <generation>");
        auto owner = openPair(argv[2], argv[3], DomainOpen::ExistingPair);
        std::cout << "ready" << std::endl;
        (void)std::cin.get();
        return 0;
    }

    if (cmd == "hold-sqlite-writer") {
        require(argc == 3, "Usage: hold-sqlite-writer <db-path>");
        sqlite3 *raw = nullptr;
        require(sqlite3_open_v2(argv[2], &raw, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK, "sqlite3_open_v2 failed");
        require(sqlite3_exec(raw, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) == SQLITE_OK, "BEGIN IMMEDIATE failed");
        std::cout << "ready" << std::endl;
        (void)std::cin.get();
        sqlite3_exec(raw, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_close(raw);
        return 0;
    }

    if (cmd == "restore") {
        require(argc == 10, "Usage: restore <checkpoint_dir> <inst> <core_orig> <hist_orig> <gen> <sha256> <dest> <op>");
        RestoreCheckpoint req;
        req.source = argv[2];
        req.lineage = {argv[3], argv[4], argv[5]};
        req.point = {argv[6], parseDigest(argv[7])};
        req.destination = argv[8];
        req.operation = argv[9];
        const auto outcome = take(restoreCheckpoint(req));
        printJson(QJsonObject{
            {"installation", QString::fromStdString(outcome.installed.installation)},
            {"core_origin", QString::fromStdString(outcome.installed.coreOrigin)},
            {"history_origin", QString::fromStdString(outcome.installed.historyOrigin)},
            {"listener", QString::fromStdString(outcome.listener)},
            {"replayed", outcome.replayed},
        });
        return 0;
    }

    if (cmd == "inspect") {
        require(argc >= 9, "Usage: inspect <survivor_file> <checkpoint_dir> <inst> <core_orig> <hist_orig> <gen> <sha256> [options]");
        InspectSurvivor req;
        req.survivorFile = argv[2];
        req.checkpointDirectory = argv[3];
        req.lineage = {argv[4], argv[5], argv[6]};
        req.point = {argv[7], parseDigest(argv[8])};
        CheckpointLimits limits;
        bool cancelImmediately = false;
        for (int i = 9; i < argc; ++i) {
            const std::string_view arg(argv[i]);
            if (arg == "--accept-prefix") {
                req.acceptPrefix = true;
            } else if (arg == "--cancel") {
                cancelImmediately = true;
            } else if (arg == "--expect" && i + 1 < argc) {
                const std::string_view store(argv[++i]);
                if (store == "core") req.expectedStore = SurvivorStoreKind::Core;
                else if (store == "history") req.expectedStore = SurvivorStoreKind::History;
                else require(false, "Unknown --expect store");
            } else if (arg == "--lease" && i + 1 < argc) {
                req.leaseFile = argv[++i];
            } else if (arg == "--scratch" && i + 1 < argc) {
                req.scratchDirectory = argv[++i];
            } else if (arg == "--scratch-bytes" && i + 1 < argc) {
                limits.scratchBytes = std::stoull(argv[++i]);
            } else if (arg == "--max-changes" && i + 1 < argc) {
                req.maxReportedChanges = std::stoull(argv[++i]);
            } else {
                require(false, "Unrecognized inspect option");
            }
        }
        const auto result = inspectSurvivor(req, limits, [cancelImmediately] { return cancelImmediately; });
        if (!result) {
            std::cerr << errorName(result.error().code) << ": " << result.error().detail << '\n';
            return 2;
        }
        printJson(reportJson(*result));
        return 0;
    }

    require(false, "Unknown survivor_caller command");
    return 1;
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    try {
        return run(argc, argv);
    } catch (const CoreError &error) {
        std::cerr << errorName(error.code) << ": " << error.detail << '\n';
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
    }
    return 1;
}
