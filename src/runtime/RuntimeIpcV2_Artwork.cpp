#include "runtime/RuntimeIpcV2Internal.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "native/Json.h"

using muzaiten::native::Json;
namespace nj = muzaiten::native;

namespace {

using muzaiten::runtime_ipc_detail::absoluteParentDir;
using muzaiten::runtime_ipc_detail::hashHexShort;
using muzaiten::runtime_ipc_detail::kMaxCollectionLimit;
using muzaiten::runtime_ipc_detail::makeError;
using muzaiten::runtime_ipc_detail::mapValue;
using muzaiten::runtime_ipc_detail::mintUuidString;
using muzaiten::runtime_ipc_detail::nowEpochMs;
using muzaiten::runtime_ipc_detail::parseClampedInt;
using muzaiten::runtime_ipc_detail::pathExists;
using muzaiten::runtime_ipc_detail::pathIsDir;
using muzaiten::runtime_ipc_detail::pathIsFile;
using muzaiten::runtime_ipc_detail::pathIsReadable;
using muzaiten::runtime_ipc_detail::sha256HexStr;

constexpr std::ptrdiff_t kMaxArtworkNegativeCacheEntries = 4096;

constexpr std::ptrdiff_t kArtworkSyncMaxItems = 96;
constexpr std::ptrdiff_t kArtworkReadyMaxBatch = 64;
constexpr int kLocalArtworkLimit = 16;
constexpr int kArtworkReadyCoalesceMs = 16;
constexpr std::int64_t kArtworkDwellLocalMs = 100;
constexpr std::int64_t kArtworkDwellExtensionMs = 150;
constexpr std::int64_t kArtworkDwellIdleOverrideMs = 80;
constexpr std::int64_t kArtworkPrefetchIdleMs = 250;

std::int64_t artworkSyncNowMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool isValidSha256HexString(const std::string &s) noexcept
{
    if (s.size() != 64) return false;
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        const bool ok = (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f');
        if (!ok) return false;
    }
    return true;
}

std::string bytesToLowerHexString(std::span<const std::uint8_t> bytes)
{
    if (bytes.empty()) return {};
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const std::uint8_t b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0FU]);
    }
    return out;
}

Json buildArtworkSyncResultObject(const std::string &key,
                                  const std::string &status,
                                  const std::string &path,
                                  const std::string &contentId,
                                  int tier,
                                  bool opaque,
                                  std::optional<std::uint32_t> avgRgb,
                                  const std::string &paletteHex = {},
                                  const std::string &placeholderHex = {})
{
    Json obj{
        {"key", key},
        {"status", status},
        {"path", path},
        {"content_id", contentId},
        {"tier", tier},
        {"opaque", opaque},
    };
    if (avgRgb.has_value()) obj["avg_rgb"] = static_cast<std::int64_t>(*avgRgb);
    if (!paletteHex.empty()) obj["palette"] = paletteHex;
    if (!placeholderHex.empty()) obj["placeholder"] = placeholderHex;
    return obj;
}

muzaiten::artwork::Priority parseArtworkPriority(const Json &args, bool isCurrentTrack) noexcept
{
    const std::string p = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "priority")));
    if (p == "critical" || p == "p0") return muzaiten::artwork::Priority::Critical;
    if (p == "prefetch" || p == "p2") return muzaiten::artwork::Priority::Prefetch;
    if (p == "viewport" || p == "p1") return muzaiten::artwork::Priority::Viewport;
    return isCurrentTrack ? muzaiten::artwork::Priority::Critical : muzaiten::artwork::Priority::Viewport;
}

std::string localArtworkNegativeKey(const std::string &directory, const std::string &filePath, int tier)
{
    return directory + '\x1f' + filePath + '\x1f' + std::to_string(tier);
}

muzaiten::artwork::ExtensionRequest coverRequest(
    const std::string &extension, const std::string &owner, const std::string &subject,
    const std::string &ref, const std::string &sha, bool provisional)
{
    return {extension, owner, subject,
            ref, sha, provisional};
}

std::string extensionArtworkNegativeKey(const std::string &extensionId, const std::string &connectionId,
                                    const std::string &artworkRef, const std::string &sha256, int tier)
{
    return extensionId + '\x1f' + connectionId + '\x1f'
        + artworkRef + '\x1f' + sha256 + '\x1f'
        + std::to_string(tier);
}

} // namespace

bool RuntimeIpcV2::localArtworkMissCurrent(const std::string &key, const std::string &directory, const std::string &file) const
{
    return m_localArtworkMisses.contains(key) && m_artworkStore
        && m_artworkStore->localMissCurrent(directory,
                                           file);
}

void RuntimeIpcV2::rememberLocalArtworkMiss(const std::string &key)
{
    if (key.empty()) return;
    if (m_localArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_localArtworkMisses.clear();
    }
    m_localArtworkMisses.insert(key);
}

void RuntimeIpcV2::rememberExtensionArtworkMiss(const std::string &key)
{
    if (key.empty()) return;
    if (m_extensionArtworkMisses.size() >= kMaxArtworkNegativeCacheEntries) {
        m_extensionArtworkMisses.clear();
    }
    m_extensionArtworkMisses.insert(key);
}

void RuntimeIpcV2::publishArtworkUpdatedEvent(const std::string &cacheKey, const std::string &path, bool invalidated,
                                              const std::string &contentId, int tier)
{
    Json extra{
        {"cache_key", cacheKey},
        {"path", path},
        {"invalidated", invalidated},
    };
    if (!contentId.empty()) extra["content_id"] = contentId;
    if (tier > 0) extra["tier"] = tier;
    publishDomainEvent("artwork", {"artwork_updated"}, extra);
}

Json RuntimeIpcV2::buildArtworkMissReply(const std::string &missStatus,
                                         bool isCurrentTrack, const std::string &currentTrackIdentity)
{
    const bool matchesCurrentTrack = isCurrentTrack && m_core.m_player &&
        currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack());
    if (matchesCurrentTrack && missStatus == "definitive_missing") {
        m_currentArtworkKey = currentTrackIdentity;
        m_currentArtworkPath.clear();
    }
    return Json{
        {"hit", false},
        {"status", missStatus},
        {"key", ""},
        {"cache_key", ""},
        {"content_id", ""},
        {"tier", 0},
        {"width", 0},
        {"height", 0},
        {"mime", "image/jpeg"},
        {"opaque", true},
    };
}

Json RuntimeIpcV2::buildArtworkStoreReply(const muzaiten::artwork::ResolveResult &res,
                                          const std::string &delivery,
                                          bool isCurrentTrack, const std::string &currentTrackIdentity,
                                          std::string *cacheKeyOut, std::string *pathOut)
{
    if (cacheKeyOut != nullptr) cacheKeyOut->clear();
    if (pathOut != nullptr) pathOut->clear();

    if (res.status != muzaiten::artwork::ResolveStatus::Ready || res.contentId.empty() || res.path.empty()) {
        const std::string missStatus = (res.status == muzaiten::artwork::ResolveStatus::TransientMissing
                                    || res.status == muzaiten::artwork::ResolveStatus::Superseded)
            ? "transient_missing"
            : "definitive_missing";
        return buildArtworkMissReply(missStatus, isCurrentTrack, currentTrackIdentity);
    }

    const std::string contentId = res.contentId;
    const std::string cacheKey = contentId + '-' + std::to_string(res.tier);
    const std::string path = res.path;
    const std::string mime = (res.format == muzaiten::artwork::RenditionFormat::Png)
        ? "image/png"
        : "image/jpeg";

    if (cacheKeyOut != nullptr) *cacheKeyOut = cacheKey;
    if (pathOut != nullptr) *pathOut = path;

    const bool matchesCurrentTrack = isCurrentTrack && m_core.m_player &&
        currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack());
    if (matchesCurrentTrack) {
        m_currentArtworkTrackIdentity = currentTrackIdentity;
        m_currentArtworkKey = cacheKey;
        m_currentArtworkPath = path;
    }

    Json out{
        {"hit", true},
        {"status", "ready"},
        {"key", cacheKey},
        {"cache_key", cacheKey},
        {"content_id", contentId},
        {"tier", res.tier},
        {"width", res.width},
        {"height", res.height},
        {"mime", mime},
        {"opaque", res.opaque},
        {"avg_rgb", static_cast<std::int64_t>(res.avgRgb)},
    };
    if (delivery == "base64") {
        if (res.bytes.empty()) {
            return makeError("Failed to read cached artwork bytes");
        }
        out["bytes_b64"] = muzaiten::native::toBase64(res.bytes);
    } else if (!path.empty()) {
        out["path"] = path;
    } else if (delivery == "auto" && !res.bytes.empty()) {
        out["bytes_b64"] = muzaiten::native::toBase64(res.bytes);
    } else {
        return makeError("Failed to resolve artwork path");
    }
    return out;
}

Json RuntimeIpcV2::buildArtworkStatusJson(const muzaiten::artwork::StoreStatus &st) const
{
    return Json{
        {"persistent", st.persistent},
        {"budget_mode", st.isFixedBudget ? "fixed" : "auto"},
        {"effective_budget_bytes", static_cast<std::int64_t>(st.effectiveBudgetBytes)},
        {"used_bytes", static_cast<std::int64_t>(st.usedBytes)},
        {"entry_count", static_cast<std::int64_t>(st.entryCount)},
        {"auto_ceiling_bytes", static_cast<std::int64_t>(st.autoCeilingBytes)},
        {"fixed_budget_bytes", static_cast<std::int64_t>(st.fixedBudgetBytes)},
        // Backwards-compatible aliases for existing IPC clients & tests.
        {"covers", static_cast<std::int64_t>(st.entryCount)},
        {"payload_bytes", static_cast<std::int64_t>(st.usedBytes)},
        {"disk_bytes", static_cast<std::int64_t>(st.diskBytes)},
        {"budget_bytes", static_cast<std::int64_t>(st.effectiveBudgetBytes)},
        {"user_budget_bytes", static_cast<std::int64_t>(st.fixedBudgetBytes)},
        {"recommended_budget_bytes", static_cast<std::int64_t>(st.autoCeilingBytes)},
        {"limited_by_free_space", st.limitedByFreeSpace},
    };
}

