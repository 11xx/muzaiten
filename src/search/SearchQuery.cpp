#include "search/SearchQuery.h"

#include "native/Utf8.h"
#include "search/fold/Fold.h"

#include <charconv>
#include <limits>
#include <optional>

namespace Search {

namespace {

bool parseInt64Strict(std::string_view s, std::int64_t &out) noexcept
{
    const std::string_view trimmed = muzaiten::native::trim(s);
    if (trimmed.empty()) return false;
    std::int64_t value = 0;
    const auto [ptr, ec] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), value);
    if (ec != std::errc{} || ptr != trimmed.data() + trimmed.size()) return false;
    out = value;
    return true;
}

// Reads whole or fractional kilohertz ("44.1") as hertz. Hertz are whole, so
// at most three decimals are meaningful.
bool parseKilohertz(std::string_view s, std::int64_t &hz) noexcept
{
    constexpr std::int64_t kMaxKhz = std::numeric_limits<std::int64_t>::max() / 1000 - 1;
    const std::string_view trimmed = muzaiten::native::trim(s);
    const std::size_t point = trimmed.find('.');
    std::int64_t khz = 0;
    if (!parseInt64Strict(trimmed.substr(0, point), khz) || khz < 0 || khz > kMaxKhz) return false;
    std::int64_t fraction = 0;
    if (point != std::string_view::npos) {
        const std::string_view digits = trimmed.substr(point + 1);
        if (digits.empty() || digits.size() > 3) return false;
        for (std::size_t i = 0; i < 3; ++i) {
            const char c = i < digits.size() ? digits[i] : '0';
            if (c < '0' || c > '9') return false;
            fraction = fraction * 10 + (c - '0');
        }
    }
    hz = khz * 1000 + fraction;
    return true;
}

template <typename Parse>
bool parseNumericToken(std::string_view valueStr, CompareOp &op, std::int64_t &value, Parse parse)
{
    std::string_view rest = valueStr;
    op = CompareOp::Ge;

    if (rest.starts_with(">=")) {
        op = CompareOp::Ge;
        rest.remove_prefix(2);
    } else if (rest.starts_with("<=")) {
        op = CompareOp::Le;
        rest.remove_prefix(2);
    } else if (rest.starts_with(">")) {
        op = CompareOp::Gt;
        rest.remove_prefix(1);
    } else if (rest.starts_with("<")) {
        op = CompareOp::Lt;
        rest.remove_prefix(1);
    } else if (rest.starts_with("=")) {
        op = CompareOp::Eq;
        rest.remove_prefix(1);
    }

    return parse(rest, value);
}

bool parseNumericToken(std::string_view valueStr, CompareOp &op, std::int64_t &value)
{
    return parseNumericToken(valueStr, op, value, parseInt64Strict);
}

std::int64_t parseDurationMs(std::string_view s)
{
    constexpr std::int64_t kMaxSeconds = std::numeric_limits<std::int64_t>::max() / 1000;
    const auto parts = muzaiten::native::split(s, ':', true);
    if (parts.size() == 2) {
        std::int64_t m = 0, sec = 0;
        if (!parseInt64Strict(parts[0], m) || !parseInt64Strict(parts[1], sec) || m < 0 || sec < 0) return -1;
        if (m > kMaxSeconds / 60) return -1;
        const std::int64_t mSecs = m * 60;
        if (sec > kMaxSeconds - mSecs) return -1;
        return (mSecs + sec) * 1000;
    } else if (parts.size() == 3) {
        std::int64_t h = 0, m = 0, sec = 0;
        if (!parseInt64Strict(parts[0], h) || !parseInt64Strict(parts[1], m) || !parseInt64Strict(parts[2], sec)
            || h < 0 || m < 0 || sec < 0) return -1;
        if (h > kMaxSeconds / 3600) return -1;
        const std::int64_t hSecs = h * 3600;
        if (m > (kMaxSeconds - hSecs) / 60) return -1;
        const std::int64_t hmSecs = hSecs + m * 60;
        if (sec > kMaxSeconds - hmSecs) return -1;
        return (hmSecs + sec) * 1000;
    }
    std::int64_t secs = 0;
    if (!parseInt64Strict(s, secs) || secs < 0 || secs > kMaxSeconds) return -1;
    return secs * 1000;
}

