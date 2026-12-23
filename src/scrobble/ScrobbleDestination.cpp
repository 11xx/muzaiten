#include "scrobble/ScrobbleDestination.h"

#include "native/Crypto.h"
#include "native/Json.h"
#include "scrobble/ListenBrainzUrl.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_set>

namespace {

constexpr int kDocumentVersion = 1;

constexpr std::string_view kTypeLastFm = "lastfm";
constexpr std::string_view kTypeCompatible = "listenbrainz";
std::string_view typeToString(ScrobbleDestination::Type type)
{
    return type == ScrobbleDestination::Type::LastFm ? kTypeLastFm : kTypeCompatible;
}

}   // namespace

bool ScrobbleDestination::isReserved() const
{
    return id == ScrobbleDestinationConfig::lastFmId() || id == ScrobbleDestinationConfig::listenBrainzId();
}

const ScrobbleDestination *ScrobbleDestinationSet::find(std::string_view id) const
{
    for (const ScrobbleDestination &item : items) {
        if (item.id == id) {
            return &item;
        }
    }
    return nullptr;
}

std::string ScrobbleDestinationSet::addCustom(std::string name, std::string apiRoot, bool enabled)
{
    ScrobbleDestination destination;
    destination.id = muzaiten::native::randomUuidV4();
    destination.type = ScrobbleDestination::Type::ListenBrainzCompatible;
    destination.name = std::move(name);
    destination.apiRoot = std::move(apiRoot);
    destination.enabled = enabled;
    std::string id = destination.id;
    items.push_back(std::move(destination));
    return id;
}

bool ScrobbleDestinationSet::setEnabled(std::string_view id, bool enabled)
{
    for (ScrobbleDestination &item : items) {
        if (item.id == id) {
            item.enabled = enabled;
            return true;
        }
    }
    return false;
}

namespace ScrobbleDestinationConfig {

std::string lastFmId() { return "lastfm"; }
std::string listenBrainzId() { return "listenbrainz"; }

bool isCustomId(std::string_view id)
{
    if (id.size() != 36) {
        return false;
    }
    bool allZero = true;
    for (std::size_t i = 0; i < 36; ++i) {
        const char ch = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-') {
                return false;
            }
            continue;
        }
        const bool isHex = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        if (!isHex) {
            return false;
        }
        if (ch != '0') {
            allZero = false;
        }
    }
    return !allZero;
}

ScrobbleDestinationSet defaults()
{
    ScrobbleDestination lastFm;
    lastFm.id = lastFmId();
    lastFm.type = ScrobbleDestination::Type::LastFm;
    lastFm.name = "Last.fm";

    ScrobbleDestination listenBrainz;
    listenBrainz.id = listenBrainzId();
    listenBrainz.type = ScrobbleDestination::Type::ListenBrainzCompatible;
    listenBrainz.name = "ListenBrainz";
    listenBrainz.apiRoot = ListenBrainzUrl::officialApiRoot();

    ScrobbleDestinationSet set;
    set.items = {std::move(lastFm), std::move(listenBrainz)};
    return set;
}

ScrobbleDestinationSet fromJson(std::string_view json)
{
    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) {
        return defaults();
    }
    const auto *array = muzaiten::native::getArray(*parsed, "destinations");
    if (array == nullptr || array->empty()) {
        return defaults();
    }

    ScrobbleDestinationSet set;
    std::unordered_set<std::string> seen;
    for (const auto &value : *array) {
        if (!value.is_object()) {
            continue;
        }
        ScrobbleDestination destination;
        destination.id = muzaiten::native::getString(value, "id");
        destination.name = muzaiten::native::getString(value, "name");
        destination.apiRoot = muzaiten::native::getString(value, "apiRoot");
        destination.enabled = muzaiten::native::getBool(value, "enabled", false);
        destination.type = muzaiten::native::getString(value, "type") == kTypeLastFm
                               ? ScrobbleDestination::Type::LastFm
                               : ScrobbleDestination::Type::ListenBrainzCompatible;
        if (destination.id.empty() || seen.contains(destination.id)) {
            continue;
        }
        if (!destination.isReserved()
            && (!isCustomId(destination.id) || destination.type != ScrobbleDestination::Type::ListenBrainzCompatible)) {
            continue;
        }
        // A compatible destination with no URL has nowhere to deliver, so it is
        // not a destination at all. The reserved ones carry their own defaults.
        if (!destination.isReserved()) {
            // Every other path normalizes before storing, so a document that
            // reaches here with a non-canonical or unusable address was written
            // by hand or by an older build. Normalize it rather than trusting
            // it: an address that cannot be normalized is one that could send a
            // token somewhere the Add flow would have refused.
            const ListenBrainzUrl::Normalized normalized = ListenBrainzUrl::normalizeBase(destination.apiRoot);
            if (!normalized.valid) {
                continue;
            }
            destination.apiRoot = normalized.apiRoot;
        }
        if (destination.name.empty()) {
            destination.name = destination.apiRoot;
        }
        seen.insert(destination.id);
        set.items.push_back(std::move(destination));
    }

    // The reserved destinations are part of the contract, not of the saved data:
    // restore them at their canonical position if the document lost them.
    const ScrobbleDestinationSet fallback = defaults();
    for (std::size_t index = 0; index < fallback.items.size(); ++index) {
        const ScrobbleDestination &reserved = fallback.items[index];
        if (!seen.contains(reserved.id)) {
            const auto pos = static_cast<std::ptrdiff_t>(std::min(index, set.items.size()));
            set.items.insert(set.items.begin() + pos, reserved);
        }
    }
    // Reserved URLs are ours to define, so a stale or absent one is corrected
    // rather than trusted.
    for (ScrobbleDestination &item : set.items) {
        if (item.id == listenBrainzId()) {
            item.type = ScrobbleDestination::Type::ListenBrainzCompatible;
            item.apiRoot = ListenBrainzUrl::officialApiRoot();
        } else if (item.id == lastFmId()) {
            item.type = ScrobbleDestination::Type::LastFm;
            item.apiRoot.clear();
        }
    }

    return set;
}

