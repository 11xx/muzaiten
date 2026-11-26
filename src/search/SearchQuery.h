#pragma once

// Search query grammar.
//
// A query string is split on whitespace into terms (fzf's `\ ` keeps a literal
// space inside one term, e.g. `'rock\ roll'`).  Terms AND together,
// order-independent, except that a lone `|` between two terms ORs them, as in
// fzf: `^core go$ | rb$ | py$` is "^core" AND ("go$" OR "rb$" OR "py$").  A
// bar with no term before it, or right after another bar, is literal text,
// and a trailing bar does nothing.  Terms are of two kinds:
//
//   Free terms — matched against the combined text haystack (title + artist +
//   album-artist + album + filename + path + date) or against a specific field
//   when prefixed with "field:".  fzf's operators are supported on free
//   terms, with fzf's meaning in fuzzy mode (see isFuzzyTerm), and wrap the
//   field prefix (!artist:davis):
//     ^word   — prefix anchor (must start the field), exact
//     word$   — suffix anchor, exact
//     !word   — negate (must NOT match), exact
//     'word   — exact match in fuzzy mode; !'word excludes fuzzy matches
//     'word'  — exact match with a word boundary at both ends, in both
//               modes (atWordBoundaries in SearchMatcher.h); ^ and $
//               outside the quotes anchor it
//
//   Quoted field values — a field value may carry spaces when double-quoted
//   directly after the colon (strict, no space between ':' and '"'):
//     artist:"the beatles"   title:"my hood"
//   The value matches as a single folded phrase (one substring/subsequence)
//   rather than separate AND-ed words, which is far more precise. Internal
//   whitespace is condensed to single spaces; \" and \\ are literal. A bare
//   "quoted phrase" (no field) matches as one phrase across the haystack.
//
//   Field tokens — constrain a specific attribute:
//     artist:      albumartist:    album:    title:    path:    file:
//     ext:flac     (extension, no comparison op)
//     codec:       (same as ext but from the codec column)
//     year:>=2000  kbps:>320   khz:>=96   hz:>=96000
//     ch:2         dur:>3:30   rating:>=80
//
//   Numeric comparison operators: = > < >= <=
//   If omitted, defaults to "==" (exact for ext/codec, ">=" for numeric).

#include <QString>
#include <QVector>

namespace Search {

enum class TermKind {
    FreeText,        // match across the default haystack
    // field-restricted text
    ArtistText,
    AlbumArtistText,
    AlbumText,
    TitleText,
    PathText,
    FilenameText,
    CodecText,       // codec: free-text match
    // numeric tokens
    Year,
    Rating,          // 0–100
    DurationMs,      // compared in milliseconds (user enters m:ss or seconds)
    SampleRateHz,    // khz: / hz:
    BitrateKbps,     // kbps: / bitrate:
    Channels,        // ch:
    Extension,       // ext:  (text match on codec/extension field)
};

enum class CompareOp { Eq, Ne, Lt, Le, Gt, Ge };

struct Term {
    TermKind  kind   = TermKind::FreeText;
    CompareOp op     = CompareOp::Eq;    // for numeric tokens; Eq = contains for text
    QString   text;          // lowercased pattern for matching
    QString   rawText;       // original casing (for display)
    bool      negate      = false;  // ! prefix
    bool      prefixAnchor= false;  // ^ prefix
    bool      suffixAnchor= false;  // $ suffix
    bool      forceExact  = false;  // ' prefix (no-op when not in fuzzy mode)
    bool      wordBoundary= false;  // 'quoted' on both ends
    bool      orWithPrevious = false; // joined to the previous term's group by `|`
    qint64    numericValue= 0;      // parsed value for numeric tokens
};

// Whether `term` matches as a subsequence scored by fzf's matcher rather than
// as an exact substring, by fzf's operator rules: in fuzzy mode a bare term is
// fuzzy, `'` makes it exact, `!` makes it an exact exclusion that `'` turns
// back into a fuzzy one, and `^`, `$` or `'word'` match exactly. In plain
// mode every term is exact.
inline bool isFuzzyTerm(const Term &term, bool fuzzyMode)
{
    if (!fuzzyMode || term.prefixAnchor || term.suffixAnchor || term.wordBoundary) return false;
    return term.negate ? term.forceExact : !term.forceExact;
}

// The terms form OR groups of consecutive terms, the first of each group
// without orWithPrevious; a record matches when every group has a term that
// matches it (a negated term matches by being absent).
struct SearchQuery {
    QVector<Term> terms;
    bool isEmpty() const { return terms.isEmpty(); }

    // Parse a query string into terms.
    static SearchQuery parse(const QString &queryString);
};

// True when every match of `after` must also match `before`. Terms keep their
// order and grouping; only one existing positive text term without a word
// boundary may grow (and not gain its first '/', which switches a path to
// whole-path matching), and one conjunct may be appended, never an
// alternative.
bool narrows(const SearchQuery &before, const SearchQuery &after);

// Wrap a raw value as a strict key:"..." phrase value: surrounds it with double
// quotes and backslash-escapes embedded " and \. Used to build precise scoped
// queries (e.g. artist:"suni clay") that match as one phrase.
QString quoteFieldValue(const QString &raw);

} // namespace Search