Json RuntimeIpcV2::handleArtworkResolve(const Json &args)
{
    std::string source = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "source")));
    const std::string reqKey = muzaiten::native::trimUnicode(nj::getString(args, "key"));
    std::string directory = nj::getString(args, "directory");
    std::string path = nj::getString(args, "path");
    std::string extensionId = nj::getString(args, "extension_id");
    std::string connectionId = nj::getString(args, "connection_id");
    std::string artworkRef = nj::getString(args, "artwork_ref");
    std::string sha256 = nj::getString(args, "sha256");
    std::string mediaUri = muzaiten::native::trimUnicode(nj::getString(args, "media_uri"));
    if (mediaUri.empty()) {
        if (reqKey.starts_with("muzaiten-ext:")) mediaUri = reqKey;
        else if (path.starts_with("muzaiten-ext:")) mediaUri = path;
    }
    std::string recordingId = muzaiten::native::trimUnicode(nj::getString(args, "recording_id"));
    std::string releaseId = muzaiten::native::trimUnicode(nj::getString(args, "release_id"));
    std::string listingId = muzaiten::native::trimUnicode(nj::getString(args, "listing_id"));
    const bool preferRelease = nj::getBool(args, "prefer_release", true);
    const bool forceCheck = nj::getBool(args, "force_check", false);
    const int requestedSize = parseClampedInt(args, "size", 256, 16, ArtworkSizing::kMaxCoverSize);
    std::string delivery = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "delivery")));
    if (delivery.empty()) delivery = "path";
    if (delivery != "path" && delivery != "base64" && delivery != "auto") {
        return makeError("artwork-resolve \"delivery\" must be path, base64, or auto",
                         "invalid-request");
    }

    const bool isCoreKey = reqKey.starts_with("core:");
    if (isCoreKey) {
        const std::string coreId = muzaiten::native::trimUnicode(reqKey.substr(5));
        if (recordingId.empty() && coreId.starts_with("recording_")) recordingId = coreId;
        if (releaseId.empty() && coreId.starts_with("release_")) releaseId = coreId;
    }

    bool isCurrentTrack = false;
    std::string currentIdentity;
    std::string subjectUri;
    std::string mediaItem;
    std::string subjectConnectionId;
    bool subjectConnectionKnown = false;
    bool subjectProvisional = nj::getBool(args, "provisional", false)
        || nj::getBool(args, "ext_artwork_provisional", false);
    bool metaCacheBlockedByPin = false;
    if (source == "current") {
        isCurrentTrack = true;
        const Track cur = m_core.m_player ? m_core.m_player->currentTrack() : Track{};
        if (cur.path.empty()) {
            return buildArtworkMissReply("definitive_missing", false, {});
        }
        currentIdentity = artworkKeyForTrack(cur);
        if (cur.localCatalogue) {
            if (recordingId.empty()) {
                recordingId = !cur.localCatalogue->canonicalRecording.empty()
                    ? cur.localCatalogue->canonicalRecording
                    : cur.localCatalogue->recording;
            }
            if (releaseId.empty()) releaseId = cur.localCatalogue->release;
        }
        listingId = cur.extensionListingId;
        if (cur.hasServiceSource()) {
            source = "extension";
            if (mediaUri.empty()) mediaUri = cur.path;
            if (const auto media = MediaRef::fromUri(cur.path)) {
                extensionId = media->extensionId;
                subjectUri = media->toUri();
                mediaItem = media->item;
            } else if (cur.extensionListing) {
                extensionId = cur.extensionListing->ownerExtension;
            }
            connectionId = cur.extensionConnectionId;
            artworkRef = cur.extensionArtworkRef;
            sha256 = cur.extensionArtworkSha256;
            subjectProvisional = cur.extensionArtworkProvisional;
            subjectConnectionId = (cur.isPublicExtensionListing() || cur.extensionArtworkPublicFallback)
                ? std::string{}
                : cur.extensionConnectionId;
            subjectConnectionKnown = true;
        } else {
            source = "local";
            path = cur.path;
            directory = !cur.parentDir.empty() ? cur.parentDir : absoluteParentDir(path);
        }
    } else if (source.empty()) {
        if (isCoreKey) {
            source = "core";
        } else {
            source = (!extensionId.empty() || !artworkRef.empty() || isExtensionMedia(mediaUri))
                ? "extension"
                : "local";
        }
    }

    const bool allowNowPlaying1024 = isCurrentTrack || nj::getBool(args, "now_playing", false);
    const int tier = ArtworkSizing::canonicalTier(requestedSize, allowNowPlaying1024);
    const muzaiten::artwork::Priority priority = parseArtworkPriority(args, isCurrentTrack);
    const bool readBytes = (delivery == "base64");

    if (artworkRef.empty() && !mediaUri.empty()
        && (source == "extension"
            || (source == "local" && mediaUri.starts_with("muzaiten-ext:")))) {
        if (const auto hint = m_core.lookupCachedExtensionArtwork(mediaUri, connectionId, &metaCacheBlockedByPin)) {
            source = "extension";
            if (extensionId.empty()) extensionId = hint->extensionId;
            artworkRef = hint->artworkRef;
            subjectProvisional = hint->provisional;
            subjectConnectionId = hint->isPublic
                ? std::string{}
                : (!hint->connectionId.empty() ? hint->connectionId : connectionId);
            subjectConnectionKnown = true;
            if (sha256.empty() && !hint->artworkSha256.empty()) sha256 = hint->artworkSha256;
            if (listingId.empty() && !hint->listingId.empty()) listingId = hint->listingId;
            if (recordingId.empty() && !hint->recordingId.empty()) recordingId = hint->recordingId;
            if (releaseId.empty() && !hint->releaseId.empty()) releaseId = hint->releaseId;
        }
    }
    if (source == "local" && directory.empty() && path.empty() && !mediaUri.empty()) {
        if (const auto parsed = MediaRef::fromUri(mediaUri)) {
            source = "extension";
            if (extensionId.empty()) extensionId = parsed->extensionId;
            if (subjectUri.empty()) subjectUri = parsed->toUri();
            if (mediaItem.empty()) mediaItem = parsed->item;
        }
    }

    auto attachCoreHints = [](Json obj, const std::string &pal, const std::string &ph,
                              const std::string &contentId = {}) -> Json {
        if (!pal.empty()) obj["palette"] = pal;
        if (!ph.empty()) obj["placeholder"] = ph;
        if (!contentId.empty() && nj::getString(obj, "content_id").empty()) {
            obj["content_id"] = contentId;
        }
        return obj;
    };

    auto makeReadyFromProbe = [&](const muzaiten::artwork::ProbeResult &probe,
                                  const std::string &pal, const std::string &ph) -> Json {
        muzaiten::artwork::ResolveResult r;
        r.status = muzaiten::artwork::ResolveStatus::Ready;
        r.contentId = probe.contentId;
        r.tier = probe.tier;
        r.width = probe.tier;
        r.height = probe.tier;
        r.format = probe.format;
        r.opaque = probe.opaque;
        r.avgRgb = probe.avgRgb;
        r.path = probe.path;
        if (readBytes && !probe.path.empty()) {
            if (auto raw = muzaiten::native::readFileText(std::filesystem::path(probe.path))) {
                r.bytes.assign(reinterpret_cast<const std::uint8_t *>(raw->data()),
                               reinterpret_cast<const std::uint8_t *>(raw->data()) + raw->size());
            }
        }
        return attachCoreHints(buildArtworkStoreReply(r, delivery, isCurrentTrack, currentIdentity), pal, ph);
    };

    std::string corePaletteHex;
    std::string corePlaceholderHex;
    std::string coreContentId;
    bool isCoreFallbackLocal = false;

    if (source == "core"
        || (source == "local" && directory.empty() && path.empty()
            && (!recordingId.empty() || !releaseId.empty()))) {
        if (recordingId.empty() && releaseId.empty()) {
            return buildArtworkMissReply("missing", isCurrentTrack, currentIdentity);
        }
        const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
            nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
            /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
        corePaletteHex = coreLookup.paletteHex;
        corePlaceholderHex = coreLookup.placeholderHex;
        coreContentId = coreLookup.contentId;
        if (coreLookup.warmHit.hit) {
            const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
            ensureArtworkStore()->touchRenditions(
                std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
            return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
        }
        if (!coreLookup.fallbackLocalPath.empty()) {
            source = "local";
            path = coreLookup.fallbackLocalPath;
            directory = absoluteParentDir(path);
            isCoreFallbackLocal = true;
        } else {
            return attachCoreHints(
                buildArtworkMissReply("missing", isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
    }

    if (source == "local") {
        if (directory.empty() && !path.empty()) {
            directory = absoluteParentDir(path);
        }
        if (directory.empty() && path.empty()) {
            return attachCoreHints(
                buildArtworkMissReply("definitive_missing", false, {}),
                corePaletteHex, corePlaceholderHex);
        }
        std::string negKey = localArtworkNegativeKey(directory, path, tier);
        if (!forceCheck) {
            // 1. Direct alias warm hit always wins over Core.
            const auto directProbe = ensureArtworkStore()->probeLocal(
                directory,
                path,
                tier, allowNowPlaying1024);
            if (directProbe.hit) {
                if (!isCoreFallbackLocal) reconcileLocalArtwork(directory, path, directProbe.contentId, tier);
                m_localArtworkMisses.erase(negKey);
                const std::pair<std::string, int> touchPair{directProbe.contentId, directProbe.tier};
                ensureArtworkStore()->touchRenditions(
                    std::span<const std::pair<std::string, int>>(&touchPair, 1), false);
                return makeReadyFromProbe(directProbe, corePaletteHex, corePlaceholderHex);
            }
            if (localArtworkMissCurrent(negKey, directory, path)) {
                // Local file was already confirmed missing: fall back to Core now.
                bool switchedToFallbackLocal = false;
                if (!isCoreFallbackLocal && (!recordingId.empty() || !releaseId.empty())) {
                    const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                        nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                        /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                    if (!coreLookup.paletteHex.empty()) corePaletteHex = coreLookup.paletteHex;
                    if (!coreLookup.placeholderHex.empty()) corePlaceholderHex = coreLookup.placeholderHex;
                    if (!coreLookup.contentId.empty()) coreContentId = coreLookup.contentId;
                    if (coreLookup.warmHit.hit) {
                        const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                        ensureArtworkStore()->touchRenditions(
                            std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
                        return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
                    }
                    if (!coreLookup.fallbackLocalPath.empty() && coreLookup.fallbackLocalPath != path) {
                        const std::string fbDir = absoluteParentDir(coreLookup.fallbackLocalPath);
                        const std::string fbNegKey = localArtworkNegativeKey(fbDir, coreLookup.fallbackLocalPath, tier);
                        if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                            path = coreLookup.fallbackLocalPath;
                            directory = fbDir;
                            negKey = fbNegKey;
                            isCoreFallbackLocal = true;
                            switchedToFallbackLocal = true;
                        }
                    }
                }
                if (!switchedToFallbackLocal) {
                    return attachCoreHints(
                        buildArtworkMissReply("definitive_missing", isCurrentTrack, currentIdentity),
                        corePaletteHex, corePlaceholderHex, coreContentId);
                }
            } else if (!isCoreFallbackLocal && (!recordingId.empty() || !releaseId.empty())) {
                // Cold local file: decode its own art first; only fetch Core hints for metadata.
                const CoreArtworkLookup hints = resolveArtworkViaCore(
                    nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, /*hintsOnly=*/true);
                if (!hints.paletteHex.empty()) corePaletteHex = hints.paletteHex;
                if (!hints.placeholderHex.empty()) corePlaceholderHex = hints.placeholderHex;
            }
        } else {
            m_localArtworkMisses.erase(negKey);
        }
        const auto deferCat = isCurrentTrack
            ? IpcServer::DeferCategory::Interactive
            : IpcServer::DeferCategory::BulkArtwork;
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply(deferCat) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }

        auto *ownerLoop = m_loop;
        const auto alive = m_alive.token();
        const std::uint64_t generation = m_artworkGeneration;
        auto sharedReply = std::make_shared<IpcServer::Reply>(std::move(reply));
        const std::string dirStd = directory;
        const std::string pathStd = path;
        const std::string legacyDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(dirStd, pathStd, tier);
        trackLegacyArtworkDedupKey(legacyDedupKey);
        ensureArtworkStore()->resolveLocalAsync(
            dirStd, pathStd,
            tier, allowNowPlaying1024, priority, forceCheck, readBytes,
            [this, ownerLoop, alive, sharedReply, negKey, delivery, isCurrentTrack, currentIdentity, generation, legacyDedupKey,
             path, pathStd, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, priority,
             forceCheck, readBytes, isCoreFallbackLocal, corePaletteHex, corePlaceholderHex](
                muzaiten::artwork::ResolveResult res) mutable {
                if (!alive.alive()) return;
                muzaiten::native::postGuarded(
                    *ownerLoop, alive,
                    [this, ownerLoop, alive, sharedReply, negKey, delivery, isCurrentTrack, currentIdentity, generation, legacyDedupKey,
                     path, pathStd, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024, priority,
                     forceCheck, readBytes, isCoreFallbackLocal, corePaletteHex, corePlaceholderHex,
                     res = std::move(res)]() mutable {
                        releaseLegacyArtworkDedupKey(legacyDedupKey);
                        if (m_shuttingDown || !*sharedReply) return;
                        if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                            m_localArtworkMisses.erase(negKey);
                            std::string cacheKey;
                            std::string materializedPath;
                            Json payload = buildArtworkStoreReply(
                                res, delivery, isCurrentTrack, currentIdentity, &cacheKey, &materializedPath);
                            if (!corePaletteHex.empty()) payload["palette"] = corePaletteHex;
                            if (!corePlaceholderHex.empty()) payload["placeholder"] = corePlaceholderHex;
                            (*sharedReply)(payload);
                            if (!nj::hasField(payload, "error") && res.newlyMaterialized) {
                                publishArtworkUpdatedEvent(
                                    cacheKey, materializedPath, /*invalidated=*/false,
                                    res.contentId, res.tier);
                            }
                            if (generation == m_artworkGeneration && !isCoreFallbackLocal)
                                reconcileLocalArtwork({}, path, res.contentId, tier, &res);
                            return;
                        }
                        const bool definitive = (res.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing);
                        if (definitive && generation == m_artworkGeneration) {
                            rememberLocalArtworkMiss(negKey);
                        }
                        std::string pal = corePaletteHex;
                        std::string ph = corePlaceholderHex;
                        std::string fallbackContentId;
                        if (definitive && !isCoreFallbackLocal
                            && (!recordingId.empty() || !releaseId.empty())) {
                            const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                                /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                            if (!coreLookup.paletteHex.empty()) pal = coreLookup.paletteHex;
                            if (!coreLookup.placeholderHex.empty()) ph = coreLookup.placeholderHex;
                            if (!coreLookup.contentId.empty()) fallbackContentId = coreLookup.contentId;
                            if (coreLookup.warmHit.hit) {
                                const std::pair<std::string, int> touchPair{
                                    coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                                ensureArtworkStore()->touchRenditions(
                                    std::span<const std::pair<std::string, int>>(&touchPair, 1),
                                    coreLookup.warmHitIsExtension);
                                muzaiten::artwork::ResolveResult r;
                                r.status = muzaiten::artwork::ResolveStatus::Ready;
                                r.contentId = coreLookup.warmHit.contentId;
                                r.tier = coreLookup.warmHit.tier;
                                r.width = coreLookup.warmHit.tier;
                                r.height = coreLookup.warmHit.tier;
                                r.format = coreLookup.warmHit.format;
                                r.opaque = coreLookup.warmHit.opaque;
                                r.avgRgb = coreLookup.warmHit.avgRgb;
                                r.path = coreLookup.warmHit.path;
                                if (readBytes && !r.path.empty()) {
                                    if (auto raw = muzaiten::native::readFileText(std::filesystem::path(r.path))) {
                                        r.bytes.assign(reinterpret_cast<const std::uint8_t *>(raw->data()),
                                                       reinterpret_cast<const std::uint8_t *>(raw->data()) + raw->size());
                                    }
                                }
                                Json payload = buildArtworkStoreReply(
                                    r, delivery, isCurrentTrack, currentIdentity);
                                if (!pal.empty()) payload["palette"] = pal;
                                if (!ph.empty()) payload["placeholder"] = ph;
                                (*sharedReply)(payload);
                                return;
                            }
                            if (!coreLookup.fallbackLocalPath.empty() && coreLookup.fallbackLocalPath != path) {
                                const std::string fbDir = absoluteParentDir(coreLookup.fallbackLocalPath);
                                const std::string fbNegKey = localArtworkNegativeKey(
                                    fbDir, coreLookup.fallbackLocalPath, tier);
                                if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                                    const std::string fbDirStd = fbDir;
                                    const std::string fbPathStd = coreLookup.fallbackLocalPath;
                                    const std::string fbDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                        fbDirStd, fbPathStd, tier);
                                    trackLegacyArtworkDedupKey(fbDedupKey);
                                    ensureArtworkStore()->resolveLocalAsync(
                                        fbDirStd, fbPathStd,
                                        tier, allowNowPlaying1024, priority, /*forceCheck=*/false, readBytes,
                                        [this, ownerLoop, alive, sharedReply, fbNegKey, delivery, isCurrentTrack, currentIdentity,
                                         generation, fbDedupKey, pal, ph](muzaiten::artwork::ResolveResult fbRes) mutable {
                                            if (!alive.alive()) return;
                                            muzaiten::native::postGuarded(
                                                *ownerLoop, alive,
                                                [this, sharedReply, fbNegKey, delivery, isCurrentTrack, currentIdentity,
                                                 generation, fbDedupKey, pal, ph,
                                                 fbRes = std::move(fbRes)]() mutable {
                                                    releaseLegacyArtworkDedupKey(fbDedupKey);
                                                    if (m_shuttingDown || !*sharedReply) return;
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Ready) {
                                                        m_localArtworkMisses.erase(fbNegKey);
                                                        Json payload = buildArtworkStoreReply(
                                                            fbRes, delivery, isCurrentTrack, currentIdentity);
                                                        if (!pal.empty()) payload["palette"] = pal;
                                                        if (!ph.empty()) payload["placeholder"] = ph;
                                                        (*sharedReply)(payload);
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                        && generation == m_artworkGeneration) {
                                                        rememberLocalArtworkMiss(fbNegKey);
                                                    }
                                                    Json missPayload = buildArtworkMissReply(
                                                        fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                            ? "definitive_missing" : "transient_missing",
                                                        isCurrentTrack && generation == m_artworkGeneration,
                                                        currentIdentity);
                                                    if (!pal.empty()) missPayload["palette"] = pal;
                                                    if (!ph.empty()) missPayload["placeholder"] = ph;
                                                    (*sharedReply)(missPayload);
                                                });
                                        });
                                    return;
                                }
                            }
                        }
                        const std::string missStatus = definitive
                            ? "definitive_missing"
                            : "transient_missing";
                        Json missPayload = buildArtworkMissReply(
                            missStatus, isCurrentTrack && generation == m_artworkGeneration, currentIdentity);
                        if (!pal.empty()) missPayload["palette"] = pal;
                        if (!ph.empty()) missPayload["placeholder"] = ph;
                        if (!fallbackContentId.empty()) missPayload["content_id"] = fallbackContentId;
                        (*sharedReply)(missPayload);
                    });
            });
        return Json::object();
    }

    if (source == "extension") {
        const std::string routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            nj::getString(args, "route_id"));
        const std::string artworkHandle = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            nj::getString(args, "artwork_handle"));
        const bool hasExplicitDetail = nj::hasField(args, "detail");
        const bool explicitDetail = nj::getBool(args, "detail", false);
        const std::uint64_t explicitSerial = nj::hasField(args, "serial")
            ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "serial", 0)))
            : 0;

        std::string matchedRouteId;
        std::string matchedHandle;
        std::uint64_t matchedSerial = 0;
        bool matchedDetail = false;

        if (nj::hasField(args, "artwork_handle")) {
            const auto route = m_catalogueRoutes.find(routeId);
            const auto stale = [&] {
                return buildArtworkMissReply("transient_missing", isCurrentTrack, currentIdentity);
            };
            if (route == m_catalogueRoutes.cend() || !m_core.m_ipc || !route->second.lastSession
                || route->second.clientId != m_core.m_ipc->currentIpcClientId()) return stale();
            const auto *found = hasExplicitDetail && !explicitDetail ? nullptr : route->second.artwork(artworkHandle, true);
            matchedDetail = found != nullptr;
            if (!found && (!hasExplicitDetail || !explicitDetail)) found = route->second.artwork(artworkHandle, false);
            matchedSerial = matchedDetail ? route->second.lastDetailSerial : route->second.lastPageSerial;
            if (!found || !matchedSerial || (explicitSerial && explicitSerial != matchedSerial)) return stale();
            matchedRouteId = routeId;
            matchedHandle = artworkHandle;
            extensionId = route->second.extensionId;
            connectionId = route->second.lastSession->connection.id;
            artworkRef = found->ref;
            sha256 = found->sha256 ? muzaiten::native::toHex(*found->sha256) : std::string{};
            const auto meta = route->second.artworkMeta(artworkHandle, matchedDetail);
            subjectUri = meta.subjectUri;
            mediaItem = meta.mediaItem;
            subjectConnectionId = meta.subjectConnectionId;
            subjectConnectionKnown = true;
            subjectProvisional = meta.subjectProvisional;
        } else if (!mediaUri.empty()) {
            if (const auto parsed = MediaRef::fromUri(mediaUri)) {
                if (extensionId.empty()) extensionId = parsed->extensionId;
                if (subjectUri.empty()) subjectUri = parsed->toUri();
                if (mediaItem.empty()) mediaItem = parsed->item;
            }
        }
        if (!subjectConnectionKnown) {
            subjectConnectionId = connectionId;
        }

        if (m_artworkVersions.size() >= 256) {
            std::erase_if(m_artworkVersions, [](const auto &kv) { return kv.second.expired(); });
        }
        const auto version = artworkVersion(extensionId, subjectConnectionId, subjectUri,
                                            artworkRef, sha256, subjectProvisional, forceCheck);
        const bool isAccountAvatar = nj::getBool(args, "account_avatar", false);
        const bool hasLiveCatalogueHandle = !isAccountAvatar && !matchedRouteId.empty()
            && !matchedHandle.empty() && matchedSerial > 0;
        // An account-scoped metadata entry blocks reading the private cached
        // artworkRef, not a public mediaItem fetch when connectionId is empty.
        const bool allowMediaItemFetch = !isAccountAvatar && !mediaItem.empty()
            && (!metaCacheBlockedByPin || connectionId.empty());
        const bool canFetchByRefOrItem = isAccountAvatar
            ? (m_core.m_extensions != nullptr
               && !extensionId.empty() && !artworkRef.empty()
               && m_core.m_extensions->canFetchAccountAvatar(extensionId, connectionId, artworkRef))
            : (m_core.m_extensions != nullptr
               && !extensionId.empty()
               && (!artworkRef.empty() || allowMediaItemFetch)
               && m_core.m_extensions->canFetchTrackArtwork(extensionId, connectionId));
        const bool extFetchable = hasLiveCatalogueHandle || canFetchByRefOrItem;

        if (isAccountAvatar && !extFetchable) {
            return buildArtworkMissReply("transient_missing", false, {});
        }

        if (!forceCheck && !extensionId.empty()) {
            const auto request = coverRequest(extensionId, subjectConnectionId, subjectUri,
                                              artworkRef, sha256, subjectProvisional);
            auto *store = ensureArtworkStore();
            const auto choice = store->selectExtension(request, tier, allowNowPlaying1024);
            if (choice.probe.hit && (!choice.needsValidation || !extFetchable)) {
                store->backfillExtension(request, choice);
                const auto &probe = choice.probe;
                const std::pair<std::string, int> touch{probe.contentId, probe.tier};
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touch, 1), true);
                reconcileExtensionArtwork(subjectUri, subjectConnectionId, probe.contentId);
                if (hasLiveCatalogueHandle && !probe.provisional && !subjectProvisional) {
                    ArtworkSyncItem item;
                    item.routeId = matchedRouteId;
                    item.artworkHandle = matchedHandle;
                    item.catalogueSerial = matchedSerial;
                    item.catalogueDetail = matchedDetail;
                    item.tier = probe.tier;
                    item.priority = priority;
                    item.extensionId = extensionId;
                    item.connectionId = connectionId;
                    item.subjectUri = subjectUri;
                    item.subjectConnectionId = subjectConnectionId;
                    item.artworkRef = artworkRef;
                    item.version = version;
                    recoverArtworkOriginal(item, probe);
                }
                return makeReadyFromProbe(probe, corePaletteHex, corePlaceholderHex);
            }
        }
        if ((!forceCheck || !extFetchable) && (!recordingId.empty() || !releaseId.empty())) {
            const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                /*hintsOnly=*/false, /*allowLowerTierFallback=*/!extFetchable);
            corePaletteHex = coreLookup.paletteHex;
            corePlaceholderHex = coreLookup.placeholderHex;
            coreContentId = coreLookup.contentId;
            if (coreLookup.warmHit.hit) {
                const std::pair<std::string, int> touchPair{coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                ensureArtworkStore()->touchRenditions(
                    std::span<const std::pair<std::string, int>>(&touchPair, 1), coreLookup.warmHitIsExtension);
                return makeReadyFromProbe(coreLookup.warmHit, corePaletteHex, corePlaceholderHex);
            }
        }

        if (extensionId.empty() || (artworkRef.empty() && mediaItem.empty())) {
            return attachCoreHints(
                buildArtworkMissReply("definitive_missing", isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        if (m_core.m_extensions == nullptr || (artworkRef.empty() && !extFetchable)) {
            return attachCoreHints(
                buildArtworkMissReply("transient_missing", false, {}),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        const std::string effectiveNegRef = !artworkRef.empty()
            ? artworkRef
            : ("item:" + mediaItem);
        const std::string negKey = extensionArtworkNegativeKey(extensionId, connectionId, effectiveNegRef, sha256, tier);
        if (forceCheck) {
            m_extensionArtworkMisses.erase(negKey);
        } else if (m_extensionArtworkMisses.contains(negKey)) {
            return attachCoreHints(
                buildArtworkMissReply("definitive_missing", isCurrentTrack, currentIdentity),
                corePaletteHex, corePlaceholderHex, coreContentId);
        }
        const auto deferCat = isCurrentTrack
            ? IpcServer::DeferCategory::Interactive
            : IpcServer::DeferCategory::BulkArtwork;
        auto reply = m_core.m_ipc ? m_core.m_ipc->deferReply(deferCat) : IpcServer::Reply{};
        if (!reply) {
            if (m_core.m_ipc && m_core.m_ipc->isCurrentCallDeferralRefused()) return Json::object();
            return makeError("Deferred IPC reply is unavailable");
        }
        PendingExtensionArtworkRequest req{
            extensionId, connectionId, artworkRef, sha256,
            matchedRouteId, matchedHandle, matchedSerial, matchedDetail,
            tier, allowNowPlaying1024, priority, negKey,
            delivery, forceCheck, isCurrentTrack, currentIdentity, std::move(reply),
            0, {}, recordingId, releaseId, listingId, corePaletteHex, corePlaceholderHex,
            subjectUri, mediaItem, subjectConnectionId, subjectProvisional,
        };
        req.isAccountAvatar = isAccountAvatar;
        req.version = version;
        req.epoch = m_artworkEvidenceEpoch;
        req.transport = artworkTransport(extensionId);
        req.requestedRef = artworkRef;
        req.requestedProvisional = subjectProvisional;
        resolveExtensionArtworkViaCatalogueOrHelper(std::move(req));
        return Json::object();
    }

    return makeError("artwork-resolve \"source\" must be local, extension, current, or core",
                     "invalid-request");
}

const ExtensionCatalogue::Item *RuntimeIpcV2::CatalogueRouteState::artworkItem(const std::string &handle, bool detail) const
{
    const auto &result = detail ? lastDetailResult : lastPageResult;
    if (!result || handle.empty()) return nullptr;
    const auto matches = [&](const ExtensionCatalogue::Item &item) {
        return item.artwork && item.artwork->handle == handle;
    };
    if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&result->content); root && matches(*root))
        return root;
    const auto &items = detail ? result->detailItems : std::get<ExtensionCatalogue::Page>(result->content).items;
    const auto match = std::ranges::find_if(items, matches);
    return match == items.cend() ? nullptr : &*match;
}

const ExtensionCatalogue::Artwork *RuntimeIpcV2::CatalogueRouteState::artwork(const std::string &handle, bool detail) const
{
    const auto *item = artworkItem(handle, detail);
    return item && item->artwork ? &*item->artwork : nullptr;
}

void RuntimeIpcV2::CatalogueRouteState::rebuildArtworkMeta(bool detail)
{
    auto &map = detail ? detailArtworkMeta : pageArtworkMeta;
    map.clear();
    const auto &result = detail ? lastDetailResult : lastPageResult;
    if (!result) return;
    const std::string extId = !result->session.extension.empty() ? result->session.extension : extensionId;
    const std::string sessionConnId = result->session.connection.id;
    const auto recordItem = [&](const ExtensionCatalogue::Item &item) {
        if (!item.artwork || item.artwork->handle.empty()) return;
        CatalogueArtworkMeta meta;
        meta.subjectProvisional = item.artwork->provisional;
        if (item.isTrackLike() && !item.isBatchWrapper()) {
            const std::string bareItem = (item.listing && !item.listing->source.ref.key.empty())
                ? item.listing->source.ref.key
                : item.source.ref.key;
            if (!bareItem.empty()) {
                const std::string uri = MediaRef{extId, bareItem}.toUri();
                if (!uri.empty()) {
                    meta.subjectUri = uri;
                    meta.mediaItem = bareItem;
                }
            }
        }
        const bool isPublic = item.source.reportedScope == ExtensionCatalogue::ReportedScope::Public
            && (!item.listing || item.listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public);
        meta.subjectConnectionId = isPublic ? std::string{} : sessionConnId;
        map.insert_or_assign(item.artwork->handle, std::move(meta));
    };
    if (const auto *root = std::get_if<ExtensionCatalogue::Item>(&result->content)) {
        recordItem(*root);
    }
    const auto &items = detail ? result->detailItems : std::get<ExtensionCatalogue::Page>(result->content).items;
    for (const auto &item : items) recordItem(item);
}

RuntimeIpcV2::CatalogueRouteState::CatalogueArtworkMeta
RuntimeIpcV2::CatalogueRouteState::artworkMeta(const std::string &handle, bool detail) const
{
    if (handle.empty()) return {};
    const auto &map = detail ? detailArtworkMeta : pageArtworkMeta;
    if (const auto it = map.find(handle); it != map.cend()) {
        return it->second;
    }
    const auto *item = artworkItem(handle, detail);
    if (!item || !item->artwork) return {};
    const auto &result = detail ? lastDetailResult : lastPageResult;
    const std::string extId = (result && !result->session.extension.empty()) ? result->session.extension : extensionId;
    const std::string sessionConnId = result ? result->session.connection.id : std::string{};
    CatalogueArtworkMeta meta;
    meta.subjectProvisional = item->artwork->provisional;
    if (item->isTrackLike() && !item->isBatchWrapper()) {
        const std::string bareItem = (item->listing && !item->listing->source.ref.key.empty())
            ? item->listing->source.ref.key
            : item->source.ref.key;
        if (!bareItem.empty()) {
            const std::string uri = MediaRef{extId, bareItem}.toUri();
            if (!uri.empty()) {
                meta.subjectUri = uri;
                meta.mediaItem = bareItem;
            }
        }
    }
    const bool isPublic = item->source.reportedScope == ExtensionCatalogue::ReportedScope::Public
        && (!item->listing || item->listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public);
    meta.subjectConnectionId = isPublic ? std::string{} : sessionConnId;
    return meta;
}

RuntimeIpcV2::Version RuntimeIpcV2::artworkVersion(
    const std::string &extension, const std::string &owner, const std::string &subject,
    const std::string &ref, const std::string &sha, bool provisional, bool force)
{
    if (extension.empty() || (subject.empty() && ref.empty())) return {};
    // Keep only live requests, including outstanding legacy resolve callbacks.
    auto &weak = m_artworkVersions[{extension, owner, subject, subject.empty() ? ref : std::string{}}];
    const auto previous = weak.lock();
    const bool same = previous && previous->ref == ref && previous->sha == sha
        && previous->provisional == provisional;
    if (!force && same) return previous;
    auto version = std::make_shared<ArtworkVersion>(ref, sha, provisional);
    if (previous) {
        previous->current = false;
        if (same) version->withdrawn = previous->withdrawn;
        else version->withdrawn.emplace(previous->ref, previous->sha, previous->provisional);
    }
    weak = version;
    return version;
}

std::string RuntimeIpcV2::artworkTransport(const std::string &extension) const
{
    if (const auto routing = m_core.serviceRouting()) {
        if (const auto entry = routing->extension(extension)) {
            return entry->activeConnectionId;
        }
    }
    return {};
}

bool RuntimeIpcV2::artworkConsumerCurrent(std::uint64_t clientId, const ArtworkSyncItem &item) const
{
    if (item.isCurrentTrack && (!m_core.m_player
        || artworkKeyForTrack(m_core.m_player->currentTrack()) != item.currentTrackIdentity)) return false;
    if (item.source != "extension") return true;
    if (item.isAccountAvatar
        && (!m_core.m_extensions
            || !m_core.m_extensions->canFetchAccountAvatar(item.extensionId, item.connectionId, item.artworkRef))) {
        return false;
    }
    if ((item.version && !item.version->current) || item.transport != artworkTransport(item.extensionId)) return false;
    if (item.routeId.empty()) return true;
    const auto route = m_catalogueRoutes.find(item.routeId);
    if (route == m_catalogueRoutes.cend() || route->second.clientId != clientId || !route->second.lastSession
        || route->second.extensionId != item.extensionId || route->second.lastSession->connection.id != item.connectionId
        || !m_core.m_extensions || !m_core.m_extensions->hasCatalogueRoute(item.routeId)) return false;
    const auto *art = route->second.artwork(item.artworkHandle, item.catalogueDetail);
    if (!art || art->ref != item.artworkRef) return false;
    const auto meta = route->second.artworkMeta(item.artworkHandle, item.catalogueDetail);
    return meta.subjectConnectionId == item.subjectConnectionId && meta.subjectUri == item.subjectUri
        && meta.subjectProvisional == item.subjectProvisional;
}

bool RuntimeIpcV2::checkArtworkRequest(PendingExtensionArtworkRequest &req)
{
    if (req.flight && !req.flight->wanted) return false;
    if (req.flight) {
        bool live = false;
        for (auto client = m_artworkSyncClients.cbegin(); client != m_artworkSyncClients.cend() && !live; ++client) {
            live = std::ranges::any_of(client->second.desired, [&](const auto &kv) {
                return kv.second.flight == req.flight && artworkConsumerCurrent(client->first, kv.second.item);
            });
        }
        if (!live) {
            if (req.reply) req.reply(buildArtworkMissReply("superseded", false, {}));
            return false;
        }
    }
    if (req.epoch != m_artworkEvidenceEpoch || (req.version && !req.version->current)
        || req.transport != artworkTransport(req.extensionId)
        || (req.isCurrentTrack && (!m_core.m_player
            || req.currentTrackIdentity != artworkKeyForTrack(m_core.m_player->currentTrack())))) {
        if (req.reply) req.reply(buildArtworkMissReply("superseded", false, {}));
        return false;
    }
    return refreshCatalogueArtwork(req);
}

bool RuntimeIpcV2::refreshCatalogueArtwork(PendingExtensionArtworkRequest &req)
{
    if (req.routeId.empty()) return true;
    const auto route = m_catalogueRoutes.find(req.routeId);
    const auto *art = route == m_catalogueRoutes.cend() ? nullptr
        : route->second.artwork(req.artworkHandle, req.catalogueDetail);
    if (art && route->second.lastSession && m_core.m_extensions
        && route->second.extensionId == req.extensionId && route->second.lastSession->connection.id == req.connectionId
        && m_core.m_extensions->hasCatalogueRoute(req.routeId) && art->ref == req.requestedRef) {
        req.catalogueSerial = req.catalogueDetail ? route->second.lastDetailSerial : route->second.lastPageSerial;
        return true;
    }
    if (req.reply) req.reply(buildArtworkMissReply("transient_missing", false, {}));
    return false;
}

void RuntimeIpcV2::resolveExtensionArtworkViaCatalogueOrHelper(PendingExtensionArtworkRequest req)
{
    if (!m_shuttingDown && m_core.m_extensions != nullptr
        && !req.routeId.empty() && !req.artworkHandle.empty()
        && req.catalogueSerial > 0
        && m_catalogueRoutes.contains(req.routeId)
        && m_core.m_extensions->hasCatalogueRoute(req.routeId)) {
        m_queuedCatalogueArtwork.push_back(std::move(req));
        pumpQueuedCatalogueArtwork();
        return;
    }
    resolveExtensionArtworkViaHelper(std::move(req));
}

void RuntimeIpcV2::pumpQueuedCatalogueArtwork()
{
    if (m_shuttingDown || m_core.m_extensions == nullptr) return;
    constexpr int bulkLimit = std::max(1, ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots);
    std::stable_sort(m_queuedCatalogueArtwork.begin(), m_queuedCatalogueArtwork.end(),
                     [](const auto &a, const auto &b) { return a.priority < b.priority; });
    int nonCriticalActive = static_cast<int>(std::ranges::count_if(
        m_activeCatalogueArtwork, [](const auto &kv) {
            return kv.second.priority != muzaiten::artwork::Priority::Critical;
        }));
    std::ptrdiff_t idx = 0;
    while (idx < static_cast<std::ptrdiff_t>(m_queuedCatalogueArtwork.size())
           && m_activeCatalogueArtwork.size() < ExtensionArtwork::maxPending) {
        const auto &queued = m_queuedCatalogueArtwork.at(idx);
        const bool isCritical = (queued.priority == muzaiten::artwork::Priority::Critical);
        if (!isCritical && m_core.m_extensions->hasForegroundMediaResolve(queued.extensionId)) {
            m_core.m_extensions->registerForegroundResolveIdleWake(
                queued.extensionId, static_cast<const void *>(&m_queuedCatalogueArtwork), m_alive.token(),
                [this]() { pumpQueuedCatalogueArtwork(); });
            ++idx;
            continue;
        }
        if (!isCritical && nonCriticalActive >= bulkLimit) {
            ++idx;
            continue;
        }
        PendingExtensionArtworkRequest req = std::move(m_queuedCatalogueArtwork[idx]);
        m_queuedCatalogueArtwork.erase(m_queuedCatalogueArtwork.begin() + idx);
        if (!checkArtworkRequest(req)) continue;
        markArtworkDispatch(req.flight);
        const std::uint64_t token = m_nextArtworkToken++;
        ExtensionArtwork::RouteRequest routeReq{
            req.routeId,
            req.artworkHandle,
            req.catalogueSerial,
            token,
            req.catalogueDetail,
            ExtensionArtwork::Size::Detail,
            std::nullopt,
            req.tier,
        };
        const bool reqCritical = (req.priority == muzaiten::artwork::Priority::Critical);
        m_activeCatalogueArtwork.insert_or_assign(token, std::move(req));
        if (!reqCritical) ++nonCriticalActive;
        m_core.m_extensions->requestCatalogueArtwork(std::move(routeReq));
    }
}

void RuntimeIpcV2::failCatalogueArtworkForRoute(const std::string &routeId)
{
    if (routeId.empty()) return;
    // If the dispatching route closes, unaffected peers retry on their own route.
    const auto retire = [&](PendingExtensionArtworkRequest &req) {
        if (req.flight) {
            for (auto &[_, client] : m_artworkSyncClients) {
                for (auto &[__, entry] : client.desired) {
                    if (entry.flight != req.flight || entry.item.routeId == routeId) continue;
                    entry.flight.reset();
                    entry.admitted = false;
                    entry.dispatchUs = 0;
                }
            }
        }
        if (req.reply) req.reply(buildArtworkMissReply("transient_missing", false, {}));
    };
    std::vector<PendingExtensionArtworkRequest> remaining;
    remaining.reserve(m_queuedCatalogueArtwork.size());
    for (auto &req : m_queuedCatalogueArtwork) {
        if (req.routeId == routeId) {
            retire(req);
        } else {
            remaining.push_back(std::move(req));
        }
    }
    m_queuedCatalogueArtwork = std::move(remaining);

    for (auto it = m_activeCatalogueArtwork.begin(); it != m_activeCatalogueArtwork.end(); ) {
        if (it->second.routeId == routeId) {
            auto req = std::move(it->second);
            it = m_activeCatalogueArtwork.erase(it);
            retire(req);
        } else {
            ++it;
        }
    }
    if (!m_queuedCatalogueArtwork.empty()) {
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this]() { pumpQueuedCatalogueArtwork(); });
    }
}

