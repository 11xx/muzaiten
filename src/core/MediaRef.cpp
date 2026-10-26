#include "core/MediaRef.h"

#include <QRegularExpression>
#include <QUrl>

QString MediaRef::toUri() const
{
    static const QRegularExpression id(QStringLiteral("^[a-z0-9][a-z0-9.-]{0,63}$"));
    if (!id.match(extensionId).hasMatch() || item.isEmpty() || item.toUtf8().size() > 512) return {};
    return QStringLiteral("muzaiten-ext:") + extensionId + QLatin1Char('/')
        + QString::fromLatin1(QUrl::toPercentEncoding(item));
}

std::optional<MediaRef> MediaRef::fromUri(QStringView uri)
{
    if (!isExtensionMedia(uri)) return std::nullopt;
    const QString body = uri.mid(13).toString();
    const qsizetype slash = body.indexOf(QLatin1Char('/'));
    if (slash <= 0) return std::nullopt;
    const QByteArray encoded = body.mid(slash + 1).toLatin1();
    MediaRef value{body.left(slash), QUrl::fromPercentEncoding(encoded)};
    if (value.toUri() != uri.toString()) return std::nullopt;
    return value;
}

bool isExtensionMedia(QStringView path)
{
    return path.startsWith(QLatin1StringView("muzaiten-ext:"));
}
