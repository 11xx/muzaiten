#include "mpd/MpdClient.h"

#include "native/Utf8.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

namespace {

int leadingNumber(std::string_view value)
{
    const std::size_t slash = value.find('/');
    const std::string_view first = (slash == std::string_view::npos) ? value : value.substr(0, slash);
    const std::string trimmed(muzaiten::native::trim(first));
    int number = 0;
    const auto res = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), number);
    return (res.ec == std::errc{} && res.ptr == trimmed.data() + trimmed.size()) ? number : 0;
}

double parseDouble(std::string_view value)
{
    const std::string trimmed(muzaiten::native::trim(value));
    if (trimmed.empty()) return 0.0;
    char *end = nullptr;
    const double out = std::strtod(trimmed.c_str(), &end);
    return (end != nullptr && *end == '\0') ? out : 0.0;
}

std::int64_t parseInt64(std::string_view value)
{
    const std::string trimmed(muzaiten::native::trim(value));
    std::int64_t out = 0;
    const auto res = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), out);
    return (res.ec == std::errc{} && res.ptr == trimmed.data() + trimmed.size()) ? out : 0;
}

// MPD sends one line for each value of a tag. Credits are joined the way the
// file scanner joins them, and every other field keeps its first value.
void addCredit(std::string &field, std::string_view value)
{
    if (value.empty()) return;
    if (!field.empty()) field.append("; ");
    field.append(value);
}

void keepFirst(std::string &field, std::string_view value)
{
    if (field.empty()) field = std::string(value);
}

void applyField(MpdTrack *track, std::string_view key, std::string_view value)
{
    const std::string lower = muzaiten::native::toLowerAscii(key);
    if (lower == "file") {
        track->uri = std::string(value);
    } else if (lower == "title") {
        keepFirst(track->title, value);
    } else if (lower == "artist") {
        addCredit(track->artistName, value);
    } else if (lower == "albumartist" || lower == "album artist") {
        addCredit(track->albumArtistName, value);
    } else if (lower == "album") {
        keepFirst(track->albumTitle, value);
    } else if (lower == "track" && track->trackNumber == 0) {
        track->trackNumber = leadingNumber(value);
    } else if (lower == "disc" && track->discNumber == 0) {
        track->discNumber = leadingNumber(value);
    } else if (lower == "duration") {
        track->durationMs = static_cast<std::int64_t>(parseDouble(value) * 1000.0);
    } else if (lower == "time" && track->durationMs <= 0) {
        track->durationMs = parseInt64(value) * 1000;
    } else if (lower == "date") {
        keepFirst(track->date, value);
    } else if (lower == "musicbrainz_artistid") {
        keepFirst(track->musicBrainz.artistId, value);
    } else if (lower == "musicbrainz_albumartistid") {
        keepFirst(track->musicBrainz.albumArtistId, value);
    } else if (lower == "musicbrainz_albumid") {
        keepFirst(track->musicBrainz.releaseId, value);
    } else if (lower == "musicbrainz_trackid") {
        keepFirst(track->musicBrainz.recordingId, value);
    } else if (lower == "musicbrainz_releasetrackid") {
        keepFirst(track->musicBrainz.trackId, value);
    }
}

} // namespace

MpdClient::MpdClient() = default;

MpdClient::~MpdClient() = default;

bool MpdClient::isReadOnlyCommand(std::string_view command)
{
    static constexpr std::string_view allowed[] = {
        "listallinfo",
        "listplaylists",
        "listplaylistinfo",
        "lsinfo",
        "search",
        "find",
    };
    const std::string lower = muzaiten::native::toLowerAscii(command);
    return std::find(std::begin(allowed), std::end(allowed), lower) != std::end(allowed);
}

bool MpdClient::connectToServer(std::string_view host, std::uint16_t port, int timeoutMs, std::string *error)
{
    if (!m_socket.connect(host, port, timeoutMs)) {
        if (error != nullptr) {
            *error = m_socket.lastErrorString();
        }
        return false;
    }

    const auto line = readLine(timeoutMs, error);
    if (!line) return false;
    if (!std::string_view(*line).starts_with("OK MPD")) {
        if (error != nullptr && error->empty()) {
            *error = "Invalid MPD greeting";
        }
        return false;
    }
    return true;
}

bool MpdClient::authenticate(std::string_view password, int timeoutMs, std::string *error)
{
    if (password.empty()) return true;
    const auto fail = [error] {
        if (error) *error = "MPD authentication failed";
        return false;
    };
    if (password.find('\r') != std::string_view::npos
        || password.find('\n') != std::string_view::npos
        || password.find('\0') != std::string_view::npos) {
        return fail();
    }
    std::string escaped;
    escaped.reserve(password.size());
    for (const char ch : password) {
        if (ch == '\\' || ch == '"') {
            escaped.push_back('\\');
        }
        escaped.push_back(ch);
    }
    const std::string request = "password \"" + escaped + "\"\n";
    m_sentCommands.push_back("password");
    if (!m_socket.writeAll(request, timeoutMs)) {
        return fail();
    }
    const auto response = readLine(timeoutMs, nullptr);
    return response && *response == "OK" ? true : fail();
}

std::vector<MpdTrack> MpdClient::listAllInfo(std::string *error)
{
    std::vector<MpdTrack> tracks;
    if (!streamListAllInfo([&](MpdTrack track) {
            tracks.push_back(std::move(track));
            return true;
        }, error))
        tracks.clear();
    return tracks;
}

bool MpdClient::streamListAllInfo(const std::function<bool(MpdTrack)> &receive, std::string *error)
{
    m_sentCommands.push_back("listallinfo");
    if (!m_socket.writeAll("listallinfo\n", 3000)) {
        if (error) *error = m_socket.lastErrorString();
        return false;
    }

    MpdTrack track;
    const auto flush = [&] { return track.uri.empty() || receive(std::exchange(track, {})); };
    while (const auto raw = readLine(5000, error)) {
        if (*raw == "OK") return flush();
        if (std::string_view(*raw).starts_with("ACK ")) {
            if (error) *error = *raw;
            return false;
        }
        const std::size_t colon = raw->find(": ");
        if (colon == std::string::npos) continue;
        const std::string_view key = std::string_view(*raw).substr(0, colon);
        if (muzaiten::native::toLowerAscii(key) == "file") {
            if (!flush()) return false;
        } else if (track.uri.empty()) {
            continue;
        }
        applyField(&track, key, std::string_view(*raw).substr(colon + 2));
    }
    return false;
}

std::vector<std::string> MpdClient::sentCommands() const
{
    return m_sentCommands;
}

std::optional<std::string> MpdClient::readLine(int timeoutMs, std::string *error)
{
    constexpr std::size_t maxLine = 128 * 1024;
    const auto line = m_socket.readLine(maxLine, timeoutMs);
    if (line.has_value()) {
        return *line;
    }
    if (error != nullptr) {
        if (m_socket.lastError() == muzaiten::native::SocketError::Cancelled || isCancelled()) {
            *error = "MPD import cancelled";
        } else if (m_socket.lastError() == muzaiten::native::SocketError::LineTooLong) {
            *error = "MPD response line exceeds the size limit";
        } else {
            *error = m_socket.lastErrorString();
        }
    }
    return {};
}
