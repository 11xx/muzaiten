#include "core/MetadataBlob.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <zstd.h>

#include <limits>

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
    QJsonObject tags;
    for (auto it = metadata.tags.constBegin(); it != metadata.tags.constEnd(); ++it) {
        QJsonArray values;
        for (const QString &value : it.value()) {
            values.append(value);
        }
        tags.insert(it.key(), values);
    }

    QJsonObject tech;
    tech.insert(QString::fromLatin1(kBitrateKey), metadata.bitrateKbps);
    tech.insert(QString::fromLatin1(kSampleRateKey), metadata.sampleRateHz);
    tech.insert(QString::fromLatin1(kChannelsKey), metadata.channels);
    tech.insert(QString::fromLatin1(kBitDepthKey), metadata.bitDepth);
    tech.insert(QString::fromLatin1(kCodecKey), metadata.codec);

    QJsonObject root;
    root.insert(QString::fromLatin1(kTagsKey), tags);
    root.insert(QString::fromLatin1(kTechKey), tech);
    if (metadata.rawRatingFields)
        root.insert(QString::fromLatin1(kRawRatingsKey), true);
    if (metadata.ratingStream) {
        root.insert(QStringLiteral("ratingStream"), static_cast<qint64>(*metadata.ratingStream));
        root.insert(QStringLiteral("ratingWholeStreamFile"), metadata.ratingWholeStreamFile);
    }
    return QJsonDocument(root).toJson(QJsonDocument::Compact);
}

MetadataBlob::FullMetadata fromJson(const QJsonObject &root)
{
    MetadataBlob::FullMetadata metadata;

    const QJsonObject tags = root.value(QString::fromLatin1(kTagsKey)).toObject();
    for (auto it = tags.constBegin(); it != tags.constEnd(); ++it) {
        QStringList values;
        const QJsonArray array = it.value().toArray();
        values.reserve(array.size());
        for (const QJsonValue &value : array) {
            values.append(value.toString());
        }
        metadata.tags.insert(it.key(), values);
    }

    const QJsonObject tech = root.value(QString::fromLatin1(kTechKey)).toObject();
    metadata.bitrateKbps = tech.value(QString::fromLatin1(kBitrateKey)).toInt();
    metadata.sampleRateHz = tech.value(QString::fromLatin1(kSampleRateKey)).toInt();
    metadata.channels = tech.value(QString::fromLatin1(kChannelsKey)).toInt();
    metadata.bitDepth = tech.value(QString::fromLatin1(kBitDepthKey)).toInt();
    metadata.codec = tech.value(QString::fromLatin1(kCodecKey)).toString();
    metadata.rawRatingFields = root.value(QString::fromLatin1(kRawRatingsKey)).toBool();
    const auto stream = root.value(QStringLiteral("ratingStream")).toInteger(-1);
    if (stream >= 0 && stream <= std::numeric_limits<quint32>::max()) {
        metadata.ratingStream = static_cast<quint32>(stream);
        metadata.ratingWholeStreamFile = root.value(QStringLiteral("ratingWholeStreamFile")).toBool();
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
    const size_t written = ZSTD_compress(compressed.data(), bound, json.constData(),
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
    const size_t written = ZSTD_decompress(json.data(), static_cast<size_t>(dstSize), blob.constData(), static_cast<size_t>(blob.size()));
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
    return json ? fromJson(QJsonDocument::fromJson(*json).object()) : FullMetadata{};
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

    const QJsonObject root = QJsonDocument::fromJson(*json).object();
    const auto rawTags = root.value(QString::fromLatin1(kTagsKey));
    const auto tags = rawTags.toObject();
    const auto rawRatings = root.value(QString::fromLatin1(kRawRatingsKey));
    if (!rawTags.isObject() || (!rawRatings.isUndefined() && !rawRatings.isBool()))
        return std::unexpected(DecodeError::InvalidArchive);
    const auto stream = root.value(QStringLiteral("ratingStream"));
    const auto whole = root.value(QStringLiteral("ratingWholeStreamFile"));
    if (!stream.isUndefined() || !whole.isUndefined()) {
        const auto serial = stream.toInteger(-1);
        if (!rawRatings.toBool() || serial < 0 || serial > std::numeric_limits<quint32>::max() || !whole.isBool())
            return std::unexpected(DecodeError::InvalidArchive);
    }
    for (auto it = tags.constBegin(); it != tags.constEnd(); ++it) {
        const auto values = it.value().toArray();
        if (it.key().isEmpty() || !it.value().isArray())
            return std::unexpected(DecodeError::InvalidArchive);
        for (const auto value : values)
            if (!value.isString())
                return std::unexpected(DecodeError::InvalidArchive);
    }
    return fromJson(root);
}

} // namespace MetadataBlob
