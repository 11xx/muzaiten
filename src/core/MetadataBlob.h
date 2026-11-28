#pragma once

#include "core/Rating.h"

#include <QByteArray>
#include <QMap>
#include <QString>
#include <QStringList>
#include <QStringView>
#include <QtTypes>
#include <expected>
#include <optional>

// Complete, format-agnostic metadata captured from an audio file: every text
// tag (including Picard/MusicBrainz and custom tags) plus the technical audio
// properties. Serialized to JSON and zstd-compressed for per-track archival
// storage. Images are intentionally excluded.
namespace MetadataBlob {

struct FullMetadata {
    QMap<QString, QStringList> tags;
    int bitrateKbps = 0;
    int sampleRateHz = 0;
    int channels = 0;
    int bitDepth = 0;  // lossless sample bit depth; 0 = unknown / lossy
    QString codec;
    bool rawRatingFields = false;  // both rating fields inspected in their native header
    std::optional<quint32> ratingStream;
    bool ratingWholeStreamFile = false;

    bool operator==(const FullMetadata &) const = default;
};

struct Encoded {
    QByteArray data;     // zstd frame of the compact JSON
    qint64 rawSize = 0;  // uncompressed JSON length
};

bool isEmpty(const FullMetadata &metadata);

// Compact JSON of the metadata, zstd-compressed (level 3).
Encoded encode(const FullMetadata &metadata);

// Inverse of encode(). rawSize is a hint/fallback; the zstd frame carries its
// own content size and is preferred when available.
FullMetadata decode(const QByteArray &blob, qint64 rawSize = 0);

enum class DecodeError { InvalidArchive, TooLarge };

// For consumers that need to distinguish an unreadable archive from empty tags.
std::expected<FullMetadata, DecodeError> decodeChecked(const QByteArray &blob, qint64 rawSize,
                                                      qint64 maxDecodedBytes);

struct CapturedSummary {
    QString title;
    QString artistName;
    QString albumArtistName;
    QString albumTitle;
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
    int sampleRateHz = 0;
    int bitrateKbps = 0;
    int channels = 0;
    int bitDepth = 0;
    QString codec;
    int rating0To100 = Rating::unset;
    Rating::Source ratingSource = Rating::Source::None;
    QString mbArtistId;
    QString mbAlbumArtistId;
    QString mbReleaseId;
    QString mbReleaseGroupId;
    QString mbRecordingId;
    QString mbTrackId;
    QString mbWorkId;
    QStringList foldedGenres;
    QStringList mediaTags;
};

// Projects display, sort, rating, technical, and MusicBrainz fields directly
// from a decoded MetadataBlob capture without constructing a TagLib PropertyMap.
CapturedSummary summarizeCaptured(const FullMetadata &capture, QStringView filename);

} // namespace MetadataBlob
