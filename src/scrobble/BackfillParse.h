#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Pure JSON response parsers for scrobbler backfill. Free functions only,
// with no network dependencies. Everything that turns a service HTTP body
// into structured data lives here so it can be unit-tested without a socket.
// The ScrobbleBackfill worker owns the transport and feeds raw bodies here.
namespace BackfillParse {

// One historical listen from a ListenBrainz listens page. Mirrors
// ListenHistoryStore::ImportedListen minus the source/match fields, which the
// worker fills in.
struct ListenBrainzListen {
    std::int64_t listenedAtSecs = 0;
    std::string title;
    std::string artist;
    std::string album;
    std::string mbRecordingId;
    std::string providerId;
    std::string fingerprint;
    std::string evidence;
};

struct ListenBrainzPage {
    bool ok = false;                 // JSON parsed and the payload shape was present
    std::vector<ListenBrainzListen> listens;
    std::size_t received = 0;
    // Oldest listened_at in this page: the next `max_ts` cursor to page further
    // back. 0 when the page carried no usable timestamps.
    std::int64_t oldestListenedAt = 0;
};

struct TokenValidation {
    bool valid = false;
    std::string username;
};

// Response shape of ListenBrainz `GET /1/user/{name}/listen-count`.
struct ListenCount {
    bool ok = false;   // JSON parsed and payload.count was present
    std::int64_t count = 0;
};

// One track from a Last.fm user.getTopTracks page.
struct LastFmTrack {
    std::string artist;
    std::string title;
    std::int64_t count = 0;
    std::string mbRecordingId;
};

struct LastFmTopTracksPage {
    bool ok = false;                 // JSON parsed and toptracks shape was present
    std::vector<LastFmTrack> tracks;
    int page = 0;
    int totalPages = 0;
    // Last.fm error envelope {"error": <code>, "message": "..."}; 0 = no error.
    int errorCode = 0;
    std::string errorMessage;
};

// Parse a ListenBrainz `GET /1/user/{name}/listens` page. Rows with empty
// artist or title, or listened_at <= 0, are dropped.
ListenBrainzPage parseListenBrainzPage(std::string_view json);

// Parse a ListenBrainz `GET /1/validate-token` response.
TokenValidation parseTokenValidation(std::string_view json);

// Parse a ListenBrainz `GET /1/user/{name}/listen-count` response
// (`{"payload": {"count": N}}`). ok is false when the JSON is malformed or the
// payload/count is missing.
ListenCount parseListenCount(std::string_view json);

// Parse a Last.fm `user.getTopTracks` page (format=json). Handles numbers
// arriving as JSON strings and a single-track page delivering `track` as an
// object rather than an array.
LastFmTopTracksPage parseLastFmTopTracks(std::string_view json);

} // namespace BackfillParse
