#include "extensions/ExtensionMediaResolver.h"
#include "core/MediaRef.h"
#include "native/NetAddr.h"
#include "native/Url.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <chrono>
#include <filesystem>
#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/openat2.h>
#include <sys/syscall.h>
#endif
#endif

namespace {
constexpr qint64 kLeaseSafetyMarginMs = 30000;

qint64 currentWallMs() noexcept
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool isAbsoluteLocalPath(const QString &p) noexcept
{
    return !p.isEmpty() && p.startsWith(QLatin1Char('/'));
}

bool isValidRepresentationIdentity(QStringView s) noexcept
{
    if (s.isEmpty() || s.size() > 128) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        const bool ok = (u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z')
            || (u >= u'0' && u <= u'9') || u == u'.' || u == u'_' || u == u'~' || u == u'-';
        if (!ok) return false;
    }
    return true;
}

bool isLowerHex64(QStringView s) noexcept
{
    if (s.size() != 64) return false;
    for (const QChar c : s) {
        const char16_t u = c.unicode();
        if (!((u >= u'0' && u <= u'9') || (u >= u'a' && u <= u'f'))) return false;
    }
    return true;
}

bool confinedRegularLocalFile(const QString &localPath, const QStringList &allowedRoots)
{
    if (localPath.isEmpty() || !isAbsoluteLocalPath(localPath) || allowedRoots.isEmpty())
        return false;
    std::error_code ec;
    const auto targetPath = std::filesystem::path(localPath.toStdString());
    const auto canonicalTarget = std::filesystem::canonical(targetPath, ec);
    if (ec) return false;
    for (const QString &root : allowedRoots) {
        if (root.isEmpty()) continue;
        std::error_code rootEc;
        const auto canonicalRoot = std::filesystem::canonical(
            std::filesystem::path(root.toStdString()), rootEc);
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

std::optional<StreamRepresentation> parseRepresentation(const QJsonObject &handle)
{
    StreamRepresentation representation;
    const auto mode = handle.value(QStringLiteral("stream_mode"));
    if (mode.isUndefined() || mode == QJsonValue(QStringLiteral("sequential"))) {
        if (handle.contains(QStringLiteral("content_length")) || handle.contains(QStringLiteral("etag"))
            || handle.contains(QStringLiteral("representation_id"))) return std::nullopt;
        return representation;
    }
    if (mode != QJsonValue(QStringLiteral("ranged"))) return std::nullopt;
    qint64 length = 0;
    if (!extensionPositiveInteger(handle.value(QStringLiteral("content_length")), length)) return std::nullopt;
    const auto tag = handle.value(QStringLiteral("etag"));
    const auto identity = handle.value(QStringLiteral("representation_id"));
    if (tag.isUndefined() == identity.isUndefined()) return std::nullopt;
    if (!tag.isUndefined()) {
        if (!tag.isString()) return std::nullopt;
        const QString value = tag.toString();
        if (value.toUtf8().size() > 256 || value.size() < 2 || !value.startsWith(QLatin1Char('"'))
            || !value.endsWith(QLatin1Char('"')) || value.contains(QChar::Null)
            || value.contains(QLatin1Char('\n')) || value.contains(QLatin1Char('\r')))
            return std::nullopt;
        representation.etag = value;
    } else {
        if (!identity.isString()) return std::nullopt;
        if (!isValidRepresentationIdentity(identity.toString())) return std::nullopt;
        representation.identity = identity.toString();
    }
    representation.mode = StreamRepresentation::Mode::Ranged;
    representation.contentLength = length;
    return representation;
}

bool safeReportText(const QString &text, const QString &wireToken)
{
    if (!wireToken.isEmpty() && text.contains(wireToken))
        return false;
    return !text.contains(QChar::Null) && !text.contains(QStringLiteral("://"));
}

bool safeReportContextValue(const QJsonValue &value, int depth, const QString &wireToken = {})
{
    if (depth > 8) return false;
    if (value.isString()) return safeReportText(value.toString(), wireToken);
    if (value.isArray()) {
        for (const auto &entry : value.toArray())
            if (!safeReportContextValue(entry, depth + 1, wireToken)) return false;
        return true;
    }
    if (value.isObject()) {
        const auto obj = value.toObject();
        for (auto it = obj.begin(); it != obj.end(); ++it) {
            if (!safeReportText(it.key(), wireToken)) return false;
            const QString key = it.key().toLower();
            if (key == QStringLiteral("token") || key == QStringLiteral("access_token")
                || key == QStringLiteral("refresh_token") || key == QStringLiteral("password")
                || key == QStringLiteral("authorization") || key == QStringLiteral("credentials")
                || key == QStringLiteral("secret") || key == QStringLiteral("url")
                || key == QStringLiteral("stream_url")) {
                return false;
            }
            if (!safeReportContextValue(it.value(), depth + 1, wireToken)) return false;
        }
        return true;
    }
    return true;
}

bool safePlainText(const QString &text, qsizetype maxBytes)
{
    return !text.isEmpty() && text.toUtf8().size() <= maxBytes && text.isValidUtf16()
        && !text.contains(QChar::Null) && !text.contains(QStringLiteral("://"));
}

bool parseArtwork(const QJsonObject &obj, MediaArtworkRef &out)
{
    if (!obj.contains(QStringLiteral("ref")) || !obj.value(QStringLiteral("ref")).isString()) return false;
    out.ref = obj.value(QStringLiteral("ref")).toString();
    if (!safePlainText(out.ref, 512)) return false;
    if (obj.contains(QStringLiteral("sha256"))) {
        const QString sha = obj.value(QStringLiteral("sha256")).toString();
        if (!isLowerHex64(sha)) return false;
        out.sha256 = sha;
    }
    for (const auto &[key, target] : {std::pair{QStringLiteral("w"), &out.width},
                                      std::pair{QStringLiteral("h"), &out.height},
                                      std::pair{QStringLiteral("width"), &out.width},
                                      std::pair{QStringLiteral("height"), &out.height}}) {
        if (!obj.contains(key)) continue;
        const qint64 n = obj.value(key).toInteger(-1);
        if (n <= 0 || n > 32768) return false;
        *target = static_cast<int>(n);
    }
    if (obj.contains(QStringLiteral("attribution"))) {
        const QString attr = obj.value(QStringLiteral("attribution")).toString();
        if (!safePlainText(attr, 256)) return false;
        out.attribution = attr;
    }
    if (const auto provVal = obj.value(QStringLiteral("provisional"));
        !provVal.isUndefined() && !provVal.isNull()) {
        if (!provVal.isBool()) return false;
        out.provisional = provVal.toBool();
    }
    return true;
}

QString purposeName(ResolvePurpose purpose, bool leaseGranted)
{
    switch (purpose) {
    case ResolvePurpose::Play: return QStringLiteral("play");
    case ResolvePurpose::PrepareNext: return QStringLiteral("prepare-next");
    case ResolvePurpose::Revalidate: return leaseGranted ? QStringLiteral("revalidate") : QStringLiteral("play");
    case ResolvePurpose::Prefetch: return QStringLiteral("prefetch");
    }
    return QStringLiteral("play");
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

QString ExtensionMediaResolver::playbackWaitReason(const Track &track, const ServiceRouteResult &route) const
{
    return m_hooks.playbackWaitReason ? m_hooks.playbackWaitReason(track, route) : QString{};
}

QString ExtensionMediaResolver::routedConnection(const ServiceRouteResult &route) const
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
                                                 const QualityPolicy &policy, Done done, quint64 timingAttempt)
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
                                                          const QualityPolicy &policy, Done done, quint64 timingAttempt)
{
    const auto route = trackRoute(track);
    if (route && route->status != ServiceRouteResult::Status::Routed) {
        using Status = ServiceRouteResult::Status;
        const auto code = route->status == Status::AccountNotSignedIn ? QStringLiteral("needs_sign_in")
            : route->status == Status::ChooseAccount ? QStringLiteral("choose_account")
            : route->status == Status::ExtensionDisabled ? QStringLiteral("extension_disabled")
            : route->status == Status::ConnectionsLoading ? QStringLiteral("connections_loading")
            : QStringLiteral("invalid_extension_media");
        done({0, 0, Async::Status::Failed, {}, {code, route->message}});
        return 0;
    }
    const auto ref = MediaRef::fromUri(route ? route->uri : track.path);
    const QString connection = route ? route->connectionId : track.extensionConnectionId;
    if (!ref) {
        done({0, 0, Async::Status::Failed, {}, {QStringLiteral("invalid_extension_media"), QStringLiteral("Invalid extension media identity")}});
        return 0;
    }
    if (route) {
        const auto wait = playbackWaitReason(track, *route);
        if (!wait.isEmpty()) {
            done({0, 0, Async::Status::Failed, {}, {QStringLiteral("connections_loading"), wait}});
            return 0;
        }
    }
    QString storageError;
    if (purpose != ResolvePurpose::Prefetch && purpose != ResolvePurpose::PrepareNext
        && m_hooks.canAdmitPlayback && !m_hooks.canAdmitPlayback(ref->extensionId, &storageError)) {
        done({0, 0, Async::Status::Failed, {},
              {QStringLiteral("storage_unavailable"),
               storageError.isEmpty() ? QStringLiteral("Extension report storage is unavailable") : storageError}});
        return 0;
    }

    const bool leaseGranted = m_hooks.hasLeaseGrant && m_hooks.hasLeaseGrant(ref->extensionId);
    const bool requiresConn = m_hooks.requiresConnection && m_hooks.requiresConnection(ref->extensionId);
    const bool hasConn = m_hooks.hasConnection
        ? m_hooks.hasConnection(ref->extensionId)
        : (m_hooks.activeConnection && m_hooks.activeConnection(ref->extensionId).has_value());
    if (leaseGranted && requiresConn && !hasConn) {
        done({0, 0, Async::Status::Failed, {},
              {QStringLiteral("needs_sign_in"), QStringLiteral("Extension connection is not active")}});
        return 0;
    }
    if (leaseGranted && track.queueOccurrenceId.isEmpty()) {
        done({0, 0, Async::Status::Failed, {},
              {QStringLiteral("invalid_extension_media"), QStringLiteral("Queue occurrence identity is required for leased playback")}});
        return 0;
    }

    QJsonObject params{
        {QStringLiteral("item"), ref->item},
        {QStringLiteral("purpose"), purposeName(purpose, leaseGranted)},
    };
    if (!connection.isEmpty())
        params.insert(QStringLiteral("connection"), connection);
    if (!track.extensionListingId.isEmpty())
        params.insert(QStringLiteral("listing"), track.extensionListingId);
    if (!track.queueOccurrenceId.isEmpty())
        params.insert(QStringLiteral("occurrence"), track.queueOccurrenceId);
    if (leaseGranted)
        params.insert(QStringLiteral("policy"), policy.toJson());
    if (purpose == ResolvePurpose::Prefetch) params.insert(QStringLiteral("prefetch_depth"), depth);

    const QString extensionId = ref->extensionId;
    const QString expectedOccurrence = track.queueOccurrenceId;
    const QString listingId = track.extensionListingId;
    return m_hooks.request(extensionId, QStringLiteral("media.resolve"), std::move(params),
                           [this, extensionId, expectedOccurrence, listingId, path = ref->toUri(), account = connection,
                            requiresConn, leaseGranted, purpose, policy,
                            done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
        Async::Result<PlayableSource> result;
        result.request = reply.request;
        result.status = reply.status;
        result.error = reply.error;
        if (reply.ok()) {
            const auto &body = *reply.value;
            const auto handle = body.contains(QStringLiteral("handle")) && body.value(QStringLiteral("handle")).isObject()
                ? body.value(QStringLiteral("handle")).toObject()
                : body.value(QStringLiteral("delivery")).toObject();
            const auto delivery = body.value(QStringLiteral("delivery")).toObject();
            const QString deliveryKind = !delivery.value(QStringLiteral("kind")).toString().isEmpty()
                ? delivery.value(QStringLiteral("kind")).toString()
                : handle.value(QStringLiteral("delivery_kind")).toString();
            const QString text = handle.value(QStringLiteral("url")).toString();
            const std::string rawText = text.toStdString();
            auto parsedUrl = muzaiten::native::parseUrl(rawText);
            QString url = parsedUrl ? QString::fromStdString(parsedUrl->toString()) : QString();
            const auto contextVal = handle.contains(QStringLiteral("report_context"))
                ? handle.value(QStringLiteral("report_context"))
                : body.value(QStringLiteral("report_context"));
            const auto context = contextVal.toObject();
            const auto representation = parseRepresentation(handle);

            qint64 expiry = handle.value(QStringLiteral("expires_at_ms")).toInteger(0);
            if (expiry <= 0 && body.value(QStringLiteral("lease")).isObject()) {
                const auto leaseObj = body.value(QStringLiteral("lease")).toObject();
                expiry = leaseObj.value(QStringLiteral("expires_at_ms")).toInteger(0);
                if (expiry <= 0) {
                    const qint64 ttl = leaseObj.value(QStringLiteral("ttl_ms")).toInteger(0);
                    if (ttl > 0 && ttl <= 86400000LL) expiry = currentWallMs() + ttl;
                }
            }
            if (expiry <= 0) {
                const qint64 ttl = handle.value(QStringLiteral("ttl_ms")).toInteger(0);
                if (ttl > 0 && ttl <= 86400000LL) expiry = currentWallMs() + ttl;
            }

            if (parsedUrl && parsedUrl->scheme == "http"
                && muzaiten::native::toLowerAscii(parsedUrl->host) == "localhost") {
                parsedUrl->host = "127.0.0.1";
                parsedUrl->ipv6Host = false;
                url = QString::fromStdString(parsedUrl->toString());
            }
            const bool loopback = parsedUrl && muzaiten::native::isLoopbackIp(parsedUrl->host);
            const auto localPathOpt = (parsedUrl && parsedUrl->isLocalFile())
                ? muzaiten::native::localPathFromFileUrlFlexible(rawText)
                : std::nullopt;
            const QString localPath = localPathOpt ? QString::fromStdString(*localPathOpt) : QString();
            const bool localAllowed = parsedUrl && parsedUrl->isLocalFile() && localPathOpt.has_value()
                && isAbsoluteLocalPath(localPath)
                && (parsedUrl->host.empty() || muzaiten::native::toLowerAscii(parsedUrl->host) == "localhost")
                && m_hooks.allowedLocalRoots
                && confinedRegularLocalFile(localPath, m_hooks.allowedLocalRoots(extensionId));
            const bool allowed = parsedUrl && (parsedUrl->scheme == "https"
                || (parsedUrl->scheme == "http" && loopback)
                || localAllowed);
            const bool kindOk = deliveryKind.isEmpty() || deliveryKind == QStringLiteral("direct")
                || (deliveryKind == QStringLiteral("loopback-gateway") && loopback
                    && parsedUrl && parsedUrl->scheme == "http");

            const qint64 nowMs = currentWallMs();
            const bool basicValid = parsedUrl.has_value() && !text.isEmpty() && rawText.size() <= 16384
                && allowed && kindOk && parsedUrl->userInfo.empty()
                && parsedUrl->authority.find('@') == std::string::npos
                && !((parsedUrl->scheme == "https" || parsedUrl->scheme == "http") && parsedUrl->host.empty())
                && expiry > nowMs + kLeaseSafetyMarginMs
                && contextVal.isObject()
                && QJsonDocument(context).toJson(QJsonDocument::Compact).size() <= 4096
                && safeReportContextValue(context, 0);

            // Parse per-track actual rendition strictly from track-level rendition/format
            // fields. Album-level advertised quality never supplies a track entitlement.
            bool renditionValid = true;
            MediaRendition actualRendition;
            std::optional<bool> renditionVerified;
            if (body.contains(QStringLiteral("rendition"))) {
                if (!body.value(QStringLiteral("rendition")).isObject()) {
                    renditionValid = false;
                } else {
                    const auto rObj = body.value(QStringLiteral("rendition")).toObject();
                    const auto verified = rObj.value(QStringLiteral("verified"));
                    if (verified.isBool()) renditionVerified = verified.toBool();
                    else if (!verified.isUndefined()) renditionValid = false;
                    if (rObj.contains(QStringLiteral("actual"))) {
                        if (!rObj.value(QStringLiteral("actual")).isObject()) renditionValid = false;
                        else if (const auto parsed = MediaRendition::fromJson(rObj.value(QStringLiteral("actual")).toObject()))
                            actualRendition = *parsed;
                        else renditionValid = false;
                    }
                }
            }
            if (renditionValid && handle.contains(QStringLiteral("format"))) {
                if (!handle.value(QStringLiteral("format")).isObject()) renditionValid = false;
                else if (const auto parsed = MediaRendition::fromJson(handle.value(QStringLiteral("format")).toObject())) {
                    if (actualRendition.isEmpty()) actualRendition = *parsed;
                } else renditionValid = false;
            }

            // Optional artwork ref and plain-text source attribution (non-secret, no URLs).
            bool metaValid = true;
            MediaArtworkRef artworkRef;
            if (body.contains(QStringLiteral("artwork")) || handle.contains(QStringLiteral("artwork"))) {
                const auto artVal = body.contains(QStringLiteral("artwork"))
                    ? body.value(QStringLiteral("artwork")) : handle.value(QStringLiteral("artwork"));
                if (!artVal.isObject() || !parseArtwork(artVal.toObject(), artworkRef)) metaValid = false;
            }
            QString sourceAttribution = artworkRef.attribution;
            if (body.contains(QStringLiteral("source_attribution"))) {
                const QString attr = body.value(QStringLiteral("source_attribution")).toString();
                if (!safePlainText(attr, 256)) metaValid = false;
                else sourceAttribution = attr;
            }
            ResolvedTrackMetadata resolvedMeta;
            const qint64 topDurationMs = body.value(QStringLiteral("duration_ms")).toInteger(0);
            if (topDurationMs > 0 && topDurationMs <= 86400000LL) {
                resolvedMeta.durationMs = topDurationMs;
            }
            if (body.contains(QStringLiteral("metadata")) && body.value(QStringLiteral("metadata")).isObject()) {
                const auto m = body.value(QStringLiteral("metadata")).toObject();
                const auto readTextField = [&](const QString &key, QString &out, qsizetype maxLen = 512) {
                    if (!m.contains(key) || !m.value(key).isString()) return;
                    const QString val = m.value(key).toString().trimmed();
                    if (!val.isEmpty() && safePlainText(val, maxLen)) out = val;
                };
                readTextField(QStringLiteral("title"), resolvedMeta.title);
                readTextField(QStringLiteral("artist"), resolvedMeta.artist);
                readTextField(QStringLiteral("album"), resolvedMeta.album);
                readTextField(QStringLiteral("album_artist"), resolvedMeta.albumArtist);
                readTextField(QStringLiteral("date"), resolvedMeta.date, 32);
                if (resolvedMeta.date.isEmpty()) {
                    readTextField(QStringLiteral("released"), resolvedMeta.date, 32);
                }
                readTextField(QStringLiteral("isrc"), resolvedMeta.isrc, 32);
                QString like;
                readTextField(QStringLiteral("like_status"), like, 32);
                like = like.toLower();
                if (like == QLatin1String("like") || like == QLatin1String("dislike")
                    || like == QLatin1String("indifferent")) {
                    resolvedMeta.likeStatus = like;
                }
                readTextField(QStringLiteral("album_key"), resolvedMeta.albumKey, 512);
                readTextField(QStringLiteral("artist_key"), resolvedMeta.artistKey, 512);
                const qint64 metaDur = m.value(QStringLiteral("duration_ms")).toInteger(0);
                if (metaDur > 0 && metaDur <= 86400000LL) resolvedMeta.durationMs = metaDur;
                const int tn = m.value(QStringLiteral("track_number")).toInt(0);
                if (tn > 0 && tn <= 9999) resolvedMeta.trackNumber = tn;
                const int dn = m.value(QStringLiteral("disc_number")).toInt(0);
                if (dn > 0 && dn <= 999) resolvedMeta.discNumber = dn;
            }

            // Extract lease token and verify occurrence echo when lease is granted.
            QString leaseId;
            bool leaseValid = true;
            if (leaseGranted) {
                if (!expectedOccurrence.isEmpty()
                    && body.value(QStringLiteral("occurrence")).toString() != expectedOccurrence) {
                    leaseValid = false;
                }
                leaseId = extensionLeaseToken(body);
                if (leaseId.isEmpty()) leaseValid = false;
            }

            const auto echoedConn = ExtensionConnectionRef::read(body);
            const auto currentConn = m_hooks.activeConnection ? m_hooks.activeConnection(extensionId) : std::nullopt;
            const auto currentGen = m_hooks.processGeneration ? m_hooks.processGeneration(extensionId) : quint64(0);
            const bool scopeValid = (!requiresConn || (echoedConn && echoedConn == currentConn))
                && (account.isEmpty() || (echoedConn && echoedConn->id == account));
            const auto &effectiveConn = echoedConn;

            // Bind any allocated helper lease token to the original request's scope so
            // rejected responses (including missing or mismatched occurrence echoes) still
            // release the helper allocation without granting playback permission.
            const bool canBindReleaseScope = !requiresConn
                || (currentConn.has_value() && (!echoedConn.has_value() || echoedConn == currentConn));
            const auto releaseConn = requiresConn ? (echoedConn ? echoedConn : currentConn) : std::nullopt;
            MediaLease allocatedLease;
            if (leaseGranted && !leaseId.isEmpty() && canBindReleaseScope) {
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

            const bool tokenIsPrivate = leaseId.isEmpty() || (safeReportContextValue(context, 0, leaseId)
                && actualRendition.codec != leaseId);
            if (!scopeValid || !basicValid || !representation || !renditionValid || !metaValid || !leaseValid || !tokenIsPrivate) {
                if (allocatedLease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(allocatedLease);
                result.status = Async::Status::Failed;
                result.error = {scopeValid ? QStringLiteral("invalid_media_handle") : QStringLiteral("stale_connection"),
                                QStringLiteral("Extension returned an invalid or expired media handle")};
            } else if (policy.mode == QualityPolicy::Mode::Strict
                       && (renditionVerified == false || actualRendition.isEmpty()
                           || !actualRendition.satisfiesStrict(policy.requested))) {
                // Host-side strict policy enforcement: never accept a lower or mismatched
                // per-track rendition even if the helper ignored the policy.
                if (allocatedLease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(allocatedLease);
                result.status = Async::Status::Failed;
                result.error = {QStringLiteral("rendition_unavailable"),
                                renditionVerified == false ? QStringLiteral("Track rendition is unverified")
                                                           : QStringLiteral("Requested track rendition is unavailable")};
            } else if (allocatedLease.valid() && m_hooks.registerLease && !m_hooks.registerLease(allocatedLease)) {
                if (m_hooks.releaseLease) m_hooks.releaseLease(allocatedLease);
                result.status = Async::Status::Failed;
                result.error = {QStringLiteral("lease_unavailable"),
                                QStringLiteral("Extension playback lease could not be registered")};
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
    if (done) done({0, 0, Async::Status::Failed, {}, {QStringLiteral("lease_unavailable"), QStringLiteral("Lease check is unavailable")}});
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

std::optional<quint64> ExtensionMediaResolver::beginRead(const PlayableSource &source, bool speculative)
{
    return m_hooks.beginRead ? m_hooks.beginRead(source, speculative) : std::nullopt;
}

void ExtensionMediaResolver::endRead(const QString &extensionId, quint64 reservation)
{
    if (m_hooks.endRead) m_hooks.endRead(extensionId, reservation);
}

void ExtensionMediaResolver::setLeaseInvalidatedCallback(LeaseInvalidated callback)
{
    m_invalidated = std::move(callback);
}

void ExtensionMediaResolver::notifyLeaseInvalidated(const QString &extensionId, const QString &connectionId,
                                                    const QString &leaseId, const QString &reason)
{
    if (m_invalidated) m_invalidated(extensionId, connectionId, leaseId, reason);
}

void ExtensionMediaResolver::setSourceReadinessChangedCallback(SourceReadinessChanged callback)
{
    m_sourceReadinessChanged = std::move(callback);
}

void ExtensionMediaResolver::notifySourceReadinessChanged(const QString &extensionId, const QString &connectionId,
                                                          bool ready, const QString &code, const QString &reason)
{
    if (m_sourceReadinessChanged) m_sourceReadinessChanged(extensionId, connectionId, ready, code, reason);
}
