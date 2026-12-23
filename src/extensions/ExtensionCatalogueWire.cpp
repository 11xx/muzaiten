#include "extensions/ExtensionCatalogueWire.h"
#include "core/MediaRef.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/ReaderRules.h"
#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <string_view>
#include <type_traits>
#include <unordered_set>

using muzaiten::native::Json;

namespace ExtensionCatalogue::Wire {
namespace {
constexpr std::size_t textBytes = 4096, tokenBytes = 64, keyBytes = 512, cursorBytes = 512;
constexpr std::size_t listLimit = 64, pageLimit = 200, resultBytes = 2 * 1024 * 1024;
constexpr int maxDepth = 12;

bool bounded(std::string_view value, std::size_t bytes)
{
    return value.size() <= bytes && muzaiten::native::isValidUtf8(value)
        && value.find('\0') == std::string_view::npos;
}

bool safeText(std::string_view value, std::size_t bytes)
{
    return bounded(value, bytes) && value.find("://") == std::string_view::npos;
}

constexpr bool isLowerAlpha(char c) noexcept { return c >= 'a' && c <= 'z'; }
constexpr bool isUpperAlpha(char c) noexcept { return c >= 'A' && c <= 'Z'; }
constexpr bool isAsciiAlpha(char c) noexcept { return isLowerAlpha(c) || isUpperAlpha(c); }
constexpr bool isAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }
constexpr bool isLowerAlnum(char c) noexcept { return isLowerAlpha(c) || isAsciiDigit(c); }
constexpr bool isAlnum(char c) noexcept { return isAsciiAlpha(c) || isAsciiDigit(c); }

// \A[a-z0-9]+(?:[.-][a-z0-9]+)*\z
bool matchesServicePattern(std::string_view s) noexcept
{
    if (s.empty() || !isLowerAlnum(s[0])) return false;
    bool prevSep = false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '.' || c == '-') {
            if (prevSep) return false;
            prevSep = true;
        } else if (isLowerAlnum(c)) {
            prevSep = false;
        } else {
            return false;
        }
    }
    return !prevSep;
}

// \A[a-z][a-z0-9-]*\z
bool matchesItemPattern(std::string_view s) noexcept
{
    if (s.empty() || !isLowerAlpha(s[0])) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (!isLowerAlnum(c) && c != '-') return false;
    }
    return true;
}

// \A[a-z][a-z0-9-]*(?:\.[a-z][a-z0-9-]*)+\z
bool matchesFormPattern(std::string_view s) noexcept
{
    std::size_t dotCount = 0;
    std::size_t pos = 0;
    const std::size_t n = s.size();
    while (pos < n) {
        const std::size_t dot = s.find('.', pos);
        const std::string_view seg = dot == std::string_view::npos ? s.substr(pos) : s.substr(pos, dot - pos);
        if (!matchesItemPattern(seg)) return false;
        if (dot == std::string_view::npos) break;
        ++dotCount;
        pos = dot + 1;
        if (pos == n) return false;
    }
    return dotCount >= 1;
}

// \A[a-z0-9][a-z0-9.-]{0,63}\z
bool matchesIdPattern(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 64 || !isLowerAlnum(s[0])) return false;
    for (std::size_t i = 1; i < s.size(); ++i) {
        const char c = s[i];
        if (!isLowerAlnum(c) && c != '.' && c != '-') return false;
    }
    return true;
}

// \A-?(?:0|[1-9][0-9]*)(?:\.[0-9]+)?(?:[eE][-+]?[0-9]+)?\z
bool matchesDecimal(std::string_view s) noexcept
{
    std::size_t i = 0;
    const std::size_t n = s.size();
    if (i < n && s[i] == '-') ++i;
    if (i >= n) return false;
    if (s[i] == '0') {
        ++i;
    } else if (s[i] >= '1' && s[i] <= '9') {
        ++i;
        while (i < n && isAsciiDigit(s[i])) ++i;
    } else {
        return false;
    }
    if (i < n && s[i] == '.') {
        ++i;
        if (i >= n || !isAsciiDigit(s[i])) return false;
        while (i < n && isAsciiDigit(s[i])) ++i;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < n && (s[i] == '+' || s[i] == '-')) ++i;
        if (i >= n || !isAsciiDigit(s[i])) return false;
        while (i < n && isAsciiDigit(s[i])) ++i;
    }
    return i == n;
}

// \A[A-Za-z]{2,8}(?:-[A-Za-z0-9]{1,8})*\z
bool matchesLocale(std::string_view s) noexcept
{
    std::size_t i = 0;
    const std::size_t n = s.size();
    std::size_t firstLen = 0;
    while (i < n && isAsciiAlpha(s[i])) {
        ++i;
        ++firstLen;
    }
    if (firstLen < 2 || firstLen > 8) return false;
    while (i < n) {
        if (s[i] != '-') return false;
        ++i;
        std::size_t segLen = 0;
        while (i < n && isAlnum(s[i])) {
            ++i;
            ++segLen;
        }
        if (segLen < 1 || segLen > 8) return false;
    }
    return true;
}

