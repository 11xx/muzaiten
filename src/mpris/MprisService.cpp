#include "mpris/MprisService.h"

#include "core/SdBusLoopDriver.h"
#include "core/TrackJson.h"
#include "core/Version.h"
#include "db/Database.h"
#include "native/Crypto.h"
#include "native/Fs.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <systemd/sd-bus.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {
constexpr auto objectPath = "/org/mpris/MediaPlayer2";
constexpr auto rootInterface = "org.mpris.MediaPlayer2";
constexpr auto playerInterface = "org.mpris.MediaPlayer2.Player";
constexpr auto muzaitenPlayerInterface = "org.muzaiten.Player";

// Clients advance the position themselves and expect a Seeked signal when it
// leaves that course. Reports differ from it by the start-up time of the
// output and by timer delays, so smaller differences are left to them.
constexpr std::int64_t kSeekedToleranceMs = 1000;

std::int64_t msToUsec(std::int64_t value)
{
    return std::max<std::int64_t>(0, value) * 1000;
}

std::string titleForTrack(const Track &track)
{
    const std::string title = muzaiten::native::trimUnicode(track.title);
    if (!title.empty()) {
        return title;
    }
    const auto path = TrackJson::publicPath(track.path);
    if (path.empty() || track.hasServiceSource() || isExtensionMedia(path)) return {};
    const std::string filename = muzaiten::native::trimUnicode(track.filename);
    return filename.empty()
        ? std::filesystem::path(path).filename().string()
        : filename;
}

std::string artistForTrack(const Track &track)
{
    const std::string artist = muzaiten::native::trimUnicode(track.artistName);
    return artist.empty() ? muzaiten::native::trimUnicode(track.albumArtistName) : artist;
}

double secondsFromMs(std::int64_t value)
{
    return static_cast<double>(std::max<std::int64_t>(0, value)) / 1000.0;
}

// Trim emitted doubles to 2 decimals; nothing in the status JSON (seconds,
// percent, star ratings) is meaningful beyond centisecond / 0.01 precision.
double round2(double value)
{
    return std::round(value * 100.0) / 100.0;
}

bool fuzzyCompareDouble(double a, double b) noexcept
{
    return std::abs(a - b) * 1000000000000.0 <= std::min(std::abs(a), std::abs(b));
}

// These spellings are persisted in status JSON. See sourceName() in
// db/Database.cpp for the separately persisted DB-column spellings; they must
// not be unified.
std::string ratingSourceName(Rating::Source source)
{
    switch (source) {
    case Rating::Source::None:
        return "none";
    case Rating::Source::MusicBeeCompatible:
        return "musicbee_compatible";
    case Rating::Source::VorbisRating:
        return "vorbis_rating";
    case Rating::Source::Id3Popularimeter:
        return "id3_popularimeter";
    case Rating::Source::Mp4Rate:
        return "mp4_rate";
    case Rating::Source::Unknown:
        return "unknown";
    }
    return "unknown";
}

std::string stateName(PlaybackBackend::State state)
{
    switch (state) {
    case PlaybackBackend::State::Playing:
        return "playing";
    case PlaybackBackend::State::Buffering:
        return "buffering";
    case PlaybackBackend::State::Paused:
        return "paused";
    case PlaybackBackend::State::Stopped:
        return "stopped";
    case PlaybackBackend::State::Error:
        return "error";
    }
    return "stopped";
}

std::string repeatModeName(RepeatMode mode)
{
    switch (mode) {
    case RepeatMode::One:
        return "one";
    case RepeatMode::All:
        return "all";
    case RepeatMode::Off:
        break;
    }
    return "off";
}

std::string shuffleModeName(ShuffleMode mode)
{
    switch (mode) {
    case ShuffleMode::Queue:
        return "queue";
    case ShuffleMode::Library:
        return "library";
    case ShuffleMode::Radio:
        return "radio";
    case ShuffleMode::Off:
        break;
    }
    return "off";
}

void insertString(muzaiten::native::Json &object, std::string_view key, std::string_view value)
{
    const std::string trimmed = muzaiten::native::trimUnicode(value);
    if (!trimmed.empty()) {
        object[std::string(key)] = trimmed;
    }
}

void insertPositive(muzaiten::native::Json &object, std::string_view key, std::int64_t value)
{
    if (value > 0) {
        object[std::string(key)] = value;
    }
}

// First non-empty value of a blob tag (TagLib PropertyMap uppercase key).
std::string metaFirst(const MetadataBlob::FullMetadata &meta, const std::string &key)
{
    const auto it = meta.tags.find(key);
    if (it == meta.tags.end()) {
        return {};
    }
    for (const std::string &raw : it->second) {
        const std::string value = muzaiten::native::trimUnicode(raw);
        if (!value.empty()) {
            return value;
        }
    }
    return {};
}

// All values of a multi-valued blob tag (e.g. GENRE, COMPOSER), joined.
std::string metaJoined(const MetadataBlob::FullMetadata &meta, const std::string &key)
{
    const auto it = meta.tags.find(key);
    if (it == meta.tags.end()) {
        return {};
    }
    std::string out;
    bool any = false;
    for (const std::string &raw : it->second) {
        const std::string value = muzaiten::native::trimUnicode(raw);
        if (!value.empty()) {
            if (any) out.append(", ");
            out.append(value);
            any = true;
        }
    }
    return out;
}

