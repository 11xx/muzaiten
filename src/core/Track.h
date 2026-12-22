#pragma once

#include "core/ScanFile.h"

#include "core/MediaRef.h"
#include "core/MusicBrainzIds.h"
#include "core/Rating.h"

#include <QByteArray>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QtTypes>
#include <QMetaType>
#include <QVector>
#include <optional>

struct LocalFileIdentity {
    QString id;
    qint64 placementVersion = 0;
    ScanReadWitness observed{};
    bool adHoc = false;

    bool operator==(const LocalFileIdentity &) const = default;
};

struct LocalCatalogueIdentity {
    QString artistKey;
    QString albumKey;
    QStringList albumArtists;
    QString release;
    QString slot;
    QString recording;          // Original recording on the accepted plays-recording edge.
    QString canonicalRecording;
    QString observedRecording;
    QStringList sourceLinks;
    QStringList playLinks;

    bool operator==(const LocalCatalogueIdentity &) const = default;
};

struct TrackListingIdentity {
    QString service;
    QString key;
    QString ownerExtension;
    QString ownerAccount;
    QString instance;
    bool accountScoped = false;
};

struct EntityReference {
    QString service, item, key;
    bool operator==(const EntityReference &) const = default;
};

struct TrackEntityReferences {
    QString extension;
    QVector<EntityReference> artists;
    std::optional<EntityReference> release;
    QStringList artistNames;
    bool operator==(const TrackEntityReferences &) const = default;
};

struct ExtensionSuppliedDisplay {
    std::optional<QString> title;
    std::optional<QString> artist;
    std::optional<QString> album;
    std::optional<qint64> durationMs;

    bool operator==(const ExtensionSuppliedDisplay &) const = default;
};

struct Track {
    QString path;
    QString parentDir;
    QString filename;
    QString title;
    QString artistName;
    QString albumArtistName;
    QString albumTitle;
    // Sort/reading names (Picard titlesort/artistsort/albumartistsort/albumsort).
    // For non-Latin titles these often carry a romaji/kana reading; folded into
    // the search index to improve recall (e.g. "utada" → 宇多田ヒカル).
    QString titleSort;
    QString artistSort;
    QString albumArtistSort;
    QString albumSort;
    QString date;
    QString originalDate;
    int trackNumber = 0;
    int trackTotal = 0;
    int discNumber = 0;
    int discTotal = 0;
    qint64 durationMs = 0;
    int rating0To100 = Rating::unset;
    int effectiveRating0To100 = Rating::unset;
    Rating::Source ratingSource = Rating::Source::None;
    bool hasUserRating = false;
    int playCount = 0;
    MusicBrainzIds musicBrainz;
    qint64 fileSize = 0;
    qint64 fileMtime = 0;
    QString scanError;
    bool missing = false;
    QByteArray fullMetadataBlob;     // zstd(JSON) of the complete tag set; empty if not captured
    qint64 fullMetadataRawSize = 0;  // uncompressed length of the archive JSON
    // Technical audio properties (promoted from the metadata blob for fast access / search indexing)
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
    int bitDepth = 0;  // lossless sample bit depth; 0 = unknown / lossy
    QString codec;  // lower-cased codec, e.g. "flac", "vorbis", "alac"; falls
                    // back to the file extension when it already names the codec
    std::optional<LocalFileIdentity> localFile;
    std::optional<LocalCatalogueIdentity> localCatalogue;
    bool mpdCatalogue = false;

    QString queueOccurrenceId;
    QByteArray queueOccurrenceBody;