std::vector<std::string> tokenizeQuery(std::string_view s)
{
    std::vector<std::string> tokens;
    std::string cur;
    bool have = false;
    const std::size_t n = s.size();
    std::size_t i = 0;
    while (i < n) {
        char32_t cp = 0;
        const std::size_t step = muzaiten::native::decodeUtf8(s, i, cp);
        if (muzaiten::native::isUnicodeSpace(cp)) {
            if (have) {
                tokens.push_back(std::move(cur));
                cur.clear();
                have = false;
            }
            i += step;
            continue;
        }
        if (cp == U'\\' && i + 1 < n && s[i + 1] == ' ') {
            cur.push_back(' ');
            i += 2;
            have = true;
            continue;
        }
        if (cp == U'"') {
            cur.push_back('"');
            ++i;
            have = true;
            while (i < n) {
                const char q = s[i];
                if (q == '\\' && i + 1 < n) {
                    cur.push_back(q);
                    cur.push_back(s[i + 1]);
                    i += 2;
                    continue;
                }
                cur.push_back(q);
                ++i;
                if (q == '"') break;
            }
            continue;
        }
        cur.append(s.data() + i, step);
        i += step;
        have = true;
    }
    if (have) tokens.push_back(std::move(cur));
    return tokens;
}

std::string decodeQuoted(std::string_view value)
{
    std::string out;
    out.reserve(value.size());
    const std::size_t n = value.size();
    std::size_t i = 1;  // skip leading '"'
    while (i < n) {
        const char c = value[i];
        if (c == '\\' && i + 1 < n) {
            out.push_back(value[i + 1]);
            i += 2;
            continue;
        }
        if (c == '"') break;
        out.push_back(c);
        ++i;
    }
    return muzaiten::native::simplified(out);
}

std::string foldFieldValue(std::string_view value)
{
    return value.starts_with('"') ? Fold::foldText(decodeQuoted(value))
                                  : Fold::foldText(value);
}

std::optional<std::string_view> boundaryInner(std::string_view s)
{
    const std::size_t start = s.starts_with('^') ? 1 : 0;
    const std::size_t end = s.size() > start && s.ends_with('$') ? s.size() - 1 : s.size();
    if (end - start < 3 || s[start] != '\'' || s[end - 1] != '\'') {
        return std::nullopt;
    }
    return s.substr(start + 1, end - start - 2);
}

Term parseSingleToken(std::string_view raw)
{
    Term term;
    term.rawText.assign(raw);
    std::string_view s = raw;

    if (s.starts_with('!')) {
        term.negate = true;
        s.remove_prefix(1);
    }
    if (const auto inner = boundaryInner(s); inner.has_value()) {
        term.wordBoundary = true;
        term.prefixAnchor = s.starts_with('^');
        term.suffixAnchor = s.ends_with('$');
        s = *inner;
    } else {
        if (s.starts_with('\'')) {
            term.forceExact = true;
            s.remove_prefix(1);
        }
        if (s.starts_with('^')) {
            term.prefixAnchor = true;
            s.remove_prefix(1);
        }
        if (s.ends_with('$')) {
            term.suffixAnchor = true;
            s.remove_suffix(1);
        }
    }

    const std::size_t colonPos = s.find(':');
    if (colonPos != std::string_view::npos && colonPos > 0) {
        const std::string field = muzaiten::native::toLowerAscii(s.substr(0, colonPos));
        const std::string_view value = s.substr(colonPos + 1);

        if (field == "artist") {
            term.kind = TermKind::ArtistText;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "albumartist" || field == "aa") {
            term.kind = TermKind::AlbumArtistText;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "album" || field == "al") {
            term.kind = TermKind::AlbumText;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "title" || field == "t") {
            term.kind = TermKind::TitleText;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "path" || field == "p") {
            term.kind = TermKind::PathText;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "file" || field == "f") {
            term.kind = TermKind::FilenameText;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "ext" || field == "extension") {
            term.kind = TermKind::Extension;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "codec") {
            term.kind = TermKind::CodecText;
            term.text = foldFieldValue(value);
            return term;
        }
        if (field == "year" || field == "y") {
            term.kind = TermKind::Year;
            if (!parseNumericToken(value, term.op, term.numericValue)) {
                term.kind = TermKind::FreeText;
                term.text = foldFieldValue(value);
            }
            return term;
        }
        if (field == "rating" || field == "r") {
            term.kind = TermKind::Rating;
            if (!parseNumericToken(value, term.op, term.numericValue)) {
                return {};
            }
            return term;
        }
        if (field == "dur" || field == "duration") {
            term.kind = TermKind::DurationMs;
            term.op = CompareOp::Ge;
            std::string_view durStr = value;
            if (durStr.starts_with(">=")) { term.op = CompareOp::Ge; durStr.remove_prefix(2); }
            else if (durStr.starts_with("<=")) { term.op = CompareOp::Le; durStr.remove_prefix(2); }
            else if (durStr.starts_with(">")) { term.op = CompareOp::Gt; durStr.remove_prefix(1); }
            else if (durStr.starts_with("<")) { term.op = CompareOp::Lt; durStr.remove_prefix(1); }
            else if (durStr.starts_with("=")) { term.op = CompareOp::Eq; durStr.remove_prefix(1); }
            const std::int64_t ms = parseDurationMs(durStr);
            if (ms < 0) return {};
            term.numericValue = ms;
            return term;
        }
        if (field == "khz" || field == "sr") {
            term.kind = TermKind::SampleRateHz;
            CompareOp op;
            std::int64_t val = 0;
            if (parseNumericToken(value, op, val, parseKilohertz)) {
                term.op = op;
                term.numericValue = val;
            } else return {};
            return term;
        }
        if (field == "hz") {
            term.kind = TermKind::SampleRateHz;
            CompareOp op;
            std::int64_t val = 0;
            if (parseNumericToken(value, op, val)) {
                term.op = op;
                term.numericValue = val;
            } else return {};
            return term;
        }
        if (field == "kbps" || field == "bitrate" || field == "br") {
            term.kind = TermKind::BitrateKbps;
            CompareOp op;
            std::int64_t val = 0;
            if (parseNumericToken(value, op, val)) { term.op = op; term.numericValue = val; }
            else return {};
            return term;
        }
        if (field == "ch" || field == "channels") {
            term.kind = TermKind::Channels;
            CompareOp op;
            std::int64_t val = 0;
            if (parseNumericToken(value, op, val)) { term.op = op; term.numericValue = val; }
            else return {};
            return term;
        }
    }

    term.kind = TermKind::FreeText;
    term.text = foldFieldValue(s);
    return term;
}

} // namespace