void RuntimeIpcV2::ingestExtensionArtworkBytes(PendingExtensionArtworkRequest req,
                                               std::vector<std::uint8_t> encodedBytes,
                                               const std::string &verifiedSha256Hex)
{
    if (m_shuttingDown || !req.reply) return;
    if (encodedBytes.empty()) {
        req.reply(buildArtworkMissReply("transient_missing", false, {}));
        return;
    }

    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    const bool readBytes = (req.delivery == "base64");
    auto sharedReq = std::make_shared<PendingExtensionArtworkRequest>(std::move(req));
    const std::string shaStd = verifiedSha256Hex;
    const std::string ingestDedupKey = muzaiten::artwork::ArtworkStore::extensionIngestJobKey(shaStd, sharedReq->tier);
    const bool trackLegacy = (sharedReq->syncClientId == 0 && !ingestDedupKey.empty());
    if (trackLegacy) {
        trackLegacyArtworkDedupKey(ingestDedupKey);
    } else if (sharedReq->flight) {
        sharedReq->flight->ingestDedupKey = ingestDedupKey;
    }
    const auto rawForSigning = retainArtworkOriginal(*sharedReq, encodedBytes);
    const std::int64_t encodedSize = static_cast<std::int64_t>(encodedBytes.size());
    const muzaiten::artwork::JobId ingestJobId = ensureArtworkStore()->ingestExtensionBytesAsync(
        // The worker may finish after its consumer has gone. Stage bytes only.
        {}, {}, {}, std::move(encodedBytes),
        shaStd,
        sharedReq->tier, sharedReq->allowNowPlaying1024, sharedReq->priority, readBytes,
        [this, ownerLoop, alive, sharedReq, trackLegacy, ingestDedupKey, rawForSigning, encodedSize](muzaiten::artwork::ResolveResult res) mutable {
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(
                *ownerLoop, alive,
                [this, sharedReq, trackLegacy, ingestDedupKey, rawForSigning, encodedSize, res = std::move(res)]() mutable {
                    if (trackLegacy) releaseLegacyArtworkDedupKey(ingestDedupKey);
                    if (m_shuttingDown || !sharedReq->reply || !checkArtworkRequest(*sharedReq)) return;
                    if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                        auto &accepted = *sharedReq;
                        if (accepted.version && accepted.version->publishedTier > accepted.tier) {
                            accepted.reply(buildArtworkMissReply("superseded", false, {}));
                            return;
                        }
                        if (accepted.version) accepted.version->publishedTier = accepted.tier;
                        m_extensionArtworkMisses.erase(accepted.negativeCacheKey);
                        ensureArtworkStore()->publishExtension(
                            {accepted.extensionId, accepted.subjectConnectionId,
                             accepted.subjectUri, accepted.artworkRef, {}, accepted.subjectProvisional},
                            res.contentId, std::clamp(accepted.tier, 256, 1200), accepted.forceCheck);
                        if (!accepted.subjectUri.empty() && !accepted.artworkRef.empty()
                            && (accepted.artworkRef != accepted.requestedRef || accepted.subjectProvisional != accepted.requestedProvisional)) {
                            m_core.healExtensionTrackArtworkRef(
                                accepted.subjectUri, accepted.extensionId, accepted.subjectConnectionId, accepted.artworkRef,
                                {}, accepted.subjectProvisional, accepted.requestedRef, accepted.subjectConnectionId.empty());
                        }
                        if (m_telemetry.enabled()) {
                            muzaiten::runtime::ArtworkTelemetryEvent ev;
                            ev.event = "ingest";
                            ev.subjectKey = !sharedReq->syncKey.empty()
                                ? sharedReq->syncKey
                                : sharedReq->artworkRef;
                            ev.verdict = "ready";
                            ev.reasonCode = "ready_direct_ext_alias";
                            ev.source = "extension";
                            ev.extensionId = sharedReq->extensionId;
                            ev.accountHash = m_telemetry.hashAccountId(sharedReq->connectionId);
                            ev.tier = sharedReq->tier;
                            ev.deliveredTier = res.tier;
                            ev.forceCheck = sharedReq->forceCheck;
                            ev.bytes = encodedSize;
                            ev.clientId = static_cast<std::int64_t>(sharedReq->syncClientId);
                            m_telemetry.emitEvent(std::move(ev));
                        }
                        std::string cacheKey;
                        std::string materializedPath;
                        Json payload = buildArtworkStoreReply(
                            res, sharedReq->delivery, sharedReq->isCurrentTrack,
                            sharedReq->currentTrackIdentity, &cacheKey, &materializedPath);
                        if (!sharedReq->corePaletteHex.empty()) {
                            payload["palette"] = sharedReq->corePaletteHex;
                        }
                        if (!sharedReq->corePlaceholderHex.empty()) {
                            payload["placeholder"] = sharedReq->corePlaceholderHex;
                        }
                        sharedReq->reply(payload);
                        if (sharedReq->syncClientId == 0 && !nj::hasField(payload, "error") && res.newlyMaterialized) {
                            publishArtworkUpdatedEvent(
                                cacheKey, materializedPath, /*invalidated=*/false,
                                res.contentId, res.tier);
                        }
                        acceptExtensionArtwork(*sharedReq, res.contentId, rawForSigning);
                        return;
                    }
                    const std::string missStatus = (res.status == muzaiten::artwork::ResolveStatus::Superseded)
                        ? "superseded"
                        : "transient_missing";
                    if (m_telemetry.enabled()) {
                        muzaiten::runtime::ArtworkTelemetryEvent ev;
                        ev.event = "ingest";
                        ev.subjectKey = !sharedReq->syncKey.empty()
                            ? sharedReq->syncKey
                            : sharedReq->artworkRef;
                        ev.verdict = (res.status == muzaiten::artwork::ResolveStatus::Superseded)
                            ? "superseded"
                            : "fallback";
                        ev.reasonCode = "miss_not_in_store_fetchable";
                        ev.source = "extension";
                        ev.extensionId = sharedReq->extensionId;
                        ev.accountHash = m_telemetry.hashAccountId(sharedReq->connectionId);
                        ev.tier = sharedReq->tier;
                        ev.forceCheck = sharedReq->forceCheck;
                        ev.bytes = encodedSize;
                        ev.clientId = static_cast<std::int64_t>(sharedReq->syncClientId);
                        m_telemetry.emitEvent(std::move(ev));
                    }
                    Json missPayload = buildArtworkMissReply(missStatus, false, {});
                    if (!sharedReq->corePaletteHex.empty()) {
                        missPayload["palette"] = sharedReq->corePaletteHex;
                    }
                    if (!sharedReq->corePlaceholderHex.empty()) {
                        missPayload["placeholder"] = sharedReq->corePlaceholderHex;
                    }
                    sharedReq->reply(missPayload);
                });
        });
    if (sharedReq->flight) sharedReq->flight->storeJobId = ingestJobId;
}

void RuntimeIpcV2::onCatalogueArtworkUpdated(ExtensionArtwork::RouteImage update)
{
    if (update.token == 0) {
        failCatalogueArtworkForRoute(update.route);
        return;
    }
    auto it = m_activeCatalogueArtwork.find(update.token);
    if (it == m_activeCatalogueArtwork.end()) return;
    if (it->second.routeId != update.route) return;
    auto req = std::move(it->second);
    m_activeCatalogueArtwork.erase(it);
    if (!m_queuedCatalogueArtwork.empty()) {
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this]() { pumpQueuedCatalogueArtwork(); });
    }
    if (m_shuttingDown || !req.reply || !checkArtworkRequest(req)) return;

    if (!req.evidenceDigest.empty()) {
        // A recovery is evidence-only. Never publish aliases, fall through
        // to a second fetch or sign a replacement for the displayed image.
        if (update.encoded.empty() || update.provisional
            || (!update.resolvedRef.empty() && update.resolvedRef != req.requestedRef)) return;
        const std::string actual = muzaiten::native::sha256Hex(
            std::span<const std::uint8_t>(update.encoded.data(), update.encoded.size()));
        if (actual != req.evidenceDigest) return;
        const auto *bytes = reinterpret_cast<const std::uint8_t *>(update.encoded.data());
        const std::vector<std::uint8_t> original(bytes, bytes + update.encoded.size());
        acceptExtensionArtwork(req, req.evidenceDigest, retainArtworkOriginal(req, original));
        return;
    }
    if (update.encoded.empty()) {
        const auto flight = req.flight;
        const auto request = resolveExtensionArtworkViaHelper(std::move(req));
        if (flight) flight->extTrackRequestId = request;
        return;
    }

    std::vector<std::uint8_t> raw(static_cast<std::size_t>(update.encoded.size()));
    std::memcpy(raw.data(), update.encoded.data(), raw.size());
    const std::string shaHex = (update.sha256.size() == 32)
        ? muzaiten::native::toHex(update.sha256)
        : (req.tier > 0 && req.tier < 1200 ? std::string{} : req.sha256);
    const std::string effectiveRef = !update.resolvedRef.empty() ? update.resolvedRef : req.artworkRef;
    const bool effectiveProvisional = update.provisional
        || (req.subjectProvisional && effectiveRef == req.artworkRef);
    req.artworkRef = effectiveRef;
    req.subjectProvisional = effectiveProvisional;
    ingestExtensionArtworkBytes(std::move(req), std::move(raw), shaHex);
}

Async::RequestId RuntimeIpcV2::resolveExtensionArtworkViaHelper(PendingExtensionArtworkRequest req)
{
    if (m_shuttingDown || m_core.m_extensions == nullptr) {
        if (req.reply) {
            req.reply(buildArtworkMissReply("transient_missing", false, {}));
        }
        return 0;
    }
    const auto alive = m_alive.token();
    const std::uint64_t generation = m_artworkGeneration;
    const std::string extId = req.extensionId;
    const std::string connId = req.connectionId;
    const std::string artRef = req.artworkRef;
    const std::string mediaItem = req.mediaItem;
    const std::string sha256 = req.sha256;
    const int tier = req.tier;
    const bool highPriority = (req.priority == muzaiten::artwork::Priority::Critical || req.isCurrentTrack);
    const bool isAccountAvatar = req.isAccountAvatar;
    markArtworkDispatch(req.flight);
    auto onVerified = [this, alive, generation, req = std::move(req)](ExtensionArtwork::VerifiedBytes verified, std::string errorCode) mutable {
            if (!alive.alive() || m_shuttingDown || !req.reply) return;
            if (!checkArtworkRequest(req)) return;
            if (verified.encoded.empty()) {
                if (errorCode == "superseded") {
                    req.reply(buildArtworkMissReply("superseded", false, {}));
                    return;
                }
                const bool deadRefError = (errorCode == "unknown_item"
                                           || errorCode == "not_found"
                                           || errorCode == "not-found"
                                           || errorCode == "no_artwork");
                if (deadRefError && !req.isAccountAvatar && !req.subjectUri.empty() && !req.artworkRef.empty()
                    && generation == m_artworkGeneration) {
                    m_core.markExtensionTrackArtworkRefDead(
                        req.subjectUri, req.extensionId, req.subjectConnectionId, req.artworkRef);
                }
                const bool definitive = (errorCode == "not_found"
                                         || errorCode == "not-found"
                                         || errorCode == "no_artwork"
                                         || errorCode == "invalid_ref");
                if (definitive && generation == m_artworkGeneration) {
                    rememberExtensionArtworkMiss(req.negativeCacheKey);
                }
                req.reply(buildArtworkMissReply(
                    definitive ? "definitive_missing" : "transient_missing",
                    req.isCurrentTrack && generation == m_artworkGeneration,
                    req.currentTrackIdentity));
                return;
            }
            std::vector<std::uint8_t> raw(static_cast<std::size_t>(verified.encoded.size()));
            std::memcpy(raw.data(), verified.encoded.data(), raw.size());
            const std::string shaHex = (verified.sha256.size() == 32)
                ? muzaiten::native::toHex(verified.sha256)
                : (req.tier > 0 && req.tier < 1200 ? std::string{} : req.sha256);
            const std::string effectiveRef = !verified.resolvedRef.empty() ? verified.resolvedRef : req.artworkRef;
            const bool effectiveProvisional = verified.provisional
                || (req.subjectProvisional && effectiveRef == req.artworkRef);
            req.artworkRef = effectiveRef;
            req.subjectProvisional = effectiveProvisional;
            ingestExtensionArtworkBytes(std::move(req), std::move(raw), shaHex);
        };
    if (isAccountAvatar) {
        return m_core.m_extensions->requestAccountAvatarBytes(
            extId, connId, artRef, std::move(onVerified), sha256, tier, highPriority);
    }
    return m_core.m_extensions->requestTrackArtworkBytes(
        extId, connId, artRef, std::move(onVerified), sha256, tier, highPriority, mediaItem);
}

void RuntimeIpcV2::trackLegacyArtworkDedupKey(const std::string &dedupKey)
{
    if (dedupKey.empty()) return;
    m_legacyArtworkDedupCounts[dedupKey] += 1;
}

void RuntimeIpcV2::releaseLegacyArtworkDedupKey(const std::string &dedupKey)
{
    if (dedupKey.empty()) return;
    const std::string qk = dedupKey;
    auto it = m_legacyArtworkDedupCounts.find(qk);
    if (it == m_legacyArtworkDedupCounts.end()) return;
    if (--it->second <= 0) {
        m_legacyArtworkDedupCounts.erase(it);
    }
}

bool RuntimeIpcV2::DesiredArtworkEntry::sameDemand(const ArtworkSyncItem &next) const
{
    return item.source == next.source && item.tier == next.tier
        && item.directory == next.directory && item.filePath == next.filePath
        && item.extensionId == next.extensionId && item.connectionId == next.connectionId
        && item.transport == next.transport && item.version == next.version
        && item.subjectUri == next.subjectUri && item.subjectConnectionId == next.subjectConnectionId
        && item.mediaItem == next.mediaItem && item.artworkRef == next.artworkRef && item.sha256 == next.sha256
        && item.subjectProvisional == next.subjectProvisional
        && item.isCurrentTrack == next.isCurrentTrack && item.currentTrackIdentity == next.currentTrackIdentity
        && item.recordingId == next.recordingId && item.releaseId == next.releaseId
        && item.listingId == next.listingId && item.preferRelease == next.preferRelease
        && item.isCoreFallbackLocal == next.isCoreFallbackLocal && item.forceCheck == next.forceCheck;
}

bool RuntimeIpcV2::hasPendingOrActiveHighPriorityArtworkSync() const
{
    for (auto it = m_artworkSyncClients.cbegin(); it != m_artworkSyncClients.cend(); ++it) {
        for (auto eit = it->second.desired.cbegin(); eit != it->second.desired.cend(); ++eit) {
            if (eit->second.item.resident || eit->second.completed) continue;
            if (eit->second.item.priority == muzaiten::artwork::Priority::Critical
                || eit->second.item.priority == muzaiten::artwork::Priority::Viewport) {
                return true;
            }
        }
    }
    return false;
}

void RuntimeIpcV2::syncArtworkSyncDwellTimer(std::int64_t delayMs)
{
    if (m_shuttingDown || delayMs <= 0) {
        m_artworkSyncDwellTimer.stop();
        return;
    }
    m_artworkSyncDwellTimer.start(static_cast<int>(delayMs));
}

void RuntimeIpcV2::markArtworkDispatch(const Flight &flight)
{
    if (!flight || !m_telemetry.enabled()) return;
    const auto now = m_telemetry.monotonicUs();
    for (auto &[_, client] : m_artworkSyncClients) {
        for (auto &[__, entry] : client.desired) {
            if (entry.flight == flight && !entry.dispatchUs) entry.dispatchUs = now;
        }
    }
}

void RuntimeIpcV2::enqueueArtworkReadyItem(std::uint64_t clientId, Json item)
{
    if (m_shuttingDown || clientId == 0) return;
    auto clientIt = m_artworkSyncClients.find(clientId);
    if (clientIt == m_artworkSyncClients.end()) return;
    auto &client = clientIt->second;

    const std::string key = nj::getString(item, "key");
    const auto entry = client.desired.find(key);
    if (entry != client.desired.cend() && entry->second.item.generation >= 0) {
        item["generation"] = entry->second.item.generation;
    }
    bool replaced = false;
    if (!key.empty()) {
        for (auto &existing : client.readyQueue) {
            if (nj::getString(existing, "key") == key) {
                existing = std::move(item);
                replaced = true;
                break;
            }
        }
    }
    if (!replaced) {
        constexpr std::size_t kMaxArtworkReadyQueue = 4096;
        while (client.readyQueue.size() >= kMaxArtworkReadyQueue) {
            const std::string evictedKey = nj::getString(client.readyQueue.front(), "key");
            client.readyQueue.erase(client.readyQueue.begin());
            if (!evictedKey.empty()) {
                if (auto desiredIt = client.desired.find(evictedKey); desiredIt != client.desired.end()) {
                    desiredIt->second.completed = false;
                }
            }
        }
        client.readyQueue.push_back(std::move(item));
    }

    if (!m_artworkReadyCoalesceTimer.isActive()) {
        m_artworkReadyCoalesceTimer.start(kArtworkReadyCoalesceMs);
    }
}

void RuntimeIpcV2::onClientOutboundDrained(std::uint64_t clientId)
{
    if (m_shuttingDown || m_flushingArtworkReadyQueues || clientId == 0) return;
    const auto it = m_artworkSyncClients.find(clientId);
    if (it != m_artworkSyncClients.cend() && it->second.readyQueueBackpressured && !it->second.readyQueue.empty()) {
        flushArtworkReadyQueues();
    }
}

void RuntimeIpcV2::flushArtworkReadyQueues()
{
    if (m_shuttingDown || m_core.m_ipc == nullptr || m_flushingArtworkReadyQueues) return;
    m_flushingArtworkReadyQueues = true;
    const auto resetFlushing = muzaiten::native::makeScopeGuard([this] { m_flushingArtworkReadyQueues = false; });
    bool anyPending = false;
    for (auto it = m_artworkSyncClients.begin(); it != m_artworkSyncClients.end(); ++it) {
        auto &client = it->second;
        auto &queue = client.readyQueue;
        if (queue.empty()) {
            client.readyQueueBackpressured = false;
            continue;
        }
        client.readyQueueBackpressured = false;
        std::size_t offset = 0;
        while (offset < queue.size()) {
            Json batch = Json::array();
            std::vector<muzaiten::runtime::ArtworkTelemetryEvent> deliveryEvents;
            const std::size_t end = std::min(queue.size(), offset + static_cast<std::size_t>(kArtworkReadyMaxBatch));
            for (std::size_t i = offset; i < end; ++i) {
                Json result = queue.at(i);
                const auto entry = client.desired.find(nj::getString(result, "key"));
                if (entry != client.desired.cend()) {
                    const auto &d = entry->second;
                    if (!d.completed) continue;
                    // Recheck ownership at the coalescing boundary. A retired
                    // descriptor still needs a terminal reply without pixels.
                    if (!artworkConsumerCurrent(it->first, d.item)) {
                        result = buildArtworkSyncResultObject(d.item.key, "superseded",
                                                              {}, {}, 0, true, std::nullopt);
                        if (d.item.generation >= 0)
                            result["generation"] = d.item.generation;
                    }
                    if (m_telemetry.enabled() && d.demandUs > 0 && d.admissionUs >= d.demandUs
                        && d.dispatchUs >= d.admissionUs) {
                        const auto now = m_telemetry.monotonicUs();
                        if (now >= d.dispatchUs) {
                            muzaiten::runtime::ArtworkTelemetryEvent timing;
                            timing.event = "delivery";
                            timing.verdict = nj::getString(result, "status");
                            timing.tier = d.item.tier;
                            timing.waitUs = d.admissionUs - d.demandUs;
                            timing.dispatchUs = d.dispatchUs - d.admissionUs;
                            timing.readyUs = now - d.dispatchUs;
                            deliveryEvents.push_back(std::move(timing));
                        }
                    }
                } else if (nj::getString(result, "status") != "superseded") {
                    continue;
                }
                batch.push_back(std::move(result));
            }
            if (batch.empty()) {
                offset = end;
                continue;
            }
            const bool sent = m_core.m_ipc->sendEventToClient(it->first, Json{
                {"type", "artwork-ready"},
                {"items", batch},
            });
            if (!sent) {
                // Keep unsent items queued and retry once outbound socket space drains.
                client.readyQueueBackpressured = true;
                anyPending = true;
                break;
            }
            offset = end;
            if (m_telemetry.enabled()) {
                for (auto &timing : deliveryEvents) {
                    m_telemetry.emitEvent(std::move(timing));
                }
                muzaiten::runtime::ArtworkTelemetryEvent ev;
                ev.event = "ready_flush";
                ev.subjectKey = batch.size() == 1
                    ? nj::getString(batch.at(0), "key")
                    : std::format("batch:{}", batch.size());
                ev.verdict = "ready";
                ev.reasonCode = "ready_flush_batch";
                ev.batchCount = static_cast<int>(batch.size());
                ev.clientId = static_cast<std::int64_t>(it->first);
                m_telemetry.emitEvent(std::move(ev));
            }
        }
        if (offset >= queue.size()) {
            queue.clear();
        } else if (offset > 0) {
            queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(offset));
        }
    }
    if (anyPending) {
        if (!m_artworkReadyCoalesceTimer.isActive()) {
            m_artworkReadyCoalesceTimer.start(50);
        }
    }
}

void RuntimeIpcV2::onArtworkSyncJobCompleted(const Flight &flight, const Json &resultItem)
{
    if (m_shuttingDown || !flight || !flight->wanted) return;
    flight->wanted = false;
    for (auto client = m_artworkSyncClients.begin(); client != m_artworkSyncClients.end(); ++client) {
        for (auto &[_, entry] : client->second.desired) {
            if (entry.flight != flight) continue;
            entry.admitted = false;
            entry.completed = true;
            entry.flight.reset();
            Json result = resultItem;
            result["key"] = entry.item.key;
            enqueueArtworkReadyItem(client->first, std::move(result));
        }
    }
    // A route can fail synchronously inside the catalogue pump.
    muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this]() { pumpArtworkSyncAdmissions(); });
}

void RuntimeIpcV2::invalidateArtworkSync()
{
    std::vector<Flight> dropped;
    for (auto &[_, client] : m_artworkSyncClients) {
        for (const auto &[__, entry] : std::as_const(client.desired)) {
            if (entry.flight) dropped.push_back(entry.flight);
        }
    }
    m_artworkSyncClients.clear();
    m_artworkVersions.clear();
    reconcileAllArtworkSyncQueues(dropped);
    syncArtworkSyncDwellTimer(0);
}

void RuntimeIpcV2::reconcileAllArtworkSyncQueues(const std::vector<Flight> &droppedJobs)
{
    std::unordered_set<ArtworkFlight *> live;
    std::unordered_set<std::string> desiredStoreKeys;
    for (const auto &[_, client] : std::as_const(m_artworkSyncClients)) {
        for (const auto &[__, entry] : client.desired) {
            if (!entry.flight) continue;
            live.insert(entry.flight.get());
            if (!entry.item.storeDedupKey.empty()) desiredStoreKeys.insert(entry.item.storeDedupKey);
            if (!entry.flight->ingestDedupKey.empty()) desiredStoreKeys.insert(entry.flight->ingestDedupKey);
        }
    }
    for (auto it = m_legacyArtworkDedupCounts.cbegin(); it != m_legacyArtworkDedupCounts.cend(); ++it) {
        if (it->second > 0) desiredStoreKeys.insert(it->first);
    }
    for (const auto &flight : droppedJobs) {
        if (!flight || !flight->wanted || live.contains(flight.get())) continue;
        flight->wanted = false;
        if (flight->storeJobId && m_artworkStore) m_artworkStore->cancelJob(flight->storeJobId);
        if (flight->extTrackRequestId && m_core.m_extensions) {
            m_core.m_extensions->cancelQueuedTrackArtworkBytes(flight->extTrackRequestId);
        }
    }
    if (m_artworkStore) m_artworkStore->reconcileDesiredKeys(desiredStoreKeys, true);
    std::erase_if(m_queuedCatalogueArtwork, [](const auto &req) { return req.flight && !req.flight->wanted; });
    for (auto &req : m_queuedCatalogueArtwork) {
        if (!req.flight) continue;
        req.priority = muzaiten::artwork::Priority::Prefetch;
        for (const auto &[_, client] : std::as_const(m_artworkSyncClients)) {
            for (const auto &[__, entry] : client.desired) {
                if (entry.flight == req.flight) req.priority = std::min(req.priority, entry.item.priority);
            }
        }
    }
    if (!m_queuedCatalogueArtwork.empty()) pumpQueuedCatalogueArtwork();
}

