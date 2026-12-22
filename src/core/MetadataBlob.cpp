#include "core/MetadataBlob.h"

#include "core/FileRatingObservation.h"
#include "core/GenreTags.h"
#include "native/Json.h"

#include <zstd.h>

#include <cmath>
#include <limits>
#include <memory>

namespace {

constexpr int kCompressionLevel = 3;

constexpr auto kTagsKey = "tags";
constexpr auto kRawRatingsKey = "rawRatingFields";
constexpr auto kTechKey = "tech";
constexpr auto kBitrateKey = "bitrate";
constexpr auto kSampleRateKey = "sampleRate";
constexpr auto kChannelsKey = "channels";
constexpr auto kBitDepthKey = "bitDepth";
constexpr auto kCodecKey = "codec";

QByteArray toJson(const MetadataBlob::FullMetadata &metadata)
{
    using muzaiten::native::Json;

    Json tags = Json::object();
    for (auto it = metadata.tags.constBegin(); it != metadata.tags.constEnd(); ++it) {
        Json values = Json::array();
        for (const QString &value : it.value()) {
            values.push_back(value.toStdString());
        }
        tags[it.key().toStdString()] = std::move(values);
    }

    Json tech = Json::object();
    tech[kBitrateKey] = metadata.bitrateKbps;
    tech[kSampleRateKey] = metadata.sampleRateHz;
    tech[kChannelsKey] = metadata.channels;
    tech[kBitDepthKey] = metadata.bitDepth;
    tech[kCodecKey] = metadata.codec.toStdString();

    Json root = Json::object();
    root[kTagsKey] = std::move(tags);
    root[kTechKey] = std::move(tech);
    if (metadata.rawRatingFields)
        root[kRawRatingsKey] = true;
    if (metadata.ratingStream) {
        root["ratingStream"] = static_cast<int64_t>(*metadata.ratingStream);
        root["ratingWholeStreamFile"] = metadata.ratingWholeStreamFile;
    }
    const std::string dumped = muzaiten::native::dumpJson(root);
    return QByteArray(dumped.data(), static_cast<qsizetype>(dumped.size()));
}

MetadataBlob::FullMetadata fromJson(const muzaiten::native::Json &root)
{
    MetadataBlob::FullMetadata metadata;
    if (!root.is_object()) {
        return metadata;
    }

    if (const auto *tags = muzaiten::native::getObject(root, kTagsKey)) {
        for (auto it = tags->begin(); it != tags->end(); ++it) {
            QStringList values;
            if (it.value().is_array()) {
                values.reserve(static_cast<qsizetype>(it.value().size()));
                for (const auto &value : it.value()) {
                    if (value.is_string()) {
                        values.append(QString::fromStdString(value.get<std::string>()));
                    } else {
                        values.append(QString{});
                    }
                }
            }
            metadata.tags.insert(QString::fromStdString(it.key()), std::move(values));
        }
    }

    if (const auto *tech = muzaiten::native::getObject(root, kTechKey)) {
        metadata.bitrateKbps = static_cast<int>(muzaiten::native::getInt64(*tech, kBitrateKey, 0));
        metadata.sampleRateHz = static_cast<int>(muzaiten::native::getInt64(*tech, kSampleRateKey, 0));
        metadata.channels = static_cast<int>(muzaiten::native::getInt64(*tech, kChannelsKey, 0));
        metadata.bitDepth = static_cast<int>(muzaiten::native::getInt64(*tech, kBitDepthKey, 0));
        metadata.codec = QString::fromStdString(muzaiten::native::getString(*tech, kCodecKey));
    }
    metadata.rawRatingFields = muzaiten::native::getBool(root, kRawRatingsKey, false);
    const int64_t stream = muzaiten::native::getInt64(root, "ratingStream", -1);
    if (stream >= 0 && stream <= static_cast<int64_t>(std::numeric_limits<quint32>::max())) {
        metadata.ratingStream = static_cast<quint32>(stream);
        metadata.ratingWholeStreamFile = muzaiten::native::getBool(root, "ratingWholeStreamFile", false);
    }
    return metadata;
}

} // namespace

