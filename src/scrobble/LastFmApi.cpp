#include "scrobble/LastFmApi.h"

#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Utf8.h"
#include "native/Xml.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>

namespace {

constexpr qint64 minimumDurationMs = 30 * 1000;

bool shouldSign(const QString &key)
{
    return key != QStringLiteral("api_sig") && key != QStringLiteral("format") && key != QStringLiteral("callback");
}

int intAttribute(const muzaiten::native::XmlReader &reader, std::string_view name, int fallback = -1)
{
    const auto attr = reader.attribute(name);
    if (!attr || attr->empty()) {
        return fallback;
    }
    int value = 0;
    const auto [ptr, ec] = std::from_chars(attr->data(), attr->data() + attr->size(), value);
    return (ec == std::errc{} && ptr == attr->data() + attr->size()) ? value : fallback;
}

std::string lowerName(const muzaiten::native::XmlReader &reader)
{
    return muzaiten::native::toLowerAscii(reader.name());
}

QString qTrimmed(std::string_view sv)
{
    return QString::fromUtf8(sv.data(), static_cast<qsizetype>(sv.size())).trimmed();
}

} // namespace

namespace LastFmApi {

void addParam(Params &params, const QString &key, const QString &value)
{
    params.push_back({key, value});
}

void addParamIfPresent(Params &params, const QString &key, const QString &value)
{
    const QString trimmed = value.trimmed();
    if (!trimmed.isEmpty()) {
        addParam(params, key, trimmed);
    }
}

QString signature(const Params &params, const QString &secret)
{
    Params signedParams;
    for (const auto &param : params) {
        if (shouldSign(param.first)) {
            signedParams.push_back(param);
        }
    }

    std::sort(signedParams.begin(), signedParams.end(), [](const auto &left, const auto &right) {
        return left.first.toUtf8() < right.first.toUtf8();
    });

    QByteArray input;
    for (const auto &param : signedParams) {
        input += param.first.toUtf8();
        input += param.second.toUtf8();
    }
    input += secret.toUtf8();
    const std::string hex = muzaiten::native::md5Hex(
        std::string_view(input.constData(), static_cast<size_t>(input.size())));
    return QString::fromLatin1(hex.data(), static_cast<qsizetype>(hex.size()));
}

QByteArray formBody(const Params &params)
{
    // Build application/x-www-form-urlencoded with RFC 3986 percent-encoding so
    // that '+' is encoded as '%2B' (keeping literal '[' and ']' in keys).
    // Leaving '+' unencoded causes servers to decode it as a space, diverging
    // from the raw UTF-8 bytes that signature() signed and triggering error 13
    // on names containing '+' (e.g. "C++", "Justice + Simian").
    const auto encodeKey = [](const QString &key) {
        static constexpr char kHex[] = "0123456789ABCDEF";
        const QByteArray utf8 = key.toUtf8();
        QByteArray out;
        out.reserve(utf8.size());
        for (const char ch : utf8) {
            const auto b = static_cast<unsigned char>(ch);
            const bool keep = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9')
                || b == '-' || b == '.' || b == '_' || b == '~' || b == '[' || b == ']';
            if (keep) {
                out.append(ch);
            } else {
                out.append('%');
                out.append(kHex[(b >> 4u) & 0x0Fu]);
                out.append(kHex[b & 0x0Fu]);
            }
        }
        return out;
    };

    QByteArray body;
    bool first = true;
    for (const auto &param : params) {
        if (!first) {
            body += '&';
        }
        first = false;
        body += encodeKey(param.first);
        body += '=';
        const QByteArray valUtf8 = param.second.toUtf8();
        const std::string encodedVal = muzaiten::native::urlEncodeComponent(
            std::string_view(valUtf8.constData(), static_cast<size_t>(valUtf8.size())));
        body.append(encodedVal.data(), static_cast<qsizetype>(encodedVal.size()));
    }
    return body;
}

Response parseXml(const QByteArray &body)
{
    Response response;
    muzaiten::native::XmlReader reader(std::string_view(body.constData(), static_cast<size_t>(body.size())));
    bool inScrobble = false;
    int scrobbleIgnoredCode = 0;
    while (!reader.atEnd()) {
        reader.readNext();
        if (reader.isEndElement()) {
            if (inScrobble && lowerName(reader) == "scrobble") {
                response.ignoredCodes.push_back(scrobbleIgnoredCode);
                inScrobble = false;
                scrobbleIgnoredCode = 0;
            }
            continue;
        }
        if (!reader.isStartElement()) {
            continue;
        }

        const std::string name = lowerName(reader);
        if (name == "lfm") {
            response.parsed = true;
            response.ok = reader.attribute("status") == std::optional<std::string_view>("ok");
        } else if (name == "error") {
            response.errorCode = intAttribute(reader, "code", 0);
            response.errorMessage = qTrimmed(reader.readElementText(true));
        } else if (name == "token") {
            response.token = qTrimmed(reader.readElementText(true));
        } else if (name == "name") {
            response.sessionName = qTrimmed(reader.readElementText(true));
        } else if (name == "key") {
            response.sessionKey = qTrimmed(reader.readElementText(true));
        } else if (name == "scrobbles") {
            response.accepted = intAttribute(reader, "accepted");
            response.ignored = intAttribute(reader, "ignored");
        } else if (name == "scrobble") {
            inScrobble = true;
            scrobbleIgnoredCode = 0;
        } else if (name == "ignoredmessage") {
            const int code = intAttribute(reader, "code", 0);
            if (inScrobble) {
                scrobbleIgnoredCode = code;
            } else {
                response.ignoredCodes.push_back(code);
            }
        }
    }

    if (reader.hasError()) {
        response.parsed = false;
        response.ok = false;
    }
    return response;
}

FailureAction scrobbleFailureAction(const Response &response, bool networkError)
{
    if (networkError || !response.parsed) {
        return FailureAction::RetryLater;
    }
    if (response.ok) {
        return FailureAction::Ignore;
    }

    switch (response.errorCode) {
    case 8:
    case 11:
    case 16:
    case 29:
        return FailureAction::RetryLater;
    case 9:
        return FailureAction::Reauthenticate;
    case 4:
    case 10:
    case 13:
    case 26:
        return FailureAction::Disable;
    default:
        return FailureAction::DropSubmitted;
    }
}

QString trackTitle(const Track &track)
{
    return track.persistedDisplayFields(Track::Destination::Private).title.trimmed();
}

QString artistName(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    const QString artist = display.artistName.trimmed();
    return artist.isEmpty() ? display.albumArtistName.trimmed() : artist;
}

bool hasMinimumMetadata(const Track &track)
{
    return !trackTitle(track).isEmpty() && !artistName(track).isEmpty();
}

bool isKnownTooShortToScrobble(const Track &track)
{
    const qint64 durationMs = track.persistedDisplayFields(Track::Destination::Private).durationMs;
    return durationMs > 0 && durationMs <= minimumDurationMs;
}

Scrobble scrobbleFromTrack(const Track &track, qint64 timestamp)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    Scrobble scrobble;
    scrobble.artist = display.artistName.trimmed().isEmpty()
        ? display.albumArtistName.trimmed()
        : display.artistName.trimmed();
    scrobble.track = display.title.trimmed();
    scrobble.timestamp = timestamp;
    scrobble.album = display.albumTitle.trimmed();
    scrobble.albumArtist = display.albumArtistName.trimmed();
    scrobble.trackNumber = track.trackNumber;
    scrobble.mbid = track.musicBrainz.recordingId.trimmed().isEmpty() ? track.musicBrainz.trackId.trimmed() : track.musicBrainz.recordingId.trimmed();
    if (display.durationMs > 0) {
        scrobble.durationSecs = static_cast<int>(display.durationMs / 1000);
    }
    return scrobble;
}

void addScrobbleParams(Params &params, const Scrobble &scrobble, int index)
{
    const QString suffix = QStringLiteral("[%1]").arg(index);
    addParam(params, QStringLiteral("artist%1").arg(suffix), scrobble.artist);
    addParam(params, QStringLiteral("track%1").arg(suffix), scrobble.track);
    addParam(params, QStringLiteral("timestamp%1").arg(suffix), QString::number(scrobble.timestamp));
    addParamIfPresent(params, QStringLiteral("album%1").arg(suffix), scrobble.album);
    if (!scrobble.albumArtist.trimmed().isEmpty()) {
        addParam(params, QStringLiteral("albumArtist%1").arg(suffix), scrobble.albumArtist.trimmed());
    }
    if (scrobble.trackNumber > 0) {
        addParam(params, QStringLiteral("trackNumber%1").arg(suffix), QString::number(scrobble.trackNumber));
    }
    addParamIfPresent(params, QStringLiteral("mbid%1").arg(suffix), scrobble.mbid);
    if (scrobble.durationSecs > 0) {
        addParam(params, QStringLiteral("duration%1").arg(suffix), QString::number(scrobble.durationSecs));
    }
}

} // namespace LastFmApi
