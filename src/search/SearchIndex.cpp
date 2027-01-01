#include "search/SearchIndex.h"

#include "native/Utf8.h"
#include "projections/CatalogueSnapshot.h"
#include "search/FuzzyMatch.h"
#include "search/SearchMatcher.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <climits>
#include <cstdint>
#include <functional>
#include <limits>
#include <system_error>
#include <thread>
#include <vector>

namespace Search {

namespace {

std::atomic<std::uint64_t> nextGeneration{0};

template <typename Size>
Size appendCapacity(Size current, Size required)
{
    if (required <= current) return current;
    const Size increment = std::max<Size>(Size{1}, current / 2);
    if (current > std::numeric_limits<Size>::max() - increment) return required;
    return std::max(required, current + increment);
}

bool termAppliesTo(const Term &term, HighlightField field)
{
    if (term.negate) return false;
    if (term.kind == TermKind::FreeText) return true;
    switch (field) {
    case HighlightField::Title:  return term.kind == TermKind::TitleText;
    case HighlightField::Artist: return term.kind == TermKind::ArtistText
                                      || term.kind == TermKind::AlbumArtistText;
    case HighlightField::Album:  return term.kind == TermKind::AlbumText;
    case HighlightField::Path:   return term.kind == TermKind::PathText
                                      || term.kind == TermKind::FilenameText;
    }
    return false;
}

bool isPureAscii(std::string_view s) noexcept
{
    for (const unsigned char c : s) {
        if (c >= 0x80u) return false;
    }
    return true;
}

bool utf8Subsequence(std::string_view hay, std::string_view needle)
{
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    if (isPureAscii(needle)) {
        std::size_t pos = 0;
        for (const char ch : needle) {
            pos = hay.find(ch, pos);
            if (pos == std::string_view::npos) return false;
            ++pos;
        }
        return true;
    }
    std::size_t hi = 0;
    std::size_t ni = 0;
    char32_t ncp = 0;
    ni += muzaiten::native::decodeUtf8(needle, ni, ncp);
    while (hi < hay.size()) {
        char32_t hcp = 0;
        hi += muzaiten::native::decodeUtf8(hay, hi, hcp);
        if (hcp == ncp) {
            if (ni >= needle.size()) return true;
            ni += muzaiten::native::decodeUtf8(needle, ni, ncp);
        }
    }
    return false;
}

} // namespace

// ---- SearchIndex -----------------------------------------------------------

void SearchIndex::build(std::vector<SearchRecord> records)
{
    m_mapped.reset();
    m_ratingOverrides.clear();
    m_materializedRecords.clear();
    m_records = std::move(records);
    m_masks.clear();
    m_folders.clear();
    m_folderIds.clear();
    m_pathSegments.clear();
    m_pathOffsets.clear();
    m_pathOffsets.push_back(0);
    m_masks.reserve(m_records.size());
    for (const SearchRecord &rec : m_records) {
        m_masks.push_back(recordNormMasks(rec));
        indexPath(rec.normPath);
    }
    m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
}

void SearchIndex::attachMapped(std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot)
{
    m_records.clear();
    m_records.shrink_to_fit();
    m_masks.clear();
    m_masks.shrink_to_fit();
    m_folders.clear();
    m_folders.shrink_to_fit();
    m_folderIds.clear();
    m_pathSegments.clear();
    m_pathSegments.shrink_to_fit();
    m_pathOffsets.clear();
    m_pathOffsets.shrink_to_fit();
    m_pathOffsets.push_back(0);
    m_ratingOverrides.clear();
    m_materializedRecords.clear();
    m_materializedRecords.shrink_to_fit();
    m_mapped = std::move(snapshot);
    m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
}

void SearchIndex::append(std::vector<SearchRecord> records)
{
    if (m_mapped) {
        std::vector<SearchRecord> all = this->records();
        all.insert(all.end(), std::make_move_iterator(records.begin()), std::make_move_iterator(records.end()));
        build(std::move(all));
        return;
    }
    if (m_records.empty()) {
        build(std::move(records));
        return;
    }
    const std::size_t requiredRecords = m_records.size() + records.size();
    if (requiredRecords > m_records.capacity()) {
        m_records.reserve(appendCapacity(m_records.capacity(), requiredRecords));
    }
    const std::size_t requiredMasks = m_masks.size() + records.size();
    if (requiredMasks > m_masks.capacity()) {
        m_masks.reserve(appendCapacity(m_masks.capacity(), requiredMasks));
    }
    for (SearchRecord &rec : records) {
        m_masks.push_back(recordNormMasks(rec));
        indexPath(rec.normPath);
        m_records.push_back(std::move(rec));
    }
    m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
}

void SearchIndex::clear()
{
    m_mapped.reset();
    m_ratingOverrides.clear();
    m_materializedRecords.clear();
    m_materializedRecords.shrink_to_fit();
    m_records.clear();
    m_records.shrink_to_fit();
    m_masks.clear();
    m_masks.shrink_to_fit();
    m_folders.clear();
    m_folders.shrink_to_fit();
    m_folderIds.clear();
    m_pathSegments.clear();
    m_pathSegments.shrink_to_fit();
    m_pathOffsets.clear();
    m_pathOffsets.shrink_to_fit();
    m_pathOffsets.push_back(0);
    m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
}

int SearchIndex::size() const
{
    return m_mapped ? static_cast<int>(m_mapped->trackCount()) : static_cast<int>(m_records.size());
}

const std::vector<SearchRecord> &SearchIndex::records() const
{
    if (!m_mapped) return m_records;
    if (m_materializedRecords.empty() && m_mapped->trackCount() > 0) {
        const std::size_t n = m_mapped->trackCount();
        m_materializedRecords.reserve(n);
        for (std::size_t i = 0; i < n; ++i) {
            const int idx = static_cast<int>(i);
            const auto ov = m_ratingOverrides.find(idx);
            std::optional<int> ratingOv;
            if (ov != m_ratingOverrides.end()) ratingOv = ov->second;
            m_materializedRecords.push_back(m_mapped->materializeSearchRecord(static_cast<std::uint32_t>(i), ratingOv));
        }
    }
    return m_materializedRecords;
}

bool SearchIndex::updateTrackRating(std::string_view path, int rating0To100, std::string_view recordingSubject)
{
    if (path.empty() && recordingSubject.empty()) return false;
    bool changed = false;
    if (m_mapped) {
        const auto tracks = m_mapped->tracks();
        const auto applyAt = [&](std::uint32_t idx) {
            if (idx >= tracks.size()) return;
            const int key = static_cast<int>(idx);
            const auto it = m_ratingOverrides.find(key);
            const int current = it != m_ratingOverrides.end() ? it->second : tracks[idx].effectiveRating;
            if (current == rating0To100) return;
            m_ratingOverrides[key] = rating0To100;
            changed = true;
        };
        if (!path.empty()) {
            m_mapped->forEachTrackByPath(path, applyAt);
        }
        if (!recordingSubject.empty()) {
            m_mapped->forEachTrackByRecording(recordingSubject, applyAt);
        }
        if (changed) {
            m_materializedRecords.clear();
            m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
        }
        return changed;
    }
    for (SearchRecord &rec : m_records) {
        const bool pathMatch = !path.empty() && rec.path == path;
        const bool subjectMatch = !recordingSubject.empty() && rec.localCatalogue
            && (rec.localCatalogue->recording == recordingSubject
                || rec.localCatalogue->canonicalRecording == recordingSubject
                || rec.localCatalogue->observedRecording == recordingSubject);
        if (!pathMatch && !subjectMatch) continue;
        if (rec.rating0To100 == rating0To100) continue;
        rec.rating0To100 = rating0To100;
        changed = true;
    }
    if (changed) {
        m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    return changed;
}

bool SearchIndex::applyStoredRatings(const StoredRatings &ratings)
{
    bool changed = false;
    if (m_mapped) {
        const auto tracks = m_mapped->tracks();
        m_mapped->forEachStoredRating(ratings, [&](std::uint32_t row, int rating) {
            const int key = static_cast<int>(row);
            const auto it = m_ratingOverrides.find(key);
            const int current = it != m_ratingOverrides.end() ? it->second : tracks[row].effectiveRating;
            if (current == rating) return;
            m_ratingOverrides[key] = rating;
            changed = true;
        });
        if (changed) m_materializedRecords.clear();
    } else {
        for (SearchRecord &rec : m_records) {
            if (!rec.localCatalogue) continue;
            const auto rating = storedRating(ratings, rec.localCatalogue->recording,
                                             rec.localCatalogue->observedRecording);
            if (!rating || *rating == rec.rating0To100) continue;
            rec.rating0To100 = *rating;
            changed = true;
        }
    }
    if (changed) m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
    return changed;
}

void SearchIndex::indexPath(std::string_view path)
{
    for (std::size_t segmentStart = 0; segmentStart <= path.size();) {
        std::size_t segmentEnd = path.find(Fold::kSegmentSeparator, segmentStart);
        if (segmentEnd == std::string_view::npos) segmentEnd = path.size();
        int parent = -1;
        std::size_t componentStart = segmentStart;
        std::size_t slash = path.find('/', componentStart);
        while (slash != std::string_view::npos && slash < segmentEnd) {
            if (slash > componentStart) {
                std::string component(path.substr(componentStart, slash - componentStart));
                FolderKey key{parent, component};
                const auto it = m_folderIds.find(key);
                if (it != m_folderIds.end()) {
                    parent = it->second;
                } else {
                    const int id = static_cast<int>(m_folders.size());
                    const std::uint64_t mask = normCharacterMask(component);
                    m_folders.push_back({parent, std::move(component), mask});
                    m_folderIds.emplace(std::move(key), id);
                    parent = id;
                }
            }
            componentStart = slash + 1;
            slash = path.find('/', componentStart);
        }
        m_pathSegments.push_back({parent, componentStart, segmentEnd,
                                  normCharacterMask(path.substr(componentStart, segmentEnd - componentStart))});
        if (segmentEnd == path.size()) break;
        segmentStart = segmentEnd + 1;
    }
    m_pathOffsets.push_back(m_pathSegments.size());
}

namespace {

using RankKey = std::uint64_t;

RankKey rankKey(int score, int index)
{
    const std::uint64_t biased = static_cast<std::uint64_t>(static_cast<std::int64_t>(score) + (std::int64_t{1} << 31));
    return (biased << 32) | (0xFFFFFFFFu - static_cast<std::uint32_t>(index));
}

int keyScore(RankKey key)
{
    return static_cast<int>(static_cast<std::int64_t>(key >> 32) - (std::int64_t{1} << 31));
}

int keyIndex(RankKey key)
{
    return static_cast<int>(0xFFFFFFFFu - static_cast<std::uint32_t>(key & 0xFFFFFFFFu));
}

} // namespace

std::vector<ScoredResult> SearchIndex::match(const SearchQuery &query, bool fuzzyMode,
                                             const ExclusionSet &excludes,
                                             int *totalMatches, std::vector<int> *matchingIndices,
                                             const std::vector<int> *candidateIndices,
                                             const std::function<bool()> &cancelled,
                                             int *hiddenMatches) const
{
    assert(!matchingIndices || matchingIndices != candidateIndices);
    if (totalMatches) *totalMatches = 0;
    if (hiddenMatches) *hiddenMatches = 0;
    if (matchingIndices) matchingIndices->clear();
    if (cancelled && cancelled()) return {};
    if (query.isEmpty() || isEmpty()) return {};
    if (m_mapped) {
        return matchMapped(query, fuzzyMode, excludes, totalMatches, matchingIndices,
                           candidateIndices, cancelled, hiddenMatches);
    }

    const int n = candidateIndices ? static_cast<int>(candidateIndices->size())
                                   : static_cast<int>(m_records.size());
    const auto termMasks = termCharacterMasks(query);

    struct FolderTerm {
        bool fuzzy = false;
        bool word = false;
        std::vector<std::uint8_t> holds;
    };
    std::vector<FolderTerm> folderTerms(query.terms.size());
    const auto holds = [&](const FolderTerm &state, std::string_view hay, std::string_view needle) {
        if (state.fuzzy) return utf8Subsequence(hay, needle);
        return state.word ? indexOfWord(hay, needle) >= 0 : hay.find(needle) != std::string_view::npos;
    };
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        if (!usesPathTree(term, fuzzyMode)) continue;
        FolderTerm &state = folderTerms[t];
        state.fuzzy = isFuzzyTerm(term, fuzzyMode);
        state.word = term.wordBoundary;
        state.holds.reserve(m_folders.size());
        for (const FolderNode &folder : m_folders) {
            const bool own = (folder.mask & termMasks[t]) == termMasks[t]
                && holds(state, folder.component, term.text);
            state.holds.push_back(own || (folder.parent >= 0
                                          && state.holds[static_cast<std::size_t>(folder.parent)]));
        }
    }

    std::atomic<RankKey> floor{0};

    struct alignas(64) Slice {
        std::vector<RankKey> heap;
        std::vector<int> indices;
        int count = 0;
        int hidden = 0;
    };

    const auto scanSlice = [&](int lo, int hi, Slice &out) {
        auto &heap = out.heap;
        heap.reserve(static_cast<std::size_t>(std::min(kMaxResults, hi - lo)));
        const auto keep = [&](RankKey key) {
            if (static_cast<int>(heap.size()) < kMaxResults) {
                heap.push_back(key);
                std::push_heap(heap.begin(), heap.end(), std::greater<>());
            } else if (key > heap.front()) {
                std::pop_heap(heap.begin(), heap.end(), std::greater<>());
                heap.back() = key;
                std::push_heap(heap.begin(), heap.end(), std::greater<>());
            } else {
                return;
            }
            if (static_cast<int>(heap.size()) == kMaxResults) {
                RankKey seen = floor.load(std::memory_order_relaxed);
                while (heap.front() > seen
                       && !floor.compare_exchange_weak(seen, heap.front(), std::memory_order_relaxed)) {
                }
            }
        };
        for (int pos = lo; pos < hi; ++pos) {
            if ((pos & 2047) == 0 && cancelled && cancelled()) return;
            const int i = candidateIndices ? (*candidateIndices)[static_cast<std::size_t>(pos)] : pos;
            assert(i >= 0 && static_cast<std::size_t>(i) < m_records.size());
            const std::size_t ui = static_cast<std::size_t>(i);
            const SearchRecord &rec = m_records[ui];

            bool excluded = false;
            for (const ExcludeMatcher &ex : excludes) {
                if (ex.matches(rec)) { excluded = true; break; }
            }
            if (excluded && !hiddenMatches && !matchingIndices) continue;

            const NormMasks &masks = m_masks[ui];
            const auto lookup = [&](std::size_t t, bool score) {
                const FolderTerm &state = folderTerms[t];
                const std::string_view needle(query.terms[t].text);
                const std::string_view path(rec.normPath);
                int best = INT_MIN;
                const auto consider = [&](std::string_view component) {
                    const auto result = fuzzyMatchV2(component, needle, true, false);
                    if (result.matched()) best = std::max(best, result.score);
                };
                for (std::size_t s = m_pathOffsets[ui]; s < m_pathOffsets[ui + 1]; ++s) {
                    const PathSegment &segment = m_pathSegments[s];
                    const bool filenameFits = (segment.filenameMask & termMasks[t]) == termMasks[t];
                    const std::string_view filename = path.substr(segment.filenameStart,
                                                                  segment.filenameEnd - segment.filenameStart);
                    if (!score) {
                        if (segment.leaf >= 0 && state.holds[static_cast<std::size_t>(segment.leaf)]) return 0;
                        if (filenameFits && holds(state, filename, needle)) return 0;
                        continue;
                    }
                    if (filenameFits) consider(filename);
                    for (int f = segment.leaf; f >= 0 && state.holds[static_cast<std::size_t>(f)];
                         f = m_folders[static_cast<std::size_t>(f)].parent) {
                        consider(m_folders[static_cast<std::size_t>(f)].component);
                    }
                }
                return best;
            };
            const PathTermLookup pathLookup(lookup);
            bool exact = false;
            const int bound = matchSearchRecordBound(rec, masks, query, termMasks,
                                                     fuzzyMode, &exact, &pathLookup);
            if (bound == INT_MIN) continue;
            if (excluded) {
                ++out.hidden;
                if (matchingIndices) out.indices.push_back(i);
                continue;
            }
            ++out.count;
            bool matched = true;
            if (exact) {
                keep(rankKey(bound, i));
            } else if (rankKey(bound, i) > floor.load(std::memory_order_relaxed)) {
                const int score = scoreSearchRecord(rec, masks, query, termMasks,
                                                    fuzzyMode, &pathLookup);
                if (score == INT_MIN) {
                    --out.count;
                    matched = false;
                } else {
                    keep(rankKey(score, i));
                }
            }
            if (matched && matchingIndices) out.indices.push_back(i);
        }
    };

    const int hwThreads = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    int workers = std::clamp(hwThreads - 1, 1, 12);
    constexpr int kMinPerThread = 2500;
    workers = std::clamp(n / kMinPerThread, 1, workers);

    std::vector<Slice> slices(static_cast<std::size_t>(workers));
    {
        std::vector<std::jthread> threads;
        threads.reserve(static_cast<std::size_t>(workers - 1));
        const int chunk = (n + workers - 1) / workers;
        int callerLo = std::min(n, (workers - 1) * chunk);
        for (int w = 0; w + 1 < workers; ++w) {
            const int lo = std::min(n, w * chunk);
            const int hi = std::min(n, lo + chunk);
            try {
                threads.emplace_back(scanSlice, lo, hi, std::ref(slices[static_cast<std::size_t>(w)]));
            } catch (const std::system_error &) {
                callerLo = lo;
                break;
            }
        }
        scanSlice(callerLo, n, slices.back());
    }

    if (cancelled && cancelled()) return {};

    std::vector<RankKey> ranked;
    int total = 0;
    int hidden = 0;
    for (const Slice &slice : slices) {
        total += slice.count;
        hidden += slice.hidden;
        ranked.insert(ranked.end(), slice.heap.begin(), slice.heap.end());
        if (matchingIndices) matchingIndices->insert(matchingIndices->end(), slice.indices.begin(), slice.indices.end());
    }
    if (totalMatches) *totalMatches = total;
    if (hiddenMatches) *hiddenMatches = hidden;

    const std::size_t retained = std::min(ranked.size(), static_cast<std::size_t>(kMaxResults));
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(retained), ranked.end(), std::greater<>());

