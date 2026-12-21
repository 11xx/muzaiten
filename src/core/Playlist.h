#pragma once

#include <QMetaType>
#include <QString>
#include <QStringList>
#include <QVector>
#include <QtTypes>

#include "core/Track.h"

// Saved items retain display metadata and the search query used to match
// them. A Core occurrence carries its own portable identity and file witness.
enum class PlaylistItemStatus {
    Matched,     // resolved to a single library track
    Missing,     // had a track once, but the path is no longer in the library
    Pending,     // imported text with no confident match yet
    MultiMatch,  // import produced several candidates; awaiting a pick
    Approximate, // auto-picked a best guess below the confidence bar; awaiting a glance
};

struct ListingRouteFailure {
    enum class Kind { None, Ambiguous, ExtensionDisabled, AccountNotSignedIn, ChooseAccount, NoProvider };
    Kind kind = Kind::None;
    QString service;
    QString extensionId;
    QString connectionId;
    QStringList candidates;
    QString message;
    bool operator==(const ListingRouteFailure &) const = default;
};

struct PlaylistItem {
    qint64 id = 0;
    qint64 playlistId = 0;
    int ordinal = 0;            // canonical 0-based position within the playlist
    QString trackPath;          // library resolve key; empty for pending/missing
    QString titleSnapshot;
    QString artistSnapshot;
    QString albumSnapshot;
    qint64 durationMs = 0;
    qint64 addedAt = 0;         // epoch seconds, first added
    qint64 modifiedAt = 0;      // epoch seconds, last edited
    QString comment;            // free-form note, e.g. "where this came from"
    QString sourceText;         // original import string ("Artist - Title — Album"); immutable, never overwritten by matching/replacement
    QString externalId;         // import source id (e.g. "youtube:ID"); link-back + dedup
    QString query;              // remembered search query used to add/edit it
    PlaylistItemStatus status = PlaylistItemStatus::Matched;
    QStringList candidatePaths; // MultiMatch: the import's close candidates,
                                // shown by the edit modal for a quick pick
    int fileRating0To100 = Rating::unset;      // underlying file tag rating for Unobserved rollback
    int effectiveRating0To100 = Rating::unset; // transient live/library rating for UI display
    QString occurrenceId, recordingId, boundSourceId, connectionId;
    std::optional<LocalFileIdentity> localFile;
    std::optional<LocalCatalogueIdentity> localCatalogue;
    std::optional<TrackListingIdentity> extensionListing;
    ExtensionSuppliedDisplay extensionSuppliedDisplay;
    ListingRouteFailure routeIssue;
    QByteArray coreBody;
};

struct Playlist {
    qint64 id = 0;
    QString name;
    QString comment;
    qint64 createdAt = 0;       // epoch seconds
    qint64 updatedAt = 0;       // epoch seconds
    int itemCount = 0;          // populated by list queries; not stored
    QString coreId, ordering;
};

Q_DECLARE_METATYPE(PlaylistItem)
Q_DECLARE_METATYPE(Playlist)
Q_DECLARE_METATYPE(QVector<PlaylistItem>)
