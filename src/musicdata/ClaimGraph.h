#pragma once

#include <cstddef>
#include <functional>
#include <memory_resource>
#include <span>
#include <string_view>
#include <vector>

namespace muzaiten::musicdata {

enum class LinkState { Inactive, Candidate, Rejected, Accepted, Conflicted };
struct ViewLink {
    LinkState state = LinkState::Inactive;
    bool negative = false;
};

class LinkStates {
public:
    void add(std::string_view state)
    {
        accepted |= state == "accepted";
        other |= state != "accepted";
        rejected |= state == "rejected";
        candidate |= state == "candidate";
    }
    ViewLink summary() const
    {
        if (accepted) return {other ? LinkState::Conflicted : LinkState::Accepted, rejected};
        if (rejected) return {LinkState::Rejected, true};
        return {candidate ? LinkState::Candidate : LinkState::Inactive, false};
    }

private:
    bool accepted = false, rejected = false, candidate = false, other = false;
};

struct ClaimArc {
    std::size_t from, to;
    auto operator<=>(const ClaimArc &) const = default;
};

// The forward index is sorted by (from, to). The result labels every
// vertex with a representative of its strongly connected component.
std::pmr::vector<std::size_t> claimComponents(std::size_t count, std::span<const ClaimArc> forward,
    std::pmr::memory_resource *memory, const std::function<void()> &checkpoint = {});

}