    std::vector<ScoredResult> results;
    results.reserve(retained);
    for (std::size_t r = 0; r < retained; ++r) {
        const int index = keyIndex(ranked[r]);
        results.push_back({m_records[static_cast<std::size_t>(index)], keyScore(ranked[r]), index});
    }
    return results;
}

std::vector<ScoredResult> SearchIndex::matchMapped(const SearchQuery &query, bool fuzzyMode,
                                                   const ExclusionSet &excludes,
                                                   int *totalMatches, std::vector<int> *matchingIndices,
                                                   const std::vector<int> *candidateIndices,
                                                   const std::function<bool()> &cancelled,
                                                   int *hiddenMatches) const
{
    using namespace muzaiten::projections;
    const CatalogueSnapshot &snap = *m_mapped;
    const auto tracks = snap.tracks();
    const auto masksSpan = snap.normMasks();
    const auto folders = snap.folderNodes();
    const auto pathSegments = snap.pathSegments();
    const auto pathOffsets = snap.pathOffsets();
    const int totalTracks = static_cast<int>(tracks.size());
    const int n = candidateIndices ? static_cast<int>(candidateIndices->size()) : totalTracks;
    const auto termMasks = termCharacterMasks(query);

    struct FolderTerm {
        bool fuzzy = false;
        bool word = false;
        std::vector<std::uint8_t> holds;
    };
    std::vector<FolderTerm> folderTerms(query.terms.size());
    const auto holds = [&](const FolderTerm &state, std::string_view hay, std::string_view needle) {
        if (state.fuzzy) return utf8Subsequence(hay, needle);
        return state.word ? indexOfWord(hay, needle) >= 0 : hay.find(needle) != std::string_view::npos;
    };
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        if (!usesPathTree(term, fuzzyMode)) continue;
        FolderTerm &state = folderTerms[t];
        state.fuzzy = isFuzzyTerm(term, fuzzyMode);
        state.word = term.wordBoundary;
        state.holds.reserve(folders.size());
        for (const PackedFolderNode &folder : folders) {
            const bool own = (folder.mask & termMasks[t]) == termMasks[t]
                && holds(state, snap.string(folder.compOff, folder.compLen), term.text);
            state.holds.push_back(own || (folder.parent >= 0
                                          && state.holds[static_cast<std::size_t>(folder.parent)]));
        }
    }

    std::atomic<RankKey> floor{0};
    struct alignas(64) Slice {
        std::vector<RankKey> heap;
        std::vector<int> indices;
        int count = 0;
        int hidden = 0;
    };

    const bool hasOverrides = !m_ratingOverrides.empty();
    const auto scanSlice = [&](int lo, int hi, Slice &out) {
        auto &heap = out.heap;
        heap.reserve(static_cast<std::size_t>(std::min(kMaxResults, hi - lo)));
        const auto keep = [&](RankKey key) {
            if (static_cast<int>(heap.size()) < kMaxResults) {
                heap.push_back(key);
                std::push_heap(heap.begin(), heap.end(), std::greater<>());
            } else if (key > heap.front()) {
                std::pop_heap(heap.begin(), heap.end(), std::greater<>());
                heap.back() = key;
                std::push_heap(heap.begin(), heap.end(), std::greater<>());
            } else {
                return;
            }
            if (static_cast<int>(heap.size()) == kMaxResults) {
                RankKey seen = floor.load(std::memory_order_relaxed);
                while (heap.front() > seen
                       && !floor.compare_exchange_weak(seen, heap.front(), std::memory_order_relaxed)) {
                }
            }
        };

        for (int pos = lo; pos < hi; ++pos) {
            if ((pos & 2047) == 0 && cancelled && cancelled()) return;
            const int i = candidateIndices ? (*candidateIndices)[static_cast<std::size_t>(pos)] : pos;
            assert(i >= 0 && i < totalTracks);
            const std::size_t idx = static_cast<std::size_t>(i);
            const PackedTrack &tr = tracks[idx];

            const std::string_view normTitle = snap.string(tr.normTitle);
            const std::string_view normArtist = snap.string(tr.normArtist);
            const std::string_view normAlbumArtist = snap.string(tr.normAlbumArtist);
            const std::string_view normAlbum = snap.string(tr.normAlbum);
            const std::string_view normFilename = snap.string(tr.normFilename);
            const std::string_view normPath = snap.string(tr.normPath);

            bool excluded = false;
            for (const ExcludeMatcher &ex : excludes) {
                if (ex.matchesUtf8(normPath, normTitle, normArtist, normAlbumArtist, normAlbum)) {
                    excluded = true;
                    break;
                }
            }
            if (excluded && !hiddenMatches && !matchingIndices) continue;

            int rating = tr.effectiveRating;
            if (hasOverrides) {
                const auto it = m_ratingOverrides.find(i);
                if (it != m_ratingOverrides.end()) rating = it->second;
            }

            const MappedRecordView view{
                {normTitle, normArtist, normAlbumArtist, normAlbum, normFilename, normPath},
                snap.string(tr.codec),
                snap.string(tr.extension),
                tr.year,
                rating,
                tr.durationMs,
                tr.sampleRateHz,
                tr.bitrateKbps,
                tr.channels,
            };
            const NormMasks &masks = masksSpan[idx].masks;

            const auto lookup = [&](std::size_t t, bool score) {
                const FolderTerm &state = folderTerms[t];
                const std::string_view needle(query.terms[t].text);
                int best = INT_MIN;
                const auto consider = [&](std::string_view component) {
                    const auto result = fuzzyMatchV2(component, needle, true, false);
                    if (result.matched()) best = std::max(best, result.score);
                };
                for (std::uint32_t s = pathOffsets[idx]; s < pathOffsets[idx + 1]; ++s) {
                    const PackedPathSegment &segment = pathSegments[s];
                    const bool filenameFits = (segment.filenameMask & termMasks[t]) == termMasks[t];
                    std::string_view fnameUtf8;
                    if (filenameFits && segment.filenameStart <= normPath.size()
                        && segment.filenameEnd >= segment.filenameStart
                        && segment.filenameEnd <= normPath.size()) {
                        fnameUtf8 = normPath.substr(segment.filenameStart,
                                                    segment.filenameEnd - segment.filenameStart);
                    }
                    if (!score) {
                        if (segment.leaf >= 0 && state.holds[static_cast<std::size_t>(segment.leaf)]) return 0;
                        if (filenameFits && holds(state, fnameUtf8, needle)) return 0;
                        continue;
                    }
                    if (filenameFits) consider(fnameUtf8);
                    for (int f = segment.leaf; f >= 0 && state.holds[static_cast<std::size_t>(f)];
                         f = folders[static_cast<std::size_t>(f)].parent) {
                        const PackedFolderNode &fn = folders[static_cast<std::size_t>(f)];
                        consider(snap.string(fn.compOff, fn.compLen));
                    }
                }
                return best;
            };
            const PathTermLookup pathLookup(lookup);
            bool exact = false;
            const int bound = matchSearchRecordBound(view, masks, query, termMasks,
                                                     fuzzyMode, &exact, &pathLookup);
            if (bound == INT_MIN) continue;
            if (excluded) {
                ++out.hidden;
                if (matchingIndices) out.indices.push_back(i);
                continue;
            }
            ++out.count;
            bool matched = true;
            if (exact) {
                keep(rankKey(bound, i));
            } else if (rankKey(bound, i) > floor.load(std::memory_order_relaxed)) {
                const int score = scoreSearchRecord(view, masks, query, termMasks,
                                                    fuzzyMode, &pathLookup);
                if (score == INT_MIN) {
                    --out.count;
                    matched = false;
                } else {
                    keep(rankKey(score, i));
                }
            }
            if (matched && matchingIndices) out.indices.push_back(i);
        }
    };

    const int hwThreads = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));
    int workers = std::clamp(hwThreads - 1, 1, 12);
    constexpr int kMinPerThread = 2500;
    workers = std::clamp(n / kMinPerThread, 1, workers);

    std::vector<Slice> slices(static_cast<std::size_t>(workers));
    {
        std::vector<std::jthread> threads;
        threads.reserve(static_cast<std::size_t>(workers - 1));
        const int chunk = (n + workers - 1) / workers;
        int callerLo = std::min(n, (workers - 1) * chunk);
        for (int w = 0; w + 1 < workers; ++w) {
            const int lo = std::min(n, w * chunk);
            const int hi = std::min(n, lo + chunk);
            try {
                threads.emplace_back(scanSlice, lo, hi, std::ref(slices[static_cast<std::size_t>(w)]));
            } catch (const std::system_error &) {
                callerLo = lo;
                break;
            }
        }
        scanSlice(callerLo, n, slices.back());
    }

    if (cancelled && cancelled()) return {};

    std::vector<RankKey> ranked;
    int total = 0;
    int hidden = 0;
    for (const Slice &slice : slices) {
        total += slice.count;
        hidden += slice.hidden;
        ranked.insert(ranked.end(), slice.heap.begin(), slice.heap.end());
        if (matchingIndices) matchingIndices->insert(matchingIndices->end(), slice.indices.begin(), slice.indices.end());
    }
    if (totalMatches) *totalMatches = total;
    if (hiddenMatches) *hiddenMatches = hidden;

    const std::size_t retained = std::min(ranked.size(), static_cast<std::size_t>(kMaxResults));
    std::partial_sort(ranked.begin(), ranked.begin() + static_cast<std::ptrdiff_t>(retained), ranked.end(), std::greater<>());

    std::vector<ScoredResult> results;
    results.reserve(retained);
    for (std::size_t r = 0; r < retained; ++r) {
        const int index = keyIndex(ranked[r]);
        std::optional<int> ratingOv;
        if (hasOverrides) {
            const auto it = m_ratingOverrides.find(index);
            if (it != m_ratingOverrides.end()) ratingOv = it->second;
        }
        results.push_back({
            snap.materializeSearchRecord(static_cast<std::uint32_t>(index), ratingOv),
            keyScore(ranked[r]),
            index,
        });
    }
    return results;
}