void RuntimeIpcV2::admitArtworkSyncEntry(std::uint64_t clientId, DesiredArtworkEntry &entry)
{
    if (m_shuttingDown || entry.item.resident || entry.admitted || entry.completed) return;

    auto *store = ensureArtworkStore();
    const ArtworkSyncItem item = entry.item;

    // Fast re-probe: another tile or client may have warmed this rendition during the dwell window.
    if (!item.forceCheck) {
        if (item.source == "local") {
            const auto probe = store->probeLocal(
                item.directory,
                item.filePath,
                item.tier, item.allowNowPlaying1024);
            if (probe.hit) {
                const std::string path = probe.path;
                const std::string contentId = probe.contentId;
                if (item.isCurrentTrack && m_core.m_player
                    && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                    m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                    m_currentArtworkKey = contentId + '-' + std::to_string(probe.tier);
                    m_currentArtworkPath = path;
                }
                const std::pair<std::string, int> touchPair{probe.contentId, probe.tier};
                if (!item.isCoreFallbackLocal) reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touchPair, 1), false);
                entry.completed = true;
                entry.admitted = false;
                enqueueArtworkReadyItem(
                    clientId,
                    buildArtworkSyncResultObject(item.key, "ready", path, contentId,
                                                 probe.tier, probe.opaque, probe.avgRgb,
                                                 item.corePaletteHex, item.corePlaceholderHex));
                return;
            }
        } else if (item.source == "extension" && !item.extensionId.empty()) {
            const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                              item.artworkRef, item.sha256, item.subjectProvisional);
            const auto choice = store->selectExtension(request, item.tier, item.allowNowPlaying1024);
            const auto &probe = choice.probe;
            if (probe.hit && !choice.needsValidation) {
                store->backfillExtension(request, choice);
                const std::string path = probe.path;
                const std::string contentId = probe.contentId;
                if (item.isCurrentTrack && m_core.m_player
                    && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                    m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                    m_currentArtworkKey = contentId + '-' + std::to_string(probe.tier);
                    m_currentArtworkPath = path;
                }
                const std::pair<std::string, int> touchPair{probe.contentId, probe.tier};
                reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                store->touchRenditions(std::span<const std::pair<std::string, int>>(&touchPair, 1), true);
                entry.completed = true;
                entry.admitted = false;
                enqueueArtworkReadyItem(
                    clientId,
                    buildArtworkSyncResultObject(item.key, "ready", path, contentId,
                                                 probe.tier, probe.opaque, probe.avgRgb,
                                                 item.corePaletteHex, item.corePlaceholderHex));
                return;
            }
        }
    }

    entry.admitted = true;
    const auto flight = entry.flight = std::make_shared<ArtworkFlight>();
    if (m_telemetry.enabled()) {
        entry.admissionUs = m_telemetry.monotonicUs();
        muzaiten::runtime::ArtworkTelemetryEvent ev;
        ev.event = "admit";
        ev.subjectKey = item.key;
        ev.verdict = "pending";
        ev.reasonCode = "ready_in_flight_pending";
        ev.source = item.source;
        ev.extensionId = item.extensionId;
        ev.accountHash = m_telemetry.hashAccountId(item.connectionId);
        ev.tier = item.tier;
        ev.forceCheck = item.forceCheck;
        ev.metaCacheHit = item.metaCacheFilled;
        ev.coreFallback = item.isCoreFallbackLocal;
        ev.clientId = static_cast<std::int64_t>(clientId);
        m_telemetry.emitEvent(std::move(ev));
    }
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    const std::uint64_t generation = m_artworkGeneration;

    if (item.source == "local") {
        const std::string key = item.key;
        const std::string negKey = item.negativeCacheKey;
        const bool isCurrentTrack = item.isCurrentTrack;
        const std::string currentIdentity = item.currentTrackIdentity;
        const std::string originalFilePath = item.filePath;
        const std::string audioPathStd = item.filePath;
        const std::string recordingId = item.recordingId;
        const std::string releaseId = item.releaseId;
        const bool preferRelease = item.preferRelease;
        const int tier = item.tier;
        const bool allowNowPlaying1024 = item.allowNowPlaying1024;
        const auto priority = item.priority;
        const bool forceCheck = item.forceCheck;
        const bool isCoreFallbackLocal = item.isCoreFallbackLocal;
        const std::string corePaletteHex = item.corePaletteHex;
        const std::string corePlaceholderHex = item.corePlaceholderHex;
        markArtworkDispatch(flight);
        flight->storeJobId = store->resolveLocalAsync(
            item.directory,
            audioPathStd,
            tier, allowNowPlaying1024, priority, forceCheck, /*readBytes=*/false,
            [this, ownerLoop, alive, flight, key, negKey, isCurrentTrack, currentIdentity, generation,
             originalFilePath, audioPathStd, recordingId, releaseId, preferRelease, tier,
             allowNowPlaying1024, priority, forceCheck, isCoreFallbackLocal,
             corePaletteHex, corePlaceholderHex](
                muzaiten::artwork::ResolveResult res) mutable {
                if (!alive.alive()) return;
                muzaiten::native::postGuarded(
                    *ownerLoop, alive,
                    [this, ownerLoop, alive, flight, key, negKey, isCurrentTrack, currentIdentity, generation,
                     originalFilePath, audioPathStd, recordingId, releaseId, preferRelease, tier,
                     allowNowPlaying1024, priority, forceCheck, isCoreFallbackLocal,
                     corePaletteHex, corePlaceholderHex,
                     res = std::move(res)]() mutable {
                        if (m_shuttingDown || !flight->wanted) return;
                        if (res.status == muzaiten::artwork::ResolveStatus::Ready) {
                            m_localArtworkMisses.erase(negKey);
                            const std::string path = res.path;
                            const std::string contentId = res.contentId;
                            if (isCurrentTrack && generation == m_artworkGeneration && m_core.m_player
                                && currentIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                                m_currentArtworkTrackIdentity = currentIdentity;
                                m_currentArtworkKey = contentId + '-' + std::to_string(res.tier);
                                m_currentArtworkPath = path;
                            }
                            onArtworkSyncJobCompleted(
                                flight,
                                buildArtworkSyncResultObject(key, "ready", path, contentId,
                                                             res.tier, res.opaque, res.avgRgb,
                                                             corePaletteHex, corePlaceholderHex));
                            if (generation == m_artworkGeneration && !isCoreFallbackLocal)
                                reconcileLocalArtwork({}, originalFilePath, res.contentId, tier, &res);
                            return;
                        }
                        if (res.status == muzaiten::artwork::ResolveStatus::Superseded) {
                            onArtworkSyncJobCompleted(
                                flight,
                                buildArtworkSyncResultObject(key, "superseded", {}, {}, 0, true, std::nullopt));
                            return;
                        }
                        const bool definitive = (res.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing);
                        if (definitive && generation == m_artworkGeneration) {
                            rememberLocalArtworkMiss(negKey);
                        }
                        std::string pal = corePaletteHex;
                        std::string ph = corePlaceholderHex;
                        std::string fallbackContentId;
                        // Only after local decode completes definitive-missing may we fall back to Core.
                        if (definitive && !isCoreFallbackLocal
                            && (!recordingId.empty() || !releaseId.empty())) {
                            const CoreArtworkLookup coreLookup = resolveArtworkViaCore(
                                nullptr, recordingId, releaseId, preferRelease, tier, allowNowPlaying1024,
                                /*hintsOnly=*/false, /*allowLowerTierFallback=*/true);
                            if (!coreLookup.paletteHex.empty()) pal = coreLookup.paletteHex;
                            if (!coreLookup.placeholderHex.empty()) ph = coreLookup.placeholderHex;
                            if (!coreLookup.contentId.empty()) fallbackContentId = coreLookup.contentId;
                            if (coreLookup.warmHit.hit) {
                                const std::pair<std::string, int> touchPair{
                                    coreLookup.warmHit.contentId, coreLookup.warmHit.tier};
                                ensureArtworkStore()->touchRenditions(
                                    std::span<const std::pair<std::string, int>>(&touchPair, 1),
                                    coreLookup.warmHitIsExtension);
                                const std::string path = coreLookup.warmHit.path;
                                const std::string contentId = coreLookup.warmHit.contentId;
                                if (isCurrentTrack && generation == m_artworkGeneration && m_core.m_player
                                    && currentIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                                    m_currentArtworkTrackIdentity = currentIdentity;
                                    m_currentArtworkKey = contentId + '-'
                                        + std::to_string(coreLookup.warmHit.tier);
                                    m_currentArtworkPath = path;
                                }
                                onArtworkSyncJobCompleted(
                                    flight,
                                    buildArtworkSyncResultObject(key, "ready", path, contentId,
                                                                 coreLookup.warmHit.tier, coreLookup.warmHit.opaque,
                                                                 coreLookup.warmHit.avgRgb, pal, ph));
                                return;
                            }
                            if (!coreLookup.fallbackLocalPath.empty()
                                && coreLookup.fallbackLocalPath != originalFilePath) {
                                const std::string fbDir = absoluteParentDir(coreLookup.fallbackLocalPath);
                                const std::string fbNegKey = localArtworkNegativeKey(
                                    fbDir, coreLookup.fallbackLocalPath, tier);
                                if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                                    flight->ingestDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                        fbDir,
                                        coreLookup.fallbackLocalPath, tier);
                                    const auto jobId = ensureArtworkStore()->resolveLocalAsync(
                                        fbDir,
                                        coreLookup.fallbackLocalPath,
                                        tier, allowNowPlaying1024, priority, /*forceCheck=*/false, /*readBytes=*/false,
                                        [this, ownerLoop, alive, flight, key, fbNegKey, isCurrentTrack, currentIdentity,
                                         generation, pal, ph](muzaiten::artwork::ResolveResult fbRes) mutable {
                                            if (!alive.alive()) return;
                                            muzaiten::native::postGuarded(
                                                *ownerLoop, alive,
                                                [this, flight, key, fbNegKey, isCurrentTrack, currentIdentity,
                                                 generation, pal, ph, fbRes = std::move(fbRes)]() mutable {
                                                    if (m_shuttingDown || !flight->wanted) return;
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Ready) {
                                                        m_localArtworkMisses.erase(fbNegKey);
                                                        const std::string path = fbRes.path;
                                                        const std::string contentId = fbRes.contentId;
                                                        if (isCurrentTrack && generation == m_artworkGeneration
                                                            && m_core.m_player
                                                            && currentIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                                                            m_currentArtworkTrackIdentity = currentIdentity;
                                                            m_currentArtworkKey = contentId + '-'
                                                                + std::to_string(fbRes.tier);
                                                            m_currentArtworkPath = path;
                                                        }
                                                        onArtworkSyncJobCompleted(
                                                            flight,
                                                            buildArtworkSyncResultObject(
                                                                key, "ready", path, contentId,
                                                                fbRes.tier, fbRes.opaque, fbRes.avgRgb, pal, ph));
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::Superseded) {
                                                        onArtworkSyncJobCompleted(
                                                            flight,
                                                            buildArtworkSyncResultObject(
                                                                key, "superseded", {}, {}, 0, true, std::nullopt));
                                                        return;
                                                    }
                                                    if (fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                        && generation == m_artworkGeneration) {
                                                        rememberLocalArtworkMiss(fbNegKey);
                                                    }
                                                    const std::string fbStatus =
                                                        fbRes.status == muzaiten::artwork::ResolveStatus::DefinitiveMissing
                                                            ? "definitive_missing" : "transient_missing";
                                                    (void)buildArtworkMissReply(
                                                        fbStatus,
                                                        isCurrentTrack && generation == m_artworkGeneration,
                                                        currentIdentity);
                                                    onArtworkSyncJobCompleted(
                                                        flight,
                                                        buildArtworkSyncResultObject(
                                                            key, fbStatus, {}, {}, 0, true, std::nullopt,
                                                            pal, ph));
                                                });
                                        });
                                    flight->storeJobId = jobId;
                                    return;
                                }
                            }
                        }
                        const std::string status = definitive
                            ? "definitive_missing"
                            : "transient_missing";
                        // Status must stop naming a cover the current song no longer has.
                        (void)buildArtworkMissReply(
                            status, isCurrentTrack && generation == m_artworkGeneration, currentIdentity);
                        onArtworkSyncJobCompleted(
                            flight,
                            buildArtworkSyncResultObject(key, status, {}, fallbackContentId, 0, true, std::nullopt, pal, ph));
                    });
            });
        return;
    }

    if (item.source == "extension") {
        const std::string key = item.key;
        const std::string corePaletteHex = item.corePaletteHex;
        const std::string corePlaceholderHex = item.corePlaceholderHex;
        IpcServer::Reply syncReply = [this, alive, flight, key, corePaletteHex, corePlaceholderHex](const Json &payload) {
            if (!alive.alive() || m_shuttingDown || !flight->wanted) return;
            const std::string status = nj::getString(payload, "status", "transient_missing");
            const std::string path = nj::getString(payload, "path");
            const std::string contentId = nj::getString(payload, "content_id");
            const int tier = static_cast<int>(nj::getInt64(payload, "tier", 0));
            const bool opaque = nj::getBool(payload, "opaque", true);
            std::optional<std::uint32_t> avgRgb;
            if (const Json *rgbVal = nj::findField(payload, "avg_rgb"); rgbVal && rgbVal->is_number()) {
                const std::int64_t rawRgb = nj::getInt64Or(*rgbVal, -1);
                if (rawRgb >= 0 && rawRgb <= 0xFFFFFFLL) {
                    avgRgb = static_cast<std::uint32_t>(rawRgb);
                }
            }
            const std::string pal = nj::getString(payload, "palette", corePaletteHex);
            const std::string ph = nj::getString(payload, "placeholder", corePlaceholderHex);
            onArtworkSyncJobCompleted(
                flight,
                buildArtworkSyncResultObject(key, status, path, contentId, tier, opaque, avgRgb, pal, ph));
        };
        PendingExtensionArtworkRequest req{
            item.extensionId, item.connectionId, item.artworkRef, item.sha256,
            item.routeId, item.artworkHandle, item.catalogueSerial, item.catalogueDetail,
            item.tier, item.allowNowPlaying1024, item.priority, item.negativeCacheKey,
            "path", item.forceCheck, item.isCurrentTrack, item.currentTrackIdentity,
            std::move(syncReply), clientId, key,
            item.recordingId, item.releaseId, item.listingId, item.corePaletteHex, item.corePlaceholderHex,
            item.subjectUri, item.mediaItem, item.subjectConnectionId, item.subjectProvisional,
        };
        req.isAccountAvatar = item.isAccountAvatar;
        req.flight = flight;
        req.version = item.version;
        req.epoch = m_artworkEvidenceEpoch;
        req.transport = item.transport;
        req.requestedRef = item.artworkRef;
        req.requestedProvisional = item.subjectProvisional;
        if (!m_shuttingDown && m_core.m_extensions != nullptr
            && !req.routeId.empty() && !req.artworkHandle.empty()
            && req.catalogueSerial > 0
            && m_catalogueRoutes.contains(req.routeId)
            && m_core.m_extensions->hasCatalogueRoute(req.routeId)) {
            resolveExtensionArtworkViaCatalogueOrHelper(std::move(req));
        } else {
            flight->extTrackRequestId = resolveExtensionArtworkViaHelper(std::move(req));
        }
    }
}

void RuntimeIpcV2::pumpArtworkSyncAdmissions()
{
    if (m_shuttingDown || m_pumpingArtwork) return;
    m_pumpingArtwork = true;
    using muzaiten::artwork::Priority;
    struct Candidate {
        std::uint64_t client;
        DesiredArtworkEntry *entry;
        int round;
        std::uint64_t lastTurn;
    };
    const auto now = artworkSyncNowMs();
    const bool allowPrefetch = !hasPendingOrActiveHighPriorityArtworkSync();
    std::int64_t delay = 0;
    std::vector<Candidate> candidates;
    std::vector<DesiredArtworkEntry *> active;
    std::unordered_set<ArtworkFlight *> seen;
    std::unordered_set<ArtworkFlight *> criticalExtFlights;
    int local = 0;
    int extension = 0;
    for (auto client = m_artworkSyncClients.begin(); client != m_artworkSyncClients.end(); ++client) {
        auto &clientState = client->second;
        int rounds[3]{};
        for (const auto &key : std::as_const(clientState.rank)) {
            auto it = clientState.desired.find(key);
            if (it == clientState.desired.end() || it->second.item.resident || it->second.completed) continue;
            auto &d = it->second;
            const auto &item = d.item;
            const bool ext = item.source == "extension";
            if (d.flight) {
                if (ext && item.priority == Priority::Critical) {
                    criticalExtFlights.insert(d.flight.get());
                }
                if (!seen.contains(d.flight.get())) {
                    seen.insert(d.flight.get());
                    active.push_back(&d);
                    ++(ext ? extension : local);
                }
                continue;
            }
            std::int64_t remaining = 0;
            if (item.priority == Priority::Prefetch) {
                if (!allowPrefetch) continue;
                remaining = kArtworkPrefetchIdleMs - clientState.reportedIdleMs - (now - clientState.lastSyncAtMs);
            } else if (item.priority == Priority::Viewport && clientState.reportedIdleMs < kArtworkDwellIdleOverrideMs) {
                remaining = (ext ? kArtworkDwellExtensionMs : kArtworkDwellLocalMs) - (now - d.firstSeenMs);
            }
            if (remaining > 0) {
                if (!delay || delay > remaining) delay = remaining;
                continue;
            }
            candidates.push_back({client->first, &d, rounds[static_cast<int>(item.priority)]++, clientState.lastTurn});
        }
    }
    int extNonCritical = extension - static_cast<int>(criticalExtFlights.size());
    // Serve one row per client per round. Rotate ties toward the least recently served client.
    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
        return std::tie(a.entry->item.priority, a.round, a.lastTurn, a.client)
             < std::tie(b.entry->item.priority, b.round, b.lastTurn, b.client);
    });
    for (const auto &candidate : candidates) {
        auto &entry = *candidate.entry;
        const auto &item = entry.item;
        if (!artworkConsumerCurrent(candidate.client, item)) {
            entry.completed = true;
            enqueueArtworkReadyItem(candidate.client, buildArtworkSyncResultObject(
                item.key, "superseded", {}, {}, 0, true, std::nullopt));
            continue;
        }
        const bool ext = item.source == "extension";
        const auto duplicate = std::ranges::find_if(active, [&](const auto *other) {
            return other->flight && other->sameDemand(item);
        });
        if (duplicate != active.end()) {
            entry.admitted = true;
            entry.flight = (*duplicate)->flight;
            if (ext && item.priority == Priority::Critical
                && criticalExtFlights.insert(entry.flight.get()).second) {
                --extNonCritical;
            }
            if (m_telemetry.enabled()) {
                entry.admissionUs = m_telemetry.monotonicUs();
                if ((*duplicate)->dispatchUs) entry.dispatchUs = entry.admissionUs;
            }
            continue;
        }
        if (ext && item.priority != Priority::Critical && m_core.m_extensions
            && m_core.m_extensions->hasForegroundMediaResolve(item.extensionId)) {
            m_core.m_extensions->registerForegroundResolveIdleWake(
                item.extensionId, static_cast<const void *>(this), m_alive.token(),
                [this]() {
                    pumpArtworkSyncAdmissions();
                    pumpQueuedCatalogueArtwork();
                });
            continue;
        }
        constexpr int extBulkLimit = std::max(1, ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots);
        if (ext) {
            if (extension >= ExtensionArtwork::maxPending) continue;
            if (item.priority != Priority::Critical && extNonCritical >= extBulkLimit) continue;
        } else {
            if (local >= kLocalArtworkLimit) continue;
        }
        m_artworkSyncClients[candidate.client].lastTurn = ++m_artworkTurn;
        admitArtworkSyncEntry(candidate.client, entry);
        if (entry.flight) {
            if (ext) {
                ++extension;
                if (item.priority == Priority::Critical) {
                    criticalExtFlights.insert(entry.flight.get());
                } else {
                    ++extNonCritical;
                }
            } else {
                ++local;
            }
            active.push_back(&entry);
        }
    }
    if (!allowPrefetch && !hasPendingOrActiveHighPriorityArtworkSync()) delay = 1;
    m_pumpingArtwork = false;
    syncArtworkSyncDwellTimer(delay);
}

void RuntimeIpcV2::cleanupClientArtworkSync(std::uint64_t clientId)
{
    if (clientId == 0) return;
    auto it = m_artworkSyncClients.find(clientId);
    if (it == m_artworkSyncClients.end()) return;

    std::vector<Flight> droppedJobs;
    for (const auto &[_, entry] : std::as_const(it->second.desired)) {
        if (entry.flight) droppedJobs.push_back(entry.flight);
    }
    m_artworkSyncClients.erase(it);

    reconcileAllArtworkSyncQueues(droppedJobs);
    pumpArtworkSyncAdmissions();

    if (m_artworkReadyCoalesceTimer.isActive()) {
        bool anyQueued = false;
        for (auto cit = m_artworkSyncClients.cbegin(); cit != m_artworkSyncClients.cend(); ++cit) {
            if (!cit->second.readyQueue.empty()) {
                anyQueued = true;
                break;
            }
        }
        if (!anyQueued) {
            m_artworkReadyCoalesceTimer.stop();
        }
    }
}

