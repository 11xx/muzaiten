#include "domain/CheckpointSurvivorJson.h"

#include <QByteArray>
#include <QJsonArray>
#include <QString>

namespace muzaiten::domain {
namespace {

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

QJsonObject segmentJson(const musicdata::BundleRecoveryPoint &segment)
{
    const QByteArray digest(reinterpret_cast<const char *>(segment.digest.data()),
        static_cast<qsizetype>(segment.digest.size()));
    return {
        {QStringLiteral("generation"), QString::fromStdString(segment.generation)},
        {QStringLiteral("sha256"), QString::fromLatin1(digest.toHex())},
    };
}

QJsonArray segmentsJson(const std::vector<musicdata::BundleRecoveryPoint> &segments)
{
    QJsonArray out;
    for (const auto &seg : segments) out.append(segmentJson(seg));
    return out;
}

QJsonObject cutJson(const CheckpointRecoveryPoint &point)
{
    const auto &m = point.manifest;
    constexpr const char *kinds[]{"current", "retained", "prefix"};
    QJsonObject output{
        {QStringLiteral("installation"), QString::fromStdString(m.lineage.installation)},
        {QStringLiteral("core_origin"), QString::fromStdString(m.lineage.coreOrigin)},
        {QStringLiteral("history_origin"), QString::fromStdString(m.lineage.historyOrigin)},
        {QStringLiteral("local_listener"), m.localListener.empty()
            ? QJsonValue::Null : QJsonValue(QString::fromStdString(m.localListener))},
        {QStringLiteral("core_frontier"), QString::number(m.cut.coreFrontier)},
        {QStringLiteral("history_frontier"), QString::number(m.cut.historyFrontier)},
        {QStringLiteral("pair_frontier"), QString::number(m.cut.applied)},
        {QStringLiteral("captured_at_ms"), static_cast<qint64>(m.capturedAtMs)},
        {QStringLiteral("completed_at_ms"), point.kind == CheckpointPointKind::Prefix
            ? QJsonValue::Null : QJsonValue(static_cast<qint64>(m.completedAtMs))},
        {QStringLiteral("kind"), QString::fromLatin1(kinds[static_cast<int>(point.kind)])},
        {QStringLiteral("segments"), segmentsJson(m.segments)},
        {QStringLiteral("tip"), m.segments.empty() ? QJsonValue::Null : QJsonValue(segmentJson(m.segments.back()))},
        {QStringLiteral("unrecovered_suffix"), point.suffixThrough
            ? QJsonValue(segmentsJson(point.unrecoveredSuffix)) : QJsonValue::Null},
        {QStringLiteral("suffix_through"), point.suffixThrough
            ? QJsonValue(segmentJson(*point.suffixThrough)) : QJsonValue::Null},
    };
    return output;
}

} // namespace

QJsonObject checkpointSurvivorReportJson(const SurvivorInspectionReport &r)
{
    const QJsonObject survivor{
        {QStringLiteral("store"), QString::fromLatin1(storeName(r.survivor.store))},
        {QStringLiteral("installation"), QString::fromStdString(r.survivor.installation)},
        {QStringLiteral("local_listener"), QString::fromStdString(r.survivor.localListener)},
        {QStringLiteral("core_origin"), QString::fromStdString(r.survivor.coreOrigin)},
        {QStringLiteral("history_origin"), r.survivor.historyOrigin
            ? QJsonValue(QString::fromStdString(*r.survivor.historyOrigin)) : QJsonValue::Null},
        {QStringLiteral("frontier"), QString::number(r.survivor.frontier)},
        {QStringLiteral("schema_version"), r.survivor.schemaVersion},
    };

    // Private acknowledgement tokens stay out of serialized output.
    QJsonObject witness{
        {QStringLiteral("status"), QString::fromLatin1(witnessName(r.witness.status))},
        {QStringLiteral("file_present"), r.witness.filePresent},
        {QStringLiteral("committed_stamp_serial"), static_cast<qint64>(r.witness.committedStampSerial)},
        {QStringLiteral("acknowledged_serial"), r.witness.acknowledgedSerial
            ? QJsonValue(static_cast<qint64>(*r.witness.acknowledgedSerial)) : QJsonValue::Null},
        {QStringLiteral("detail"), QString::fromStdString(r.witness.detail)},
    };
    if (r.witness.peerPin) {
        witness.insert(QStringLiteral("peer_pin"), QJsonObject{
            {QStringLiteral("origin"), QString::fromStdString(r.witness.peerPin->origin)},
            {QStringLiteral("serial"), static_cast<qint64>(r.witness.peerPin->serial)},
        });
    }

    const QJsonObject wal{
        {QStringLiteral("wal_present"), r.wal.walPresent},
        {QStringLiteral("wal_bytes"), static_cast<qint64>(r.wal.walBytes)},
        {QStringLiteral("shm_present"), r.wal.shmPresent},
        {QStringLiteral("journal_present"), r.wal.journalPresent},
        {QStringLiteral("journal_bytes"), static_cast<qint64>(r.wal.journalBytes)},
        {QStringLiteral("committed_wal_frames"), static_cast<qint64>(r.wal.committedWalFrames)},
        {QStringLiteral("committed_wal_transactions"), static_cast<qint64>(r.wal.committedWalTransactions)},
        {QStringLiteral("uncommitted_wal_tail"), r.wal.uncommittedWalTail},
        {QStringLiteral("hot_journal_rolled_back"), r.wal.hotJournalRolledBack},
    };

    const QJsonObject pair{
        {QStringLiteral("admitted"), r.pair.admitted
            ? QJsonValue(static_cast<qint64>(*r.pair.admitted)) : QJsonValue::Null},
        {QStringLiteral("settled"), r.pair.settled
            ? QJsonValue(static_cast<qint64>(*r.pair.settled)) : QJsonValue::Null},
        {QStringLiteral("quarantined"), r.pair.quarantined
            ? QJsonValue(static_cast<qint64>(*r.pair.quarantined)) : QJsonValue::Null},
        {QStringLiteral("applied"), r.pair.applied
            ? QJsonValue(static_cast<qint64>(*r.pair.applied)) : QJsonValue::Null},
        {QStringLiteral("max_receipt_core_frontier"), r.pair.maxReceiptCoreFrontier
            ? QJsonValue(static_cast<qint64>(*r.pair.maxReceiptCoreFrontier)) : QJsonValue::Null},
        {QStringLiteral("receipt_quarantined"), r.pair.receiptQuarantined
            ? QJsonValue(static_cast<qint64>(*r.pair.receiptQuarantined)) : QJsonValue::Null},
        {QStringLiteral("receipt_sequence_broken"), r.pair.receiptSequenceBroken},
        {QStringLiteral("counts_dirty"), r.pair.countsDirty},
    };

    // Raw client commands and request payloads stay out of serialized output.
    QJsonArray pendingEvents;
    for (const auto &ev : r.inFlight.pendingPairEvents) {
        QJsonArray listens;
        for (const auto &id : ev.pendingListenIds) listens.append(QString::fromStdString(id));
        pendingEvents.append(QJsonObject{
            {QStringLiteral("sequence"), static_cast<qint64>(ev.sequence)},
            {QStringLiteral("core_frontier"), static_cast<qint64>(ev.coreFrontier)},
            {QStringLiteral("has_mixed_observation"), ev.hasMixedObservation},
            {QStringLiteral("pending_history_records"), static_cast<qint64>(ev.pendingHistoryRecords)},
            {QStringLiteral("pending_listen_count"), static_cast<qint64>(ev.pendingListenCount)},
            {QStringLiteral("pending_listen_ids_truncated"), ev.pendingListenIdsTruncated},
            {QStringLiteral("pending_listen_ids"), listens},
        });
    }
    const QJsonObject inFlight{
        {QStringLiteral("pending_pair_event_count"), static_cast<qint64>(r.inFlight.pendingPairEventCount)},
        {QStringLiteral("pending_pair_events_truncated"), r.inFlight.pendingPairEventsTruncated},
        {QStringLiteral("max_pending_pair_events"), static_cast<qint64>(r.inFlight.maxPendingPairEvents)},
        {QStringLiteral("max_pending_listens_per_event"), static_cast<qint64>(r.inFlight.maxPendingListensPerEvent)},
        {QStringLiteral("pending_pair_events"), pendingEvents},
        {QStringLiteral("unsettled_rating_publications"), static_cast<qint64>(r.inFlight.unsettledRatingPublications)},
        {QStringLiteral("pending_delivery_associations"), static_cast<qint64>(r.inFlight.pendingDeliveryAssociations)},
    };

    QJsonArray changes;
    for (const auto &ch : r.changes) {
        changes.append(QJsonObject{
            {QStringLiteral("category"), QString::fromLatin1(categoryName(ch.category))},
            {QStringLiteral("kind"), QString::fromLatin1(changeKindName(ch.kind))},
            {QStringLiteral("record_type"), QString::fromStdString(ch.recordType)},
            {QStringLiteral("id"), QString::fromStdString(ch.id)},
            {QStringLiteral("detail"), QString::fromStdString(ch.detail)},
        });
    }

    QJsonArray uncertainties;
    for (const auto &u : r.uncertainties) {
        uncertainties.append(QJsonObject{
            {QStringLiteral("kind"), QString::fromLatin1(uncertaintyName(u.kind))},
            {QStringLiteral("detail"), QString::fromStdString(u.detail)},
        });
    }

    QJsonArray mismatches;
    for (const auto &s : r.lineageMismatches) mismatches.append(QString::fromStdString(s));
    QJsonArray divergences;
    for (const auto &s : r.divergenceReasons) divergences.append(QString::fromStdString(s));

    return {
        {QStringLiteral("survivor"), survivor},
        {QStringLiteral("cut"), cutJson(r.cut)},
        {QStringLiteral("relation"), QString::fromLatin1(relationName(r.relation))},
        {QStringLiteral("lineage_mismatches"), mismatches},
        {QStringLiteral("divergence_reasons"), divergences},
        {QStringLiteral("splice_permitted"), r.splicePermitted},
        {QStringLiteral("peer_file_present"), r.peerFilePresent},
        {QStringLiteral("closed_working_copy_used"), r.closedWorkingCopyUsed},
        {QStringLiteral("witness"), witness},
        {QStringLiteral("wal"), wal},
        {QStringLiteral("pair"), pair},
        {QStringLiteral("in_flight"), inFlight},
        {QStringLiteral("summary"), QJsonObject{
            {QStringLiteral("added"), static_cast<qint64>(r.summary.added)},
            {QStringLiteral("disclosed"), static_cast<qint64>(r.summary.disclosed)},
            {QStringLiteral("changed"), static_cast<qint64>(r.summary.changed)},
            {QStringLiteral("removed"), static_cast<qint64>(r.summary.removed)},
            {QStringLiteral("missing_from_survivor"), static_cast<qint64>(r.summary.missingFromSurvivor)},
            {QStringLiteral("older_in_survivor"), static_cast<qint64>(r.summary.olderInSurvivor)},
            {QStringLiteral("truncated"), r.summary.truncated},
            {QStringLiteral("max_reported_changes"), static_cast<qint64>(r.summary.maxReportedChanges)},
        }},
        {QStringLiteral("changes"), changes},
        {QStringLiteral("uncertainties"), uncertainties},
    };
}

}