// ---- highlight positions (delegate) ---------------------------------------

namespace {

std::vector<int> termPositions(std::string_view hay, const Term &term, bool fuzzyMode)
{
    const std::string_view needle = term.text;
    std::vector<int> positions;
    if (needle.empty()) return positions;

    if (isFuzzyTerm(term, fuzzyMode)) {
        const MatchResult mr = fuzzyMatchV2(hay, needle, /*caseSensitive=*/true, /*withPositions=*/true);
        if (mr.matched()) positions = mr.positions;
        return positions;
    }

    const std::size_t needleCps = muzaiten::native::countUtf8CodePoints(needle);
    const bool asciiHay = isPureAscii(hay);
    const auto spanByte = [&](std::size_t byteStart) {
        const std::size_t cpStart = asciiHay ? byteStart
                                             : muzaiten::native::countUtf8CodePoints(hay.substr(0, byteStart));
        for (std::size_t k = 0; k < needleCps; ++k) {
            positions.push_back(static_cast<int>(cpStart + k));
        }
    };
    const auto bounded = [&](std::size_t start) {
        return !term.wordBoundary || atWordBoundaries(hay, start, needle.size());
    };
    if (term.prefixAnchor && term.suffixAnchor) {
        if (hay == needle) spanByte(0);
    } else if (term.prefixAnchor) {
        if (hay.starts_with(needle) && bounded(0)) spanByte(0);
    } else if (term.suffixAnchor) {
        if (hay.ends_with(needle) && bounded(hay.size() - needle.size())) {
            spanByte(hay.size() - needle.size());
        }
    } else {
        for (std::size_t idx = hay.find(needle); idx != std::string_view::npos;
             idx = hay.find(needle, idx + 1)) {
            if (bounded(idx)) spanByte(idx);
        }
    }
    return positions;
}

std::vector<char32_t> codePoints(std::string_view text)
{
    std::vector<char32_t> out;
    out.reserve(text.size());
    for (std::size_t offset = 0; offset < text.size();) {
        char32_t cp = 0;
        offset += muzaiten::native::decodeUtf8(text, offset, cp);
        out.push_back(cp);
    }
    return out;
}

// Adds the source characters behind the matched characters of one fold. Some
// source characters have no folded letter of their own: a tone mark or vowel
// point is lit with the letter it sits on, and a silent letter when the
// letters on both sides are.
void appendSourcePositions(const Fold::FoldResult &folded, const std::vector<int> &foldedPositions,
                           const std::vector<char32_t> &source, std::vector<int> &out)
{
    if (foldedPositions.empty()) return;
    std::vector<bool> hasLetter(source.size());
    for (const int s : folded.srcIndex) hasLetter[static_cast<std::size_t>(s)] = true;
    std::vector<bool> lit(source.size());
    for (const int p : foldedPositions) {
        if (p >= 0 && static_cast<std::size_t>(p) < folded.srcIndex.size()) {
            lit[static_cast<std::size_t>(folded.srcIndex[static_cast<std::size_t>(p)])] = true;
        }
    }
    for (std::size_t i = 1; i < source.size(); ++i) {
        if (hasLetter[i] || !lit[i - 1]) continue;
        std::size_t next = i + 1;
        while (next < source.size() && !hasLetter[next]) ++next;
        lit[i] = muzaiten::native::isUnicodeMark(source[i]) || (next < source.size() && lit[next]);
    }
    for (std::size_t i = 0; i < lit.size(); ++i) {
        if (lit[i]) out.push_back(static_cast<int>(i));
    }
}

} // namespace

