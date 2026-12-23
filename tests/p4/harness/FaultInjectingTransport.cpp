#include "harness/FaultInjectingTransport.h"

namespace muzaiten::p4 {

FaultInjectingTransport::FaultInjectingTransport(QString storeGeneration)
    : m_storeGeneration(std::move(storeGeneration))
{
    rebuildManifest();
}

void FaultInjectingTransport::setStoreGeneration(QString storeGeneration)
{
    m_storeGeneration = std::move(storeGeneration);
    rebuildManifest();
}

void FaultInjectingTransport::publishDomain(const QString &domain, quint64 baseGeneration, quint64 sequence)
{
    auto &entry = m_domains[domain];
    entry.domain = domain.toStdString();
    entry.baseGeneration = baseGeneration;
    entry.sequence = sequence;
    rebuildManifest();
}

void FaultInjectingTransport::setDomainStalled(const QString &domain, bool stalled)
{
    auto &entry = m_domains[domain];
    entry.domain = domain.toStdString();
    entry.stalled = stalled;
    rebuildManifest();
}

std::shared_ptr<const muzaiten::projections::PresentationManifest> FaultInjectingTransport::pinManifest() const
{
    return m_currentManifest;
}

void FaultInjectingTransport::enqueueDomainAck(const QString &domain, quint64 baseGeneration, quint64 sequence)
{
    m_queuedAcks.push_back({domain, baseGeneration, sequence});
}

void FaultInjectingTransport::flushDomainAcksReversed()
{
    while (!m_queuedAcks.empty()) {
        const auto ack = m_queuedAcks.back();
        m_queuedAcks.pop_back();
        auto &entry = m_domains[ack.domain];
        entry.domain = ack.domain.toStdString();
        // Monotonic merge so out-of-order late acks never regress a newer sequence.
        if (ack.baseGeneration > entry.baseGeneration
            || (ack.baseGeneration == entry.baseGeneration && ack.sequence > entry.sequence)) {
            entry.baseGeneration = ack.baseGeneration;
            entry.sequence = ack.sequence;
        }
    }
    rebuildManifest();
}

void FaultInjectingTransport::flushDomainAcksFifo()
{
    while (!m_queuedAcks.empty()) {
        const auto ack = m_queuedAcks.front();
        m_queuedAcks.pop_front();
        publishDomain(ack.domain, ack.baseGeneration, ack.sequence);
    }
}

void FaultInjectingTransport::seedRow(const QString &occurrenceId, const Track &track)
{
    m_rows.insert(occurrenceId, track);
    if (!m_delayRows) {
        m_readyRows.insert(occurrenceId);
    }
}

void FaultInjectingTransport::removeRow(const QString &occurrenceId)
{
    m_rows.remove(occurrenceId);
    m_readyRows.remove(occurrenceId);
    if (const auto it = m_ticketByOccurrence.find(occurrenceId); it != m_ticketByOccurrence.end()) {
        m_pendingTickets.remove(it.value());
        m_ticketByOccurrence.erase(it);
    }
}

muzaiten::projections::RowSlot FaultInjectingTransport::fetchRow(const QString &occurrenceId)
{
    using muzaiten::projections::RowSlot;
    using muzaiten::projections::RowState;

    const auto it = m_rows.constFind(occurrenceId);
    if (it == m_rows.cend()) {
        // Delayed/unarrived remote or cross-domain entry must surface Pending
        // when latency fault mode is active rather than empty/misattributed data.
        if (m_delayRows) {
            quint64 ticket = m_ticketByOccurrence.value(occurrenceId, 0);
            if (ticket == 0) {
                ticket = ++m_nextTicket;
                m_pendingTickets.insert(ticket, occurrenceId);
                m_ticketByOccurrence.insert(occurrenceId, ticket);
            }
            return {RowState::Pending, ticket, occurrenceId.toStdString(), std::nullopt};
        }
        return {RowState::Missing, 0, occurrenceId.toStdString(), std::nullopt};
    }

    if (!m_delayRows || m_readyRows.contains(occurrenceId)) {
        return {RowState::Ready, 0, occurrenceId.toStdString(), it.value()};
    }

    quint64 ticket = m_ticketByOccurrence.value(occurrenceId, 0);
    if (ticket == 0) {
        ticket = ++m_nextTicket;
        m_pendingTickets.insert(ticket, occurrenceId);
        m_ticketByOccurrence.insert(occurrenceId, ticket);
    }
    return {RowState::Pending, ticket, occurrenceId.toStdString(), std::nullopt};
}

bool FaultInjectingTransport::completeTicket(quint64 ticket)
{
    const auto it = m_pendingTickets.find(ticket);
    if (it == m_pendingTickets.end()) {
        return false;
    }
    const QString occId = it.value();
    m_pendingTickets.erase(it);
    m_ticketByOccurrence.remove(occId);
    if (m_rows.contains(occId)) {
        m_readyRows.insert(occId);
    }
    return true;
}

void FaultInjectingTransport::completeAllPendingTickets()
{
    const auto keys = m_pendingTickets.keys();
    for (quint64 ticket : keys) {
        completeTicket(ticket);
    }
}

bool FaultInjectingTransport::deliverDelta(const QString &domain, quint64 expectedNextSeq)
{
    if (m_dropNextDeltas > 0) {
        --m_dropNextDeltas;
        m_rebaseRequired.insert(domain);
        return false;
    }
    const quint64 last = m_lastDeliveredSeq.value(domain, 0);
    if (expectedNextSeq > last + 1) {
        m_rebaseRequired.insert(domain);
        return false;
    }
    m_lastDeliveredSeq.insert(domain, expectedNextSeq);
    auto &entry = m_domains[domain];
    entry.domain = domain.toStdString();
    entry.sequence = expectedNextSeq;
    rebuildManifest();
    return true;
}

void FaultInjectingTransport::triggerCompactionRebase(const QString &domain, quint64 newBaseGeneration)
{
    m_rebaseRequired.insert(domain);
    auto &entry = m_domains[domain];
    entry.domain = domain.toStdString();
    entry.baseGeneration = newBaseGeneration;
    entry.sequence = 0;
    m_lastDeliveredSeq.insert(domain, 0);
    rebuildManifest();
}

void FaultInjectingTransport::acknowledgeRebase(const QString &domain)
{
    m_rebaseRequired.remove(domain);
}

CoreCommand FaultInjectingTransport::withReplay(CoreCommand base, const QString &actorId,
                                                const QString &storeGeneration, quint64 incarnation,
                                                quint64 commandId)
{
    base.storeGeneration = storeGeneration.toStdString();
    base.envelope.actorId = actorId.toStdString();
    base.envelope.storeGeneration = storeGeneration.toStdString();
    base.envelope.incarnation = incarnation;
    base.envelope.commandId = commandId;
    return base;
}

CoreCommand FaultInjectingTransport::withMutatedPayload(CoreCommand original, double newVolumeOrNumber)
{
    if (original.kind == CoreCommand::Kind::SetVolume) {
        original.real = newVolumeOrNumber;
    } else {
        original.number = static_cast<qint64>(newVolumeOrNumber);
    }
    original.envelope.payloadHash.clear();
    return original;
}

CoreCommand FaultInjectingTransport::withSkewedNotAfter(CoreCommand base, qint64 nowMs, qint64 skewMs)
{
    base.envelope.notAfterMs = nowMs + skewMs;
    return base;
}

void FaultInjectingTransport::rebuildManifest()
{
    auto next = std::make_shared<muzaiten::projections::PresentationManifest>();
    next->manifestId = ++m_manifestId;
    next->storeGeneration = m_storeGeneration.toStdString();
    for (auto it = m_domains.cbegin(); it != m_domains.cend(); ++it) {
        next->domains[it.key().toStdString()] = it.value();
    }
    m_currentManifest = std::move(next);
}

} // namespace muzaiten::p4
