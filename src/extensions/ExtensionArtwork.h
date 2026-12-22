#pragma once

#include "extensions/ExtensionCatalogue.h"

namespace ExtensionArtwork {
inline const QString capability = QStringLiteral("resource.fetch");
inline constexpr int maxPending = 6;
inline constexpr int reservedPrioritySlots = 2; // reserved for P0/P1 (Playback / Critical / Viewport)
inline constexpr int deadlineMs = 8000;
inline constexpr qsizetype maxEncoded = 8 * 1024 * 1024;
inline constexpr qsizetype maxPixelsBytes = 64 * 1024 * 1024;
inline constexpr int maxDimension = 32768;

struct VerifiedBytes {
    QByteArray encoded;
    QByteArray sha256; // 32 raw digest bytes
    QString mime;
    int width = 0;
    int height = 0;
    QString resolvedRef;
    bool provisional = false;
};

struct Image {
    QByteArray encoded, sha256, rgba;
    QString mime;
    int width = 0, height = 0;
    QByteArray rendition;
    QString resolvedRef;
    bool provisional = false;
};

struct Result {
    ExtensionCatalogue::Session session;
    QString artwork;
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
    QString route, handle;
    quint64 serial, token;
    bool detail;
    Size size;
    std::optional<CachedRendition> cached;
    int targetTier = 0; // 0 = legacy Qt rgba rendition; >0 = verified raw encoded bytes + sha256
};
// Token zero revokes all pixels for the route.
struct RouteImage {
    QString route;
    quint64 token;
    QByteArray rgba;
    std::optional<CacheKey> admission;
    QByteArray encoded = {};
    QByteArray sha256 = {};
    QString resolvedRef = {};
    bool provisional = false;
};
inline constexpr Size playbackSize = Size::Detail;

struct PlaybackOffer {
    QString handle;
    std::optional<CacheKey> key;
    bool operator==(const PlaybackOffer &) const = default;
};

struct PlaybackImage {
    QString handle;
    QByteArray rgba;
    std::optional<CacheKey> admission;
    QString extensionId;
    QString connectionId;
};
}
Q_DECLARE_METATYPE(ExtensionArtwork::RouteImage)
Q_DECLARE_METATYPE(ExtensionArtwork::PlaybackImage)
