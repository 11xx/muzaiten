#pragma once

#include "runtime/JsonQt.h"
#include "extensions/ServiceRouting.h"

#include <QSet>

// A saved occurrence identifies media, never a catalogue action or a path.
// Bind each provider to its current approved media session before replacement.
namespace ObservedPlayback {
// A connection identifies a live session. Only the host's checked pin
// identifies the account across sign-ins and extension updates.
inline std::optional<ExtensionRouteEntry> activeProvider(const ServiceRoutingTable &routing, const QString &extension)
{
    const auto provider = routing.extension(extension.toStdString());
    if (!routing.observationOwnersReady() || !provider || !provider->valid || !provider->enabled
        || !provider->usesConnections || provider->accountAuthExpired || provider->activeConnectionId.empty()
        || provider->activeAccountId.empty())
        return {};
    const auto pinIt = provider->accountPinsByConnection.find(provider->activeConnectionId);
    if (pinIt == provider->accountPinsByConnection.end() || pinIt->second != provider->activeAccountId)
        return {};
    return provider;
}

inline bool bindObservation(muzaiten::native::Json &result, const ServiceRoutingTable &routing)
{
    namespace jsonqt = muzaiten::jsonqt;
    const auto session = jsonqt::fieldObject(result, "session");
    const auto provider = activeProvider(routing, jsonqt::qstr(session, "extension_id"));
    const auto itemObj = jsonqt::fieldObject(result, "item");
    const auto source = jsonqt::fieldObject(itemObj, "source");
    const std::string connId = muzaiten::native::getString(session, "connection_id");
    const std::string svc = muzaiten::native::getString(source, "service");
    if (!provider || connId != provider->activeConnectionId
        || jsonqt::int64Field(session, "connection_generation", 0) <= 0
        || std::find(provider->services.begin(), provider->services.end(), svc) == provider->services.end()) return false;
    result["account_pin"] = provider->activeAccountId;
    return true;
}

struct Selection {
    QVector<Track> tracks;
    QStringList occurrences;
    QVector<qsizetype> rows;
    int start = 0;
};

template<class Ready>
std::optional<Selection> select(const muzaiten::native::Json &record, const QString &revision,
                                const QString &occurrence, const ServiceRoutingTable &routing, Ready ready)
{
    using namespace Qt::StringLiterals;
    namespace jsonqt = muzaiten::jsonqt;
    const auto hasService = [](const ExtensionRouteEntry &entry, const std::string &svc) {
        return std::find(entry.services.begin(), entry.services.end(), svc) != entry.services.end();
    };
    if (revision.isEmpty() || jsonqt::qstr(record, "revision") != revision || !routing.observationOwnersReady()) return {};
    if (!jsonqt::boolField(record, "independent", false)) {
        const auto owner = activeProvider(routing, jsonqt::qstr(record, "extension"));
        if (!owner || muzaiten::native::getString(record, "account") != owner->activeAccountId
            || !hasService(*owner, muzaiten::native::getString(record, "service"))) return {};
    }
    const auto items = jsonqt::fieldArray(record, "items");
    Selection out;
    if (!occurrence.isEmpty()) out.start = -1;
    QSet<QString> seen;
    QSet<QString> admitted;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto &row = items[i];
        if (!row.is_object()) return {};
        const auto id = jsonqt::qstr(row, "occurrence_id");
        if (id.isEmpty() || seen.contains(id)) return {};
        seen.insert(id);
        const auto source = jsonqt::fieldObject(row, "source");
        const auto listing = jsonqt::fieldObject(row, "listing");
        const auto kind = jsonqt::qstr(row, "kind");
        const auto rowPlayable = jsonqt::qstr(row, "playable");
        if ((kind != "track"_L1 && kind != "recording"_L1)
            || rowPlayable == "unplayable"_L1 || rowPlayable == "unavailable"_L1
            || jsonqt::qstr(listing, "playable") == "unplayable"_L1) continue;
        // A complete provider recovery snapshot has a flat media item.
        // Bare catalogue subjects and local file references cannot deliver media.
        const auto rowItem = jsonqt::qstr(row, "item");
        const auto sourceKey = jsonqt::qstr(source, "key");
        if (listing.empty() && (rowItem.isEmpty() || rowItem != sourceKey)) continue;
        const auto &delivery = listing.empty() ? source : listing;
        const auto key = jsonqt::qstr(delivery, "key");
        if (key.isEmpty() || key.startsWith("batch:"_L1) || sourceKey.startsWith("batch:"_L1)) continue;
        const auto extension = jsonqt::qstr(row, "source_extension");
        const std::string extensionStd = extension.toStdString();
        const auto provider = activeProvider(routing, extension);
        const bool queueItem = jsonqt::boolField(row, "queue_source", false) && listing.empty()
            && jsonqt::qstr(row, "occurrence_key").isEmpty();
        if (!provider || !provider->isEligibleForPlayback()
            || (!queueItem && jsonqt::int64Field(row, "source_generation", 0) <= 0)
            || muzaiten::native::getString(row, "source_account") != provider->activeAccountId
            || !hasService(*provider, muzaiten::native::getString(source, "service"))
            || !hasService(*provider, muzaiten::native::getString(delivery, "service"))
            || jsonqt::qstr(delivery, "item").isEmpty() || key.contains(QChar::Null)) return {};
        Track track;
        track.path = MediaRef{extensionStd, key.toStdString()}.toUri();
        track.extensionConnectionId = provider->activeConnectionId;
        const auto route = routing.routeTrack(track);
        if (track.path.empty() || route.status != ServiceRouteResult::Status::Routed
            || route.extensionId != extensionStd || route.connectionId != provider->activeConnectionId
            || route.uri != track.path) return {};
        if (!admitted.contains(extension)) {
            const auto session = ready(track);
            if (!session || session->extension != extension
                || session->connection.id.toStdString() != provider->activeConnectionId
                || session->connection.generation <= 0 || session->fingerprint.isEmpty() || !session->processGeneration)
                return {};
            admitted.insert(extension);
        }
        track.title = muzaiten::native::getString(row, "title", muzaiten::native::getString(row, "name"));
        track.artistName = muzaiten::native::getString(row, "artist");
        track.albumTitle = muzaiten::native::getString(jsonqt::fieldObject(row, "release"), "title");
        track.durationMs = jsonqt::int64Field(row, "duration_ms", 0);
        track.date = muzaiten::native::getString(row, "released");
        if (id == occurrence) out.start = int(out.tracks.size());
        out.tracks.append(std::move(track));
        out.occurrences.append(id);
        out.rows.append(static_cast<qsizetype>(i));
    }
    if (out.tracks.isEmpty() || out.start < 0) return {};
    return out;
}
}
