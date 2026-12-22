#include "extensions/ExtensionCatalogueWire.h"
#include "core/MediaRef.h"
#include "extensions/CatalogueObservation.h"
#include "extensions/ServiceRouting.h"
#include "musicdata/ReaderRules.h"

#include <QJsonArray>
#include <QSet>
#include <algorithm>
#include <chrono>
#include <type_traits>

using namespace Qt::StringLiterals;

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
    if (ref.item == "release-group"_L1) return kind == SubjectKind::ReleaseGroup;
    const auto *wellKnown = subject(ref.item);
    return !wellKnown || wellKnown->kind == kind;
}

bool compatibleListingItem(const Reference &ref)
{
    if (ref.item == "release-group"_L1) return false;
    const auto *wellKnown = subject(ref.item);
    return !wellKnown || wellKnown->kind == SubjectKind::Track || wellKnown->kind == SubjectKind::Recording;
}

bool validRef(const Reference &ref)
{
    return safeText(ref.service, tokenBytes) && matchesServicePattern(ref.service)
        && safeText(ref.item, tokenBytes) && matchesItemPattern(ref.item)
        && !ref.key.isEmpty() && safeText(ref.key, keyBytes);
}

bool shallow(const QJsonValue &value, int remaining)
{
    if (!value.isArray() && !value.isObject()) return true;
    if (remaining == 0) return false;
    if (value.isArray()) {
        const auto array = value.toArray();
        return std::ranges::all_of(array, [remaining](const auto &child) { return shallow(child, remaining - 1); });
    }
    const auto object = value.toObject();
    return std::ranges::all_of(object, [remaining](const auto &child) { return shallow(child, remaining - 1); });
}

std::optional<PrivacyClass> withholding(const QJsonObject &object)
{
    if (object.size() != 1) return {};
    const auto category = object.value("$withheld"_L1).toString();
    if (category == "public"_L1) return PrivacyClass::Public;
    if (category == "personal"_L1) return PrivacyClass::Personal;
    if (category == "private"_L1) return PrivacyClass::Private;
    if (category == "unclassified"_L1) return PrivacyClass::Unclassified;
    return {};
}

ReportedScope reportedScope(const QJsonValue &value)
{
    if (value == "public"_L1) return ReportedScope::Public;
    if (value == "account"_L1) return ReportedScope::Account;
    return ReportedScope::Unspecified;
}

class Reader {
public:
    qsizetype bytes() const { return used; }

    bool items(const QJsonValue &value, QVector<Item> &out)
    {
        return array(value, out, [this](auto v, auto &item) { return readItem(v, item); }, pageLimit);
    }

    bool readItem(const QJsonValue &value, Item &item)
    {
        if (!value.isObject()) return false;
        const auto obj = value.toObject();
        const auto *kind = subject(obj.value("subject_kind"_L1).toString());
        if (!kind || !readRef(obj.value("ref"_L1), item.source.ref)
            || !compatible(item.source.ref, kind->kind)) return false;
        item.kind = kind->kind;
        const auto scope = obj.value("scope"_L1);
        if (!scope.isUndefined() && !scope.isNull()
            && (!scope.isString() || !bounded(scope.toString(), tokenBytes))) return false;
        item.source.reportedScope = reportedScope(scope);
        const auto occurrence = obj.value("occurrence_key"_L1);
        if (!occurrence.isUndefined() && !occurrence.isNull()
            && (!text(occurrence, item.occurrenceKey, keyBytes) || item.occurrenceKey.isEmpty())) return false;
        const auto date = obj.value("added_at_ms"_L1);
        if (!date.isUndefined() && !date.isNull()) {
            const auto ms = date.toInteger(-1);
            if (ms <= 0 || ms > extensionSafeInteger) return false;
            item.addedAtMs = ms;
        }
        return metadata(obj.value("fields"_L1), *kind, item.source.reportedScope, item.fields)
            && fact(obj, "supplier"_L1, item.supplier, [this](auto v, auto &out) { return text(v, out) && !out.isEmpty(); })
            && optional(obj, "listing"_L1, item.listing, [this, k = kind->kind, s = item.source.reportedScope](auto v, auto &out) {
                return readListing(v, k, s, out);
            })
            && optional(obj, "artwork"_L1, item.artwork, [this](auto v, auto &out) { return readArtwork(v, out); })
            && optional(obj, "release"_L1, item.release, [this](auto v, auto &out) { return readReleaseSummary(v, out); })
            && optional(obj, "track_number"_L1, item.trackNumber, [](auto v, int &num) {
                quint64 n = 0;
                if (!number(v, n) || n == 0 || n > 9999) return false;
                num = static_cast<int>(n);
                return true;
            })
            && optional(obj, "disc_number"_L1, item.discNumber, [](auto v, int &num) {
                quint64 n = 0;
                if (!number(v, n) || n == 0 || n > 999) return false;
                num = static_cast<int>(n);
                return true;
            })
            && optional(obj, "editable"_L1, item.editable, [](auto v, bool &b) {
                if (!v.isBool()) return false;
                b = v.toBool();
                return true;
            })
            && readOptionalLikeStatus(obj, item.likeStatus);
    }

