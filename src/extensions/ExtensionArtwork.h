#pragma once

#include "extensions/ExtensionCatalogue.h"

namespace ExtensionArtwork {
inline const QString capability = QStringLiteral("resource.fetch");
inline constexpr int maxPending = 2;
inline constexpr int deadlineMs = 8000;
inline constexpr qsizetype maxEncoded = 8 * 1024 * 1024;
inline constexpr qsizetype maxPixelsBytes = 64 * 1024 * 1024;
inline constexpr int maxDimension = 32768;

struct Image {
    QByteArray encoded, sha256, rgba;
    QString mime;
    int width = 0, height = 0;
    QByteArray rendition;
};

struct Result {
    ExtensionCatalogue::Session session;
    QUuid artwork;
    Image image;
};
using Reply = std::function<void(Async::Result<Result>)>;

enum class Size { Row = 32, Header = 96, Detail = 192 };
struct CacheKey {
    QString digest;
    Size size;
    bool operator==(const CacheKey &) const = default;
};
std::optional<CacheKey> cacheKey(const ExtensionCatalogue::Session &session,
                                 const ExtensionCatalogue::Artwork &descriptor, Size size);

struct CachedRendition {
    CacheKey key;
    QByteArray rgba;
};
struct RouteRequest {
    QUuid route, handle;
    quint64 serial, token;
    bool detail;
    Size size;
    std::optional<CachedRendition> cached;
};
// Token zero revokes all pixels for the route.
struct RouteImage {
    QUuid route;
    quint64 token;
    QByteArray rgba;
    std::optional<CacheKey> admission;
};
inline constexpr Size playbackSize = Size::Detail;

struct PlaybackOffer {
    QUuid handle;
    std::optional<CacheKey> key;
    bool operator==(const PlaybackOffer &) const = default;
};

struct PlaybackImage {
    QUuid handle;
    QByteArray rgba;
    std::optional<CacheKey> admission;
    QString extensionId;
    QString connectionId;
};
}
Q_DECLARE_METATYPE(ExtensionArtwork::RouteImage)
Q_DECLARE_METATYPE(ExtensionArtwork::PlaybackImage)