// Combine the standard *SORT reading with the Classical Extras *SORTEN latin
// transliteration, mirroring TagReader's column logic for non-Latin scripts.
std::string metaSort(const MetadataBlob::FullMetadata &meta, const std::string &key)
{
    const std::string primary = metaFirst(meta, key);
    const std::string latin = metaFirst(meta, key + "EN");
    if (latin.empty() || latin == primary) {
        return primary;
    }
    return primary.empty() ? latin : primary + ' ' + latin;
}

// D-Bus refuses a message with invalid UTF-8. File names can hold any bytes,
// so what does not decode is shown with replacement characters.
std::string busText(const std::string &value)
{
    if (muzaiten::native::isValidUtf8(value)) return value;
    return muzaiten::native::utf16ToUtf8(muzaiten::native::utf8ToUtf16Lossy(value));
}

int appendUtf8String(sd_bus_message *reply, const std::string &value)
{
    return sd_bus_message_append_basic(reply, 's', busText(value).c_str());
}

int appendMetadataEntryString(sd_bus_message *reply, const char *key, const std::string &value)
{
    return sd_bus_message_append(reply, "{sv}", key, "s", busText(value).c_str());
}

int appendMetadataEntryObjectPath(sd_bus_message *reply, const char *key, const std::string &value)
{
    return sd_bus_message_append(reply, "{sv}", key, "o", value.c_str());
}

