#pragma once

// In-memory search index over all library tracks.

#include "search/Exclusion.h"
#include "search/FuzzyMatch.h"
#include "search/SearchMatcher.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace muzaiten::projections { class CatalogueSnapshot; }

namespace Search {

struct ScoredResult {
    SearchRecord rec;
    int          score = 0;
    int          index = -1;
};

inline constexpr int kMaxResults = 2000;

enum class HighlightField { Title, Artist, Album, Path };

// Compute the Unicode code-point positions in `text` highlighted by the
// query's text terms that apply to `field`.
std::vector<int> highlightPositions(std::string_view text,
                                    const SearchQuery &query,
                                    HighlightField field,
                                    bool fuzzyMode);

class SearchIndex {
public:
    SearchIndex() = default;

    void build(std::vector<SearchRecord> records);

    void attachMapped(std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot);
    bool isMapped() const { return m_mapped != nullptr; }
    const std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> &mappedSnapshot() const { return m_mapped; }
    const std::unordered_map<int, int> &mappedRatingOverrides() const { return m_ratingOverrides; }

    void append(std::vector<SearchRecord> records);

    void clear();

    bool updateTrackRating(std::string_view path, int rating0To100, std::string_view recordingSubject = {});

    std::vector<ScoredResult> match(const SearchQuery &query, bool fuzzyMode,
                                    const ExclusionSet &excludes = {},
                                    int *totalMatches = nullptr,
                                    std::vector<int> *matchingIndices = nullptr,
                                    const std::vector<int> *candidateIndices = nullptr,
                                    const std::function<bool()> &cancelled = {},
                                    int *hiddenMatches = nullptr) const;

    std::uint64_t generation() const { return m_generation; }

    // Calls visit with the folded title, artist, album artist and album of every
    // record. The views stay valid until the index changes.
    void visitNames(std::function_ref<void(std::string_view title, std::string_view artist,
                                           std::string_view albumArtist, std::string_view album)> visit) const;

    int size() const;
    bool isEmpty() const { return size() == 0; }

    const std::vector<SearchRecord> &records() const;

private:
    friend struct SearchIndexBenchmarkAccess;

    struct FolderNode {
        int parent = -1;
        std::string component;
        std::uint64_t mask = 0;
    };
    struct PathSegment {
        int leaf = -1;
        std::size_t filenameStart = 0;
        std::size_t filenameEnd = 0;
        std::uint64_t filenameMask = 0;
    };
    struct FolderKey {
        int parent = -1;
        std::string component;
        bool operator==(const FolderKey &) const = default;
    };
    struct FolderKeyHash {
        std::size_t operator()(const FolderKey &k) const noexcept
        {
            const std::size_t h1 = std::hash<int>{}(k.parent);
            const std::size_t h2 = std::hash<std::string>{}(k.component);
            return h1 ^ (h2 + 0x9e3779b97f4a7c15ull + (h1 << 6) + (h1 >> 2));
        }
    };

    void indexPath(std::string_view normPath);
    std::vector<ScoredResult> matchMapped(const SearchQuery &query, bool fuzzyMode,
                                          const ExclusionSet &excludes,
                                          int *totalMatches, std::vector<int> *matchingIndices,
                                          const std::vector<int> *candidateIndices,
                                          const std::function<bool()> &cancelled,
                                          int *hiddenMatches) const;

    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> m_mapped;
    std::unordered_map<int, int> m_ratingOverrides;
    mutable std::vector<SearchRecord> m_materializedRecords;
    std::vector<SearchRecord> m_records;
    std::vector<NormMasks> m_masks;
    std::vector<FolderNode> m_folders;
    std::unordered_map<FolderKey, int, FolderKeyHash> m_folderIds;
    std::vector<PathSegment> m_pathSegments;
    std::vector<std::size_t> m_pathOffsets{0};
    std::uint64_t m_generation = 0;
};

} // namespace Search