    bool next(const QJsonValue &value, QString &out)
    {
        if (value.isNull()) return true;
        out = value.toString();
        return !out.isEmpty() && bounded(out, cursorBytes) && charge(out.size() * 2 + 32);
    }

private:
    qsizetype used = sizeof(Result);
    bool charge(qsizetype bytes)
    {
        used += bytes;
        return used <= resultBytes;
    }

    bool text(const QJsonValue &value, QString &out, qsizetype limit = textBytes)
    {
        if (!value.isString()) return false;
        out = value.toString();
        return safeText(out, limit) && charge(out.size() * 2 + 32);
    }

    static bool number(const QJsonValue &value, quint64 &out)
    {
        const qint64 integer = value.toInteger(-1);
        if (integer < 0 || integer > extensionSafeInteger) return false;
        out = static_cast<quint64>(integer);
        return true;
    }

    template<typename T, typename Parse>
    bool array(const QJsonValue &value, QVector<T> &out, Parse parse, qsizetype limit = listLimit)
    {
        if (!value.isArray()) return false;
        const auto values = value.toArray();
        if (values.size() > limit || !charge(values.size() * static_cast<qsizetype>(sizeof(T)) + 32)) return false;
        out.reserve(values.size());
        for (const auto &child : values) {
            T element{};
            if (!parse(child, element)) return false;
            out.append(std::move(element));
        }
        return true;
    }

    template<typename T, typename Parse>
    static bool optional(const QJsonObject &object, QLatin1StringView key, std::optional<T> &out, Parse parse)
    {
        const auto value = object.value(key);
        return value.isUndefined() || parse(value, out.emplace());
    }

    template<typename T, typename Parse>
    static bool fact(const QJsonObject &object, QLatin1StringView key, Fact<T> &out, Parse parse)
    {
        const auto value = object.value(key);
        if (value.isUndefined()) return true;
        if (value.isNull()) { out = Null{}; return true; }
        if (auto category = withholding(value.toObject())) { out = *category; return true; }
        return parse(value, out.template emplace<T>());
    }

    bool readRef(const QJsonValue &value, Reference &ref, bool scoped = false)
    {
        if (!value.isObject()) return false;
        const auto obj = value.toObject();
        return obj.size() == 3 + (scoped && obj.contains("scope"_L1))
            && text(obj.value("service"_L1), ref.service, tokenBytes) && text(obj.value("item"_L1), ref.item, tokenBytes)
            && text(obj.value("key"_L1), ref.key, keyBytes) && validRef(ref);
    }

