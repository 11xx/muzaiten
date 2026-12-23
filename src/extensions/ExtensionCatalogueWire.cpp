#include "extensions/ExtensionCatalogueWire.h"
#include "runtime/JsonQt.h"
#include "core/MediaRef.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/ReaderRules.h"

#include <QSet>
#include <algorithm>
#include <chrono>
#include <type_traits>

using namespace Qt::StringLiterals;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

namespace ExtensionCatalogue::Wire {
namespace {
constexpr qsizetype textBytes = 4096, tokenBytes = 64, keyBytes = 512, cursorBytes = 512;
constexpr qsizetype listLimit = 64, pageLimit = 200, resultBytes = 2 * 1024 * 1024;
constexpr int maxDepth = 12;

bool bounded(const QString &value, qsizetype bytes)
{
    return value.size() <= bytes && value.isValidUtf16()
        && !value.contains(QChar::Null) && value.toUtf8().size() <= bytes;
}

bool safeText(const QString &value, qsizetype bytes)
{
    return bounded(value, bytes) && !value.contains("://"_L1);
}

constexpr bool isLowerAlpha(char16_t u) noexcept { return u >= u'a' && u <= u'z'; }
constexpr bool isUpperAlpha(char16_t u) noexcept { return u >= u'A' && u <= u'Z'; }
constexpr bool isAsciiAlpha(char16_t u) noexcept { return isLowerAlpha(u) || isUpperAlpha(u); }
constexpr bool isAsciiDigit(char16_t u) noexcept { return u >= u'0' && u <= u'9'; }
constexpr bool isLowerAlnum(char16_t u) noexcept { return isLowerAlpha(u) || isAsciiDigit(u); }
constexpr bool isAlnum(char16_t u) noexcept { return isAsciiAlpha(u) || isAsciiDigit(u); }

// \A[a-z0-9]+(?:[.-][a-z0-9]+)*\z
bool matchesServicePattern(QStringView s) noexcept
{
    if (s.isEmpty() || !isLowerAlnum(s[0].unicode())) return false;
    bool prevSep = false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (u == u'.' || u == u'-') {
            if (prevSep) return false;
            prevSep = true;
        } else if (isLowerAlnum(u)) {
            prevSep = false;
        } else {
            return false;
        }
    }
    return !prevSep;
}

// \A[a-z][a-z0-9-]*\z
bool matchesItemPattern(QStringView s) noexcept
{
    if (s.isEmpty() || !isLowerAlpha(s[0].unicode())) return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (!isLowerAlnum(u) && u != u'-') return false;
    }
    return true;
}

// \A[a-z][a-z0-9-]*(?:\.[a-z][a-z0-9-]*)+\z
bool matchesFormPattern(QStringView s) noexcept
{
    qsizetype dotCount = 0;
    qsizetype pos = 0;
    const qsizetype n = s.size();
    while (pos < n) {
        const qsizetype dot = s.indexOf(u'.', pos);
        const QStringView seg = dot < 0 ? s.sliced(pos) : s.sliced(pos, dot - pos);
        if (!matchesItemPattern(seg)) return false;
        if (dot < 0) break;
        ++dotCount;
        pos = dot + 1;
        if (pos == n) return false;
    }
    return dotCount >= 1;
}

// \A[a-z0-9][a-z0-9.-]{0,63}\z
bool matchesIdPattern(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 64 || !isLowerAlnum(s[0].unicode())) return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        const char16_t u = s[i].unicode();
        if (!isLowerAlnum(u) && u != u'.' && u != u'-') return false;
    }
    return true;
}

// \A-?(?:0|[1-9][0-9]*)(?:\.[0-9]+)?(?:[eE][-+]?[0-9]+)?\z
bool matchesDecimal(QStringView s) noexcept
{
    qsizetype i = 0;
    const qsizetype n = s.size();
    if (i < n && s[i] == u'-') ++i;
    if (i >= n) return false;
    if (s[i] == u'0') {
        ++i;
    } else if (s[i].unicode() >= u'1' && s[i].unicode() <= u'9') {
        ++i;
        while (i < n && isAsciiDigit(s[i].unicode())) ++i;
    } else {
        return false;
    }
    if (i < n && s[i] == u'.') {
        ++i;
        if (i >= n || !isAsciiDigit(s[i].unicode())) return false;
        while (i < n && isAsciiDigit(s[i].unicode())) ++i;
    }
    if (i < n && (s[i] == u'e' || s[i] == u'E')) {
        ++i;
        if (i < n && (s[i] == u'+' || s[i] == u'-')) ++i;
        if (i >= n || !isAsciiDigit(s[i].unicode())) return false;
        while (i < n && isAsciiDigit(s[i].unicode())) ++i;
    }
    return i == n;
}

// \A[A-Za-z]{2,8}(?:-[A-Za-z0-9]{1,8})*\z
bool matchesLocale(QStringView s) noexcept
{
    qsizetype i = 0;
    const qsizetype n = s.size();
    qsizetype firstLen = 0;
    while (i < n && isAsciiAlpha(s[i].unicode())) {
        ++i;
        ++firstLen;
    }
    if (firstLen < 2 || firstLen > 8) return false;
    while (i < n) {
        if (s[i] != u'-') return false;
        ++i;
        qsizetype segLen = 0;
        while (i < n && isAlnum(s[i].unicode())) {
            ++i;
            ++segLen;
        }
        if (segLen < 1 || segLen > 8) return false;
    }
    return true;
}

