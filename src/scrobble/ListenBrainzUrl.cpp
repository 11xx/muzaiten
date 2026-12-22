#include "scrobble/ListenBrainzUrl.h"

#include "native/Utf8.h"

#include <QStringList>

#include <charconv>
#include <string>
#include <string_view>

namespace ListenBrainzUrl {
namespace {

constexpr auto kVersionSegment = "1";

Normalized invalid(const QString &error)
{
    Normalized result;
    result.error = error;
    return result;
}

bool isValidPercentEscapes(std::string_view sv) noexcept
{
    const auto isHex = [](char c) noexcept {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    };
    for (size_t i = 0; i < sv.size(); ++i) {
        if (sv[i] == '%') {
            if (i + 2 >= sv.size() || !isHex(sv[i + 1]) || !isHex(sv[i + 2])) {
                return false;
            }
            i += 2;
        }
    }
    return true;
}

}   // namespace

Normalized normalizeBase(const QString &input)
{
    const QString trimmed = input.trimmed();
    if (trimmed.isEmpty()) {
        return invalid(QStringLiteral("Enter a server URL."));
    }

    const std::string utf8 = trimmed.toStdString();
    const std::string_view sv(utf8);
    for (const char ch : sv) {
        const auto u = static_cast<unsigned char>(ch);
        if (u <= 0x20 || u == 0x7F) {
            return invalid(QStringLiteral("Not a valid URL."));
        }
    }

    const size_t schemeEnd = sv.find("://");
    if (schemeEnd == std::string_view::npos || schemeEnd == 0) {
        return invalid(QStringLiteral("The URL must start with http:// or https://."));
    }
    const std::string scheme = muzaiten::native::toLowerAscii(sv.substr(0, schemeEnd));
    if (scheme != "http" && scheme != "https") {
        return invalid(QStringLiteral("The URL must start with http:// or https://."));
    }

    const std::string_view rest = sv.substr(schemeEnd + 3);
    const size_t pathStart = rest.find_first_of("/?#");
    const std::string_view authority = (pathStart == std::string_view::npos) ? rest : rest.substr(0, pathStart);
    const std::string_view tail = (pathStart == std::string_view::npos) ? std::string_view{} : rest.substr(pathStart);

    if (authority.find('@') != std::string_view::npos) {
        return invalid(QStringLiteral("The URL must not contain a user name or password."));
    }

    std::string_view hostView;
    std::string_view portView;
    if (!authority.empty() && authority.front() == '[') {
        const size_t closeBracket = authority.find(']');
        if (closeBracket == std::string_view::npos) {
            return invalid(QStringLiteral("Not a valid URL."));
        }
        hostView = authority.substr(0, closeBracket + 1);
        const std::string_view after = authority.substr(closeBracket + 1);
        if (!after.empty()) {
            if (after.front() != ':') {
                return invalid(QStringLiteral("Not a valid URL."));
            }
            portView = after.substr(1);
            if (portView.empty()) {
                return invalid(QStringLiteral("Not a valid URL."));
            }
        }
    } else {
        const size_t colon = authority.find(':');
        if (colon != std::string_view::npos) {
            if (authority.find(':', colon + 1) != std::string_view::npos) {
                return invalid(QStringLiteral("Not a valid URL."));
            }
            hostView = authority.substr(0, colon);
            portView = authority.substr(colon + 1);
            if (portView.empty()) {
                return invalid(QStringLiteral("Not a valid URL."));
            }
        } else {
            hostView = authority;
        }
    }

    if (hostView.empty() || hostView == "[]") {
        return invalid(QStringLiteral("The URL has no host name."));
    }
    if (hostView.front() != '[') {
        for (const char ch : hostView) {
            const bool ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')
                || (ch >= '0' && ch <= '9') || ch == '-' || ch == '.' || ch == '_';
            if (!ok) {
                return invalid(QStringLiteral("Not a valid URL."));
            }
        }
    }

    int port = -1;
    if (!portView.empty()) {
        for (const char ch : portView) {
            if (ch < '0' || ch > '9') {
                return invalid(QStringLiteral("Not a valid URL."));
            }
        }
        const auto [ptr, ec] = std::from_chars(portView.data(), portView.data() + portView.size(), port);
        if (ec != std::errc{} || ptr != portView.data() + portView.size() || port < 1 || port > 65535) {
            return invalid(QStringLiteral("Not a valid URL."));
        }
    }

    if (tail.find('?') != std::string_view::npos) {
        return invalid(QStringLiteral("The URL must not contain a query string."));
    }
    if (tail.find('#') != std::string_view::npos) {
        return invalid(QStringLiteral("The URL must not contain a fragment."));
    }
    if (!isValidPercentEscapes(tail)) {
        return invalid(QStringLiteral("Not a valid URL."));
    }

    QStringList segments;
    const QString pathQ = QString::fromUtf8(tail.data(), static_cast<qsizetype>(tail.size()));
    const QStringList raw = pathQ.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString &segment : raw) {
        if (segment == QLatin1String(".") || segment == QLatin1String("..")) {
            return invalid(QStringLiteral("The URL path must not contain . or .. segments."));
        }
        segments << segment;
    }
    // The user may point either at the server root or at the API root; both name
    // the same server, so an explicit version segment is absorbed rather than
    // doubled.
    if (!segments.isEmpty() && segments.constLast() == QLatin1String(kVersionSegment)) {
        segments.removeLast();
    }
    segments << QString::fromLatin1(kVersionSegment);

    std::string origin = scheme + "://" + muzaiten::native::toLowerAscii(hostView);
    if (port >= 0) {
        origin.push_back(':');
        origin.append(std::to_string(port));
    }

    Normalized result;
    result.valid = true;
    result.apiRoot = QString::fromStdString(origin) + QLatin1Char('/') + segments.join(QLatin1Char('/'));
    return result;
}

QString submitListensUrl(const QString &apiRoot)
{
    return apiRoot + QStringLiteral("/submit-listens");
}

QString validateTokenUrl(const QString &apiRoot)
{
    return apiRoot + QStringLiteral("/validate-token");
}

QString officialApiRoot()
{
    return QStringLiteral("https://api.listenbrainz.org/1");
}

}   // namespace ListenBrainzUrl
