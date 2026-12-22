#include "search/Exclusion.h"

#include "search/SearchRecord.h"
#include "search/fold/Fold.h"

#include <QVarLengthArray>

namespace Search {

ExcludeMatcher::ExcludeMatcher(const ExcludeRule &rule)
    : m_scope(rule.scope)
{
    const QString g = rule.glob.trimmed();
    if (g.isEmpty()) {
        return;
    }

    QVector<Token> tokens;
    QString literalRun;
    const auto appendLiteralRun = [&] {
        if (!literalRun.isEmpty()) {
            const QString folded = Fold::foldText(literalRun);
            if (!folded.isEmpty()) {
                tokens.push_back({TokenKind::Literal, folded});
            }
            literalRun.clear();
        }
    };

    for (const QChar c : g) {
        if (c == QLatin1Char('*') || c == QLatin1Char('?')) {
            appendLiteralRun();
            tokens.push_back({c == QLatin1Char('*') ? TokenKind::Star : TokenKind::Question, {}});
        } else {
            literalRun += c;
        }
    }
    appendLiteralRun();

    bool hasQuestion = false;
    bool hasInterior = false;
    for (qsizetype i = 0; i < tokens.size(); ++i) {
        const TokenKind kind = tokens.at(i).kind;
        hasQuestion |= kind == TokenKind::Question;
        hasInterior |= kind != TokenKind::Literal && i > 0 && i + 1 < tokens.size();
    }
    hasInterior |= hasQuestion;

    if (hasInterior) {
        m_kind = Kind::Glob;
        m_tokens = std::move(tokens);
        m_valid = !m_tokens.isEmpty();
        return;
    }

    const bool lead = !tokens.isEmpty() && tokens.first().kind == TokenKind::Star;
    const bool trail = !tokens.isEmpty() && tokens.last().kind == TokenKind::Star;
    const qsizetype first = lead ? 1 : 0;
    const qsizetype last = tokens.size() - (trail ? 1 : 0);
    QString core;
    for (qsizetype i = first; i < last; ++i) {
        core += tokens.at(i).text;
    }

    if (core.isEmpty()) {
        return;  // pattern was just "*": matches everything; treat as invalid/no-op
    }

    if (lead && trail) {
        m_kind = Kind::Substring;
    } else if (trail) {
        m_kind = Kind::Prefix;
    } else if (lead) {
        m_kind = Kind::Suffix;
    } else {
        // Bare word (no wildcards): treat as substring ("exclude anything containing this").
        m_kind = Kind::Substring;
    }
    m_needle = core;
    m_valid = true;
}

bool ExcludeMatcher::matchGlobUnanchored(QStringView segment) const
{
    const qsizetype n = segment.size();
    const qsizetype m = m_tokens.size();
    if (m == 0) {
        return true;
    }

    const auto advanceOneCodePoint = [&](qsizetype pos) -> qsizetype {
        if (pos >= n) {
            return n;
        }
        if (segment.at(pos).isHighSurrogate() && pos + 1 < n && segment.at(pos + 1).isLowSurrogate()) {
            return pos + 2;
        }
        return pos + 1;
    };

    const auto matchLiteralAt = [&](qsizetype pos, QStringView lit) -> bool {
        if (pos + lit.size() > n) {
            return false;
        }
        for (qsizetype k = 0; k < lit.size(); ++k) {
            if (segment.at(pos + k).toLower() != lit.at(k)) {
                return false;
            }
        }
        return true;
    };

    // Unanchored match is equivalent to matching `* <tokens> *`: start with an
    // implicit star before token 0 and succeed as soon as all tokens match.
    qsizetype ti = 0;
    qsizetype si = 0;
    qsizetype starTi = 0;
    qsizetype starSi = 0;

    while (ti < m) {
        const Token &tok = m_tokens.at(ti);
        if (tok.kind == TokenKind::Star) {
            ++ti;
            starTi = ti;
            starSi = si;
            continue;
        }
        if (tok.kind == TokenKind::Question) {
            if (si < n && segment.at(si) != QLatin1Char('\n')) {
                si = advanceOneCodePoint(si);
                ++ti;
                continue;
            }
        } else {
            if (matchLiteralAt(si, tok.text)) {
                si += tok.text.size();
                ++ti;
                continue;
            }
        }

        if (starSi >= n) {
            return false;
        }
        if (segment.at(starSi) == QLatin1Char('\n') && starTi > 0) {
            // An explicit interior `*` does not cross a newline, matching wildcard regex `.`.
            return false;
        }
        starSi = advanceOneCodePoint(starSi);
        si = starSi;
        ti = starTi;
    }
    return true;
}

bool ExcludeMatcher::matchField(QStringView normField) const
{
    if (normField.isEmpty()) return false;
    switch (m_kind) {
    case Kind::Substring: return normField.contains(m_needle);
    case Kind::Prefix:
    case Kind::Suffix:
    case Kind::Glob:
        // A norm holds one segment per folded form; a glob matches a form, never
        // a span across two of them.
        for (const QStringView segment : normField.tokenize(Fold::kSegmentSeparator)) {
            const bool hit = m_kind == Kind::Prefix ? segment.startsWith(m_needle)
                           : m_kind == Kind::Suffix ? segment.endsWith(m_needle)
                                                    : matchGlobUnanchored(segment);
            if (hit) return true;
        }
        return false;
    }
    return false;
}

bool ExcludeMatcher::matchFieldUtf8(std::string_view normField) const
{
    if (normField.empty()) return false;
    QVarLengthArray<char16_t, 256> asciiBuf;
    asciiBuf.resize(static_cast<qsizetype>(normField.size()));
    bool ascii = true;
    for (std::size_t i = 0; i < normField.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(normField[i]);
        if (c >= 0x80) {
            ascii = false;
            break;
        }
        asciiBuf[static_cast<qsizetype>(i)] = c;
    }
    if (ascii) {
        return matchField(QStringView(asciiBuf.constData(), asciiBuf.size()));
    }
    const QString wide = QString::fromUtf8(normField.data(), static_cast<qsizetype>(normField.size()));
    return matchField(QStringView(wide));
}

bool ExcludeMatcher::matches(const SearchRecord &rec) const
{
    if (!m_valid) return false;
    if (matchField(QStringView(rec.normPath))) return true;
    if (m_scope == ExcludeScope::AnyField) {
        return matchField(QStringView(rec.normTitle))
            || matchField(QStringView(rec.normArtist))
            || matchField(QStringView(rec.normAlbumArtist))
            || matchField(QStringView(rec.normAlbum));
    }
    return false;
}

bool ExcludeMatcher::matchesUtf8(std::string_view normPath,
                                 std::string_view normTitle,
                                 std::string_view normArtist,
                                 std::string_view normAlbumArtist,
                                 std::string_view normAlbum) const
{
    if (!m_valid) return false;
    if (matchFieldUtf8(normPath)) return true;
    if (m_scope == ExcludeScope::AnyField) {
        return matchFieldUtf8(normTitle)
            || matchFieldUtf8(normArtist)
            || matchFieldUtf8(normAlbumArtist)
            || matchFieldUtf8(normAlbum);
    }
    return false;
}

ExclusionSet compileExcludes(const QVector<ExcludeRule> &rules)
{
    ExclusionSet set;
    set.reserve(rules.size());
    for (const ExcludeRule &rule : rules) {
        ExcludeMatcher m(rule);
        if (m.isValid()) set.push_back(std::move(m));
    }
    return set;
}

} // namespace Search
