#include "ClaimGraph.h"

#include <algorithm>
#include <ranges>

namespace muzaiten::musicdata {

std::pmr::vector<std::size_t> claimComponents(std::size_t count, std::span<const ClaimArc> forward,
    std::pmr::memory_resource *memory, const std::function<void()> &checkpoint)
{
    constexpr auto unseen = std::size_t(-1);
    std::pmr::vector<std::size_t> component(count, unseen, memory);
    if (forward.empty())
        return component;

    std::pmr::vector<ClaimArc> reverse(memory);
    reverse.reserve(forward.size());
    for (const auto [from, to] : forward)
        reverse.push_back({to, from});
    std::ranges::sort(reverse);
    const auto outgoing = [](std::span<const ClaimArc> index, std::size_t node) {
        return std::ranges::equal_range(index, node, {}, &ClaimArc::from);
    };

    // Iterative Kosaraju bounds the work stack even for long chains.
    std::pmr::vector<bool> seen(count, false, memory);
    std::pmr::vector<std::size_t> ordered(memory);
    struct Cursor {
        std::size_t node;
        std::ranges::subrange<decltype(forward.begin())> edges;
    };
    std::pmr::vector<Cursor> stack(memory);
    const auto visit = [&](std::size_t node) {
        seen[node] = true;
        stack.push_back({node, outgoing(forward, node)});
    };
    for (const auto edge : forward) {
        if (seen[edge.from])
            continue;
        visit(edge.from);
        while (!stack.empty()) {
            if (checkpoint)
                checkpoint();
            auto &cursor = stack.back();
            if (cursor.edges.empty()) {
                ordered.push_back(cursor.node);
                stack.pop_back();
            } else {
                const auto to = cursor.edges.front().to;
                cursor.edges.advance(1);
                if (!seen[to])
                    visit(to);
            }
        }
    }

    std::pmr::vector<std::size_t> work(memory);
    for (const auto start : ordered | std::views::reverse) {
        if (component[start] != unseen)
            continue;
        component[start] = start;
        work.push_back(start);
        while (!work.empty()) {
            if (checkpoint)
                checkpoint();
            const auto node = work.back();
            work.pop_back();
            for (const auto arc : outgoing(reverse, node)) {
                if (component[arc.to] == unseen) {
                    component[arc.to] = start;
                    work.push_back(arc.to);
                }
            }
        }
    }
    return component;
}

}
