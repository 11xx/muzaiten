#include "harness/FaultInjectingTransport.h"

#include <vector>

namespace muzaiten::p4 {

FaultInjectingTransport::FaultInjectingTransport(std::string storeGeneration)
    : m_storeGeneration(std::move(storeGeneration))
{
    rebuildManifest();
}

void FaultInjectingTransport::setStoreGeneration(std::string storeGeneration)
{
    m_storeGeneration = std::move(storeGeneration);
    rebuildManifest();
}

void FaultInjectingTransport::publishDomain(const std::string &domain, std::uint64_t baseGeneration, std::uint64_t sequence)
{
    auto &entry = m_domains[domain];
    entry.domain = domain;
    entry.baseGeneration = baseGeneration;
    entry.sequence = sequence;
    rebuildManifest();
}

void FaultInjectingTransport::setDomainStalled(const std::string &domain, bool stalled)
{
    auto &entry = m_domains[domain];
    entry.domain = domain;
    entry.stalled = stalled;
    rebuildManifest();
}

std::shared_ptr<const muzaiten::projections::PresentationManifest> FaultInjectingTransport::pinManifest() const
{
    return m_currentManifest;
}

void FaultInjectingTransport::enqueueDomainAck(const std::string &domain, std::uint64_t baseGeneration, std::uint64_t sequence)
{
    m_queuedAcks.push_back({domain, baseGeneration, sequence});
}

void FaultInjectingTransport::flushDomainAcksReversed()
{
    while (!m_queuedAcks.empty()) {
        const auto ack = m_queuedAcks.back();
        m_queuedAcks.pop_back();
        auto &entry = m_domains[ack.domain];
        entry.domain = ack.domain;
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

void FaultInjectingTransport::seedRow(const std::string &occurrenceId, const Track &track)
{
    m_rows[occurrenceId] = track;
    if (!m_delayRows) {
        m_readyRows.insert(occurrenceId);
    }
}

void FaultInjectingTransport::removeRow(const std::string &occurrenceId)
{
    m_rows.erase(occurrenceId);
    m_readyRows.erase(occurrenceId);
    if (const auto it = m_ticketByOccurrence.find(occurrenceId); it != m_ticketByOccurrence.end()) {
        m_pendingTickets.erase(it->second);
        m_ticketByOccurrence.erase(it);
    }
}

muzaiten::projections::RowSlot FaultInjectingTransport::fetchRow(const std::string &occurrenceId)
{
    using muzaiten::projections::RowSlot;
    using muzaiten::projections::RowState;

    const auto it = m_rows.find(occurrenceId);
    if (it == m_rows.end()) {
        // Delayed/unarrived remote or cross-domain entry must surface Pending
        // when latency fault mode is active rather than empty/misattributed data.
        if (m_delayRows) {
            std::uint64_t ticket = 0;
            if (const auto tit = m_ticketByOccurrence.find(occurrenceId); tit != m_ticketByOccurrence.end()) {
                ticket = tit->second;
            }
            if (ticket == 0) {
                ticket = ++m_nextTicket;
                m_pendingTickets[ticket] = occurrenceId;
                m_ticketByOccurrence[occurrenceId] = ticket;
            }
            return {RowState::Pending, ticket, occurrenceId, std::nullopt};
        }
        return {RowState::Missing, 0, occurrenceId, std::nullopt};
    }

    if (!m_delayRows || m_readyRows.contains(occurrenceId)) {
        return {RowState::Ready, 0, occurrenceId, it->second};
    }

    std::uint64_t ticket = 0;
    if (const auto tit = m_ticketByOccurrence.find(occurrenceId); tit != m_ticketByOccurrence.end()) {
        ticket = tit->second;
    }
    if (ticket == 0) {
        ticket = ++m_nextTicket;
        m_pendingTickets[ticket] = occurrenceId;
        m_ticketByOccurrence[occurrenceId] = ticket;
    }
    return {RowState::Pending, ticket, occurrenceId, std::nullopt};
}

bool FaultInjectingTransport::completeTicket(std::uint64_t ticket)
{
    const auto it = m_pendingTickets.find(ticket);
    if (it == m_pendingTickets.end()) {
        return false;
    }
    const std::string occId = it->second;
    m_pendingTickets.erase(it);
    m_ticketByOccurrence.erase(occId);
    if (m_rows.contains(occId)) {
        m_readyRows.insert(occId);
    }
    return true;
}

void FaultInjectingTransport::completeAllPendingTickets()
{
    std::vector<std::uint64_t> keys;
    keys.reserve(m_pendingTickets.size());
    for (const auto &[ticket, _] : m_pendingTickets) {
        keys.push_back(ticket);
    }
    for (std::uint64_t ticket : keys) {
        completeTicket(ticket);
    }
}

bool FaultInjectingTransport::deliverDelta(const std::string &domain, std::uint64_t expectedNextSeq)
{
    if (m_dropNextDeltas > 0) {
        --m_dropNextDeltas;
        m_rebaseRequired.insert(domain);
        return false;
    }
    const auto lastIt = m_lastDeliveredSeq.find(domain);
    const std::uint64_t last = lastIt != m_lastDeliveredSeq.end() ? lastIt->second : 0;
    if (expectedNextSeq > last + 1) {
        m_rebaseRequired.insert(domain);
        return false;
    }
    m_lastDeliveredSeq[domain] = expectedNextSeq;
    auto &entry = m_domains[domain];
    entry.domain = domain;
    entry.sequence = expectedNextSeq;
    rebuildManifest();
    return true;
}

void FaultInjectingTransport::triggerCompactionRebase(const std::string &domain, std::uint64_t newBaseGeneration)
{
    m_rebaseRequired.insert(domain);
    auto &entry = m_domains[domain];
    entry.domain = domain;
    entry.baseGeneration = newBaseGeneration;
    entry.sequence = 0;
    m_lastDeliveredSeq[domain] = 0;
    rebuildManifest();
}

void FaultInjectingTransport::acknowledgeRebase(const std::string &domain)
{
    m_rebaseRequired.erase(domain);
}

CoreCommand FaultInjectingTransport::withReplay(CoreCommand base, const std::string &actorId,
                                                const std::string &storeGeneration, std::uint64_t incarnation,
                                                std::uint64_t commandId)
{
    base.storeGeneration = storeGeneration;
    base.envelope.actorId = actorId;
    base.envelope.storeGeneration = storeGeneration;
    base.envelope.incarnation = incarnation;
    base.envelope.commandId = commandId;
    return base;
}

CoreCommand FaultInjectingTransport::withMutatedPayload(CoreCommand original, double newVolumeOrNumber)
{
    if (original.kind == CoreCommand::Kind::SetVolume) {
        original.real = newVolumeOrNumber;
    } else {
        original.number = static_cast<std::int64_t>(newVolumeOrNumber);
    }
    original.envelope.payloadHash.clear();
    return original;
}

CoreCommand FaultInjectingTransport::withSkewedNotAfter(CoreCommand base, std::int64_t nowMs, std::int64_t skewMs)
{
    base.envelope.notAfterMs = nowMs + skewMs;
    return base;
}

void FaultInjectingTransport::rebuildManifest()
{
    auto next = std::make_shared<muzaiten::projections::PresentationManifest>();
    next->manifestId = ++m_manifestId;
    next->storeGeneration = m_storeGeneration;
    for (const auto &[k, v] : m_domains) {
        next->domains[k] = v;
    }
    m_currentManifest = std::move(next);
}

} // namespace muzaiten::p4
