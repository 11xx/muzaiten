#include "search/SearchIndex.h"

#include "projections/CatalogueSnapshot.h"
#include "search/FuzzyMatch.h"
#include "search/SearchMatcher.h"
#include "search/SearchQuery.h"
#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

#include <QVarLengthArray>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>
#include <functional>
#include <limits>
#include <system_error>
#include <thread>
#include <vector>

namespace Search {

namespace {

std::atomic<quint64> nextGeneration{0};

template <typename Size>
Size appendCapacity(Size current, Size required)
{
    if (required <= current) return current;
    const Size increment = std::max<Size>(Size{1}, current / 2);
    if (current > std::numeric_limits<Size>::max() - increment) return required;
    return std::max(required, current + increment);
}

// ---- highlight helpers (delegate, on-screen rows only) --------------------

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

} // namespace

// ---- SearchIndex -----------------------------------------------------------

void SearchIndex::build(QVector<SearchRecord> records)
{
    m_mapped.reset();
    m_ratingOverrides.clear();
    m_materializedRecords = QVector<SearchRecord>{};
    m_records = std::move(records);
    m_masks.clear();
    m_folders.clear();
    m_folderIds.clear();
    m_pathSegments.clear();
    m_pathOffsets.clear();
    m_pathOffsets.push_back(0);
    m_masks.reserve(static_cast<std::size_t>(m_records.size()));
    for (const SearchRecord &rec : m_records) {
        m_masks.push_back(recordNormMasks(rec));
        indexPath(rec.normPath);
    }
    m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
}

void SearchIndex::attachMapped(std::shared_ptr<const muzaiten::projections::CatalogueSnapshot> snapshot)
{
    m_records = QVector<SearchRecord>{};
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
    m_materializedRecords = QVector<SearchRecord>{};
    m_mapped = std::move(snapshot);
    m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
}

void SearchIndex::append(QVector<SearchRecord> records)
{
    if (m_mapped) {
        QVector<SearchRecord> all = this->records();
        all.append(std::move(records));
        build(std::move(all));
        return;
    }
    if (m_records.isEmpty()) {
        build(std::move(records));
        return;
    }
    const qsizetype requiredRecords = m_records.size() + records.size();
    if (requiredRecords > m_records.capacity()) {
        m_records.reserve(appendCapacity(m_records.capacity(), requiredRecords));
    }
    const std::size_t requiredMasks = m_masks.size() + static_cast<std::size_t>(records.size());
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
    m_materializedRecords = QVector<SearchRecord>{};
    m_records = QVector<SearchRecord>{};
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

const QVector<SearchRecord> &SearchIndex::records() const
{
    if (!m_mapped) return m_records;
    if (m_materializedRecords.isEmpty() && m_mapped->trackCount() > 0) {
        const std::size_t n = m_mapped->trackCount();
        m_materializedRecords.reserve(static_cast<qsizetype>(n));
        for (std::size_t i = 0; i < n; ++i) {
            const int idx = static_cast<int>(i);
            const auto ov = m_ratingOverrides.constFind(idx);
            std::optional<int> ratingOv;
            if (ov != m_ratingOverrides.cend()) ratingOv = ov.value();
            m_materializedRecords.push_back(m_mapped->materializeSearchRecord(static_cast<std::uint32_t>(i), ratingOv));
        }
    }
    return m_materializedRecords;
}

bool SearchIndex::updateTrackRating(const QString &path, int rating0To100, const QString &recordingSubject)
{
    if (path.isEmpty() && recordingSubject.isEmpty()) return false;
    bool changed = false;
    if (m_mapped) {
        const auto tracks = m_mapped->tracks();
        const auto applyAt = [&](std::uint32_t idx) {
            if (idx >= tracks.size()) return;
            const int key = static_cast<int>(idx);
            const auto it = m_ratingOverrides.constFind(key);
            const int current = it != m_ratingOverrides.cend() ? it.value() : tracks[idx].effectiveRating;
            if (current == rating0To100) return;
            m_ratingOverrides.insert(key, rating0To100);
            changed = true;
        };
        if (!path.isEmpty()) {
            const QByteArray utf8 = path.toUtf8();
            m_mapped->forEachTrackByPath(
                std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), applyAt);
        }
        if (!recordingSubject.isEmpty()) {
            const QByteArray utf8 = recordingSubject.toUtf8();
            m_mapped->forEachTrackByRecording(
                std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())), applyAt);
        }
        if (changed) {
            m_materializedRecords = QVector<SearchRecord>{};
            m_generation = nextGeneration.fetch_add(1, std::memory_order_relaxed) + 1;
        }
        return changed;
    }
    for (SearchRecord &rec : m_records) {
        const bool pathMatch = !path.isEmpty() && rec.path == path;
        const bool subjectMatch = !recordingSubject.isEmpty() && rec.localCatalogue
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

void SearchIndex::indexPath(const QString &normPath)
{
    const QStringView path(normPath);
    for (qsizetype segmentStart = 0; segmentStart <= path.size();) {
        qsizetype segmentEnd = path.indexOf(Fold::kSegmentSeparator, segmentStart);
        if (segmentEnd < 0) segmentEnd = path.size();
        int parent = -1;
        qsizetype componentStart = segmentStart;
        qsizetype slash = path.indexOf(QLatin1Char('/'), componentStart);
        while (slash >= 0 && slash < segmentEnd) {
            if (slash > componentStart) {
                const QString component = path.mid(componentStart, slash - componentStart).toString();
                const QPair<int, QString> key{parent, component};
                const auto it = m_folderIds.constFind(key);
                if (it != m_folderIds.cend()) {
                    parent = *it;
                } else {
                    const int id = static_cast<int>(m_folders.size());
                    m_folders.push_back({parent, component, normCharacterMask(component)});
                    m_folderIds.insert(key, id);
                    parent = id;
                }
            }
            componentStart = slash + 1;
            slash = path.indexOf(QLatin1Char('/'), componentStart);
        }
        m_pathSegments.push_back({parent, static_cast<int>(componentStart), static_cast<int>(segmentEnd),
                                  normCharacterMask(path.mid(componentStart, segmentEnd - componentStart))});
        if (segmentEnd == path.size()) break;
        segmentStart = segmentEnd + 1;
    }
    m_pathOffsets.push_back(m_pathSegments.size());
}

namespace {

// A result's rank as one integer: higher score first, then lower record
// index, the order results are returned in. Comparing keys compares ranks.
using RankKey = quint64;

RankKey rankKey(int score, int index)
{
    const quint64 biased = static_cast<quint64>(static_cast<qint64>(score) + (qint64{1} << 31));
    return (biased << 32) | (0xFFFFFFFFu - static_cast<quint32>(index));
}

int keyScore(RankKey key)
{
    return static_cast<int>(static_cast<qint64>(key >> 32) - (qint64{1} << 31));
}

int keyIndex(RankKey key)
{
    return static_cast<int>(0xFFFFFFFFu - static_cast<quint32>(key & 0xFFFFFFFFu));
}

} // namespace

QVector<ScoredResult> SearchIndex::match(const SearchQuery &query, bool fuzzyMode,
                                          const ExclusionSet &excludes,
                                          int *totalMatches, QVector<int> *matchingIndices,
                                          const QVector<int> *candidateIndices,
                                          const std::function<bool()> &cancelled,
                                          int *hiddenMatches) const
{
    Q_ASSERT(!matchingIndices || matchingIndices != candidateIndices);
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

    // Each text term that uses the folder table decides every folder once:
    // it holds the term itself or inherits its parent's answer (folders are
    // numbered parents first). Component scores are computed only for the
    // few records that get scored.
    const auto subsequence = [](QStringView hay, QStringView needle) {
        qsizetype pos = 0;
        for (QChar ch : needle) {
            pos = hay.indexOf(ch, pos);
            if (pos < 0) return false;
            ++pos;
        }
        return true;
    };
    // A term without '/' that holds in a path lies inside one component, and
    // the '/' or the path's edge around a component bounds a word as well.
    struct FolderTerm {
        bool fuzzy = false;
        bool word = false;
        std::vector<quint8> holds;
    };
    std::vector<FolderTerm> folderTerms(static_cast<std::size_t>(query.terms.size()));
    const auto holds = [&](const FolderTerm &state, QStringView hay, QStringView needle) {
        if (state.fuzzy) return subsequence(hay, needle);
        return state.word ? indexOfWord(hay, needle) >= 0 : hay.contains(needle);
    };
    for (qsizetype t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        if (!usesPathTree(term, fuzzyMode)) continue;
        FolderTerm &state = folderTerms[static_cast<std::size_t>(t)];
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

    // Every worker keeps its own best kMaxResults ranks. Once a worker's heap
    // is full, its worst rank is a floor no shown result can fall below; it is
    // published so every worker skips scoring a record whose best possible rank
    // (its bound) is lower. Every record is still decided, so the total count
    // stays exact. A stale floor only costs extra scoring.
    std::atomic<RankKey> floor{0};

    // Aligned so workers' counters, written once per match, never share a line.
    struct alignas(64) Slice {
        std::vector<RankKey> heap;
        QVector<int> indices;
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
            const int i = candidateIndices ? candidateIndices->at(pos) : pos;
            Q_ASSERT(i >= 0 && i < m_records.size());
            const SearchRecord &rec = m_records[i];

            // Exclusions stay out of ranking, but query matches among them are
            // counted for the GUI status when requested.
            bool excluded = false;
            for (const ExcludeMatcher &ex : excludes) {
                if (ex.matches(rec)) { excluded = true; break; }
            }
            if (excluded && !hiddenMatches && !matchingIndices) continue;

            const NormMasks &masks = m_masks[static_cast<std::size_t>(i)];
            const auto lookup = [&](qsizetype t, bool score) {
                const FolderTerm &state = folderTerms[static_cast<std::size_t>(t)];
                const QStringView needle(query.terms[t].text);
                const QStringView path(rec.normPath);
                int best = INT_MIN;
                const auto consider = [&](QStringView component) {
                    const auto result = fuzzyMatchV2(component, needle, true, false);
                    if (result.matched()) best = std::max(best, result.score);
                };
                for (std::size_t s = m_pathOffsets[static_cast<std::size_t>(i)];
                     s < m_pathOffsets[static_cast<std::size_t>(i) + 1]; ++s) {
                    const PathSegment &segment = m_pathSegments[s];
                    const bool filenameFits = (segment.filenameMask & termMasks[t]) == termMasks[t];
                    const QStringView filename = path.mid(segment.filenameStart,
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
                // Counts use the same bound as visible records below the heap floor.
                ++out.hidden;
                if (matchingIndices) out.indices.append(i);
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
                    // The bound admitted what the scorer rejects: never let a
                    // disagreement surface as a counted, unscorable match.
                    --out.count;
                    matched = false;
                } else {
                    keep(rankKey(score, i));
                }
            }
            if (matched && matchingIndices) out.indices.append(i);
        }
    };

    // Fan the scan across cores, leaving one for the GUI and audio threads,
    // and stay serial for small indexes where spawning would not pay off.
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

    // Every shown result survives in some worker's heap: a record outranked
    // there by kMaxResults others is outranked globally too.
    std::vector<RankKey> ranked;
    int total = 0;
    int hidden = 0;
    for (const Slice &slice : slices) {
        total += slice.count;
        hidden += slice.hidden;
        ranked.insert(ranked.end(), slice.heap.begin(), slice.heap.end());
        if (matchingIndices) *matchingIndices += slice.indices;
    }
    if (totalMatches) *totalMatches = total;
    if (hiddenMatches) *hiddenMatches = hidden;

    const int retained = std::min(static_cast<int>(ranked.size()), kMaxResults);
    std::partial_sort(ranked.begin(), ranked.begin() + retained, ranked.end(), std::greater<>());

    QVector<ScoredResult> results;
    results.reserve(retained);
    for (int r = 0; r < retained; ++r) {
        const int index = keyIndex(ranked[static_cast<std::size_t>(r)]);
        results.push_back({m_records[index], keyScore(ranked[static_cast<std::size_t>(r)]), index});
    }
    return results;
}

QVector<ScoredResult> SearchIndex::matchMapped(const SearchQuery &query, bool fuzzyMode,
                                               const ExclusionSet &excludes,
                                               int *totalMatches, QVector<int> *matchingIndices,
                                               const QVector<int> *candidateIndices,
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

    struct StackWide {
        QVarLengthArray<char16_t, 256> asciiBuf;
        QString wideBuf;
        QStringView decode(std::string_view utf8)
        {
            if (utf8.empty()) return {};
            asciiBuf.resize(static_cast<qsizetype>(utf8.size()));
            for (std::size_t i = 0; i < utf8.size(); ++i) {
                const unsigned char c = static_cast<unsigned char>(utf8[i]);
                if (c >= 0x80) {
                    wideBuf = QString::fromUtf8(utf8.data(), static_cast<qsizetype>(utf8.size()));
                    return QStringView(wideBuf);
                }
                asciiBuf[static_cast<qsizetype>(i)] = c;
            }
            return QStringView(asciiBuf.constData(), asciiBuf.size());
        }
    };

    const auto subsequence = [](QStringView hay, QStringView needle) {
        qsizetype pos = 0;
        for (QChar ch : needle) {
            pos = hay.indexOf(ch, pos);
            if (pos < 0) return false;
            ++pos;
        }
        return true;
    };

    struct FolderTerm {
        bool fuzzy = false;
        bool word = false;
        std::vector<quint8> holds;
    };
    std::vector<FolderTerm> folderTerms(static_cast<std::size_t>(query.terms.size()));
    const auto holds = [&](const FolderTerm &state, QStringView hay, QStringView needle) {
        if (state.fuzzy) return subsequence(hay, needle);
        return state.word ? indexOfWord(hay, needle) >= 0 : hay.contains(needle);
    };
    {
        StackWide buf;
        for (qsizetype t = 0; t < query.terms.size(); ++t) {
            const Term &term = query.terms[t];
            if (!usesPathTree(term, fuzzyMode)) continue;
            FolderTerm &state = folderTerms[static_cast<std::size_t>(t)];
            state.fuzzy = isFuzzyTerm(term, fuzzyMode);
            state.word = term.wordBoundary;
            state.holds.reserve(folders.size());
            for (const PackedFolderNode &folder : folders) {
                const bool own = (folder.mask & termMasks[t]) == termMasks[t]
                    && holds(state, buf.decode(snap.string(folder.compOff, folder.compLen)), term.text);
                state.holds.push_back(own || (folder.parent >= 0
                                              && state.holds[static_cast<std::size_t>(folder.parent)]));
            }
        }
    }

    std::atomic<RankKey> floor{0};
    struct alignas(64) Slice {
        std::vector<RankKey> heap;
        QVector<int> indices;
        int count = 0;
        int hidden = 0;
    };

    const bool hasOverrides = !m_ratingOverrides.isEmpty();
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

        StackWide pathBuf;
        for (int pos = lo; pos < hi; ++pos) {
            if ((pos & 2047) == 0 && cancelled && cancelled()) return;
            const int i = candidateIndices ? candidateIndices->at(pos) : pos;
            Q_ASSERT(i >= 0 && i < totalTracks);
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
                const auto it = m_ratingOverrides.constFind(i);
                if (it != m_ratingOverrides.cend()) rating = it.value();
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

            const auto lookup = [&](qsizetype t, bool score) {
                const FolderTerm &state = folderTerms[static_cast<std::size_t>(t)];
                const QStringView needle(query.terms[t].text);
                int best = INT_MIN;
                const auto consider = [&](QStringView component) {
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
                        if (filenameFits && holds(state, pathBuf.decode(fnameUtf8), needle)) return 0;
                        continue;
                    }
                    if (filenameFits) consider(pathBuf.decode(fnameUtf8));
                    for (int f = segment.leaf; f >= 0 && state.holds[static_cast<std::size_t>(f)];
                         f = folders[static_cast<std::size_t>(f)].parent) {
                        const PackedFolderNode &fn = folders[static_cast<std::size_t>(f)];
                        consider(pathBuf.decode(snap.string(fn.compOff, fn.compLen)));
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
                if (matchingIndices) out.indices.append(i);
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
            if (matched && matchingIndices) out.indices.append(i);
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
        if (matchingIndices) *matchingIndices += slice.indices;
    }
    if (totalMatches) *totalMatches = total;
    if (hiddenMatches) *hiddenMatches = hidden;

    const int retained = std::min(static_cast<int>(ranked.size()), kMaxResults);
    std::partial_sort(ranked.begin(), ranked.begin() + retained, ranked.end(), std::greater<>());

    QVector<ScoredResult> results;
    results.reserve(retained);
    for (int r = 0; r < retained; ++r) {
        const int index = keyIndex(ranked[static_cast<std::size_t>(r)]);
        std::optional<int> ratingOv;
        if (hasOverrides) {
            const auto it = m_ratingOverrides.constFind(index);
            if (it != m_ratingOverrides.cend()) ratingOv = it.value();
        }
        results.push_back({
            snap.materializeSearchRecord(static_cast<std::uint32_t>(index), ratingOv),
            keyScore(ranked[static_cast<std::size_t>(r)]),
            index,
        });
    }
    return results;
}

// ---- highlight positions (delegate) ---------------------------------------

namespace {

// Positions in folded text `hay` that `term` matches, or none.
QVector<int> termPositions(const QString &hay, const Term &term, bool fuzzyMode)
{
    const QString &needle = term.text;
    QVector<int> positions;
    const auto span = [&](qsizetype start) {
        for (qsizetype k = 0; k < needle.length(); ++k) positions.append(static_cast<int>(start + k));
    };
    if (isFuzzyTerm(term, fuzzyMode)) {
        const MatchResult mr = fuzzyMatchV2(hay, needle, /*caseSensitive=*/true, /*withPositions=*/true);
        if (mr.matched()) positions = mr.positions;
        return positions;
    }
    const auto bounded = [&](qsizetype start) {
        return !term.wordBoundary || atWordBoundaries(hay, start, needle.length());
    };
    if (term.prefixAnchor && term.suffixAnchor) {
        if (hay == needle) span(0);
    } else if (term.prefixAnchor) {
        if (hay.startsWith(needle) && bounded(0)) span(0);
    } else if (term.suffixAnchor) {
        if (hay.endsWith(needle) && bounded(hay.length() - needle.length())) span(hay.length() - needle.length());
    } else {
        for (qsizetype idx = hay.indexOf(needle); idx >= 0; idx = hay.indexOf(needle, idx + 1)) {
            if (bounded(idx)) span(idx);
        }
    }
    return positions;
}

} // namespace

QVector<int> highlightPositions(const QString &text, const SearchQuery &query,
                                 HighlightField field, bool fuzzyMode)
{
    if (text.isEmpty() || query.isEmpty()) return {};

    // Match in folded space (the needle is already folded by the parser), then
    // project the matched positions back onto the original display string via
    // the fold's source-index map — folding can change length (ß→ss, 三→san,
    // dropped combining marks), so folded indices are not display indices. A
    // term that misses the primary fold is looked up in the alternate readings
    // the index also matched (한국어 found by "hangugeo").
    const QVector<Fold::FoldResult> folds = Fold::foldAll(text);

    QVector<int> positions;
    for (const Term &term : query.terms) {
        if (!termAppliesTo(term, field) || term.text.isEmpty()) continue;
        if (field == HighlightField::Path && pathByComponent(term, fuzzyMode)) {
            int bestScore = INT_MIN;
            QVector<int> bestPositions;
            for (const Fold::FoldResult &folded : folds) {
                const QStringView path(folded.text);
                for (qsizetype start = 0; start <= path.size();) {
                    qsizetype end = path.indexOf(QLatin1Char('/'), start);
                    if (end < 0) end = path.size();
                    const auto result = fuzzyMatchV2(path.mid(start, end - start),
                                                     QStringView(term.text), true, true);
                    if (result.matched() && result.score > bestScore) {
                        bestScore = result.score;
                        bestPositions.clear();
                        for (int p : result.positions) {
                            const qsizetype foldedIndex = start + p;
                            if (foldedIndex >= 0 && foldedIndex < folded.srcIndex.size())
                                bestPositions.append(folded.srcIndex.at(foldedIndex));
                        }
                    }
                    if (end == path.size()) break;
                    start = end + 1;
                }
            }
            positions += bestPositions;
            continue;
        }
        for (const Fold::FoldResult &folded : folds) {
            const QVector<int> foldedPos = termPositions(folded.text, term, fuzzyMode);
            if (foldedPos.isEmpty()) continue;
            for (const int p : foldedPos) {
                if (p >= 0 && p < folded.srcIndex.size()) positions.append(folded.srcIndex.at(p));
            }
            break;
        }
    }
    std::sort(positions.begin(), positions.end());
    positions.erase(std::unique(positions.begin(), positions.end()), positions.end());
    return positions;
}

} // namespace Search
