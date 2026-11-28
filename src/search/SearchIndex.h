#pragma once

// In-memory search index over all library tracks.
//
// Usage:
//   SearchIndex idx;
//   idx.build(records);               // one-time load, O(n)
//   auto results = idx.match(query, fuzzyMode);  // per-keystroke, O(n·terms)
//
// build() replaces the current index atomically.
// match() is const and thread-safe from a single thread (do NOT call from
// multiple threads simultaneously without external locking). Internally it fans
// the per-record scan across cores for large indexes — heavy under fuzzy mode —
// so calling it concurrently would oversubscribe.

#include "search/Exclusion.h"
#include "search/FuzzyMatch.h"
#include "search/SearchQuery.h"
#include "search/SearchMatcher.h"
#include "search/SearchRecord.h"

#include <QHash>
#include <QVector>

#include <functional>
#include <memory>
#include <vector>

namespace muzaiten::projections { class CatalogueSnapshot; }

namespace Search {

struct ScoredResult {
    SearchRecord rec;          // copy of the matching record (embedded for thread safety)
    int          score = 0;
    int          index = -1;
};

// Cap on the number of results materialized/returned per query. A broad query
// (e.g. one character) can match nearly the whole library; we only ever display
// and ship the top-scoring slice, which keeps per-keystroke cost bounded.
inline constexpr int kMaxResults = 2000;

// Which displayed line a highlight request targets (used by the delegate to
// pick the query terms that apply to a given field).
enum class HighlightField { Title, Artist, Album, Path };

// Compute the character positions in `text` highlighted by the query's text
// terms that apply to `field`. Runs only for on-screen rows (the delegate),
// so it can afford to find every occurrence. `text` is the original-case
// display string; matching is case-insensitive.
QVector<int> highlightPositions(const QString &text,
                                 const SearchQuery &query,
                                 HighlightField field,
                                 bool fuzzyMode);

class SearchIndex {
public:
    SearchIndex() = default;

    // Replace the index contents. Takes ownership of the supplied records.
    void build(QVector<SearchRecord> records);

    // Attach a zero-copy mapped CatalogueSnapshot. Clears any heap records and
    // serves queries directly from the mapped file pages.
    void attachMapped(std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot);
    bool isMapped() const { return m_mapped != nullptr; }
    const std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> &mappedSnapshot() const { return m_mapped; }
    const QHash<int, int> &mappedRatingOverrides() const { return m_ratingOverrides; }

    // Append a batch of records to the index without disturbing the existing
    // ones. Used by the streaming build to grow the index incrementally so
    // queries can run against a partial index as more records load.
    void append(QVector<SearchRecord> records);

    // Release all indexed records, freeing memory.
    void clear();

    // Update rating0To100 in place for records matching path or Core recording.
    // Bumps generation when any record changes so narrowing caches stay exact.
    bool updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject = {});

    // Run a query and return the top-scoring results (capped at kMaxResults).
    // Empty query → empty result. When totalMatches is non-null it receives the
    // full (uncapped) number of visible matching records. hiddenMatches receives
    // the number of query matches suppressed by `excludes`, counting each record
    // once. matchingIndices receives every query match, visible or hidden, in
    // ascending index order so narrowing can still count hidden matches.
    // candidateIndices must be ascending, unique, and valid for this index;
    // it must not be the same vector as matchingIndices. Cancellation returns
    // empty results and leaves the output count and indices empty.
    QVector<ScoredResult> match(const SearchQuery &query, bool fuzzyMode,
                                 const ExclusionSet &excludes = {},
                                 int *totalMatches = nullptr,
                                 QVector<int> *matchingIndices = nullptr,
                                 const QVector<int> *candidateIndices = nullptr,
                                 const std::function<bool()> &cancelled = {},
                                 int *hiddenMatches = nullptr) const;

    quint64 generation() const { return m_generation; }

    int size() const;
    bool isEmpty() const { return size() == 0; }

    // The indexed records, for persisting to the on-disk cache.
    const QVector<SearchRecord> &records() const;

private:
    // The offline benchmark observes backing-storage capacities.
    friend struct SearchIndexBenchmarkAccess;

    struct FolderNode {
        int parent = -1;
        QString component;
        quint64 mask = 0;
    };
    // One reading of a record's path: its innermost folder and its filename
    // slice of normPath, with that slice's character mask.
    struct PathSegment {
        int leaf = -1;
        int filenameStart = 0;
        int filenameEnd = 0;
        quint64 filenameMask = 0;
    };

    void indexPath(const QString &normPath);
    QVector<ScoredResult> matchMapped(const SearchQuery &query, bool fuzzyMode,
                                      const ExclusionSet &excludes,
                                      int *totalMatches, QVector<int> *matchingIndices,
                                      const QVector<int> *candidateIndices,
                                      const std::function<bool()> &cancelled,
                                      int *hiddenMatches) const;

    std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> m_mapped;
    QHash<int, int> m_ratingOverrides;
    mutable QVector<SearchRecord> m_materializedRecords;
    QVector<SearchRecord> m_records;
    std::vector<NormMasks> m_masks;
    std::vector<FolderNode> m_folders;
    QHash<QPair<int, QString>, int> m_folderIds;
    std::vector<PathSegment> m_pathSegments;
    std::vector<std::size_t> m_pathOffsets{0};
    quint64 m_generation = 0;
};

} // namespace Search