SearchQuery SearchQuery::parse(std::string_view queryString)
{
    SearchQuery q;
    if (muzaiten::native::trimUnicode(queryString).empty()) return q;

    bool joinNext = false;
    bool afterBar = false;
    const auto tokens = tokenizeQuery(queryString);
    for (const std::string &token : tokens) {
        if (token == "|" && !q.terms.empty() && !afterBar) {
            joinNext = true;
            afterBar = true;
            continue;
        }
        afterBar = false;
        Term t = parseSingleToken(token);
        if (!t.text.empty() || t.kind >= TermKind::Year) {
            t.orWithPrevious = joinNext;
            joinNext = false;
            q.terms.push_back(std::move(t));
        }
    }
    return q;
}

bool narrows(const SearchQuery &before, const SearchQuery &after)
{
    if (before.isEmpty() || after.terms.size() < before.terms.size()
        || after.terms.size() > before.terms.size() + 1) return false;
    int changed = 0;
    for (std::size_t i = 0; i < before.terms.size(); ++i) {
        const Term &oldTerm = before.terms[i];
        const Term &newTerm = after.terms[i];
        const bool same = oldTerm.kind == newTerm.kind && oldTerm.op == newTerm.op
            && oldTerm.text == newTerm.text && oldTerm.negate == newTerm.negate
            && oldTerm.prefixAnchor == newTerm.prefixAnchor
            && oldTerm.suffixAnchor == newTerm.suffixAnchor
            && oldTerm.forceExact == newTerm.forceExact
            && oldTerm.wordBoundary == newTerm.wordBoundary
            && oldTerm.orWithPrevious == newTerm.orWithPrevious
            && oldTerm.numericValue == newTerm.numericValue;
        if (same) continue;
        if (++changed > 1 || oldTerm.negate || newTerm.negate || oldTerm.suffixAnchor
            || newTerm.suffixAnchor || oldTerm.wordBoundary || newTerm.wordBoundary
            || oldTerm.orWithPrevious != newTerm.orWithPrevious || oldTerm.kind != newTerm.kind
            || oldTerm.op != newTerm.op || oldTerm.prefixAnchor != newTerm.prefixAnchor
            || oldTerm.forceExact != newTerm.forceExact
            || oldTerm.numericValue != newTerm.numericValue
            || oldTerm.kind > TermKind::CodecText
            || !newTerm.text.starts_with(oldTerm.text)
            || (newTerm.text.find('/') != std::string::npos && oldTerm.text.find('/') == std::string::npos)) {
            return false;
        }
    }
    return after.terms.size() == before.terms.size() || !after.terms.back().orWithPrevious;
}

std::string quoteFieldValue(std::string_view raw)
{
    std::string out;
    out.reserve(raw.size() + 2);
    out.push_back('"');
    for (const char c : raw) {
        if (c == '\\' || c == '"') out.push_back('\\');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

} // namespace Search