// \A[0-9a-f]{64}\z
bool matchesHex64(QStringView s) noexcept
{
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f'))) return false;
    }
    return true;
}

bool matchesPartialIsoDate(QStringView s) noexcept
{
    if (s.size() != 4 && s.size() != 7 && s.size() != 10) return false;
    for (qsizetype i = 0; i < 4; ++i) {
        if (!isAsciiDigit(s[i].unicode())) return false;
    }
    if (s.size() >= 7) {
        if (s[4] != u'-' || !isAsciiDigit(s[5].unicode()) || !isAsciiDigit(s[6].unicode())) return false;
    }
    if (s.size() == 10) {
        if (s[7] != u'-' || !isAsciiDigit(s[8].unicode()) || !isAsciiDigit(s[9].unicode())) return false;
    }
    const int y = s.first(4).toInt();
    const int m = s.size() >= 7 ? s.sliced(5, 2).toInt() : 1;
    const int d = s.size() == 10 ? s.last(2).toInt() : 1;
    if (m < 1 || m > 12 || d < 1 || d > 31) return false;
    const std::chrono::year_month_day ymd{
        std::chrono::year{y},
        std::chrono::month{static_cast<unsigned>(m)},
        std::chrono::day{static_cast<unsigned>(d)},
    };
    return ymd.ok();
}

struct Subject {
    QLatin1StringView name;
    SubjectKind kind;
    std::string_view metadata;
};
constexpr Subject subjects[] = {
    {"track"_L1, SubjectKind::Track, "track"}, {"recording"_L1, SubjectKind::Recording, "recording"},
    {"album"_L1, SubjectKind::Release, "release"}, {"release"_L1, SubjectKind::Release, "release"},
    {"release_group"_L1, SubjectKind::ReleaseGroup, "release_group"},
    {"artist"_L1, SubjectKind::Artist, "artist"}, {"work"_L1, SubjectKind::Work, "work"},
    {"playlist"_L1, SubjectKind::Playlist, {}}, {"genre"_L1, SubjectKind::Genre, {}},
    {"link"_L1, SubjectKind::Link, {}},
};

const Subject *subject(QStringView name)
{
    for (const auto &entry : subjects)
        if (entry.name == name) return &entry;
    return nullptr;
}

bool compatible(const Reference &ref, SubjectKind kind)
{
    if (ref.item == "release-group") return kind == SubjectKind::ReleaseGroup;
    const auto *wellKnown = subject(QString::fromStdString(ref.item));
    return !wellKnown || wellKnown->kind == kind;
}

bool compatibleListingItem(const Reference &ref)
{
    if (ref.item == "release-group") return false;
    const auto *wellKnown = subject(QString::fromStdString(ref.item));
    return !wellKnown || wellKnown->kind == SubjectKind::Track || wellKnown->kind == SubjectKind::Recording;
}