Json RuntimeIpcV2::handleArtworkSync(const Json &args)
{
    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    if (clientId == 0) {
        return makeError("artwork-sync requires a connected IPC client",
                         "unavailable");
    }
    if (const Json *itemsVal = nj::findField(args, "items"); itemsVal && !itemsVal->is_array()) {
        return makeError("artwork-sync \"items\" must be an array",
                         "invalid-request");
    }

    const std::int64_t nowMs = artworkSyncNowMs();
    const std::int64_t idleMs = std::clamp<std::int64_t>(nj::getInt64(args, "idle_ms", 0),
                                              0, kArtworkPrefetchIdleMs);
    const Json itemsArr = nj::getArrayOrEmpty(args, "items");
    const std::ptrdiff_t itemCount = std::min(static_cast<std::ptrdiff_t>(itemsArr.size()), kArtworkSyncMaxItems);

    auto &client = m_artworkSyncClients[clientId];
    client.clientId = clientId;
    client.lastSyncAtMs = nowMs;
    client.reportedIdleMs = idleMs;

    auto *store = ensureArtworkStore();
    if (m_artworkVersions.size() >= 256) {
        std::erase_if(m_artworkVersions, [](const auto &kv) { return kv.second.expired(); });
    }
    std::unordered_map<std::string, DesiredArtworkEntry> oldDesired = std::move(client.desired);
    std::unordered_map<std::string, DesiredArtworkEntry> newDesired;
    newDesired.reserve(static_cast<int>(itemCount));

    Json syncResults = Json::array();
    std::vector<std::pair<std::string, int>> localTouches;
    std::vector<std::pair<std::string, int>> extTouches;
    std::vector<Flight> droppedJobs;
    const auto demandUs = m_telemetry.enabled() ? m_telemetry.monotonicUs() : 0;
    client.rank.clear();
    client.readyQueue.clear();
    auto getCoreReader = [&]() -> muzaiten::domain::CoreStore * {
        return ensureArtworkSyncCoreReader();
    };

    struct ParsedSyncEntry {
        ArtworkSyncItem item;
        bool isCoreKey = false;
        bool invalidCurrent = false;
        bool staleCatalogueHandle = false;
        bool subjectConnectionKnown = false;
    };
    std::vector<ParsedSyncEntry> mergedEntries;
    mergedEntries.reserve(static_cast<int>(itemCount));
    std::unordered_map<std::string, std::ptrdiff_t> mergedIndexByKey;
    mergedIndexByKey.reserve(static_cast<int>(itemCount));

    for (std::ptrdiff_t i = 0; i < itemCount; ++i) {
        const Json &obj = itemsArr.at(static_cast<std::size_t>(i));
        if (!obj.is_object()) continue;
        const std::string key = nj::getString(obj, "key");
        if (key.empty()) continue;

        ParsedSyncEntry parsed;
        ArtworkSyncItem &item = parsed.item;
        item.key = key;
        item.generation = nj::getInt64(obj, "generation", -1);
        item.source = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "source")));
        item.resident = nj::getBool(obj, "resident", false);
        item.forceCheck = nj::getBool(obj, "force_check", false);
        item.contentId = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "content_id")));
        item.filePath = nj::getString(obj, "file_path");
        if (item.filePath.empty()) item.filePath = nj::getString(obj, "path");
        item.directory = nj::getString(obj, "directory");
        item.mediaUri = muzaiten::native::trimUnicode(nj::getString(obj, "media_uri"));
        if (item.mediaUri.empty()) {
            if (key.starts_with("muzaiten-ext:")) item.mediaUri = key;
            else if (item.filePath.starts_with("muzaiten-ext:")) item.mediaUri = item.filePath;
        }
        item.extensionId = nj::getString(obj, "extension_id");
        item.connectionId = nj::getString(obj, "connection_id");
        item.artworkRef = nj::getString(obj, "artwork_ref");
        item.isAccountAvatar = nj::getBool(obj, "account_avatar", false);
        item.subjectProvisional = nj::getBool(obj, "provisional", false)
            || nj::getBool(obj, "ext_artwork_provisional", false);
        item.sha256 = nj::getString(obj, "artwork_sha256");
        if (item.sha256.empty()) item.sha256 = nj::getString(obj, "sha256");
        item.recordingId = muzaiten::native::trimUnicode(nj::getString(obj, "recording_id"));
        item.releaseId = muzaiten::native::trimUnicode(nj::getString(obj, "release_id"));
        item.listingId = muzaiten::native::trimUnicode(nj::getString(obj, "listing_id"));
        item.preferRelease = nj::getBool(obj, "prefer_release", true);

        parsed.isCoreKey = key.starts_with("core:");
        if (parsed.isCoreKey) {
            const std::string coreId = muzaiten::native::trimUnicode(key.substr(5));
            if (item.recordingId.empty() && coreId.starts_with("recording_")) {
                item.recordingId = coreId;
            }
            if (item.releaseId.empty() && coreId.starts_with("release_")) {
                item.releaseId = coreId;
            }
        }

        const std::string routeId = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            nj::getString(obj, "route_id"));
        const std::string artworkHandle = muzaiten::runtime_ipc_detail::parseCanonicalUuid(
            nj::getString(obj, "artwork_handle"));

        if (item.source == "current") {
            item.isCurrentTrack = true;
            const Track cur = m_core.m_player ? m_core.m_player->currentTrack() : Track{};
            if (cur.path.empty()) {
                parsed.invalidCurrent = true;
            } else {
                item.currentTrackIdentity = artworkKeyForTrack(cur);
                if (cur.localCatalogue) {
                    if (item.recordingId.empty()) {
                        item.recordingId = !cur.localCatalogue->canonicalRecording.empty()
                            ? cur.localCatalogue->canonicalRecording
                            : cur.localCatalogue->recording;
                    }
                    if (item.releaseId.empty()) item.releaseId = cur.localCatalogue->release;
                }
                if (item.listingId.empty()) item.listingId = cur.extensionListingId;
                if (cur.hasServiceSource()) {
                    item.source = "extension";
                    if (item.mediaUri.empty()) item.mediaUri = cur.path;
                    if (const auto media = MediaRef::fromUri(cur.path)) {
                        item.extensionId = media->extensionId;
                        item.subjectUri = media->toUri();
                        item.mediaItem = media->item;
                    } else if (cur.extensionListing) {
                        item.extensionId = cur.extensionListing->ownerExtension;
                    }
                    item.connectionId = cur.extensionConnectionId;
                    item.artworkRef = cur.extensionArtworkRef;
                    item.sha256 = cur.extensionArtworkSha256;
                    item.subjectProvisional = cur.extensionArtworkProvisional;
                    item.subjectConnectionId = (cur.isPublicExtensionListing() || cur.extensionArtworkPublicFallback)
                        ? std::string{}
                        : cur.extensionConnectionId;
                    parsed.subjectConnectionKnown = true;
                } else {
                    item.source = "local";
                    item.filePath = cur.path;
                    item.directory = !cur.parentDir.empty() ? cur.parentDir : absoluteParentDir(item.filePath);
                }
            }
        } else if (item.source.empty()) {
            if (parsed.isCoreKey) {
                item.source = "core";
            } else {
                item.source = (!item.extensionId.empty() || !item.artworkRef.empty()
                               || !artworkHandle.empty() || isExtensionMedia(item.mediaUri))
                    ? "extension"
                    : "local";
            }
        }

        item.priority = parseArtworkPriority(obj, item.isCurrentTrack);
        const int requestedPx = nj::hasField(obj, "tier")
            ? parseClampedInt(obj, "tier", 256, 16, ArtworkSizing::kMaxCoverSize)
            : parseClampedInt(obj, "size", 256, 16, ArtworkSizing::kMaxCoverSize);
        item.allowNowPlaying1024 = item.isCurrentTrack
            || item.priority == muzaiten::artwork::Priority::Critical
            || nj::getBool(obj, "now_playing", false);
        item.tier = ArtworkSizing::canonicalTier(requestedPx, item.allowNowPlaying1024);

        if (item.source == "local") {
            if (!item.directory.empty() && item.filePath == item.directory) {
                item.filePath.clear();
            } else if (item.directory.empty() && !item.filePath.empty()) {
                if (pathIsDir(item.filePath)) {
                    item.directory = item.filePath;
                    item.filePath.clear();
                } else {
                    item.directory = absoluteParentDir(item.filePath);
                }
            }
        }

        // Resolve catalogue handle metadata when provided for extension items.
        if (item.source == "extension" && !artworkHandle.empty()) {
            const auto route = m_catalogueRoutes.find(routeId);
            const bool hasExplicitDetail = nj::hasField(obj, "detail");
            const bool explicitDetail = nj::getBool(obj, "detail", false);
            const std::uint64_t explicitSerial = nj::hasField(obj, "serial")
                ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(obj, "serial", 0)))
                : 0;
            if (route == m_catalogueRoutes.cend() || !route->second.lastSession || route->second.clientId != clientId) {
                parsed.staleCatalogueHandle = true;
            } else {
                const auto *found = (hasExplicitDetail && !explicitDetail) ? nullptr : route->second.artwork(artworkHandle, true);
                const bool matchedDetail = (found != nullptr);
                if (!found && (!hasExplicitDetail || !explicitDetail)) found = route->second.artwork(artworkHandle, false);
                const std::uint64_t matchedSerial = matchedDetail ? route->second.lastDetailSerial : route->second.lastPageSerial;
                if (!found || !matchedSerial || (explicitSerial && explicitSerial != matchedSerial)) {
                    parsed.staleCatalogueHandle = true;
                } else {
                    item.routeId = routeId;
                    item.artworkHandle = artworkHandle;
                    item.catalogueSerial = matchedSerial;
                    item.catalogueDetail = matchedDetail;
                    item.extensionId = route->second.extensionId;
                    item.connectionId = route->second.lastSession->connection.id;
                    item.artworkRef = found->ref;
                    item.sha256 = found->sha256 ? muzaiten::native::toHex(*found->sha256) : std::string{};
                    const auto meta = route->second.artworkMeta(artworkHandle, matchedDetail);
                    item.subjectUri = meta.subjectUri;
                    item.mediaItem = meta.mediaItem;
                    item.subjectConnectionId = meta.subjectConnectionId;
                    item.subjectProvisional = meta.subjectProvisional;
                    parsed.subjectConnectionKnown = true;
                }
            }
        }

        if (item.subjectUri.empty() && !item.mediaUri.empty()) {
            if (const auto media = MediaRef::fromUri(item.mediaUri)) {
                if (item.extensionId.empty()) item.extensionId = media->extensionId;
                item.subjectUri = media->toUri();
                item.mediaItem = media->item;
            }
        }
        if (!parsed.subjectConnectionKnown) {
            item.subjectConnectionId = item.connectionId;
        }

        if (const auto existingIt = mergedIndexByKey.find(key); existingIt != mergedIndexByKey.cend()) {
            auto &existing = mergedEntries[existingIt->second];
            if (item.generation != existing.item.generation
                || (item.source == "extension" && existing.item.source == item.source
                    && (item.extensionId != existing.item.extensionId || item.connectionId != existing.item.connectionId
                        || item.isAccountAvatar != existing.item.isAccountAvatar
                        || item.subjectUri != existing.item.subjectUri
                        || item.subjectConnectionId != existing.item.subjectConnectionId
                        || item.artworkRef != existing.item.artworkRef || item.sha256 != existing.item.sha256))) {
                if (item.generation >= existing.item.generation) existing = std::move(parsed);
                continue;
            }
            existing.item.tier = std::max(existing.item.tier, item.tier);
            existing.item.allowNowPlaying1024 = existing.item.allowNowPlaying1024 || item.allowNowPlaying1024;
            if (static_cast<std::uint8_t>(item.priority) < static_cast<std::uint8_t>(existing.item.priority)) {
                existing.item.priority = item.priority;
            }
            existing.item.isCurrentTrack = existing.item.isCurrentTrack || item.isCurrentTrack;
            if (existing.item.currentTrackIdentity.empty() && !item.currentTrackIdentity.empty()) {
                existing.item.currentTrackIdentity = item.currentTrackIdentity;
            }
            existing.item.forceCheck = existing.item.forceCheck || item.forceCheck;
            existing.item.resident = existing.item.resident && item.resident;
            if (existing.item.recordingId.empty() && !item.recordingId.empty()) {
                existing.item.recordingId = item.recordingId;
            }
            if (existing.item.releaseId.empty() && !item.releaseId.empty()) {
                existing.item.releaseId = item.releaseId;
            }
            if (existing.item.listingId.empty() && !item.listingId.empty()) {
                existing.item.listingId = item.listingId;
            }
            if (existing.item.filePath.empty() && !item.filePath.empty()) {
                existing.item.filePath = item.filePath;
            }
            if (existing.item.directory.empty() && !item.directory.empty()) {
                existing.item.directory = item.directory;
            }
            if (existing.item.mediaUri.empty() && !item.mediaUri.empty()) {
                existing.item.mediaUri = item.mediaUri;
            }
            if (existing.item.contentId.empty() && !item.contentId.empty()) {
                existing.item.contentId = item.contentId;
            }
            if (existing.item.extensionId.empty() && !item.extensionId.empty()) {
                existing.item.extensionId = item.extensionId;
            }
            if (existing.item.connectionId.empty() && !item.connectionId.empty()) {
                existing.item.connectionId = item.connectionId;
            }
            if (existing.item.artworkRef.empty() && !item.artworkRef.empty()) {
                existing.item.artworkRef = item.artworkRef;
                existing.item.subjectProvisional = item.subjectProvisional;
            } else if (existing.item.subjectProvisional && !item.subjectProvisional && !item.artworkRef.empty()) {
                existing.item.artworkRef = item.artworkRef;
                existing.item.subjectProvisional = false;
            }
            if (existing.item.sha256.empty() && !item.sha256.empty()) {
                existing.item.sha256 = item.sha256;
            }
            if (existing.item.subjectUri.empty() && !item.subjectUri.empty()) {
                existing.item.subjectUri = item.subjectUri;
            }
            if (existing.item.mediaItem.empty() && !item.mediaItem.empty()) {
                existing.item.mediaItem = item.mediaItem;
            }
            if (!existing.subjectConnectionKnown && parsed.subjectConnectionKnown) {
                existing.item.subjectConnectionId = item.subjectConnectionId;
                existing.subjectConnectionKnown = true;
            } else if (existing.item.subjectConnectionId.empty() && !existing.subjectConnectionKnown
                       && !item.subjectConnectionId.empty()) {
                existing.item.subjectConnectionId = item.subjectConnectionId;
            }
            if (existing.item.artworkHandle.empty() && !item.artworkHandle.empty()) {
                existing.item.routeId = item.routeId;
                existing.item.artworkHandle = item.artworkHandle;
                existing.item.catalogueSerial = item.catalogueSerial;
                existing.item.catalogueDetail = item.catalogueDetail;
                existing.staleCatalogueHandle = parsed.staleCatalogueHandle;
            }
            if ((existing.item.source == "core" || existing.invalidCurrent)
                && !parsed.invalidCurrent
                && (item.source == "local" || item.source == "extension")) {
                existing.item.source = item.source;
                existing.invalidCurrent = false;
                existing.staleCatalogueHandle = parsed.staleCatalogueHandle;
            }
            continue;
        }

        mergedIndexByKey.insert_or_assign(key, static_cast<std::ptrdiff_t>(mergedEntries.size()));
        mergedEntries.push_back(std::move(parsed));
    }

    for (ParsedSyncEntry &parsed : mergedEntries) {
        ArtworkSyncItem item = std::move(parsed.item);
        const std::string key = item.key;
        client.rank.push_back(key);
        const bool isCoreKey = parsed.isCoreKey;
        const bool invalidCurrent = parsed.invalidCurrent;
        const bool staleCatalogueHandle = parsed.staleCatalogueHandle;

        // Preserve firstSeenMs from previous desired entry so smooth scrolling never resets dwell.
        const auto prevIt = oldDesired.find(key);
        const bool hadPrev = (prevIt != oldDesired.end());
        const std::int64_t firstSeenMs = hadPrev ? prevIt->second.firstSeenMs : nowMs;

        // Fill missing extension artworkRef from AppCore's extension metadata cache (respecting public->any pin rule)
        // before computing dedup keys or falling back to Core.
        if (item.artworkRef.empty() && !item.mediaUri.empty()
            && (item.source == "extension"
                || (item.source == "local"
                    && item.mediaUri.starts_with("muzaiten-ext:")))) {
            if (const auto hint = m_core.lookupCachedExtensionArtwork(
                    item.mediaUri, item.connectionId, &item.metaCacheBlockedByPin)) {
                item.source = "extension";
                if (item.extensionId.empty()) item.extensionId = hint->extensionId;
                item.artworkRef = hint->artworkRef;
                item.subjectProvisional = hint->provisional;
                item.subjectConnectionId = hint->isPublic
                    ? std::string{}
                    : (!hint->connectionId.empty() ? hint->connectionId : item.connectionId);
                parsed.subjectConnectionKnown = true;
                if (item.sha256.empty() && !hint->artworkSha256.empty()) item.sha256 = hint->artworkSha256;
                if (item.listingId.empty() && !hint->listingId.empty()) item.listingId = hint->listingId;
                if (item.recordingId.empty() && !hint->recordingId.empty()) item.recordingId = hint->recordingId;
                if (item.releaseId.empty() && !hint->releaseId.empty()) item.releaseId = hint->releaseId;
                item.metaCacheFilled = true;
            }
        }
        if (item.source == "local" && item.directory.empty() && item.filePath.empty()
            && !item.subjectUri.empty() && !item.extensionId.empty()) {
            item.source = "extension";
        }

        if (item.source == "extension" && !staleCatalogueHandle && !item.resident) {
            item.transport = artworkTransport(item.extensionId);
            const bool refresh = item.forceCheck && (!hadPrev || !prevIt->second.item.forceCheck
                || item.generation < 0 || item.generation != prevIt->second.item.generation);
            // Umber may change both the request key and generation on a
            // timed retry. Supersession belongs to the scoped subject.
            const auto live = item.subjectUri.empty() ? Version{} :
                mapValue(m_artworkVersions, std::vector<std::string>{item.extensionId, item.subjectConnectionId, item.subjectUri, std::string{}}).lock();
            if (live && live->withdrawn && live->withdrawn->ref == item.artworkRef
                && live->withdrawn->sha == item.sha256 && live->withdrawn->provisional == item.subjectProvisional) {
                // A withdrawn descriptor cannot revoke the newer image. Use
                // the current scoped subject, or pause while it is in flight.
                const auto hit = store->probeExtensionSubject(item.extensionId,
                    item.subjectConnectionId, item.subjectUri,
                    item.tier, item.allowNowPlaying1024);
                Json result = live->publishedTier && hit.hit && !hit.provisional
                    ? buildArtworkSyncResultObject(key, "ready",
                        hit.path,
                        hit.contentId, hit.tier, hit.opaque, hit.avgRgb)
                    : buildArtworkSyncResultObject(key, "transient_missing",
                        {}, {}, 0, true, std::nullopt);
                if (item.generation >= 0) result["generation"] = item.generation;
                syncResults.push_back(std::move(result));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.completed = true;
                newDesired.insert_or_assign(key, std::move(entry));
                continue;
            }
            item.version = artworkVersion(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                          item.artworkRef, item.sha256, item.subjectProvisional, refresh);
        }

        const auto emitSyncTelemetry = [&](const std::string &verdict, const std::string &reasonCode,
                                           int deliveredTier = 0, bool viaCore = false) {
            if (!m_telemetry.enabled()) return;
            muzaiten::runtime::ArtworkTelemetryEvent ev;
            ev.event = "sync_item";
            ev.subjectKey = key;
            ev.verdict = verdict;
            ev.reasonCode = reasonCode;
            ev.source = item.source;
            ev.extensionId = item.extensionId;
            ev.accountHash = m_telemetry.hashAccountId(item.connectionId);
            ev.tier = item.tier;
            ev.deliveredTier = deliveredTier;
            ev.forceCheck = item.forceCheck;
            ev.metaCacheHit = item.metaCacheFilled;
            ev.metaCacheBlockedByPin = item.metaCacheBlockedByPin;
            ev.coreFallback = viaCore;
            ev.clientId = static_cast<std::int64_t>(clientId);
            m_telemetry.emitEvent(std::move(ev));
        };

        if (item.source == "local") {
            // Keep recent misses eligible for a file-created notification even
            // after the client has withdrawn them from active demand.
            if (client.localDirectories.size() >= 2 * kArtworkSyncMaxItems
                && !client.localDirectories.contains(key))
                client.localDirectories.clear();
            client.localDirectories.insert_or_assign(key, item.directory);
            item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
            item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                item.directory,
                item.filePath,
                item.tier);
        } else if (item.source == "extension") {
            const std::string effectiveDedupRef = !item.artworkRef.empty()
                ? item.artworkRef
                : (!item.mediaItem.empty() ? ("item:" + item.mediaItem) : std::string{});
            item.negativeCacheKey = extensionArtworkNegativeKey(
                item.extensionId, item.connectionId, effectiveDedupRef, item.sha256, item.tier);
            item.storeDedupKey = muzaiten::artwork::ArtworkStore::extensionLookupJobKey(
                item.extensionId,
                item.connectionId,
                effectiveDedupRef,
                item.sha256,
                item.tier);
        }

        // Resident items need no display delivery. Evidence can still be incomplete.
        if (item.resident) {
            if (isValidSha256HexString(item.contentId)) {
                if (item.source == "extension") {
                    reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, item.contentId);
                    extTouches.emplace_back(item.contentId, item.tier);
                } else {
                    if (item.source == "local" && !item.isCoreFallbackLocal)
                        reconcileLocalArtwork(item.directory, item.filePath, item.contentId, item.tier);
                    localTouches.emplace_back(item.contentId, item.tier);
                }
            } else if (item.source == "local" && (!item.directory.empty() || !item.filePath.empty())) {
                const auto probe = store->probeLocal(
                    item.directory,
                    item.filePath,
                    item.tier, item.allowNowPlaying1024);
                if (probe.hit) {
                    if (!item.isCoreFallbackLocal) reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
                    localTouches.emplace_back(probe.contentId, probe.tier);
                }
            } else if (item.source == "extension" && !item.extensionId.empty()) {
                const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                                  item.artworkRef, item.sha256, item.subjectProvisional);
                const auto probe = store->selectExtension(request, item.tier, item.allowNowPlaying1024).probe;
                if (probe.hit) {
                    reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                    extTouches.emplace_back(probe.contentId, probe.tier);
                }
            }
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.admitted = false;
            entry.completed = true;
            newDesired.insert_or_assign(key, std::move(entry));
            continue;
        }

        if (invalidCurrent) {
            syncResults.push_back(buildArtworkSyncResultObject(
                key, "definitive_missing", {}, {}, 0, true, std::nullopt));
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.completed = true;
            newDesired.insert_or_assign(key, std::move(entry));
            continue;
        }

        auto emitWarmReady = [&](const muzaiten::artwork::ProbeResult &probe, bool isExtTouch,
                                 const std::string &pal, const std::string &ph,
                                 const std::string &reasonCode, bool viaCore = false) {
            if (!viaCore && isExtTouch) {
                reconcileExtensionArtwork(item.subjectUri, item.subjectConnectionId, probe.contentId);
                if (!probe.provisional) recoverArtworkOriginal(item, probe);
            } else if (!viaCore && !item.isCoreFallbackLocal)
                reconcileLocalArtwork(item.directory, item.filePath, probe.contentId, item.tier);
            emitSyncTelemetry("ready", reasonCode, probe.tier, viaCore);
            const std::string path = probe.path;
            const std::string contentId = probe.contentId;
            if (isExtTouch) {
                extTouches.emplace_back(probe.contentId, probe.tier);
            } else {
                localTouches.emplace_back(probe.contentId, probe.tier);
            }
            if (item.isCurrentTrack && m_core.m_player
                && item.currentTrackIdentity == artworkKeyForTrack(m_core.m_player->currentTrack())) {
                m_currentArtworkTrackIdentity = item.currentTrackIdentity;
                m_currentArtworkKey = contentId + '-' + std::to_string(probe.tier);
                m_currentArtworkPath = path;
            }
            syncResults.push_back(buildArtworkSyncResultObject(
                key, "ready", path, contentId, probe.tier, probe.opaque, probe.avgRgb, pal, ph));
            DesiredArtworkEntry entry;
            entry.item = std::move(item);
            entry.firstSeenMs = firstSeenMs;
            entry.completed = true;
            newDesired.insert_or_assign(key, std::move(entry));
        };

        auto tryCoreFallback = [&](CoreArtworkLookup &lookupOut, bool allowLowerTierFallback) -> bool {
            if (item.recordingId.empty() && item.releaseId.empty()) {
                return false;
            }
            auto *core = getCoreReader();
            if (core == nullptr) return false;
            lookupOut = resolveArtworkViaCore(
                core, item.recordingId, item.releaseId, item.preferRelease, item.tier,
                item.allowNowPlaying1024, /*hintsOnly=*/false, allowLowerTierFallback);
            item.corePaletteHex = lookupOut.paletteHex;
            item.corePlaceholderHex = lookupOut.placeholderHex;
            if (!lookupOut.contentId.empty()) item.coreContentId = lookupOut.contentId;
            if (lookupOut.warmHit.hit) {
                const std::string coreReason = (lookupOut.warmHit.tier >= item.tier)
                    ? "ready_core_exact"
                    : "ready_core_lower_tier";
                emitWarmReady(lookupOut.warmHit, lookupOut.warmHitIsExtension,
                              lookupOut.paletteHex, lookupOut.placeholderHex,
                              coreReason, /*viaCore=*/true);
                return true;
            }
            return false;
        };

        // Non-resident items:
        // 1. Direct alias warm hit in ArtworkStore (local file's own art ALWAYS wins over Core).
        // 2. Core cross-service resolution (direct depicted-by -> localFilePaths -> 1-hop similar-cover).
        // 3. Dwell-gated cold work (returning immediate "pending" with palette/placeholder if Core knew them).
        if (item.source == "core"
            || (item.source == "local" && item.directory.empty() && item.filePath.empty())) {
            CoreArtworkLookup coreLookup;
            if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                continue;
            }
            if (!coreLookup.fallbackLocalPath.empty()) {
                item.source = "local";
                item.filePath = coreLookup.fallbackLocalPath;
                item.directory = absoluteParentDir(item.filePath);
                item.isCoreFallbackLocal = true;
                item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                    item.directory,
                    item.filePath,
                    item.tier);
                if (!item.corePaletteHex.empty() || !item.corePlaceholderHex.empty() || !item.coreContentId.empty()) {
                    syncResults.push_back(buildArtworkSyncResultObject(
                        key, "pending", {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                }
            } else {
                const bool isExtensionKey = key.starts_with("muzaiten-ext:");
                const std::string missStatus = isExtensionKey
                    ? "transient_missing"
                    : (isCoreKey || item.source == "core"
                        ? "missing"
                        : "definitive_missing");
                const bool hasPh = !item.corePlaceholderHex.empty() || !item.corePaletteHex.empty();
                emitSyncTelemetry(
                    hasPh ? "thumbhash_only" : "fallback",
                    item.metaCacheBlockedByPin
                        ? "miss_meta_cache_pin_mismatch"
                        : (isExtensionKey
                            ? "miss_empty_ext_ref_and_no_cache"
                            : "miss_local_file_missing"),
                    0, /*viaCore=*/true);
                syncResults.push_back(buildArtworkSyncResultObject(
                    key, missStatus, {}, item.coreContentId, 0, true, std::nullopt,
                    item.corePaletteHex, item.corePlaceholderHex));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert_or_assign(key, std::move(entry));
                continue;
            }
        } else if (item.source == "local") {
            if (item.forceCheck) {
                m_localArtworkMisses.erase(item.negativeCacheKey);
            } else {
                // 1. Direct alias hit in ArtworkStore (local file's own art ALWAYS wins over Core).
                const auto probe = store->probeLocal(
                    item.directory,
                    item.filePath,
                    item.tier, item.allowNowPlaying1024);
                if (probe.hit) {
                    m_localArtworkMisses.erase(item.negativeCacheKey);
                    emitWarmReady(probe, /*isExtTouch=*/false, {}, {}, "ready_local_probe");
                    continue;
                }
                if (localArtworkMissCurrent(item.negativeCacheKey, item.directory, item.filePath)) {
                    // Local file was already confirmed missing: Core fallback may now supply art.
                    CoreArtworkLookup coreLookup;
                    if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                        continue;
                    }
                    bool switchedToFallbackLocal = false;
                    if (!coreLookup.fallbackLocalPath.empty()
                        && coreLookup.fallbackLocalPath != item.filePath) {
                        const std::string fbDir = absoluteParentDir(coreLookup.fallbackLocalPath);
                        const std::string fbNegKey = localArtworkNegativeKey(
                            fbDir, coreLookup.fallbackLocalPath, item.tier);
                        if (!localArtworkMissCurrent(fbNegKey, fbDir, coreLookup.fallbackLocalPath)) {
                            item.filePath = coreLookup.fallbackLocalPath;
                            item.directory = fbDir;
                            item.isCoreFallbackLocal = true;
                            item.negativeCacheKey = fbNegKey;
                            item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                                item.directory,
                                item.filePath,
                                item.tier);
                            if (!item.corePaletteHex.empty() || !item.corePlaceholderHex.empty() || !item.coreContentId.empty()) {
                                syncResults.push_back(buildArtworkSyncResultObject(
                                    key, "pending", {}, item.coreContentId, 0, true, std::nullopt,
                                    item.corePaletteHex, item.corePlaceholderHex));
                            }
                            switchedToFallbackLocal = true;
                        }
                    }
                    if (!switchedToFallbackLocal) {
                        const bool hasPh = !item.corePlaceholderHex.empty() || !item.corePaletteHex.empty();
                        emitSyncTelemetry(
                            hasPh ? "thumbhash_only" : "fallback",
                            "miss_negative_cached");
                        // The song that plays now has no cover, whoever asked first.
                        (void)buildArtworkMissReply(
                            "definitive_missing", item.isCurrentTrack, item.currentTrackIdentity);
                        syncResults.push_back(buildArtworkSyncResultObject(
                            key, "definitive_missing", {}, item.coreContentId, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                        DesiredArtworkEntry entry;
                        entry.item = std::move(item);
                        entry.firstSeenMs = firstSeenMs;
                        entry.completed = true;
                        newDesired.insert_or_assign(key, std::move(entry));
                        continue;
                    }
                } else {
                    // Cold local file: NEVER let warm Core art pre-empt decoding the file's own art.
                    // Fetch Core palette/placeholder hints only for instant pending previews.
                    if (!item.recordingId.empty() || !item.releaseId.empty()) {
                        if (auto *core = getCoreReader()) {
                            const CoreArtworkLookup hints = resolveArtworkViaCore(
                                core, item.recordingId, item.releaseId, item.preferRelease,
                                item.tier, item.allowNowPlaying1024, /*hintsOnly=*/true);
                            item.corePaletteHex = hints.paletteHex;
                            item.corePlaceholderHex = hints.placeholderHex;
                        }
                    }
                    if (!item.corePaletteHex.empty() || !item.corePlaceholderHex.empty()) {
                        syncResults.push_back(buildArtworkSyncResultObject(
                            key, "pending", {}, {}, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                    }
                }
            }
        } else if (item.source == "extension") {
            const bool hasLiveCatalogueHandle = !item.isAccountAvatar && !staleCatalogueHandle
                && m_core.m_extensions != nullptr
                && !item.routeId.empty() && !item.artworkHandle.empty()
                && item.catalogueSerial > 0
                && m_catalogueRoutes.contains(item.routeId)
                && m_core.m_extensions->hasCatalogueRoute(item.routeId);
            // An account-scoped metadata entry blocks reading the private cached
            // artworkRef, not a public mediaItem fetch when connectionId is empty.
            const bool allowMediaItemFetch = !item.isAccountAvatar && !item.mediaItem.empty()
                && (!item.metaCacheBlockedByPin || item.connectionId.empty());
            const bool canFetchByRefOrItem = item.isAccountAvatar
                ? (m_core.m_extensions != nullptr
                   && !item.extensionId.empty()
                   && !item.artworkRef.empty()
                   && m_core.m_extensions->canFetchAccountAvatar(item.extensionId, item.connectionId, item.artworkRef))
                : (!staleCatalogueHandle && m_core.m_extensions != nullptr
                   && !item.extensionId.empty()
                   && (!item.artworkRef.empty() || allowMediaItemFetch)
                   && m_core.m_extensions->canFetchTrackArtwork(item.extensionId, item.connectionId));
            const bool extFetchable = hasLiveCatalogueHandle || canFetchByRefOrItem;
            if (item.isAccountAvatar && !extFetchable) {
                emitSyncTelemetry("fallback", "miss_account_avatar_unauthorized");
                syncResults.push_back(buildArtworkSyncResultObject(
                    key, "transient_missing", {}, {}, 0, true, std::nullopt));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert_or_assign(key, std::move(entry));
                continue;
            }
            if (item.forceCheck) {
                m_extensionArtworkMisses.erase(item.negativeCacheKey);
                if (!extFetchable) {
                    // Cause 4 fix: forceCheck must NEVER disable Core fallback when extension fetch is unavailable.
                    CoreArtworkLookup coreLookup;
                    if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/true)) {
                        continue;
                    }
                    if (!coreLookup.fallbackLocalPath.empty()) {
                        item.source = "local";
                        item.filePath = coreLookup.fallbackLocalPath;
                        item.directory = absoluteParentDir(item.filePath);
                        item.isCoreFallbackLocal = true;
                        item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                        item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                            item.directory,
                            item.filePath,
                            item.tier);
                        if (!item.corePaletteHex.empty() || !item.corePlaceholderHex.empty() || !item.coreContentId.empty()) {
                            syncResults.push_back(buildArtworkSyncResultObject(
                                key, "pending", {}, item.coreContentId, 0, true, std::nullopt,
                                item.corePaletteHex, item.corePlaceholderHex));
                        }
                    }
                }
            } else {
                const auto request = coverRequest(item.extensionId, item.subjectConnectionId, item.subjectUri,
                                                  item.artworkRef, item.sha256, item.subjectProvisional);
                const auto choice = store->selectExtension(request, item.tier, item.allowNowPlaying1024);
                if (choice.probe.hit && (!choice.needsValidation || !extFetchable)) {
                    store->backfillExtension(request, choice);
                    m_extensionArtworkMisses.erase(item.negativeCacheKey);
                    const auto reason = choice.fromSubject ? "ready_ext_subject_alias"
                        : item.metaCacheFilled ? "ready_via_meta_cache_alias"
                                               : "ready_direct_ext_alias";
                    emitWarmReady(choice.probe, /*isExtTouch=*/true, {}, {}, reason);
                    continue;
                }
                CoreArtworkLookup coreLookup;
                if (tryCoreFallback(coreLookup, /*allowLowerTierFallback=*/!extFetchable)) {
                    continue;
                }
                if (!extFetchable && !coreLookup.fallbackLocalPath.empty()) {
                    item.source = "local";
                    item.filePath = coreLookup.fallbackLocalPath;
                    item.directory = absoluteParentDir(item.filePath);
                    item.isCoreFallbackLocal = true;
                    item.negativeCacheKey = localArtworkNegativeKey(item.directory, item.filePath, item.tier);
                    item.storeDedupKey = muzaiten::artwork::ArtworkStore::localJobKey(
                        item.directory,
                        item.filePath,
                        item.tier);
                    if (!item.corePaletteHex.empty() || !item.corePlaceholderHex.empty() || !item.coreContentId.empty()) {
                        syncResults.push_back(buildArtworkSyncResultObject(
                            key, "pending", {}, item.coreContentId, 0, true, std::nullopt,
                            item.corePaletteHex, item.corePlaceholderHex));
                    }
                } else if (!extFetchable) {
                    const bool hasPh = !item.corePlaceholderHex.empty() || !item.corePaletteHex.empty();
                    const std::string missReason = (m_core.m_extensions == nullptr)
                        ? "miss_helper_unavailable"
                        : (item.metaCacheBlockedByPin
                            ? "miss_meta_cache_pin_mismatch"
                            : "miss_empty_ext_ref_and_no_cache");
                    emitSyncTelemetry(
                        hasPh ? "thumbhash_only" : "fallback",
                        missReason);
                    syncResults.push_back(buildArtworkSyncResultObject(
                        key, "transient_missing", {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                    DesiredArtworkEntry entry;
                    entry.item = std::move(item);
                    entry.firstSeenMs = firstSeenMs;
                    entry.completed = true;
                    newDesired.insert_or_assign(key, std::move(entry));
                    continue;
                } else if (m_extensionArtworkMisses.contains(item.negativeCacheKey)) {
                    const bool hasPh = !item.corePlaceholderHex.empty() || !item.corePaletteHex.empty();
                    emitSyncTelemetry(
                        hasPh ? "thumbhash_only" : "fallback",
                        "miss_negative_cached");
                    syncResults.push_back(buildArtworkSyncResultObject(
                        key, "definitive_missing", {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                    DesiredArtworkEntry entry;
                    entry.item = std::move(item);
                    entry.firstSeenMs = firstSeenMs;
                    entry.completed = true;
                    newDesired.insert_or_assign(key, std::move(entry));
                    continue;
                } else if (!item.corePaletteHex.empty() || !item.corePlaceholderHex.empty() || !item.coreContentId.empty()) {
                    syncResults.push_back(buildArtworkSyncResultObject(
                        key, "pending", {}, item.coreContentId, 0, true, std::nullopt,
                        item.corePaletteHex, item.corePlaceholderHex));
                }
            }
            if (item.source == "extension" && !extFetchable) {
                const bool hasPh = !item.corePlaceholderHex.empty() || !item.corePaletteHex.empty();
                const std::string missReason = (m_core.m_extensions == nullptr)
                    ? "miss_helper_unavailable"
                    : (item.metaCacheBlockedByPin
                        ? "miss_meta_cache_pin_mismatch"
                        : "miss_empty_ext_ref_and_no_cache");
                emitSyncTelemetry(
                    hasPh ? "thumbhash_only" : "fallback",
                    missReason);
                syncResults.push_back(buildArtworkSyncResultObject(
                    key, "transient_missing", {}, item.coreContentId, 0, true, std::nullopt,
                    item.corePaletteHex, item.corePlaceholderHex));
                DesiredArtworkEntry entry;
                entry.item = std::move(item);
                entry.firstSeenMs = firstSeenMs;
                entry.completed = true;
                newDesired.insert_or_assign(key, std::move(entry));
                continue;
            }
        } else {
            continue;
        }
        emitSyncTelemetry("pending", "ready_in_flight_pending");

        DesiredArtworkEntry entry;
        const bool unchanged = hadPrev && !prevIt->second.completed && prevIt->second.sameDemand(item)
            && prevIt->second.item.generation == item.generation
            && prevIt->second.item.routeId == item.routeId && prevIt->second.item.artworkHandle == item.artworkHandle
            && (!item.forceCheck || item.generation >= 0);
        if (unchanged) {
            entry = prevIt->second;
        } else {
            entry.firstSeenMs = nowMs;
            entry.demandUs = demandUs;
        }
        entry.item = std::move(item);
        newDesired.insert_or_assign(key, std::move(entry));
    }

    client.desired = std::move(newDesired);
    for (const auto &[_, old] : std::as_const(oldDesired)) {
        if (!old.flight) continue;
        droppedJobs.push_back(old.flight);
        if (!client.desired.contains(old.item.key)) {
            Json result = buildArtworkSyncResultObject(
                old.item.key, "superseded", {}, {}, 0, true, std::nullopt);
            if (old.item.generation >= 0) result["generation"] = old.item.generation;
            enqueueArtworkReadyItem(clientId, std::move(result));
        }
    }
    for (std::size_t i = 0; i < syncResults.size(); ++i) {
        Json &result = syncResults[i];
        const auto entry = client.desired.find(nj::getString(result, "key"));
        if (entry != client.desired.cend() && entry->second.item.generation >= 0) {
            result["generation"] = entry->second.item.generation;
        }
    }

    // Batched LRU touches in one transaction per source kind.
    std::size_t touched = 0;
    if (!localTouches.empty()) {
        touched += store->touchRenditions(localTouches, /*isExtensionDelivery=*/false);
    }
    if (!extTouches.empty()) {
        touched += store->touchRenditions(extTouches, /*isExtensionDelivery=*/true);
    }

    // Reconcile pending ArtworkStore / Catalogue / ExtensionHost queues against the union of desired keys.
    reconcileAllArtworkSyncQueues(droppedJobs);

    // Immediately admit P0 critical items (and any P1/P2 items whose dwell/idle thresholds are already satisfied).
    pumpArtworkSyncAdmissions();

    int pendingCount = 0;
    for (auto it = client.desired.cbegin(); it != client.desired.cend(); ++it) {
        if (!it->second.item.resident && !it->second.completed) ++pendingCount;
    }

    return Json{
        {"results", std::move(syncResults)},
        {"pending", pendingCount},
        {"touched", static_cast<std::int64_t>(touched)},
    };
}

muzaiten::domain::CoreStore *RuntimeIpcV2::ensureArtworkSyncCoreReader()
{
    if (m_shuttingDown || !m_core.m_selectedHistory) {
        resetArtworkSyncCoreReader();
        return nullptr;
    }
    scheduleIdleMemoryTrim();
    const auto corePath = m_core.m_selectedHistory->corePath();
    const std::string targetFile = corePath.filePath();
    const std::string targetGen = corePath.generationId().text();
    if (!m_artworkSyncCoreReader
        || m_artworkSyncCoreFilePath != targetFile
        || m_artworkSyncCoreGeneration != targetGen) {
        resetArtworkSyncCoreReader();
        if (auto opened = muzaiten::domain::CoreStore::openReusableReader(corePath)) {
            m_artworkSyncCoreReader.emplace(std::move(*opened));
            m_artworkSyncCoreFilePath = targetFile;
            m_artworkSyncCoreGeneration = targetGen;
        }
    }
    return m_artworkSyncCoreReader ? &*m_artworkSyncCoreReader : nullptr;
}

void RuntimeIpcV2::resetArtworkSyncCoreReader()
{
    m_artworkSyncCoreReader.reset();
    m_artworkSyncCoreFilePath.clear();
    m_artworkSyncCoreGeneration.clear();
}

RuntimeIpcV2::CoreArtworkLookup RuntimeIpcV2::resolveArtworkViaCore(
    muzaiten::domain::CoreStore *coreReader,
    const std::string &recordingId,
    const std::string &releaseId,
    bool preferRelease,
    int tier,
    bool allowNowPlaying1024,
    bool hintsOnly,
    bool allowLowerTierFallback)
{
    CoreArtworkLookup out;
    if ((recordingId.empty() && releaseId.empty()) || !m_core.m_selectedHistory) {
        return out;
    }

    muzaiten::domain::CoreStore *core = coreReader ? coreReader : ensureArtworkSyncCoreReader();
    if (core == nullptr) return out;

    const std::string recStd = recordingId.starts_with("recording_")
        ? recordingId
        : std::string{};
    std::string relStd = releaseId.starts_with("release_")
        ? releaseId
        : std::string{};
    if (recStd.empty() && relStd.empty()) return out;

    // When a caller (e.g. a playlist row or "core:<recording_id>") only knows
    // recording_id, also resolve its owning release_* from Core so release-first
    // depicted-by evidence, palettes, placeholders, and similar-cover links apply.
    if (relStd.empty() && !recStd.empty()) {
        if (const auto sources = core->recordingSources(recStd)) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        relStd = *binding.release;
                        break;
                    }
                }
                if (!relStd.empty()) break;
            }
        }
    }

    const auto res = core->resolveArtworkForSubject(recStd, relStd, preferRelease);
    if (!res) return out;
    out.resolved = true;

    const auto extractBestHints = [&](const std::vector<muzaiten::domain::CoreStore::ResolvedCoreArtwork> &list) {
        for (const auto &art : list) {
            if (out.paletteHex.empty() && !art.paletteBytes.empty()) {
                out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            }
            if (out.placeholderHex.empty() && !art.placeholderBytes.empty()) {
                out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            }
            if (!out.paletteHex.empty() && !out.placeholderHex.empty()) break;
        }
    };
    extractBestHints(res->direct);
    for (const auto &art : res->direct) {
        if (!art.sha256Hex.empty()) {
            out.contentId = art.sha256Hex;
            break;
        }
    }
    if (out.paletteHex.empty() || out.placeholderHex.empty()) {
        extractBestHints(res->similarNeighbors);
    }
    if (hintsOnly) return out;

    auto *store = ensureArtworkStore();

    // 1. Direct depicted-by (already ordered release-first or recording-first by CoreStore).
    for (const auto &art : res->direct) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = probe.contentId;
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    // 2. Local files linked to this recording via recordingSources().
    for (const std::string &localPath : res->localFilePaths) {
        if (localPath.empty()) continue;
        const auto probe = store->probeLocal("", localPath, tier, allowNowPlaying1024);
        if (probe.hit) {
            out.warmHit = probe;
            out.warmHitIsExtension = false;
            out.contentId = probe.contentId;
            return out;
        }
        if (out.fallbackLocalPath.empty()) {
            const std::string qPath = localPath;
            if (pathIsFile(qPath) && pathIsReadable(qPath)) {
                out.fallbackLocalPath = qPath;
            }
        }
    }

    // 3. 1-hop accepted similar-cover neighbors.
    for (const auto &art : res->similarNeighbors) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = probe.contentId;
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    return out;
}

