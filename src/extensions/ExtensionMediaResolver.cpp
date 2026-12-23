#include "extensions/ExtensionMediaResolver.h"
#include "core/MediaRef.h"
#include "native/Json.h"
#include "native/NetAddr.h"
#include "native/Url.h"
#include "native/Utf8.h"

#include <chrono>
#include <filesystem>
#ifdef __unix__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif
#endif

namespace {
constexpr std::int64_t kLeaseSafetyMarginMs = 30000;

std::int64_t currentWallMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool isAbsoluteLocalPath(std::string_view p) noexcept
{
    return !p.empty() && p.front() == '/';
}

bool isValidRepresentationIdentity(std::string_view s) noexcept
{
    if (s.empty() || s.size() > 128) return false;
    for (const char c : s) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')
            || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '~' || c == '-';
        if (!ok) return false;
    }
    return true;
}

bool isLowerHex64(std::string_view s) noexcept
{
    if (s.size() != 64) return false;
    for (const char c : s) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

bool confinedRegularLocalFile(const std::string &localPath, const std::vector<std::string> &allowedRoots)
{
    if (localPath.empty() || !isAbsoluteLocalPath(localPath) || allowedRoots.empty())
        return false;
    std::error_code ec;
    const auto targetPath = std::filesystem::path(localPath);
    const auto canonicalTarget = std::filesystem::canonical(targetPath, ec);
    if (ec) return false;
    for (const std::string &root : allowedRoots) {
        if (root.empty()) continue;
        std::error_code rootEc;
        const auto canonicalRoot = std::filesystem::canonical(std::filesystem::path(root), rootEc);
        if (rootEc) continue;
        const auto rel = canonicalTarget.lexically_relative(canonicalRoot);
        if (rel.empty() || rel.is_absolute()) continue;
        const std::string relStr = rel.string();
        if (relStr == "." || relStr == ".." || relStr.starts_with("../")) continue;
#ifdef __linux__
        const int rootFd = ::open(canonicalRoot.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
        if (rootFd < 0) continue;
        const open_how how{O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC, 0,
            RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
        const int fileFd = static_cast<int>(::syscall(SYS_openat2, rootFd, relStr.c_str(), &how, sizeof how));
        ::close(rootFd);
        if (fileFd < 0) continue;
        struct stat st{};
        const bool isReg = ::fstat(fileFd, &st) == 0 && S_ISREG(st.st_mode);
        ::close(fileFd);
        if (isReg) return true;
#else
        std::error_code statusEc;
        if (std::filesystem::is_regular_file(canonicalTarget, statusEc) && !statusEc) return true;
#endif
    }
    return false;
}

std::optional<StreamRepresentation> parseRepresentation(const muzaiten::native::Json &handle)
{
    using muzaiten::native::Json;
    StreamRepresentation representation;
    const Json *mode = muzaiten::native::findField(handle, "stream_mode");
    if (mode == nullptr || (mode->is_string() && mode->get_ref<const std::string &>() == "sequential")) {
        if (handle.is_object() && (handle.contains("content_length") || handle.contains("etag")
            || handle.contains("representation_id"))) return std::nullopt;
        return representation;
    }
    if (!mode->is_string() || mode->get_ref<const std::string &>() != "ranged") return std::nullopt;
    std::int64_t length = 0;
    if (!extensionPositiveInteger(muzaiten::native::getValue(handle, "content_length"), length)) return std::nullopt;
    const Json *tag = muzaiten::native::findField(handle, "etag");
    const Json *identity = muzaiten::native::findField(handle, "representation_id");
    if ((tag == nullptr) == (identity == nullptr)) return std::nullopt;
    if (tag != nullptr) {
        if (!tag->is_string()) return std::nullopt;
        const std::string &value = tag->get_ref<const std::string &>();
        if (value.size() > 256 || value.size() < 2 || value.front() != '"'
            || value.back() != '"' || value.find('\0') != std::string::npos
            || value.find('\n') != std::string::npos || value.find('\r') != std::string::npos)
            return std::nullopt;
        representation.etag = value;
    } else {
        if (!identity->is_string()) return std::nullopt;
        const std::string &idStr = identity->get_ref<const std::string &>();
        if (!isValidRepresentationIdentity(idStr)) return std::nullopt;
        representation.identity = idStr;
    }
    representation.mode = StreamRepresentation::Mode::Ranged;
    representation.contentLength = length;
    return representation;
}

bool safeReportText(std::string_view text, std::string_view wireToken)
{
    if (!wireToken.empty() && text.find(wireToken) != std::string_view::npos)
        return false;
    return text.find('\0') == std::string_view::npos && text.find("://") == std::string_view::npos;
}

bool safeReportContextValue(const muzaiten::native::Json &value, int depth, std::string_view wireToken = {})
{
    if (depth > 8) return false;
    if (value.is_string()) return safeReportText(value.get_ref<const std::string &>(), wireToken);
    if (value.is_array()) {
        for (const auto &entry : value)
            if (!safeReportContextValue(entry, depth + 1, wireToken)) return false;
        return true;
    }
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (!safeReportText(it.key(), wireToken)) return false;
            const std::string key = muzaiten::native::toLowerAscii(it.key());
            if (key == "token" || key == "access_token"
                || key == "refresh_token" || key == "password"
                || key == "authorization" || key == "credentials"
                || key == "secret" || key == "url"
                || key == "stream_url") {
                return false;
            }
            if (!safeReportContextValue(it.value(), depth + 1, wireToken)) return false;
        }
        return true;
    }
    return true;
}

bool safePlainText(std::string_view text, std::size_t maxBytes)
{
    return !text.empty() && text.size() <= maxBytes && muzaiten::native::isValidUtf8(text)
        && text.find('\0') == std::string_view::npos && text.find("://") == std::string_view::npos;
}

bool parseArtwork(const muzaiten::native::Json &obj, MediaArtworkRef &out)
{
    using muzaiten::native::Json;
    const Json *refPtr = muzaiten::native::findField(obj, "ref");
    if (refPtr == nullptr || !refPtr->is_string()) return false;
    const std::string &refStr = refPtr->get_ref<const std::string &>();
    if (!safePlainText(refStr, 512)) return false;
    out.ref = refStr;
    if (obj.contains("sha256")) {
        const std::string sha = muzaiten::native::getString(obj, "sha256");
        if (!isLowerHex64(sha)) return false;
        out.sha256 = sha;
    }
    for (const auto &[key, target] : {std::pair{std::string_view("w"), &out.width},
                                      std::pair{std::string_view("h"), &out.height},
                                      std::pair{std::string_view("width"), &out.width},
                                      std::pair{std::string_view("height"), &out.height}}) {
        if (!obj.contains(key)) continue;
        const std::int64_t n = muzaiten::native::getInt64(obj, key, -1);
        if (n <= 0 || n > 32768) return false;
        *target = static_cast<int>(n);
    }
    if (obj.contains("attribution")) {
        const std::string attr = muzaiten::native::getString(obj, "attribution");
        if (!safePlainText(attr, 256)) return false;
        out.attribution = attr;
    }
    if (const Json *provVal = muzaiten::native::findField(obj, "provisional");
        provVal != nullptr && !provVal->is_null()) {
        if (!provVal->is_boolean()) return false;
        out.provisional = provVal->get<bool>();
    }
    return true;
}

std::string purposeName(ResolvePurpose purpose, bool leaseGranted)
{
    switch (purpose) {
    case ResolvePurpose::Play: return "play";
    case ResolvePurpose::PrepareNext: return "prepare-next";
    case ResolvePurpose::Revalidate: return leaseGranted ? "revalidate" : "play";
    case ResolvePurpose::Prefetch: return "prefetch";
    }
    return "play";
}
} // namespace

