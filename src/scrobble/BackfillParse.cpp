#include "scrobble/BackfillParse.h"

#include "native/Crypto.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <charconv>
#include <limits>
#include <string>
#include <string_view>

namespace BackfillParse {

namespace {

using muzaiten::native::Json;

// Last.fm serializes every number as a JSON string ("123"); ListenBrainz uses
// real JSON numbers. Accept both shapes for any numeric field.
std::int64_t toInt64(const Json *value)
{
    if (value == nullptr) {
        return 0;
    }
    if (const auto i = muzaiten::native::getInt64(*value); i.has_value()) {
        return *i;
    }
    if (value->is_number_float()) {
        return static_cast<std::int64_t>(value->get<double>());
    }
    if (value->is_string()) {
        const auto &s = value->get_ref<const std::string &>();
        std::int64_t parsed = 0;
        const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), parsed);
        if (ec == std::errc{} && ptr == s.data() + s.size()) {
            return parsed;
        }
    }
    return 0;
}

int toInt(const Json *value)
{
    return static_cast<int>(toInt64(value));
}

std::string toTrimmedString(const Json *value)
{
    if (value == nullptr || !value->is_string()) {
        return {};
    }
    return muzaiten::native::trimUnicode(value->get_ref<const std::string &>());
}

} // namespace

ListenBrainzPage parseListenBrainzPage(std::string_view json)
{
    ListenBrainzPage page;
    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) {
        return page;
    }
    const Json *payload = muzaiten::native::getObject(*parsed, "payload");
    if (payload == nullptr) {
        return page;
    }
    const Json *listens = muzaiten::native::getArray(*payload, "listens");
    if (listens == nullptr) return page;
    page.ok = true;
    page.received = listens->size();
    for (const Json &entry : *listens) {
        if (!entry.is_object()) {
            continue;
        }
        const std::int64_t listenedAt = toInt64(muzaiten::native::findField(entry, "listened_at"));
        const Json *metadata = muzaiten::native::getObject(entry, "track_metadata");
        const Json *mapping = metadata != nullptr ? muzaiten::native::getObject(*metadata, "mbid_mapping") : nullptr;

        ListenBrainzListen row;
        row.listenedAtSecs = listenedAt;
        if (metadata != nullptr) {
            row.artist = toTrimmedString(muzaiten::native::findField(*metadata, "artist_name"));
            row.title = toTrimmedString(muzaiten::native::findField(*metadata, "track_name"));
            row.album = toTrimmedString(muzaiten::native::findField(*metadata, "release_name"));
        }
        if (mapping != nullptr) {
            row.mbRecordingId = toTrimmedString(muzaiten::native::findField(*mapping, "recording_mbid"));
        }
        if (listenedAt <= 0 || listenedAt > std::numeric_limits<std::int64_t>::max() / 1000) {
            continue;
        }
        if (page.oldestListenedAt == 0 || listenedAt < page.oldestListenedAt) {
            page.oldestListenedAt = listenedAt;
        }
        if (row.artist.empty() || row.title.empty()) {
            continue;
        }

        const Json *providerId = muzaiten::native::findField(entry, "listen_id");
        if (providerId != nullptr) {
            if (providerId->is_string()) {
                row.providerId = providerId->get<std::string>();
            } else if (const auto number = muzaiten::native::getInt64(*providerId); number.has_value() && *number >= 0) {
                row.providerId = std::to_string(*number);
            }
        }
        const Json *insertedAt = muzaiten::native::findField(entry, "inserted_at");
        const Json *msid = muzaiten::native::findField(entry, "recording_msid");
        // Keep the coordinate stable across retries with new MBID mapping.
        Json coordinate = Json::object();
        coordinate["at"] = listenedAt;
        coordinate["inserted_at"] = insertedAt != nullptr ? *insertedAt : Json(nullptr);
        coordinate["recording_msid"] = msid != nullptr ? *msid : Json(nullptr);
        coordinate["artist"] = row.artist;
        coordinate["title"] = row.title;
        coordinate["album"] = row.album;
        const std::string coordStr = muzaiten::native::dumpJson(coordinate);
        const auto digest = muzaiten::native::sha256Bytes(coordStr);
        row.fingerprint.assign(reinterpret_cast<const char *>(digest.data()), digest.size());

        Json evidence = Json::object();
        evidence["listened_at"] = listenedAt;
        const auto copyScalar = [&evidence](const char *key, const Json *value) {
            if (value != nullptr && (value->is_string() || value->is_number() || value->is_null())) {
                evidence[key] = *value;
            }
        };
        copyScalar("listen_id", providerId);
        copyScalar("inserted_at", insertedAt);
        copyScalar("recording_msid", msid);
        if (metadata != nullptr) {
            copyScalar("artist_name", muzaiten::native::findField(*metadata, "artist_name"));
            copyScalar("track_name", muzaiten::native::findField(*metadata, "track_name"));
            copyScalar("release_name", muzaiten::native::findField(*metadata, "release_name"));
        }
        if (mapping != nullptr) {
            copyScalar("recording_mbid", muzaiten::native::findField(*mapping, "recording_mbid"));
        }
        row.evidence = muzaiten::native::dumpJson(evidence);

        page.listens.push_back(std::move(row));
    }
    return page;
}