std::vector<int> highlightPositions(std::string_view text, const SearchQuery &query,
                                    HighlightField field, bool fuzzyMode)
{
    if (text.empty() || query.isEmpty()) return {};

    const auto applies = [field](const Term &term) {
        return termAppliesTo(term, field) && !term.text.empty();
    };
    if (std::none_of(query.terms.begin(), query.terms.end(), applies)) return {};

    // The primary fold answers most terms. Alternate readings can number in the
    // dozens for Han text, so they are derived only when a term needs them.
    std::vector<Fold::FoldResult> folds;
    folds.push_back(Fold::fold(text));
    bool allReadings = false;
    const auto foldAlternates = [&] {
        if (allReadings) return;
        allReadings = true;
        if (!isPureAscii(text)) folds = Fold::foldAll(text);
        if (field == HighlightField::Path) return;
        if (auto plain = Fold::foldWithoutSigns(text); !plain.text.empty()) folds.push_back(std::move(plain));
    };

    const std::vector<char32_t> source = codePoints(text);
    std::vector<int> positions;
    for (const Term &term : query.terms) {
        if (!applies(term)) continue;
        if (field == HighlightField::Path && pathByComponent(term, fuzzyMode)) {
            foldAlternates();
            int bestScore = INT_MIN;
            std::vector<int> bestPositions;
            for (const Fold::FoldResult &folded : folds) {
                const std::string_view path(folded.text);
                std::size_t compCpStart = 0;
                for (std::size_t start = 0; start <= path.size();) {
                    std::size_t end = path.find('/', start);
                    if (end == std::string_view::npos) end = path.size();
                    const std::string_view comp = path.substr(start, end - start);
                    const auto result = fuzzyMatchV2(comp, term.text, true, true);
                    if (result.matched() && result.score > bestScore) {
                        bestScore = result.score;
                        std::vector<int> inPath = result.positions;
                        for (int &p : inPath) p += static_cast<int>(compCpStart);
                        bestPositions.clear();
                        appendSourcePositions(folded, inPath, source, bestPositions);
                    }
                    if (end == path.size()) break;
                    compCpStart += muzaiten::native::countUtf8CodePoints(comp) + 1;
                    start = end + 1;
                }
            }
            positions.insert(positions.end(), bestPositions.begin(), bestPositions.end());
            continue;
        }
        for (std::size_t k = 0;; ++k) {
            if (k == folds.size()) foldAlternates();
            if (k >= folds.size()) break;
            const Fold::FoldResult &folded = folds[k];
            const std::vector<int> foldedPos = termPositions(folded.text, term, fuzzyMode);
            if (foldedPos.empty()) continue;
            appendSourcePositions(folded, foldedPos, source, positions);
            break;
        }
    }
    std::sort(positions.begin(), positions.end());
    positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
    return positions;
}

} // namespace Search
