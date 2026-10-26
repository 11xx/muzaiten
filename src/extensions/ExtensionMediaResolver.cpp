#include "extensions/ExtensionMediaResolver.h"
#include "core/MediaRef.h"

#include <QDateTime>
#include <QDir>
#include <QHostAddress>
#include <QJsonDocument>

ExtensionMediaResolver::ExtensionMediaResolver(Request request, std::function<void(Async::RequestId)> cancel)
    : m_request(std::move(request)), m_cancel(std::move(cancel)) {}
Async::RequestId ExtensionMediaResolver::resolve(const Track &track, ResolvePurpose purpose, Done done)
{
    const auto ref = MediaRef::fromUri(track.path);
    if (!ref) {
        done({0, 0, Async::Status::Failed, {}, {QStringLiteral("invalid_extension_media"), QStringLiteral("Invalid extension media identity")}});
        return 0;
    }
    return m_request(ref->extensionId, QStringLiteral("media.resolve"),
                     {{QStringLiteral("item"), ref->item}, {QStringLiteral("purpose"), purpose == ResolvePurpose::Play ? QStringLiteral("play") : QStringLiteral("prepare-next")}},
                     [done = std::move(done)](Async::Result<QJsonObject> reply) mutable {
        Async::Result<PlayableSource> result;
        result.request = reply.request;
        result.status = reply.status;
        result.error = reply.error;
        if (reply.ok()) {
            const auto handle = reply.value->value(QStringLiteral("handle")).toObject();
            const QString text = handle.value(QStringLiteral("url")).toString();
            const QUrl url(text, QUrl::StrictMode);
            const auto context = handle.value(QStringLiteral("report_context")).toObject();
            const qint64 expiry = handle.value(QStringLiteral("expires_at_ms")).toInteger();
            QHostAddress address;
            const bool loopback = url.host() == QStringLiteral("localhost")
                || (address.setAddress(url.host()) && address.isLoopback());
            const bool allowed = url.scheme() == QStringLiteral("https")
                || (url.scheme() == QStringLiteral("http") && loopback)
                || (url.isLocalFile() && QDir::isAbsolutePath(url.toLocalFile())
                    && (url.host().isEmpty() || url.host() == QStringLiteral("localhost")));
            if (!url.isValid() || text.isEmpty() || text.toUtf8().size() > 16384 || !allowed
                || ((url.scheme() == QStringLiteral("https") || url.scheme() == QStringLiteral("http")) && url.host().isEmpty())
                || expiry <= QDateTime::currentMSecsSinceEpoch()
                || !handle.value(QStringLiteral("report_context")).isObject()
                || QJsonDocument(context).toJson(QJsonDocument::Compact).size() > 4096) {
                result.status = Async::Status::Failed;
                result.error = {QStringLiteral("invalid_media_handle"), QStringLiteral("Extension returned an invalid or expired media handle")};
            } else {
                result.value = PlayableSource{url, expiry, context, false};
            }
        }
        done(std::move(result));
    });
}
void ExtensionMediaResolver::cancel(Async::RequestId request) { m_cancel(request); }
