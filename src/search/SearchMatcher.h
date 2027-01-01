#pragma once

#include "search/SearchQuery.h"
#include "search/fold/Fold.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Search {

struct SearchRecord;

enum class MatchFieldRole {
    Free,
    Title,
    Artist,
    AlbumArtist,
    Album,
    Path,
    Filename,
    Codec,
    Extension,
};

struct MatchField {
    MatchFieldRole role = MatchFieldRole::Free;
    std::string text;
    std::string normText;
    int weight = 100;
};

inline MatchField makeField(MatchFieldRole role, std::string_view text, int weight)
{
    return {role, std::string(text), Fold::foldSegments(text), weight};
}

struct MatchNumeric {
    TermKind kind = TermKind::Year;
    std::int64_t value = 0;
};

struct MatchDocument {
    int row = -1;
    std::vector<MatchField> fields;
    std::vector<MatchNumeric> numeric;
};

struct PanelMatch {
    int row = -1;
    int score = 0;
};

// Whether text[start, start + length) (byte offsets in UTF-8) has a word
// boundary at both ends, fzf's rule for a 'word' term.
bool atWordBoundaries(std::string_view text, std::size_t start, std::size_t length);

// The first byte offset of needle at or after from with a word boundary at
// both ends, or -1.
std::ptrdiff_t indexOfWord(std::string_view text, std::string_view needle, std::size_t from = 0);

int matchDocument(const MatchDocument &doc, const SearchQuery &query, bool fuzzyMode);
std::vector<PanelMatch> matchDocumentsInDisplayOrder(const std::vector<MatchDocument> &docs,
                                                     const SearchQuery &query,
                                                     bool fuzzyMode);

inline int firstPanelMatchRow(const std::vector<MatchDocument> &docs, std::string_view text)
{
    if (text.empty()) return -1;
    const auto q = SearchQuery::parse(text);
    if (q.isEmpty()) return -1;
    const auto matches = matchDocumentsInDisplayOrder(docs, q, false);
    return matches.empty() ? -1 : matches.front().row;
}

int matchSearchRecord(const SearchRecord &rec, const SearchQuery &query, bool fuzzyMode);

enum NormSlot { NormTitle, NormArtist, NormAlbumArtist, NormAlbum, NormFilename, NormPath, NormSlotCount };
using NormMasks = std::array<std::uint64_t, NormSlotCount>;
std::uint64_t normCharacterMask(std::string_view text);
NormMasks recordNormMasks(const SearchRecord &rec);
std::vector<std::uint64_t> termCharacterMasks(const SearchQuery &query);

bool pathByComponent(const Term &term, bool fuzzyMode);
bool usesPathTree(const Term &term, bool fuzzyMode);

// Borrows a callable for the length of one match. std::function_ref does the
// same, but the standard library of GCC 15 doesn't have it.
class PathTermLookup {
public:
    template <typename Lookup>
    explicit PathTermLookup(const Lookup &lookup)
        : m_lookup(&lookup),
          m_call([](const void *target, std::size_t term, bool score) {
              return (*static_cast<const Lookup *>(target))(term, score);
          })
    {
    }
    int operator()(std::size_t term, bool score) const { return m_call(m_lookup, term, score); }

private:
    const void *m_lookup;
    int (*m_call)(const void *, std::size_t, bool);
};
int matchSearchRecordBound(const SearchRecord &rec, const NormMasks &masks,
                           const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                           bool fuzzyMode, bool *exact,
                           const PathTermLookup *pathLookup = nullptr);
int scoreSearchRecord(const SearchRecord &rec, const NormMasks &masks,
                      const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                      bool fuzzyMode, const PathTermLookup *pathLookup = nullptr);

struct MappedRecordView {
    std::array<std::string_view, NormSlotCount> norms{};
    std::string_view codec;
    std::string_view extension;
    int year = 0;
    int rating0To100 = -1;
    std::int64_t durationMs = 0;
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
};

int matchSearchRecordBound(const MappedRecordView &rec, const NormMasks &masks,
                           const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                           bool fuzzyMode, bool *exact,
                           const PathTermLookup *pathLookup = nullptr);
int scoreSearchRecord(const MappedRecordView &rec, const NormMasks &masks,
                      const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                      bool fuzzyMode, const PathTermLookup *pathLookup = nullptr);

} // namespace Search