RuntimeIpcV2::CoreArtworkLookup RuntimeIpcV2::resolveArtworkViaCoreReadOnly(
    muzaiten::domain::CoreStore *coreReader,
    const muzaiten::artwork::ArtworkStore *store,
    const std::string &recordingId,
    const std::string &releaseId,
    bool preferRelease,
    int tier,
    bool allowNowPlaying1024,
    bool allowLowerTierFallback) const
{
    CoreArtworkLookup out;
    if (coreReader == nullptr || (recordingId.empty() && releaseId.empty())) {
        return out;
    }

    const std::string recStd = recordingId.starts_with("recording_")
        ? recordingId
        : std::string{};
    std::string relStd = releaseId.starts_with("release_")
        ? releaseId
        : std::string{};
    if (recStd.empty() && relStd.empty()) return out;

    if (relStd.empty() && !recStd.empty()) {
        if (const auto sources = coreReader->recordingSources(recStd)) {
            for (const auto &src : *sources) {
                for (const auto &binding : src.bindings) {
                    if (binding.release && binding.release->starts_with("release_")) {
                        relStd = *binding.release;
                        break;
                    }
                }
                if (!relStd.empty()) break;
            }
        }
    }

    const auto res = coreReader->resolveArtworkForSubject(recStd, relStd, preferRelease);
    if (!res) return out;
    out.resolved = true;

    const auto extractBestHints = [&](const std::vector<muzaiten::domain::CoreStore::ResolvedCoreArtwork> &list) {
        for (const auto &art : list) {
            if (out.paletteHex.empty() && !art.paletteBytes.empty()) {
                out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            }
            if (out.placeholderHex.empty() && !art.placeholderBytes.empty()) {
                out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            }
            if (!out.paletteHex.empty() && !out.placeholderHex.empty()) break;
        }
    };
    extractBestHints(res->direct);
    for (const auto &art : res->direct) {
        if (!art.sha256Hex.empty()) {
            out.contentId = art.sha256Hex;
            break;
        }
    }
    if (out.paletteHex.empty() || out.placeholderHex.empty()) {
        extractBestHints(res->similarNeighbors);
    }
    if (store == nullptr) return out;

    for (const auto &art : res->direct) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = probe.contentId;
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    for (const std::string &localPath : res->localFilePaths) {
        if (localPath.empty()) continue;
        const auto probe = store->probeLocal("", localPath, tier, allowNowPlaying1024);
        if (probe.hit) {
            out.warmHit = probe;
            out.warmHitIsExtension = false;
            out.contentId = probe.contentId;
            return out;
        }
        if (out.fallbackLocalPath.empty()) {
            const std::string qPath = localPath;
            if (pathIsFile(qPath) && pathIsReadable(qPath)) {
                out.fallbackLocalPath = qPath;
            }
        }
    }

    for (const auto &art : res->similarNeighbors) {
        const auto probe = store->probeByContentId(
            art.sha256Hex, tier, allowNowPlaying1024, allowLowerTierFallback);
        if (probe.hit) {
            out.warmHit = probe;
            out.contentId = probe.contentId;
            if (!art.paletteBytes.empty()) out.paletteHex = bytesToLowerHexString(art.paletteBytes);
            if (!art.placeholderBytes.empty()) out.placeholderHex = bytesToLowerHexString(art.placeholderBytes);
            return out;
        }
    }

    return out;
}

Json RuntimeIpcV2::handleDebugTelemetryStatus()
{
    const auto st = m_telemetry.status();
    int reportingClients = 0;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->second.reporting) ++reportingClients;
    }
    return Json{
        {"enabled", st.enabled},
        {"session_id", st.sessionId},
        {"trace_path", st.tracePath},
        {"events_written", static_cast<std::int64_t>(st.eventsWritten)},
        {"events_dropped", static_cast<std::int64_t>(st.eventsDropped)},
        {"umber_clients_reporting", reportingClients},
    };
}

Json RuntimeIpcV2::handleDebugTelemetrySet(const Json &args)
{
    const Json *enabledVal = nj::findField(args, "enabled");
    if (!enabledVal || !enabledVal->is_boolean()) {
        return makeError("debug-telemetry-set requires boolean \"enabled\"",
                         "invalid-request");
    }
    const bool enable = enabledVal->get<bool>();
    const std::string pathOverride = muzaiten::native::trimUnicode(nj::getString(args, "path"));
    m_telemetry.setEnabled(enable, pathOverride);

    const auto st = m_telemetry.status();
    publishDomainEvent(
        "telemetry",
        {"debug_telemetry"},
        Json{
            {"enabled", st.enabled},
            {"session_id", st.sessionId},
            {"trace_path", st.tracePath},
        });
    return handleDebugTelemetryStatus();
}

Json RuntimeIpcV2::handleDebugTelemetryClientState(const Json &args)
{
    const std::uint64_t clientId = m_core.m_ipc ? m_core.m_ipc->currentIpcClientId() : 0;
    if (clientId == 0) {
        return makeError("debug-telemetry-client-state requires a connected IPC client",
                         "unavailable");
    }
    ClientTelemetryState state;
    state.clientId = clientId;
    state.reporting = nj::getBool(args, "reporting", true);
    state.view = muzaiten::native::trimUnicode(nj::getString(args, "view"));
    state.updatedMs = nowEpochMs();

    const Json rowsArr = nj::getArrayOrEmpty(args, "rows");
    constexpr std::ptrdiff_t kMaxClientRows = 256;
    const std::ptrdiff_t count = std::min(static_cast<std::ptrdiff_t>(rowsArr.size()), kMaxClientRows);
    state.rows.reserve(static_cast<int>(count));
    for (std::ptrdiff_t i = 0; i < count; ++i) {
        const Json &obj = rowsArr.at(static_cast<std::size_t>(i));
        if (!obj.is_object()) continue;
        ClientTelemetryRowState row;
        row.index = nj::getInt(obj, "index", -1);
        row.artKey = muzaiten::native::trimUnicode(nj::getString(obj, "art_key"));
        if (row.artKey.empty()) row.artKey = muzaiten::native::trimUnicode(nj::getString(obj, "key"));
        row.mediaUri = muzaiten::native::trimUnicode(nj::getString(obj, "media_uri"));
        if (row.mediaUri.empty()) row.mediaUri = muzaiten::native::trimUnicode(nj::getString(obj, "path"));
        row.clientStatus = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "client_status")));
        row.clientFallbackKind = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "client_fallback_kind")));
        row.retryFrozen = nj::getBool(obj, "retry_frozen",
            row.clientFallbackKind == "retry_frozen");
        row.skippedEmptyRef = nj::getBool(obj, "skipped_empty_ref",
            row.clientFallbackKind == "skipped_empty_ref");
        state.rows.push_back(std::move(row));
    }
    const int acceptedRows = static_cast<int>(state.rows.size());
    if (!state.reporting && state.rows.empty()) {
        m_clientTelemetryStates.erase(clientId);
    } else {
        m_clientTelemetryStates.insert_or_assign(clientId, std::move(state));
    }

    int reportingClients = 0;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->second.reporting) ++reportingClients;
    }
    return Json{
        {"session_id", m_telemetry.sessionId()},
        {"accepted_rows", acceptedRows},
        {"umber_clients_reporting", reportingClients},
    };
}