bool validRef(const Reference &ref)
{
    const QString service = QString::fromStdString(ref.service);
    const QString item = QString::fromStdString(ref.item);
    const QString key = QString::fromStdString(ref.key);
    return safeText(service, tokenBytes) && matchesServicePattern(service)
        && safeText(item, tokenBytes) && matchesItemPattern(item)
        && !key.isEmpty() && safeText(key, keyBytes);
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
    const auto category = jsonqt::qstr(object, "$withheld");
    if (category == "public"_L1) return PrivacyClass::Public;
    if (category == "personal"_L1) return PrivacyClass::Personal;
    if (category == "private"_L1) return PrivacyClass::Private;
    if (category == "unclassified"_L1) return PrivacyClass::Unclassified;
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
    qsizetype bytes() const { return used; }

    bool items(const Json &value, QVector<Item> &out)
    {
        return array(value, out, [this](const Json &v, auto &item) { return readItem(v, item); }, pageLimit);
    }

    bool readItem(const Json &value, Item &item)
    {
        if (!value.is_object()) return false;
        const auto *kind = subject(jsonqt::qstr(value, "subject_kind"));
        const Json *refVal = jsonqt::findField(value, "ref");
        if (!kind || !refVal || !readRef(*refVal, item.source.ref)
            || !compatible(item.source.ref, kind->kind)) return false;
        item.kind = kind->kind;
        const Json *scope = jsonqt::findField(value, "scope");
        if (scope && !scope->is_null()
            && (!scope->is_string() || !bounded(jsonqt::qstrVal(*scope), tokenBytes))) return false;
        item.source.reportedScope = reportedScope(scope);
        const Json *occurrence = jsonqt::findField(value, "occurrence_key");
        if (occurrence && !occurrence->is_null()
            && (!text(*occurrence, item.occurrenceKey, keyBytes) || item.occurrenceKey.isEmpty())) return false;
        const Json *date = jsonqt::findField(value, "added_at_ms");
        if (date && !date->is_null()) {
            const auto ms = muzaiten::native::getInt64(*date);
            if (!ms || *ms <= 0 || *ms > extensionSafeInteger) return false;
            item.addedAtMs = static_cast<qint64>(*ms);
        }
        const Json *fieldsVal = jsonqt::findField(value, "fields");
        return fieldsVal && metadata(*fieldsVal, *kind, item.source.reportedScope, item.fields)
            && fact(value, "supplier", item.supplier, [this](const Json &v, auto &out) { return text(v, out) && !out.isEmpty(); })
            && optional(value, "listing", item.listing, [this, k = kind->kind, s = item.source.reportedScope](const Json &v, auto &out) {
                return readListing(v, k, s, out);
            })
            && optional(value, "artwork", item.artwork, [this](const Json &v, auto &out) { return readArtwork(v, out); })
            && optional(value, "release", item.release, [this](const Json &v, auto &out) { return readReleaseSummary(v, out); })
            && optional(value, "track_number", item.trackNumber, [](const Json &v, int &num) {
                quint64 n = 0;
                if (!number(v, n) || n == 0 || n > 9999) return false;
                num = static_cast<int>(n);
                return true;
            })
            && optional(value, "disc_number", item.discNumber, [](const Json &v, int &num) {
                quint64 n = 0;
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

    bool next(const Json &value, QString &out)
    {
        if (value.is_null()) return true;
        if (!value.is_string()) return false;
        out = jsonqt::qstrVal(value);
        return !out.isEmpty() && bounded(out, cursorBytes) && charge(out.size() * 2 + 32);
    }

private:
    qsizetype used = sizeof(Result);
    bool charge(qsizetype bytes)
    {
        used += bytes;
        return used <= resultBytes;
    }

    bool text(const Json &value, QString &out, qsizetype limit = textBytes)
    {
        if (!value.is_string()) return false;
        out = jsonqt::qstrVal(value);
        return safeText(out, limit) && charge(out.size() * 2 + 32);
    }

    bool fieldText(const Json &obj, std::string_view key, QString &out, qsizetype limit = textBytes)
    {
        const Json *val = jsonqt::findField(obj, key);
        return val && text(*val, out, limit);
    }

    bool fieldStdText(const Json &obj, std::string_view key, std::string &out, qsizetype limit = textBytes)
    {
        QString tmp;
        if (!fieldText(obj, key, tmp, limit)) return false;
        out = tmp.toStdString();
        return true;
    }

    static bool number(const Json &value, quint64 &out)
    {
        const auto integer = muzaiten::native::getInt64(value);
        if (!integer || *integer < 0 || *integer > extensionSafeInteger) return false;
        out = static_cast<quint64>(*integer);
        return true;
    }

    template<typename T, typename Parse>
    bool array(const Json &value, QVector<T> &out, Parse parse, qsizetype limit = listLimit)
    {
        if (!value.is_array()) return false;
        const auto size = static_cast<qsizetype>(value.size());
        if (size > limit || !charge(size * static_cast<qsizetype>(sizeof(T)) + 32)) return false;
        out.reserve(size);
        for (const auto &child : value) {
            T element{};
            if (!parse(child, element)) return false;
            out.append(std::move(element));
        }
        return true;
    }

    template<typename T, typename Parse>
    static bool optional(const Json &object, std::string_view key, std::optional<T> &out, Parse parse)
    {
        const Json *value = jsonqt::findField(object, key);
        return value == nullptr || parse(*value, out.emplace());
    }

    template<typename T, typename Parse>
    static bool fact(const Json &object, std::string_view key, Fact<T> &out, Parse parse)
    {
        const Json *value = jsonqt::findField(object, key);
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
            && fieldStdText(value, "service", ref.service, tokenBytes)
            && fieldStdText(value, "item", ref.item, tokenBytes)
            && fieldStdText(value, "key", ref.key, keyBytes) && validRef(ref);
    }

    bool readListing(const Json &value, SubjectKind subjectKind, ReportedScope inherited, Listing &out)
    {
        if (subjectKind != SubjectKind::Track && subjectKind != SubjectKind::Recording) return false;
        if (!value.is_object() || !charge(sizeof(Listing))) return false;
        if (!fieldStdText(value, "service", out.source.ref.service, tokenBytes)
            || !fieldStdText(value, "item", out.source.ref.item, tokenBytes)
            || !fieldStdText(value, "key", out.source.ref.key, keyBytes)
            || !validRef(out.source.ref) || !compatibleListingItem(out.source.ref))
            return false;
        const Json *scope = jsonqt::findField(value, "scope");
        if (scope && !scope->is_null()
            && (!scope->is_string() || !bounded(jsonqt::qstrVal(*scope), tokenBytes)))
            return false;
        out.source.reportedScope = scope == nullptr ? inherited : reportedScope(scope);
        const Json *playable = jsonqt::findField(value, "playable");
        if (playable && playable->is_boolean())
            out.playable = playable->get<bool>() ? Playability::Playable : Playability::Unplayable;
        else if (playable && !playable->is_null())
            return false;
        if (!fact(value, "form", out.form, [this](const Json &v, auto &formOut) {
                return text(v, formOut, tokenBytes) && (formOut == "audio-track"_L1 || formOut == "official-video"_L1
                    || formOut == "user-upload"_L1 || matchesFormPattern(formOut));
            }))
            return false;
        if (!fact(value, "quality", out.quality, [this](const Json &v, auto &qualityOut) {
                return array(v, qualityOut, [this](const Json &row, auto &rendition) { return readRendition(row, rendition); }, 32);
            }))
            return false;
        if (const Json *ids = jsonqt::findField(value, "identifiers")) {
            if (!identifiers(*ids, out.identifiers)) return false;
        }
        return true;
    }

    bool artist(const Json &value, Source &out, ReportedScope inherited)
    {
        if (!value.is_object()) return false;
        const Json *scope = jsonqt::findField(value, "scope");
        out.reportedScope = scope == nullptr ? inherited : reportedScope(scope);
        return (scope == nullptr || scope->is_null() || (scope->is_string() && bounded(jsonqt::qstrVal(*scope), tokenBytes)))
            && readRef(value, out.ref, true) && compatible(out.ref, SubjectKind::Artist);
    }

    bool credit(const Json &value, Credit &out, ReportedScope inherited)
    {
        if (!value.is_object()) return false;
        return optional(value, "artist", out.artist, [this, inherited](const Json &v, auto &source) { return artist(v, source, inherited); })
            && fieldText(value, "name", out.name) && !out.name.isEmpty()
            && optional(value, "join", out.join, [this](const Json &v, auto &join) { return text(v, join); });
    }

    bool contributorRole(const Json &value, Role &out)
    {
        if (!value.is_object()) return false;
        static const QSet<QString> vocabulary{
            u"main-artist"_s, u"featured-artist"_s, u"performer"_s, u"composer"_s, u"lyricist"_s,
            u"writer"_s, u"arranger"_s, u"conductor"_s, u"producer"_s, u"engineer"_s, u"mixer"_s,
            u"mastering"_s, u"remixer"_s,
        };
        return optional(value, "role", out.role, [this](const Json &v, auto &role) {
                return text(v, role, tokenBytes) && vocabulary.contains(role);
            })
            && optional(value, "text", out.text, [this](const Json &v, auto &name) { return text(v, name); })
            && (out.role || (out.text && !out.text->isEmpty()));
    }

    bool contributor(const Json &value, Contributor &out, ReportedScope inherited)
    {
        if (!value.is_object()) return false;
        const Json *rolesVal = jsonqt::findField(value, "roles");
        return fieldText(value, "name", out.name) && !out.name.isEmpty()
            && optional(value, "artist", out.artist, [this, inherited](const Json &v, auto &source) { return artist(v, source, inherited); })
            && rolesVal && array(*rolesVal, out.roles, [this](const Json &v, auto &role) { return contributorRole(v, role); }, 16)
            && !out.roles.isEmpty();
    }

    bool replayGain(const Json &value, ReplayGain &out)
    {
        if (!value.is_object()) return false;
        return fieldText(value, "gain_db", out.gainDb, tokenBytes) && matchesDecimal(out.gainDb)
            && fieldText(value, "peak", out.peak, tokenBytes) && !out.peak.startsWith(u'-') && matchesDecimal(out.peak);
    }

    bool alternate(const Json &value, Alternate &out)
    {
        if (!value.is_object()) return false;
        const auto kind = jsonqt::qstr(value, "kind");
        if (kind == "alias"_L1) out.kind = Alternate::Kind::Alias;
        else if (kind == "sort"_L1) out.kind = Alternate::Kind::Sort;
        else if (kind == "transliteration"_L1) out.kind = Alternate::Kind::Transliteration;
        else return false;
        return fieldText(value, "text", out.text) && !out.text.isEmpty()
            && optional(value, "locale", out.locale, [this](const Json &v, auto &tag) {
                return text(v, tag, tokenBytes) && matchesLocale(tag);
            })
            && optional(value, "script", out.script, [this](const Json &v, auto &tag) { return code(v, tag, "script"_L1); });
    }

    bool code(const Json &value, QString &out, QLatin1StringView field)
    {
        if (!text(value, out, 4)) return false;
        if (field == "country"_L1) {
            return out.size() == 2 && isUpperAlpha(out[0].unicode()) && isUpperAlpha(out[1].unicode());
        }
        if (field == "language"_L1) {
            return out.size() == 3 && isLowerAlpha(out[0].unicode())
                && isLowerAlpha(out[1].unicode()) && isLowerAlpha(out[2].unicode());
        }
        return out.size() == 4 && isUpperAlpha(out[0].unicode())
            && isLowerAlpha(out[1].unicode()) && isLowerAlpha(out[2].unicode()) && isLowerAlpha(out[3].unicode());
    }

    bool date(const Json &value, QString &out)
    {
        return text(value, out, 10) && matchesPartialIsoDate(out);
    }

    bool identifiers(const Json &value, QVector<QString> &out)
    {
        if (!array(value, out, [this](const Json &v, auto &id) { return text(v, id, keyBytes); })) return false;
        QByteArray previous;
        for (const auto &id : out) {
            auto spelling = id.toUtf8();
            const auto colon = spelling.indexOf(':');
            if (colon <= 0 || colon == spelling.size() - 1 || (!previous.isEmpty() && previous >= spelling))
                return false;
            // Draft 4 retains malformed standard values as observations. A
            // standard code with a canonical spelling must use that spelling.
            const auto canonical = muzaiten::musicdata::normalizeIdentifier(
                std::string_view(spelling.constData(), static_cast<size_t>(spelling.size())), false);
            if (canonical && QByteArrayView(canonical->data(), static_cast<qsizetype>(canonical->size())) != spelling)
                return false;
            previous = std::move(spelling);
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
            QSet<QString> seen;
            for (const auto &element : list) {
                if (element.isEmpty() || seen.contains(element)) return false;
                seen.insert(element);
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
            && accept("country", out.country, [this](const Json &v, auto &s) { return code(v, s, "country"_L1); })
            && accept("language", out.language, [this](const Json &v, auto &s) { return code(v, s, "language"_L1); })
            && accept("script", out.script, [this](const Json &v, auto &s) { return code(v, s, "script"_L1); })
            && accept("medium_format", out.mediumFormat, [this](const Json &v, auto &s) { return text(v, s) && !s.isEmpty(); })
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
            quint64 size = 0;
            if (!number(v, size) || size == 0 || size > 32768) return false;
            pixels = static_cast<int>(size);
            return true;
        };
        out.provisional = jsonqt::boolField(value, "provisional", false);
        return fieldText(value, "ref", out.ref, keyBytes) && !out.ref.isEmpty()
            && optional(value, "sha256", out.sha256, [this](const Json &v, auto &bytes) {
                if (!v.is_string()) return false;
                const auto hash = jsonqt::qstrVal(v);
                if (!matchesHex64(hash) || !charge(64)) return false;
                bytes = QByteArray::fromHex(hash.toLatin1());
                return true;
            })
            && optional(value, "w", out.width, dimension) && optional(value, "h", out.height, dimension);
    }

    bool readReleaseSummary(const Json &value, ReleaseSummary &out)
    {
        if (!value.is_object()) return false;
        if (!fieldText(value, "title", out.title) || out.title.isEmpty()) return false;
        return optional(value, "ref", out.ref, [this](const Json &v, auto &ref) {
            return readRef(v, ref) && compatible(ref, SubjectKind::Release);
        });
    }

    bool readOptionalLikeStatus(const Json &obj, QString &out)
    {
        const Json *value = jsonqt::findField(obj, "like_status");
        if (!value || value->is_null()) return true;
        QString s;
        if (!text(*value, s, tokenBytes)) return false;
        if (s != "like"_L1 && s != "dislike"_L1 && s != "indifferent"_L1) return false;
        out = std::move(s);
        return true;
    }
};

class PresentationReader {
public:
    explicit PresentationReader(qsizetype actionItems, qsizetype listItems = -1)
        : actionItemCount(actionItems), listItemCount(listItems >= 0 ? listItems : actionItems) {}

    bool read(const Json &value, QVector<Component> &out, int depth = 1)
    {
        if (!value.is_array() || depth > 4) return false;
        if (static_cast<qsizetype>(value.size()) > 64 - components) return false;
        for (const auto &entry : value) {
            if (!entry.is_object() || ++components > 64) return false;
            Component component;
            bool omit = false;
            if (!readComponent(entry, component, depth, omit)) return false;
            if (!omit) out.append(std::move(component));
        }
        return true;
    }

    qsizetype bytes() const { return components * qsizetype(sizeof(Component)) + textSize + std::max(actionItemCount, listItemCount) * qsizetype(sizeof(int)); }

private:
    const qsizetype actionItemCount;
    const qsizetype listItemCount;
    qsizetype components = 0, textSize = 0;
    int actions = 0;
    QSet<int> usedRows;

    bool text(const Json &value, QString &out, qsizetype limit = 1024)
    {
        if (!value.is_string()) return false;
        out = jsonqt::qstrVal(value);
        textSize += out.size() * 2;
        return !out.trimmed().isEmpty() && bounded(out, limit) && textSize <= 16 * 1024;
    }

    bool fieldText(const Json &object, std::string_view key, QString &out, qsizetype limit = 1024)
    {
        const Json *val = jsonqt::findField(object, key);
        return val && text(*val, out, limit);
    }

    bool rows(const Json &value, QVector<int> &out)
    {
        if (!value.is_array()) return false;
        if (static_cast<qsizetype>(value.size()) > listItemCount - usedRows.size()) return false;
        for (const auto &entry : value) {
            const auto row = muzaiten::native::getInt64(entry).value_or(-1);
            if (row < 0 || row >= listItemCount || usedRows.contains(int(row))) return false;
            usedRows.insert(int(row));
            out.append(int(row));
        }
        return true;
    }

    bool action(const Json &object, Component &out)
    {
        if (++actions > 16 || !fieldText(object, "label", out.text, 160)) return false;
        const Json *verb = jsonqt::findField(object, "action");
        if (!verb || !verb->is_string() || !bounded(jsonqt::qstrVal(*verb), tokenBytes)) return false;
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
        const Json *subjectVal = jsonqt::findField(object, "subject");
        if (!subjectVal || !subjectVal->is_object() || subjectVal->size() != 1) return false;
        const auto row = muzaiten::native::getInt64(*subjectVal, "row", -1);
        if (row < 0 || row >= actionItemCount) return false;
        out.actionRow = int(row);
        if (out.action == Rate) {
            const Json *rating = jsonqt::findField(object, "value");
            if (!rating) return false;
            const auto score = muzaiten::native::getInt64(*rating).value_or(-1);
            if (!rating->is_null() && (score < 0 || score > 100)) return false;
            out.rating = int(score);
        }
        if (out.action == Prefer) {
            out.preference = jsonqt::qstr(object, "value");
            if (out.preference != "like"_L1 && out.preference != "dislike"_L1 && out.preference != "clear"_L1) return false;
        }
        return true;
    }

    bool header(const Json &object, Component &out)
    {
        if (!fieldText(object, "title", out.text)) return false;
        if (object.contains("subtitle") && !fieldText(object, "subtitle", out.subtitle)) return false;
        const Json *cover = jsonqt::findField(object, "cover");
        if (object.contains("artwork") || (cover && !cover->is_boolean())) return false;
        const Json *subjectVal = jsonqt::findField(object, "subject");
        if (!subjectVal) return cover == nullptr;
        if (!subjectVal->is_object() || subjectVal->size() != 1) return false;
        const auto row = muzaiten::native::getInt64(*subjectVal, "row", -1);
        if (row < 0 || row >= actionItemCount) return false;
        out.subject = Component::HeaderSubject{int(row), cover ? cover->get<bool>() : false};
        return true;
    }

    bool readComponent(const Json &object, Component &out, int depth, bool &omit)
    {
        using enum Component::Kind;
        const Json *type = jsonqt::findField(object, "type");
        if (!type || !type->is_string() || !bounded(jsonqt::qstrVal(*type), tokenBytes)) return false;
        const auto &typeStr = type->get_ref<const std::string &>();
        if (typeStr == "group") {
            out.kind = Group;
            const Json *comps = jsonqt::findField(object, "components");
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
            const Json *rowsVal = jsonqt::findField(object, "rows");
            return rowsVal && rows(*rowsVal, out.rows);
        }
        if (typeStr == "action") {
            out.kind = Action;
            return action(object, out);
        }
        const Json *required = jsonqt::findField(object, "required");
        if (!required || !required->is_boolean() || required->get<bool>() != false) return false;
        const Json *fallback = jsonqt::findField(object, "fallback");
        omit = !fallback || fallback->is_null();
        return omit || text(*fallback, out.text);
    }
};
}

std::optional<CatalogueInvocation> invocation(const Json &value)
{
    if (!value.is_object()) return {};
    CatalogueInvocation result;
    result.outcome = jsonqt::qstr(value, "outcome");
    if (result.outcome != "message"_L1 && result.outcome != "enqueue"_L1
        && result.outcome != "play-next"_L1 && result.outcome != "play-now"_L1) return {};
    const Json *fields = jsonqt::findField(value, "fields");
    if (value.size() != (fields == nullptr ? 1u : 2u)
        || (fields != nullptr && (!fields->is_array() || fields->size() > 8))) return {};
    QSet<QString> used;
    if (fields) {
        for (const auto &entry : *fields) {
            if (!entry.is_object() || entry.size() != 3) return {};
            const auto name = jsonqt::qstr(entry, "id");
            const auto label = jsonqt::qstr(entry, "label");
            if (jsonqt::qstr(entry, "kind") != "text"_L1 || !matchesIdPattern(name)
                || used.contains(name) || label.trimmed().isEmpty() || !bounded(label, 160)
                || label.contains(u'\n') || label.contains(u'\r')) return {};
            used.insert(name);
            result.fields.append({name, label});
        }
    }
    return result;
}

bool validActionInput(const CatalogueInvocation &form, const Json &input)
{
    return input.is_object()
        && static_cast<qsizetype>(input.size()) == form.fields.size()
        && std::ranges::all_of(form.fields, [&](const auto &field) {
            const Json *value = jsonqt::findField(input, jsonqt::jstr(field.id));
            if (!value || !value->is_string()) return false;
            const auto text = jsonqt::qstrVal(*value);
            return bounded(text, 1024) && !text.contains(u'\n') && !text.contains(u'\r');
        });
}

std::optional<Request> encode(const Query &query, const ExtensionConnectionRef &connection)
{
    return std::visit([&](const auto &input) -> std::optional<Request> {
        using T = std::decay_t<decltype(input)>;
        auto params = connection.toJson();
        if constexpr (std::is_same_v<T, Detail>) {
            if (!validRef(input.ref) || !compatible(input.ref, input.kind)) return {};
            params["ref"] = Json{{"service", jsonqt::jstr(input.ref.service)},
                                 {"item", jsonqt::jstr(input.ref.item)},
                                 {"key", jsonqt::jstr(input.ref.key)}};
            if (input.limit > 0) params["limit"] = std::clamp(input.limit, 1, 200);
            if (input.refresh && input.cursor.isEmpty()) params["refresh"] = true;
            return Request{u"catalogue.detail"_s, std::move(params)};
        } else if constexpr (std::is_same_v<T, Browse>) {
            if (input.destination.isEmpty() || !safeText(input.destination, keyBytes)) return {};
            params["destination"] = jsonqt::jstr(input.destination);
            return Request{u"catalogue.page"_s, std::move(params)};
        } else {
            if (!bounded(input.query, textBytes)) return {};
            params["query"] = jsonqt::jstr(input.query);
            return Request{u"catalogue.search"_s, std::move(params)};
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
    if (const Json *kind = jsonqt::findField(response, "collection_kind"); kind && !kind->is_null()) {
        result.collectionKind = jsonqt::qstrVal(*kind);
        if (result.collectionKind != "finite"_L1 && result.collectionKind != "generated"_L1
            && result.collectionKind != "unknown"_L1) return {};
    }
    const Json *dynamic = jsonqt::findField(response, "is_dynamic");
    if (dynamic && !dynamic->is_null() && !dynamic->is_boolean()) return {};
    if (dynamic && dynamic->is_boolean() && dynamic->get<bool>()) result.collectionKind = u"generated"_s;
    if (const Json *ordering = jsonqt::findField(response, "ordering"); ordering && !ordering->is_null()) {
        result.ordering = jsonqt::qstrVal(*ordering);
        if (!safeText(result.ordering, tokenBytes) || !matchesItemPattern(result.ordering)) return {};
    }
    if (const auto *detail = std::get_if<Detail>(&query)) {
        auto &item = result.content.emplace<Item>();
        const Json *itemVal = jsonqt::findField(response, "item");
        if (!itemVal || !reader.readItem(*itemVal, item)
            || item.source.ref != detail->ref || item.kind != detail->kind) return {};
        if (const Json *itemsVal = jsonqt::findField(response, "items");
            itemsVal && !reader.items(*itemsVal, result.detailItems))
            return {};
        if (const Json *nextVal = jsonqt::findField(response, "next");
            nextVal && !reader.next(*nextVal, result.next))
            return {};
        if (const Json *total = jsonqt::findField(response, "total_count"); total && !total->is_null()) {
            const auto count = muzaiten::native::getInt64(*total);
            if (!total->is_number() || !count || *count < 0 || *count > 1000000) return {};
            result.detailTotalCount = static_cast<int>(*count);
        }
        result.detailDynamic = result.collectionKind == "generated"_L1;
    } else {
        auto &page = result.content.emplace<Page>();
        const Json *itemsVal = jsonqt::findField(response, "items");
        const Json *nextVal = jsonqt::findField(response, "next");
        if (response.contains("item") || !itemsVal || !reader.items(*itemsVal, page.items)
            || !nextVal || !reader.next(*nextVal, result.next))
            return {};
        if (const Json *total = jsonqt::findField(response, "total_count"); total && total->is_number()) {
            const auto count = muzaiten::native::getInt64(*total);
            if (count && *count >= 0 && *count <= 1000000) {
                page.totalCount = static_cast<int>(*count);
            }
        }
    }
    result.retainedBytes = reader.bytes() + 2 * (result.ordering.size() + result.collectionKind.size());
    if (result.retainedBytes > resultBytes) return {};
    if (const Json *presentation = jsonqt::findField(response, "presentation")) {
        auto &layout = result.presentation;
        const auto *page = std::get_if<Page>(&result.content);
        PresentationReader layoutReader(page ? page->items.size() : 1,
                                        page ? page->items.size() : result.detailItems.size());
        const Json *pmVersion = presentation->is_object() ? jsonqt::findField(*presentation, "pm_version") : nullptr;
        const Json *components = presentation->is_object() ? jsonqt::findField(*presentation, "components") : nullptr;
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

void Pagination::forkQueue(const QVector<Item> &items)
{
    if (items.size() != rows || collectionKind == "generated"_L1) return;
    queuePrefix.emplace().reserve(rows);
    for (const auto &item : items) queuePrefix->append({item.source.ref, item.occurrenceKey});
}

void Pagination::seedQueue(const Json &items, const ExtensionServiceItem &playable)
{
    if (!items.is_array() || items.empty() || static_cast<qsizetype>(items.size()) > maxRows) return;
    QVector<Member> prefix;
    QHash<QString, Reference> keys;
    for (const auto &entry : items) {
        if (!entry.is_object()) return;
        const Json *keyVal = jsonqt::findField(entry, "occurrence_key");
        const Json *serviceVal = jsonqt::findField(entry, "service");
        Reference ref{playable.service, playable.item, muzaiten::native::getString(entry, "item")};
        const QString keyStr = keyVal ? jsonqt::qstrVal(*keyVal) : QString{};
        if (!validRef(ref)
            || (serviceVal && (!serviceVal->is_string() || serviceVal->get_ref<const std::string &>() != ref.service))
            || (keyVal && (!keyVal->is_string() || keyStr.isEmpty() || !safeText(keyStr, keyBytes)
                           || keys.contains(keyStr)))) return;
        if (keyVal && keyVal->is_string()) keys.insert(keyStr, ref);
        prefix.append({std::move(ref), keyStr});
    }
    collectionKind = u"finite"_s;
    rows = prefix.size();
    occurrences = std::move(keys);
    queuePrefix = std::move(prefix);
}

bool Pagination::canRestart() const
{
    return collectionKind == "finite"_L1 && queuePrefix && rows > 0 && queuePrefix->size() == rows;
}

QString Pagination::accept(Decoded &page)
{
    if (!page.next.isEmpty() && cursors.contains(page.next)) return u"stale_cursor"_s;
    if (!page.next.isEmpty() && cursors.size() >= maxRows) return u"catalogue_limit"_s;
    if (!page.ordering.isEmpty() && !ordering.isEmpty() && ordering != page.ordering)
        return u"stale_cursor"_s;
    if (collectionKind != "unknown"_L1 && page.collectionKind != "unknown"_L1
        && collectionKind != page.collectionKind) return u"stale_cursor"_s;

    auto *listing = std::get_if<Page>(&page.content);
    auto &items = listing ? listing->items : page.detailItems;
    auto &count = listing ? listing->totalCount : page.detailTotalCount;
    QHash<QString, Reference> additions;
    QVector<qsizetype> overlaps;
    for (qsizetype i = 0; i < items.size(); ++i) {
        const auto &item = items.at(i);
        const auto &key = item.occurrenceKey;
        if (key.isEmpty()) continue;
        const auto &scope = occurrences.contains(key) ? occurrences : additions;
        if (const auto previous = scope.constFind(key); previous != scope.cend()) {
            if (*previous != item.source.ref) return u"invalid_catalogue_reply"_s;
            overlaps.append(i);
        } else {
            additions.insert(key, item.source.ref);
        }
    }
    if (rows + items.size() - overlaps.size() > maxRows) return u"catalogue_limit"_s;
    if (!overlaps.isEmpty()) {
        // A presentation indexes the original wire rows. Never retarget its actions.
        while (!overlaps.isEmpty()) items.removeAt(overlaps.takeLast());
        page.presentation = {Presentation::Mode::Fallback, {}};
    }
    rows += items.size();
    if (queuePrefix) {
        for (const auto &item : std::as_const(items))
            queuePrefix->append({item.source.ref, item.occurrenceKey});
    }
    occurrences.insert(additions);
    if (!page.next.isEmpty()) cursors.insert(page.next);
    if (count) total = count;
    if (total && *total < rows) total.reset();
    count = total;
    if (page.collectionKind != "unknown"_L1) collectionKind = page.collectionKind;
    if (!page.ordering.isEmpty()) ordering = page.ordering;
    page.collectionKind = collectionKind;
    page.ordering = ordering;
    page.detailDynamic = !listing && collectionKind == "generated"_L1;
    return {};
}

QueueReplay::Step QueueReplay::advance(const Pagination &source, Decoded &page)
{
    const auto start = fresh.rows;
    if (!fresh.queuePrefix) fresh.queuePrefix.emplace();
    if (!source.canRestart() || !fresh.accept(page).isEmpty() || page.collectionKind != "finite"_L1
        || (!source.ordering.isEmpty() && source.ordering != page.ordering)) return Step::Reject;

    const auto end = std::min(fresh.rows, source.rows);
    for (auto i = start; i < end; ++i) {
        if (fresh.queuePrefix->at(i) != source.queuePrefix->at(i)) return Step::Reject;
    }
    if (fresh.rows < source.rows && page.next.isEmpty()) return Step::Reject;
    if (fresh.rows <= source.rows && !page.next.isEmpty()) {
        if (fresh.rows == start || fresh.cursors.size() >= maxPages) return Step::Reject;
        return Step::More;
    }

    // A fresh page may straddle the old boundary. Expose only its unseen suffix.
    if (end > start) {
        auto *listing = std::get_if<Page>(&page.content);
        auto &items = listing ? listing->items : page.detailItems;
        items.remove(0, end - start);
        page.presentation = {Presentation::Mode::Fallback, {}};
    }
    return Step::Deliver;
}
}

namespace ExtensionCatalogue {
std::optional<Track> projectTrackFromItem(
    const QString &extensionId,
    const QString &connectionId,
    const ServiceRoutingTable *routing,
    const Item &item,
    bool requireDeliverable)
{
    if (extensionId.isEmpty() || !item.isTrackLike() || item.isBatchWrapper())
        return std::nullopt;
    if (requireDeliverable && !item.isDeliverable())
        return std::nullopt;
    const std::string extIdStd = extensionId.toStdString();
    const std::string connIdStd = connectionId.toStdString();
    const std::string deliveryKey = item.listing ? item.listing->source.ref.key : item.source.ref.key;
    if (deliveryKey.empty())
        return std::nullopt;
    const std::string uri = MediaRef{extIdStd, deliveryKey}.toUri();
    if (uri.empty())
        return std::nullopt;

    Track track;
    track.path = uri;
    QStringList declaredServices;
    if (routing) {
        for (const auto &svc : routing->declaredServices(extIdStd))
            declaredServices.append(QString::fromStdString(svc));
    }
    const bool publicListing = routing
        && item.listing
        && isEffectivePublicCatalogueSource(*routing, extIdStd, item.source, item.listing->source.ref.service)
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
    } else if (!connIdStd.empty() && connIdStd != extensionOwnerAccountToken) {
        track.extensionConnectionId = connIdStd;
    }

    if (const auto *title = std::get_if<QString>(&item.fields.title))
        track.title = title->toStdString();
    if (track.title.empty()) {
        if (const auto *name = std::get_if<QString>(&item.fields.name))
            track.title = name->toStdString();
    }
    TrackEntityReferences entities{extIdStd, {}, {}, {}};
    if (const auto *credits = std::get_if<QVector<Credit>>(&item.fields.credits)) {
        for (const auto &credit : *credits) {
            track.artistName += credit.name.toStdString() + (credit.join ? credit.join->toStdString() : std::string{});
            if (credit.artist && Wire::validRef(credit.artist->ref)
                && (!publicListing || (routing
                    && isEffectivePublicCatalogueSource(*routing, extIdStd, *credit.artist)
                    && isPublicCatalogueArtist(declaredServices, *credit.artist)))) {
                entities.artists.push_back(credit.artist->ref);
                entities.artistNames.push_back(credit.name.toStdString());
                if (track.extensionArtistKey.empty() && !credit.artist->ref.key.starts_with("name-"))
                    track.extensionArtistKey = credit.artist->ref.key;
            }
        }
    }
    if (const auto *ids = std::get_if<QVector<QString>>(&item.fields.identifiers)) {
        for (const QString &raw : *ids) {
            if (!raw.startsWith(QLatin1String("isrc:"), Qt::CaseInsensitive))
                continue;
            const auto normalized = muzaiten::musicdata::normalizeIdentifier(raw.toStdString(), false);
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
        track.albumTitle = item.release->title.toStdString();
        if (item.release->ref && !item.release->ref->key.empty()) {
            const bool allowAlbumKey = !publicListing
                || (routing
                    && effectiveExtensionScope(*routing, extIdStd, ReportedScope::Public, *item.release->ref)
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
    if (!item.likeStatus.isEmpty()) track.extensionLikeStatus = item.likeStatus.toStdString();
    if (const auto *released = std::get_if<QString>(&item.fields.released)) track.date = released->toStdString();
    if (const auto *duration = std::get_if<quint64>(&item.fields.durationMs))
        track.durationMs = static_cast<std::int64_t>(*duration);
    if (item.artwork) {
        track.extensionArtworkRef = item.artwork->ref.toStdString();
        if (item.artwork->sha256)
            track.extensionArtworkSha256 = item.artwork->sha256->toHex().toStdString();
        track.extensionArtworkWidth = item.artwork->width.value_or(0);
        track.extensionArtworkHeight = item.artwork->height.value_or(0);
        track.extensionArtworkProvisional = item.artwork->provisional;
    }
    return track;
}
}
