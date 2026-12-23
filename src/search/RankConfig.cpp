#include "search/RankConfig.h"

#include "native/Json.h"
#include "native/Utf8.h"

#include <string>
#include <string_view>

namespace Search {

std::string RankConfig::rankKindToString(RankKind k)
{
    switch (k) {
    case RankKind::Relevance:          return "relevance";
    case RankKind::AudioQuality:       return "audioQuality";
    case RankKind::PreferredDirectory: return "preferredDirectory";
    case RankKind::LibraryOrder:       return "libraryOrder";
    case RankKind::MusicField:         return "musicField";
    }
    return "relevance";
}

RankKind RankConfig::rankKindFromString(std::string_view s, RankKind fallback)
{
    if (s == "relevance")          return RankKind::Relevance;
    if (s == "audioQuality")       return RankKind::AudioQuality;
    if (s == "preferredDirectory") return RankKind::PreferredDirectory;
    if (s == "libraryOrder")       return RankKind::LibraryOrder;
    if (s == "musicField")         return RankKind::MusicField;
    return fallback;
}

namespace {

using muzaiten::native::Json;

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
            {"kind", RankConfig::rankKindToString(r.kind)},
            {"field", MusicSort::sortFieldToString(r.field)},
            {"param", r.param},
            {"dir", dirToString(r.dir)},
            {"enabled", r.enabled},
        });
    }
    Json exclArr = Json::array();
    for (const ExcludeRule &e : cfg.excludes) {
        exclArr.push_back({
            {"glob", e.glob},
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
            r.kind = RankConfig::rankKindFromString(muzaiten::native::getString(o, "kind"),
                                                    RankKind::Relevance);
            r.field = MusicSort::sortFieldFromString(muzaiten::native::getString(o, "field"),
                                                     MusicSort::SortField::AlbumArtist);
            r.param = muzaiten::native::getString(o, "param");
            r.dir = dirFromString(muzaiten::native::getString(o, "dir"));
            r.enabled = muzaiten::native::getBool(o, "enabled", true);
            c.rules.push_back(std::move(r));
        }
    }
    if (const Json *excludes = muzaiten::native::getArray(obj, "excludes")) {
        for (const Json &o : *excludes) {
            if (!o.is_object()) continue;
            ExcludeRule e;
            e.glob = muzaiten::native::getString(o, "glob");
            e.scope = scopeFromString(muzaiten::native::getString(o, "scope"));
            if (!muzaiten::native::trimUnicode(e.glob).empty()) c.excludes.push_back(std::move(e));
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

muzaiten::native::Json RankConfig::toJson() const
{
    return toNativeJson(*this);
}

RankConfig RankConfig::fromJson(const muzaiten::native::Json &obj)
{
    return obj.is_object() ? fromNativeJson(obj) : RankConfig{};
}

RankConfig RankConfig::fromJsonString(std::string_view json)
{
    if (muzaiten::native::trimUnicode(json).empty()) return defaultConfig();
    auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) return defaultConfig();
    if (muzaiten::native::getArray(*parsed, "rules") == nullptr
        && muzaiten::native::getArray(*parsed, "excludes") == nullptr) {
        return defaultConfig();
    }
    return fromNativeJson(*parsed);
}

std::string RankConfig::toJsonString() const
{
    return muzaiten::native::dumpJson(toNativeJson(*this));
}

} // namespace Search