namespace MetadataBlob {

bool isEmpty(const FullMetadata &metadata)
{
    return metadata.tags.isEmpty() && metadata.bitrateKbps == 0 && metadata.sampleRateHz == 0
        && metadata.channels == 0 && metadata.bitDepth == 0 && metadata.codec.isEmpty();
}

namespace {
ZSTD_CCtx *threadCCtx()
{
    thread_local std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx(ZSTD_createCCtx(), &ZSTD_freeCCtx);
    return ctx.get();
}

ZSTD_DCtx *threadDCtx()
{
    thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), &ZSTD_freeDCtx);
    return ctx.get();
}
} // namespace

Encoded encode(const FullMetadata &metadata)
{
    const QByteArray json = toJson(metadata);

    Encoded encoded;
    encoded.rawSize = json.size();

    const size_t bound = ZSTD_compressBound(static_cast<size_t>(json.size()));
    if (bound == 0 || bound > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return {};
    }
    QByteArray compressed(static_cast<int>(bound), Qt::Uninitialized);
    ZSTD_CCtx *cctx = threadCCtx();
    const size_t written = cctx
        ? ZSTD_compressCCtx(cctx, compressed.data(), bound, json.constData(),
                            static_cast<size_t>(json.size()), kCompressionLevel)
        : ZSTD_compress(compressed.data(), bound, json.constData(),
                        static_cast<size_t>(json.size()), kCompressionLevel);
    if (ZSTD_isError(written)) {
        return {};
    }
    compressed.resize(static_cast<int>(written));
    encoded.data = compressed;
    return encoded;
}

namespace {

std::expected<QByteArray, DecodeError> decompress(const QByteArray &blob, qint64 rawSize,
                                                 qint64 maxDecodedBytes)
{
    if (blob.isEmpty())
        return std::unexpected(DecodeError::InvalidArchive);

    unsigned long long contentSize = ZSTD_getFrameContentSize(blob.constData(), static_cast<size_t>(blob.size()));
    if (contentSize == ZSTD_CONTENTSIZE_ERROR)
        return std::unexpected(DecodeError::InvalidArchive);
    if (contentSize == ZSTD_CONTENTSIZE_UNKNOWN) {
        contentSize = rawSize > 0 ? static_cast<unsigned long long>(rawSize) : 0;
    }
    if (contentSize == 0)
        return std::unexpected(DecodeError::InvalidArchive);
    if (maxDecodedBytes < 0 || contentSize > static_cast<unsigned long long>(maxDecodedBytes)
        || contentSize > static_cast<unsigned long long>(std::numeric_limits<int>::max()))
        return std::unexpected(DecodeError::TooLarge);

    // Use a single value for both the allocation and the decompress capacity so
    // the two can never disagree (the source of the truncation/overflow risk).
    const int dstSize = static_cast<int>(contentSize);
    QByteArray json(dstSize, Qt::Uninitialized);
    ZSTD_DCtx *dctx = threadDCtx();
    const size_t written = dctx
        ? ZSTD_decompressDCtx(dctx, json.data(), static_cast<size_t>(dstSize),
                              blob.constData(), static_cast<size_t>(blob.size()))
        : ZSTD_decompress(json.data(), static_cast<size_t>(dstSize),
                          blob.constData(), static_cast<size_t>(blob.size()));
    if (ZSTD_isError(written))
        return std::unexpected(DecodeError::InvalidArchive);
    json.resize(static_cast<int>(written));
    return json;
}

} // namespace

