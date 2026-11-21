#include "extensions/ExtensionMediaResolver.h"
#include "core/MediaRef.h"

#include <QDateTime>
#include <QDir>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

namespace {
constexpr qint64 kLeaseSafetyMarginMs = 30000;

bool safeReportContextValue(const QJsonValue &value, int depth)
{
    if (depth > 8) return false;
    if (value.isString()) {
        const QString text = value.toString();
        if (text.contains(QChar::Null)) return false;
        const QString lower = text.toLower();
        if (lower.contains(QStringLiteral("://"))) return false;
        return true;
    }
    if (value.isArray()) {
        for (const auto &entry : value.toArray())
            if (!safeReportContextValue(entry, depth + 1)) return false;
        return true;
    }
    if (value.isObject()) {
        const auto obj = value.toObject();
        for (auto it = obj.begin(); it != obj.end(); ++it) {
            const QString key = it.key().toLower();
            if (key == QStringLiteral("token") || key == QStringLiteral("access_token")
                || key == QStringLiteral("refresh_token") || key == QStringLiteral("password")
                || key == QStringLiteral("authorization") || key == QStringLiteral("credentials")
                || key == QStringLiteral("secret") || key == QStringLiteral("url")
                || key == QStringLiteral("stream_url")) {
                return false;
            }
            if (!safeReportContextValue(it.value(), depth + 1)) return false;
        }
        return true;
    }
    return true;
}

bool validLeaseToken(const QString &token)
{
    if (token.isEmpty() || token.toUtf8().size() > 512 || token.contains(QChar::Null)) return false;
    if (token.contains(QStringLiteral("://")) || token.contains(QLatin1Char('?'))
        || token.contains(QLatin1Char('&'))) return false;
    for (const QChar c : token) {
        if (c.isSpace() || c.category() == QChar::Other_Control) return false;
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
        static const QRegularExpression hex64(QStringLiteral("\\A[0-9a-f]{64}\\z"));
        const QString sha = obj.value(QStringLiteral("sha256")).toString();
        if (!hex64.match(sha).hasMatch()) return false;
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
    return true;
}

QString purposeName(ResolvePurpose purpose, bool leaseGranted)
{
    switch (purpose) {
    case ResolvePurpose::Play: return QStringLiteral("play");
    case ResolvePurpose::PrepareNext: return QStringLiteral("prepare-next");
    case ResolvePurpose::Revalidate: return leaseGranted ? QStringLiteral("revalidate") : QStringLiteral("play");
    }
    return QStringLiteral("play");
}
} // namespace

ExtensionMediaResolver::ExtensionMediaResolver(ExtensionMediaHooks hooks)
    : m_hooks(std::move(hooks)) {}

Async::RequestId ExtensionMediaResolver::resolve(const Track &track, ResolvePurpose purpose, Done done)
{
    return resolve(track, purpose, QualityPolicy{}, std::move(done));
}

Async::RequestId ExtensionMediaResolver::resolve(const Track &track, ResolvePurpose purpose,
                                                 const QualityPolicy &policy, Done done)
{
    const auto ref = MediaRef::fromUri(track.path);
    if (!ref) {
        done({0, 0, Async::Status::Failed, {}, {QStringLiteral("invalid_extension_media"), QStringLiteral("Invalid extension media identity")}});
        return 0;
    }
    QString storageError;
    if (m_hooks.canAdmitPlayback && !m_hooks.canAdmitPlayback(ref->extensionId, &storageError)) {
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
    if (!track.extensionListingId.isEmpty())
        params.insert(QStringLiteral("listing"), track.extensionListingId);
    if (!track.queueOccurrenceId.isEmpty())
        params.insert(QStringLiteral("occurrence"), track.queueOccurrenceId);
    if (leaseGranted)
        params.insert(QStringLiteral("policy"), policy.toJson());

    const QString extensionId = ref->extensionId;
    const QString expectedOccurrence = track.queueOccurrenceId;
    const QString listingId = track.extensionListingId;
    return m_hooks.request(extensionId, QStringLiteral("media.resolve"), std::move(params),
                           [this, extensionId, expectedOccurrence, listingId, leaseGranted, policy,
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
            const QUrl url(text, QUrl::StrictMode);
            const auto contextVal = handle.contains(QStringLiteral("report_context"))
                ? handle.value(QStringLiteral("report_context"))
                : body.value(QStringLiteral("report_context"));
            const auto context = contextVal.toObject();

            qint64 expiry = handle.value(QStringLiteral("expires_at_ms")).toInteger(0);
            if (expiry <= 0 && body.value(QStringLiteral("lease")).isObject()) {
                const auto leaseObj = body.value(QStringLiteral("lease")).toObject();
                expiry = leaseObj.value(QStringLiteral("expires_at_ms")).toInteger(0);
                if (expiry <= 0) {
                    const qint64 ttl = leaseObj.value(QStringLiteral("ttl_ms")).toInteger(0);
                    if (ttl > 0 && ttl <= 86400000LL) expiry = QDateTime::currentMSecsSinceEpoch() + ttl;
                }
            }
            if (expiry <= 0) {
                const qint64 ttl = handle.value(QStringLiteral("ttl_ms")).toInteger(0);
                if (ttl > 0 && ttl <= 86400000LL) expiry = QDateTime::currentMSecsSinceEpoch() + ttl;
            }

            QHostAddress address;
            const bool loopback = url.host() == QStringLiteral("localhost")
                || (address.setAddress(url.host()) && address.isLoopback());
            const bool allowed = url.scheme() == QStringLiteral("https")
                || (url.scheme() == QStringLiteral("http") && loopback)
                || (url.isLocalFile() && QDir::isAbsolutePath(url.toLocalFile())
                    && (url.host().isEmpty() || url.host() == QStringLiteral("localhost")));
            const bool kindOk = deliveryKind.isEmpty() || deliveryKind == QStringLiteral("direct")
                || (deliveryKind == QStringLiteral("loopback-gateway") && loopback
                    && (url.scheme() == QStringLiteral("http") || url.scheme() == QStringLiteral("https")));

            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            const bool basicValid = url.isValid() && !text.isEmpty() && text.toUtf8().size() <= 16384
                && allowed && kindOk
                && !((url.scheme() == QStringLiteral("https") || url.scheme() == QStringLiteral("http")) && url.host().isEmpty())
                && expiry > nowMs + kLeaseSafetyMarginMs
                && contextVal.isObject()
                && QJsonDocument(context).toJson(QJsonDocument::Compact).size() <= 4096
                && safeReportContextValue(context, 0);

            // Parse per-track actual rendition strictly from track-level rendition/format
            // fields. Album-level advertised quality never supplies a track entitlement.
            bool renditionValid = true;
            MediaRendition actualRendition;
            if (body.contains(QStringLiteral("rendition"))) {
                if (!body.value(QStringLiteral("rendition")).isObject()) {
                    renditionValid = false;
                } else {
                    const auto rObj = body.value(QStringLiteral("rendition")).toObject();
                    if (rObj.contains(QStringLiteral("actual"))) {
                        if (!rObj.value(QStringLiteral("actual")).isObject()) renditionValid = false;
                        else if (const auto parsed = MediaRendition::fromJson(rObj.value(QStringLiteral("actual")).toObject()))
                            actualRendition = *parsed;
                        else renditionValid = false;
                    }
                }
            }
            if (renditionValid && actualRendition.isEmpty() && handle.contains(QStringLiteral("format"))) {
                if (!handle.value(QStringLiteral("format")).isObject()) renditionValid = false;
                else if (const auto parsed = MediaRendition::fromJson(handle.value(QStringLiteral("format")).toObject()))
                    actualRendition = *parsed;
                else renditionValid = false;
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

            // Extract lease token and verify occurrence echo when lease is granted.
            QString leaseId;
            bool leaseValid = true;
            if (leaseGranted) {
                if (!expectedOccurrence.isEmpty()
                    && body.value(QStringLiteral("occurrence")).toString() != expectedOccurrence) {
                    leaseValid = false;
                }
                if (body.value(QStringLiteral("lease")).isString()) {
                    leaseId = body.value(QStringLiteral("lease")).toString();
                } else if (body.value(QStringLiteral("lease")).isObject()) {
                    leaseId = body.value(QStringLiteral("lease")).toObject().value(QStringLiteral("id")).toString();
                }
                if (!validLeaseToken(leaseId)) leaseValid = false;
            }

            const auto echoedConn = ExtensionConnectionRef::read(body);
            const auto currentConn = m_hooks.activeConnection ? m_hooks.activeConnection(extensionId) : std::nullopt;
            const auto currentGen = m_hooks.processGeneration ? m_hooks.processGeneration(extensionId) : quint64(0);
            const auto effectiveConn = echoedConn ? echoedConn : currentConn;

            MediaLease lease;
            if (leaseGranted && leaseValid) {
                lease.extensionId = extensionId;
                lease.leaseId = leaseId;
                lease.occurrenceId = expectedOccurrence;
                if (effectiveConn) {
                    lease.connectionId = effectiveConn->id;
                    lease.connectionGeneration = effectiveConn->generation;
                }
                lease.processGeneration = currentGen;
                lease.expiresAtMs = expiry;
            }

            if (!basicValid || !renditionValid || !metaValid || !leaseValid) {
                if (lease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(lease);
                result.status = Async::Status::Failed;
                result.error = {QStringLiteral("invalid_media_handle"),
                                QStringLiteral("Extension returned an invalid or expired media handle")};
            } else if (policy.mode == QualityPolicy::Mode::Strict
                       && (actualRendition.isEmpty() || !actualRendition.satisfiesStrict(policy.requested))) {
                // Host-side strict policy enforcement: never accept a lower or mismatched
                // per-track rendition even if the helper ignored the policy.
                if (lease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(lease);
                result.status = Async::Status::Failed;
                result.error = {QStringLiteral("rendition_unavailable"),
                                QStringLiteral("Requested track rendition is unavailable")};
            } else if (lease.valid() && m_hooks.registerLease && !m_hooks.registerLease(lease)) {
                if (m_hooks.releaseLease) m_hooks.releaseLease(lease);
                result.status = Async::Status::Failed;
                result.error = {QStringLiteral("lease_unavailable"),
                                QStringLiteral("Extension playback lease could not be registered")};
            } else {
                PlayableSource source;
                source.url = url;
                source.expiresAtMs = expiry;
                source.reportContext = context;
                source.local = false;
                source.lease = std::move(lease);
                source.requestedRendition = policy.requested;
                source.actualRendition = actualRendition;
                source.deliveryKind = deliveryKind;
                source.artwork = std::move(artworkRef);
                source.sourceAttribution = std::move(sourceAttribution);
                source.listingId = listingId;
                if (effectiveConn) {
                    source.connectionId = effectiveConn->id;
                    source.connectionGeneration = effectiveConn->generation;
                }
                result.value = std::move(source);
            }
        }
        done(std::move(result));
    });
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

void ExtensionMediaResolver::releaseLease(const MediaLease &lease)
{
    if (lease.valid() && m_hooks.releaseLease) m_hooks.releaseLease(lease);
}

void ExtensionMediaResolver::setLeaseInvalidatedCallback(LeaseInvalidated callback)
{
    m_invalidated = std::move(callback);
}

void ExtensionMediaResolver::notifyLeaseInvalidated(const QString &extensionId, const QString &leaseId, const QString &reason)
{
    if (m_invalidated) m_invalidated(extensionId, leaseId, reason);
}
