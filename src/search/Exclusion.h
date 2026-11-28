#pragma once

// Result exclusion: glob patterns that keep matching records out of displayed
// results. GUI searches still check their query matches for the hidden count;
// excluded records never consume the displayed result cap.
//
// Each rule is a glob (*, ?) plus a scope. Literal runs fold like search
// queries, with wildcard boundaries preserved. Globs are auto-lowered to the
// cheapest matcher at compile time: a bare word or `*word*` becomes a substring
// test, `word*` a prefix, `*word` a suffix, and anything with interior `*`/`?`
// falls back to a compiled wildcard regex.

#include <QMetaType>
#include <QRegularExpression>
#include <QString>
#include <QStringView>
#include <QVector>

#include <string_view>

namespace Search {

struct SearchRecord;

enum class ExcludeScope {
    Path,      // match the file path / directory only
    AnyField,  // match path + title + artist + album-artist + album
};

struct ExcludeRule {
    QString      glob;
    ExcludeScope scope = ExcludeScope::Path;
};

class ExcludeMatcher {
public:
    explicit ExcludeMatcher(const ExcludeRule &rule);

    // True if the record should be excluded from results.
    bool matches(const SearchRecord &rec) const;
    bool matchesUtf8(std::string_view normPath,
                     std::string_view normTitle,
                     std::string_view normArtist,
                     std::string_view normAlbumArtist,
                     std::string_view normAlbum) const;

    bool isValid() const { return m_valid; }

private:
    enum class Kind { Substring, Prefix, Suffix, Regex };

    bool matchField(QStringView normField) const;
    bool matchFieldUtf8(std::string_view normField) const;

    ExcludeScope        m_scope = ExcludeScope::Path;
    Kind                m_kind  = Kind::Substring;
    QString             m_needle;   // folded, for substring/prefix/suffix
    QRegularExpression  m_regex;    // for Kind::Regex (case-insensitive)
    bool                m_valid = false;
};

using ExclusionSet = QVector<ExcludeMatcher>;

ExclusionSet compileExcludes(const QVector<ExcludeRule> &rules);

} // namespace Search

Q_DECLARE_METATYPE(Search::ExcludeRule)
Q_DECLARE_METATYPE(QVector<Search::ExcludeRule>)