Json RuntimeIpcV2::handleDebugTelemetryExplainArtwork(const Json &args)
{
    const std::string view = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "view", "queue")));
    const bool onlyMissing = nj::getBool(args, "only_missing", false);
    const int offset = parseClampedInt(args, "offset", 0, 0, kMaxCollectionLimit);
    const int limit = parseClampedInt(args, "limit", 100, 1, 500);
    const int viewDefaultPx = (view == "queue")
        ? 64
        : (view == "current" ? 512 : 256);
    const int requestedDefaultPx = nj::hasField(args, "tier")
        ? parseClampedInt(args, "tier", viewDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
        : (nj::hasField(args, "requested_px")
               ? parseClampedInt(args, "requested_px", viewDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
               : viewDefaultPx);
    const int defaultTier = ArtworkSizing::canonicalTier(
        requestedDefaultPx, /*allowNowPlaying1024=*/view == "current");

    struct ExplainInput {
        int index = -1;
        bool isCurrent = false;
        std::string title;
        std::string mediaUri;
        std::string subjectUri;
        std::string artKey;
        std::string source;
        std::string filePath;
        std::string directory;
        std::string extensionId;
        std::string connectionId;
        std::string subjectConnectionId;
        std::string artworkRef;
        std::string sha256;
        bool artworkProvisional = false;
        std::string listingId;
        std::string recordingId;
        std::string releaseId;
        int tier = 256;
        bool allowNowPlaying1024 = false;
        bool hasClientState = false;
        std::string clientStatus;
        std::string clientFallbackKind;
        bool clientRetryFrozen = false;
        bool clientSkippedEmptyRef = false;
    };

    const auto inputFromTrack = [&](const Track &track, int idx, bool isCur) -> ExplainInput {
        ExplainInput in;
        in.index = idx;
        in.isCurrent = isCur;
        in.title = track.title.empty() ? track.filename : track.title;
        in.mediaUri = TrackJson::publicPath(track.path);
        in.artKey = artworkKeyForTrack(track);
        in.listingId = track.extensionListingId;
        if (track.localCatalogue) {
            in.recordingId = !track.localCatalogue->canonicalRecording.empty()
                ? track.localCatalogue->canonicalRecording
                : (!track.localCatalogue->recording.empty()
                       ? track.localCatalogue->recording
                       : track.localCatalogue->observedRecording);
            in.releaseId = track.localCatalogue->release;
        }
        in.allowNowPlaying1024 = isCur;
        in.tier = ArtworkSizing::canonicalTier(requestedDefaultPx, isCur);
        const bool isService = track.hasServiceSource() || isExtensionMedia(in.mediaUri);
        if (isService) {
            in.source = "extension";
            if (const auto media = MediaRef::fromUri(track.path)) {
                in.extensionId = media->extensionId;
                in.subjectUri = media->toUri();
            } else if (track.extensionListing) {
                in.extensionId = track.extensionListing->ownerExtension;
            }
            in.connectionId = track.extensionConnectionId;
            in.subjectConnectionId = (track.isPublicExtensionListing() || track.extensionArtworkPublicFallback)
                ? std::string{}
                : track.extensionConnectionId;
            in.artworkRef = track.extensionArtworkRef;
            in.sha256 = track.extensionArtworkSha256;
            in.artworkProvisional = track.extensionArtworkProvisional;
        } else {
            in.source = "local";
            in.filePath = in.mediaUri;
            in.directory = !track.parentDir.empty()
                ? TrackJson::publicPath(track.parentDir)
                : (!in.filePath.empty() ? absoluteParentDir(in.filePath) : std::string{});
        }
        return in;
    };

    std::vector<ExplainInput> inputs;
    if (const Json *rowsVal = nj::findField(args, "rows"); rowsVal && rowsVal->is_array()) {
        const std::ptrdiff_t count = std::min<std::ptrdiff_t>(static_cast<std::ptrdiff_t>(rowsVal->size()), limit);
        inputs.reserve(static_cast<int>(count));
        for (std::ptrdiff_t i = 0; i < count; ++i) {
            const Json &obj = rowsVal->at(static_cast<std::size_t>(i));
            if (!obj.is_object()) continue;
            ExplainInput in;
            in.index = nj::getInt(obj, "index", static_cast<int>(i));
            in.isCurrent = nj::getBool(obj, "is_current", false);
            in.title = nj::getString(obj, "title");
            in.mediaUri = muzaiten::native::trimUnicode(nj::getString(obj, "media_uri"));
            if (in.mediaUri.empty()) in.mediaUri = muzaiten::native::trimUnicode(nj::getString(obj, "path"));
            in.artKey = muzaiten::native::trimUnicode(nj::getString(obj, "art_key"));
            if (in.artKey.empty()) in.artKey = muzaiten::native::trimUnicode(nj::getString(obj, "key"));
            in.source = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "source")));
            in.extensionId = muzaiten::native::trimUnicode(nj::getString(obj, "extension_id"));
            in.connectionId = muzaiten::native::trimUnicode(nj::getString(obj, "connection_id"));
            if (in.connectionId.empty()) {
                in.connectionId = muzaiten::native::trimUnicode(nj::getString(obj, "extension_connection_id"));
            }
            in.subjectConnectionId = nj::getBool(obj, "is_public", false)
                ? std::string{}
                : muzaiten::native::trimUnicode(nj::getString(obj, "subject_connection_id", in.connectionId));
            in.artworkRef = muzaiten::native::trimUnicode(nj::getString(obj, "artwork_ref"));
            if (in.artworkRef.empty()) {
                in.artworkRef = muzaiten::native::trimUnicode(nj::getString(obj, "extension_artwork_ref"));
            }
            in.sha256 = muzaiten::native::trimUnicode(nj::getString(obj, "artwork_sha256"));
            if (in.sha256.empty()) in.sha256 = muzaiten::native::trimUnicode(nj::getString(obj, "sha256"));
            if (in.sha256.empty()) {
                in.sha256 = muzaiten::native::trimUnicode(nj::getString(obj, "extension_artwork_sha256"));
            }
            in.artworkProvisional = nj::getBool(obj, "ext_artwork_provisional",
                nj::getBool(obj, "provisional", false));
            in.listingId = muzaiten::native::trimUnicode(nj::getString(obj, "listing_id"));
            in.recordingId = muzaiten::native::trimUnicode(nj::getString(obj, "recording_id"));
            in.releaseId = muzaiten::native::trimUnicode(nj::getString(obj, "release_id"));
            in.filePath = nj::getString(obj, "file_path");
            in.directory = nj::getString(obj, "directory");
            in.allowNowPlaying1024 = in.isCurrent || nj::getBool(obj, "now_playing", false);
            const int rowRequestedPx = nj::hasField(obj, "tier")
                ? parseClampedInt(obj, "tier", requestedDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
                : (nj::hasField(obj, "requested_px")
                       ? parseClampedInt(obj, "requested_px", requestedDefaultPx, 16, ArtworkSizing::kMaxCoverSize)
                       : requestedDefaultPx);
            in.tier = ArtworkSizing::canonicalTier(rowRequestedPx, in.allowNowPlaying1024);

            if (in.artKey.starts_with("core:")) {
                const std::string coreId = muzaiten::native::trimUnicode(in.artKey.substr(5));
                if (in.recordingId.empty() && coreId.starts_with("recording_")) {
                    in.recordingId = coreId;
                }
                if (in.releaseId.empty() && coreId.starts_with("release_")) {
                    in.releaseId = coreId;
                }
            }
            if (in.mediaUri.empty() && in.artKey.starts_with("muzaiten-ext:")) {
                in.mediaUri = in.artKey;
            }
            if (!in.mediaUri.empty()) {
                if (const auto media = MediaRef::fromUri(in.mediaUri)) {
                    if (in.extensionId.empty()) in.extensionId = media->extensionId;
                    in.subjectUri = media->toUri();
                }
            }
            if (in.source.empty()) {
                if (in.artKey.starts_with("core:")) {
                    in.source = "core";
                } else if (!in.extensionId.empty() || !in.artworkRef.empty()
                           || isExtensionMedia(in.mediaUri)) {
                    in.source = "extension";
                } else {
                    in.source = "local";
                }
            }
            if (in.source == "local") {
                if (in.filePath.empty() && !isExtensionMedia(in.mediaUri)) in.filePath = in.mediaUri;
                if (in.directory.empty() && !in.filePath.empty()) {
                    in.directory = pathIsDir(in.filePath) ? in.filePath : absoluteParentDir(in.filePath);
                }
            }
            if (nj::hasField(obj, "client_status")
                || nj::hasField(obj, "client_fallback_kind")
                || nj::hasField(obj, "retry_frozen")
                || nj::hasField(obj, "skipped_empty_ref")) {
                in.hasClientState = true;
                in.clientStatus = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "client_status")));
                in.clientFallbackKind = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(obj, "client_fallback_kind")));
                in.clientRetryFrozen = nj::getBool(obj, "retry_frozen",
                    in.clientFallbackKind == "retry_frozen");
                in.clientSkippedEmptyRef = nj::getBool(obj, "skipped_empty_ref",
                    in.clientFallbackKind == "skipped_empty_ref");
            }
            inputs.push_back(std::move(in));
        }
    } else if (m_core.m_player != nullptr) {
        const Track cur = m_core.m_player->currentTrack();
        const int curIdx = m_core.m_player->queueIndex();
        if (view == "current") {
            if (!cur.path.empty()) {
                inputs.push_back(inputFromTrack(cur, curIdx, /*isCur=*/true));
            }
        } else {
            const auto &queue = m_core.m_player->queue();
            const int total = static_cast<int>(queue.size());
            const int start = std::clamp(offset, 0, total);
            const int end = std::min(total, start + limit);
            inputs.reserve((end - start) + 1);
            const bool curInWindow = !cur.path.empty() && curIdx >= start && curIdx < end;
            if (!cur.path.empty() && !curInWindow) {
                inputs.push_back(inputFromTrack(cur, curIdx, /*isCur=*/true));
            }
            for (int i = start; i < end; ++i) {
                inputs.push_back(inputFromTrack(queue.at(static_cast<std::size_t>(i)), i, i == curIdx));
            }
        }
    }

    // Attach latest reported client state snapshot (read-only lookup) when caller did not supply inline client state.
    const ClientTelemetryState *latestClient = nullptr;
    for (auto it = m_clientTelemetryStates.cbegin(); it != m_clientTelemetryStates.cend(); ++it) {
        if (it->second.rows.empty()) continue;
        if (latestClient == nullptr || it->second.updatedMs > latestClient->updatedMs) {
            latestClient = &it->second;
        }
    }
    if (latestClient != nullptr) {
        for (auto &in : inputs) {
            if (in.hasClientState) continue;
            for (const auto &crow : latestClient->rows) {
                const bool matchKey = !in.artKey.empty() && !crow.artKey.empty() && crow.artKey == in.artKey;
                const bool matchUri = !in.mediaUri.empty() && !crow.mediaUri.empty() && crow.mediaUri == in.mediaUri;
                const bool matchIdx = in.index >= 0 && crow.index == in.index
                    && (latestClient->view.empty() || latestClient->view == view);
                if (matchKey || matchUri || matchIdx) {
                    in.hasClientState = true;
                    in.clientStatus = crow.clientStatus;
                    in.clientFallbackKind = crow.clientFallbackKind;
                    in.clientRetryFrozen = crow.retryFrozen;
                    in.clientSkippedEmptyRef = crow.skippedEmptyRef;
                    break;
                }
            }
        }
    }

    // Strictly side-effect-free handles: NEVER create ArtworkStore or mutate m_artworkSyncCoreReader.
    const muzaiten::artwork::ArtworkStore *store = m_artworkStore.get();
    std::optional<muzaiten::domain::CoreStore> tempCore;
    muzaiten::domain::CoreStore *corePtr = m_artworkSyncCoreReader ? &*m_artworkSyncCoreReader : nullptr;
    if (corePtr == nullptr && m_core.m_selectedHistory) {
        if (auto opened = muzaiten::domain::CoreStore::openReusableReader(m_core.m_selectedHistory->corePath())) {
            tempCore.emplace(std::move(*opened));
            corePtr = &*tempCore;
        }
    }

    const auto isKeyOrDedupInFlight = [&](const std::string &artKey, const std::string &mediaUri,
                                          const std::string &dedupKey) -> bool {
        for (auto cit = m_artworkSyncClients.cbegin(); cit != m_artworkSyncClients.cend(); ++cit) {
            for (auto eit = cit->second.desired.cbegin(); eit != cit->second.desired.cend(); ++eit) {
                if (eit->second.item.resident || eit->second.completed) continue;
                if (!artKey.empty() && eit->first == artKey) return true;
                if (!mediaUri.empty() && eit->first == mediaUri) return true;
                if (!dedupKey.empty() && eit->second.item.storeDedupKey == dedupKey) return true;
            }
        }
        return false;
    };

    Json outRows = Json::array();
    std::unordered_map<std::string, int> reasonCounts;
    int readyCount = 0;
    int pendingCount = 0;
    int thumbhashOnlyCount = 0;
    int fallbackCount = 0;

    for (const auto &in : inputs) {
        const bool isService = (in.source == "extension") || isExtensionMedia(in.mediaUri);
        const bool hasDirectExtRef = !in.artworkRef.empty();

        bool metaCacheHit = false;
        bool metaCacheBlockedByPin = false;
        std::string effectiveExtId = in.extensionId;
        std::string effectiveRef = in.artworkRef;
        std::string effectiveSha = in.sha256;
        bool effectiveProvisional = in.artworkProvisional;
        std::string effectiveOwner = in.subjectConnectionId;
        std::string effectiveListingId = in.listingId;
        std::string effectiveRecordingId = in.recordingId;
        std::string effectiveReleaseId = in.releaseId;

        if (isService && !hasDirectExtRef && !in.mediaUri.empty()) {
            if (const auto hint = m_core.lookupCachedExtensionArtwork(
                    in.mediaUri, in.connectionId, &metaCacheBlockedByPin)) {
                metaCacheHit = true;
                if (effectiveExtId.empty()) effectiveExtId = hint->extensionId;
                effectiveRef = hint->artworkRef;
                effectiveProvisional = hint->provisional;
                effectiveOwner = hint->isPublic ? std::string{}
                    : (hint->connectionId.empty() ? in.connectionId : hint->connectionId);
                if (effectiveSha.empty()) effectiveSha = hint->artworkSha256;
                if (effectiveListingId.empty()) effectiveListingId = hint->listingId;
                if (effectiveRecordingId.empty()) effectiveRecordingId = hint->recordingId;
                if (effectiveReleaseId.empty()) effectiveReleaseId = hint->releaseId;
            }
        }

        std::string effectiveArtKey = in.artKey;
        if (effectiveArtKey.empty() && isService && (!effectiveRef.empty() || !effectiveSha.empty())) {
            effectiveArtKey = "ext:" + hashHexShort(
                effectiveExtId + '|' + in.connectionId + '|'
                + effectiveRef + '|' + effectiveSha);
        }

        bool extAliasHit = false;
        int extAliasTier = 0;
        bool extSubjectExactHit = false;
        bool extSubjectHit = false;
        int extSubjectTier = 0;
        int highestDiskTier = 0;
        bool localProbeHit = false;
        std::string dedupKey;
        bool negativeCached = false;

        if (isService) {
            const std::string extStd = effectiveExtId;
            const std::string connStd = in.connectionId;
            const auto request = coverRequest(effectiveExtId, effectiveOwner, in.subjectUri,
                                              effectiveRef, effectiveSha, effectiveProvisional);
            if (!effectiveExtId.empty() && !effectiveRef.empty()) {
                dedupKey = muzaiten::artwork::ArtworkStore::extensionLookupJobKey(
                    extStd, connStd, request.artworkRef, request.sha256Hex, in.tier);
                negativeCached = m_extensionArtworkMisses.contains(extensionArtworkNegativeKey(
                    effectiveExtId, in.connectionId, effectiveRef, effectiveSha, in.tier));
            }
            if (store && !extStd.empty()) {
                const auto choice = store->selectExtension(request, in.tier, in.allowNowPlaying1024);
                const auto best = store->selectExtension(request, ArtworkSizing::kNowPlayingTier, true, true);
                const auto &hit = choice.probe.hit ? choice : best;
                if (hit.probe.hit) {
                    highestDiskTier = std::max(hit.probe.tier, best.probe.tier);
                    if (hit.fromSubject) {
                        extSubjectHit = true;
                        extSubjectTier = hit.probe.tier;
                        extSubjectExactHit = choice.probe.hit && !choice.needsValidation;
                    } else if (choice.probe.hit && !choice.needsValidation) {
                        extAliasHit = true;
                        extAliasTier = hit.probe.tier;
                    }
                }
            }
        } else if (in.source == "local") {
            if (!in.directory.empty() || !in.filePath.empty()) {
                const std::string dirStd = in.directory;
                const std::string fileStd = in.filePath;
                dedupKey = muzaiten::artwork::ArtworkStore::localJobKey(dirStd, fileStd, in.tier);
                const std::string negKey = localArtworkNegativeKey(in.directory, in.filePath, in.tier);
                negativeCached = localArtworkMissCurrent(negKey, in.directory, in.filePath);
                if (store != nullptr) {
                    const auto probe = store->probeLocal(dirStd, fileStd, in.tier, in.allowNowPlaying1024);
                    localProbeHit = probe.hit;
                    if (probe.hit && !probe.contentId.empty()) {
                        highestDiskTier = std::max(highestDiskTier, probe.tier);
                        const auto maxProbe = store->probeByContentId(
                            probe.contentId, ArtworkSizing::kNowPlayingTier, true, true);
                        if (maxProbe.hit) highestDiskTier = std::max(highestDiskTier, maxProbe.tier);
                    } else {
                        for (const int t : {1024, 512, 256, 128, 64}) {
                            const auto p = store->probeLocal(dirStd, fileStd, t, t == 1024);
                            if (p.hit) {
                                highestDiskTier = std::max(highestDiskTier, p.tier);
                                break;
                            }
                        }
                    }
                }
            }
        }

        CoreArtworkLookup coreLookup;
        if (!effectiveRecordingId.empty() || !effectiveReleaseId.empty()) {
            coreLookup = resolveArtworkViaCoreReadOnly(
                corePtr, store, effectiveRecordingId, effectiveReleaseId,
                /*preferRelease=*/true, in.tier, in.allowNowPlaying1024, /*allowLowerTierFallback=*/true);
        }
        const bool coreDepictedHit = coreLookup.warmHit.hit;
        const int coreTier = coreDepictedHit ? coreLookup.warmHit.tier : 0;
        if (coreDepictedHit) {
            highestDiskTier = std::max(highestDiskTier, coreTier);
        }
        if (store != nullptr && !coreLookup.contentId.empty()) {
            const auto maxCore = store->probeByContentId(
                coreLookup.contentId, ArtworkSizing::kNowPlayingTier, true, true);
            if (maxCore.hit) {
                highestDiskTier = std::max(highestDiskTier, maxCore.tier);
            }
        }
        const bool coreHasPlaceholder = !coreLookup.placeholderHex.empty() || !coreLookup.paletteHex.empty();
        const bool inFlight = isKeyOrDedupInFlight(effectiveArtKey, in.mediaUri, dedupKey);

        std::string verdict;
        std::string reasonCode;
        const auto missVerdict = [&]() -> std::string {
            return coreHasPlaceholder ? "thumbhash_only" : "fallback";
        };

        if (in.hasClientState && in.clientStatus != "ready" && in.clientRetryFrozen) {
            verdict = missVerdict();
            reasonCode = "miss_client_retry_frozen";
        } else if (in.hasClientState && in.clientStatus != "ready"
                   && in.clientSkippedEmptyRef && !hasDirectExtRef) {
            verdict = missVerdict();
            reasonCode = "miss_client_skipped_empty_ref";
        } else if (isService) {
            if (hasDirectExtRef && extAliasHit) {
                verdict = "ready";
                reasonCode = "ready_direct_ext_alias";
            } else if (!hasDirectExtRef && metaCacheHit && extAliasHit) {
                verdict = "ready";
                reasonCode = "ready_via_meta_cache_alias";
            } else if (extSubjectExactHit) {
                verdict = "ready";
                reasonCode = "ready_ext_subject_alias";
            } else if (coreDepictedHit) {
                verdict = "ready";
                reasonCode = (coreTier >= in.tier)
                    ? "ready_core_exact"
                    : "ready_core_lower_tier";
            } else if (inFlight) {
                verdict = "pending";
                reasonCode = "ready_in_flight_pending";
            } else if (!hasDirectExtRef && !metaCacheHit) {
                verdict = missVerdict();
                reasonCode = metaCacheBlockedByPin
                    ? "miss_meta_cache_pin_mismatch"
                    : "miss_empty_ext_ref_and_no_cache";
            } else if (negativeCached) {
                verdict = missVerdict();
                reasonCode = "miss_negative_cached";
            } else if (m_core.m_extensions == nullptr) {
                verdict = missVerdict();
                reasonCode = "miss_helper_unavailable";
            } else {
                verdict = missVerdict();
                reasonCode = "miss_not_in_store_fetchable";
            }
        } else if (in.source == "local") {
            if (localProbeHit) {
                verdict = "ready";
                reasonCode = "ready_local_probe";
            } else if (coreDepictedHit) {
                verdict = "ready";
                reasonCode = (coreTier >= in.tier)
                    ? "ready_core_exact"
                    : "ready_core_lower_tier";
            } else if (inFlight) {
                verdict = "pending";
                reasonCode = "ready_in_flight_pending";
            } else if (negativeCached) {
                verdict = missVerdict();
                reasonCode = "miss_negative_cached";
            } else if ((in.filePath.empty() || !pathExists(in.filePath))
                       && (in.directory.empty() || !pathExists(in.directory))) {
                verdict = missVerdict();
                reasonCode = "miss_local_file_missing";
            } else {
                verdict = missVerdict();
                reasonCode = "miss_not_in_store_fetchable";
            }
        } else {
            if (coreDepictedHit) {
                verdict = "ready";
                reasonCode = (coreTier >= in.tier)
                    ? "ready_core_exact"
                    : "ready_core_lower_tier";
            } else if (inFlight) {
                verdict = "pending";
                reasonCode = "ready_in_flight_pending";
            } else if (!coreLookup.fallbackLocalPath.empty()) {
                verdict = missVerdict();
                reasonCode = "miss_not_in_store_fetchable";
            } else {
                verdict = missVerdict();
                reasonCode = "miss_empty_ext_ref_and_no_cache";
            }
        }

        if (verdict == "ready") ++readyCount;
        else if (verdict == "pending") ++pendingCount;
        else if (verdict == "thumbhash_only") ++thumbhashOnlyCount;
        else ++fallbackCount;
        reasonCounts[reasonCode] += 1;

        if (onlyMissing && verdict == "ready") {
            continue;
        }

        Json rowObj{
            {"index", in.index},
            {"is_current", in.isCurrent},
            {"title", in.title},
            {"media_uri", in.mediaUri},
            {"art_key", effectiveArtKey},
            {"listing_id", effectiveListingId},
            {"recording_id", effectiveRecordingId},
            {"release_id", effectiveReleaseId},
            {"requested_tier", in.tier},
            {"highest_disk_tier", highestDiskTier},
            {"has_ext_ref", hasDirectExtRef},
            {"meta_cache_hit", metaCacheHit},
            {"meta_cache_blocked_by_pin", metaCacheBlockedByPin},
            {"ext_alias_hit", extAliasHit},
            {"ext_alias_tier", extAliasTier},
            {"ext_subject_hit", extSubjectHit},
            {"ext_subject_tier", extSubjectTier},
            {"ext_subject_uri", in.subjectUri},
            {"ext_artwork_provisional", effectiveProvisional},
            {"core_depicted_hit", coreDepictedHit},
            {"core_tier", coreTier},
            {"core_has_placeholder", coreHasPlaceholder},
            {"negative_cached", negativeCached},
            {"in_flight", inFlight},
            {"verdict", verdict},
            {"reason_code", reasonCode},
        };
        if (in.hasClientState) {
            if (!in.clientStatus.empty()) {
                rowObj["client_status"] = in.clientStatus;
            }
            if (!in.clientFallbackKind.empty()) {
                rowObj["client_fallback_kind"] = in.clientFallbackKind;
            }
        }
        outRows.push_back(std::move(rowObj));
    }

    Json reasonCountsObj = Json::object();
    for (auto it = reasonCounts.cbegin(); it != reasonCounts.cend(); ++it) {
        reasonCountsObj[it->first] = it->second;
    }

    return Json{
        {"session_id", m_telemetry.sessionId()},
        {"debug_telemetry", m_telemetry.enabled()},
        {"view", view},
        {"requested_tier", defaultTier},
        {"only_missing", onlyMissing},
        {"total_inspected", static_cast<int>(inputs.size())},
        {"ready_count", readyCount},
        {"pending_count", pendingCount},
        {"thumbhash_only_count", thumbhashOnlyCount},
        {"fallback_count", fallbackCount},
        {"reason_counts", std::move(reasonCountsObj)},
        {"rows", std::move(outRows)},
    };
}

bool RuntimeIpcV2::isLibraryScanActive() const
{
    return m_artworkScanHoldbackOverride
        || (m_core.m_scanService != nullptr && m_core.m_scanService->running());
}

void RuntimeIpcV2::resetArtworkEvidence()
{
    ++m_artworkEvidenceEpoch;
    m_artworkOriginals.clear();
    m_artworkEvidenceSources.clear();
    m_originalRecoveryAttempts.clear();
    m_localArtworkSources.clear();
    m_localArtworkEvidenceLookups.clear();
    m_deferredArtworkSigns.clear();
    m_submittedArtworkSignKeys.clear();
}

std::uint64_t RuntimeIpcV2::retainArtworkOriginal(const PendingExtensionArtworkRequest &req,
                                            const std::vector<std::uint8_t> &bytes)
{
    if (req.subjectProvisional || req.subjectUri.empty() || !m_core.m_selectedHistory
        || bytes.empty() || bytes.size() > kMaxArtworkSignBytes) return 0;
    // Charge staged originals before intake. A token alone cannot pin memory in a delayed callback.
    const auto token = ++m_nextArtworkOriginal;
    const auto charge = std::max<std::ptrdiff_t>(64 * 1024, static_cast<std::ptrdiff_t>(bytes.size()));
    m_artworkOriginals.insert(token, bytes, static_cast<size_t>(charge));
    return token;
}

void RuntimeIpcV2::acceptExtensionArtwork(const PendingExtensionArtworkRequest &req,
                                           const std::string &digest, std::uint64_t original)
{
    if (req.subjectUri.empty() || req.subjectProvisional || digest.empty()) return;
    if (!original || !m_artworkOriginals.contains(original)) return;
    const auto ref = MediaRef::fromUri(req.subjectUri);
    if (!ref || ref->extensionId != req.extensionId) return;
    bool declaredPublic = false;
    if (!req.routeId.empty()) {
        const auto route = m_catalogueRoutes.find(req.routeId);
        if (route == m_catalogueRoutes.cend() || route->second.extensionId != req.extensionId
            || req.catalogueSerial != (req.catalogueDetail ? route->second.lastDetailSerial : route->second.lastPageSerial)) return;
        const auto *item = route->second.artworkItem(req.artworkHandle, req.catalogueDetail);
        if (!item || !item->artwork) return;
        const auto meta = route->second.artworkMeta(req.artworkHandle, req.catalogueDetail);
        if (meta.subjectUri != req.subjectUri || meta.subjectConnectionId != req.subjectConnectionId) return;
        declaredPublic = req.subjectConnectionId.empty() && item->artwork->ref == req.artworkRef
            && item->source.reportedScope == ExtensionCatalogue::ReportedScope::Public
            && item->listing && item->listing->source.reportedScope == ExtensionCatalogue::ReportedScope::Public;
    }
    const ArtworkSubject key{req.subjectUri, req.subjectConnectionId};
    if (const auto *prior = m_artworkEvidenceSources.object(key); prior && prior->original != original)
        m_artworkOriginals.remove(prior->original);
    m_artworkEvidenceSources.insert(key, ArtworkEvidenceSource{original, digest, req.artworkRef, declaredPublic});
    reconcileExtensionArtwork(req.subjectUri, req.subjectConnectionId, digest);
}

void RuntimeIpcV2::recoverArtworkOriginal(const ArtworkSyncItem &item, const muzaiten::artwork::ProbeResult &probe)
{
    using namespace muzaiten::artwork;
    const auto &digest = probe.contentId;
    // Only a live, foreground catalogue read authorizes reacquisition.
    // Binding, export, prefetch and a bare on-disk alias cannot send requests.
    if (!m_core.m_selectedHistory || !m_core.m_extensions || m_shuttingDown
        || item.routeId.empty() || item.artworkHandle.empty() || !item.catalogueSerial
        || item.priority == Priority::Prefetch || item.subjectProvisional || item.subjectUri.empty()
        || item.artworkRef.empty() || !item.version || !item.version->current || digest.empty()) return;
    const ArtworkSubject key{item.subjectUri, item.subjectConnectionId};
    if (const auto *source = m_artworkEvidenceSources.object(key);
        source && source->digest == digest && m_artworkOriginals.contains(source->original)) return;
    if (const auto *attempt = m_originalRecoveryAttempts.object(key); attempt && *attempt == digest) return;
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey owner{key.first, key.second.empty() ? Scope::Public : Scope::Account,
                                      item.extensionId, key.second};
    const auto binding = m_core.m_extensionTrackMetaCache.find(owner.cacheKey());
    if (binding == m_core.m_extensionTrackMetaCache.cend() || binding->second.recordingId.empty()
        || binding->second.artworkProvisional || binding->second.artworkRefDead
        || (!binding->second.artworkRef.empty() && binding->second.artworkRef != item.artworkRef)) return;
    // Permit one evidence-only request during idle bulk capacity.
    if (!m_queuedCatalogueArtwork.empty()
        || m_activeCatalogueArtwork.size() >= ExtensionArtwork::maxPending - ExtensionArtwork::reservedPrioritySlots
        || std::ranges::any_of(m_activeCatalogueArtwork,
            [](const auto &kv) { return !kv.second.evidenceDigest.empty(); })) return;
    auto *core = ensureArtworkSyncCoreReader();
    if (!core) return;
    const auto recording = binding->second.recordingId;
    const auto record = core->find(recording);
    if (!record || !*record) return;
    const auto held = core->resolveArtworkForSubject(recording, "", true);
    if (!held) return;
    m_originalRecoveryAttempts.insert(key, digest);
    if (std::ranges::any_of(held->direct, [&](const auto &art) {
            return art.sha256Hex == digest && !art.placeholderBytes.empty() && !art.paletteBytes.empty();
        })) return;
    PendingExtensionArtworkRequest req;
    req.extensionId = item.extensionId;
    req.connectionId = item.connectionId;
    req.subjectUri = key.first;
    req.subjectConnectionId = key.second;
    req.routeId = item.routeId;
    req.artworkHandle = item.artworkHandle;
    req.catalogueSerial = item.catalogueSerial;
    req.catalogueDetail = item.catalogueDetail;
    req.artworkRef = req.requestedRef = item.artworkRef;
    req.epoch = m_artworkEvidenceEpoch;
    req.version = item.version;
    req.transport = artworkTransport(item.extensionId);
    req.priority = Priority::Prefetch;
    // The provider can serve different bytes for different requested sides.
    req.tier = probe.representationPx > 0 ? probe.representationPx : item.tier;
    req.evidenceDigest = digest;
    req.reply = [](const Json &) {};
    m_queuedCatalogueArtwork.push_back(std::move(req));
    pumpQueuedCatalogueArtwork();
}

void RuntimeIpcV2::notifyExtensionArtworkBound(const std::string &uri, const std::string &owner)
{
    if (const auto *source = m_artworkEvidenceSources.object({uri, owner}))
        reconcileExtensionArtwork(uri, owner, source->digest);
}

void RuntimeIpcV2::reconcileExtensionArtwork(const std::string &uri, const std::string &owner,
                                            const std::string &digest)
{
    if (m_shuttingDown || uri.empty() || digest.empty()) return;
    const ArtworkSubject subject{uri, owner};
    auto *source = m_artworkEvidenceSources.object(subject);
    if (!source || source->digest != digest || !source->original) return;
    if (!m_artworkOriginals.object(source->original)) {
        // Unavailable until another authorized delivery. A rendition is never an original.
        source->original = 0;
        return;
    }
    const auto media = MediaRef::fromUri(uri);
    if (!media) return;
    ArtworkSignJob job;
    job.origin = ArtworkSignJob::Origin::Extension;
    job.expectedSha256Hex = digest;
    job.extensionId = media->extensionId;
    job.connectionId = owner;
    job.artworkRef = source->ref;
    job.subject = subject;
    job.declaredPublic = source->declaredPublic;
    job.routing = m_core.serviceRouting();
    if (!owner.empty() && (!job.routing || !job.routing->connectionForAccountPin(media->extensionId, owner))) return;
    // Core IDs from a display request are hints. Only the exact metadata owner may supply a late binding.
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey key{uri, owner.empty() ? Scope::Public : Scope::Account, media->extensionId, owner};
    const auto binding = m_core.m_extensionTrackMetaCache.find(key.cacheKey());
    if (binding != m_core.m_extensionTrackMetaCache.cend()) {
        if (binding->second.artworkProvisional && binding->second.artworkRef == source->ref) return;
        job.recordingId = binding->second.recordingId;
        job.listingId = binding->second.listingId;
    }
    enqueuePostDeliveryArtworkSigning(std::move(job));
}

void RuntimeIpcV2::reconcileLocalArtwork(const std::string &directory, const std::string &path, const std::string &digest,
                                         int tier, const muzaiten::artwork::ResolveResult *source)
{
    if (m_shuttingDown || path.empty() || digest.empty() || !m_core.m_selectedHistory) return;
    if (source) {
        using Kind = muzaiten::artwork::LocalArtSourceKind;
        if (source->localSourceKind == Kind::None || source->localSourcePath.empty()) return;
        ArtworkSignJob job;
        job.origin = source->localSourceKind == Kind::Embedded
            ? ArtworkSignJob::Origin::LocalEmbedded : ArtworkSignJob::Origin::LocalSidecar;
        job.expectedSha256Hex = digest;
        job.localSourcePath = source->localSourcePath;
        job.audioFilePath = path;
        m_localArtworkSources.insert(path, job);
        enqueuePostDeliveryArtworkSigning(std::move(job));
        return;
    }
    if (const auto *cached = m_localArtworkSources.object(path); cached && cached->expectedSha256Hex == digest) {
        enqueuePostDeliveryArtworkSigning(*cached);
        return;
    }
    // A warm alias can outlive its source receipt. Recover only through the ordinary local worker.
    if (m_localArtworkEvidenceLookups.size() >= 64 || m_localArtworkEvidenceLookups.contains(path)) return;
    m_localArtworkEvidenceLookups.insert(path);
    auto *ownerLoop = m_loop;
    const auto alive = m_alive.token();
    const auto epoch = m_artworkEvidenceEpoch;
    const auto generation = m_artworkGeneration;
    ensureArtworkStore()->resolveLocalAsync(
        directory, path, tier, tier == 1024,
        muzaiten::artwork::Priority::Prefetch, false, false,
        [this, ownerLoop, alive, directory, path, digest, tier, epoch, generation](muzaiten::artwork::ResolveResult result) {
            if (!alive.alive()) return;
            muzaiten::native::postGuarded(*ownerLoop, alive, [this, directory, path, digest, tier, epoch, generation,
                                                              result = std::move(result)] {
                if (m_artworkEvidenceEpoch != epoch) return;
                m_localArtworkEvidenceLookups.erase(path);
                if (generation == m_artworkGeneration && result.contentId == digest
                    && result.status == muzaiten::artwork::ResolveStatus::Ready)
                    reconcileLocalArtwork(directory, path, digest, tier, &result);
            });
        });
}

