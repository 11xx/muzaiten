#pragma once

#include "projections/PresentationManifest.h"
#include "runtime/CoreCommands.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace muzaiten::p4 {

// In-process logical presentation transport adapter with deterministic fault
// injection: artificial row-page latency (Pending(ticket) -> Ready), forced
// domain-ack reordering, delta drops / compaction rebase triggers, and command
// replay / payload mutation / clock-skewed not_after helpers.
class FaultInjectingTransport final {
public:
    struct DomainAck {
        std::string domain;
        std::uint64_t baseGeneration = 0;
        std::uint64_t sequence = 0;
    };

    explicit FaultInjectingTransport(std::string storeGeneration = "gen-1");

    // Domain manifest management (never blocks one domain on another's stall)
    void setStoreGeneration(std::string storeGeneration);
    void publishDomain(const std::string &domain, std::uint64_t baseGeneration, std::uint64_t sequence);
    void setDomainStalled(const std::string &domain, bool stalled);
    std::shared_ptr<const muzaiten::projections::PresentationManifest> pinManifest() const;

    // Domain ack reordering
    void enqueueDomainAck(const std::string &domain, std::uint64_t baseGeneration, std::uint64_t sequence);
    void flushDomainAcksReversed();
    void flushDomainAcksFifo();

    // Row-page latency simulation (Pending -> Ready)
    void setRowPageLatencyEnabled(bool delayed) { m_delayRows = delayed; }
    void seedRow(const std::string &occurrenceId, const Track &track);
    void removeRow(const std::string &occurrenceId);
    muzaiten::projections::RowSlot fetchRow(const std::string &occurrenceId);
    bool completeTicket(std::uint64_t ticket);
    void completeAllPendingTickets();
    int pendingTicketCount() const { return static_cast<int>(m_pendingTickets.size()); }

    // Delta drops & compaction rebase triggers
    void setDropNextDeltas(int count) { m_dropNextDeltas = count; }
    bool deliverDelta(const std::string &domain, std::uint64_t expectedNextSeq);
    void triggerCompactionRebase(const std::string &domain, std::uint64_t newBaseGeneration);
    bool needsRebase(const std::string &domain) const { return m_rebaseRequired.contains(domain); }
    void acknowledgeRebase(const std::string &domain);

    // Command envelope fault helpers
    static CoreCommand withReplay(CoreCommand base, const std::string &actorId,
                                  const std::string &storeGeneration, std::uint64_t incarnation,
                                  std::uint64_t commandId);
    static CoreCommand withMutatedPayload(CoreCommand original, double newVolumeOrNumber);
    static CoreCommand withSkewedNotAfter(CoreCommand base, std::int64_t nowMs, std::int64_t skewMs);

private:
    void rebuildManifest();

    std::string m_storeGeneration;
    std::uint64_t m_manifestId = 0;
    std::unordered_map<std::string, muzaiten::projections::DomainManifestEntry> m_domains;
    std::shared_ptr<const muzaiten::projections::PresentationManifest> m_currentManifest;

    std::deque<DomainAck> m_queuedAcks;

    bool m_delayRows = false;
    std::uint64_t m_nextTicket = 0;
    std::unordered_map<std::string, Track> m_rows;
    std::unordered_set<std::string> m_readyRows;
    std::unordered_map<std::uint64_t, std::string> m_pendingTickets;
    std::unordered_map<std::string, std::uint64_t> m_ticketByOccurrence;

    int m_dropNextDeltas = 0;
    std::unordered_map<std::string, std::uint64_t> m_lastDeliveredSeq;
    std::unordered_set<std::string> m_rebaseRequired;
};

} // namespace muzaiten::p4