ExtensionMediaResolver::ExtensionMediaResolver(ExtensionMediaHooks hooks)
    : m_hooks(std::move(hooks)) {}

std::shared_ptr<const ServiceRoutingTable> ExtensionMediaResolver::serviceRouting() const
{
    return m_hooks.serviceRouting ? m_hooks.serviceRouting() : nullptr;
}

std::optional<ServiceRouteResult> ExtensionMediaResolver::trackRoute(
    const Track &track, ServiceRoutingTable::TrackUse use) const
{
    return m_hooks.routeTrack ? std::optional{m_hooks.routeTrack(track, use)} : std::nullopt;
}

std::string ExtensionMediaResolver::playbackWaitReason(const Track &track, const ServiceRouteResult &route) const
{
    return m_hooks.playbackWaitReason ? m_hooks.playbackWaitReason(track, route) : std::string{};
}

std::string ExtensionMediaResolver::routedConnection(const ServiceRouteResult &route) const
{
    return m_hooks.routedConnection ? m_hooks.routedConnection(route) : route.connectionId;
}

std::optional<Track::PersistedDisplayFields> ExtensionMediaResolver::sharedExtensionDisplay(const Track &track) const
{
    if (!m_hooks.sharedExtensionDisplay) return std::nullopt;
    return m_hooks.sharedExtensionDisplay(track);
}

