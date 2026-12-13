#pragma once

#include "DocumentReader.h"
#include "ReaderRules.h"

namespace muzaiten::musicdata {

using NodeId = std::size_t;
inline constexpr NodeId noNode = static_cast<NodeId>(-1);

struct HistoryLinks {
    virtual NodeId identify(std::string_view name, std::string_view kind) = 0;
    virtual std::string_view identity(NodeId node) const = 0;
    virtual void connect(NodeId one, NodeId other) = 0;
    virtual void meaning(NodeId node, const Digest &digest) = 0;
protected:
    ~HistoryLinks() = default;
};

class PlaylistHistory {
public:
    PlaylistHistory(const Value &header, NodeId owner, HistoryLinks &links,
        std::pmr::memory_resource *memory, const std::optional<RevisionIdentity> &current);
    ~PlaylistHistory();
    void addPlace(RecordKind kind, const Value &body, NodeId node);
    void addControl(RecordKind kind, const Value &body, NodeId node);
    void addBytes(ByteView raw) { content.add(raw); }
    void finish();

private:
    struct Version;
    struct Saved;
    struct Trace;
    struct Proposal;

    using Index = std::uint64_t;
    using Indexes = std::pmr::vector<Index>;
    using Boundary = std::optional<Index>;

    void checkVersions(std::pmr::vector<bool> &used);
    void checkRevisions(std::pmr::vector<bool> &used);
    void checkTraces();
    void checkProposals();
    void recordBinding(const Value &body);
    void recordVersion(const Value &body, NodeId node);
    void recordRevision(const Value &body, NodeId node);
    void recordTrace(const Value &body);
    void recordProposal(const Value &body, NodeId node);
    void startMeaning(Sha256 &hash, std::string_view kind, const Digest &attributes) const;
    void hashPlace(Sha256 &hash, Index place) const;

    NodeId playlist;
    HistoryLinks &links;
    std::pmr::memory_resource *memory;
    std::pmr::string headerRevision, headerOrdering;
    std::optional<Digest> declaredContent;
    std::size_t sourceCount;
    enum class Mode { None, Orders, Full };
    Mode mode;
    bool retired = false;
    Sha256 content;
    std::pmr::vector<NodeId> places;
    std::size_t currentCount = 0;
    std::pmr::vector<Version> versions;
    std::pmr::vector<Saved> revisions;
    std::pmr::vector<Trace> traces;
    std::pmr::vector<Proposal> proposals;
    std::optional<Indexes> baseline;
    std::pmr::vector<std::uint8_t> bindingTuple;
    Digest bindingDigest{};
    std::pmr::vector<Boundary> lastAppearance;
};

}
