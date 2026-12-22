#include "search/RankConfig.h"

#include "native/Json.h"

#include <QJsonDocument>
#include <QJsonObject>

#include <string>
#include <string_view>

namespace Search {

QString RankConfig::rankKindToString(RankKind k)
{
    switch (k) {
    case RankKind::Relevance:          return QStringLiteral("relevance");
    case RankKind::AudioQuality:       return QStringLiteral("audioQuality");
    case RankKind::PreferredDirectory: return QStringLiteral("preferredDirectory");
    case RankKind::LibraryOrder:       return QStringLiteral("libraryOrder");
    case RankKind::MusicField:         return QStringLiteral("musicField");
    }
    return QStringLiteral("relevance");
}

RankKind RankConfig::rankKindFromString(const QString &s, RankKind fallback)
{
    if (s == QStringLiteral("relevance"))          return RankKind::Relevance;
    if (s == QStringLiteral("audioQuality"))       return RankKind::AudioQuality;
    if (s == QStringLiteral("preferredDirectory")) return RankKind::PreferredDirectory;
    if (s == QStringLiteral("libraryOrder"))       return RankKind::LibraryOrder;
    if (s == QStringLiteral("musicField"))         return RankKind::MusicField;
    return fallback;
}

namespace {

using muzaiten::native::Json;

std::string toStdString(const QString &s)
{
    const QByteArray utf8 = s.toUtf8();
    return std::string(utf8.constData(), static_cast<std::size_t>(utf8.size()));
}

QString toQString(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size()));
}

std::string dirToString(MusicSort::SortDirection d)
{
    return d == MusicSort::SortDirection::Ascending ? "asc" : "desc";
}

MusicSort::SortDirection dirFromString(std::string_view s)
{
    return s == "asc" ? MusicSort::SortDirection::Ascending
                      : MusicSort::SortDirection::Descending;
}

std::string scopeToString(ExcludeScope s)
{
    return s == ExcludeScope::AnyField ? "any" : "path";
}

ExcludeScope scopeFromString(std::string_view s)
{
    return s == "any" ? ExcludeScope::AnyField : ExcludeScope::Path;
}

Json toNativeJson(const RankConfig &cfg)
{
    Json ruleArr = Json::array();
    for (const RankRule &r : cfg.rules) {
        ruleArr.push_back({
            {"kind", toStdString(RankConfig::rankKindToString(r.kind))},
            {"field", toStdString(MusicSort::sortFieldToString(r.field))},
            {"param", toStdString(r.param)},
            {"dir", dirToString(r.dir)},
            {"enabled", r.enabled},
        });
    }
    Json exclArr = Json::array();
    for (const ExcludeRule &e : cfg.excludes) {
        exclArr.push_back({
            {"glob", toStdString(e.glob)},
            {"scope", scopeToString(e.scope)},
        });
    }
    return Json{
        {"rules", std::move(ruleArr)},
        {"excludes", std::move(exclArr)},
    };
}

RankConfig fromNativeJson(const Json &obj)
{
    RankConfig c;
    if (const Json *rules = muzaiten::native::getArray(obj, "rules")) {
        for (const Json &o : *rules) {
            if (!o.is_object()) continue;
            RankRule r;
            r.kind = RankConfig::rankKindFromString(toQString(muzaiten::native::getString(o, "kind")),
                                                    RankKind::Relevance);
            r.field = MusicSort::sortFieldFromString(toQString(muzaiten::native::getString(o, "field")),
                                                     MusicSort::SortField::AlbumArtist);
            r.param = toQString(muzaiten::native::getString(o, "param"));
            r.dir = dirFromString(muzaiten::native::getString(o, "dir"));
            r.enabled = muzaiten::native::getBool(o, "enabled", true);
            c.rules.push_back(r);
        }
    }
    if (const Json *excludes = muzaiten::native::getArray(obj, "excludes")) {
        for (const Json &o : *excludes) {
            if (!o.is_object()) continue;
            ExcludeRule e;
            e.glob = toQString(muzaiten::native::getString(o, "glob"));
            e.scope = scopeFromString(muzaiten::native::getString(o, "scope"));
            if (!e.glob.trimmed().isEmpty()) c.excludes.push_back(e);
        }
    }
    return c;
}

} // namespace

RankConfig RankConfig::defaultConfig()
{
    RankConfig c;
    c.rules.push_back({RankKind::Relevance, MusicSort::SortField::AlbumArtist, {},
                       MusicSort::SortDirection::Descending, true});
    c.rules.push_back({RankKind::AudioQuality, MusicSort::SortField::AlbumArtist, {},
                       MusicSort::SortDirection::Descending, true});
    c.rules.push_back({RankKind::LibraryOrder, MusicSort::SortField::AlbumArtist, {},
                       MusicSort::SortDirection::Ascending, true});
    return c;
}

QJsonObject RankConfig::toJson() const
{
    const std::string dumped = muzaiten::native::dumpJson(toNativeJson(*this));
    return QJsonDocument::fromJson(QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size()))).object();
}

RankConfig RankConfig::fromJson(const QJsonObject &obj)
{
    const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    auto parsed = muzaiten::native::parseJson(
        std::string_view(bytes.constData(), static_cast<std::size_t>(bytes.size())));
    return (parsed && parsed->is_object()) ? fromNativeJson(*parsed) : RankConfig{};
}

RankConfig RankConfig::fromJsonString(const QString &json)
{
    if (json.trimmed().isEmpty()) return defaultConfig();
    const QByteArray utf8 = json.toUtf8();
    auto parsed = muzaiten::native::parseJson(
        std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    if (!parsed || !parsed->is_object()) return defaultConfig();
    if (muzaiten::native::getArray(*parsed, "rules") == nullptr
        && muzaiten::native::getArray(*parsed, "excludes") == nullptr) {
        return defaultConfig();
    }
    return fromNativeJson(*parsed);
}

QString RankConfig::toJsonString() const
{
    const std::string dumped = muzaiten::native::dumpJson(toNativeJson(*this));
    return QString::fromUtf8(dumped.data(), static_cast<qsizetype>(dumped.size()));
}

} // namespace Search
