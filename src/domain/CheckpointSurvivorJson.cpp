#include "domain/CheckpointSurvivorJson.h"

#include <string>

namespace muzaiten::domain {
namespace {

using native::Json;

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
    case SurvivorItemCategory::GenreSetting: return "genre_setting";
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

Json segmentJson(const musicdata::BundleRecoveryPoint &segment)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(segment.digest.size() * 2);
    for (const std::uint8_t b : segment.digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0Fu]);
    }
    return {
        {"generation", segment.generation},
        {"sha256", std::move(hex)},
    };
}

Json segmentsJson(const std::vector<musicdata::BundleRecoveryPoint> &segments)
{
    Json out = Json::array();
    for (const auto &seg : segments) out.push_back(segmentJson(seg));
    return out;
}

Json cutJson(const CheckpointRecoveryPoint &point)
{
    const auto &m = point.manifest;
    constexpr const char *kinds[]{"current", "retained", "prefix"};
    Json output{
        {"installation", m.lineage.installation},
        {"core_origin", m.lineage.coreOrigin},
        {"history_origin", m.lineage.historyOrigin},
        {"local_listener", m.localListener.empty() ? Json(nullptr) : Json(m.localListener)},
        {"core_frontier", std::to_string(m.cut.coreFrontier)},
        {"history_frontier", std::to_string(m.cut.historyFrontier)},
        {"pair_frontier", std::to_string(m.cut.applied)},
        {"captured_at_ms", static_cast<std::int64_t>(m.capturedAtMs)},
        {"completed_at_ms", point.kind == CheckpointPointKind::Prefix
            ? Json(nullptr) : Json(static_cast<std::int64_t>(m.completedAtMs))},
        {"kind", kinds[static_cast<int>(point.kind)]},
        {"segments", segmentsJson(m.segments)},
        {"tip", m.segments.empty() ? Json(nullptr) : segmentJson(m.segments.back())},
        {"unrecovered_suffix", point.suffixThrough
            ? segmentsJson(point.unrecoveredSuffix) : Json(nullptr)},
        {"suffix_through", point.suffixThrough
            ? segmentJson(*point.suffixThrough) : Json(nullptr)},
    };
    return output;
}

} // namespace

