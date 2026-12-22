#pragma once

// Result exclusion: glob patterns that keep matching records out of displayed
// results. GUI searches still check their query matches for the hidden count;
// excluded records never consume the displayed result cap.
//
// Each rule is a glob (*, ?) plus a scope. Literal runs fold like search
// queries, with wildcard boundaries preserved. Globs are auto-lowered to the
// cheapest matcher at compile time: a bare word or `*word*` becomes a substring
// test, `word*` a prefix, `*word` a suffix, and anything with interior `*`/`?`
// runs an iterative wildcard matcher over the folded tokens.

#include <QMetaType>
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
    enum class Kind { Substring, Prefix, Suffix, Glob };
    enum class TokenKind { Literal, Star, Question };
    struct Token {
        TokenKind kind;
        QString text;
    };

    bool matchField(QStringView normField) const;
    bool matchFieldUtf8(std::string_view normField) const;
    bool matchGlobUnanchored(QStringView segment) const;

    ExcludeScope    m_scope = ExcludeScope::Path;
    Kind            m_kind  = Kind::Substring;
    QString         m_needle;   // folded, for substring/prefix/suffix
    QVector<Token>  m_tokens;   // folded, for Kind::Glob
    bool            m_valid = false;
};

using ExclusionSet = QVector<ExcludeMatcher>;

ExclusionSet compileExcludes(const QVector<ExcludeRule> &rules);

} // namespace Search

Q_DECLARE_METATYPE(Search::ExcludeRule)
Q_DECLARE_METATYPE(QVector<Search::ExcludeRule>)
