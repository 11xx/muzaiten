#pragma once

#include "extensions/ExtensionCatalogue.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace ExtensionArtwork {
inline const std::string capability = "resource.fetch";
inline constexpr int maxPending = 6;
inline constexpr int reservedPrioritySlots = 2; // reserved for P0/P1 (Playback / Critical / Viewport)
inline constexpr int deadlineMs = 8000;
inline constexpr std::size_t maxEncoded = 8 * 1024 * 1024;
inline constexpr std::size_t maxPixelsBytes = 64 * 1024 * 1024;
inline constexpr int maxDimension = 32768;

struct VerifiedBytes {
    std::vector<std::uint8_t> encoded;
    std::vector<std::uint8_t> sha256; // 32 raw digest bytes
    std::string mime;
    int width = 0;
    int height = 0;
    std::string resolvedRef;
    bool provisional = false;
};

struct Image {
    std::vector<std::uint8_t> encoded, sha256, rgba;
    std::string mime;
    int width = 0, height = 0;
    std::vector<std::uint8_t> rendition;
    std::string resolvedRef;
    bool provisional = false;
};

struct Result {
    ExtensionCatalogue::Session session;
    std::string artwork;
    Image image;
};
using Reply = std::function<void(Async::Result<Result>)>;

enum class Size { Row = 32, Header = 96, Detail = 192 };
struct CacheKey {
    std::string digest;
    Size size;
    bool operator==(const CacheKey &) const = default;
};
std::optional<CacheKey> cacheKey(const ExtensionCatalogue::Session &session,
                                 const ExtensionCatalogue::Artwork &descriptor, Size size);

struct CachedRendition {
    CacheKey key;
    std::vector<std::uint8_t> rgba;
};
struct RouteRequest {
    std::string route, handle;
    std::uint64_t serial, token;
    bool detail;
    Size size;
    std::optional<CachedRendition> cached;
    int targetTier = 0; // 0 = legacy rgba rendition; >0 = verified raw encoded bytes + sha256
};
// Token zero revokes all pixels for the route.
struct RouteImage {
    std::string route;
    std::uint64_t token;
    std::vector<std::uint8_t> rgba;
    std::optional<CacheKey> admission;
    std::vector<std::uint8_t> encoded = {};
    std::vector<std::uint8_t> sha256 = {};
    std::string resolvedRef = {};
    bool provisional = false;
};
inline constexpr Size playbackSize = Size::Detail;

struct PlaybackOffer {
    std::string handle;
    std::optional<CacheKey> key;
    bool operator==(const PlaybackOffer &) const = default;
};

struct PlaybackImage {
    std::string handle;
    std::vector<std::uint8_t> rgba;
    std::optional<CacheKey> admission;
    std::string extensionId;
    std::string connectionId;
};
} // namespace ExtensionArtwork