native::Json checkpointSurvivorReportJson(const SurvivorInspectionReport &r)
{
    const Json survivor{
        {"store", storeName(r.survivor.store)},
        {"installation", r.survivor.installation},
        {"local_listener", r.survivor.localListener},
        {"core_origin", r.survivor.coreOrigin},
        {"history_origin", r.survivor.historyOrigin ? Json(*r.survivor.historyOrigin) : Json(nullptr)},
        {"frontier", std::to_string(r.survivor.frontier)},
        {"schema_version", r.survivor.schemaVersion},
    };

    // Private acknowledgement tokens stay out of serialized output.
    Json witness{
        {"status", witnessName(r.witness.status)},
        {"file_present", r.witness.filePresent},
        {"committed_stamp_serial", static_cast<std::int64_t>(r.witness.committedStampSerial)},
        {"acknowledged_serial", r.witness.acknowledgedSerial
            ? Json(static_cast<std::int64_t>(*r.witness.acknowledgedSerial)) : Json(nullptr)},
        {"detail", r.witness.detail},
    };
    if (r.witness.peerPin) {
        witness["peer_pin"] = Json{
            {"origin", r.witness.peerPin->origin},
            {"serial", static_cast<std::int64_t>(r.witness.peerPin->serial)},
        };
    }

    const Json wal{
        {"wal_present", r.wal.walPresent},
        {"wal_bytes", static_cast<std::int64_t>(r.wal.walBytes)},
        {"shm_present", r.wal.shmPresent},
        {"journal_present", r.wal.journalPresent},
        {"journal_bytes", static_cast<std::int64_t>(r.wal.journalBytes)},
        {"committed_wal_frames", static_cast<std::int64_t>(r.wal.committedWalFrames)},
        {"committed_wal_transactions", static_cast<std::int64_t>(r.wal.committedWalTransactions)},
        {"uncommitted_wal_tail", r.wal.uncommittedWalTail},
        {"hot_journal_rolled_back", r.wal.hotJournalRolledBack},
    };

    const Json pair{
        {"admitted", r.pair.admitted ? Json(static_cast<std::int64_t>(*r.pair.admitted)) : Json(nullptr)},
        {"settled", r.pair.settled ? Json(static_cast<std::int64_t>(*r.pair.settled)) : Json(nullptr)},
        {"quarantined", r.pair.quarantined ? Json(static_cast<std::int64_t>(*r.pair.quarantined)) : Json(nullptr)},
        {"applied", r.pair.applied ? Json(static_cast<std::int64_t>(*r.pair.applied)) : Json(nullptr)},
        {"max_receipt_core_frontier", r.pair.maxReceiptCoreFrontier
            ? Json(static_cast<std::int64_t>(*r.pair.maxReceiptCoreFrontier)) : Json(nullptr)},
        {"receipt_quarantined", r.pair.receiptQuarantined
            ? Json(static_cast<std::int64_t>(*r.pair.receiptQuarantined)) : Json(nullptr)},
        {"receipt_sequence_broken", r.pair.receiptSequenceBroken},
        {"counts_dirty", r.pair.countsDirty},
    };

    // Raw client commands and request payloads stay out of serialized output.
    Json pendingEvents = Json::array();
    for (const auto &ev : r.inFlight.pendingPairEvents) {
        Json listens = Json::array();
        for (const auto &id : ev.pendingListenIds) listens.push_back(id);
        pendingEvents.push_back(Json{
            {"sequence", static_cast<std::int64_t>(ev.sequence)},
            {"core_frontier", static_cast<std::int64_t>(ev.coreFrontier)},
            {"has_mixed_observation", ev.hasMixedObservation},
            {"pending_history_records", static_cast<std::int64_t>(ev.pendingHistoryRecords)},
            {"pending_listen_count", static_cast<std::int64_t>(ev.pendingListenCount)},
            {"pending_listen_ids_truncated", ev.pendingListenIdsTruncated},
            {"pending_listen_ids", std::move(listens)},
        });
    }
    const Json inFlight{
        {"pending_pair_event_count", static_cast<std::int64_t>(r.inFlight.pendingPairEventCount)},
        {"pending_pair_events_truncated", r.inFlight.pendingPairEventsTruncated},
        {"max_pending_pair_events", static_cast<std::int64_t>(r.inFlight.maxPendingPairEvents)},
        {"max_pending_listens_per_event", static_cast<std::int64_t>(r.inFlight.maxPendingListensPerEvent)},
        {"pending_pair_events", std::move(pendingEvents)},
        {"unsettled_rating_publications", static_cast<std::int64_t>(r.inFlight.unsettledRatingPublications)},
        {"pending_delivery_associations", static_cast<std::int64_t>(r.inFlight.pendingDeliveryAssociations)},
    };

    Json changes = Json::array();
    for (const auto &ch : r.changes) {
        changes.push_back(Json{
            {"category", categoryName(ch.category)},
            {"kind", changeKindName(ch.kind)},
            {"record_type", ch.recordType},
            {"id", ch.id},
            {"detail", ch.detail},
        });
    }

    Json uncertainties = Json::array();
    for (const auto &u : r.uncertainties) {
        uncertainties.push_back(Json{
            {"kind", uncertaintyName(u.kind)},
            {"detail", u.detail},
        });
    }

    Json mismatches = Json::array();
    for (const auto &s : r.lineageMismatches) mismatches.push_back(s);
    Json divergences = Json::array();
    for (const auto &s : r.divergenceReasons) divergences.push_back(s);

    return {
        {"survivor", survivor},
        {"cut", cutJson(r.cut)},
        {"relation", relationName(r.relation)},
        {"lineage_mismatches", std::move(mismatches)},
        {"divergence_reasons", std::move(divergences)},
        {"splice_permitted", r.splicePermitted},
        {"peer_file_present", r.peerFilePresent},
        {"closed_working_copy_used", r.closedWorkingCopyUsed},
        {"witness", std::move(witness)},
        {"wal", wal},
        {"pair", pair},
        {"in_flight", inFlight},
        {"summary", Json{
            {"added", static_cast<std::int64_t>(r.summary.added)},
            {"disclosed", static_cast<std::int64_t>(r.summary.disclosed)},
            {"changed", static_cast<std::int64_t>(r.summary.changed)},
            {"removed", static_cast<std::int64_t>(r.summary.removed)},
            {"missing_from_survivor", static_cast<std::int64_t>(r.summary.missingFromSurvivor)},
            {"older_in_survivor", static_cast<std::int64_t>(r.summary.olderInSurvivor)},
            {"truncated", r.summary.truncated},
            {"max_reported_changes", static_cast<std::int64_t>(r.summary.maxReportedChanges)},
        }},
        {"changes", std::move(changes)},
        {"uncertainties", std::move(uncertainties)},
    };
}

}
