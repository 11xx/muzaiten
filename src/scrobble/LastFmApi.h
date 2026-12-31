#pragma once

#include "core/Track.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace LastFmApi {

// ignoredMessage code for "Daily scrobble limit exceeded". Unlike the other
// codes it says nothing about the scrobble, which can be sent again later.
constexpr int ignoredDailyLimit = 5;

using Params = std::vector<std::pair<std::string, std::string>>;

struct Scrobble {
    std::string artist;
    std::string track;
    std::int64_t timestamp = 0;
    std::string album;
    std::string albumArtist;
    int trackNumber = 0;
    std::string mbid;
    int durationSecs = 0;
};

struct Response {
    bool parsed = false;
    bool ok = false;
    int errorCode = 0;
    std::string errorMessage;
    int accepted = -1;
    int ignored = -1;
    std::vector<int> ignoredCodes;
    std::string token;
    std::string sessionName;
    std::string sessionKey;
};

enum class FailureAction {
    RetryLater,
    DropSubmitted,
    Disable,
    Reauthenticate,
    Ignore,
};

void addParam(Params &params, std::string key, std::string value);
void addParamIfPresent(Params &params, std::string key, std::string_view value);
std::string signature(const Params &params, std::string_view secret);
std::string formBody(const Params &params);
Response parseXml(std::string_view body);
FailureAction scrobbleFailureAction(const Response &response, bool networkError);
std::string trackTitle(const Track &track);
std::string artistName(const Track &track);
bool hasMinimumMetadata(const Track &track);
bool isKnownTooShortToScrobble(const Track &track);
Scrobble scrobbleFromTrack(const Track &track, std::int64_t timestamp);
void addScrobbleParams(Params &params, const Scrobble &scrobble, int index);

} // namespace LastFmApi
