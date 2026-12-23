#pragma once

#include "core/MediaRef.h"
#include "core/MusicBrainzIds.h"
#include "core/Rating.h"
#include "core/ScanFile.h"
#include "native/Utf8.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

struct LocalFileIdentity {
    std::string id;
    std::int64_t placementVersion = 0;
    ScanReadWitness observed{};
    bool adHoc = false;

    bool operator==(const LocalFileIdentity &) const = default;
};

struct LocalCatalogueIdentity {
    std::string artistKey;
    std::string albumKey;
    std::vector<std::string> albumArtists;
    std::string release;
    std::string slot;
    std::string recording;          // Original recording on the accepted plays-recording edge.
    std::string canonicalRecording;
    std::string observedRecording;
    std::vector<std::string> sourceLinks;
    std::vector<std::string> playLinks;

    bool operator==(const LocalCatalogueIdentity &) const = default;
};

struct TrackListingIdentity {
    std::string service;
    std::string key;
    std::string ownerExtension;
    std::string ownerAccount;
    std::string instance;
    bool accountScoped = false;

    bool operator==(const TrackListingIdentity &) const = default;
};

struct EntityReference {
    std::string service, item, key;
    bool operator==(const EntityReference &) const = default;
};

struct TrackEntityReferences {
    std::string extension;
    std::vector<EntityReference> artists;
    std::optional<EntityReference> release;
    std::vector<std::string> artistNames;
    bool operator==(const TrackEntityReferences &) const = default;
};

struct ExtensionSuppliedDisplay {
    std::optional<std::string> title;
    std::optional<std::string> artist;
    std::optional<std::string> album;
    std::optional<std::int64_t> durationMs;

    bool operator==(const ExtensionSuppliedDisplay &) const = default;
};

struct Track {
    std::string path;
    std::string parentDir;
    std::string filename;
    std::string title;
    std::string artistName;
    std::string albumArtistName;
    std::string albumTitle;
    // Sort/reading names (Picard titlesort/artistsort/albumartistsort/albumsort).
    // For non-Latin titles these often carry a romaji/kana reading; folded into
    // the search index to improve recall.
    std::string titleSort;
    std::string artistSort;
    std::string albumArtistSort;
    std::string albumSort;
    std::string date;
    std::string originalDate;
    int trackNumber = 0;
    int trackTotal = 0;
    int discNumber = 0;
    int discTotal = 0;
    std::int64_t durationMs = 0;
    int rating0To100 = Rating::unset;
    int effectiveRating0To100 = Rating::unset;
    Rating::Source ratingSource = Rating::Source::None;
    bool hasUserRating = false;
    int playCount = 0;
    MusicBrainzIds musicBrainz;
    std::int64_t fileSize = 0;
    std::int64_t fileMtime = 0;
    std::string scanError;
    bool missing = false;
    std::vector<std::uint8_t> fullMetadataBlob;     // zstd(JSON) of the complete tag set; empty if not captured
    std::int64_t fullMetadataRawSize = 0;  // uncompressed length of the archive JSON
    // Technical audio properties (promoted from the metadata blob for fast access / search indexing)
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
    int bitDepth = 0;  // lossless sample bit depth; 0 = unknown / lossy
    std::string codec;  // lower-cased codec, e.g. "flac", "vorbis", "alac"; falls
                        // back to the file extension when it already names the codec
    std::optional<LocalFileIdentity> localFile;
    std::optional<LocalCatalogueIdentity> localCatalogue;
    bool mpdCatalogue = false;

    std::string queueOccurrenceId;
    std::vector<std::uint8_t> queueOccurrenceBody;

    // Non-secret extension source/artwork references; ephemeral stream URLs
    // and lease secrets are never stored on Track.
    std::string extensionListingId;
    std::optional<TrackListingIdentity> extensionListing;
    std::string extensionListingError;
    // Historical occurrence hint used to recover the account from the outbox.
    std::string extensionConnectionId;
    std::string extensionArtworkRef;
    std::string extensionArtworkSha256;
    int extensionArtworkWidth = 0;
    int extensionArtworkHeight = 0;
    bool extensionArtworkProvisional = false;
    bool extensionArtworkRefDead = false;
    // A public fallback keeps its own scope even on a pinned occurrence.
    bool extensionArtworkPublicFallback = false;
    std::string sourceAttribution;
    // In-memory hint of the service's reported like state ("like", "dislike",
    // "indifferent"), used for zero-cost preference sync at playback time.
    std::string extensionLikeStatus;
    // Core personal preference annotation ("like", "dislike", or empty when cleared/unset).
    std::string corePreference;
    bool hasCorePreference = false;
    // Non-secret catalogue item keys for "Go to album" and "Go to artist" navigation.
    std::string extensionAlbumKey;
    std::string extensionArtistKey;
    std::optional<TrackEntityReferences> extensionEntities;
    // Stated recording ISRC carried from extension metadata/catalogue (never minted by host).
    std::string isrc;
    // Bitmask of display-only fields populated on a public row from an account-authenticated
    // playback reply. Sinks read display fields through persistedDisplayFields(Destination),
    // keeping masked fields for Private user sinks and dropping them for Shared boundaries.
    enum AccountDisplayField : std::uint32_t {
        AccountDisplayNone = 0,
        AccountDisplayTitle = 1u << 0,
        AccountDisplayDuration = 1u << 1,
    };
    std::uint32_t extensionAccountDisplayMask = AccountDisplayNone;
    // Extension and account (connection ID) that supplied masked display fields on a public row.
    // Empty when no masked fields exist or when multiple suppliers contributed.
    std::string extensionAccountDisplayExtension;
    std::string extensionAccountDisplayAccount;
    ExtensionSuppliedDisplay extensionSuppliedDisplay;