Async::RequestId ExtensionMediaResolver::resolve(const Track &track, ResolvePurpose purpose, Done done)
{
    return resolve(track, purpose, QualityPolicy{}, std::move(done));
}

Async::RequestId ExtensionMediaResolver::resolve(const Track &track, ResolvePurpose purpose,
                                                 const QualityPolicy &policy, Done done, std::uint64_t timingAttempt)
{
    return resolveWithDepth(track, purpose, 0, policy, std::move(done), timingAttempt);
}

Async::RequestId ExtensionMediaResolver::prefetch(const Track &track, int depth,
                                                  const QualityPolicy &policy, Done done)
{
    return resolveWithDepth(track, ResolvePurpose::Prefetch, depth, policy, std::move(done), 0);
}

MediaResolver::PrefetchLimits ExtensionMediaResolver::prefetchLimits(const Track &track) const
{
    const auto route = trackRoute(track);
    const auto ref = MediaRef::fromUri(route ? route->uri : track.path);
    return ref && m_hooks.prefetchLimits ? m_hooks.prefetchLimits(ref->extensionId) : PrefetchLimits{};
}

Async::RequestId ExtensionMediaResolver::resolveWithDepth(const Track &track, ResolvePurpose purpose, int depth,
                                                          const QualityPolicy &policy, Done done, std::uint64_t timingAttempt)
{
    const auto route = trackRoute(track);
    if (route && route->status != ServiceRouteResult::Status::Routed) {
        using Status = ServiceRouteResult::Status;
        const std::string code = route->status == Status::AccountNotSignedIn ? "needs_sign_in"
            : route->status == Status::ChooseAccount ? "choose_account"
            : route->status == Status::ExtensionDisabled ? "extension_disabled"
            : route->status == Status::ConnectionsLoading ? "connections_loading"
            : "invalid_extension_media";
        done({0, 0, Async::Status::Failed, {}, {code, route->message}});
        return 0;
    }
    const auto ref = MediaRef::fromUri(route ? route->uri : track.path);
    const std::string connection = route ? route->connectionId : track.extensionConnectionId;
    if (!ref) {
        done({0, 0, Async::Status::Failed, {}, {"invalid_extension_media", "Invalid extension media identity"}});
        return 0;
    }
    if (route) {
        const auto wait = playbackWaitReason(track, *route);
        if (!wait.empty()) {
            done({0, 0, Async::Status::Failed, {}, {"connections_loading", wait}});
            return 0;
        }
    }
    const std::string &extensionId = ref->extensionId;
    std::string storageError;
    if (purpose != ResolvePurpose::Prefetch && purpose != ResolvePurpose::PrepareNext
        && m_hooks.canAdmitPlayback && !m_hooks.canAdmitPlayback(extensionId, &storageError)) {
        done({0, 0, Async::Status::Failed, {},
              {"storage_unavailable",
               storageError.empty() ? std::string("Extension report storage is unavailable") : storageError}});
        return 0;
    }

    const bool leaseGranted = m_hooks.hasLeaseGrant && m_hooks.hasLeaseGrant(extensionId);
    const bool requiresConn = m_hooks.requiresConnection && m_hooks.requiresConnection(extensionId);
    const bool hasConn = m_hooks.hasConnection
        ? m_hooks.hasConnection(extensionId)
        : (m_hooks.activeConnection && m_hooks.activeConnection(extensionId).has_value());
    if (leaseGranted && requiresConn && !hasConn) {
        done({0, 0, Async::Status::Failed, {},
              {"needs_sign_in", "Extension connection is not active"}});
        return 0;
    }
    if (leaseGranted && track.queueOccurrenceId.empty()) {
        done({0, 0, Async::Status::Failed, {},
              {"invalid_extension_media", "Queue occurrence identity is required for leased playback"}});
        return 0;
    }

    using muzaiten::native::Json;
    Json params{
        {"item", ref->item},
        {"purpose", purposeName(purpose, leaseGranted)},
    };
    if (!connection.empty())
        params["connection"] = connection;
    if (!track.extensionListingId.empty())
        params["listing"] = track.extensionListingId;
    if (!track.queueOccurrenceId.empty())
        params["occurrence"] = track.queueOccurrenceId;
    if (leaseGranted)
        params["policy"] = policy.toJson();
    if (purpose == ResolvePurpose::Prefetch) params["prefetch_depth"] = depth;

    const std::string expectedOccurrence = track.queueOccurrenceId;
    const std::string listingId = track.extensionListingId;
    return m_hooks.request(extensionId, "media.resolve", std::move(params),
                           [this, extensionId, expectedOccurrence, listingId, path = ref->toUri(), account = connection,
                            requiresConn, leaseGranted, purpose, policy,
                            done = std::move(done)](Async::Result<Json> reply) mutable {
        Async::Result<PlayableSource> result;
        result.request = reply.request;
        result.status = reply.status;
        result.error = reply.error;
        if (reply.ok()) {
            const Json &body = *reply.value;
            const Json *handlePtr = muzaiten::native::getObject(body, "handle");
            const Json handle = handlePtr != nullptr ? *handlePtr : muzaiten::native::getObjectOrEmpty(body, "delivery");
            const Json delivery = muzaiten::native::getObjectOrEmpty(body, "delivery");
            const std::string deliveryKind = !muzaiten::native::getString(delivery, "kind").empty()
                ? muzaiten::native::getString(delivery, "kind")
                : muzaiten::native::getString(handle, "delivery_kind");
            const std::string rawText = muzaiten::native::getString(handle, "url");
            auto parsedUrl = muzaiten::native::parseUrl(rawText);
            std::string url = parsedUrl ? parsedUrl->toString() : std::string{};
            const Json *contextPtr = muzaiten::native::findField(handle, "report_context");
            if (contextPtr == nullptr) contextPtr = muzaiten::native::findField(body, "report_context");
            const bool contextIsObject = contextPtr != nullptr && contextPtr->is_object();
            const Json context = contextIsObject ? *contextPtr : Json::object();
            const auto representation = parseRepresentation(handle);

            std::int64_t expiry = muzaiten::native::getInt64(handle, "expires_at_ms", 0);
            if (expiry <= 0) {
                if (const Json *leaseObj = muzaiten::native::getObject(body, "lease"); leaseObj != nullptr) {
                    expiry = muzaiten::native::getInt64(*leaseObj, "expires_at_ms", 0);
                    if (expiry <= 0) {
                        const std::int64_t ttl = muzaiten::native::getInt64(*leaseObj, "ttl_ms", 0);
                        if (ttl > 0 && ttl <= 86400000LL) expiry = currentWallMs() + ttl;
                    }
                }
            }
            if (expiry <= 0) {
                const std::int64_t ttl = muzaiten::native::getInt64(handle, "ttl_ms", 0);
                if (ttl > 0 && ttl <= 86400000LL) expiry = currentWallMs() + ttl;
            }

            if (parsedUrl && parsedUrl->scheme == "http"
                && muzaiten::native::toLowerAscii(parsedUrl->host) == "localhost") {
                parsedUrl->host = "127.0.0.1";
                parsedUrl->ipv6Host = false;
                url = parsedUrl->toString();
            }
            const bool loopback = parsedUrl && muzaiten::native::isLoopbackIp(parsedUrl->host);
            const auto localPathOpt = (parsedUrl && parsedUrl->isLocalFile())
                ? muzaiten::native::localPathFromFileUrlFlexible(rawText)
                : std::nullopt;
            const std::string localPath = localPathOpt.value_or(std::string{});
            const bool localAllowed = parsedUrl && parsedUrl->isLocalFile() && localPathOpt.has_value()
                && isAbsoluteLocalPath(localPath)
                && (parsedUrl->host.empty() || muzaiten::native::toLowerAscii(parsedUrl->host) == "localhost")
                && m_hooks.allowedLocalRoots
                && confinedRegularLocalFile(localPath, m_hooks.allowedLocalRoots(extensionId));
            const bool allowed = parsedUrl && (parsedUrl->scheme == "https"
                || (parsedUrl->scheme == "http" && loopback)
                || localAllowed);
            const bool kindOk = deliveryKind.empty() || deliveryKind == "direct"
                || (deliveryKind == "loopback-gateway" && loopback
                    && parsedUrl && parsedUrl->scheme == "http");

            const std::int64_t nowMs = currentWallMs();
            const bool basicValid = parsedUrl.has_value() && !rawText.empty() && rawText.size() <= 16384
                && allowed && kindOk && parsedUrl->userInfo.empty()
                && parsedUrl->authority.find('@') == std::string::npos
                && !((parsedUrl->scheme == "https" || parsedUrl->scheme == "http") && parsedUrl->host.empty())
                && expiry > nowMs + kLeaseSafetyMarginMs
                && contextIsObject
                && muzaiten::native::dumpJson(context).size() <= 4096
                && safeReportContextValue(context, 0);

            // Parse per-track actual rendition strictly from track-level rendition/format
            // fields. Album-level advertised quality never supplies a track entitlement.
            bool renditionValid = true;
            MediaRendition actualRendition;
            std::optional<bool> renditionVerified;
            if (const Json *rendPtr = muzaiten::native::findField(body, "rendition"); rendPtr != nullptr) {
                if (!rendPtr->is_object()) {
                    renditionValid = false;
                } else {
                    const Json &rObj = *rendPtr;
                    if (const Json *verified = muzaiten::native::findField(rObj, "verified"); verified != nullptr) {
                        if (verified->is_boolean()) renditionVerified = verified->get<bool>();
                        else renditionValid = false;
                    }
                    if (const Json *actual = muzaiten::native::findField(rObj, "actual"); actual != nullptr) {
                        if (!actual->is_object()) renditionValid = false;
                        else if (const auto parsed = MediaRendition::fromJson(*actual))
                            actualRendition = *parsed;
                        else renditionValid = false;
                    }
                }
            }
            if (renditionValid) {
                if (const Json *fmt = muzaiten::native::findField(handle, "format"); fmt != nullptr) {
                    if (!fmt->is_object()) renditionValid = false;
                    else if (const auto parsed = MediaRendition::fromJson(*fmt)) {
                        if (actualRendition.isEmpty()) actualRendition = *parsed;
                    } else renditionValid = false;
                }
            }

            // Optional artwork ref and plain-text source attribution (non-secret, no URLs).
            bool metaValid = true;
            MediaArtworkRef artworkRef;
            if ((body.is_object() && body.contains("artwork")) || (handle.is_object() && handle.contains("artwork"))) {
                const Json *artVal = muzaiten::native::findField(body, "artwork");
                if (artVal == nullptr) artVal = muzaiten::native::findField(handle, "artwork");
                if (artVal == nullptr || !artVal->is_object() || !parseArtwork(*artVal, artworkRef)) metaValid = false;
            }
            std::string sourceAttribution = artworkRef.attribution;
            if (body.is_object() && body.contains("source_attribution")) {
                const std::string attr = muzaiten::native::getString(body, "source_attribution");
                if (!safePlainText(attr, 256)) metaValid = false;
                else sourceAttribution = attr;
            }
            ResolvedTrackMetadata resolvedMeta;
            const std::int64_t topDurationMs = muzaiten::native::getInt64(body, "duration_ms", 0);
            if (topDurationMs > 0 && topDurationMs <= 86400000LL) {
                resolvedMeta.durationMs = topDurationMs;
            }
            if (const Json *mPtr = muzaiten::native::getObject(body, "metadata"); mPtr != nullptr) {
                const Json &m = *mPtr;
                const auto readTextField = [&](std::string_view key, std::string &out, std::size_t maxLen = 512) {
                    const Json *v = muzaiten::native::findField(m, key);
                    if (v == nullptr || !v->is_string()) return;
                    const std::string val = muzaiten::native::trimUnicode(v->get_ref<const std::string &>());
                    if (!val.empty() && safePlainText(val, maxLen)) out = val;
                };
                readTextField("title", resolvedMeta.title);
                readTextField("artist", resolvedMeta.artist);
                readTextField("album", resolvedMeta.album);
                readTextField("album_artist", resolvedMeta.albumArtist);
                readTextField("date", resolvedMeta.date, 32);
                if (resolvedMeta.date.empty()) {
                    readTextField("released", resolvedMeta.date, 32);
                }
                readTextField("isrc", resolvedMeta.isrc, 32);
                std::string like;
                readTextField("like_status", like, 32);
                like = muzaiten::native::toLowerAscii(like);
                if (like == "like" || like == "dislike" || like == "indifferent") {
                    resolvedMeta.likeStatus = like;
                }
                readTextField("album_key", resolvedMeta.albumKey, 512);
                readTextField("artist_key", resolvedMeta.artistKey, 512);
                const std::int64_t metaDur = muzaiten::native::getInt64(m, "duration_ms", 0);
                if (metaDur > 0 && metaDur <= 86400000LL) resolvedMeta.durationMs = metaDur;
                const int tn = muzaiten::native::getInt(m, "track_number", 0);
                if (tn > 0 && tn <= 9999) resolvedMeta.trackNumber = tn;
                const int dn = muzaiten::native::getInt(m, "disc_number", 0);
                if (dn > 0 && dn <= 999) resolvedMeta.discNumber = dn;
            }

            // Extract lease token and verify occurrence echo when lease is granted.
            std::string leaseId;
            bool leaseValid = true;
            if (leaseGranted) {
                if (!expectedOccurrence.empty()
                    && muzaiten::native::getString(body, "occurrence") != expectedOccurrence) {
                    leaseValid = false;
                }
                leaseId = extensionLeaseToken(body);
                if (leaseId.empty()) leaseValid = false;
            }

            const auto echoedConn = ExtensionConnectionRef::read(body);
            const auto currentConn = m_hooks.activeConnection ? m_hooks.activeConnection(extensionId) : std::nullopt;
            const auto currentGen = m_hooks.processGeneration ? m_hooks.processGeneration(extensionId) : std::uint64_t(0);
            const bool scopeValid = (!requiresConn || (echoedConn && echoedConn == currentConn))
                && (account.empty() || (echoedConn && echoedConn->id == account));
            const auto &effectiveConn = echoedConn;

            // Bind any allocated helper lease token to the original request's scope so
            // rejected responses (including missing or mismatched occurrence echoes) still
            // release the helper allocation without granting playback permission.
            const bool canBindReleaseScope = !requiresConn
                || (currentConn.has_value() && (!echoedConn.has_value() || echoedConn == currentConn));
            const auto releaseConn = requiresConn ? (echoedConn ? echoedConn : currentConn) : std::nullopt;
            MediaLease allocatedLease;
            if (leaseGranted && !leaseId.empty() && canBindReleaseScope) {
                allocatedLease.extensionId = extensionId;
                allocatedLease.leaseId = leaseId;
                allocatedLease.occurrenceId = expectedOccurrence;
                if (releaseConn) {
                    allocatedLease.connectionId = releaseConn->id;
                    allocatedLease.connectionGeneration = releaseConn->generation;
                }
                allocatedLease.processGeneration = currentGen;
                allocatedLease.expiresAtMs = expiry;
                allocatedLease.speculative = purpose != ResolvePurpose::Play && purpose != ResolvePurpose::Revalidate;
            }

            const bool tokenIsPrivate = leaseId.empty() || (safeReportContextValue(context, 0, leaseId)
                && actualRendition.codec != leaseId);
            if (!scopeValid || !basicValid || !representation || !renditionValid || !metaValid || !leaseValid || !tokenIsPrivate) {
                if (allocatedLease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(allocatedLease);
                result.status = Async::Status::Failed;
                result.error = {scopeValid ? "invalid_media_handle" : "stale_connection",
                                "Extension returned an invalid or expired media handle"};
            } else if (policy.mode == QualityPolicy::Mode::Strict
                       && (renditionVerified == false || actualRendition.isEmpty()
                           || !actualRendition.satisfiesStrict(policy.requested))) {
                // Host-side strict policy enforcement: never accept a lower or mismatched
                // per-track rendition even if the helper ignored the policy.
                if (allocatedLease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(allocatedLease);
                result.status = Async::Status::Failed;
                result.error = {"rendition_unavailable",
                                renditionVerified == false ? "Track rendition is unverified"
                                                           : "Requested track rendition is unavailable"};
            } else if (allocatedLease.valid() && m_hooks.registerLease && !m_hooks.registerLease(allocatedLease)) {
                if (m_hooks.releaseLease) m_hooks.releaseLease(allocatedLease);
                result.status = Async::Status::Failed;
                result.error = {"lease_unavailable",
                                "Extension playback lease could not be registered"};
            } else {
                PlayableSource source;
                source.url = url;
                source.expiresAtMs = expiry;
                source.reportContext = context;
                source.local = false;
                source.lease = std::move(allocatedLease);
                source.extensionId = extensionId;
                source.processGeneration = currentGen;
                source.requestedRendition = policy.requested;
                source.actualRendition = actualRendition;
                source.renditionVerified = renditionVerified;
                source.deliveryKind = deliveryKind;
                source.representation = *representation;
                source.artwork = std::move(artworkRef);
                source.sourceAttribution = std::move(sourceAttribution);
                source.metadata = std::move(resolvedMeta);
                source.listingId = listingId;
                source.mediaPath = path;
                source.queueOccurrenceId = expectedOccurrence;
                if (effectiveConn) {
                    source.connectionId = effectiveConn->id;
                    source.connectionGeneration = effectiveConn->generation;
                }
                result.value = std::move(source);
            }
        }
        done(std::move(result));
    }, timingAttempt);
}

bool ExtensionMediaResolver::requiresPlaybackAdmission(const Track &track) const
{
    return m_hooks.requiresPlaybackAdmission && m_hooks.requiresPlaybackAdmission(track);
}

void ExtensionMediaResolver::admitPlayback(const PlaybackSessionEvent &event, AdmissionDone done)
{
    m_hooks.admitPlayback(event, std::move(done));
}

bool ExtensionMediaResolver::sourceIsCurrent(const PlayableSource &source) const
{
    return !m_hooks.sourceIsCurrent || m_hooks.sourceIsCurrent(source);
}

void ExtensionMediaResolver::cancel(Async::RequestId request)
{
    if (m_hooks.cancel) m_hooks.cancel(request);
}

Async::RequestId ExtensionMediaResolver::checkLease(const MediaLease &lease, CheckDone done)
{
    if (m_hooks.checkLease) return m_hooks.checkLease(lease, std::move(done));
    if (done) done({0, 0, Async::Status::Failed, {}, {"lease_unavailable", "Lease check is unavailable"}});
    return 0;
}

bool ExtensionMediaResolver::promoteSource(PlayableSource &source)
{
    if (!sourceIsCurrent(source) || !m_hooks.promoteSource || !m_hooks.promoteSource(source)) return false;
    source.lease.speculative = false;
    return true;
}

void ExtensionMediaResolver::releaseLease(const MediaLease &lease)
{
    if (lease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(lease);
}

std::optional<std::uint64_t> ExtensionMediaResolver::beginRead(const PlayableSource &source, bool speculative)
{
    return m_hooks.beginRead ? m_hooks.beginRead(source, speculative) : std::nullopt;
}

void ExtensionMediaResolver::endRead(const std::string &extensionId, std::uint64_t reservation)
{
    if (m_hooks.endRead) m_hooks.endRead(extensionId, reservation);
}

void ExtensionMediaResolver::setLeaseInvalidatedCallback(LeaseInvalidated callback)
{
    m_invalidated = std::move(callback);
}

void ExtensionMediaResolver::notifyLeaseInvalidated(const std::string &extensionId, const std::string &connectionId,
                                                    const std::string &leaseId, const std::string &reason)
{
    if (m_invalidated) m_invalidated(extensionId, connectionId, leaseId, reason);
}

void ExtensionMediaResolver::setSourceReadinessChangedCallback(SourceReadinessChanged callback)
{
    m_sourceReadinessChanged = std::move(callback);
}

void ExtensionMediaResolver::notifySourceReadinessChanged(const std::string &extensionId, const std::string &connectionId,
                                                          bool ready, const std::string &code, const std::string &reason)
{
    if (m_sourceReadinessChanged) m_sourceReadinessChanged(extensionId, connectionId, ready, code, reason);
}