FullMetadata decode(const QByteArray &blob, qint64 rawSize)
{
    constexpr qint64 maxDecodedBytes = 64 * 1024 * 1024;
    const auto json = decompress(blob, rawSize, maxDecodedBytes);
    if (!json) {
        return FullMetadata{};
    }
    const auto parsed = muzaiten::native::parseJson(
        std::string_view(json->constData(), static_cast<size_t>(json->size())),
        static_cast<size_t>(maxDecodedBytes));
    return (parsed && parsed->is_object()) ? fromJson(*parsed) : FullMetadata{};
}

std::expected<FullMetadata, DecodeError> decodeChecked(const QByteArray &blob, qint64 rawSize,
                                                      qint64 maxDecodedBytes)
{
    if (maxDecodedBytes <= 0 || maxDecodedBytes > std::numeric_limits<int>::max()
        || rawSize > maxDecodedBytes
        || static_cast<size_t>(blob.size()) > ZSTD_compressBound(static_cast<size_t>(maxDecodedBytes)))
        return std::unexpected(DecodeError::TooLarge);
    if (rawSize < 0 || ZSTD_findFrameCompressedSize(blob.constData(), static_cast<size_t>(blob.size()))
        != static_cast<size_t>(blob.size()))
        return std::unexpected(DecodeError::InvalidArchive);
    const auto json = decompress(blob, rawSize, maxDecodedBytes);
    if (!json)
        return std::unexpected(json.error());
    if (rawSize > 0 && rawSize != json->size())
        return std::unexpected(DecodeError::InvalidArchive);

    const auto parsed = muzaiten::native::parseJson(
        std::string_view(json->constData(), static_cast<size_t>(json->size())),
        static_cast<size_t>(maxDecodedBytes));
    if (!parsed || !parsed->is_object())
        return std::unexpected(DecodeError::InvalidArchive);
    const auto &root = *parsed;
    const auto *tags = muzaiten::native::getObject(root, kTagsKey);
    const auto *rawRatings = muzaiten::native::findField(root, kRawRatingsKey);
    if (!tags || (rawRatings != nullptr && !rawRatings->is_boolean()))
        return std::unexpected(DecodeError::InvalidArchive);
    const auto *stream = muzaiten::native::findField(root, "ratingStream");
    const auto *whole = muzaiten::native::findField(root, "ratingWholeStreamFile");
    if (stream != nullptr || whole != nullptr) {
        const auto serial = stream != nullptr ? muzaiten::native::getInt64(*stream) : std::nullopt;
        const bool hasRawRatings = rawRatings != nullptr && rawRatings->is_boolean() && rawRatings->get<bool>();
        if (!hasRawRatings || !serial.has_value() || *serial < 0
            || *serial > static_cast<int64_t>(std::numeric_limits<quint32>::max())
            || whole == nullptr || !whole->is_boolean())
            return std::unexpected(DecodeError::InvalidArchive);
    }
    for (auto it = tags->begin(); it != tags->end(); ++it) {
        if (it.key().empty() || !it.value().is_array())
            return std::unexpected(DecodeError::InvalidArchive);
        for (const auto &value : it.value())
            if (!value.is_string())
                return std::unexpected(DecodeError::InvalidArchive);
    }
    return fromJson(root);
}