    enum class Destination {
        Private,
        Shared,
    };

    struct PersistedDisplayFields {
        std::string title;
        std::string artistName;
        std::string albumArtistName;
        std::string albumTitle;
        std::int64_t durationMs = 0;
    };

    bool isPublicExtensionListing() const
    {
        return extensionListing.has_value() && !extensionListing->accountScoped;
    }

    bool hasAccountDisplayMetadata() const
    {
        return extensionAccountDisplayMask != AccountDisplayNone;
    }

    void markAccountDisplayField(AccountDisplayField field, std::string_view supplierExtension,
                                 std::string_view supplierAccount)
    {
        if (field == AccountDisplayNone) return;
        const bool hadMask = extensionAccountDisplayMask != AccountDisplayNone;
        extensionAccountDisplayMask |= field;
        if (supplierExtension.empty()) {
            extensionAccountDisplayExtension.clear();
            extensionAccountDisplayAccount.clear();
        } else if (!hadMask) {
            extensionAccountDisplayExtension.assign(supplierExtension);
            extensionAccountDisplayAccount.assign(supplierAccount);
        } else if (extensionAccountDisplayExtension != supplierExtension
                   || extensionAccountDisplayAccount != supplierAccount) {
            extensionAccountDisplayExtension.clear();
            extensionAccountDisplayAccount.clear();
        }
    }

    void clearAccountDisplayField(AccountDisplayField field)
    {
        extensionAccountDisplayMask &= ~static_cast<std::uint32_t>(field);
        if (extensionAccountDisplayMask == AccountDisplayNone) {
            extensionAccountDisplayExtension.clear();
            extensionAccountDisplayAccount.clear();
        }
    }

    bool accountDisplaySuppliedBy(std::string_view extensionId, std::string_view connectionId,
                                  const std::unordered_set<std::string> &allowedConnections = {}) const
    {
        if (extensionAccountDisplayExtension.empty() || extensionAccountDisplayExtension != extensionId)
            return false;
        if (extensionAccountDisplayAccount.empty())
            return connectionId.empty();
        return extensionAccountDisplayAccount == connectionId
            || allowedConnections.contains(extensionAccountDisplayAccount);
    }

    // Display fields leaving the live playing-row display. Private destinations (user history,
    // scrobbles, queue snapshots, playlists, clipboard, local radio) keep the row's display
    // fields. Shared boundaries resolve extension listing rows through sharedExtensionDisplayFields
    // using held public catalogue metadata; calling Destination::Shared directly fails closed by
    // omitting title and duration on extension rows.
    PersistedDisplayFields persistedDisplayFields(Destination destination) const
    {
        PersistedDisplayFields out{title, artistName, albumArtistName, albumTitle, durationMs};
        if (destination == Destination::Shared && (hasServiceSource() || !extensionListingId.empty())) {
            out.title.clear();
            out.durationMs = 0;
        }
        return out;
    }

    bool hasServiceSource() const
    {
        return !localFile && (extensionListing.has_value() || !extensionListingError.empty()
            || isExtensionMedia(path));
    }

    std::string effectivePreference() const
    {
        if (hasCorePreference) {
            return (corePreference == "like" || corePreference == "dislike")
                ? corePreference
                : std::string{};
        }
        return (extensionLikeStatus == "like" || extensionLikeStatus == "dislike")
            ? extensionLikeStatus
            : std::string{};
    }

    std::string selectionKey() const
    {
        if (localCatalogue && localFile)
            return localCatalogue->albumKey + '|' + localCatalogue->slot + '|' + localFile->id;
        return path;
    }
};

// DSD (Direct Stream Digital) source formats: the .dsf and .dsdiff (.dff)
// containers. DSD needs a dedicated playback path (native bit-perfect to the
// DAC, or live DSD to PCM decode), distinct from ordinary PCM codecs.
inline bool isDsdCodec(std::string_view codec)
{
    const std::string c = muzaiten::native::toLowerAscii(codec);
    return c == "dsf" || c == "dff";
}

inline bool isDsdTrack(const Track &track)
{
    if (isDsdCodec(track.codec)) {
        return true;
    }
    // codec is unset for tracks built straight from a path (enqueue-by-path, the
    // file explorer, snapshots written before codec was persisted). Fall back to
    // the file extension so DSD detection never silently fails.
    if (track.codec.empty()) {
        const std::size_t dot = track.path.rfind('.');
        if (dot != std::string::npos) {
            return isDsdCodec(std::string_view(track.path).substr(dot + 1));
        }
    }
    return false;
}