    bool readListing(const QJsonValue &value, SubjectKind subjectKind, ReportedScope inherited, Listing &out)
    {
        if (subjectKind != SubjectKind::Track && subjectKind != SubjectKind::Recording) return false;
        if (!value.isObject() || !charge(sizeof(Listing))) return false;
        const auto obj = value.toObject();
        if (!text(obj.value("service"_L1), out.source.ref.service, tokenBytes)
            || !text(obj.value("item"_L1), out.source.ref.item, tokenBytes)
            || !text(obj.value("key"_L1), out.source.ref.key, keyBytes)
            || !validRef(out.source.ref) || !compatibleListingItem(out.source.ref))
            return false;
        const auto scope = obj.value("scope"_L1);
        if (!scope.isUndefined() && !scope.isNull()
            && (!scope.isString() || !bounded(scope.toString(), tokenBytes)))
            return false;
        out.source.reportedScope = scope.isUndefined() ? inherited : reportedScope(scope);
        const auto playable = obj.value("playable"_L1);
        if (playable.isBool())
            out.playable = playable.toBool() ? Playability::Playable : Playability::Unplayable;
        else if (!playable.isUndefined() && !playable.isNull())
            return false;
        if (!fact(obj, "form"_L1, out.form, [this](auto v, auto &formOut) {
                return text(v, formOut, tokenBytes) && (formOut == "audio-track"_L1 || formOut == "official-video"_L1
                    || formOut == "user-upload"_L1 || matchesFormPattern(formOut));
            }))
            return false;
        if (!fact(obj, "quality"_L1, out.quality, [this](auto v, auto &qualityOut) {
                return array(v, qualityOut, [this](auto row, auto &rendition) { return readRendition(row, rendition); }, 32);
            }))
            return false;
        if (const auto ids = obj.value("identifiers"_L1); !ids.isUndefined()) {
            if (!identifiers(ids, out.identifiers)) return false;
        }
        return true;
    }

    bool artist(const QJsonValue &value, Source &out, ReportedScope inherited)
    {
        if (!value.isObject()) return false;
        const auto scope = value.toObject().value("scope"_L1);
        out.reportedScope = scope.isUndefined() ? inherited : reportedScope(scope);
        return (scope.isUndefined() || scope.isNull() || (scope.isString() && bounded(scope.toString(), tokenBytes)))
            && readRef(value, out.ref, true) && compatible(out.ref, SubjectKind::Artist);
    }

    bool credit(const QJsonValue &value, Credit &out, ReportedScope inherited)
    {
        if (!value.isObject()) return false;
        const auto obj = value.toObject();
        return optional(obj, "artist"_L1, out.artist, [this, inherited](auto v, auto &source) { return artist(v, source, inherited); })
            && text(obj.value("name"_L1), out.name) && !out.name.isEmpty()
            && optional(obj, "join"_L1, out.join, [this](auto v, auto &join) { return text(v, join); });
    }

    bool contributorRole(const QJsonValue &value, Role &out)
    {
        static const QSet<QString> vocabulary{
            u"main-artist"_s, u"featured-artist"_s, u"performer"_s, u"composer"_s, u"lyricist"_s,
            u"writer"_s, u"arranger"_s, u"conductor"_s, u"producer"_s, u"engineer"_s, u"mixer"_s,
            u"mastering"_s, u"remixer"_s,
        };
        const auto obj = value.toObject();
        return optional(obj, "role"_L1, out.role, [this](auto v, auto &role) {
                return text(v, role, tokenBytes) && vocabulary.contains(role);
            })
            && optional(obj, "text"_L1, out.text, [this](auto v, auto &name) { return text(v, name); })
            && (out.role || (out.text && !out.text->isEmpty()));
    }

    bool contributor(const QJsonValue &value, Contributor &out, ReportedScope inherited)
    {
        if (!value.isObject()) return false;
        const auto obj = value.toObject();
        return text(obj.value("name"_L1), out.name) && !out.name.isEmpty()
            && optional(obj, "artist"_L1, out.artist, [this, inherited](auto v, auto &source) { return artist(v, source, inherited); })
            && array(obj.value("roles"_L1), out.roles, [this](auto v, auto &role) { return contributorRole(v, role); }, 16)
            && !out.roles.isEmpty();
    }

    bool replayGain(const QJsonValue &value, ReplayGain &out)
    {
        const auto obj = value.toObject();
        return text(obj.value("gain_db"_L1), out.gainDb, tokenBytes) && matchesDecimal(out.gainDb)
            && text(obj.value("peak"_L1), out.peak, tokenBytes) && !out.peak.startsWith(u'-') && matchesDecimal(out.peak);
    }

    bool alternate(const QJsonValue &value, Alternate &out)
    {
        const auto obj = value.toObject();
        const auto kind = obj.value("kind"_L1).toString();
        if (kind == "alias"_L1) out.kind = Alternate::Kind::Alias;
        else if (kind == "sort"_L1) out.kind = Alternate::Kind::Sort;
        else if (kind == "transliteration"_L1) out.kind = Alternate::Kind::Transliteration;
        else return false;
        return text(obj.value("text"_L1), out.text) && !out.text.isEmpty()
            && optional(obj, "locale"_L1, out.locale, [this](auto v, auto &tag) {
                return text(v, tag, tokenBytes) && matchesLocale(tag);
            })
            && optional(obj, "script"_L1, out.script, [this](auto v, auto &tag) { return code(v, tag, "script"_L1); });
    }