// \A[0-9a-f]{64}\z
bool matchesHex64(std::string_view s) noexcept
{
    if (s.size() != 64) return false;
    for (const char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool matchesPartialIsoDate(std::string_view s) noexcept
{
    if (s.size() != 4 && s.size() != 7 && s.size() != 10) return false;
    for (std::size_t i = 0; i < 4; ++i) {
        if (!isAsciiDigit(s[i])) return false;
    }
    if (s.size() >= 7) {
        if (s[4] != '-' || !isAsciiDigit(s[5]) || !isAsciiDigit(s[6])) return false;
    }
    if (s.size() == 10) {
        if (s[7] != '-' || !isAsciiDigit(s[8]) || !isAsciiDigit(s[9])) return false;
    }
    int y = 0, m = 1, d = 1;
    std::from_chars(s.data(), s.data() + 4, y);
    if (s.size() >= 7) std::from_chars(s.data() + 5, s.data() + 7, m);
    if (s.size() == 10) std::from_chars(s.data() + 8, s.data() + 10, d);
    if (m < 1 || m > 12 || d < 1 || d > 31) return false;
    const std::chrono::year_month_day ymd{
        std::chrono::year{y},
        std::chrono::month{static_cast<unsigned>(m)},
        std::chrono::day{static_cast<unsigned>(d)},
    };
    return ymd.ok();
}

struct Subject {
    std::string_view name;
    SubjectKind kind;
    std::string_view metadata;
};
constexpr Subject subjects[] = {
    {"track", SubjectKind::Track, "track"}, {"recording", SubjectKind::Recording, "recording"},
    {"album", SubjectKind::Release, "release"}, {"release", SubjectKind::Release, "release"},
    {"release_group", SubjectKind::ReleaseGroup, "release_group"},
    {"artist", SubjectKind::Artist, "artist"}, {"work", SubjectKind::Work, "work"},
    {"playlist", SubjectKind::Playlist, {}}, {"genre", SubjectKind::Genre, {}},
    {"link", SubjectKind::Link, {}},
};

const Subject *subject(std::string_view name)
{
    for (const auto &entry : subjects)
        if (entry.name == name) return &entry;
    return nullptr;
}

bool compatible(const Reference &ref, SubjectKind kind)
{
    if (ref.item == "release-group") return kind == SubjectKind::ReleaseGroup;
    const auto *wellKnown = subject(ref.item);
    return !wellKnown || wellKnown->kind == kind;
}

bool compatibleListingItem(const Reference &ref)
{
    if (ref.item == "release-group") return false;
    const auto *wellKnown = subject(ref.item);
    return !wellKnown || wellKnown->kind == SubjectKind::Track || wellKnown->kind == SubjectKind::Recording;
}

bool validRef(const Reference &ref)
{
    return safeText(ref.service, tokenBytes) && matchesServicePattern(ref.service)
        && safeText(ref.item, tokenBytes) && matchesItemPattern(ref.item)
        && !ref.key.empty() && safeText(ref.key, keyBytes);
}

bool shallow(const Json &value, int remaining)
{
    if (!value.is_array() && !value.is_object()) return true;
    if (remaining == 0) return false;
    return std::ranges::all_of(value, [remaining](const auto &child) { return shallow(child, remaining - 1); });
}

std::optional<PrivacyClass> withholding(const Json &object)
{
    if (!object.is_object() || object.size() != 1) return {};
    const auto category = muzaiten::native::getString(object, "$withheld");
    if (category == "public") return PrivacyClass::Public;
    if (category == "personal") return PrivacyClass::Personal;
    if (category == "private") return PrivacyClass::Private;
    if (category == "unclassified") return PrivacyClass::Unclassified;
    return {};
}

ReportedScope reportedScope(const Json *value)
{
    if (!value || !value->is_string()) return ReportedScope::Unspecified;
    const auto &s = value->get_ref<const std::string &>();
    if (s == "public") return ReportedScope::Public;
    if (s == "account") return ReportedScope::Account;
    return ReportedScope::Unspecified;
}

class Reader {
public:
    std::size_t bytes() const { return used; }

    bool items(const Json &value, std::vector<Item> &out)
    {
        return array(value, out, [this](const Json &v, auto &item) { return readItem(v, item); }, pageLimit);
    }

    bool readItem(const Json &value, Item &item)
    {
        if (!value.is_object()) return false;
        const auto *kind = subject(muzaiten::native::getString(value, "subject_kind"));
        const Json *refVal = muzaiten::native::findField(value, "ref");
        if (!kind || !refVal || !readRef(*refVal, item.source.ref)
            || !compatible(item.source.ref, kind->kind)) return false;
        item.kind = kind->kind;
        const Json *scope = muzaiten::native::findField(value, "scope");
        if (scope && !scope->is_null()
            && (!scope->is_string() || !bounded(scope->get_ref<const std::string &>(), tokenBytes))) return false;
        item.source.reportedScope = reportedScope(scope);
        const Json *occurrence = muzaiten::native::findField(value, "occurrence_key");
        if (occurrence && !occurrence->is_null()
            && (!text(*occurrence, item.occurrenceKey, keyBytes) || item.occurrenceKey.empty())) return false;
        const Json *date = muzaiten::native::findField(value, "added_at_ms");
        if (date && !date->is_null()) {
            const auto ms = muzaiten::native::getInt64(*date);
            if (!ms || *ms <= 0 || *ms > extensionSafeInteger) return false;
            item.addedAtMs = *ms;
        }
        const Json *fieldsVal = muzaiten::native::findField(value, "fields");
        return fieldsVal && metadata(*fieldsVal, *kind, item.source.reportedScope, item.fields)
            && fact(value, "supplier", item.supplier, [this](const Json &v, auto &out) { return text(v, out) && !out.empty(); })
            && optional(value, "listing", item.listing, [this, k = kind->kind, s = item.source.reportedScope](const Json &v, auto &out) {
                return readListing(v, k, s, out);
            })
            && optional(value, "artwork", item.artwork, [this](const Json &v, auto &out) { return readArtwork(v, out); })
            && optional(value, "release", item.release, [this](const Json &v, auto &out) { return readReleaseSummary(v, out); })
            && optional(value, "track_number", item.trackNumber, [](const Json &v, int &num) {
                std::uint64_t n = 0;
                if (!number(v, n) || n == 0 || n > 9999) return false;
                num = static_cast<int>(n);
                return true;
            })
            && optional(value, "disc_number", item.discNumber, [](const Json &v, int &num) {
                std::uint64_t n = 0;
                if (!number(v, n) || n == 0 || n > 999) return false;
                num = static_cast<int>(n);
                return true;
            })
            && optional(value, "editable", item.editable, [](const Json &v, bool &b) {
                if (!v.is_boolean()) return false;
                b = v.get<bool>();
                return true;
            })
            && readOptionalLikeStatus(value, item.likeStatus);
    }

    bool next(const Json &value, std::string &out)
    {
        if (value.is_null()) return true;
        if (!value.is_string()) return false;
        out = value.get<std::string>();
        return !out.empty() && bounded(out, cursorBytes) && charge(out.size() * 2 + 32);
    }

private:
    std::size_t used = sizeof(Result);
    bool charge(std::size_t bytes)
    {
        used += bytes;
        return used <= resultBytes;
    }

    bool text(const Json &value, std::string &out, std::size_t limit = textBytes)
    {
        if (!value.is_string()) return false;
        out = value.get<std::string>();
        return safeText(out, limit) && charge(out.size() * 2 + 32);
    }

    bool fieldText(const Json &obj, std::string_view key, std::string &out, std::size_t limit = textBytes)
    {
        const Json *val = muzaiten::native::findField(obj, key);
        return val && text(*val, out, limit);
    }

    static bool number(const Json &value, std::uint64_t &out)
    {
        const auto integer = muzaiten::native::getInt64(value);
        if (!integer || *integer < 0 || *integer > extensionSafeInteger) return false;
        out = static_cast<std::uint64_t>(*integer);
        return true;
    }

    template<typename T, typename Parse>
    bool array(const Json &value, std::vector<T> &out, Parse parse, std::size_t limit = listLimit)
    {
        if (!value.is_array()) return false;
        const std::size_t size = value.size();
        if (size > limit || !charge(size * sizeof(T) + 32)) return false;
        out.reserve(size);
        for (const auto &child : value) {
            T element{};
            if (!parse(child, element)) return false;
            out.push_back(std::move(element));
        }
        return true;
    }

    template<typename T, typename Parse>
    static bool optional(const Json &object, std::string_view key, std::optional<T> &out, Parse parse)
    {
        const Json *value = muzaiten::native::findField(object, key);
        return value == nullptr || parse(*value, out.emplace());
    }

    template<typename T, typename Parse>
    static bool fact(const Json &object, std::string_view key, Fact<T> &out, Parse parse)
    {
        const Json *value = muzaiten::native::findField(object, key);
        if (value == nullptr) return true;
        if (value->is_null()) { out = Null{}; return true; }
        if (value->is_object()) {
            if (auto category = withholding(*value)) { out = *category; return true; }
        }
        return parse(*value, out.template emplace<T>());
    }

    bool readRef(const Json &value, Reference &ref, bool scoped = false)
    {
        if (!value.is_object()) return false;
        const size_t expectedSize = 3u + (scoped && value.contains("scope") ? 1u : 0u);
        return value.size() == expectedSize
            && fieldText(value, "service", ref.service, tokenBytes)
            && fieldText(value, "item", ref.item, tokenBytes)
            && fieldText(value, "key", ref.key, keyBytes) && validRef(ref);
    }

    bool readListing(const Json &value, SubjectKind subjectKind, ReportedScope inherited, Listing &out)
    {
        if (subjectKind != SubjectKind::Track && subjectKind != SubjectKind::Recording) return false;
        if (!value.is_object() || !charge(sizeof(Listing))) return false;
        if (!fieldText(value, "service", out.source.ref.service, tokenBytes)
            || !fieldText(value, "item", out.source.ref.item, tokenBytes)
            || !fieldText(value, "key", out.source.ref.key, keyBytes)
            || !validRef(out.source.ref) || !compatibleListingItem(out.source.ref))
            return false;
        const Json *scope = muzaiten::native::findField(value, "scope");
        if (scope && !scope->is_null()
            && (!scope->is_string() || !bounded(scope->get_ref<const std::string &>(), tokenBytes)))
            return false;
        out.source.reportedScope = scope == nullptr ? inherited : reportedScope(scope);
        const Json *playable = muzaiten::native::findField(value, "playable");
        if (playable && playable->is_boolean())
            out.playable = playable->get<bool>() ? Playability::Playable : Playability::Unplayable;
        else if (playable && !playable->is_null())
            return false;
        if (!fact(value, "form", out.form, [this](const Json &v, auto &formOut) {
                return text(v, formOut, tokenBytes) && (formOut == "audio-track" || formOut == "official-video"
                    || formOut == "user-upload" || matchesFormPattern(formOut));
            }))
            return false;
        if (!fact(value, "quality", out.quality, [this](const Json &v, auto &qualityOut) {
                return array(v, qualityOut, [this](const Json &row, auto &rendition) { return readRendition(row, rendition); }, 32);
            }))
            return false;
        if (const Json *ids = muzaiten::native::findField(value, "identifiers")) {
            if (!identifiers(*ids, out.identifiers)) return false;
        }
        return true;
    }

    bool artist(const Json &value, Source &out, ReportedScope inherited)
    {
        if (!value.is_object()) return false;
        const Json *scope = muzaiten::native::findField(value, "scope");
        out.reportedScope = scope == nullptr ? inherited : reportedScope(scope);
        return (scope == nullptr || scope->is_null()
                || (scope->is_string() && bounded(scope->get_ref<const std::string &>(), tokenBytes)))
            && readRef(value, out.ref, true) && compatible(out.ref, SubjectKind::Artist);
    }

    bool credit(const Json &value, Credit &out, ReportedScope inherited)
    {
        if (!value.is_object()) return false;
        return optional(value, "artist", out.artist, [this, inherited](const Json &v, auto &source) { return artist(v, source, inherited); })
            && fieldText(value, "name", out.name) && !out.name.empty()
            && optional(value, "join", out.join, [this](const Json &v, auto &join) { return text(v, join); });
    }

    bool contributorRole(const Json &value, Role &out)
    {
        if (!value.is_object()) return false;
        static const std::unordered_set<std::string_view> vocabulary{
            "main-artist", "featured-artist", "performer", "composer", "lyricist",
            "writer", "arranger", "conductor", "producer", "engineer", "mixer",
            "mastering", "remixer",
        };
        return optional(value, "role", out.role, [this](const Json &v, auto &role) {
                return text(v, role, tokenBytes) && vocabulary.contains(role);
            })
            && optional(value, "text", out.text, [this](const Json &v, auto &name) { return text(v, name); })
            && (out.role || (out.text && !out.text->empty()));
    }

    bool contributor(const Json &value, Contributor &out, ReportedScope inherited)
    {
        if (!value.is_object()) return false;
        const Json *rolesVal = muzaiten::native::findField(value, "roles");
        return fieldText(value, "name", out.name) && !out.name.empty()
            && optional(value, "artist", out.artist, [this, inherited](const Json &v, auto &source) { return artist(v, source, inherited); })
            && rolesVal && array(*rolesVal, out.roles, [this](const Json &v, auto &role) { return contributorRole(v, role); }, 16)
            && !out.roles.empty();
    }

    bool replayGain(const Json &value, ReplayGain &out)
    {
        if (!value.is_object()) return false;
        return fieldText(value, "gain_db", out.gainDb, tokenBytes) && matchesDecimal(out.gainDb)
            && fieldText(value, "peak", out.peak, tokenBytes) && !out.peak.starts_with('-') && matchesDecimal(out.peak);
    }

    bool alternate(const Json &value, Alternate &out)
    {
        if (!value.is_object()) return false;
        const auto kind = muzaiten::native::getString(value, "kind");
        if (kind == "alias") out.kind = Alternate::Kind::Alias;
        else if (kind == "sort") out.kind = Alternate::Kind::Sort;
        else if (kind == "transliteration") out.kind = Alternate::Kind::Transliteration;
        else return false;
        return fieldText(value, "text", out.text) && !out.text.empty()
            && optional(value, "locale", out.locale, [this](const Json &v, auto &tag) {
                return text(v, tag, tokenBytes) && matchesLocale(tag);
            })
            && optional(value, "script", out.script, [this](const Json &v, auto &tag) { return code(v, tag, "script"); });
    }

    bool code(const Json &value, std::string &out, std::string_view field)
    {
        if (!text(value, out, 4)) return false;
        if (field == "country") {
            return out.size() == 2 && isUpperAlpha(out[0]) && isUpperAlpha(out[1]);
        }
        if (field == "language") {
            return out.size() == 3 && isLowerAlpha(out[0])
                && isLowerAlpha(out[1]) && isLowerAlpha(out[2]);
        }
        return out.size() == 4 && isUpperAlpha(out[0])
            && isLowerAlpha(out[1]) && isLowerAlpha(out[2]) && isLowerAlpha(out[3]);
    }

    bool date(const Json &value, std::string &out)
    {
        return text(value, out, 10) && matchesPartialIsoDate(out);
    }

    bool identifiers(const Json &value, std::vector<std::string> &out)
    {
        if (!array(value, out, [this](const Json &v, auto &id) { return text(v, id, keyBytes); })) return false;
        std::string previous;
        for (const auto &id : out) {
            const auto colon = id.find(':');
            if (colon == std::string::npos || colon == 0 || colon == id.size() - 1
                || (!previous.empty() && previous >= id))
                return false;
            // Draft 4 retains malformed standard values as observations. A
            // standard code with a canonical spelling must use that spelling.
            const auto canonical = muzaiten::musicdata::normalizeIdentifier(id, false);
            if (canonical && *canonical != id)
                return false;
            previous = id;
        }
        return true;
    }

    bool metadata(const Json &value, const Subject &kind, ReportedScope scope, Fields &out)
    {
        if (!value.is_object()) return false;
        const auto accept = [&](std::string_view field, auto &target, auto parse) {
            if (value.contains(field)) {
                const bool portable = kind.metadata.empty()
                    ? field == "title" || field == "name"
                    : muzaiten::musicdata::isMetadataField(kind.metadata, field);
                if (!portable) return false;
            }
            return fact(value, field, target, parse);
        };
        const auto string = [this](const Json &v, auto &s) { return text(v, s); };
        const auto strings = [this, &string](const Json &v, auto &list) { return array(v, list, string); };
        const auto distinct = [&](const Json &v, auto &list) {
            if (!strings(v, list)) return false;
            std::unordered_set<std::string_view> seen;
            for (const auto &element : list) {
                if (element.empty() || !seen.insert(element).second) return false;
            }
            return true;
        };
        const auto calendar = [this](const Json &v, auto &s) { return date(v, s); };
        return accept("name", out.name, string) && accept("title", out.title, string)
            && accept("released", out.released, calendar) && accept("original_released", out.originalReleased, calendar)
            && accept("version", out.version, string) && accept("copyright", out.copyright, string)
            && accept("duration_ms", out.durationMs, number)
            && accept("explicit", out.explicitContent, [](const Json &v, bool &b) {
                if (!v.is_boolean()) return false;
                b = v.get<bool>();
                return true;
            })
            && accept("labels", out.labels, strings) && accept("genres", out.genres, strings)
            && accept("identifiers", out.identifiers, [this](const Json &v, auto &list) { return identifiers(v, list); })
            && accept("catalogue_numbers", out.catalogueNumbers, distinct) && accept("release_types", out.releaseTypes, distinct)
            && accept("country", out.country, [this](const Json &v, auto &s) { return code(v, s, "country"); })
            && accept("language", out.language, [this](const Json &v, auto &s) { return code(v, s, "language"); })
            && accept("script", out.script, [this](const Json &v, auto &s) { return code(v, s, "script"); })
            && accept("medium_format", out.mediumFormat, [this](const Json &v, auto &s) { return text(v, s) && !s.empty(); })
            && accept("replaygain", out.replayGain, [this](const Json &v, auto &gain) { return replayGain(v, gain); })
            && accept("credits", out.credits, [this, scope](const Json &v, auto &list) {
                return array(v, list, [this, scope](const Json &row, auto &c) { return credit(row, c, scope); });
            })
            && accept("contributors", out.contributors, [this, scope](const Json &v, auto &list) {
                return array(v, list, [this, scope](const Json &row, auto &c) { return contributor(row, c, scope); });
            })
            && accept("alternates", out.alternates, [this](const Json &v, auto &list) {
                return array(v, list, [this](const Json &row, auto &a) { return alternate(row, a); });
            });
    }

    bool readRendition(const Json &value, Rendition &out)
    {
        if (!value.is_object()) return false;
        return optional(value, "codec", out.codec, [this](const Json &v, auto &codec) {
                return text(v, codec, tokenBytes) && matchesServicePattern(codec);
            })
            && optional(value, "bit_depth", out.bitDepth, number)
            && optional(value, "sample_rate_hz", out.sampleRateHz, number)
            && optional(value, "channels", out.channels, number)
            && optional(value, "bitrate_kbps", out.bitrateKbps, number);
    }

    bool readArtwork(const Json &value, Artwork &out)
    {
        if (!value.is_object()) return false;
        const auto dimension = [](const Json &v, int &pixels) {
            std::uint64_t size = 0;
            if (!number(v, size) || size == 0 || size > 32768) return false;
            pixels = static_cast<int>(size);
            return true;
        };
        out.provisional = muzaiten::native::getBool(value, "provisional", false);
        return fieldText(value, "ref", out.ref, keyBytes) && !out.ref.empty()
            && optional(value, "sha256", out.sha256, [this](const Json &v, auto &bytes) {
                if (!v.is_string()) return false;
                const std::string &hash = v.get_ref<const std::string &>();
                if (!matchesHex64(hash) || !charge(64)) return false;
                auto decoded = muzaiten::native::fromHex(hash);
                if (!decoded) return false;
                bytes = std::move(*decoded);
                return true;
            })
            && optional(value, "w", out.width, dimension) && optional(value, "h", out.height, dimension);
    }

    bool readReleaseSummary(const Json &value, ReleaseSummary &out)
    {
        if (!value.is_object()) return false;
        if (!fieldText(value, "title", out.title) || out.title.empty()) return false;
        return optional(value, "ref", out.ref, [this](const Json &v, auto &ref) {
            return readRef(v, ref) && compatible(ref, SubjectKind::Release);
        });
    }

    bool readOptionalLikeStatus(const Json &obj, std::string &out)
    {
        const Json *value = muzaiten::native::findField(obj, "like_status");
        if (!value || value->is_null()) return true;
        std::string s;
        if (!text(*value, s, tokenBytes)) return false;
        if (s != "like" && s != "dislike" && s != "indifferent") return false;
        out = std::move(s);
        return true;
    }
};

class PresentationReader {
public:
    explicit PresentationReader(std::size_t actionItems, std::optional<std::size_t> listItems = std::nullopt)
        : actionItemCount(actionItems), listItemCount(listItems.value_or(actionItems)) {}

    bool read(const Json &value, std::vector<Component> &out, int depth = 1)
    {
        if (!value.is_array() || depth > 4) return false;
        if (value.size() > 64 - components) return false;
        for (const auto &entry : value) {
            if (!entry.is_object() || ++components > 64) return false;
            Component component;
            bool omit = false;
            if (!readComponent(entry, component, depth, omit)) return false;
            if (!omit) out.push_back(std::move(component));
        }
        return true;
    }

    std::size_t bytes() const
    {
        return components * sizeof(Component) + textSize + std::max(actionItemCount, listItemCount) * sizeof(int);
    }

private:
    const std::size_t actionItemCount;
    const std::size_t listItemCount;
    std::size_t components = 0, textSize = 0;
    int actions = 0;
    std::unordered_set<int> usedRows;

    bool text(const Json &value, std::string &out, std::size_t limit = 1024)
    {
        if (!value.is_string()) return false;
        out = value.get<std::string>();
        textSize += out.size() * 2;
        return !muzaiten::native::trimUnicode(out).empty() && bounded(out, limit) && textSize <= 16 * 1024;
    }

    bool fieldText(const Json &object, std::string_view key, std::string &out, std::size_t limit = 1024)
    {
        const Json *val = muzaiten::native::findField(object, key);
        return val && text(*val, out, limit);
    }

    bool rows(const Json &value, std::vector<int> &out)
    {
        if (!value.is_array()) return false;
        if (value.size() > listItemCount - usedRows.size()) return false;
        for (const auto &entry : value) {
            const auto row = muzaiten::native::getInt64(entry).value_or(-1);
            if (row < 0 || static_cast<std::size_t>(row) >= listItemCount || usedRows.contains(int(row))) return false;
            usedRows.insert(int(row));
            out.push_back(int(row));
        }
        return true;
    }

    bool action(const Json &object, Component &out)
    {
        if (++actions > 16 || !fieldText(object, "label", out.text, 160)) return false;
        const Json *verb = muzaiten::native::findField(object, "action");
        if (!verb || !verb->is_string() || !bounded(verb->get_ref<const std::string &>(), tokenBytes)) return false;
        if (object.contains("fields") || object.contains("input")) return false;
        out.actionIndex = actions;
        using enum Component::Action;
        const auto &verbStr = verb->get_ref<const std::string &>();
        if (verbStr == "open-destination") out.action = OpenDestination;
        else if (verbStr == "search") out.action = Search;
        else if (verbStr == "enqueue") out.action = Enqueue;
        else if (verbStr == "play-next") out.action = PlayNext;
        else if (verbStr == "play-now") out.action = PlayNow;
        else if (verbStr == "rate") out.action = Rate;
        else if (verbStr == "prefer") out.action = Prefer;
        else if (verbStr == "invoke") out.action = Invoke;
        else return true;
        if (out.action == Search) return fieldText(object, "query", out.target);
        if (out.action == OpenDestination || out.action == Invoke) {
            if (!fieldText(object, "id", out.target, tokenBytes) || !matchesIdPattern(out.target)) return false;
        }
        if (out.action == OpenDestination || (out.action == Invoke && !object.contains("subject"))) return true;
        const Json *subjectVal = muzaiten::native::findField(object, "subject");
        if (!subjectVal || !subjectVal->is_object() || subjectVal->size() != 1) return false;
        const auto row = muzaiten::native::getInt64(*subjectVal, "row", -1);
        if (row < 0 || static_cast<std::size_t>(row) >= actionItemCount) return false;
        out.actionRow = int(row);
        if (out.action == Rate) {
            const Json *rating = muzaiten::native::findField(object, "value");
            if (!rating) return false;
            const auto score = muzaiten::native::getInt64(*rating).value_or(-1);
            if (!rating->is_null() && (score < 0 || score > 100)) return false;
            out.rating = int(score);
        }
        if (out.action == Prefer) {
            out.preference = muzaiten::native::getString(object, "value");
            if (out.preference != "like" && out.preference != "dislike" && out.preference != "clear") return false;
        }
        return true;
    }

    bool header(const Json &object, Component &out)
    {
        if (!fieldText(object, "title", out.text)) return false;
        if (object.contains("subtitle") && !fieldText(object, "subtitle", out.subtitle)) return false;
        const Json *cover = muzaiten::native::findField(object, "cover");
        if (object.contains("artwork") || (cover && !cover->is_boolean())) return false;
        const Json *subjectVal = muzaiten::native::findField(object, "subject");
        if (!subjectVal) return cover == nullptr;
        if (!subjectVal->is_object() || subjectVal->size() != 1) return false;
        const auto row = muzaiten::native::getInt64(*subjectVal, "row", -1);
        if (row < 0 || static_cast<std::size_t>(row) >= actionItemCount) return false;
        out.subject = Component::HeaderSubject{int(row), cover ? cover->get<bool>() : false};
        return true;
    }

    bool readComponent(const Json &object, Component &out, int depth, bool &omit)
    {
        using enum Component::Kind;
        const Json *type = muzaiten::native::findField(object, "type");
        if (!type || !type->is_string() || !bounded(type->get_ref<const std::string &>(), tokenBytes)) return false;
        const auto &typeStr = type->get_ref<const std::string &>();
        if (typeStr == "group") {
            out.kind = Group;
            const Json *comps = muzaiten::native::findField(object, "components");
            return comps && read(*comps, out.children, depth + 1);
        }
        if (typeStr == "heading" || typeStr == "text") {
            out.kind = typeStr == "heading" ? Heading : Text;
            return fieldText(object, "text", out.text);
        }
        if (typeStr == "header") {
            out.kind = Header;
            return header(object, out);
        }
        if (typeStr == "list" || typeStr == "grid") {
            out.kind = typeStr == "list" ? List : Grid;
            const Json *rowsVal = muzaiten::native::findField(object, "rows");
            return rowsVal && rows(*rowsVal, out.rows);
        }
        if (typeStr == "action") {
            out.kind = Action;
            return action(object, out);
        }
        const Json *required = muzaiten::native::findField(object, "required");
        if (!required || !required->is_boolean() || required->get<bool>() != false) return false;
        const Json *fallback = muzaiten::native::findField(object, "fallback");
        omit = !fallback || fallback->is_null();
        return omit || text(*fallback, out.text);
    }
};
} // namespace

std::optional<CatalogueInvocation> invocation(const Json &value)
{
    if (!value.is_object()) return {};
    CatalogueInvocation result;
    result.outcome = muzaiten::native::getString(value, "outcome");
    if (result.outcome != "message" && result.outcome != "enqueue"
        && result.outcome != "play-next" && result.outcome != "play-now") return {};
    const Json *fields = muzaiten::native::findField(value, "fields");
    if (value.size() != (fields == nullptr ? 1u : 2u)
        || (fields != nullptr && (!fields->is_array() || fields->size() > 8))) return {};
    std::unordered_set<std::string> used;
    if (fields) {
        for (const auto &entry : *fields) {
            if (!entry.is_object() || entry.size() != 3) return {};
            const auto name = muzaiten::native::getString(entry, "id");
            const auto label = muzaiten::native::getString(entry, "label");
            if (muzaiten::native::getString(entry, "kind") != "text" || !matchesIdPattern(name)
                || used.contains(name) || muzaiten::native::trimUnicode(label).empty() || !bounded(label, 160)
                || label.find('\n') != std::string::npos || label.find('\r') != std::string::npos) return {};
            used.insert(name);
            result.fields.push_back({name, label});
        }
    }
    return result;
}

bool validActionInput(const CatalogueInvocation &form, const Json &input)
{
    return input.is_object()
        && input.size() == form.fields.size()
        && std::ranges::all_of(form.fields, [&](const auto &field) {
            const Json *value = muzaiten::native::findField(input, field.id);
            if (!value || !value->is_string()) return false;
            const std::string &text = value->get_ref<const std::string &>();
            return bounded(text, 1024) && text.find('\n') == std::string::npos && text.find('\r') == std::string::npos;
        });
}

std::optional<Request> encode(const Query &query, const ExtensionConnectionRef &connection)
{
    return std::visit([&](const auto &input) -> std::optional<Request> {
        using T = std::decay_t<decltype(input)>;
        auto params = connection.toJson();
        if constexpr (std::is_same_v<T, Detail>) {
            if (!validRef(input.ref) || !compatible(input.ref, input.kind)) return {};
            params["ref"] = Json{{"service", input.ref.service},
                                 {"item", input.ref.item},
                                 {"key", input.ref.key}};
            if (input.limit > 0) params["limit"] = std::clamp(input.limit, 1, 200);
            if (input.refresh && input.cursor.empty()) params["refresh"] = true;
            return Request{"catalogue.detail", std::move(params)};
        } else if constexpr (std::is_same_v<T, Browse>) {
            if (input.destination.empty() || !safeText(input.destination, keyBytes)) return {};
            params["destination"] = input.destination;
            return Request{"catalogue.page", std::move(params)};
        } else {
            if (!bounded(input.query, textBytes)) return {};
            params["query"] = input.query;
            return Request{"catalogue.search", std::move(params)};
        }
    }, query);
}

std::optional<Decoded> decode(const Json &response, const Query &query)
{
    if (!response.is_object()) return {};
    for (auto it = response.begin(); it != response.end(); ++it)
        if (it.key() != "presentation" && !shallow(it.value(), maxDepth - 1)) return {};
    Reader reader;
    Decoded result;
    if (const Json *kind = muzaiten::native::findField(response, "collection_kind"); kind && !kind->is_null()) {
        if (!kind->is_string()) return {};
        result.collectionKind = kind->get<std::string>();
        if (result.collectionKind != "finite" && result.collectionKind != "generated"
            && result.collectionKind != "unknown") return {};
    }
    const Json *dynamic = muzaiten::native::findField(response, "is_dynamic");
    if (dynamic && !dynamic->is_null() && !dynamic->is_boolean()) return {};
    if (dynamic && dynamic->is_boolean() && dynamic->get<bool>()) result.collectionKind = "generated";
    if (const Json *ordering = muzaiten::native::findField(response, "ordering"); ordering && !ordering->is_null()) {
        if (!ordering->is_string()) return {};
        result.ordering = ordering->get<std::string>();
        if (!safeText(result.ordering, tokenBytes) || !matchesItemPattern(result.ordering)) return {};
    }
    if (const auto *detail = std::get_if<Detail>(&query)) {
        auto &item = result.content.emplace<Item>();
        const Json *itemVal = muzaiten::native::findField(response, "item");
        if (!itemVal || !reader.readItem(*itemVal, item)
            || item.source.ref != detail->ref || item.kind != detail->kind) return {};
        if (const Json *itemsVal = muzaiten::native::findField(response, "items");
            itemsVal && !reader.items(*itemsVal, result.detailItems))
            return {};
        if (const Json *nextVal = muzaiten::native::findField(response, "next");
            nextVal && !reader.next(*nextVal, result.next))
            return {};
        if (const Json *total = muzaiten::native::findField(response, "total_count"); total && !total->is_null()) {
            const auto count = muzaiten::native::getInt64(*total);
            if (!total->is_number() || !count || *count < 0 || *count > 1000000) return {};
            result.detailTotalCount = static_cast<int>(*count);
        }
        result.detailDynamic = result.collectionKind == "generated";
    } else {
        auto &page = result.content.emplace<Page>();
        const Json *itemsVal = muzaiten::native::findField(response, "items");
        const Json *nextVal = muzaiten::native::findField(response, "next");
        if (response.contains("item") || !itemsVal || !reader.items(*itemsVal, page.items)
            || !nextVal || !reader.next(*nextVal, result.next))
            return {};
        if (const Json *total = muzaiten::native::findField(response, "total_count"); total && total->is_number()) {
            const auto count = muzaiten::native::getInt64(*total);
            if (count && *count >= 0 && *count <= 1000000) {
                page.totalCount = static_cast<int>(*count);
            }
        }
    }
    result.retainedBytes = reader.bytes() + 2 * (result.ordering.size() + result.collectionKind.size());
    if (result.retainedBytes > resultBytes) return {};
    if (const Json *presentation = muzaiten::native::findField(response, "presentation")) {
        auto &layout = result.presentation;
        const auto *page = std::get_if<Page>(&result.content);
        PresentationReader layoutReader(page ? page->items.size() : std::size_t{1},
                                        page ? page->items.size() : result.detailItems.size());
        const Json *pmVersion = presentation->is_object() ? muzaiten::native::findField(*presentation, "pm_version") : nullptr;
        const Json *components = presentation->is_object() ? muzaiten::native::findField(*presentation, "components") : nullptr;
        if (shallow(*presentation, maxDepth - 1) && pmVersion && muzaiten::native::getInt(*pmVersion) == 1
            && components && layoutReader.read(*components, layout.components)
            && result.retainedBytes + layoutReader.bytes() <= resultBytes) {
            layout.mode = Presentation::Mode::Layout;
            result.retainedBytes += layoutReader.bytes();
        } else {
            layout = {Presentation::Mode::Fallback, {}};
        }
    }
    return result;
}

void Pagination::forkQueue(const std::vector<Item> &items)
{
    if (items.size() != rows || collectionKind == "generated") return;
    queuePrefix.emplace().reserve(rows);
    for (const auto &item : items) queuePrefix->push_back({item.source.ref, item.occurrenceKey});
}

void Pagination::seedQueue(const Json &items, const ExtensionServiceItem &playable)
{
    if (!items.is_array() || items.empty() || items.size() > maxRows) return;
    std::vector<Member> prefix;
    std::unordered_map<std::string, Reference> keys;
    for (const auto &entry : items) {
        if (!entry.is_object()) return;
        const Json *keyVal = muzaiten::native::findField(entry, "occurrence_key");
        const Json *serviceVal = muzaiten::native::findField(entry, "service");
        Reference ref{playable.service, playable.item, muzaiten::native::getString(entry, "item")};
        const std::string keyStr = (keyVal && keyVal->is_string()) ? keyVal->get<std::string>() : std::string{};
        if (!validRef(ref)
            || (serviceVal && (!serviceVal->is_string() || serviceVal->get_ref<const std::string &>() != ref.service))
            || (keyVal && (!keyVal->is_string() || keyStr.empty() || !safeText(keyStr, keyBytes)
                           || keys.contains(keyStr)))) return;
        if (keyVal && keyVal->is_string()) keys.emplace(keyStr, ref);
        prefix.push_back({std::move(ref), keyStr});
    }
    collectionKind = "finite";
    rows = prefix.size();
    occurrences = std::move(keys);
    queuePrefix = std::move(prefix);
}

bool Pagination::canRestart() const
{
    return collectionKind == "finite" && queuePrefix && rows > 0 && queuePrefix->size() == rows;
}

std::string Pagination::accept(Decoded &page)
{
    if (!page.next.empty() && cursors.contains(page.next)) return "stale_cursor";
    if (!page.next.empty() && cursors.size() >= maxRows) return "catalogue_limit";
    if (!page.ordering.empty() && !ordering.empty() && ordering != page.ordering)
        return "stale_cursor";
    if (collectionKind != "unknown" && page.collectionKind != "unknown"
        && collectionKind != page.collectionKind) return "stale_cursor";

    auto *listing = std::get_if<Page>(&page.content);
    auto &items = listing ? listing->items : page.detailItems;
    auto &count = listing ? listing->totalCount : page.detailTotalCount;
    std::unordered_map<std::string, Reference> additions;
    std::vector<std::size_t> overlaps;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto &item = items[i];
        const auto &key = item.occurrenceKey;
        if (key.empty()) continue;
        const auto &scope = occurrences.contains(key) ? occurrences : additions;
        if (const auto previous = scope.find(key); previous != scope.end()) {
            if (previous->second != item.source.ref) return "invalid_catalogue_reply";
            overlaps.push_back(i);
        } else {
            additions.emplace(key, item.source.ref);
        }
    }
    if (rows + items.size() - overlaps.size() > maxRows) return "catalogue_limit";
    if (!overlaps.empty()) {
        // A presentation indexes the original wire rows. Never retarget its actions.
        while (!overlaps.empty()) {
            items.erase(items.begin() + static_cast<std::ptrdiff_t>(overlaps.back()));
            overlaps.pop_back();
        }
        page.presentation = {Presentation::Mode::Fallback, {}};
    }
    rows += items.size();
    if (queuePrefix) {
        for (const auto &item : items)
            queuePrefix->push_back({item.source.ref, item.occurrenceKey});
    }
    for (auto &[k, v] : additions) occurrences.emplace(k, std::move(v));
    if (!page.next.empty()) cursors.insert(page.next);
    if (count) total = count;
    if (total && static_cast<std::size_t>(*total) < rows) total.reset();
    count = total;
    if (page.collectionKind != "unknown") collectionKind = page.collectionKind;
    if (!page.ordering.empty()) ordering = page.ordering;
    page.collectionKind = collectionKind;
    page.ordering = ordering;
    page.detailDynamic = !listing && collectionKind == "generated";
    return {};
}