bool RuntimeIpcV2::artworkProofCurrent(const PendingArtworkObservation &pending)
{
    if (!pending.proof) return true;
    const auto &job = *pending.proof;
    if (job.epoch != m_artworkEvidenceEpoch || !m_core.m_selectedHistory) return false;
    const auto &current = m_core.m_selectedHistory->corePath();
    if (job.corePath->filePath() != current.filePath()
        || job.corePath->generationId().text() != current.generationId().text()) return false;
    if (job.origin != ArtworkSignJob::Origin::Extension) {
        if (!job.sourceWitness || scanPathWitness(job.localSourcePath) != job.sourceWitness) return false;
        if (job.audioFilePath.empty()) return true;
        if (!job.audioWitness || scanPathWitness(job.audioFilePath) != job.audioWitness) return false;
        const auto *latest = m_localArtworkSources.object(job.audioFilePath);
        if (!latest || latest->localSourcePath != job.localSourcePath
            || latest->expectedSha256Hex != job.expectedSha256Hex) return false;
        if (job.generation == m_artworkGeneration) return true;
        // A library notification can cross the scan holdback. Resolve the current membership afresh.
        enqueuePostDeliveryArtworkSigning(*latest);
        return false;
    }
    if (job.subject.first.empty()) return true;
    const auto *source = m_artworkEvidenceSources.object(job.subject);
    if (!source || source->digest != job.expectedSha256Hex || source->ref != job.artworkRef
        || source->declaredPublic != job.declaredPublic) return false;
    const auto &owner = job.subject.second;
    const auto routing = m_core.serviceRouting();
    if (!owner.empty() && (!routing || !routing->connectionForAccountPin(job.extensionId, owner))) return false;
    using Scope = ExtensionCatalogue::ObservationScope;
    const ExtensionTrackOwnerKey key{job.subject.first, owner.empty() ? Scope::Public : Scope::Account, job.extensionId, owner};
    const auto binding = m_core.m_extensionTrackMetaCache.find(key.cacheKey());
    if (binding == m_core.m_extensionTrackMetaCache.cend())
        return job.recordingId.empty() && job.listingId.empty();
    return !(binding->second.artworkProvisional && binding->second.artworkRef == source->ref)
        && (binding->second.recordingId.empty() || binding->second.recordingId == pending.observation.recording)
        && (binding->second.listingId.empty() || binding->second.listingId == pending.observation.listing);
}

void RuntimeIpcV2::releaseArtworkSignKey(const std::string &dedupKey, bool markAccepted)
{
    if (dedupKey.empty()) return;
    m_inFlightArtworkSignKeys.erase(dedupKey);
    if (markAccepted) {
        if (m_submittedArtworkSignKeys.size() > 8192) {
            m_submittedArtworkSignKeys.clear();
        }
        m_submittedArtworkSignKeys.insert(dedupKey);
        m_deferredArtworkSigns.remove(dedupKey);
    } else {
        m_deferredArtworkSigns.insert(dedupKey, nowEpochMs() + 1000);
    }
}

void RuntimeIpcV2::enqueuePostDeliveryArtworkSigning(ArtworkSignJob job)
{
    if (m_shuttingDown || !m_core.m_selectedHistory || !m_core.m_catalogueOwner) return;
    if (job.expectedSha256Hex.empty()) return;

    job.epoch = m_artworkEvidenceEpoch;
    job.generation = m_artworkGeneration;
    job.corePath = std::make_shared<const muzaiten::domain::CorePath>(m_core.m_selectedHistory->corePath());
    // Link work includes the source and owner. Measurement work depends only on the exact input.
    const Json identity = Json::array({
        std::to_string(job.epoch), std::to_string(job.generation),
        job.corePath->filePath(),
        job.corePath->generationId().text(), static_cast<int>(job.origin),
        job.subject.first, job.subject.second, job.declaredPublic,
        job.extensionId, job.connectionId,
        job.artworkRef,
        job.recordingId, job.releaseId,
        job.listingId, job.expectedSha256Hex,
        job.audioFilePath,
        job.localSourcePath
    });
    const auto dedupKey = sha256HexStr(muzaiten::native::dumpJsonSafe(identity));
    if (m_submittedArtworkSignKeys.contains(dedupKey) || m_inFlightArtworkSignKeys.contains(dedupKey)) return;
    if (const auto *retry = m_deferredArtworkSigns.object(dedupKey);
        retry && *retry > nowEpochMs()) return;
    job.dedupKey = dedupKey;

    const std::vector<std::uint8_t> *original = nullptr;
    if (!job.subject.first.empty()) {
        const auto *source = m_artworkEvidenceSources.object(job.subject);
        if (!source || !(original = m_artworkOriginals.object(source->original))) return;
    }
    const auto bytes = original ? original->size() : job.rawBytes.size();
    auto *ownerLoop = m_loop;
    const auto guard = m_alive.token();
    {
        std::scoped_lock lock(m_artworkSignMutex);
        if (m_artworkSignStopping || m_artworkSignQueue.size() >= kMaxArtworkSignQueue
            || bytes > kMaxArtworkSignBytes - m_artworkSignQueuedBytes
            || m_inFlightArtworkSignKeys.size() >= static_cast<std::ptrdiff_t>(kMaxArtworkSignQueue) + 512) return;
        if (original) job.rawBytes = *original;
        m_artworkSignQueuedBytes += bytes;
        m_inFlightArtworkSignKeys.insert(dedupKey);
        if (!m_artworkSignWorker.joinable()) {
            m_artworkSignWorker = std::thread([this, ownerLoop, guard] {
                artworkSignWorkerLoop(ownerLoop, guard);
            });
        }
        m_artworkSignQueue.push_back(std::move(job));
    }
    m_artworkSignCv.notify_one();
}

void RuntimeIpcV2::artworkSignWorkerLoop(muzaiten::native::EventLoop *ownerLoop, muzaiten::native::AliveToken guard)
{
    // Best-effort low-priority scheduling so signing never competes with playback or UI.
#ifdef SCHED_BATCH
    struct sched_param sp{};
    (void)::pthread_setschedparam(::pthread_self(), SCHED_BATCH, &sp);
#endif
    (void)::setpriority(PRIO_PROCESS, 0, 10);

    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> signer;
    muzaiten::native::LruCache<std::string, muzaiten::artwork::ArtworkSignResult> measurements(512);
    std::optional<muzaiten::domain::CoreStore> coreReader;
    std::string openCoreFilePath;
    std::string openCoreGeneration;

    const auto postReleaseKey = [this, ownerLoop, &guard](const std::string &dedupKey, bool markAccepted) {
        if (!guard.alive() || dedupKey.empty()) return;
        const std::string qKey = dedupKey;
        muzaiten::native::postGuarded(
            *ownerLoop, guard,
            [this, qKey, markAccepted]() {
                if (m_shuttingDown) return;
                releaseArtworkSignKey(qKey, markAccepted);
            });
    };

    bool coreReaderDirty = false;
    for (;;) {
        ArtworkSignJob job;
        std::string signerBinOverride;
        {
            std::unique_lock lock(m_artworkSignMutex);
            if (!m_artworkSignStopping && m_artworkSignQueue.empty() && coreReaderDirty) {
                coreReaderDirty = false;
                lock.unlock();
                if (coreReader) coreReader->shrinkMemory();
                muzaiten::AllocatorTuning::reclaimUnusedMemory();
                lock.lock();
            }
            m_artworkSignCv.wait(lock, [this] {
                return m_artworkSignStopping || !m_artworkSignQueue.empty();
            });
            if (m_artworkSignStopping) break;
            job = std::move(m_artworkSignQueue.front());
            m_artworkSignQueue.pop_front();
            m_artworkSignQueuedBytes -= job.rawBytes.size();
            signerBinOverride = m_artworkSignerBinOverride;
            coreReaderDirty = true;
        }

        if (!job.corePath) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }
        const std::string targetCoreFile = job.corePath->filePath();
        const std::string targetCoreGen = job.corePath->generationId().text();
        if (!coreReader || openCoreFilePath != targetCoreFile || openCoreGeneration != targetCoreGen) {
            coreReader.reset();
            openCoreFilePath.clear();
            openCoreGeneration.clear();
            if (auto opened = muzaiten::domain::CoreStore::openReusableReader(*job.corePath)) {
                coreReader.emplace(std::move(*opened));
                openCoreFilePath = targetCoreFile;
                openCoreGeneration = targetCoreGen;
            }
        }
        if (!coreReader) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        auto isHeld = [&](const std::string &id, std::string_view prefix) -> bool {
            if (id.empty() || !id.starts_with(prefix)) return false;
            const auto found = coreReader->find(id);
            return found && found->has_value();
        };

        std::string heldRelease = job.releaseId;
        std::string heldRecording = job.recordingId;
        std::string heldListing = job.listingId;
        std::string heldFile;
        bool publicListing = false;
        if (job.origin != ArtworkSignJob::Origin::Extension) {
            job.sourceWitness = scanPathWitness(job.localSourcePath);
            if (!job.audioFilePath.empty()) {
                job.audioWitness = scanPathWitness(job.audioFilePath);
                const auto audioDir = std::filesystem::path(job.audioFilePath).parent_path();
                const auto artDir = std::filesystem::path(job.localSourcePath).parent_path();
                const bool sameAlbum = job.origin == ArtworkSignJob::Origin::LocalEmbedded
                    ? job.localSourcePath == job.audioFilePath
                    : (audioDir == artDir || audioDir == artDir.parent_path());
                if (!sameAlbum || !job.audioWitness) {
                    postReleaseKey(job.dedupKey, false);
                    continue;
                }
                // A path is only a locator. Require the current captured file and a single matching membership.
                bool ambiguous = false;
                const auto lookup = coreReader->visitLocalCatalogueFile(job.audioFilePath, std::nullopt,
                    [&](const muzaiten::domain::LocalDirectoryFile &file,
                        const std::vector<muzaiten::domain::LocalCatalogueFile::Membership> &memberships) {
                        if (file.pending || file.observed != *job.audioWitness) return;
                        for (const auto &m : memberships) {
                            const auto &recording = m.canonicalRecording.empty() ? m.recording : m.canonicalRecording;
                            const auto release = m.source.release.value_or("");
                            if (recording.empty() || (!job.recordingId.empty() && job.recordingId != recording)
                                || (!job.releaseId.empty() && job.releaseId != release)) continue;
                            // The same file can bind a recording directly and through an edition.
                            if (!heldFile.empty() && (recording != heldRecording
                                || (!release.empty() && !heldRelease.empty() && release != heldRelease)))
                                ambiguous = true;
                            heldFile = file.id;
                            heldRecording = recording;
                            if (!release.empty()) heldRelease = release;
                        }
                    });
                if (!lookup || ambiguous || heldFile.empty()) {
                    postReleaseKey(job.dedupKey, false);
                    continue;
                }
            }
            if (!job.sourceWitness) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
        } else if (!job.subject.first.empty() && job.routing) {
            const auto ref = MediaRef::fromUri(job.subject.first);
            if (!ref) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            const auto match = resolveExtensionObservation(*coreReader, *job.routing, *ref, job.subject.second);
            using Scope = ExtensionCatalogue::ObservationScope;
            const auto scope = job.subject.second.empty() ? Scope::Public : Scope::Account;
            if (match.collisionRefused || match.pairConflict
                || (match.found() && (match.scope != scope
                    || (!heldRecording.empty() && heldRecording != match.recordingId)
                    || (!heldListing.empty() && heldListing != match.listingId)))) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            if (match.found()) {
                heldRecording = match.recordingId;
                heldListing = match.listingId;
                publicListing = match.fromHeldListing && match.scope == Scope::Public;
            }
        }
        if (job.origin == ArtworkSignJob::Origin::Extension && !heldListing.empty()) {
            const auto rec = coreReader->recordingForHeldListing(heldListing);
            if (!rec || !*rec || (*rec)->empty() || (!heldRecording.empty() && heldRecording != **rec)) {
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            heldRecording = **rec;
        }
        if (!isHeld(heldRelease, "release_")) heldRelease.clear();
        if (!isHeld(heldRecording, "recording_")) heldRecording.clear();
        if (heldRelease.empty() && heldRecording.empty()) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        // Obtain untouched original raw bytes off the display path.
        std::vector<std::uint8_t> rawBytes;
        std::uint32_t embeddedPicture = 0;
        if (job.origin == ArtworkSignJob::Origin::Extension) {
            rawBytes = std::move(job.rawBytes);
        } else {
            const auto srcKind = (job.origin == ArtworkSignJob::Origin::LocalEmbedded)
                ? muzaiten::artwork::LocalArtSourceKind::Embedded
                : muzaiten::artwork::LocalArtSourceKind::Sidecar;
            rawBytes = muzaiten::artwork::ArtworkStore::readLocalArtworkSourceBytes(
                srcKind, job.localSourcePath, &embeddedPicture, job.expectedSha256Hex);
        }
        if (rawBytes.empty()) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        const std::string hashStd = muzaiten::native::sha256Hex(
            std::string_view(reinterpret_cast<const char *>(rawBytes.data()), rawBytes.size()));
        if (hashStd != job.expectedSha256Hex) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }
        // A completed result also records negative PDQ eligibility (shape, balance or quality).
        const std::string measurement = "pdq/2:placeholder/1:palette/1:"
            + std::string(hashStd.data(), static_cast<std::ptrdiff_t>(hashStd.size()));
        auto *measured = measurements.object(measurement);
        if (!measured) {
            if (!signer) {
                muzaiten::artwork::ArtworkSignerClient::Options opts;
                opts.binaryOverride = signerBinOverride;
                auto created = std::make_shared<muzaiten::artwork::ArtworkSignerClient>(std::move(opts));
                std::scoped_lock lock(m_artworkSignMutex);
                if (m_artworkSignStopping) break;
                m_artworkSigner = created;
                signer = std::move(created);
            }
            auto result = signer->sign(rawBytes);
            if (!result.refused && (!result.ok || result.sha256Hex != job.expectedSha256Hex
                || result.placeholder.empty() || result.palette.empty())) {
                signer->shutdown();
                {
                    std::scoped_lock lock(m_artworkSignMutex);
                    if (m_artworkSigner == signer) m_artworkSigner.reset();
                }
                signer.reset();
                postReleaseKey(job.dedupKey, false);
                continue;
            }
            measurements.insert(measurement, std::move(result));
            measured = measurements.object(measurement);
        }
        const auto &signedArt = *measured;
        if (signedArt.refused) {
            // Settle the key. The image has no signature to wait for.
            postReleaseKey(job.dedupKey, true);
            continue;
        }

        muzaiten::domain::AdmitArtworkObservation obs;
        obs.recording = heldRecording;
        obs.release = heldRelease;
        obs.sha256 = signedArt.sha256;
        obs.width = signedArt.width;
        obs.height = signedArt.height;
        obs.format = signedArt.format;
        obs.pdq = signedArt.pdq2;
        obs.hasPdq = signedArt.hasPdq && signedArt.pdqBalanced;
        obs.placeholder = signedArt.placeholder;
        obs.palette = signedArt.palette;
        obs.at = nowEpochMs();

        bool sourceValid = false;
        switch (job.origin) {
        case ArtworkSignJob::Origin::LocalEmbedded:
            if (!heldFile.empty()) {
                obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Embedded;
                obs.embeddedFile = heldFile;
                obs.embeddedPicture = embeddedPicture;
                sourceValid = true;
            }
            break;
        case ArtworkSignJob::Origin::LocalSidecar:
            if (!job.localSourcePath.empty()) {
                obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Sidecar;
                obs.sidecarLocator = job.localSourcePath;
                sourceValid = true;
            }
            break;
        case ArtworkSignJob::Origin::Extension:
            if (!job.extensionId.empty()) {
                obs.service = job.extensionId;
                obs.listing = heldListing;
                const bool catalogue = publicListing && job.declaredPublic && job.connectionId.empty()
                    && !heldListing.empty() && !job.artworkRef.empty()
                    && job.artworkRef.find("://") == std::string::npos;
                if (catalogue) {
                    obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Catalogue;
                    obs.artworkKey = "sha256:" + signedArt.sha256Hex;
                } else {
                    obs.sourceKind = muzaiten::domain::AdmitArtworkObservation::SourceKind::Account;
                    const Json source = Json::array({job.extensionId, job.subject.first,
                        job.connectionId, job.artworkRef, job.expectedSha256Hex});
                    const std::string srcJson = muzaiten::native::dumpJsonSafe(source);
                    obs.artworkKey = "sha256:" + muzaiten::native::sha256Hex(srcJson);
                }
                sourceValid = true;
            }
            break;
        }
        if (!sourceValid) {
            postReleaseKey(job.dedupKey, false);
            continue;
        }

        if (!guard.alive()) break;
        const std::string qDedupKey = job.dedupKey;
        muzaiten::native::postGuarded(
            *ownerLoop, guard,
            [this, obs = std::move(obs), qDedupKey, proof = std::make_shared<ArtworkSignJob>(std::move(job))]() mutable {
                if (m_shuttingDown) return;
                onSignedArtworkObservationReady(std::move(obs), qDedupKey, std::move(proof));
            });
    }

    if (signer) {
        signer->shutdown();
    }
}

void RuntimeIpcV2::onSignedArtworkObservationReady(muzaiten::domain::AdmitArtworkObservation obs,
                                                   std::string dedupKey,
                                                   std::shared_ptr<const ArtworkSignJob> proof)
{
    if (m_shuttingDown) return;
    if (m_pendingArtworkObservations.size() >= 512) {
        releaseArtworkSignKey(m_pendingArtworkObservations.front().dedupKey, false);
        m_pendingArtworkObservations.pop_front();
    }
    m_pendingArtworkObservations.push_back(PendingArtworkObservation{std::move(obs), std::move(dedupKey), false, std::move(proof)});
    maybeFlushSignedArtworkObservations();
}

void RuntimeIpcV2::maybeFlushSignedArtworkObservations()
{
    if (m_shuttingDown || m_pendingArtworkObservations.empty() || !m_core.m_catalogueOwner) {
        return;
    }
    // Hold back Core crystallization while an active library scan is running.
    if (isLibraryScanActive()) {
        m_artworkObservationFlushTimer.stop();
        return;
    }
    if (m_artworkObservationSubmitInFlight) {
        return;
    }
    if (m_pendingArtworkObservations.front().singleRetry
        || m_pendingArtworkObservations.size() >= kArtworkObservationImmediateThreshold) {
        m_artworkObservationFlushTimer.stop();
        flushSignedArtworkObservationsNow();
        return;
    }
    if (!m_artworkObservationFlushTimer.isActive()) {
        m_artworkObservationFlushTimer.start(kArtworkObservationFlushDelayMs);
    }
}

void RuntimeIpcV2::flushSignedArtworkObservationsNow()
{
    if (m_shuttingDown || m_artworkObservationSubmitInFlight || m_pendingArtworkObservations.empty()
        || !m_core.m_catalogueOwner || isLibraryScanActive()) {
        return;
    }

    std::vector<PendingArtworkObservation> submitted;
    muzaiten::domain::AdmitArtworkObservations batch;

    while (!m_pendingArtworkObservations.empty()
           && batch.observations.size() < muzaiten::domain::AdmitArtworkObservations::maxBatchSize) {
        if (!submitted.empty() && m_pendingArtworkObservations.front().singleRetry) break;
        auto pending = std::move(m_pendingArtworkObservations.front());
        m_pendingArtworkObservations.pop_front();
        if (!artworkProofCurrent(pending)) {
            releaseArtworkSignKey(pending.dedupKey, false);
            continue;
        }
        batch.observations.push_back(pending.observation);
        submitted.push_back(std::move(pending));
        if (submitted.back().singleRetry) break;
    }

    if (batch.observations.empty()) {
        if (!m_pendingArtworkObservations.empty()) maybeFlushSignedArtworkObservations();
        return;
    }

    m_artworkObservationSubmitInFlight = true;
    const auto alive = m_alive.token();
    (void)m_core.m_catalogueOwner->submit(
        alive,
        muzaiten::domain::CoreCommand{
            mintUuidString(),
            std::move(batch),
            {},
        },
        [this, alive, submitted = std::move(submitted)](
            muzaiten::domain::CoreResult<muzaiten::domain::CoreCommandOutcome> res) mutable {
            if (!alive.alive()) return;
            m_artworkObservationSubmitInFlight = false;
            if (res.has_value()) {
                for (const auto &item : submitted) {
                    releaseArtworkSignKey(item.dedupKey, /*markAccepted=*/true);
                }
            } else if (submitted.size() > 1 && !m_shuttingDown) {
                // One bad or stale observation must not drop the rest of the batch:
                // split and retry each observation individually.
                for (auto it = submitted.rbegin(); it != submitted.rend(); ++it) {
                    it->singleRetry = true;
                    m_pendingArtworkObservations.push_front(std::move(*it));
                }
            } else {
                for (const auto &item : submitted) {
                    releaseArtworkSignKey(item.dedupKey, /*markAccepted=*/false);
                }
            }
            if (!m_shuttingDown && !m_pendingArtworkObservations.empty()) {
                maybeFlushSignedArtworkObservations();
            } else if (!m_shuttingDown) {
                scheduleIdleMemoryTrim();
            }
        });
}

void RuntimeIpcV2::shutdownArtworkSigning()
{
    m_artworkObservationFlushTimer.stop();
    if (!m_core.m_shutdownStarted && !m_artworkObservationSubmitInFlight
        && !m_pendingArtworkObservations.empty() && m_core.m_catalogueOwner && !isLibraryScanActive()) {
        // Best-effort final flush if Core is still open and idle.
        muzaiten::domain::AdmitArtworkObservations batch;
        while (!m_pendingArtworkObservations.empty()
               && batch.observations.size() < muzaiten::domain::AdmitArtworkObservations::maxBatchSize) {
            if (artworkProofCurrent(m_pendingArtworkObservations.front()))
                batch.observations.push_back(std::move(m_pendingArtworkObservations.front().observation));
            m_pendingArtworkObservations.pop_front();
        }
        if (!batch.observations.empty()) {
            (void)m_core.m_catalogueOwner->submit(
                m_alive.token(),
                muzaiten::domain::CoreCommand{
                    mintUuidString(),
                    std::move(batch),
                    {},
                },
                {});
        }
    }
    m_pendingArtworkObservations.clear();
    m_inFlightArtworkSignKeys.clear();

    std::thread worker;
    std::shared_ptr<muzaiten::artwork::ArtworkSignerClient> signer;
    {
        std::scoped_lock lock(m_artworkSignMutex);
        m_artworkSignStopping = true;
        m_artworkSignQueue.clear();
        m_artworkSignQueuedBytes = 0;
        worker = std::move(m_artworkSignWorker);
        signer = m_artworkSigner;
    }
    m_artworkSignCv.notify_all();
    if (signer) {
        signer->cancelActive();
    }
    if (worker.joinable()) {
        worker.join();
    }
    {
        std::scoped_lock lock(m_artworkSignMutex);
        m_artworkSigner.reset();
    }
}

Json RuntimeIpcV2::handleArtworkCacheStatus()
{
    const auto st = ensureArtworkStore()->status();
    const Json payload = buildArtworkStatusJson(st);
    publishDomainEvent("artwork", {"cache_usage"}, payload);
    return payload;
}

Json RuntimeIpcV2::handleArtworkCacheSetBudget(const Json &args)
{
    const std::string mode = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "budget_mode")));
    const bool hasBudget = nj::hasField(args, "budget_bytes")
        || nj::hasField(args, "fixed_budget_bytes");
    if (!hasBudget && mode != "auto") {
        return makeError("artwork-cache-set-budget needs \"budget_bytes\" or \"budget_mode\":\"auto\"",
                         "invalid-request");
    }
    std::int64_t requestedBudget = 0;
    if (mode != "auto") {
        const std::int64_t raw = nj::hasField(args, "fixed_budget_bytes")
            ? nj::getInt64(args, "fixed_budget_bytes", -1)
            : nj::getInt64(args, "budget_bytes", -1);
        requestedBudget = std::max<std::int64_t>(0, raw);
    }
    const std::int64_t storedBudget = requestedBudget > 0
        ? std::max<std::int64_t>(requestedBudget, ArtworkSizing::kMinFixedBudgetBytes)
        : 0;
    if (m_core.m_state != nullptr) {
        m_core.m_state->setSetting("artwork.cacheBudgetBytes", std::to_string(storedBudget));
    }
    const auto st = ensureArtworkStore()->setFixedBudgetBytes(storedBudget);
    const std::string budgetMode = st.isFixedBudget ? "fixed" : "auto";
    publishDomainEvent("artwork", {"cache_budget"}, Json{
        {"budget_mode", budgetMode},
        {"fixed_budget_bytes", static_cast<std::int64_t>(st.fixedBudgetBytes)},
        {"effective_budget_bytes", static_cast<std::int64_t>(st.effectiveBudgetBytes)},
        {"budget_bytes", static_cast<std::int64_t>(st.fixedBudgetBytes)},
    });
    return Json{
        {"budget_mode", budgetMode},
        {"fixed_budget_bytes", static_cast<std::int64_t>(st.fixedBudgetBytes)},
        {"effective_budget_bytes", static_cast<std::int64_t>(st.effectiveBudgetBytes)},
        {"auto_ceiling_bytes", static_cast<std::int64_t>(st.autoCeilingBytes)},
        {"budget_bytes", static_cast<std::int64_t>(st.fixedBudgetBytes)},
        {"automatic", !st.isFixedBudget},
    };
}

Json RuntimeIpcV2::handleArtworkCacheClear()
{
    resetArtworkEvidence();
    m_localArtworkMisses.clear();
    m_extensionArtworkMisses.clear();
    m_currentArtworkPath.clear();
    m_currentArtworkKey.clear();
    ++m_artworkGeneration;
    invalidateArtworkSync();

    // Preserve valid extensionArtworkRef values on metadata caches and live Queue while
    // resetting dead-ref flags and cached sha256 hints so open surfaces re-fetch cleanly.
    m_core.clearExtensionArtworkCacheHints();

    const int removedFiles = ensureArtworkStore()->clear();
    const auto helpers = m_core.m_extensions ? m_core.m_extensions->clearArtworkBlobCaches()
                                              : ExtensionHost::ArtworkClearRequests{};
    publishArtworkUpdatedEvent({}, {}, /*invalidated=*/true);
    std::string message = "Artwork cache cleared.";
    if (helpers.unavailable)
        message = "Local artwork cleared. Some extension requests could not be saved.";
    else if (helpers.deferred)
        message = "Local artwork cleared. Idle extensions will be asked on next use.";
    else if (helpers.sent)
        message = "Local artwork cleared. Extension cleanup requested.";
    return Json{
        {"message", message},
        {"extension_requests_sent", helpers.sent},
        {"extension_requests_deferred", helpers.deferred},
        {"extension_requests_unavailable", helpers.unavailable},
        {"cleared", true},
        {"removed_files", removedFiles},
    };
}

// ============================================================================
// 4. Queue & Transport Extras
// ============================================================================

