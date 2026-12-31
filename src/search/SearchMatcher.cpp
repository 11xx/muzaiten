#include "search/SearchMatcher.h"

#include "native/Utf8.h"
#include "search/FuzzyMatch.h"
#include "search/NameMatch.h"
#include "search/SearchRecord.h"

#include <algorithm>
#include <charconv>
#include <climits>
#include <span>

namespace Search {

namespace {

bool compareNumeric(std::int64_t trackValue, CompareOp op, std::int64_t queryValue)
{
    switch (op) {
    case CompareOp::Eq: return trackValue == queryValue;
    case CompareOp::Ne: return trackValue != queryValue;
    case CompareOp::Lt: return trackValue < queryValue;
    case CompareOp::Le: return trackValue <= queryValue;
    case CompareOp::Gt: return trackValue > queryValue;
    case CompareOp::Ge: return trackValue >= queryValue;
    }
    return false;
}

int yearFromDate(std::string_view date)
{
    if (date.size() >= 4) {
        int y = 0;
        const auto [ptr, ec] = std::from_chars(date.data(), date.data() + 4, y);
        if (ec == std::errc{} && ptr == date.data() + 4) {
            return y;
        }
    }
    return 0;
}

bool isBoundaryByte(std::string_view norm, std::size_t idx) noexcept
{
    const unsigned char c = static_cast<unsigned char>(norm[idx]);
    if (c < 0x80u) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'
            || c == '/' || c == '-' || c == '_' || c == '.' || c == '('
            || c == '[' || c == ',' || c == static_cast<unsigned char>(Fold::kSegmentSeparator);
    }
    // Walk back to start of UTF-8 sequence ending at idx.
    std::size_t pos = idx;
    while (pos > 0 && (static_cast<unsigned char>(norm[pos]) & 0xC0u) == 0x80u) {
        --pos;
    }
    char32_t cp = 0;
    (void)muzaiten::native::decodeUtf8(norm, pos, cp);
    return muzaiten::native::isUnicodeSpace(cp);
}

int wordFieldScore(std::string_view norm, std::string_view needle, int weight)
{
    int best = INT_MIN;
    for (std::ptrdiff_t idx = indexOfWord(norm, needle); idx >= 0;
         idx = indexOfWord(norm, needle, static_cast<std::size_t>(idx) + 1)) {
        const std::size_t uidx = static_cast<std::size_t>(idx);
        int s = weight + (idx == 0 ? 25 : 18) + static_cast<int>(std::max<std::ptrdiff_t>(0, 20 - idx));
        if (uidx > 0 && norm[uidx - 1] == '_') s -= 2;
        if (uidx + needle.size() < norm.size() && norm[uidx + needle.size()] == '_') s -= 1;
        best = std::max(best, s);
    }
    return best;
}

[[gnu::always_inline]] inline bool holdsExact(std::string_view hay, const Term &term)
{
    return term.wordBoundary ? indexOfWord(hay, term.text) >= 0 : hay.find(term.text) != std::string_view::npos;
}

int exactFieldScore(std::string_view norm, const Term &term, int weight)
{
    const std::string &needle = term.text;
    if (norm.empty() || needle.empty()) {
        return INT_MIN;
    }

    if (term.prefixAnchor && term.suffixAnchor) {
        return norm == needle ? weight + 40 : INT_MIN;
    }
    if (term.prefixAnchor) {
        return norm.starts_with(needle)
                && (!term.wordBoundary || atWordBoundaries(norm, 0, needle.size()))
            ? weight + 30 : INT_MIN;
    }
    if (term.suffixAnchor) {
        return norm.ends_with(needle)
                && (!term.wordBoundary || atWordBoundaries(norm, norm.size() - needle.size(), needle.size()))
            ? weight + 12 : INT_MIN;
    }
    if (term.wordBoundary) {
        return wordFieldScore(norm, needle, weight);
    }

    const std::size_t pos = norm.find(needle);
    if (pos == std::string_view::npos) {
        return INT_MIN;
    }

    const int idx = static_cast<int>(pos);
    int s = weight;
    if (idx == 0) {
        s += 25;
    } else if (isBoundaryByte(norm, pos - 1)) {
        s += 18;
    }
    s += std::max(0, 20 - idx);
    return s;
}

bool isPureAscii(std::string_view s) noexcept
{
    for (const unsigned char c : s) {
        if (c >= 0x80u) return false;
    }
    return true;
}

bool isSubsequence(std::string_view hay, std::string_view needle)
{
    if (needle.empty()) return true;
    if (needle.size() > hay.size()) return false;
    if (isPureAscii(needle)) {
        std::size_t j = 0;
        const std::size_t n = needle.size();
        const std::size_t h = hay.size();
        for (std::size_t i = 0; i < h && j < n; ++i) {
            if (hay[i] == needle[j]) ++j;
        }
        return j == n;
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

int fuzzyFieldScore(std::string_view norm, std::string_view needle, int weight)
{
    if (!isSubsequence(norm, needle)) {
        return INT_MIN;
    }
    const MatchResult mr = fuzzyMatchV2(norm, needle, /*caseSensitive=*/true, /*withPositions=*/false);
    return mr.matched() ? weight + mr.score : INT_MIN;
}

int fieldWeight(MatchFieldRole role)
{
    switch (role) {
    case MatchFieldRole::Title:       return 400;
    case MatchFieldRole::Artist:      return 300;
    case MatchFieldRole::AlbumArtist: return 300;
    case MatchFieldRole::Album:       return 200;
    case MatchFieldRole::Path:        return 60;
    case MatchFieldRole::Filename:    return 60;
    case MatchFieldRole::Codec:       return 60;
    case MatchFieldRole::Extension:   return 60;
    case MatchFieldRole::Free:        return 100;
    }
    return 100;
}

void consider(int score, int &best)
{
    if (score > best) {
        best = score;
    }
}

int componentFieldScore(std::string_view segment, std::string_view needle, int weight)
{
    int best = INT_MIN;
    for (std::size_t start = 0; start <= segment.size();) {
        std::size_t end = segment.find('/', start);
        if (end == std::string_view::npos) end = segment.size();
        consider(fuzzyFieldScore(segment.substr(start, end - start), needle, weight), best);
        if (end == segment.size()) break;
        start = end + 1;
    }
    return best;
}

int scoreTextField(std::string_view norm, const Term &term, bool fuzzyMode, int weight,
                   bool byComponent = false, int segmented = -1)
{
    const bool exact = !isFuzzyTerm(term, fuzzyMode);
    const auto scoreSegment = [&](std::string_view segment) {
        if (exact) return exactFieldScore(segment, term, weight);
        return byComponent ? componentFieldScore(segment, term.text, weight)
                           : fuzzyFieldScore(segment, term.text, weight);
    };
    if ((exact && !term.prefixAnchor && !term.suffixAnchor) || segmented == 0
        || (segmented < 0 && norm.find(Fold::kSegmentSeparator) == std::string_view::npos)) {
        return scoreSegment(norm);
    }
    int best = INT_MIN;
    for (std::size_t start = 0; start <= norm.size();) {
        std::size_t end = norm.find(Fold::kSegmentSeparator, start);
        if (end == std::string_view::npos) end = norm.size();
        consider(scoreSegment(norm.substr(start, end - start)), best);
        if (end == norm.size()) break;
        start = end + 1;
    }
    return best;
}

bool documentFieldApplies(const MatchField &field, const Term &term)
{
    switch (term.kind) {
    case TermKind::TitleText:
        return field.role == MatchFieldRole::Title || field.role == MatchFieldRole::Free;
    case TermKind::ArtistText:
        return field.role == MatchFieldRole::Artist || field.role == MatchFieldRole::AlbumArtist || field.role == MatchFieldRole::Free;
    case TermKind::AlbumArtistText:
        return field.role == MatchFieldRole::AlbumArtist || field.role == MatchFieldRole::Free;
    case TermKind::AlbumText:
        return field.role == MatchFieldRole::Album || field.role == MatchFieldRole::Free;
    case TermKind::PathText:
        return field.role == MatchFieldRole::Path || field.role == MatchFieldRole::Free;
    case TermKind::FilenameText:
        return field.role == MatchFieldRole::Filename || field.role == MatchFieldRole::Free;
    case TermKind::CodecText:
        return field.role == MatchFieldRole::Codec || field.role == MatchFieldRole::Free;
    case TermKind::Extension:
        return field.role == MatchFieldRole::Extension;
    case TermKind::FreeText:
        return true;
    default:
        return false;
    }
}

int textTermScore(const MatchDocument &doc, const Term &term, bool fuzzyMode)
{
    int best = INT_MIN;
    for (const MatchField &field : doc.fields) {
        if (!documentFieldApplies(field, term)) {
            continue;
        }
        const int weight = field.weight > 0 ? field.weight : fieldWeight(field.role);
        if (term.kind == TermKind::Extension) {
            if (!field.normText.empty() && field.normText == term.text) {
                consider(weight + 20, best);
            }
            continue;
        }
        consider(scoreTextField(field.normText, term, fuzzyMode, weight,
                                field.role == MatchFieldRole::Path && pathByComponent(term, fuzzyMode)),
                 best);
    }
    return best;
}

bool numericTermMatches(const MatchDocument &doc, const Term &term, int *score)
{
    for (const MatchNumeric &numeric : doc.numeric) {
        if (numeric.kind == term.kind && compareNumeric(numeric.value, term.op, term.numericValue)) {
            *score = 60;
            return true;
        }
    }
    return false;
}

bool termMatches(const MatchDocument &doc, const Term &term, bool fuzzyMode, int *score)
{
    *score = 0;
    switch (term.kind) {
    case TermKind::Year:
    case TermKind::Rating:
    case TermKind::DurationMs:
    case TermKind::SampleRateHz:
    case TermKind::BitrateKbps:
    case TermKind::Channels:
        return numericTermMatches(doc, term, score);
    default: {
        const int s = textTermScore(doc, term, fuzzyMode);
        if (s == INT_MIN) {
            return false;
        }
        *score = s;
        return true;
    }
    }
}

int textTermScore(const SearchRecord &rec, const Term &term, bool fuzzyMode)
{
    auto fieldScore = [&](const std::string &norm, MatchFieldRole role) {
        return scoreTextField(norm, term, fuzzyMode, fieldWeight(role),
                              role == MatchFieldRole::Path && pathByComponent(term, fuzzyMode));
    };

    int best = INT_MIN;
    switch (term.kind) {
    case TermKind::TitleText:
        consider(fieldScore(rec.normTitle, MatchFieldRole::Title), best);
        break;
    case TermKind::ArtistText:
        consider(fieldScore(rec.normArtist, MatchFieldRole::Artist), best);
        consider(fieldScore(rec.normAlbumArtist, MatchFieldRole::AlbumArtist), best);
        break;
    case TermKind::AlbumArtistText:
        consider(fieldScore(rec.normAlbumArtist, MatchFieldRole::AlbumArtist), best);
        break;
    case TermKind::AlbumText:
        consider(fieldScore(rec.normAlbum, MatchFieldRole::Album), best);
        break;
    case TermKind::PathText:
        consider(fieldScore(rec.normPath, MatchFieldRole::Path), best);
        break;
    case TermKind::FilenameText:
        consider(fieldScore(rec.normFilename, MatchFieldRole::Filename), best);
        break;
    case TermKind::FreeText:
    default:
        consider(fieldScore(rec.normTitle, MatchFieldRole::Title), best);
        consider(fieldScore(rec.normArtist, MatchFieldRole::Artist), best);
        consider(fieldScore(rec.normAlbumArtist, MatchFieldRole::AlbumArtist), best);
        consider(fieldScore(rec.normAlbum, MatchFieldRole::Album), best);
        consider(fieldScore(rec.normPath, MatchFieldRole::Path), best);
        break;
    }
    return best;
}

bool termMatches(const SearchRecord &rec, const Term &term, bool fuzzyMode, int *score)
{
    *score = 0;
    switch (term.kind) {
    case TermKind::Year: {
        const int y = yearFromDate(rec.date);
        const bool m = y > 0 && compareNumeric(y, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::Rating: {
        const bool m = rec.rating0To100 >= 0 && compareNumeric(rec.rating0To100, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::DurationMs: {
        const bool m = rec.durationMs > 0 && compareNumeric(rec.durationMs, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::SampleRateHz: {
        const bool m = rec.sampleRateHz > 0 && compareNumeric(rec.sampleRateHz, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::BitrateKbps: {
        const bool m = rec.bitrateKbps > 0 && compareNumeric(rec.bitrateKbps, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::Channels: {
        const bool m = rec.channels > 0 && compareNumeric(rec.channels, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::Extension: {
        const std::string_view name = rec.filename.empty() ? std::string_view(rec.path) : std::string_view(rec.filename);
        const std::size_t dot = name.rfind('.');
        const std::string extension = dot != std::string_view::npos
            ? muzaiten::native::toLowerAscii(name.substr(dot + 1))
            : std::string();
        const bool m = !extension.empty() && extension == term.text;
        if (m) *score = 80;
        return m;
    }
    case TermKind::CodecText: {
        const bool m = !rec.codec.empty() && holdsExact(rec.codec, term);
        if (m) *score = 60;
        return m;
    }
    default: {
        const int s = textTermScore(rec, term, fuzzyMode);
        if (s == INT_MIN) return false;
        *score = s;
        return true;
    }
    }
}

bool endsGroup(const SearchQuery &query, std::size_t t)
{
    return t + 1 == query.terms.size() || !query.terms[t + 1].orWithPrevious;
}

int matchTerms(auto termMatcher, const SearchQuery &query)
{
    if (query.isEmpty()) {
        return INT_MIN;
    }

    std::int64_t total = 0;
    int group = INT_MIN;
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        int s = 0;
        bool m = termMatcher(term, &s);
        if (term.negate) {
            m = !m;
            s = 0;
        }
        if (m) group = std::max(group, s);
        if (!endsGroup(query, t)) continue;
        if (group == INT_MIN) {
            return INT_MIN;
        }
        total = std::min<std::int64_t>(INT_MAX - 1, total + group);
        group = INT_MIN;
    }
    return static_cast<int>(total);
}

int withNameScore(std::int64_t total, const SearchRecord &rec, const SearchQuery &query)
{
    return static_cast<int>(std::min<std::int64_t>(INT_MAX - 1,
        total + nameScore(query, rec.normTitle, rec.normArtist, rec.normAlbumArtist, rec.normAlbum)));
}

int withNameScore(std::int64_t total, const MappedRecordView &rec, const SearchQuery &query)
{
    return static_cast<int>(std::min<std::int64_t>(INT_MAX - 1,
        total + nameScore(query, rec.norms[NormTitle], rec.norms[NormArtist], rec.norms[NormAlbumArtist],
                          rec.norms[NormAlbum])));
}

struct NormField {
    const std::string SearchRecord::*norm;
    NormSlot slot;
    MatchFieldRole role;
};

constexpr NormField kFreeFields[] = {
    {&SearchRecord::normTitle, NormTitle, MatchFieldRole::Title},
    {&SearchRecord::normArtist, NormArtist, MatchFieldRole::Artist},
    {&SearchRecord::normAlbumArtist, NormAlbumArtist, MatchFieldRole::AlbumArtist},
    {&SearchRecord::normAlbum, NormAlbum, MatchFieldRole::Album},
    {&SearchRecord::normPath, NormPath, MatchFieldRole::Path},
};
constexpr NormField kArtistFields[] = {
    {&SearchRecord::normArtist, NormArtist, MatchFieldRole::Artist},
    {&SearchRecord::normAlbumArtist, NormAlbumArtist, MatchFieldRole::AlbumArtist},
};
constexpr NormField kAlbumArtistFields[] = {
    {&SearchRecord::normAlbumArtist, NormAlbumArtist, MatchFieldRole::AlbumArtist}};
constexpr NormField kAlbumFields[] = {{&SearchRecord::normAlbum, NormAlbum, MatchFieldRole::Album}};
constexpr NormField kTitleFields[] = {{&SearchRecord::normTitle, NormTitle, MatchFieldRole::Title}};
constexpr NormField kPathFields[] = {{&SearchRecord::normPath, NormPath, MatchFieldRole::Path}};
constexpr NormField kFilenameFields[] = {
    {&SearchRecord::normFilename, NormFilename, MatchFieldRole::Filename}};

std::span<const NormField> textFields(TermKind kind)
{
    switch (kind) {
    case TermKind::FreeText:        return kFreeFields;
    case TermKind::ArtistText:      return kArtistFields;
    case TermKind::AlbumArtistText: return kAlbumArtistFields;
    case TermKind::AlbumText:       return kAlbumFields;
    case TermKind::TitleText:       return kTitleFields;
    case TermKind::PathText:        return kPathFields;
    case TermKind::FilenameText:    return kFilenameFields;
    default:                        return {};
    }
}

bool isTextKind(TermKind kind)
{
    return kind <= TermKind::FilenameText;
}

int maxTextScore(const Term &term, bool fuzzyMode)
{
    if (!isFuzzyTerm(term, fuzzyMode)) {
        if (term.prefixAnchor && term.suffixAnchor) return 40;
        if (term.prefixAnchor) return 30;
        if (term.suffixAnchor) return 12;
        return 45;
    }
    const std::size_t m = muzaiten::native::countUtf8CodePoints(term.text);
    if (m > static_cast<std::size_t>((INT_MAX - 11) / 26)) return INT_MAX - 1;
    return static_cast<int>(26 * m + 10);
}

constexpr std::uint64_t kSegmentedBit = std::uint64_t{1} << 63;

int segmentedFlag(std::uint64_t fieldMask)
{
    return (fieldMask & kSegmentedBit) ? 1 : 0;
}

bool fitsMask(std::uint64_t fieldMask, std::uint64_t termMask)
{
    return (fieldMask & termMask) == termMask;
}

bool segmentSubsequence(std::string_view norm, std::string_view needle, bool segmented = true)
{
    if (needle.empty()) return true;
    if (!segmented) return isSubsequence(norm, needle);
    if (isPureAscii(needle)) {
        const std::size_t m = needle.size();
        std::size_t pos = 0;
        std::size_t segmentEnd = norm.find(Fold::kSegmentSeparator);
        if (segmentEnd == std::string_view::npos) segmentEnd = norm.size();
        std::size_t j = 0;
        while (true) {
            const std::size_t hit = norm.find(needle[j], pos);
            if (hit == std::string_view::npos) return false;
            if (hit >= segmentEnd) {
                pos = segmentEnd + 1;
                segmentEnd = norm.find(Fold::kSegmentSeparator, pos);
                if (segmentEnd == std::string_view::npos) segmentEnd = norm.size();
                j = 0;
                continue;
            }
            if (++j == m) return true;
            pos = hit + 1;
        }
    }
    for (std::size_t start = 0; start <= norm.size();) {
        std::size_t end = norm.find(Fold::kSegmentSeparator, start);
        if (end == std::string_view::npos) end = norm.size();
        if (isSubsequence(norm.substr(start, end - start), needle)) return true;
        if (end == norm.size()) break;
        start = end + 1;
    }
    return false;
}

bool maskDecides(const Term &term)
{
    if (term.text.size() != 1 || term.wordBoundary) return false;
    const char c = term.text[0];
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9');
}

bool componentSubsequence(std::string_view norm, std::string_view needle)
{
    for (std::size_t start = 0; start <= norm.size();) {
        std::size_t end = start;
        while (end < norm.size() && norm[end] != '/' && norm[end] != Fold::kSegmentSeparator) ++end;
        if (isSubsequence(norm.substr(start, end - start), needle)) return true;
        if (end == norm.size()) break;
        start = end + 1;
    }
    return false;
}

[[gnu::always_inline]] inline bool maskedFieldHolds(std::string_view norm, std::uint64_t mask, const Term &term,
                                                    std::uint64_t termMask, bool fuzzyMode, bool byComponent)
{
    if (!fitsMask(mask, termMask)) return false;
    if (!isFuzzyTerm(term, fuzzyMode)) return holdsExact(norm, term);
    return byComponent ? componentSubsequence(norm, term.text)
                       : segmentSubsequence(norm, term.text, segmentedFlag(mask));
}

int textTermScoreMasked(const SearchRecord &rec, const NormMasks &masks, const Term &term,
                        std::uint64_t termMask, bool fuzzyMode,
                        const PathTermLookup *componentPath = nullptr, std::size_t termIndex = 0)
{
    const int headroom = maxTextScore(term, fuzzyMode);
    int best = INT_MIN;
    for (const NormField &field : textFields(term.kind)) {
        if (!fitsMask(masks[field.slot], termMask)) continue;
        const int weight = fieldWeight(field.role);
        if (best != INT_MIN && std::int64_t{best} >= std::int64_t{weight} + headroom) continue;
        if (field.slot == NormPath && componentPath) {
            const int componentScore = (*componentPath)(termIndex, true);
            if (componentScore != INT_MIN) consider(weight + componentScore, best);
            continue;
        }
        consider(scoreTextField(rec.*field.norm, term, fuzzyMode, weight,
                                field.slot == NormPath && pathByComponent(term, fuzzyMode),
                                segmentedFlag(masks[field.slot])),
                 best);
    }
    return best;
}

bool nonTextTermMatches(const MappedRecordView &rec, const Term &term, int *score)
{
    *score = 0;
    switch (term.kind) {
    case TermKind::Year: {
        const bool m = rec.year > 0 && compareNumeric(rec.year, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::Rating: {
        const bool m = rec.rating0To100 >= 0 && compareNumeric(rec.rating0To100, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::DurationMs: {
        const bool m = rec.durationMs > 0 && compareNumeric(rec.durationMs, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::SampleRateHz: {
        const bool m = rec.sampleRateHz > 0 && compareNumeric(rec.sampleRateHz, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::BitrateKbps: {
        const bool m = rec.bitrateKbps > 0 && compareNumeric(rec.bitrateKbps, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::Channels: {
        const bool m = rec.channels > 0 && compareNumeric(rec.channels, term.op, term.numericValue);
        if (m) *score = 60;
        return m;
    }
    case TermKind::Extension: {
        if (rec.extension.empty()) return false;
        const bool m = rec.extension == term.text;
        if (m) *score = 80;
        return m;
    }
    case TermKind::CodecText: {
        if (rec.codec.empty()) return false;
        const bool m = holdsExact(rec.codec, term);
        if (m) *score = 60;
        return m;
    }
    default:
        return false;
    }
}

int textTermScoreMaskedMapped(const MappedRecordView &rec, const NormMasks &masks, const Term &term,
                              std::uint64_t termMask, bool fuzzyMode,
                              const PathTermLookup *componentPath = nullptr, std::size_t termIndex = 0)
{
    const int headroom = maxTextScore(term, fuzzyMode);
    int best = INT_MIN;
    for (const NormField &field : textFields(term.kind)) {
        if (!fitsMask(masks[field.slot], termMask)) continue;
        const int weight = fieldWeight(field.role);
        if (best != INT_MIN && std::int64_t{best} >= std::int64_t{weight} + headroom) continue;
        if (field.slot == NormPath && componentPath) {
            const int componentScore = (*componentPath)(termIndex, true);
            if (componentScore != INT_MIN) consider(weight + componentScore, best);
            continue;
        }
        consider(scoreTextField(rec.norms[field.slot], term, fuzzyMode, weight,
                                field.slot == NormPath && pathByComponent(term, fuzzyMode),
                                segmentedFlag(masks[field.slot])),
                 best);
    }
    return best;
}

} // namespace

bool atWordBoundaries(std::string_view text, std::size_t start, std::size_t length)
{
    const auto isWord = [](char32_t c) noexcept {
        if (c < 0x80u) return (c >= U'a' && c <= U'z') || (c >= U'A' && c <= U'Z') || (c >= U'0' && c <= U'9');
        return muzaiten::native::isUnicodeLetterOrNumber(c) || muzaiten::native::isUnicodeMark(c);
    };
    const std::size_t end = start + length;
    if (start > 0) {
        std::size_t prevPos = start - 1;
        while (prevPos > 0 && (static_cast<unsigned char>(text[prevPos]) & 0xC0u) == 0x80u) {
            --prevPos;
        }
        char32_t before = 0;
        (void)muzaiten::native::decodeUtf8(text, prevPos, before);
        if (isWord(before)) return false;
    }
    if (end < text.size()) {
        char32_t after = 0;
        (void)muzaiten::native::decodeUtf8(text, end, after);
        if (isWord(after)) return false;
    }
    return true;
}

std::ptrdiff_t indexOfWord(std::string_view text, std::string_view needle, std::size_t from)
{
    if (needle.empty()) return from <= text.size() ? static_cast<std::ptrdiff_t>(from) : -1;
    for (std::size_t idx = text.find(needle, from); idx != std::string_view::npos;
         idx = text.find(needle, idx + 1)) {
        if (atWordBoundaries(text, idx, needle.size())) return static_cast<std::ptrdiff_t>(idx);
    }
    return -1;
}

bool pathByComponent(const Term &term, bool fuzzyMode)
{
    return term.kind == TermKind::FreeText && isFuzzyTerm(term, fuzzyMode)
        && term.text.find('/') == std::string::npos;
}

bool usesPathTree(const Term &term, bool fuzzyMode)
{
    if (term.text.empty() || term.prefixAnchor || term.suffixAnchor
        || term.text.find('/') != std::string::npos) return false;
    return term.kind == TermKind::FreeText
        || (term.kind == TermKind::PathText && !isFuzzyTerm(term, fuzzyMode));
}

std::uint64_t normCharacterMask(std::string_view text)
{
    std::uint64_t mask = 0;
    std::size_t i = 0;
    const std::size_t n = text.size();
    while (i < n) {
        const unsigned char b = static_cast<unsigned char>(text[i]);
        if (b < 0x80u) {
            if (b >= 'a' && b <= 'z') {
                mask |= std::uint64_t{1} << (b - 'a');
            } else if (b >= '0' && b <= '9') {
                mask |= std::uint64_t{1} << (26 + b - '0');
            } else if (b == static_cast<unsigned char>(Fold::kSegmentSeparator)) {
                mask |= kSegmentedBit;
            } else {
                mask |= std::uint64_t{1} << 36;
            }
            ++i;
        } else {
            char32_t cp = 0;
            i += muzaiten::native::decodeUtf8(text, i, cp);
            mask |= std::uint64_t{1} << (37 + (static_cast<std::uint32_t>(cp) * 2654435761u >> 16) % 26);
        }
    }
    return mask;
}

NormMasks recordNormMasks(const SearchRecord &rec)
{
    return {normCharacterMask(rec.normTitle), normCharacterMask(rec.normArtist),
            normCharacterMask(rec.normAlbumArtist), normCharacterMask(rec.normAlbum),
            normCharacterMask(rec.normFilename), normCharacterMask(rec.normPath)};
}

std::vector<std::uint64_t> termCharacterMasks(const SearchQuery &query)
{
    std::vector<std::uint64_t> masks;
    masks.reserve(query.terms.size());
    for (const Term &term : query.terms) {
        masks.push_back(isTextKind(term.kind) ? normCharacterMask(term.text) : 0);
    }
    return masks;
}

int matchSearchRecordBound(const SearchRecord &rec, const NormMasks &masks,
                           const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                           bool fuzzyMode, bool *exact, const PathTermLookup *pathLookup)
{
    *exact = true;
    if (query.isEmpty()) return INT_MIN;
    std::int64_t total = 0;
    int group = INT_MIN;
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        const std::uint64_t termMask = termMasks[t];
        bool matched = false;
        int score = 0;
        const bool fuzzyTerm = isFuzzyTerm(term, fuzzyMode);
        if (!isTextKind(term.kind) || term.text.empty()) {
            matched = termMatches(rec, term, fuzzyMode, &score);
        } else if (fuzzyTerm || (pathLookup && usesPathTree(term, fuzzyMode))
                   || (maskDecides(term) && !term.prefixAnchor && !term.suffixAnchor)) {
            const bool byMask = maskDecides(term);
            for (const NormField &field : textFields(term.kind)) {
                if (!fitsMask(masks[field.slot], termMask)) continue;
                const bool holds = field.slot == NormPath && pathLookup && usesPathTree(term, fuzzyMode)
                    ? (*pathLookup)(t, false) != INT_MIN
                    : byMask || maskedFieldHolds(rec.*field.norm, masks[field.slot], term,
                                                  termMask, fuzzyMode,
                                                  field.slot == NormPath && pathByComponent(term, fuzzyMode));
                if (holds) {
                    matched = true;
                    score = static_cast<int>(std::min<std::int64_t>(INT_MAX - 1,
                        static_cast<std::int64_t>(fieldWeight(field.role)) + maxTextScore(term, fuzzyMode)));
                    break;
                }
            }
            if (matched && !term.negate) *exact = false;
        } else {
            score = textTermScoreMasked(rec, masks, term, termMask, fuzzyMode);
            matched = score != INT_MIN;
        }
        if (term.negate) {
            matched = !matched;
            score = 0;
        }
        if (matched) group = std::max(group, score);
        if (!endsGroup(query, t)) continue;
        if (group == INT_MIN) return INT_MIN;
        total = std::min<std::int64_t>(INT_MAX - 1, total + group);
        group = INT_MIN;
    }
    return withNameScore(total, rec, query);
}

int scoreSearchRecord(const SearchRecord &rec, const NormMasks &masks,
                      const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                      bool fuzzyMode, const PathTermLookup *pathLookup)
{
    if (query.isEmpty()) return INT_MIN;
    std::int64_t total = 0;
    int group = INT_MIN;
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        int score = 0;
        bool matched;
        if (isTextKind(term.kind) && !term.text.empty()) {
            const bool componentPath = pathLookup && pathByComponent(term, fuzzyMode);
            score = textTermScoreMasked(rec, masks, term, termMasks[t], fuzzyMode,
                                        componentPath ? pathLookup : nullptr, t);
            matched = score != INT_MIN;
        } else {
            matched = termMatches(rec, term, fuzzyMode, &score);
        }
        if (term.negate) {
            matched = !matched;
            score = 0;
        }
        if (matched) group = std::max(group, score);
        if (!endsGroup(query, t)) continue;
        if (group == INT_MIN) return INT_MIN;
        total = std::min<std::int64_t>(INT_MAX - 1, total + group);
        group = INT_MIN;
    }
    return withNameScore(total, rec, query);
}

int matchSearchRecordBound(const MappedRecordView &rec, const NormMasks &masks,
                           const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                           bool fuzzyMode, bool *exact, const PathTermLookup *pathLookup)
{
    *exact = true;
    if (query.isEmpty()) return INT_MIN;
    std::int64_t total = 0;
    int group = INT_MIN;
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        const std::uint64_t termMask = termMasks[t];
        bool matched = false;
        int score = 0;
        const bool fuzzyTerm = isFuzzyTerm(term, fuzzyMode);
        if (!isTextKind(term.kind)) {
            matched = nonTextTermMatches(rec, term, &score);
        } else if (term.text.empty()) {
            matched = false;
        } else if (fuzzyTerm || (pathLookup && usesPathTree(term, fuzzyMode))
                   || (maskDecides(term) && !term.prefixAnchor && !term.suffixAnchor)) {
            const bool byMask = maskDecides(term);
            for (const NormField &field : textFields(term.kind)) {
                if (!fitsMask(masks[field.slot], termMask)) continue;
                bool holds = false;
                if (field.slot == NormPath && pathLookup && usesPathTree(term, fuzzyMode)) {
                    holds = (*pathLookup)(t, false) != INT_MIN;
                } else if (byMask) {
                    holds = true;
                } else {
                    holds = maskedFieldHolds(rec.norms[field.slot], masks[field.slot], term,
                                             termMask, fuzzyMode,
                                             field.slot == NormPath && pathByComponent(term, fuzzyMode));
                }
                if (holds) {
                    matched = true;
                    score = static_cast<int>(std::min<std::int64_t>(INT_MAX - 1,
                        static_cast<std::int64_t>(fieldWeight(field.role)) + maxTextScore(term, fuzzyMode)));
                    break;
                }
            }
            if (matched && !term.negate) *exact = false;
        } else {
            score = textTermScoreMaskedMapped(rec, masks, term, termMask, fuzzyMode);
            matched = score != INT_MIN;
        }
        if (term.negate) {
            matched = !matched;
            score = 0;
        }
        if (matched) group = std::max(group, score);
        if (!endsGroup(query, t)) continue;
        if (group == INT_MIN) return INT_MIN;
        total = std::min<std::int64_t>(INT_MAX - 1, total + group);
        group = INT_MIN;
    }
    return withNameScore(total, rec, query);
}

int scoreSearchRecord(const MappedRecordView &rec, const NormMasks &masks,
                      const SearchQuery &query, const std::vector<std::uint64_t> &termMasks,
                      bool fuzzyMode, const PathTermLookup *pathLookup)
{
    if (query.isEmpty()) return INT_MIN;
    std::int64_t total = 0;
    int group = INT_MIN;
    for (std::size_t t = 0; t < query.terms.size(); ++t) {
        const Term &term = query.terms[t];
        int score = 0;
        bool matched;
        if (isTextKind(term.kind) && !term.text.empty()) {
            const bool componentPath = pathLookup && pathByComponent(term, fuzzyMode);
            score = textTermScoreMaskedMapped(rec, masks, term, termMasks[t], fuzzyMode,
                                              componentPath ? pathLookup : nullptr, t);
            matched = score != INT_MIN;
        } else if (!isTextKind(term.kind)) {
            matched = nonTextTermMatches(rec, term, &score);
        } else {
            matched = false;
        }
        if (term.negate) {
            matched = !matched;
            score = 0;
        }
        if (matched) group = std::max(group, score);
        if (!endsGroup(query, t)) continue;
        if (group == INT_MIN) return INT_MIN;
        total = std::min<std::int64_t>(INT_MAX - 1, total + group);
        group = INT_MIN;
    }
    return withNameScore(total, rec, query);
}

int matchDocument(const MatchDocument &doc, const SearchQuery &query, bool fuzzyMode)
{
    return matchTerms([&](const Term &term, int *score) {
        return termMatches(doc, term, fuzzyMode, score);
    }, query);
}

std::vector<PanelMatch> matchDocumentsInDisplayOrder(const std::vector<MatchDocument> &docs,
                                                     const SearchQuery &query,
                                                     bool fuzzyMode)
{
    std::vector<PanelMatch> matches;
    if (query.isEmpty()) {
        return matches;
    }
    matches.reserve(docs.size());
    for (const MatchDocument &doc : docs) {
        const int score = matchDocument(doc, query, fuzzyMode);
        if (score != INT_MIN) {
            matches.push_back({doc.row, score});
        }
    }
    return matches;
}

int matchSearchRecord(const SearchRecord &rec, const SearchQuery &query, bool fuzzyMode)
{
    const int total = matchTerms([&](const Term &term, int *score) {
        return termMatches(rec, term, fuzzyMode, score);
    }, query);
    return total == INT_MIN ? INT_MIN : withNameScore(total, rec, query);
}

} // namespace Search