inline bool shouldReplaceExtensionArtworkRef(std::string_view storedRef,
                                             std::string_view storedSha256,
                                             bool storedProvisional,
                                             bool storedDead,
                                             std::string_view incomingRef,
                                             std::string_view incomingSha256,
                                             bool incomingProvisional,
                                             bool incomingIsFresherLive = false)
{
    if (incomingRef.empty()) return false;
    if (storedRef.empty() || storedDead) return true;
    // A provisional incoming ref never overwrites an existing non-provisional ref unless dead.
    if (incomingProvisional && !storedProvisional) return false;
    if (storedProvisional && !incomingProvisional) return true;
    if (storedRef == incomingRef) {
        return !incomingSha256.empty() && storedSha256 != incomingSha256
            && (storedSha256.empty() || incomingIsFresherLive);
    }
    return incomingIsFresherLive;
}

inline bool applyExtensionArtworkReplacement(std::string &dstRef,
                                             std::string &dstSha256,
                                             int &dstWidth,
                                             int &dstHeight,
                                             bool &dstProvisional,
                                             bool &dstDead,
                                             std::string_view incomingRef,
                                             std::string_view incomingSha256,
                                             int incomingWidth,
                                             int incomingHeight,
                                             bool incomingProvisional,
                                             bool incomingDead = false,
                                             bool incomingIsFresherLive = false)
{
    if (incomingDead) {
        if (!incomingRef.empty() && dstRef == incomingRef && !dstDead) {
            dstDead = true;
            dstSha256.clear();
            dstWidth = dstHeight = 0;
            return true;
        }
        return false;
    }
    if (!shouldReplaceExtensionArtworkRef(dstRef, dstSha256, dstProvisional, dstDead,
                                          incomingRef, incomingSha256, incomingProvisional,
                                          incomingIsFresherLive)) {
        return false;
    }
    // A reused locator can refer to a different version or representation.
    const bool sameVersion = dstRef == incomingRef && !dstDead && dstProvisional == incomingProvisional;
    if (sameVersion && ((incomingWidth > 0 && incomingWidth < dstWidth)
                        || (incomingHeight > 0 && incomingHeight < dstHeight))) return false;
    if (!sameVersion || (!dstSha256.empty() && dstSha256 != incomingSha256)) {
        dstWidth = dstHeight = 0;
    }
    dstRef.assign(incomingRef);
    dstSha256.assign(incomingSha256);
    if (incomingWidth > 0) dstWidth = incomingWidth;
    if (incomingHeight > 0) dstHeight = incomingHeight;
    dstProvisional = incomingProvisional;
    dstDead = false;
    return true;
}

// A completion applies to the requested version of one subject. A digest alone
// can fill an absent hint but cannot establish freshness or revive a dead ref.
struct ExtensionArtworkUpdate {
    enum class Kind { Digest, Dead, Heal };
    Kind kind;
    std::string requestedRef;
    std::string resolvedRef;
    std::string sha256;
    bool provisional = false;
    std::string albumKey = {};

    bool apply(std::string &ref, std::string &sha, int &width, int &height, bool &isProvisional, bool &dead) const
    {
        if (kind == Kind::Digest) {
            if (dead || ref.empty() || ref != requestedRef || !sha.empty() || sha256.empty()) return false;
            sha = sha256;
            return true;
        }
        if (kind == Kind::Dead) {
            return applyExtensionArtworkReplacement(ref, sha, width, height, isProvisional, dead,
                                                     requestedRef, {}, 0, 0, false, true);
        }
        if (!ref.empty() && ref != requestedRef && (!requestedRef.empty() || ref != resolvedRef)) return false;
        return applyExtensionArtworkReplacement(ref, sha, width, height, isProvisional, dead,
                                                 resolvedRef, sha256, 0, 0, provisional, false, true);
    }
};

inline bool mergeExtensionArtwork(Track &dst, std::string_view ref, std::string_view sha, int width, int height,
                                  bool provisional, bool dead, bool publicFallback, bool fresherLive)
{
    if (ref.empty()) return false;
    if (publicFallback != dst.extensionArtworkPublicFallback) {
        if (dead || (!dst.extensionArtworkRef.empty() && !dst.extensionArtworkRefDead
                     && (publicFallback || (provisional && !dst.extensionArtworkProvisional)))) return false;
        dst.extensionArtworkRef.clear();
    }
    if (!applyExtensionArtworkReplacement(dst.extensionArtworkRef, dst.extensionArtworkSha256,
            dst.extensionArtworkWidth, dst.extensionArtworkHeight, dst.extensionArtworkProvisional,
            dst.extensionArtworkRefDead, ref, sha, width, height, provisional, dead, fresherLive)) return false;
    dst.extensionArtworkPublicFallback = publicFallback;
    return true;
}
