#include "search/NarrowingCache.h"

namespace Search {

std::vector<ScoredResult> NarrowingCache::run(const SearchIndex &index,
                                              const SearchQuery &query, bool fuzzyMode,
                                              const ExclusionSet &excludes,
                                              std::uint64_t exclusionVersion, int *totalMatches,
                                              const std::function<bool()> &cancelled,
                                              int *hiddenMatches,
                                              bool *narrowingCacheHit)
{
    const bool reuse = m_valid && m_fuzzyMode == fuzzyMode
        && m_generation == index.generation()
        && m_exclusionVersion == exclusionVersion && narrows(m_query, query);
    if (narrowingCacheHit) *narrowingCacheHit = reuse;
    std::vector<int> matches;
    auto results = index.match(query, fuzzyMode, excludes, totalMatches, &matches,
                               reuse ? &m_matchingIndices : nullptr, cancelled, hiddenMatches);
    if (cancelled && cancelled()) {
        if (totalMatches) *totalMatches = 0;
        if (hiddenMatches) *hiddenMatches = 0;
        return {};
    }
    m_query = query;
    m_fuzzyMode = fuzzyMode;
    m_generation = index.generation();
    m_exclusionVersion = exclusionVersion;
    m_matchingIndices = std::move(matches);
    m_valid = true;
    return results;
}

} // namespace Search
