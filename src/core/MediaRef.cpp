#include "core/MediaRef.h"

#include "native/Fs.h"

#include <string>
#include <string_view>

namespace {

bool isValidExtensionId(QStringView extId) noexcept
{
    if (extId.isEmpty() || extId.size() > 64) {
        return false;
    }
    const auto isLowerAlnum = [](QChar c) noexcept {
        const char16_t u = c.unicode();
        return (u >= u'a' && u <= u'z') || (u >= u'0' && u <= u'9');
    };
    if (!isLowerAlnum(extId[0])) {
        return false;
    }
    for (qsizetype i = 1; i < extId.size(); ++i) {
        const QChar c = extId[i];
        if (!isLowerAlnum(c) && c != u'.' && c != u'-') {
            return false;
        }
    }
    return true;
}

int hexVal(char c) noexcept
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string percentDecode(std::string_view input)
{
    std::string out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            const int hi = hexVal(input[i + 1]);
            const int lo = hexVal(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

} // namespace

QString MediaRef::toUri() const
{
    if (!isValidExtensionId(extensionId) || item.isEmpty()) return {};
    const QByteArray utf8 = item.toUtf8();
    if (utf8.size() > 512) return {};
    const std::string encoded = muzaiten::native::urlEncodeComponent(
        std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
    return QStringLiteral("muzaiten-ext:") + extensionId + QLatin1Char('/')
        + QString::fromLatin1(encoded.data(), static_cast<qsizetype>(encoded.size()));
}

std::optional<MediaRef> MediaRef::fromUri(QStringView uri)
{
    if (!isExtensionMedia(uri)) return std::nullopt;
    const QString body = uri.mid(13).toString();
    const qsizetype slash = body.indexOf(QLatin1Char('/'));
    if (slash <= 0) return std::nullopt;
    const QByteArray encoded = body.mid(slash + 1).toLatin1();
    const std::string decoded = percentDecode(
        std::string_view(encoded.constData(), static_cast<size_t>(encoded.size())));
    MediaRef value{
        body.left(slash),
        QString::fromUtf8(decoded.data(), static_cast<qsizetype>(decoded.size())),
    };
    if (value.toUri() != uri.toString()) return std::nullopt;
    return value;
}

bool isExtensionMedia(QStringView path)
{
    return path.startsWith(QLatin1StringView("muzaiten-ext:"));
}