int appendMetadataEntryStringArray(sd_bus_message *reply, const char *key, const std::string &singleValue)
{
    int r = sd_bus_message_open_container(reply, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append_basic(reply, 's', key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'v', "as");
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0) return r;
    r = appendUtf8String(reply, singleValue);
    if (r < 0) return r;
    r = sd_bus_message_close_container(reply);
    if (r < 0) return r;
    r = sd_bus_message_close_container(reply);
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

int onRootRaise(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto *service = static_cast<MprisService *>(userdata);
    service->raiseRequested();
    return sd_bus_reply_method_return(m, "");
}

int onRootQuit(sd_bus_message *m, void *, sd_bus_error *)
{
    return sd_bus_reply_method_return(m, "");
}

int getRootCanQuit(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    const int value = 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getRootCanRaise(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    const int value = 1;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getRootHasTrackList(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    const int value = 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getRootIdentity(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    return sd_bus_message_append_basic(reply, 's', MUZAITEN_APP_NAME);
}

int getRootDesktopEntry(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    return sd_bus_message_append_basic(reply, 's', MUZAITEN_APP_ID);
}

int getRootSupportedUriSchemes(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    int r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0) return r;
    r = sd_bus_message_append_basic(reply, 's', "file");
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

int getRootSupportedMimeTypes(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    int r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0) return r;
    return sd_bus_message_close_container(reply);
}

int onPlayerNext(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto *service = static_cast<MprisService *>(userdata);
    service->nextRequested();
    return sd_bus_reply_method_return(m, "");
}

int onPlayerPrevious(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto *service = static_cast<MprisService *>(userdata);
    service->previousRequested();
    return sd_bus_reply_method_return(m, "");
}

int onPlayerPause(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto *service = static_cast<MprisService *>(userdata);
    service->pauseRequested();
    return sd_bus_reply_method_return(m, "");
}

int onPlayerPlayPause(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto *service = static_cast<MprisService *>(userdata);
    service->playPauseRequested();
    return sd_bus_reply_method_return(m, "");
}

int onPlayerStop(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto *service = static_cast<MprisService *>(userdata);
    service->stopRequested();
    return sd_bus_reply_method_return(m, "");
}

int onPlayerPlay(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    auto *service = static_cast<MprisService *>(userdata);
    service->playRequested();
    return sd_bus_reply_method_return(m, "");
}

int onPlayerOpenUri(sd_bus_message *m, void *, sd_bus_error *)
{
    const char *uri = nullptr;
    const int r = sd_bus_message_read(m, "s", &uri);
    if (r < 0) return r;
    return sd_bus_reply_method_return(m, "");
}

int getPlayerPlaybackStatus(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    return appendUtf8String(reply, service->playbackStatus());
}

int getPlayerLoopStatus(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    return appendUtf8String(reply, service->loopStatus());
}

int setPlayerLoopStatus(sd_bus *, const char *, const char *, const char *, sd_bus_message *value, void *userdata, sd_bus_error *)
{
    const char *rawStatus = nullptr;
    const int r = sd_bus_message_read(value, "s", &rawStatus);
    if (r < 0) return r;
    auto *service = static_cast<MprisService *>(userdata);
    const std::string_view status = rawStatus ? std::string_view(rawStatus) : std::string_view{};
    if (status == "Track") {
        service->repeatModeRequested(RepeatMode::One);
    } else if (status == "Playlist") {
        service->repeatModeRequested(RepeatMode::All);
    } else if (status == "None") {
        service->repeatModeRequested(RepeatMode::Off);
    }
    return 0;
}

int getPlayerRate(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    const double rate = 1.0;
    return sd_bus_message_append_basic(reply, 'd', &rate);
}

int setPlayerRate(sd_bus *, const char *, const char *, const char *, sd_bus_message *value, void *, sd_bus_error *)
{
    double rate = 1.0;
    return sd_bus_message_read(value, "d", &rate);
}

int getPlayerShuffle(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const int value = service->shuffle() ? 1 : 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int setPlayerShuffle(sd_bus *, const char *, const char *, const char *, sd_bus_message *value, void *userdata, sd_bus_error *)
{
    int on = 0;
    const int r = sd_bus_message_read(value, "b", &on);
    if (r < 0) return r;
    auto *service = static_cast<MprisService *>(userdata);
    // The interface knows on and off only. Turning on what is on already must
    // not replace the Library or Radio shuffle that the listener chose.
    if (service->shuffle() != (on != 0)) {
        service->shuffleModeRequested(on != 0 ? ShuffleMode::Queue : ShuffleMode::Off);
    }
    return 0;
}

int getPlayerVolume(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const double vol = service->volume();
    return sd_bus_message_append_basic(reply, 'd', &vol);
}

int setPlayerVolume(sd_bus *, const char *, const char *, const char *, sd_bus_message *value, void *userdata, sd_bus_error *)
{
    double volume = 0.0;
    const int r = sd_bus_message_read(value, "d", &volume);
    if (r < 0) return r;
    if (!std::isfinite(volume)) return 0;
    auto *service = static_cast<MprisService *>(userdata);
    service->volumeRequested(std::clamp(volume, 0.0, 1.0));
    return 0;
}

int getPlayerPosition(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const std::int64_t pos = service->positionUsec();
    return sd_bus_message_append_basic(reply, 'x', &pos);
}

int getPlayerMinimumRate(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    const double rate = 1.0;
    return sd_bus_message_append_basic(reply, 'd', &rate);
}

int getPlayerMaximumRate(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    const double rate = 1.0;
    return sd_bus_message_append_basic(reply, 'd', &rate);
}

int getPlayerCanGoNext(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const int value = service->canGoNext() ? 1 : 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getPlayerCanGoPrevious(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const int value = service->canGoPrevious() ? 1 : 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getPlayerCanPlay(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const int value = service->canPlay() ? 1 : 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getPlayerCanPause(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const int value = service->canPause() ? 1 : 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getPlayerCanSeek(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const int value = service->canSeek() ? 1 : 0;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getPlayerCanControl(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *, sd_bus_error *)
{
    const int value = 1;
    return sd_bus_message_append_basic(reply, 'b', &value);
}

int getMuzaitenCurrentTrackJson(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    return appendUtf8String(reply, service->currentTrackJson());
}

int onMuzaitenGetCurrentTrackJson(sd_bus_message *m, void *userdata, sd_bus_error *)
{
    const auto *service = static_cast<const MprisService *>(userdata);
    const std::string json = busText(service->currentTrackJson());
    return sd_bus_reply_method_return(m, "s", json.c_str());
}

} // namespace

struct MprisService::BusState {
    sd_bus *bus = nullptr;
    sd_bus_slot *rootSlot = nullptr;
    sd_bus_slot *playerSlot = nullptr;
    sd_bus_slot *muzaitenSlot = nullptr;
    muzaiten::core::SdBusLoopDriver driver;

    static int onSeek(sd_bus_message *m, void *userdata, sd_bus_error *)
    {
        std::int64_t offsetUsec = 0;
        const int r = sd_bus_message_read(m, "x", &offsetUsec);
        if (r < 0) return r;
        auto *service = static_cast<MprisService *>(userdata);
        if (service->canSeek()) {
            const std::int64_t current = service->positionUsec();
            const std::int64_t duration = service->durationUsec();
            std::int64_t target = 0;
            if (offsetUsec > 0 && current > std::numeric_limits<std::int64_t>::max() - offsetUsec) {
                target = duration > 0 ? duration : std::numeric_limits<std::int64_t>::max();
            } else if (offsetUsec < 0 && current < std::numeric_limits<std::int64_t>::min() - offsetUsec) {
                target = 0;
            } else {
                target = std::max<std::int64_t>(0, current + offsetUsec);
                if (duration > 0 && target > duration) {
                    target = duration;
                }
            }
            service->runSeekRequest([&] { service->relativeSeekRequested(offsetUsec / 1000); }, target);
        }
        return sd_bus_reply_method_return(m, "");
    }

    static int onSetPosition(sd_bus_message *m, void *userdata, sd_bus_error *)
    {
        const char *trackId = nullptr;
        std::int64_t positionUsec = 0;
        const int r = sd_bus_message_read(m, "ox", &trackId, &positionUsec);
        if (r < 0) return r;
        auto *service = static_cast<MprisService *>(userdata);
        const std::string trackPath = trackId ? std::string(trackId) : std::string{};
        if (service->canSeek() && trackPath == service->currentTrackObjectPath()) {
            const std::int64_t duration = service->durationUsec();
            if (positionUsec >= 0 && (duration <= 0 || positionUsec <= duration)) {
                service->runSeekRequest([&] { service->seekRequested(positionUsec / 1000); }, positionUsec);
            }
        }
        return sd_bus_reply_method_return(m, "");
    }

    static int getMetadata(sd_bus *, const char *, const char *, const char *, sd_bus_message *reply, void *userdata, sd_bus_error *)
    {
        const auto *service = static_cast<const MprisService *>(userdata);
        const Track &track = service->m_track;
        int r = sd_bus_message_open_container(reply, 'a', "{sv}");
        if (r < 0) return r;

        r = appendMetadataEntryObjectPath(reply, "mpris:trackid", service->trackObjectPath(track));
        if (r < 0) return r;

        if (track.durationMs > 0 || service->m_durationMs > 0) {
            const std::int64_t lengthUsec = msToUsec(track.durationMs > 0 ? track.durationMs : service->m_durationMs);
            r = sd_bus_message_append(reply, "{sv}", "mpris:length", "x", lengthUsec);
            if (r < 0) return r;
        }
        if (const auto path = TrackJson::publicPath(track.path); !path.empty()) {
            const std::string url = (track.hasServiceSource() || isExtensionMedia(path))
                ? path : muzaiten::native::fileUrlFromLocalPath(path);
            r = appendMetadataEntryString(reply, "xesam:url", url);
            if (r < 0) return r;
        }
        const std::string title = titleForTrack(track);
        if (!title.empty()) {
            r = appendMetadataEntryString(reply, "xesam:title", title);
            if (r < 0) return r;
        }
        const std::string artist = artistForTrack(track);
        if (!artist.empty()) {
            r = appendMetadataEntryStringArray(reply, "xesam:artist", artist);
            if (r < 0) return r;
        }
        if (const std::string albumArtist = muzaiten::native::trimUnicode(track.albumArtistName); !albumArtist.empty()) {
            r = appendMetadataEntryStringArray(reply, "xesam:albumArtist", albumArtist);
            if (r < 0) return r;
        }
        if (const std::string album = muzaiten::native::trimUnicode(track.albumTitle); !album.empty()) {
            r = appendMetadataEntryString(reply, "xesam:album", album);
            if (r < 0) return r;
        }
        if (track.trackNumber > 0) {
            const std::int32_t trackNum = static_cast<std::int32_t>(track.trackNumber);
            r = sd_bus_message_append(reply, "{sv}", "xesam:trackNumber", "i", trackNum);
            if (r < 0) return r;
        }
        if (const std::string date = muzaiten::native::trimUnicode(track.date); !date.empty()) {
            r = appendMetadataEntryString(reply, "xesam:contentCreated", date);
            if (r < 0) return r;
        }
        if (track.effectiveRating0To100 >= 0) {
            const double rating = static_cast<double>(track.effectiveRating0To100) / 100.0;
            r = sd_bus_message_append(reply, "{sv}", "xesam:userRating", "d", rating);
            if (r < 0) return r;
        }
        if (const std::string artworkUrl = muzaiten::native::trimUnicode(service->m_artworkUrl); !artworkUrl.empty()) {
            r = appendMetadataEntryString(reply, "mpris:artUrl", artworkUrl);
            if (r < 0) return r;
        }
        return sd_bus_message_close_container(reply);
    }

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

    static constexpr sd_bus_vtable rootVtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("Raise", "", "", &onRootRaise, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Quit", "", "", &onRootQuit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_PROPERTY("CanQuit", "b", &getRootCanQuit, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("CanRaise", "b", &getRootCanRaise, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("HasTrackList", "b", &getRootHasTrackList, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Identity", "s", &getRootIdentity, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DesktopEntry", "s", &getRootDesktopEntry, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("SupportedUriSchemes", "as", &getRootSupportedUriSchemes, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("SupportedMimeTypes", "as", &getRootSupportedMimeTypes, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_VTABLE_END,
    };

    static constexpr sd_bus_vtable playerVtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("Next", "", "", &onPlayerNext, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Previous", "", "", &onPlayerPrevious, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Pause", "", "", &onPlayerPause, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("PlayPause", "", "", &onPlayerPlayPause, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Stop", "", "", &onPlayerStop, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Play", "", "", &onPlayerPlay, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Seek", "x", "", &onSeek, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("SetPosition", "ox", "", &onSetPosition, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("OpenUri", "s", "", &onPlayerOpenUri, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_SIGNAL("Seeked", "x", 0),
        SD_BUS_PROPERTY("PlaybackStatus", "s", &getPlayerPlaybackStatus, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_WRITABLE_PROPERTY("LoopStatus", "s", &getPlayerLoopStatus, &setPlayerLoopStatus, 0,
                                 SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_WRITABLE_PROPERTY("Rate", "d", &getPlayerRate, &setPlayerRate, 0, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_WRITABLE_PROPERTY("Shuffle", "b", &getPlayerShuffle, &setPlayerShuffle, 0,
                                 SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_PROPERTY("Metadata", "a{sv}", &getMetadata, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_WRITABLE_PROPERTY("Volume", "d", &getPlayerVolume, &setPlayerVolume, 0,
                                 SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE | SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_PROPERTY("Position", "x", &getPlayerPosition, 0, 0),
        SD_BUS_PROPERTY("MinimumRate", "d", &getPlayerMinimumRate, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("MaximumRate", "d", &getPlayerMaximumRate, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("CanGoNext", "b", &getPlayerCanGoNext, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("CanGoPrevious", "b", &getPlayerCanGoPrevious, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("CanPlay", "b", &getPlayerCanPlay, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("CanPause", "b", &getPlayerCanPause, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("CanSeek", "b", &getPlayerCanSeek, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("CanControl", "b", &getPlayerCanControl, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_VTABLE_END,
    };

    static constexpr sd_bus_vtable muzaitenVtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("GetCurrentTrackJson", "", "s", &onMuzaitenGetCurrentTrackJson, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_PROPERTY("CurrentTrackJson", "s", &getMuzaitenCurrentTrackJson, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_VTABLE_END,
    };

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
};

MprisService::MprisService(bool registerImmediately, PlayerCore *player, muzaiten::native::EventLoop *loop)
    : m_loop(loop != nullptr ? loop : &muzaiten::native::EventLoop::requireCurrent())
    , m_player(player)
    , m_playerAlive(player != nullptr ? player->aliveToken() : muzaiten::native::AliveToken{})
{
    if (registerImmediately) registerService();
}

MprisService::~MprisService()
{
    m_alive.invalidate();
    unregisterService();
}

void MprisService::unregisterService()
{
    if (m_bus) {
        m_bus->driver.detach();
        if (m_serviceRegistered && m_bus->bus && !m_serviceName.empty()) {
            (void)sd_bus_release_name(m_bus->bus, m_serviceName.c_str());
        }
        m_bus->rootSlot = sd_bus_slot_unref(m_bus->rootSlot);
        m_bus->playerSlot = sd_bus_slot_unref(m_bus->playerSlot);
        m_bus->muzaitenSlot = sd_bus_slot_unref(m_bus->muzaitenSlot);
        if (m_bus->bus) {
            m_bus->bus = sd_bus_flush_close_unref(m_bus->bus);
        }
        m_bus.reset();
    }
    m_objectRegistered = false;
    m_serviceRegistered = false;
    m_registered = false;
}

void MprisService::registerService()
{
    if (m_registered) return;

    auto state = std::make_unique<BusState>();
    if (sd_bus_open_user(&state->bus) < 0 || !state->bus) {
        m_registered = false;
        return;
    }

    const bool rootOk = sd_bus_add_object_vtable(
        state->bus, &state->rootSlot, objectPath, rootInterface, BusState::rootVtable, this) >= 0;
    const bool playerOk = rootOk && sd_bus_add_object_vtable(
        state->bus, &state->playerSlot, objectPath, playerInterface, BusState::playerVtable, this) >= 0;
    const bool muzaitenOk = playerOk && sd_bus_add_object_vtable(
        state->bus, &state->muzaitenSlot, objectPath, muzaitenPlayerInterface, BusState::muzaitenVtable, this) >= 0;
    m_objectRegistered = muzaitenOk;

    if (m_objectRegistered) {
        const std::string baseName = "org.mpris.MediaPlayer2.muzaiten";
        m_serviceName = baseName;
        m_serviceRegistered = sd_bus_request_name(state->bus, m_serviceName.c_str(), 0) >= 0;
        if (!m_serviceRegistered) {
            m_serviceName = baseName + ".instance" + std::to_string(static_cast<std::int64_t>(::getpid()));
            m_serviceRegistered = sd_bus_request_name(state->bus, m_serviceName.c_str(), 0) >= 0;
        }
    }

    m_bus = std::move(state);
    const bool driverOk = m_objectRegistered && m_serviceRegistered && m_loop != nullptr
        && m_bus->driver.attach(*m_loop, m_bus->bus);
    m_registered = driverOk;
    if (!m_registered) {
        unregisterService();
        return;
    }
    // Drain any incoming messages buffered during synchronous name acquisition.
    m_bus->driver.process();
}

void MprisService::setDatabase(const Database *database)
{
    m_database = database;
}

bool MprisService::isRegistered() const
{
    return m_registered;
}

std::string MprisService::serviceName() const
{
    return m_serviceName;
}

std::string MprisService::playbackStatus() const
{
    switch (m_state) {
    case PlaybackBackend::State::Playing:
    case PlaybackBackend::State::Buffering:
        return "Playing";
    case PlaybackBackend::State::Paused:
        return "Paused";
    case PlaybackBackend::State::Stopped:
    case PlaybackBackend::State::Error:
        return "Stopped";
    }
    return "Stopped";
}

muzaiten::native::Json MprisService::metadata() const
{
    return buildMetadata(m_track);
}

std::string MprisService::currentTrackJson() const
{
    return currentTrackJson(m_state);
}

double MprisService::volume() const
{
    return m_volume;
}

std::int64_t MprisService::positionUsec() const
{
    return msToUsec(m_positionMs);
}

std::int64_t MprisService::durationUsec() const
{
    return msToUsec(m_durationMs);
}

bool MprisService::canGoNext() const
{
    return m_canGoNext;
}

bool MprisService::canGoPrevious() const
{
    return m_canGoPrevious;
}

bool MprisService::canPlay() const
{
    return m_canPlay;
}

bool MprisService::canPause() const
{
    // A property of the song, not of the moment: true while it is paused, too.
    return playbackStatus() != "Stopped";
}

bool MprisService::canSeek() const
{
    return m_durationMs > 0;
}

void MprisService::setTrack(const Track &track, MetadataBlob::FullMetadata captured)
{
    ++m_trackRevision;
    // Clients start a new track at zero. The same track starting over needs a
    // Seeked signal, which its next position report gives.
    if (trackObjectPath(track) != trackObjectPath(m_track)) rebaseClientPosition(0);
    m_track = track;
    m_currentMeta = std::move(captured);
    if (m_database != nullptr && !TrackJson::publicPath(track.path).empty() && !track.hasServiceSource()) {
        // The queue/album loaders build a light Track; pull the full scanned
        // record so the rich sections (audio, MusicBrainz, sort names, blob
        // tags) are actually populated for the now-playing track.
        m_database->enrichTrackForStatus(m_track);
        m_currentMeta = m_database->fullMetadata(m_track.path);
    }
    // recording/track/release ids come from columns; the rest of the MB set
    // lives only in the scanned blob.
    if (m_track.musicBrainz.artistId.empty()) {
        m_track.musicBrainz.artistId = metaFirst(m_currentMeta, "MUSICBRAINZ_ARTISTID");
    }
    if (m_track.musicBrainz.albumArtistId.empty()) {
        m_track.musicBrainz.albumArtistId = metaFirst(m_currentMeta, "MUSICBRAINZ_ALBUMARTISTID");
    }
    if (m_track.musicBrainz.releaseGroupId.empty()) {
        m_track.musicBrainz.releaseGroupId = metaFirst(m_currentMeta, "MUSICBRAINZ_RELEASEGROUPID");
    }
    if (m_track.musicBrainz.workId.empty()) {
        m_track.musicBrainz.workId = metaFirst(m_currentMeta, "MUSICBRAINZ_WORKID");
    }
    // Reset unconditionally: when the track is cleared ({} on queue-clear /
    // end-of-queue) or switched to one whose duration is not yet known, keeping
    // the previous value left a stale mpris:length and CanSeek=true exposed to
    // MPRIS clients.
    m_durationMs = track.durationMs > 0 ? track.durationMs : 0;
    emitPropertiesChanged(playerInterface, {"Metadata", "CanSeek", "CanPlay"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

void MprisService::setPlaybackState(PlaybackBackend::State state)
{
    if (m_state == state) {
        return;
    }
    const std::string previousStatus = playbackStatus();
    m_state = state;
    // Clients read the position again when the status changes.
    if (playbackStatus() != previousStatus) rebaseClientPosition(m_positionMs);
    emitPropertiesChanged(playerInterface, {"PlaybackStatus", "CanPause"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

void MprisService::setPositionMs(std::int64_t positionMs)
{
    m_positionMs = std::max<std::int64_t>(0, positionMs);
    // While the buffer fills, the position stands still and clients run ahead.
    // One signal after it has filled puts them right.
    if (m_seekRequestActive || m_state == PlaybackBackend::State::Buffering) return;
    if (std::abs(m_positionMs - clientPositionMs()) <= kSeekedToleranceMs) return;
    rebaseClientPosition(m_positionMs);
    if (playbackStatus() != "Stopped") emitSeeked(msToUsec(m_positionMs));
}

std::int64_t MprisService::clientPositionMs() const
{
    if (playbackStatus() != "Playing") return m_clientPositionMs;
    return m_clientPositionMs + std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - m_clientPositionAt).count();
}

void MprisService::rebaseClientPosition(std::int64_t positionMs)
{
    m_clientPositionMs = positionMs;
    m_clientPositionAt = std::chrono::steady_clock::now();
}

void MprisService::runSeekRequest(const std::function<void()> &request, std::int64_t targetUsec)
{
    const auto revision = m_trackRevision;
    m_seekRequestActive = true;
    request();
    m_seekRequestActive = false;
    if (revision != m_trackRevision) {
        // A seek to the end moved on to the next song or restarted this one.
        setPositionMs(m_positionMs);
        return;
    }
    m_positionMs = targetUsec / 1000;
    rebaseClientPosition(m_positionMs);
    emitSeeked(targetUsec);
}

void MprisService::setDurationMs(std::int64_t durationMs)
{
    const std::int64_t duration = std::max<std::int64_t>(0, durationMs);
    if (m_durationMs == duration) {
        return;
    }
    m_durationMs = duration;
    emitPropertiesChanged(playerInterface, {"Metadata", "CanSeek"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

void MprisService::setVolume(double volume0To1)
{
    if (!std::isfinite(volume0To1)) {
        return;
    }
    const double volume = std::clamp(volume0To1, 0.0, 1.0);
    if (fuzzyCompareDouble(m_volume, volume)) {
        return;
    }
    m_volume = volume;
    emitPropertiesChanged(playerInterface, {"Volume"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

void MprisService::setQueueCapabilities(bool canGoPrevious, bool canGoNext, bool canPlay)
{
    m_canGoPrevious = canGoPrevious;
    m_canGoNext = canGoNext;
    m_canPlay = canPlay;
    emitPropertiesChanged(playerInterface, {"CanGoPrevious", "CanGoNext", "CanPlay"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

std::string MprisService::loopStatus() const
{
    switch (m_repeatMode) {
    case RepeatMode::One:
        return "Track";
    case RepeatMode::All:
        return "Playlist";
    case RepeatMode::Off:
        break;
    }
    return "None";
}

bool MprisService::shuffle() const
{
    return m_shuffleMode != ShuffleMode::Off;
}

std::string MprisService::currentTrackObjectPath() const
{
    return trackObjectPath(m_track);
}

void MprisService::setRepeatMode(RepeatMode mode)
{
    if (m_repeatMode == mode) {
        return;
    }
    m_repeatMode = mode;
    emitPropertiesChanged(playerInterface, {"LoopStatus"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

void MprisService::setShuffleMode(ShuffleMode mode)
{
    if (m_shuffleMode == mode) {
        return;
    }
    const bool wasShuffling = m_shuffleMode != ShuffleMode::Off;
    m_shuffleMode = mode;
    // MPRIS exposes only a bool, so its Shuffle signal fires only when the
    // on/off state flips; the custom JSON distinguishes queue/library/radio, so
    // it refreshes on any mode change.
    if (wasShuffling != (m_shuffleMode != ShuffleMode::Off)) {
        emitPropertiesChanged(playerInterface, {"Shuffle"});
    }
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

void MprisService::emitPropertiesChanged(const char *interfaceName, std::initializer_list<const char *> names)
{
    if (!m_registered || !m_bus || !m_bus->bus || names.size() == 0) {
        return;
    }
    std::vector<char *> strv;
    strv.reserve(names.size() + 1);
    for (const char *name : names) {
        strv.push_back(const_cast<char *>(name));
    }
    strv.push_back(nullptr);
    (void)sd_bus_emit_properties_changed_strv(m_bus->bus, objectPath, interfaceName, strv.data());
    m_bus->driver.flush();
}

void MprisService::emitSeeked(std::int64_t positionUsec)
{
    if (!m_registered || !m_bus || !m_bus->bus) {
        return;
    }
    (void)sd_bus_emit_signal(m_bus->bus, objectPath, playerInterface, "Seeked", "x", positionUsec);
    m_bus->driver.flush();
}

muzaiten::native::Json MprisService::buildMetadata(const Track &track) const
{
    using muzaiten::native::Json;
    Json map = Json::object();
    map["mpris:trackid"] = trackObjectPath(track);
    if (track.durationMs > 0 || m_durationMs > 0) {
        map["mpris:length"] = msToUsec(track.durationMs > 0 ? track.durationMs : m_durationMs);
    }
    if (const auto path = TrackJson::publicPath(track.path); !path.empty()) {
        map["xesam:url"] = (track.hasServiceSource() || isExtensionMedia(path))
            ? path
            : muzaiten::native::fileUrlFromLocalPath(path);
    }
    const std::string title = titleForTrack(track);
    if (!title.empty()) {
        map["xesam:title"] = title;
    }
    const std::string artist = artistForTrack(track);
    if (!artist.empty()) {
        map["xesam:artist"] = Json::array({artist});
    }
    if (const std::string albumArtist = muzaiten::native::trimUnicode(track.albumArtistName); !albumArtist.empty()) {
        map["xesam:albumArtist"] = Json::array({albumArtist});
    }
    if (const std::string album = muzaiten::native::trimUnicode(track.albumTitle); !album.empty()) {
        map["xesam:album"] = album;
    }
    if (track.trackNumber > 0) {
        map["xesam:trackNumber"] = track.trackNumber;
    }
    if (const std::string date = muzaiten::native::trimUnicode(track.date); !date.empty()) {
        map["xesam:contentCreated"] = date;
    }
    if (track.effectiveRating0To100 >= 0) {
        map["xesam:userRating"] = static_cast<double>(track.effectiveRating0To100) / 100.0;
    }
    if (const std::string artworkUrl = muzaiten::native::trimUnicode(m_artworkUrl); !artworkUrl.empty()) {
        map["mpris:artUrl"] = artworkUrl;
    }
    return map;
}

void MprisService::setArtworkUrl(const std::string &url)
{
    if (m_artworkUrl == url) {
        return;
    }
    m_artworkUrl = url;
    if (!m_registered) {
        return;
    }
    emitPropertiesChanged(playerInterface, {"Metadata"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

std::string MprisService::currentTrackJson(PlaybackBackend::State state) const
{
    using muzaiten::native::Json;
    const Track &track = m_track;
    const std::int64_t durationMs = track.durationMs > 0 ? track.durationMs : m_durationMs;
    const std::int64_t elapsedMs = std::clamp(m_positionMs, std::int64_t{0}, std::max<std::int64_t>(0, durationMs));
    const double duration = round2(secondsFromMs(durationMs));
    const double elapsed = round2(secondsFromMs(elapsedMs));
    const double elapsedPercent = round2(duration > 0.0 ? (elapsed / duration) * 100.0 : 0.0);

    Json player{
        {"name", "muzaiten"},
        {"identity", MUZAITEN_APP_NAME},
        {"source", std::string(muzaitenPlayerInterface)},
    };

    Json playback{
        {"state", stateName(state)},
        {"duration", duration},
        {"elapsed", elapsed},
        {"elapsed_percent", elapsedPercent},
        {"volume", static_cast<int>(std::lround(m_volume * 100.0))},
        {"repeat", repeatModeName(m_repeatMode)},
        {"shuffle", shuffleModeName(m_shuffleMode)},
        {"can_go_next", m_canGoNext},
        {"can_go_previous", m_canGoPrevious},
        {"can_play", m_canPlay},
        {"can_pause", canPause()},
        {"can_seek", canSeek()},
    };

    Json musicbrainz = Json::object();
    insertString(musicbrainz, "artist_id", track.musicBrainz.artistId);
    insertString(musicbrainz, "album_artist_id", track.musicBrainz.albumArtistId);
    insertString(musicbrainz, "release_id", track.musicBrainz.releaseId);
    insertString(musicbrainz, "release_group_id", track.musicBrainz.releaseGroupId);
    insertString(musicbrainz, "recording_id", track.musicBrainz.recordingId);
    insertString(musicbrainz, "track_id", track.musicBrainz.trackId);
    insertString(musicbrainz, "work_id", track.musicBrainz.workId);

    Json trackObj = Json::object();
    insertString(trackObj, "title", titleForTrack(track));
    insertString(trackObj, "artist", artistForTrack(track));
    insertString(trackObj, "album_artist", track.albumArtistName);
    insertString(trackObj, "album", track.albumTitle);
    insertString(trackObj, "date", track.date);
    insertString(trackObj, "original_date", track.originalDate);
    insertPositive(trackObj, "track_number", track.trackNumber);
    insertPositive(trackObj, "track_total", track.trackTotal);
    insertPositive(trackObj, "disc_number", track.discNumber);
    insertPositive(trackObj, "disc_total", track.discTotal);
    // Rich scanned tags from the metadata blob (muzaiten-only; absent over plain MPRIS).
    insertString(trackObj, "genre", metaJoined(m_currentMeta, "GENRE"));
    insertString(trackObj, "composer", metaJoined(m_currentMeta, "COMPOSER"));
    insertString(trackObj, "conductor", metaJoined(m_currentMeta, "CONDUCTOR"));
    insertString(trackObj, "label", metaFirst(m_currentMeta, "LABEL"));
    insertString(trackObj, "catalog_number", metaFirst(m_currentMeta, "CATALOGNUMBER"));
    insertString(trackObj, "isrc", metaFirst(m_currentMeta, "ISRC"));
    insertString(trackObj, "work", metaFirst(m_currentMeta, "WORK"));
    insertString(trackObj, "movement", metaFirst(m_currentMeta, "MOVEMENTNAME"));
    const std::string bpmStr = metaFirst(m_currentMeta, "BPM");
    if (!bpmStr.empty()) {
        int bpm = 0;
        const auto [ptr, ec] = std::from_chars(bpmStr.data(), bpmStr.data() + bpmStr.size(), bpm);
        if (ec == std::errc() && ptr == bpmStr.data() + bpmStr.size()) {
            insertPositive(trackObj, "bpm", bpm);
        }
    }
    // Sort/reading names: Latin transliterations (incl. Classical Extras *SORTEN)
    // for non-Latin scripts. The four primaries come from the (already-combined)
    // columns; composer sort from the blob.
    Json sort = Json::object();
    insertString(sort, "title", track.titleSort);
    insertString(sort, "artist", track.artistSort);
    insertString(sort, "album_artist", track.albumArtistSort);
    insertString(sort, "album", track.albumSort);
    insertString(sort, "composer", metaSort(m_currentMeta, "COMPOSERSORT"));
    if (!sort.empty()) {
        trackObj["sort"] = std::move(sort);
    }
    if (!musicbrainz.empty()) {
        trackObj["musicbrainz"] = std::move(musicbrainz);
    }
    if (const std::string artworkUrl = muzaiten::native::trimUnicode(m_artworkUrl); !artworkUrl.empty()) {
        insertString(trackObj, "artwork_url", artworkUrl);
    }

    Json audio = Json::object();
    if (const auto rendition = (m_player != nullptr && m_playerAlive)
            ? m_player->activeSource().unverifiedRenditionFor(track) : std::nullopt) {
        audio = rendition->toJson();
        audio["verified"] = false;
    } else {
        insertString(audio, "codec", track.codec);
        insertPositive(audio, "sample_rate_hz", track.sampleRateHz);
        insertPositive(audio, "bitrate_kbps", track.bitrateKbps);
        insertPositive(audio, "channels", track.channels);
        insertPositive(audio, "bit_depth", track.bitDepth);
    }
    Json replaygain = Json::object();
    insertString(replaygain, "track_gain", metaFirst(m_currentMeta, "REPLAYGAIN_TRACK_GAIN"));
    insertString(replaygain, "track_peak", metaFirst(m_currentMeta, "REPLAYGAIN_TRACK_PEAK"));
    insertString(replaygain, "album_gain", metaFirst(m_currentMeta, "REPLAYGAIN_ALBUM_GAIN"));
    insertString(replaygain, "album_peak", metaFirst(m_currentMeta, "REPLAYGAIN_ALBUM_PEAK"));
    if (!replaygain.empty()) {
        audio["replaygain"] = std::move(replaygain);
    }

    Json library = Json::object();
    if (track.rating0To100 >= 0) {
        library["rating"] = track.rating0To100;
        library["rating_stars"] = round2(track.rating0To100 / 20.0);
    }
    if (track.effectiveRating0To100 >= 0) {
        library["effective_rating"] = track.effectiveRating0To100;
        library["effective_rating_stars"] = round2(track.effectiveRating0To100 / 20.0);
    }
    library["rating_source"] = ratingSourceName(track.ratingSource);
    library["has_user_rating"] = track.hasUserRating;
    insertPositive(library, "play_count", track.playCount);

    Json file = Json::object();
    const auto path = TrackJson::publicPath(track.path);
    if (!path.empty()) {
        const bool serviceTrack = track.hasServiceSource() || isExtensionMedia(path);
        insertString(file, "path", path);
        insertString(file, "url",
                     serviceTrack ? path : muzaiten::native::fileUrlFromLocalPath(path));
        if (!serviceTrack) {
            insertString(file, "parent_dir", track.parentDir);
            insertString(file, "name", track.filename);
        }
    }
    insertPositive(file, "size", track.fileSize);
    insertPositive(file, "mtime", track.fileMtime);

    Json root{
        {"player", std::move(player)},
        {"playback", std::move(playback)},
        {"track", std::move(trackObj)},
        {"audio", std::move(audio)},
        {"library", std::move(library)},
        {"file", std::move(file)},
    };
    const auto portable = TrackJson::portable(track);
    if (!portable.empty()) root["portable"] = portable;
    return muzaiten::native::dumpJson(root);
}

std::string MprisService::trackObjectPath(const Track &track) const
{
    if (track.path.empty()) {
        return "/org/mpris/MediaPlayer2/TrackList/NoTrack";
    }
    std::string key = track.queueOccurrenceId;
    if (key.empty() && track.localCatalogue) key = track.localCatalogue->recording;
    if (key.empty() && track.localFile) key = track.localFile->id;
    if (key.empty()) key = TrackJson::publicPath(track.path);
    if (key.empty()) return "/org/mpris/MediaPlayer2/TrackList/NoTrack";
    const std::string hash = muzaiten::native::sha256Hex(key);
    return "/org/mpris/MediaPlayer2/TrackList/" + hash;
}
