#pragma once

#include "extensions/ServiceRouting.h"
#include "native/Json.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

// A saved occurrence identifies media, never a catalogue action or a path.
// Bind each provider to its current approved media session before replacement.
namespace ObservedPlayback {
// A connection identifies a live session. Only the host's checked pin
// identifies the account across sign-ins and extension updates.
inline std::optional<ExtensionRouteEntry> activeProvider(const ServiceRoutingTable &routing, const std::string &extension)
{
    const auto provider = routing.extension(extension);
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
    const auto session = muzaiten::native::getObjectOrEmpty(result, "session");
    const auto provider = activeProvider(routing, muzaiten::native::getString(session, "extension_id"));
    const auto itemObj = muzaiten::native::getObjectOrEmpty(result, "item");
    const auto source = muzaiten::native::getObjectOrEmpty(itemObj, "source");
    const std::string connId = muzaiten::native::getString(session, "connection_id");
    const std::string svc = muzaiten::native::getString(source, "service");
    if (!provider || connId != provider->activeConnectionId
        || muzaiten::native::getInt64(session, "connection_generation", 0) <= 0
        || std::find(provider->services.begin(), provider->services.end(), svc) == provider->services.end()) return false;
    result["account_pin"] = provider->activeAccountId;
    return true;
}

struct Selection {
    std::vector<Track> tracks;
    std::vector<std::string> occurrences;
    std::vector<std::size_t> rows;
    int start = 0;
};

template<class Ready>
std::optional<Selection> select(const muzaiten::native::Json &record, const std::string &revision,
                                const std::string &occurrence, const ServiceRoutingTable &routing, Ready ready)
{
    const auto hasService = [](const ExtensionRouteEntry &entry, const std::string &svc) {
        return std::find(entry.services.begin(), entry.services.end(), svc) != entry.services.end();
    };
    if (revision.empty() || muzaiten::native::getString(record, "revision") != revision
        || !routing.observationOwnersReady()) return {};
    if (!muzaiten::native::getBool(record, "independent", false)) {
        const auto owner = activeProvider(routing, muzaiten::native::getString(record, "extension"));
        if (!owner || muzaiten::native::getString(record, "account") != owner->activeAccountId
            || !hasService(*owner, muzaiten::native::getString(record, "service"))) return {};
    }
    const auto items = muzaiten::native::getArrayOrEmpty(record, "items");
    Selection out;
    if (!occurrence.empty()) out.start = -1;
    std::unordered_set<std::string> seen;
    std::unordered_set<std::string> admitted;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto &row = items[i];
        if (!row.is_object()) return {};
        const auto id = muzaiten::native::getString(row, "occurrence_id");
        if (id.empty() || seen.contains(id)) return {};
        seen.insert(id);
        const auto source = muzaiten::native::getObjectOrEmpty(row, "source");
        const auto listing = muzaiten::native::getObjectOrEmpty(row, "listing");
        const auto kind = muzaiten::native::getString(row, "kind");
        const auto rowPlayable = muzaiten::native::getString(row, "playable");
        if ((kind != "track" && kind != "recording")
            || rowPlayable == "unplayable" || rowPlayable == "unavailable"
            || muzaiten::native::getString(listing, "playable") == "unplayable") continue;
        // A complete provider recovery snapshot has a flat media item.
        // Bare catalogue subjects and local file references cannot deliver media.
        const auto rowItem = muzaiten::native::getString(row, "item");
        const auto sourceKey = muzaiten::native::getString(source, "key");
        if (listing.empty() && (rowItem.empty() || rowItem != sourceKey)) continue;
        const auto &delivery = listing.empty() ? source : listing;
        const auto key = muzaiten::native::getString(delivery, "key");
        if (key.empty() || key.starts_with("batch:") || sourceKey.starts_with("batch:")) continue;
        const auto extension = muzaiten::native::getString(row, "source_extension");
        const auto provider = activeProvider(routing, extension);
        const bool queueItem = muzaiten::native::getBool(row, "queue_source", false) && listing.empty()
            && muzaiten::native::getString(row, "occurrence_key").empty();
        if (!provider || !provider->isEligibleForPlayback()
            || (!queueItem && muzaiten::native::getInt64(row, "source_generation", 0) <= 0)
            || muzaiten::native::getString(row, "source_account") != provider->activeAccountId
            || !hasService(*provider, muzaiten::native::getString(source, "service"))
            || !hasService(*provider, muzaiten::native::getString(delivery, "service"))
            || muzaiten::native::getString(delivery, "item").empty()
            || key.find('\0') != std::string::npos) return {};
        Track track;
        track.path = MediaRef{extension, key}.toUri();
        track.extensionConnectionId = provider->activeConnectionId;
        const auto route = routing.routeTrack(track);
        if (track.path.empty() || route.status != ServiceRouteResult::Status::Routed
            || route.extensionId != extension || route.connectionId != provider->activeConnectionId
            || route.uri != track.path) return {};
        if (!admitted.contains(extension)) {
            const auto session = ready(track);
            if (!session || session->extension != extension
                || session->connection.id != provider->activeConnectionId
                || session->connection.generation <= 0 || session->fingerprint.empty() || !session->processGeneration)
                return {};
            admitted.insert(extension);
        }
        track.title = muzaiten::native::getString(row, "title", muzaiten::native::getString(row, "name"));
        track.artistName = muzaiten::native::getString(row, "artist");
        track.albumTitle = muzaiten::native::getString(muzaiten::native::getObjectOrEmpty(row, "release"), "title");
        track.durationMs = muzaiten::native::getInt64(row, "duration_ms", 0);
        track.date = muzaiten::native::getString(row, "released");
        if (id == occurrence) out.start = int(out.tracks.size());
        out.tracks.push_back(std::move(track));
        out.occurrences.push_back(id);
        out.rows.push_back(i);
    }
    if (out.tracks.empty() || out.start < 0) return {};
    return out;
}
} // namespace ObservedPlayback