CapturedSummary summarizeCaptured(const FullMetadata &capture, QStringView filename)
{
    const auto findValues = [&](QLatin1StringView key) -> const QStringList * {
        const auto exact = capture.tags.constFind(QString(key));
        if (exact != capture.tags.constEnd()) return &exact.value();
        for (auto it = capture.tags.constBegin(); it != capture.tags.constEnd(); ++it) {
            if (it.key().compare(key, Qt::CaseInsensitive) == 0) return &it.value();
        }
        return nullptr;
    };
    const auto firstOf = [&](std::initializer_list<QLatin1StringView> keys) -> QString {
        for (const auto key : keys) {
            if (const auto *values = findValues(key); values && !values->isEmpty()) {
                const QString value = values->front().trimmed();
                if (!value.isEmpty()) return value;
            }
        }
        return {};
    };
    const auto joinOf = [&](std::initializer_list<QLatin1StringView> keys, QStringView separator) -> QString {
        for (const auto key : keys) {
            if (const auto *values = findValues(key)) {
                QStringList nonEmpty;
                nonEmpty.reserve(values->size());
                for (const QString &entry : *values) {
                    const QString trimmed = entry.trimmed();
                    if (!trimmed.isEmpty()) nonEmpty.append(trimmed);
                }
                if (!nonEmpty.isEmpty()) return nonEmpty.join(separator);
            }
        }
        return {};
    };
    const auto rawExact = [&](QLatin1StringView key, QStringView separator) -> QString {
        const auto it = capture.tags.constFind(QString(key));
        if (it == capture.tags.constEnd()) return {};
        QStringList nonEmpty;
        nonEmpty.reserve(it.value().size());
        for (const QString &entry : it.value()) {
            const QString trimmed = entry.trimmed();
            if (!trimmed.isEmpty()) nonEmpty.append(trimmed);
        }
        return nonEmpty.join(separator);
    };
    const auto firstInt = [&](std::initializer_list<QLatin1StringView> keys) -> int {
        const QString value = firstOf(keys);
        bool ok = false;
        const int parsed = value.toInt(&ok);
        return ok ? parsed : 0;
    };
    const auto firstTrackPart = [&](std::initializer_list<QLatin1StringView> keys) -> int {
        const QString value = firstOf(keys);
        const qsizetype slash = value.indexOf(u'/');
        const QStringView first = slash >= 0 ? QStringView(value).left(slash) : QStringView(value);
        bool ok = false;
        const int parsed = first.toInt(&ok);
        return ok ? parsed : 0;
    };
    const auto sortName = [&](QLatin1StringView primaryKey, QLatin1StringView latinKey) -> QString {
        const QString primary = firstOf({primaryKey});
        const QString latin = firstOf({latinKey});
        if (latin.isEmpty() || latin == primary) return primary;
        return primary.isEmpty() ? latin : primary + u' ' + latin;
    };

    const qsizetype lastDot = filename.lastIndexOf(u'.');
    const QString suffix = lastDot > 0 ? filename.mid(lastDot + 1).toString().toLower() : QString{};
    const QString baseName = lastDot >= 0 ? filename.left(lastDot).toString() : filename.toString();

    const bool mp4 = capture.codec == QLatin1String("alac") || capture.codec == QLatin1String("aac")
        || suffix == QLatin1String("mp4") || suffix == QLatin1String("m4a") || suffix == QLatin1String("m4b");
    const QStringView separator = mp4 ? QStringView(u", ") : QStringView(u"; ");

    CapturedSummary out;
    out.title = rawExact(QLatin1String("TITLE"), separator);
    out.artistName = rawExact(QLatin1String("ARTIST"), u"; ");
    out.albumTitle = rawExact(QLatin1String("ALBUM"), separator);
    out.date = firstOf({QLatin1String("DATE")});
    out.sampleRateHz = capture.sampleRateHz;
    out.bitrateKbps = capture.bitrateKbps;
    out.channels = capture.channels;
    out.bitDepth = capture.bitDepth;
    out.codec = !capture.codec.isEmpty() ? capture.codec : suffix;

    out.albumArtistName = joinOf({
        QLatin1String("ALBUMARTIST"),
        QLatin1String("ALBUM ARTIST"),
        QLatin1String("ALBUM_ARTIST"),
    }, u"; ");
    if (out.albumArtistName.isEmpty()) out.albumArtistName = out.artistName;

    out.titleSort = sortName(QLatin1String("TITLESORT"), QLatin1String("TITLESORTEN"));
    out.artistSort = sortName(QLatin1String("ARTISTSORT"), QLatin1String("ARTISTSORTEN"));
    out.albumArtistSort = sortName(QLatin1String("ALBUMARTISTSORT"), QLatin1String("ALBUMARTISTSORTEN"));
    out.albumSort = sortName(QLatin1String("ALBUMSORT"), QLatin1String("ALBUMSORTEN"));

    if (const auto exact = muzaiten::observeFileRating(capture).value) {
        out.rating0To100 = *exact;
        out.ratingSource = Rating::Source::MusicBeeCompatible;
    } else {
        const QString rating = firstOf({QLatin1String("RATING")});
        bool parsedRating = false;
        if (!rating.isEmpty()) {
            const int value = rating.toInt(&parsedRating);
            if (parsedRating) {
                out.rating0To100 = Rating::normalized0To100(value);
                out.ratingSource = Rating::Source::MusicBeeCompatible;
            }
        }
        if (!parsedRating) {
            const QString fmps = firstOf({QLatin1String("FMPS_RATING")});
            if (!fmps.isEmpty()) {
                bool ok = false;
                const double value = fmps.toDouble(&ok);
                if (ok) {
                    out.rating0To100 = Rating::normalized0To100(static_cast<int>(std::lround(value * 100.0)));
                    out.ratingSource = Rating::Source::VorbisRating;
                }
            }
        }
    }

    out.trackNumber = firstTrackPart({QLatin1String("TRACKNUMBER"), QLatin1String("TRACK")});
    out.trackTotal = firstInt({QLatin1String("TRACKTOTAL"), QLatin1String("TOTALTRACKS")});
    out.discNumber = firstTrackPart({QLatin1String("DISCNUMBER"), QLatin1String("DISC")});
    out.discTotal = firstInt({QLatin1String("DISCTOTAL"), QLatin1String("TOTALDISCS")});
    out.originalDate = firstOf({QLatin1String("ORIGINALDATE"), QLatin1String("ORIGINALYEAR")});

    out.mbArtistId = firstOf({QLatin1String("MUSICBRAINZ_ARTISTID")});
    out.mbAlbumArtistId = firstOf({QLatin1String("MUSICBRAINZ_ALBUMARTISTID")});
    out.mbReleaseId = firstOf({QLatin1String("MUSICBRAINZ_ALBUMID"), QLatin1String("MUSICBRAINZ_RELEASEID")});
    out.mbReleaseGroupId = firstOf({QLatin1String("MUSICBRAINZ_RELEASEGROUPID")});
    out.mbRecordingId = firstOf({QLatin1String("MUSICBRAINZ_TRACKID"), QLatin1String("MUSICBRAINZ_RECORDINGID")});
    out.mbTrackId = firstOf({QLatin1String("MUSICBRAINZ_RELEASETRACKID")});
    out.mbWorkId = firstOf({QLatin1String("MUSICBRAINZ_WORKID")});

    const QStringList displayGenres = GenreTags::fromMetadata(capture);
    out.foldedGenres.reserve(displayGenres.size());
    for (const QString &genre : displayGenres) {
        const QString folded = GenreTags::folded(genre);
        if (!folded.isEmpty() && !out.foldedGenres.contains(folded)) {
            out.foldedGenres.append(folded);
        }
    }
    for (auto it = capture.tags.cbegin(); it != capture.tags.cend(); ++it) {
        if (it.key().compare(QLatin1String("MEDIA"), Qt::CaseInsensitive) == 0) {
            for (const QString &entry : it.value()) {
                const QString trimmed = entry.trimmed();
                if (!trimmed.isEmpty()) out.mediaTags.append(trimmed);
            }
        }
    }

    if (out.title.isEmpty()) out.title = baseName;
    if (out.albumTitle.isEmpty()) out.albumTitle = QStringLiteral("[unknown album]");
    if (out.artistName.isEmpty()) out.artistName = QStringLiteral("[unknown artist]");
    if (out.albumArtistName.isEmpty()) out.albumArtistName = out.artistName;
    return out;
}

} // namespace MetadataBlob