std::string toJson(const ScrobbleDestinationSet &destinations)
{
    using muzaiten::native::Json;
    Json array = Json::array();
    for (const ScrobbleDestination &item : destinations.items) {
        Json object = Json::object();
        object["id"] = item.id;
        object["type"] = std::string(typeToString(item.type));
        object["name"] = item.name;
        object["apiRoot"] = item.apiRoot;
        object["enabled"] = item.enabled;
        array.push_back(std::move(object));
    }

    Json root = Json::object();
    root["version"] = kDocumentVersion;
    root["destinations"] = std::move(array);
    return muzaiten::native::dumpJson(root);
}

std::string documentSettingKey() { return "scrobble.destinations"; }

std::string customTokenSettingPrefix() { return "scrobble.destination."; }

std::vector<std::string> orphanTokenKeys(const std::vector<std::string> &tokenKeys,
                                         const ScrobbleDestinationSet &loaded)
{
    std::unordered_set<std::string> loadedIds;
    loadedIds.reserve(loaded.items.size());
    for (const ScrobbleDestination &destination : loaded.items) {
        loadedIds.insert(destination.id);
    }

    const std::string prefix = customTokenSettingPrefix();
    constexpr std::string_view suffix = ".token";
    std::vector<std::string> orphans;
    for (const std::string &key : tokenKeys) {
        if (!key.starts_with(prefix) || !key.ends_with(suffix)) {
            continue;
        }
        if (key.size() <= prefix.size() + suffix.size()) {
            continue;
        }
        const std::size_t idLength = key.size() - prefix.size() - suffix.size();
        const std::string id = key.substr(prefix.size(), idLength);
        if (!isCustomId(id) || tokenSettingKey(id) != key) {
            continue;
        }
        if (!loadedIds.contains(id)) {
            orphans.push_back(key);
        }
    }
    return orphans;
}

ScrobbleDestinationSet load(const SettingReader &read)
{
    const std::string document = read(documentSettingKey());
    if (!document.empty()) {
        return fromJson(document);
    }

    // No document yet: this is the first run after gaining configurable
    // destinations. Carry the two reserved switches over from the settings that
    // used to hold them so nothing silently stops scrobbling.
    ScrobbleDestinationSet set = defaults();
    for (ScrobbleDestination &item : set.items) {
        const std::string legacyKey = item.id == lastFmId() ? "lastfm.enabled" : "listenbrainz.enabled";
        item.enabled = read(legacyKey) == "true";
    }
    return set;
}

void save(const SettingWriter &write, const ScrobbleDestinationSet &destinations)
{
    write(documentSettingKey(), toJson(destinations));
    // The legacy switches stay in step so anything still reading them, and a
    // downgrade to an older build, sees the reserved destinations' real state.
    for (const ScrobbleDestination &item : destinations.items) {
        if (!item.isReserved()) {
            continue;
        }
        const std::string legacyKey = item.id == lastFmId() ? "lastfm.enabled" : "listenbrainz.enabled";
        write(legacyKey, item.enabled ? "true" : "false");
    }
}

std::string tokenSettingKey(std::string_view id)
{
    if (id == listenBrainzId()) {
        return "listenbrainz.token";
    }
    if (!isCustomId(id)) {
        return {};
    }
    std::string out = customTokenSettingPrefix();
    out.append(id);
    out.append(".token");
    return out;
}

}   // namespace ScrobbleDestinationConfig
