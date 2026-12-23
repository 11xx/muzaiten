#pragma once

#include "search/SearchIndex.h"

#include <cstdint>
#include <vector>

namespace Search {

// Reuses matches only while the indexed data and query interpretation agree.
class NarrowingCache {
public:
    std::vector<ScoredResult> run(const SearchIndex &index, const SearchQuery &query,
                                  bool fuzzyMode, const ExclusionSet &excludes,
                                  std::uint64_t exclusionVersion, int *totalMatches,
                                  const std::function<bool()> &cancelled = {},
                                  int *hiddenMatches = nullptr,
                                  bool *narrowingCacheHit = nullptr);

private:
    SearchQuery m_query;
    bool m_fuzzyMode = false;
    std::uint64_t m_generation = 0;
    std::uint64_t m_exclusionVersion = 0;
    std::vector<int> m_matchingIndices;
    bool m_valid = false;
};

} // namespace Search
