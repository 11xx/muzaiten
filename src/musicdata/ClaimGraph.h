#pragma once

#include <cstddef>
#include <functional>
#include <memory_resource>
#include <span>
#include <vector>

namespace muzaiten::musicdata {

struct ClaimArc {
    std::size_t from, to;
    auto operator<=>(const ClaimArc &) const = default;
};

// The forward index is sorted by (from, to). The result labels every
// vertex with a representative of its strongly connected component.
std::pmr::vector<std::size_t> claimComponents(std::size_t count, std::span<const ClaimArc> forward,
    std::pmr::memory_resource *memory, const std::function<void()> &checkpoint = {});

}