QueueReplay::Step QueueReplay::advance(const Pagination &source, Decoded &page)
{
    const auto start = fresh.rows;
    if (!fresh.queuePrefix) fresh.queuePrefix.emplace();
    if (!source.canRestart() || !fresh.accept(page).empty() || page.collectionKind != "finite"
        || (!source.ordering.empty() && source.ordering != page.ordering)) return Step::Reject;

    const auto end = std::min(fresh.rows, source.rows);
    for (auto i = start; i < end; ++i) {
        if (fresh.queuePrefix->at(i) != source.queuePrefix->at(i)) return Step::Reject;
    }
    if (fresh.rows < source.rows && page.next.empty()) return Step::Reject;
    if (fresh.rows <= source.rows && !page.next.empty()) {
        if (fresh.rows == start || static_cast<int>(fresh.cursors.size()) >= maxPages) return Step::Reject;
        return Step::More;
    }

    // A fresh page may straddle the old boundary. Expose only its unseen suffix.
    if (end > start) {
        auto *listing = std::get_if<Page>(&page.content);
        auto &items = listing ? listing->items : page.detailItems;
        items.erase(items.begin(), items.begin() + static_cast<std::ptrdiff_t>(end - start));
        page.presentation = {Presentation::Mode::Fallback, {}};
    }
    return Step::Deliver;
}
} // namespace ExtensionCatalogue::Wire