    bool code(const QJsonValue &value, QString &out, QLatin1StringView field)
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

    bool date(const QJsonValue &value, QString &out)
    {
        return text(value, out, 10) && matchesPartialIsoDate(out);
    }

    bool identifiers(const QJsonValue &value, QVector<QString> &out)
    {
        if (!array(value, out, [this](auto v, auto &id) { return text(v, id, keyBytes); })) return false;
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

    bool metadata(const QJsonValue &value, const Subject &kind, ReportedScope scope, Fields &out)
    {
        if (!value.isObject()) return false;
        const auto obj = value.toObject();
        const auto accept = [&](QLatin1StringView field, auto &target, auto parse) {
            if (obj.contains(field)) {
                const std::string_view name(field.data(), static_cast<size_t>(field.size()));
                const bool portable = kind.metadata.empty()
                    ? field == "title"_L1 || field == "name"_L1
                    : muzaiten::musicdata::isMetadataField(kind.metadata, name);
                if (!portable) return false;
            }
            return fact(obj, field, target, parse);
        };
        const auto string = [this](auto v, auto &s) { return text(v, s); };
        const auto strings = [this, &string](auto v, auto &list) { return array(v, list, string); };
        const auto distinct = [&](auto v, auto &list) {
            if (!strings(v, list)) return false;
            QSet<QString> seen;
            for (const auto &element : list) {
                if (element.isEmpty() || seen.contains(element)) return false;
                seen.insert(element);
            }
            return true;
        };
        const auto calendar = [this](auto v, auto &s) { return date(v, s); };
        return accept("name"_L1, out.name, string) && accept("title"_L1, out.title, string)
            && accept("released"_L1, out.released, calendar) && accept("original_released"_L1, out.originalReleased, calendar)
            && accept("version"_L1, out.version, string) && accept("copyright"_L1, out.copyright, string)
            && accept("duration_ms"_L1, out.durationMs, number)
            && accept("explicit"_L1, out.explicitContent, [](auto v, bool &b) { b = v.toBool(); return v.isBool(); })
            && accept("labels"_L1, out.labels, strings) && accept("genres"_L1, out.genres, strings)
            && accept("identifiers"_L1, out.identifiers, [this](auto v, auto &list) { return identifiers(v, list); })
            && accept("catalogue_numbers"_L1, out.catalogueNumbers, distinct) && accept("release_types"_L1, out.releaseTypes, distinct)
            && accept("country"_L1, out.country, [this](auto v, auto &s) { return code(v, s, "country"_L1); })
            && accept("language"_L1, out.language, [this](auto v, auto &s) { return code(v, s, "language"_L1); })
            && accept("script"_L1, out.script, [this](auto v, auto &s) { return code(v, s, "script"_L1); })
            && accept("medium_format"_L1, out.mediumFormat, [this](auto v, auto &s) { return text(v, s) && !s.isEmpty(); })
            && accept("replaygain"_L1, out.replayGain, [this](auto v, auto &gain) { return replayGain(v, gain); })
            && accept("credits"_L1, out.credits, [this, scope](auto v, auto &list) {
                return array(v, list, [this, scope](auto row, auto &c) { return credit(row, c, scope); });
            })
            && accept("contributors"_L1, out.contributors, [this, scope](auto v, auto &list) {
                return array(v, list, [this, scope](auto row, auto &c) { return contributor(row, c, scope); });
            })
            && accept("alternates"_L1, out.alternates, [this](auto v, auto &list) {
                return array(v, list, [this](auto row, auto &a) { return alternate(row, a); });
            });
    }

    bool readRendition(const QJsonValue &value, Rendition &out)
    {
        if (!value.isObject()) return false;
        const auto obj = value.toObject();
        return optional(obj, "codec"_L1, out.codec, [this](auto v, auto &codec) {
                return text(v, codec, tokenBytes) && matchesServicePattern(codec);
            })
            && optional(obj, "bit_depth"_L1, out.bitDepth, number)
            && optional(obj, "sample_rate_hz"_L1, out.sampleRateHz, number)
            && optional(obj, "channels"_L1, out.channels, number)
            && optional(obj, "bitrate_kbps"_L1, out.bitrateKbps, number);
    }

    bool readArtwork(const QJsonValue &value, Artwork &out)
    {
        const auto obj = value.toObject();
        const auto dimension = [](auto v, int &pixels) {
            quint64 size = 0;
            if (!number(v, size) || size == 0 || size > 32768) return false;
            pixels = static_cast<int>(size);
            return true;
        };
        const auto provisionalVal = obj.value("provisional"_L1);
        out.provisional = provisionalVal.isBool() && provisionalVal.toBool();
        return text(obj.value("ref"_L1), out.ref, keyBytes) && !out.ref.isEmpty()
            && optional(obj, "sha256"_L1, out.sha256, [this](auto v, auto &bytes) {
                const auto hash = v.toString();
                if (!matchesHex64(hash) || !charge(64)) return false;
                bytes = QByteArray::fromHex(hash.toLatin1());
                return true;
            })
            && optional(obj, "w"_L1, out.width, dimension) && optional(obj, "h"_L1, out.height, dimension);
    }

    bool readReleaseSummary(const QJsonValue &value, ReleaseSummary &out)
    {
        if (!value.isObject()) return false;
        const auto obj = value.toObject();
        if (!text(obj.value("title"_L1), out.title) || out.title.isEmpty()) return false;
        return optional(obj, "ref"_L1, out.ref, [this](auto v, auto &ref) {
            return readRef(v, ref) && compatible(ref, SubjectKind::Release);
        });
    }

    bool readOptionalLikeStatus(const QJsonObject &obj, QString &out)
    {
        const auto value = obj.value("like_status"_L1);
        if (value.isUndefined() || value.isNull()) return true;
        QString s;
        if (!text(value, s, tokenBytes)) return false;
        if (s != "like"_L1 && s != "dislike"_L1 && s != "indifferent"_L1) return false;
        out = std::move(s);
        return true;
    }
};

class PresentationReader {
public:
    explicit PresentationReader(qsizetype actionItems, qsizetype listItems = -1)
        : actionItemCount(actionItems), listItemCount(listItems >= 0 ? listItems : actionItems) {}

