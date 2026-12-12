#pragma once

#include "extensions/ServiceRouting.h"
#include <QJsonArray>
#include <QJsonObject>

// A saved occurrence identifies media, never a catalogue action or a path.
// Bind each provider to its current approved media session before replacement.
namespace ObservedPlayback {
struct Selection {
    QVector<Track> tracks;
    QStringList occurrences;
    QVector<qsizetype> rows;
    int start = 0;
};

template<class Ready>
std::optional<Selection> select(const QJsonObject &record, const QString &revision,
                                const QString &occurrence, const ServiceRoutingTable &routing, Ready ready)
{
    using namespace Qt::StringLiterals;
    if (revision.isEmpty() || record["revision"_L1] != revision || !routing.observationOwnersReady()) return {};
    const auto items = record["items"_L1].toArray();
    Selection out;
    if (!occurrence.isEmpty()) out.start = -1;
    QSet<QString> seen;
    QHash<QString, ExtensionConnectionRef> admitted;
    for (qsizetype i = 0; i < items.size(); ++i) {
        const auto row = items.at(i).toObject();
        const auto id = row["occurrence_id"_L1].toString();
        if (id.isEmpty() || seen.contains(id)) return {};
        seen.insert(id);
        const auto source = row["source"_L1].toObject();
        const auto listing = row["listing"_L1].toObject();
        const auto kind = row["kind"_L1].toString();
        if ((kind != "track"_L1 && kind != "recording"_L1)
            || row["playable"_L1] == "unplayable"_L1 || row["playable"_L1] == "unavailable"_L1
            || listing["playable"_L1] == "unplayable"_L1) continue;
        // A complete provider recovery snapshot has a flat media item.
        // Bare catalogue subjects and local file references cannot deliver media.
        if (listing.isEmpty() && (row["item"_L1].toString().isEmpty() || row["item"_L1] != source["key"_L1])) continue;
        const auto delivery = listing.isEmpty() ? source : listing;
        const auto key = delivery["key"_L1].toString();
        if (key.isEmpty() || key.startsWith("batch:"_L1) || source["key"_L1].toString().startsWith("batch:"_L1)) continue;
        const auto extension = row["source_extension"_L1].toString();
        const ExtensionConnectionRef owner{row["source_account"_L1].toString(), row["source_generation"_L1].toInteger()};
        const auto provider = routing.extension(extension);
        if (owner.id.isEmpty() || owner.generation <= 0 || !provider || !provider->isEligibleForPlayback()
            || !provider->usesConnections || provider->accountAuthExpired || provider->activeConnectionId != owner.id
            || provider->activeAccountId.isEmpty() || provider->accountPinsByConnection.value(owner.id) != provider->activeAccountId
            || !provider->services.contains(source["service"_L1].toString())
            || !provider->services.contains(delivery["service"_L1].toString())
            || delivery["item"_L1].toString().isEmpty() || key.contains(QChar::Null)) return {};
        Track track;
        track.path = MediaRef{extension, key}.toUri();
        track.extensionConnectionId = owner.id;
        const auto route = routing.routeTrack(track);
        if (track.path.isEmpty() || route.status != ServiceRouteResult::Status::Routed
            || route.extensionId != extension || route.connectionId != owner.id || route.uri != track.path) return {};
        if (!admitted.contains(extension)) {
            const auto session = ready(track);
            if (!session || session->extension != extension || session->connection != owner) return {};
            admitted.insert(extension, owner);
        } else if (admitted.value(extension) != owner) return {};
        track.title = row["title"_L1].toString(row["name"_L1].toString());
        track.artistName = row["artist"_L1].toString();
        track.albumTitle = row["release"_L1].toObject()["title"_L1].toString();
        track.durationMs = row["duration_ms"_L1].toInteger();
        track.date = row["released"_L1].toString();
        if (id == occurrence) out.start = int(out.tracks.size());
        out.tracks.append(std::move(track));
        out.occurrences.append(id);
        out.rows.append(i);
    }
    if (out.tracks.isEmpty() || out.start < 0) return {};
    return out;
}
}
