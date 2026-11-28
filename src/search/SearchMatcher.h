#pragma once

#include "search/SearchQuery.h"
#include "search/fold/Fold.h"

#include <QString>
#include <QStringView>
#include <array>
#include <QVector>
#include <functional>
#include <string_view>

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
    Extension,   // the name on disk; `codec:` and `ext:` answer different questions
};

struct MatchField {
    MatchFieldRole role = MatchFieldRole::Free;
    QString text;
    QString normText;
    int weight = 100;
};

// Build a MatchField whose normalized form comes from the shared fold engine, so
// the in-panel document filter matches by the same diacritic/script/romaji rules
// and alternate readings as the library index. `text` keeps its original casing
// for display.
inline MatchField makeField(MatchFieldRole role, const QString &text, int weight)
{
    return {role, text, Fold::foldSegments(text), weight};
}

struct MatchNumeric {
    TermKind kind = TermKind::Year;
    qint64 value = 0;
};

struct MatchDocument {
    int row = -1;
    QVector<MatchField> fields;
    QVector<MatchNumeric> numeric;
};

struct PanelMatch {
    int row = -1;
    int score = 0;
};

// Whether text[start, start + length) has a word boundary at both ends, fzf's
// rule for a `'word'` term: each end is the text's edge or a character other
// than a letter, a digit or a combining mark. Characters outside the BMP are
// judged whole, never by their surrogate halves.
bool atWordBoundaries(QStringView text, qsizetype start, qsizetype length);
// The first occurrence of `needle` at or after `from` with a word boundary at
// both ends, or -1.
qsizetype indexOfWord(QStringView text, QStringView needle, qsizetype from = 0);

int matchDocument(const MatchDocument &doc, const SearchQuery &query, bool fuzzyMode);
QVector<PanelMatch> matchDocumentsInDisplayOrder(const QVector<MatchDocument> &docs,
                                                  const SearchQuery &query,
                                                  bool fuzzyMode);

inline int firstPanelMatchRow(const QVector<MatchDocument> &docs, const QString &text)
{
    if (text.trimmed().isEmpty()) return -1;
    const auto matches = matchDocumentsInDisplayOrder(docs, SearchQuery::parse(text), false);
    return matches.isEmpty() ? -1 : matches.first().row;
}

// Hot-path matcher for the library index. This keeps SearchIndex from building
// per-record document vectors while sharing the same term/scoring rules.
int matchSearchRecord(const SearchRecord &rec, const SearchQuery &query, bool fuzzyMode);

// Character-presence masks for the six folded record fields.
enum NormSlot { NormTitle, NormArtist, NormAlbumArtist, NormAlbum, NormFilename, NormPath, NormSlotCount };
using NormMasks = std::array<quint64, NormSlotCount>;
quint64 normCharacterMask(QStringView text);
NormMasks recordNormMasks(const SearchRecord &rec);
QVector<quint64> termCharacterMasks(const SearchQuery &query);
// Whether a text term matches the path field inside one folder name or the
// file name rather than across the whole path: a fuzzy free-text term without
// '/' does, so letters scattered over several folders never add up to a match.
bool pathByComponent(const Term &term, bool fuzzyMode);
// Whether the index may decide a term's path field through its folder table:
// every term that matches by component, and every unanchored exact term
// without '/', whose substring lies inside one component anyway.
bool usesPathTree(const Term &term, bool fuzzyMode);
// Decides a text term's path field through the index's folder table: with
// `score` false it returns 0 when the path holds the term and INT_MIN when not;
// with `score` true it returns the best fuzzy score of one component (weight
// not included), or INT_MIN.
using PathTermLookup = std::function_ref<int(qsizetype term, bool score)>;
int matchSearchRecordBound(const SearchRecord &rec, const NormMasks &masks,
                           const SearchQuery &query, const QVector<quint64> &termMasks,
                           bool fuzzyMode, bool *exact,
                           const PathTermLookup *pathLookup = nullptr);
int scoreSearchRecord(const SearchRecord &rec, const NormMasks &masks,
                      const SearchQuery &query, const QVector<quint64> &termMasks,
                      bool fuzzyMode, const PathTermLookup *pathLookup = nullptr);

// Zero-copy UTF-8 view over a mapped PackedTrack for SearchIndex::match().
struct MappedRecordView {
    std::array<std::string_view, NormSlotCount> norms{};
    std::string_view codec;
    std::string_view extension;
    int year = 0;
    int rating0To100 = -1;
    qint64 durationMs = 0;
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
};

int matchSearchRecordBound(const MappedRecordView &rec, const NormMasks &masks,
                           const SearchQuery &query, const QVector<quint64> &termMasks,
                           bool fuzzyMode, bool *exact,
                           const PathTermLookup *pathLookup = nullptr);
int scoreSearchRecord(const MappedRecordView &rec, const NormMasks &masks,
                      const SearchQuery &query, const QVector<quint64> &termMasks,
                      bool fuzzyMode, const PathTermLookup *pathLookup = nullptr);

} // namespace Search