TokenValidation parseTokenValidation(std::string_view json)
{
    TokenValidation result;
    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) {
        return result;
    }
    result.valid = muzaiten::native::getBool(*parsed, "valid", false);
    result.username = toTrimmedString(muzaiten::native::findField(*parsed, "user_name"));
    return result;
}

ListenCount parseListenCount(std::string_view json)
{
    ListenCount result;
    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) {
        return result;
    }
    const Json *payload = muzaiten::native::getObject(*parsed, "payload");
    if (payload == nullptr) {
        return result;
    }
    const Json *count = muzaiten::native::findField(*payload, "count");
    if (count == nullptr) {
        return result;
    }
    result.ok = true;
    result.count = toInt64(count);
    return result;
}

LastFmTopTracksPage parseLastFmTopTracks(std::string_view json)
{
    LastFmTopTracksPage page;
    const auto parsed = muzaiten::native::parseJson(json);
    if (!parsed || !parsed->is_object()) {
        return page;
    }
    const Json &root = *parsed;

    // Error envelope: {"error": <code>, "message": "..."}.
    if (const Json *err = muzaiten::native::findField(root, "error"); err != nullptr) {
        page.errorCode = toInt(err);
        page.errorMessage = muzaiten::native::getString(root, "message");
        return page;
    }

    const Json *topTracks = muzaiten::native::getObject(root, "toptracks");
    if (topTracks == nullptr) {
        return page;
    }
    page.ok = true;

    if (const Json *attr = muzaiten::native::getObject(*topTracks, "@attr"); attr != nullptr) {
        page.page = toInt(muzaiten::native::findField(*attr, "page"));
        page.totalPages = toInt(muzaiten::native::findField(*attr, "totalPages"));
    }

    // A single-track page delivers `track` as an object, not an array.
    const Json *trackValue = muzaiten::native::findField(*topTracks, "track");
    const auto handleTrack = [&](const Json &track) {
        if (!track.is_object()) {
            return;
        }
        LastFmTrack row;
        row.title = toTrimmedString(muzaiten::native::findField(track, "name"));
        row.count = toInt64(muzaiten::native::findField(track, "playcount"));
        row.mbRecordingId = toTrimmedString(muzaiten::native::findField(track, "mbid"));
        if (const Json *artistObj = muzaiten::native::getObject(track, "artist"); artistObj != nullptr) {
            row.artist = toTrimmedString(muzaiten::native::findField(*artistObj, "name"));
        }
        if (row.artist.empty() || row.title.empty()) {
            return;
        }
        page.tracks.push_back(std::move(row));
    };

    if (trackValue != nullptr) {
        if (trackValue->is_array()) {
            for (const Json &entry : *trackValue) {
                handleTrack(entry);
            }
        } else if (trackValue->is_object()) {
            handleTrack(*trackValue);
        }
    }
    return page;
}

} // namespace BackfillParse