    // Non-secret extension source/artwork references; ephemeral stream URLs
    // and lease secrets are never stored on Track.
    QString extensionListingId;
    std::optional<TrackListingIdentity> extensionListing;
    QString extensionListingError;
    // Historical occurrence hint used to recover the account from the outbox.
    QString extensionConnectionId;
    QString extensionArtworkRef;
    QString extensionArtworkSha256;
    int extensionArtworkWidth = 0;
    int extensionArtworkHeight = 0;
    bool extensionArtworkProvisional = false;
    bool extensionArtworkRefDead = false;
    // A public fallback keeps its own scope even on a pinned occurrence.
    bool extensionArtworkPublicFallback = false;
    QString sourceAttribution;
    // In-memory hint of the service's reported like state ("like", "dislike",
    // "indifferent"), used for zero-cost preference sync at playback time.
    QString extensionLikeStatus;
    // Core personal preference annotation ("like", "dislike", or empty when cleared/unset).
    QString corePreference;
    bool hasCorePreference = false;
    // Non-secret catalogue item keys for "Go to album" and "Go to artist" navigation.
    QString extensionAlbumKey;
    QString extensionArtistKey;
    std::optional<TrackEntityReferences> extensionEntities;
    // Stated recording ISRC carried from extension metadata/catalogue (never minted by host).
    QString isrc;
    // Bitmask of display-only fields populated on a public row from an account-authenticated
    // playback reply. Sinks read display fields through persistedDisplayFields(Destination),
    // keeping masked fields for Private user sinks and dropping them for Shared boundaries.
    enum AccountDisplayField : quint32 {
        AccountDisplayNone = 0,
        AccountDisplayTitle = 1u << 0,
        AccountDisplayDuration = 1u << 1,
    };
    quint32 extensionAccountDisplayMask = AccountDisplayNone;
    // Extension and account (connection ID) that supplied masked display fields on a public row.
    // Empty when no masked fields exist or when multiple suppliers contributed.
    QString extensionAccountDisplayExtension;
    QString extensionAccountDisplayAccount;
    ExtensionSuppliedDisplay extensionSuppliedDisplay;

    enum class Destination {
        Private,
        Shared,
    };

    struct PersistedDisplayFields {
        QString title;
        QString artistName;
        QString albumArtistName;
        QString albumTitle;
        qint64 durationMs = 0;
    };

    bool isPublicExtensionListing() const
    {
        return extensionListing.has_value() && !extensionListing->accountScoped;
    }

    bool hasAccountDisplayMetadata() const
    {
        return extensionAccountDisplayMask != AccountDisplayNone;
    }

    void markAccountDisplayField(AccountDisplayField field, const QString &supplierExtension,
                                 const QString &supplierAccount)
    {
        if (field == AccountDisplayNone) return;
        const bool hadMask = extensionAccountDisplayMask != AccountDisplayNone;
        extensionAccountDisplayMask |= field;
        if (supplierExtension.isEmpty()) {
            extensionAccountDisplayExtension.clear();
            extensionAccountDisplayAccount.clear();
        } else if (!hadMask) {
            extensionAccountDisplayExtension = supplierExtension;
            extensionAccountDisplayAccount = supplierAccount;
        } else if (extensionAccountDisplayExtension != supplierExtension
                   || extensionAccountDisplayAccount != supplierAccount) {
            extensionAccountDisplayExtension.clear();
            extensionAccountDisplayAccount.clear();
        }
    }

    void clearAccountDisplayField(AccountDisplayField field)
    {
        extensionAccountDisplayMask &= ~static_cast<quint32>(field);
        if (extensionAccountDisplayMask == AccountDisplayNone) {
            extensionAccountDisplayExtension.clear();
            extensionAccountDisplayAccount.clear();
        }
    }

    bool accountDisplaySuppliedBy(const QString &extensionId, const QString &connectionId,
                                  const QSet<QString> &allowedConnections = {}) const
    {
        if (extensionAccountDisplayExtension.isEmpty() || extensionAccountDisplayExtension != extensionId)
            return false;
        if (extensionAccountDisplayAccount.isEmpty())
            return connectionId.isEmpty();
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
        if (destination == Destination::Shared && (hasServiceSource() || !extensionListingId.isEmpty())) {
            out.title.clear();
            out.durationMs = 0;
        }
        return out;
    }

    bool hasServiceSource() const
    {
        return !localFile && (extensionListing.has_value() || !extensionListingError.isEmpty()
            || isExtensionMedia(path));
    }

    QString effectivePreference() const
    {
        if (hasCorePreference) {
            return (corePreference == QLatin1String("like") || corePreference == QLatin1String("dislike"))
                ? corePreference
                : QString{};
        }
        return (extensionLikeStatus == QLatin1String("like") || extensionLikeStatus == QLatin1String("dislike"))
            ? extensionLikeStatus
            : QString{};
    }

    QString selectionKey() const
    {
        if (localCatalogue && localFile)
            return localCatalogue->albumKey + QChar(u'|') + localCatalogue->slot + QChar(u'|') + localFile->id;
        return path;
    }
};

// DSD (Direct Stream Digital) source formats: the .dsf and .dsdiff (.dff)
// containers. DSD needs a dedicated playback path — native bit-perfect to the
// DAC, or live DSD→PCM decode — distinct from ordinary PCM codecs, so callers
// branch on this. Track::codec is already the lower-cased extension; the
// toLower() guard just keeps the helper safe for ad-hoc callers.
inline bool isDsdCodec(const QString &codec)
{
    const QString c = codec.toLower();
    return c == QStringLiteral("dsf") || c == QStringLiteral("dff");
}

