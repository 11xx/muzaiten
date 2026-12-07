#pragma once

#include "projections/PresentationManifest.h"
#include "runtime/CoreCommands.h"

#include <QHash>
#include <QSet>
#include <QString>
#include <QVector>

#include <deque>
#include <memory>

namespace muzaiten::p4 {

// In-process logical presentation transport adapter with deterministic fault
// injection: artificial row-page latency (Pending(ticket) -> Ready), forced
// domain-ack reordering, delta drops / compaction rebase triggers, and command
// replay / payload mutation / clock-skewed not_after helpers.
class FaultInjectingTransport final {
public:
    struct DomainAck {
        QString domain;
        quint64 baseGeneration = 0;
        quint64 sequence = 0;
    };

    explicit FaultInjectingTransport(QString storeGeneration = QStringLiteral("gen-1"));

    // Domain manifest management (never blocks one domain on another's stall)
    void setStoreGeneration(QString storeGeneration);
    void publishDomain(const QString &domain, quint64 baseGeneration, quint64 sequence);
    void setDomainStalled(const QString &domain, bool stalled);
    std::shared_ptr<const muzaiten::projections::PresentationManifest> pinManifest() const;

    // Domain ack reordering
    void enqueueDomainAck(const QString &domain, quint64 baseGeneration, quint64 sequence);
    void flushDomainAcksReversed();
    void flushDomainAcksFifo();

    // Row-page latency simulation (Pending -> Ready)
    void setRowPageLatencyEnabled(bool delayed) { m_delayRows = delayed; }
    void seedRow(const QString &occurrenceId, const Track &track);
    void removeRow(const QString &occurrenceId);
    muzaiten::projections::RowSlot fetchRow(const QString &occurrenceId);
    bool completeTicket(quint64 ticket);
    void completeAllPendingTickets();
    int pendingTicketCount() const { return static_cast<int>(m_pendingTickets.size()); }

    // Delta drops & compaction rebase triggers
    void setDropNextDeltas(int count) { m_dropNextDeltas = count; }
    bool deliverDelta(const QString &domain, quint64 expectedNextSeq);
    void triggerCompactionRebase(const QString &domain, quint64 newBaseGeneration);
    bool needsRebase(const QString &domain) const { return m_rebaseRequired.contains(domain); }
    void acknowledgeRebase(const QString &domain);

    // Command envelope fault helpers
    static CoreCommand withReplay(CoreCommand base, const QString &actorId,
                                  const QString &storeGeneration, quint64 incarnation,
                                  quint64 commandId);
    static CoreCommand withMutatedPayload(CoreCommand original, double newVolumeOrNumber);
    static CoreCommand withSkewedNotAfter(CoreCommand base, qint64 nowMs, qint64 skewMs);

private:
    void rebuildManifest();

    QString m_storeGeneration;
    quint64 m_manifestId = 0;
    QHash<QString, muzaiten::projections::DomainManifestEntry> m_domains;
    std::shared_ptr<const muzaiten::projections::PresentationManifest> m_currentManifest;

    std::deque<DomainAck> m_queuedAcks;

    bool m_delayRows = false;
    quint64 m_nextTicket = 0;
    QHash<QString, Track> m_rows;
    QSet<QString> m_readyRows;
    QHash<quint64, QString> m_pendingTickets;
    QHash<QString, quint64> m_ticketByOccurrence;

    int m_dropNextDeltas = 0;
    QHash<QString, quint64> m_lastDeliveredSeq;
    QSet<QString> m_rebaseRequired;
};

} // namespace muzaiten::p4
