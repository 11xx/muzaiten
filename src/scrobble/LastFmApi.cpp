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

constexpr std::int64_t minimumDurationMs = 30 * 1000;

bool shouldSign(std::string_view key)
{
    return key != "api_sig" && key != "format" && key != "callback";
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

std::string trimmed(std::string_view sv)
{
    return muzaiten::native::trimUnicode(sv);
}

} // namespace

namespace LastFmApi {

void addParam(Params &params, std::string key, std::string value)
{
    params.emplace_back(std::move(key), std::move(value));
}

void addParamIfPresent(Params &params, std::string key, std::string_view value)
{
    std::string t = trimmed(value);
    if (!t.empty()) {
        addParam(params, std::move(key), std::move(t));
    }
}

std::string signature(const Params &params, std::string_view secret)
{
    Params signedParams;
    for (const auto &param : params) {
        if (shouldSign(param.first)) {
            signedParams.push_back(param);
        }
    }

    std::sort(signedParams.begin(), signedParams.end(), [](const auto &left, const auto &right) {
        return left.first < right.first;
    });

    std::string input;
    for (const auto &param : signedParams) {
        input += param.first;
        input += param.second;
    }
    input += secret;
    return muzaiten::native::md5Hex(input);
}

std::string formBody(const Params &params)
{
    // Build application/x-www-form-urlencoded with RFC 3986 percent-encoding so
    // that '+' is encoded as '%2B' (keeping literal '[' and ']' in keys).
    // Leaving '+' unencoded causes servers to decode it as a space, diverging
    // from the raw UTF-8 bytes that signature() signed and triggering error 13
    // on names containing '+' (e.g. "C++", "Justice + Simian").
    const auto encodeKey = [](std::string_view key) {
        static constexpr char kHex[] = "0123456789ABCDEF";
        std::string out;
        out.reserve(key.size());
        for (const char ch : key) {
            const auto b = static_cast<unsigned char>(ch);
            const bool keep = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9')
                || b == '-' || b == '.' || b == '_' || b == '~' || b == '[' || b == ']';
            if (keep) {
                out.push_back(ch);
            } else {
                out.push_back('%');
                out.push_back(kHex[(b >> 4u) & 0x0Fu]);
                out.push_back(kHex[b & 0x0Fu]);
            }
        }
        return out;
    };

    std::string body;
    bool first = true;
    for (const auto &param : params) {
        if (!first) {
            body.push_back('&');
        }
        first = false;
        body += encodeKey(param.first);
        body.push_back('=');
        body += muzaiten::native::urlEncodeComponent(param.second);
    }
    return body;
}

Response parseXml(std::string_view body)
{
    Response response;
    muzaiten::native::XmlReader reader(body);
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
            response.errorMessage = trimmed(reader.readElementText(true));
        } else if (name == "token") {
            response.token = trimmed(reader.readElementText(true));
        } else if (name == "name") {
            response.sessionName = trimmed(reader.readElementText(true));
        } else if (name == "key") {
            response.sessionKey = trimmed(reader.readElementText(true));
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
    case 6:
        // Last.fm refuses the content of the request itself.
        return FailureAction::DropSubmitted;
    default:
        // An unknown or missing code says nothing about the listens.
        return FailureAction::RetryLater;
    }
}

std::string trackTitle(const Track &track)
{
    return trimmed(track.persistedDisplayFields(Track::Destination::Private).title);
}

std::string artistName(const Track &track)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    std::string artist = trimmed(display.artistName);
    return artist.empty() ? trimmed(display.albumArtistName) : artist;
}

bool hasMinimumMetadata(const Track &track)
{
    return !trackTitle(track).empty() && !artistName(track).empty();
}

bool isKnownTooShortToScrobble(const Track &track)
{
    const std::int64_t durationMs = track.persistedDisplayFields(Track::Destination::Private).durationMs;
    return durationMs > 0 && durationMs <= minimumDurationMs;
}

Scrobble scrobbleFromTrack(const Track &track, std::int64_t timestamp)
{
    const auto display = track.persistedDisplayFields(Track::Destination::Private);
    Scrobble scrobble;
    std::string a = trimmed(display.artistName);
    scrobble.artist = a.empty() ? trimmed(display.albumArtistName) : std::move(a);
    scrobble.track = trimmed(display.title);
    scrobble.timestamp = timestamp;
    scrobble.album = trimmed(display.albumTitle);
    scrobble.albumArtist = trimmed(display.albumArtistName);
    scrobble.trackNumber = track.trackNumber;
    std::string rec = trimmed(track.musicBrainz.recordingId);
    scrobble.mbid = rec.empty() ? trimmed(track.musicBrainz.trackId) : std::move(rec);
    if (display.durationMs > 0) {
        scrobble.durationSecs = static_cast<int>(display.durationMs / 1000);
    }
    return scrobble;
}

void addScrobbleParams(Params &params, const Scrobble &scrobble, int index)
{
    const std::string suffix = "[" + std::to_string(index) + "]";
    addParam(params, "artist" + suffix, scrobble.artist);
    addParam(params, "track" + suffix, scrobble.track);
    addParam(params, "timestamp" + suffix, std::to_string(scrobble.timestamp));
    addParamIfPresent(params, "album" + suffix, scrobble.album);
    if (std::string aa = trimmed(scrobble.albumArtist); !aa.empty()) {
        addParam(params, "albumArtist" + suffix, std::move(aa));
    }
    if (scrobble.trackNumber > 0) {
        addParam(params, "trackNumber" + suffix, std::to_string(scrobble.trackNumber));
    }
    addParamIfPresent(params, "mbid" + suffix, scrobble.mbid);
    if (scrobble.durationSecs > 0) {
        addParam(params, "duration" + suffix, std::to_string(scrobble.durationSecs));
    }
}

} // namespace LastFmApi
