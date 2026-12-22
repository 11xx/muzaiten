#include "scrobble/ScrobbleDestination.h"

#include "native/Crypto.h"
#include "native/Json.h"
#include "scrobble/ListenBrainzUrl.h"

#include <QSet>

#include <algorithm>
#include <string>

namespace {

constexpr int kDocumentVersion = 1;

constexpr auto kTypeLastFm = "lastfm";
constexpr auto kTypeCompatible = "listenbrainz";
QString typeToString(ScrobbleDestination::Type type)
{
    return type == ScrobbleDestination::Type::LastFm ? QString::fromLatin1(kTypeLastFm)
                                                     : QString::fromLatin1(kTypeCompatible);
}

}   // namespace

bool ScrobbleDestination::isReserved() const
{
    return id == ScrobbleDestinationConfig::lastFmId() || id == ScrobbleDestinationConfig::listenBrainzId();
}

const ScrobbleDestination *ScrobbleDestinationSet::find(const QString &id) const
{
    for (const ScrobbleDestination &item : items) {
        if (item.id == id) {
            return &item;
        }
    }
    return nullptr;
}

QString ScrobbleDestinationSet::addCustom(const QString &name, const QString &apiRoot, bool enabled)
{
    ScrobbleDestination destination;
    destination.id = QString::fromStdString(muzaiten::native::randomUuidV4());
    destination.type = ScrobbleDestination::Type::ListenBrainzCompatible;
    destination.name = name;
    destination.apiRoot = apiRoot;
    destination.enabled = enabled;
    items.push_back(destination);
    return destination.id;
}

bool ScrobbleDestinationSet::setEnabled(const QString &id, bool enabled)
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

QString lastFmId() { return QStringLiteral("lastfm"); }
QString listenBrainzId() { return QStringLiteral("listenbrainz"); }

bool isCustomId(const QString &id)
{
    if (id.size() != 36) {
        return false;
    }
    bool allZero = true;
    for (qsizetype i = 0; i < 36; ++i) {
        const QChar ch = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != QLatin1Char('-')) {
                return false;
            }
            continue;
        }
        const char16_t u = ch.unicode();
        const bool isHex = (u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f');
        if (!isHex) {
            return false;
        }
        if (u != u'0') {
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
    lastFm.name = QStringLiteral("Last.fm");

    ScrobbleDestination listenBrainz;
    listenBrainz.id = listenBrainzId();
    listenBrainz.type = ScrobbleDestination::Type::ListenBrainzCompatible;
    listenBrainz.name = QStringLiteral("ListenBrainz");
    listenBrainz.apiRoot = ListenBrainzUrl::officialApiRoot();

    ScrobbleDestinationSet set;
    set.items = {lastFm, listenBrainz};
    return set;
}

ScrobbleDestinationSet fromJson(const QString &json)
{
    const std::string utf8 = json.toStdString();
    const auto parsed = muzaiten::native::parseJson(utf8);
    if (!parsed || !parsed->is_object()) {
        return defaults();
    }
    const auto *array = muzaiten::native::getArray(*parsed, "destinations");
    if (array == nullptr || array->empty()) {
        return defaults();
    }

    ScrobbleDestinationSet set;
    QSet<QString> seen;
    for (const auto &value : *array) {
        if (!value.is_object()) {
            continue;
        }
        ScrobbleDestination destination;
        destination.id = QString::fromStdString(muzaiten::native::getString(value, "id"));
        destination.name = QString::fromStdString(muzaiten::native::getString(value, "name"));
        destination.apiRoot = QString::fromStdString(muzaiten::native::getString(value, "apiRoot"));
        destination.enabled = muzaiten::native::getBool(value, "enabled", false);
        destination.type = muzaiten::native::getString(value, "type") == kTypeLastFm
                               ? ScrobbleDestination::Type::LastFm
                               : ScrobbleDestination::Type::ListenBrainzCompatible;
        if (destination.id.isEmpty() || seen.contains(destination.id)) {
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
        if (destination.name.isEmpty()) {
            destination.name = destination.apiRoot;
        }
        seen.insert(destination.id);
        set.items.push_back(destination);

    }

    // The reserved destinations are part of the contract, not of the saved data:
    // restore them at their canonical position if the document lost them.
    const ScrobbleDestinationSet fallback = defaults();
    for (int index = 0; index < fallback.items.size(); ++index) {
        const ScrobbleDestination &reserved = fallback.items.at(index);
        if (!seen.contains(reserved.id)) {
            set.items.insert(std::min<qsizetype>(index, set.items.size()), reserved);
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

QString toJson(const ScrobbleDestinationSet &destinations)
{
    using muzaiten::native::Json;
    Json array = Json::array();
    for (const ScrobbleDestination &item : destinations.items) {
        Json object = Json::object();
        object["id"] = item.id.toStdString();
        object["type"] = typeToString(item.type).toStdString();
        object["name"] = item.name.toStdString();
        object["apiRoot"] = item.apiRoot.toStdString();
        object["enabled"] = item.enabled;
        array.push_back(std::move(object));
    }

    Json root = Json::object();
    root["version"] = kDocumentVersion;
    root["destinations"] = std::move(array);
    return QString::fromStdString(muzaiten::native::dumpJson(root));
}

QString documentSettingKey() { return QStringLiteral("scrobble.destinations"); }

QString customTokenSettingPrefix() { return QStringLiteral("scrobble.destination."); }

QStringList orphanTokenKeys(const QStringList &tokenKeys, const ScrobbleDestinationSet &loaded)
{
    QSet<QString> loadedIds;
    loadedIds.reserve(loaded.items.size());
    for (const ScrobbleDestination &destination : loaded.items) {
        loadedIds.insert(destination.id);
    }

    const QString prefix = customTokenSettingPrefix();
    const QString suffix = QStringLiteral(".token");
    QStringList orphans;
    for (const QString &key : tokenKeys) {
        if (!key.startsWith(prefix) || !key.endsWith(suffix)) {
            continue;
        }
        const qsizetype idLength = key.size() - prefix.size() - suffix.size();
        if (idLength <= 0) {
            continue;
        }
        const QString id = key.sliced(prefix.size(), idLength);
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
    const QString document = read(documentSettingKey());
    if (!document.isEmpty()) {
        return fromJson(document);
    }

    // No document yet: this is the first run after gaining configurable
    // destinations. Carry the two reserved switches over from the settings that
    // used to hold them so nothing silently stops scrobbling.
    ScrobbleDestinationSet set = defaults();
    for (ScrobbleDestination &item : set.items) {
        const QString legacyKey = item.id == lastFmId() ? QStringLiteral("lastfm.enabled")
                                                        : QStringLiteral("listenbrainz.enabled");
        item.enabled = read(legacyKey) == QLatin1String("true");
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
        const QString legacyKey = item.id == lastFmId() ? QStringLiteral("lastfm.enabled")
                                                        : QStringLiteral("listenbrainz.enabled");
        write(legacyKey, item.enabled ? QStringLiteral("true") : QStringLiteral("false"));
    }
}

QString tokenSettingKey(const QString &id)
{
    if (id == listenBrainzId()) {
        return QStringLiteral("listenbrainz.token");
    }
    if (!isCustomId(id)) {
        return {};
    }
    return customTokenSettingPrefix() + id + QStringLiteral(".token");
}

}   // namespace ScrobbleDestinationConfig
