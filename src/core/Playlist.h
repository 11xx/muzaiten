#pragma once

#include "core/Track.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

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
    std::string service;
    std::string extensionId;
    std::string connectionId;
    std::vector<std::string> candidates;
    std::string message;
    bool operator==(const ListingRouteFailure &) const = default;
};

struct PlaylistItem {
    std::int64_t id = 0;
    std::int64_t playlistId = 0;
    int ordinal = 0;            // canonical 0-based position within the playlist
    std::string trackPath;      // library resolve key; empty for pending/missing
    std::string titleSnapshot;
    std::string artistSnapshot;
    std::string albumSnapshot;
    std::int64_t durationMs = 0;
    std::int64_t addedAt = 0;         // epoch seconds, first added
    std::int64_t modifiedAt = 0;      // epoch seconds, last edited
    std::string comment;              // free-form note, e.g. "where this came from"
    std::string sourceText;           // original import string; immutable, never overwritten by matching/replacement
    std::string externalId;           // import source id (e.g. "youtube:ID"); link-back + dedup
    std::string query;                // remembered search query used to add/edit it
    PlaylistItemStatus status = PlaylistItemStatus::Matched;
    std::vector<std::string> candidatePaths; // MultiMatch: the import's close candidates
    int fileRating0To100 = Rating::unset;      // underlying file tag rating for Unobserved rollback
    int effectiveRating0To100 = Rating::unset; // transient live/library rating for UI display
    std::string occurrenceId, recordingId, boundSourceId, connectionId;
    std::optional<LocalFileIdentity> localFile;
    std::optional<LocalCatalogueIdentity> localCatalogue;
    std::optional<TrackListingIdentity> extensionListing;
    ExtensionSuppliedDisplay extensionSuppliedDisplay;
    ListingRouteFailure routeIssue;
    std::vector<std::uint8_t> coreBody;
};

struct Playlist {
    std::int64_t id = 0;
    std::string name;
    std::string comment;
    std::int64_t createdAt = 0;       // epoch seconds
    std::int64_t updatedAt = 0;       // epoch seconds
    int itemCount = 0;                // populated by list queries; not stored
    std::string coreId, ordering;
    std::string revision;             // Core storage: changes with every edit of the playlist
};