inline bool isDsdTrack(const Track &track)
{
    if (isDsdCodec(track.codec)) {
        return true;
    }
    // codec is unset for tracks built straight from a path (enqueue-by-path, the
    // file explorer, snapshots written before codec was persisted). Fall back to
    // the file extension — exactly what the scanner stores — so DSD detection
    // never silently fails and downgrades the track to PCM.
    if (track.codec.isEmpty()) {
        const qsizetype dot = track.path.lastIndexOf(QLatin1Char('.'));
        if (dot >= 0) {
            return isDsdCodec(track.path.mid(dot + 1));
        }
    }
    return false;
}

inline bool shouldReplaceExtensionArtworkRef(const QString &storedRef,
                                             const QString &storedSha256,
                                             bool storedProvisional,
                                             bool storedDead,
                                             const QString &incomingRef,
                                             const QString &incomingSha256,
                                             bool incomingProvisional,
                                             bool incomingIsFresherLive = false)
{
    if (incomingRef.isEmpty()) return false;
    if (storedRef.isEmpty() || storedDead) return true;
    // A provisional incoming ref never overwrites an existing non-provisional ref unless dead.
    if (incomingProvisional && !storedProvisional) return false;
    if (storedProvisional && !incomingProvisional) return true;
    if (storedRef == incomingRef) {
        return !incomingSha256.isEmpty() && storedSha256 != incomingSha256
            && (storedSha256.isEmpty() || incomingIsFresherLive);
    }
    return incomingIsFresherLive;
}

inline bool applyExtensionArtworkReplacement(QString &dstRef,
                                             QString &dstSha256,
                                             int &dstWidth,
                                             int &dstHeight,
                                             bool &dstProvisional,
                                             bool &dstDead,
                                             const QString &incomingRef,
                                             const QString &incomingSha256,
                                             int incomingWidth,
                                             int incomingHeight,
                                             bool incomingProvisional,
                                             bool incomingDead = false,
                                             bool incomingIsFresherLive = false)
{
    if (incomingDead) {
        if (!incomingRef.isEmpty() && dstRef == incomingRef && !dstDead) {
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
    if (!sameVersion || (!dstSha256.isEmpty() && dstSha256 != incomingSha256)) {
        dstWidth = dstHeight = 0;
    }
    dstRef = incomingRef;
    dstSha256 = incomingSha256;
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
    QString requestedRef;
    QString resolvedRef;
    QString sha256;
    bool provisional = false;
    QString albumKey = {};

    bool apply(QString &ref, QString &sha, int &width, int &height, bool &isProvisional, bool &dead) const
    {
        if (kind == Kind::Digest) {
            if (dead || ref.isEmpty() || ref != requestedRef || !sha.isEmpty() || sha256.isEmpty()) return false;
            sha = sha256;
            return true;
        }
        if (kind == Kind::Dead) {
            return applyExtensionArtworkReplacement(ref, sha, width, height, isProvisional, dead,
                                                     requestedRef, {}, 0, 0, false, true);
        }
        if (!ref.isEmpty() && ref != requestedRef && (!requestedRef.isEmpty() || ref != resolvedRef)) return false;
        return applyExtensionArtworkReplacement(ref, sha, width, height, isProvisional, dead,
                                                 resolvedRef, sha256, 0, 0, provisional, false, true);
    }
};

inline bool mergeExtensionArtwork(Track &dst, const QString &ref, const QString &sha, int width, int height,
                                  bool provisional, bool dead, bool publicFallback, bool fresherLive)
{
    if (ref.isEmpty()) return false;
    if (publicFallback != dst.extensionArtworkPublicFallback) {
        if (dead || (!dst.extensionArtworkRef.isEmpty() && !dst.extensionArtworkRefDead
                     && (publicFallback || (provisional && !dst.extensionArtworkProvisional)))) return false;
        dst.extensionArtworkRef.clear();
    }
    if (!applyExtensionArtworkReplacement(dst.extensionArtworkRef, dst.extensionArtworkSha256,
            dst.extensionArtworkWidth, dst.extensionArtworkHeight, dst.extensionArtworkProvisional,
            dst.extensionArtworkRefDead, ref, sha, width, height, provisional, dead, fresherLive)) return false;
    dst.extensionArtworkPublicFallback = publicFallback;
    return true;
}

Q_DECLARE_METATYPE(Track)
Q_DECLARE_METATYPE(QVector<Track>)
