#pragma once

#include "core/ScanFile.h"

#include "core/MediaRef.h"
#include "core/MusicBrainzIds.h"
#include "core/Rating.h"

#include <QByteArray>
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
    QString sourceAttribution;
    // In-memory hint of the service's reported like state ("like", "dislike",
    // "indifferent"), used for zero-cost preference sync at playback time.
    QString extensionLikeStatus;
    // Non-secret catalogue item keys for "Go to album" and "Go to artist" navigation.
    QString extensionAlbumKey;
    QString extensionArtistKey;
    // Stated recording ISRC carried from extension metadata/catalogue (never minted by host).
    QString isrc;
    // Bitmask of display-only fields populated on a public row from an account-authenticated
    // playback reply. Persistence, caches, delivery, and exports read display fields through
    // persistedDisplayFields(), which drops masked fields when the row is public.
    enum AccountDisplayField : quint32 {
        AccountDisplayNone = 0,
        AccountDisplayTitle = 1u << 0,
        AccountDisplayDuration = 1u << 1,
    };
    quint32 extensionAccountDisplayMask = AccountDisplayNone;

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

    // Single accessor for display fields leaving the live playing-row display (history,
    // scrobble/report payloads, queue snapshots, playlist mirrors, caches, evidence, exports).
    PersistedDisplayFields persistedDisplayFields() const
    {
        PersistedDisplayFields out{title, artistName, albumArtistName, albumTitle, durationMs};
        if (isPublicExtensionListing()) {
            if (extensionAccountDisplayMask & AccountDisplayTitle) out.title.clear();
            if (extensionAccountDisplayMask & AccountDisplayDuration) out.durationMs = 0;
        }
        return out;
    }

    bool hasServiceSource() const
    {
        return !localFile && (extensionListing.has_value() || !extensionListingError.isEmpty()
            || isExtensionMedia(path));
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

Q_DECLARE_METATYPE(Track)
Q_DECLARE_METATYPE(QVector<Track>)