namespace ExtensionCatalogue {
std::optional<Track> projectTrackFromItem(
    const std::string &extensionId,
    const std::string &connectionId,
    const ServiceRoutingTable *routing,
    const Item &item,
    bool requireDeliverable)
{
    if (extensionId.empty() || !item.isTrackLike() || item.isBatchWrapper())
        return std::nullopt;
    if (requireDeliverable && !item.isDeliverable())
        return std::nullopt;
    const std::string deliveryKey = item.listing ? item.listing->source.ref.key : item.source.ref.key;
    if (deliveryKey.empty())
        return std::nullopt;
    const std::string uri = MediaRef{extensionId, deliveryKey}.toUri();
    if (uri.empty())
        return std::nullopt;

    Track track;
    track.path = uri;
    const std::vector<std::string> declaredServices = routing ? routing->declaredServices(extensionId) : std::vector<std::string>{};
    const bool publicListing = routing
        && item.listing
        && isEffectivePublicCatalogueSource(*routing, extensionId, item.source, item.listing->source.ref.service)
        && isPublicCatalogueListing(declaredServices, item);
    if (publicListing) {
        track.extensionListing = TrackListingIdentity{
            .service = item.listing->source.ref.service,
            .key = item.listing->source.ref.key,
            .ownerExtension = {},
            .ownerAccount = {},
            .instance = {},
            .accountScoped = false,
        };
    } else if (!connectionId.empty() && connectionId != extensionOwnerAccountToken) {
        track.extensionConnectionId = connectionId;
    }

    if (const auto *title = std::get_if<std::string>(&item.fields.title))
        track.title = *title;
    if (track.title.empty()) {
        if (const auto *name = std::get_if<std::string>(&item.fields.name))
            track.title = *name;
    }
    TrackEntityReferences entities{extensionId, {}, {}, {}};
    if (const auto *credits = std::get_if<std::vector<Credit>>(&item.fields.credits)) {
        for (const auto &credit : *credits) {
            track.artistName += credit.name + (credit.join ? *credit.join : std::string{});
            if (credit.artist && Wire::validRef(credit.artist->ref)
                && (!publicListing || (routing
                    && isEffectivePublicCatalogueSource(*routing, extensionId, *credit.artist)
                    && isPublicCatalogueArtist(declaredServices, *credit.artist)))) {
                entities.artists.push_back(credit.artist->ref);
                entities.artistNames.push_back(credit.name);
                if (track.extensionArtistKey.empty() && !credit.artist->ref.key.starts_with("name-"))
                    track.extensionArtistKey = credit.artist->ref.key;
            }
        }
    }
    if (const auto *ids = std::get_if<std::vector<std::string>>(&item.fields.identifiers)) {
        for (const std::string &raw : *ids) {
            if (raw.size() < 5 || !muzaiten::native::equalsIgnoreCaseAscii(std::string_view(raw).substr(0, 5), "isrc:"))
                continue;
            const auto normalized = muzaiten::musicdata::normalizeIdentifier(raw, false);
            if (normalized && normalized->starts_with("isrc:")) {
                const std::string code = normalized->substr(5);
                if (!code.empty() && code.size() <= 32 && code.find("://") == std::string::npos) {
                    track.isrc = code;
                    break;
                }
            }
        }
    }
    if (item.release) {
        track.albumTitle = item.release->title;
        if (item.release->ref && !item.release->ref->key.empty()) {
            const bool allowAlbumKey = !publicListing
                || (routing
                    && effectiveExtensionScope(*routing, extensionId, ReportedScope::Public, *item.release->ref)
                        == ObservationScope::Public);
            if (allowAlbumKey && Wire::validRef(*item.release->ref)) {
                entities.release = item.release->ref;
                track.extensionAlbumKey = entities.release->key;
            }
        }
    }
    if (!entities.artists.empty() || entities.release)
        track.extensionEntities = std::move(entities);
    if (item.trackNumber) track.trackNumber = *item.trackNumber;
    if (item.discNumber) track.discNumber = *item.discNumber;
    if (!item.likeStatus.empty()) track.extensionLikeStatus = item.likeStatus;
    if (const auto *released = std::get_if<std::string>(&item.fields.released)) track.date = *released;
    if (const auto *duration = std::get_if<std::uint64_t>(&item.fields.durationMs))
        track.durationMs = static_cast<std::int64_t>(*duration);
    if (item.artwork) {
        track.extensionArtworkRef = item.artwork->ref;
        if (item.artwork->sha256)
            track.extensionArtworkSha256 = muzaiten::native::toHex(*item.artwork->sha256);
        track.extensionArtworkWidth = item.artwork->width.value_or(0);
        track.extensionArtworkHeight = item.artwork->height.value_or(0);
        track.extensionArtworkProvisional = item.artwork->provisional;
    }
    return track;
}
} // namespace ExtensionCatalogue