    bool read(const QJsonValue &value, QVector<Component> &out, int depth = 1)
    {
        if (!value.isArray() || depth > 4) return false;
        const auto array = value.toArray();
        if (array.size() > 64 - components) return false;
        for (const auto &entry : array) {
            if (!entry.isObject() || ++components > 64) return false;
            const auto object = entry.toObject();
            Component component;
            bool omit = false;
            if (!readComponent(object, component, depth, omit)) return false;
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

    bool text(const QJsonValue &value, QString &out, qsizetype limit = 1024)
    {
        if (!value.isString()) return false;
        out = value.toString();
        textSize += out.size() * 2;
        return !out.trimmed().isEmpty() && bounded(out, limit) && textSize <= 16 * 1024;
    }

    bool rows(const QJsonValue &value, QVector<int> &out)
    {
        if (!value.isArray()) return false;
        const auto array = value.toArray();
        if (array.size() > listItemCount - usedRows.size()) return false;
        for (const auto &entry : array) {
            const auto row = entry.toInteger(-1);
            if (row < 0 || row >= listItemCount || usedRows.contains(int(row))) return false;
            usedRows.insert(int(row));
            out.append(int(row));
        }
        return true;
    }

    bool action(const QJsonObject &object, Component &out)
    {
        if (++actions > 16 || !text(object.value("label"_L1), out.text, 160)) return false;
        const auto verb = object.value("action"_L1);
        if (!verb.isString() || !bounded(verb.toString(), tokenBytes)) return false;
        if (object.contains("fields"_L1) || object.contains("input"_L1)) return false;
        out.actionIndex = actions;
        using enum Component::Action;
        if (verb == "open-destination"_L1) out.action = OpenDestination;
        else if (verb == "search"_L1) out.action = Search;
        else if (verb == "enqueue"_L1) out.action = Enqueue;
        else if (verb == "play-next"_L1) out.action = PlayNext;
        else if (verb == "play-now"_L1) out.action = PlayNow;
        else if (verb == "rate"_L1) out.action = Rate;
        else if (verb == "prefer"_L1) out.action = Prefer;
        else if (verb == "invoke"_L1) out.action = Invoke;
        else return true;
        if (out.action == Search) return text(object.value("query"_L1), out.target);
        if (out.action == OpenDestination || out.action == Invoke) {
            if (!text(object.value("id"_L1), out.target, tokenBytes) || !matchesIdPattern(out.target)) return false;
        }
        if (out.action == OpenDestination || (out.action == Invoke && !object.contains("subject"_L1))) return true;
        const auto subject = object.value("subject"_L1).toObject();
        const auto row = subject.value("row"_L1).toInteger(-1);
        if (subject.size() != 1 || row < 0 || row >= actionItemCount) return false;
        out.actionRow = int(row);
        if (out.action == Rate) {
            const auto rating = object.value("value"_L1);
            const auto score = rating.toInteger(-1);
            if (!rating.isNull() && (score < 0 || score > 100)) return false;
            out.rating = int(score);
        }
        if (out.action == Prefer) {
            out.preference = object.value("value"_L1).toString();
            if (out.preference != "like"_L1 && out.preference != "dislike"_L1 && out.preference != "clear"_L1) return false;
        }
        return true;
    }

    bool header(const QJsonObject &object, Component &out)
    {
        if (!text(object.value("title"_L1), out.text)) return false;
        if (object.contains("subtitle"_L1) && !text(object.value("subtitle"_L1), out.subtitle)) return false;
        const auto subject = object.value("subject"_L1).toObject();
        const auto cover = object.value("cover"_L1);
        if (object.contains("artwork"_L1) || (!cover.isUndefined() && !cover.isBool())) return false;
        if (!object.contains("subject"_L1)) return cover.isUndefined();
        const auto row = subject.value("row"_L1).toInteger(-1);
        if (subject.size() != 1 || row < 0 || row >= actionItemCount) return false;
        out.subject = Component::HeaderSubject{int(row), cover.toBool()};
        return true;
    }

    bool readComponent(const QJsonObject &object, Component &out, int depth, bool &omit)
    {
        using enum Component::Kind;
        const auto type = object.value("type"_L1);
        if (!type.isString() || !bounded(type.toString(), tokenBytes)) return false;
        if (type == "group"_L1) {
            out.kind = Group;
            return read(object.value("components"_L1), out.children, depth + 1);
        }
        if (type == "heading"_L1 || type == "text"_L1) {
            out.kind = type == "heading"_L1 ? Heading : Text;
            return text(object.value("text"_L1), out.text);
        }
        if (type == "header"_L1) {
            out.kind = Header;
            return header(object, out);
        }
        if (type == "list"_L1 || type == "grid"_L1) {
            out.kind = type == "list"_L1 ? List : Grid;
            return rows(object.value("rows"_L1), out.rows);
        }
        if (type == "action"_L1) {
            out.kind = Action;
            return action(object, out);
        }
        if (object.value("required"_L1) != QJsonValue(false)) return false;
        const auto fallback = object.value("fallback"_L1);
        omit = fallback.isUndefined() || fallback.isNull();
        return omit || text(fallback, out.text);
    }
};
}

std::optional<CatalogueInvocation> invocation(const QJsonValue &value)
{
    if (!value.isObject()) return {};
    const auto object = value.toObject();
    CatalogueInvocation result;
    result.outcome = object.value("outcome"_L1).toString();
    if (result.outcome != "message"_L1 && result.outcome != "enqueue"_L1
        && result.outcome != "play-next"_L1 && result.outcome != "play-now"_L1) return {};
    const auto fields = object.value("fields"_L1);
    if (object.size() != (fields.isUndefined() ? 1 : 2)
        || (!fields.isUndefined() && !fields.isArray()) || fields.toArray().size() > 8) return {};
    QSet<QString> used;
    for (const auto &entry : fields.toArray()) {
        const auto field = entry.toObject();
        const auto name = field.value("id"_L1).toString();
        const auto label = field.value("label"_L1).toString();
        if (field.size() != 3 || field.value("kind"_L1) != "text"_L1 || !matchesIdPattern(name)
            || used.contains(name) || label.trimmed().isEmpty() || !bounded(label, 160)
            || label.contains(u'\n') || label.contains(u'\r')) return {};
        used.insert(name);
        result.fields.append({name, label});
    }
    return result;
}

bool validActionInput(const CatalogueInvocation &form, const QJsonObject &input)
{
    return input.size() == form.fields.size() && std::ranges::all_of(form.fields, [&](const auto &field) {
        const auto value = input.value(field.id);
        const auto text = value.toString();
        return value.isString() && bounded(text, 1024) && !text.contains(u'\n') && !text.contains(u'\r');
    });
}

std::optional<Request> encode(const Query &query, const ExtensionConnectionRef &connection)
{
    return std::visit([&](const auto &input) -> std::optional<Request> {
        using T = std::decay_t<decltype(input)>;
        auto params = connection.toJson();
        if constexpr (std::is_same_v<T, Detail>) {
            if (!validRef(input.ref) || !compatible(input.ref, input.kind)) return {};
            params.insert("ref"_L1, QJsonObject{{u"service"_s, input.ref.service}, {u"item"_s, input.ref.item}, {u"key"_s, input.ref.key}});
            if (input.limit > 0) params.insert("limit"_L1, std::clamp(input.limit, 1, 200));
            if (input.refresh && input.cursor.isEmpty()) params.insert("refresh"_L1, true);
            return Request{u"catalogue.detail"_s, std::move(params)};
        } else if constexpr (std::is_same_v<T, Browse>) {
            if (input.destination.isEmpty() || !safeText(input.destination, keyBytes)) return {};
            params.insert("destination"_L1, input.destination);
            return Request{u"catalogue.page"_s, std::move(params)};
        } else {
            if (!bounded(input.query, textBytes)) return {};
            params.insert("query"_L1, input.query);
            return Request{u"catalogue.search"_s, std::move(params)};
        }
    }, query);
}

std::optional<Decoded> decode(const QJsonObject &response, const Query &query)
{
    for (auto it = response.begin(); it != response.end(); ++it)
        if (it.key() != "presentation"_L1 && !shallow(it.value(), maxDepth - 1)) return {};
    Reader reader;
    Decoded result;
    const auto kind = response.value("collection_kind"_L1);
    if (!kind.isUndefined() && !kind.isNull()) {
        result.collectionKind = kind.toString();
        if (result.collectionKind != "finite"_L1 && result.collectionKind != "generated"_L1
            && result.collectionKind != "unknown"_L1) return {};
    }
    const auto dynamic = response.value("is_dynamic"_L1);
    if (!dynamic.isUndefined() && !dynamic.isNull() && !dynamic.isBool()) return {};
    if (dynamic.toBool()) result.collectionKind = u"generated"_s;
    const auto ordering = response.value("ordering"_L1);
    if (!ordering.isUndefined() && !ordering.isNull()) {
        result.ordering = ordering.toString();
        if (!safeText(result.ordering, tokenBytes) || !matchesItemPattern(result.ordering)) return {};
    }
    if (const auto *detail = std::get_if<Detail>(&query)) {
        auto &item = result.content.emplace<Item>();
        if (!reader.readItem(response.value("item"_L1), item)
            || item.source.ref != detail->ref || item.kind != detail->kind) return {};
        if (response.contains("items"_L1) && !reader.items(response.value("items"_L1), result.detailItems))
            return {};
        if (response.contains("next"_L1) && !reader.next(response.value("next"_L1), result.next))
            return {};
        if (const auto total = response.value("total_count"_L1); !total.isUndefined() && !total.isNull()) {
            const qint64 count = total.toInteger(-1);
            if (!total.isDouble() || count < 0 || count > 1000000) return {};
            result.detailTotalCount = static_cast<int>(count);
        }
        result.detailDynamic = result.collectionKind == "generated"_L1;
    } else {
        auto &page = result.content.emplace<Page>();
        if (response.contains("item"_L1) || !reader.items(response.value("items"_L1), page.items)
            || !reader.next(response.value("next"_L1), result.next))
            return {};
        if (const auto total = response.value("total_count"_L1); total.isDouble()) {
            const qint64 count = total.toInteger(-1);
            if (count >= 0 && count <= 1000000) {
                page.totalCount = static_cast<int>(count);
            }
        }
    }
    result.retainedBytes = reader.bytes() + 2 * (result.ordering.size() + result.collectionKind.size());
    if (result.retainedBytes > resultBytes) return {};
    const auto presentation = response.value("presentation"_L1);
    if (!presentation.isUndefined()) {
        const auto document = presentation.toObject();
        auto &layout = result.presentation;
        const auto *page = std::get_if<Page>(&result.content);
        PresentationReader layoutReader(page ? page->items.size() : 1,
                                        page ? page->items.size() : result.detailItems.size());
        if (shallow(presentation, maxDepth - 1) && document.value("pm_version"_L1) == QJsonValue(1)
            && layoutReader.read(document.value("components"_L1), layout.components)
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

void Pagination::seedQueue(const QJsonArray &items, const ExtensionServiceItem &playable)
{
    if (items.isEmpty() || items.size() > maxRows) return;
    QVector<Member> prefix;
    QHash<QString, Reference> keys;
    for (const auto &entry : items) {
        const auto obj = entry.toObject();
        const auto key = obj.value("occurrence_key"_L1);
        const auto service = obj.value("service"_L1);
        Reference ref{playable.service, playable.item, obj.value("item"_L1).toString()};
        if (!validRef(ref) || (!service.isUndefined() && service != ref.service)
            || (!key.isUndefined() && (key.toString().isEmpty() || !safeText(key.toString(), keyBytes)
                                       || keys.contains(key.toString())))) return;
        if (key.isString()) keys.insert(key.toString(), ref);
        prefix.append({std::move(ref), key.toString()});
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
    const QString deliveryKey = item.listing ? item.listing->source.ref.key : item.source.ref.key;
    if (deliveryKey.isEmpty())
        return std::nullopt;
    const QString uri = MediaRef{extensionId, deliveryKey}.toUri();
    if (uri.isEmpty())
        return std::nullopt;

    Track track;
    track.path = uri;
    const QStringList declaredServices = routing ? routing->declaredServices(extensionId) : QStringList{};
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
    } else if (!connectionId.isEmpty() && connectionId != extensionOwnerAccountToken) {
        track.extensionConnectionId = connectionId;
    }

    if (const auto *title = std::get_if<QString>(&item.fields.title))
        track.title = *title;
    if (track.title.isEmpty()) {
        if (const auto *name = std::get_if<QString>(&item.fields.name))
            track.title = *name;
    }
    TrackEntityReferences entities{extensionId, {}, {}, {}};
    if (const auto *credits = std::get_if<QVector<Credit>>(&item.fields.credits)) {
        for (const auto &credit : *credits) {
            track.artistName += credit.name + credit.join.value_or(QString());
            if (credit.artist && Wire::validRef(credit.artist->ref)
                && (!publicListing || (routing
                    && isEffectivePublicCatalogueSource(*routing, extensionId, *credit.artist)
                    && isPublicCatalogueArtist(declaredServices, *credit.artist)))) {
                entities.artists.append(credit.artist->ref);
                entities.artistNames.append(credit.name);
                if (track.extensionArtistKey.isEmpty() && !credit.artist->ref.key.startsWith("name-"_L1))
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
                const QString code = QString::fromStdString(normalized->substr(5));
                if (!code.isEmpty() && code.size() <= 32 && !code.contains(QLatin1String("://"))) {
                    track.isrc = code;
                    break;
                }
            }
        }
    }
    if (item.release) {
        track.albumTitle = item.release->title;
        if (item.release->ref && !item.release->ref->key.isEmpty()) {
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
    if (!entities.artists.isEmpty() || entities.release)
        track.extensionEntities = std::move(entities);
    if (item.trackNumber) track.trackNumber = *item.trackNumber;
    if (item.discNumber) track.discNumber = *item.discNumber;
    if (!item.likeStatus.isEmpty()) track.extensionLikeStatus = item.likeStatus;
    if (const auto *released = std::get_if<QString>(&item.fields.released)) track.date = *released;
    if (const auto *duration = std::get_if<quint64>(&item.fields.durationMs))
        track.durationMs = static_cast<qint64>(*duration);
    if (item.artwork) {
        track.extensionArtworkRef = item.artwork->ref;
        if (item.artwork->sha256)
            track.extensionArtworkSha256 = QString::fromLatin1(item.artwork->sha256->toHex());
        track.extensionArtworkWidth = item.artwork->width.value_or(0);
        track.extensionArtworkHeight = item.artwork->height.value_or(0);
        track.extensionArtworkProvisional = item.artwork->provisional;
    }
    return track;
}
}
