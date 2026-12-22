#include "mpris/MprisService.h"

#include "core/QtEventLoopBridge.h"
#include "core/SdBusLoopDriver.h"
#include "core/TrackJson.h"
#include "core/Version.h"
#include "db/Database.h"
#include "native/Crypto.h"
#include "native/Fs.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <systemd/sd-bus.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <vector>

namespace {
constexpr auto objectPath = "/org/mpris/MediaPlayer2";
constexpr auto rootInterface = "org.mpris.MediaPlayer2";
constexpr auto playerInterface = "org.mpris.MediaPlayer2.Player";
constexpr auto muzaitenPlayerInterface = "org.muzaiten.Player";

qlonglong msToUsec(qint64 value)
{
    return static_cast<qlonglong>(std::max<qint64>(0, value) * 1000);
}

QString titleForTrack(const Track &track)
{
    if (!track.title.trimmed().isEmpty()) {
        return track.title.trimmed();
    }
    const auto path = TrackJson::publicPath(track.path);
    if (path.isEmpty() || track.hasServiceSource() || isExtensionMedia(path)) return {};
    return track.filename.trimmed().isEmpty()
        ? QString::fromStdString(std::filesystem::path(path.toStdString()).filename().string())
        : track.filename.trimmed();
}

QString artistForTrack(const Track &track)
{
    return track.artistName.trimmed().isEmpty() ? track.albumArtistName.trimmed() : track.artistName.trimmed();
}

double secondsFromMs(qint64 value)
{
    return static_cast<double>(std::max<qint64>(0, value)) / 1000.0;
}

// Trim emitted doubles to 2 decimals; nothing in the status JSON (seconds,
// percent, star ratings) is meaningful beyond centisecond / 0.01 precision.
double round2(double value)
{
    return std::round(value * 100.0) / 100.0;
}

// These spellings are persisted in status JSON. See sourceName() in
// db/Database.cpp for the separately persisted DB-column spellings; they must
// not be unified.
QString ratingSourceName(Rating::Source source)
{
    switch (source) {
    case Rating::Source::None:
        return QStringLiteral("none");
    case Rating::Source::MusicBeeCompatible:
        return QStringLiteral("musicbee_compatible");
    case Rating::Source::VorbisRating:
        return QStringLiteral("vorbis_rating");
    case Rating::Source::Id3Popularimeter:
        return QStringLiteral("id3_popularimeter");
    case Rating::Source::Mp4Rate:
        return QStringLiteral("mp4_rate");
    case Rating::Source::Unknown:
        return QStringLiteral("unknown");
    }
    return QStringLiteral("unknown");
}

QString stateName(PlaybackBackend::State state)
{
    switch (state) {
    case PlaybackBackend::State::Playing:
        return QStringLiteral("playing");
    case PlaybackBackend::State::Buffering:
        return QStringLiteral("buffering");
    case PlaybackBackend::State::Paused:
        return QStringLiteral("paused");
    case PlaybackBackend::State::Stopped:
        return QStringLiteral("stopped");
    case PlaybackBackend::State::Error:
        return QStringLiteral("error");
    }
    return QStringLiteral("stopped");
}

QString repeatModeName(RepeatMode mode)
{
    switch (mode) {
    case RepeatMode::One:
        return QStringLiteral("one");
    case RepeatMode::All:
        return QStringLiteral("all");
    case RepeatMode::Off:
        break;
    }
    return QStringLiteral("off");
}

QString shuffleModeName(ShuffleMode mode)
{
    switch (mode) {
    case ShuffleMode::Queue:
        return QStringLiteral("queue");
    case ShuffleMode::Library:
        return QStringLiteral("library");
    case ShuffleMode::Radio:
        return QStringLiteral("radio");
    case ShuffleMode::Off:
        break;
    }
    return QStringLiteral("off");
}

void insertString(QJsonObject &object, const QString &key, const QString &value)
{
    const QString trimmed = value.trimmed();
    if (!trimmed.isEmpty()) {
        object.insert(key, trimmed);
    }
}

void insertPositive(QJsonObject &object, const QString &key, qint64 value)
{
    if (value > 0) {
        object.insert(key, value);
    }
}

// First non-empty value of a blob tag (TagLib PropertyMap uppercase key).
QString metaFirst(const MetadataBlob::FullMetadata &meta, const QString &key)
{
    const auto it = meta.tags.constFind(key);
    if (it == meta.tags.constEnd()) {
        return {};
    }
    for (const QString &value : *it) {
        if (!value.trimmed().isEmpty()) {
            return value.trimmed();
        }
    }
    return {};
}

// All values of a multi-valued blob tag (e.g. GENRE, COMPOSER), joined.
QString metaJoined(const MetadataBlob::FullMetadata &meta, const QString &key)
{
    const auto it = meta.tags.constFind(key);
    if (it == meta.tags.constEnd()) {
        return {};
    }
    QStringList parts;
    for (const QString &value : *it) {
        if (!value.trimmed().isEmpty()) {
            parts.append(value.trimmed());
        }
    }
    return parts.join(QStringLiteral(", "));
}

// Combine the standard *SORT reading with the Classical Extras *SORTEN latin
// transliteration, mirroring TagReader's column logic for non-Latin scripts.
QString metaSort(const MetadataBlob::FullMetadata &meta, const QString &key)
{
    const QString primary = metaFirst(meta, key);
    const QString latin = metaFirst(meta, key + QStringLiteral("EN"));
    if (latin.isEmpty() || latin == primary) {
        return primary;
    }
    return primary.isEmpty() ? latin : primary + QLatin1Char(' ') + latin;
}

int appendUtf8String(sd_bus_message *reply, const QString &value)
{
    const QByteArray utf8 = value.toUtf8();
    return sd_bus_message_append_basic(reply, 's', utf8.constData());
}

int appendMetadataEntryString(sd_bus_message *reply, const char *key, const QString &value)
{
    const QByteArray utf8 = value.toUtf8();
    return sd_bus_message_append(reply, "{sv}", key, "s", utf8.constData());
}

int appendMetadataEntryObjectPath(sd_bus_message *reply, const char *key, const QString &value)
{
    const QByteArray utf8 = value.toUtf8();
    return sd_bus_message_append(reply, "{sv}", key, "o", utf8.constData());
}

int appendMetadataEntryStringArray(sd_bus_message *reply, const char *key, const QString &singleValue)
{
    const QByteArray utf8 = singleValue.toUtf8();
    int r = sd_bus_message_open_container(reply, 'e', "sv");
    if (r < 0) return r;
    r = sd_bus_message_append_basic(reply, 's', key);
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'v', "as");
    if (r < 0) return r;
    r = sd_bus_message_open_container(reply, 'a', "s");
    if (r < 0) return r;
    r = sd_bus_message_append_basic(reply, 's', utf8.constData());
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
    const QString status = QString::fromUtf8(rawStatus ? rawStatus : "");
    if (status == QStringLiteral("Track")) {
        service->repeatModeRequested(RepeatMode::One);
    } else if (status == QStringLiteral("Playlist")) {
        service->repeatModeRequested(RepeatMode::All);
    } else if (status == QStringLiteral("None")) {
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
    service->shuffleModeRequested(on != 0 ? ShuffleMode::Queue : ShuffleMode::Off);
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
    const int64_t pos = static_cast<int64_t>(service->positionUsec());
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
    const QByteArray utf8 = service->currentTrackJson().toUtf8();
    return sd_bus_reply_method_return(m, "s", utf8.constData());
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
        int64_t offsetUsec = 0;
        const int r = sd_bus_message_read(m, "x", &offsetUsec);
        if (r < 0) return r;
        auto *service = static_cast<MprisService *>(userdata);
        if (service->canSeek()) {
            const qlonglong current = service->positionUsec();
            const qlonglong duration = service->durationUsec();
            qlonglong target = 0;
            if (offsetUsec > 0 && current > std::numeric_limits<qlonglong>::max() - offsetUsec) {
                target = duration > 0 ? duration : std::numeric_limits<qlonglong>::max();
            } else if (offsetUsec < 0 && current < std::numeric_limits<qlonglong>::min() - offsetUsec) {
                target = 0;
            } else {
                target = std::max<qlonglong>(0, current + static_cast<qlonglong>(offsetUsec));
                if (duration > 0 && target > duration) {
                    target = duration;
                }
            }
            service->relativeSeekRequested(static_cast<qint64>(offsetUsec / 1000));
            service->emitSeeked(target);
        }
        return sd_bus_reply_method_return(m, "");
    }

    static int onSetPosition(sd_bus_message *m, void *userdata, sd_bus_error *)
    {
        const char *trackId = nullptr;
        int64_t positionUsec = 0;
        const int r = sd_bus_message_read(m, "ox", &trackId, &positionUsec);
        if (r < 0) return r;
        auto *service = static_cast<MprisService *>(userdata);
        const QString trackPath = QString::fromUtf8(trackId ? trackId : "");
        if (service->canSeek() && trackPath == service->currentTrackObjectPath()) {
            const qlonglong duration = service->durationUsec();
            if (positionUsec >= 0 && (duration <= 0 || static_cast<qlonglong>(positionUsec) <= duration)) {
                service->seekRequested(static_cast<qint64>(positionUsec / 1000));
                service->emitSeeked(static_cast<qlonglong>(positionUsec));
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
            const int64_t lengthUsec = static_cast<int64_t>(msToUsec(track.durationMs > 0 ? track.durationMs : service->m_durationMs));
            r = sd_bus_message_append(reply, "{sv}", "mpris:length", "x", lengthUsec);
            if (r < 0) return r;
        }
        if (const auto path = TrackJson::publicPath(track.path); !path.isEmpty()) {
            const QString url = (track.hasServiceSource() || isExtensionMedia(path))
                ? path : QString::fromStdString(muzaiten::native::fileUrlFromLocalPath(path.toStdString()));
            r = appendMetadataEntryString(reply, "xesam:url", url);
            if (r < 0) return r;
        }
        const QString title = titleForTrack(track);
        if (!title.isEmpty()) {
            r = appendMetadataEntryString(reply, "xesam:title", title);
            if (r < 0) return r;
        }
        const QString artist = artistForTrack(track);
        if (!artist.isEmpty()) {
            r = appendMetadataEntryStringArray(reply, "xesam:artist", artist);
            if (r < 0) return r;
        }
        if (!track.albumArtistName.trimmed().isEmpty()) {
            r = appendMetadataEntryStringArray(reply, "xesam:albumArtist", track.albumArtistName.trimmed());
            if (r < 0) return r;
        }
        if (!track.albumTitle.trimmed().isEmpty()) {
            r = appendMetadataEntryString(reply, "xesam:album", track.albumTitle.trimmed());
            if (r < 0) return r;
        }
        if (track.trackNumber > 0) {
            const int32_t trackNum = static_cast<int32_t>(track.trackNumber);
            r = sd_bus_message_append(reply, "{sv}", "xesam:trackNumber", "i", trackNum);
            if (r < 0) return r;
        }
        if (!track.date.trimmed().isEmpty()) {
            r = appendMetadataEntryString(reply, "xesam:contentCreated", track.date.trimmed());
            if (r < 0) return r;
        }
        if (track.effectiveRating0To100 >= 0) {
            const double rating = static_cast<double>(track.effectiveRating0To100) / 100.0;
            r = sd_bus_message_append(reply, "{sv}", "xesam:userRating", "d", rating);
            if (r < 0) return r;
        }
        if (!service->m_artworkUrl.trimmed().isEmpty()) {
            r = appendMetadataEntryString(reply, "mpris:artUrl", service->m_artworkUrl.trimmed());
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
    : m_loop(loop != nullptr ? loop : &muzaiten::core::currentOrQtBridgedEventLoop())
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
        if (m_serviceRegistered && m_bus->bus && !m_serviceName.isEmpty()) {
            (void)sd_bus_release_name(m_bus->bus, m_serviceName.toUtf8().constData());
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
        const QString baseName = QStringLiteral("org.mpris.MediaPlayer2.muzaiten");
        m_serviceName = baseName;
        m_serviceRegistered = sd_bus_request_name(state->bus, m_serviceName.toUtf8().constData(), 0) >= 0;
        if (!m_serviceRegistered) {
            m_serviceName = QStringLiteral("%1.instance%2").arg(baseName).arg(QCoreApplication::applicationPid());
            m_serviceRegistered = sd_bus_request_name(state->bus, m_serviceName.toUtf8().constData(), 0) >= 0;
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

QString MprisService::serviceName() const
{
    return m_serviceName;
}

QString MprisService::playbackStatus() const
{
    switch (m_state) {
    case PlaybackBackend::State::Playing:
    case PlaybackBackend::State::Buffering:
        return QStringLiteral("Playing");
    case PlaybackBackend::State::Paused:
        return QStringLiteral("Paused");
    case PlaybackBackend::State::Stopped:
    case PlaybackBackend::State::Error:
        return QStringLiteral("Stopped");
    }
    return QStringLiteral("Stopped");
}

QJsonObject MprisService::metadata() const
{
    return buildMetadata(m_track);
}

QString MprisService::currentTrackJson() const
{
    return currentTrackJson(m_state);
}

double MprisService::volume() const
{
    return m_volume;
}

qlonglong MprisService::positionUsec() const
{
    return msToUsec(m_positionMs);
}

qlonglong MprisService::durationUsec() const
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
    return m_state == PlaybackBackend::State::Playing || m_state == PlaybackBackend::State::Buffering;
}

bool MprisService::canSeek() const
{
    return m_durationMs > 0;
}

void MprisService::setTrack(const Track &track, MetadataBlob::FullMetadata captured)
{
    m_track = track;
    m_currentMeta = std::move(captured);
    if (m_database != nullptr && !TrackJson::publicPath(track.path).isEmpty() && !track.hasServiceSource()) {
        // The queue/album loaders build a light Track; pull the full scanned
        // record so the rich sections (audio, MusicBrainz, sort names, blob
        // tags) are actually populated for the now-playing track.
        m_database->enrichTrackForStatus(m_track);
        m_currentMeta = m_database->fullMetadata(m_track.path);
    }
    // recording/track/release ids come from columns; the rest of the MB set
    // lives only in the scanned blob.
    if (m_track.musicBrainz.artistId.isEmpty()) {
        m_track.musicBrainz.artistId = metaFirst(m_currentMeta, QStringLiteral("MUSICBRAINZ_ARTISTID"));
    }
    if (m_track.musicBrainz.albumArtistId.isEmpty()) {
        m_track.musicBrainz.albumArtistId = metaFirst(m_currentMeta, QStringLiteral("MUSICBRAINZ_ALBUMARTISTID"));
    }
    if (m_track.musicBrainz.releaseGroupId.isEmpty()) {
        m_track.musicBrainz.releaseGroupId = metaFirst(m_currentMeta, QStringLiteral("MUSICBRAINZ_RELEASEGROUPID"));
    }
    if (m_track.musicBrainz.workId.isEmpty()) {
        m_track.musicBrainz.workId = metaFirst(m_currentMeta, QStringLiteral("MUSICBRAINZ_WORKID"));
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
    m_state = state;
    emitPropertiesChanged(playerInterface, {"PlaybackStatus", "CanPause"});
    emitPropertiesChanged(muzaitenPlayerInterface, {"CurrentTrackJson"});
}

void MprisService::setPositionMs(qint64 positionMs)
{
    m_positionMs = std::max<qint64>(0, positionMs);
}

void MprisService::setDurationMs(qint64 durationMs)
{
    const qint64 duration = std::max<qint64>(0, durationMs);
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
    if (qFuzzyCompare(m_volume, volume)) {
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

QString MprisService::loopStatus() const
{
    switch (m_repeatMode) {
    case RepeatMode::One:
        return QStringLiteral("Track");
    case RepeatMode::All:
        return QStringLiteral("Playlist");
    case RepeatMode::Off:
        break;
    }
    return QStringLiteral("None");
}

bool MprisService::shuffle() const
{
    return m_shuffleMode != ShuffleMode::Off;
}

QString MprisService::currentTrackObjectPath() const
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

void MprisService::emitSeeked(qlonglong positionUsec)
{
    if (!m_registered || !m_bus || !m_bus->bus) {
        return;
    }
    (void)sd_bus_emit_signal(m_bus->bus, objectPath, playerInterface, "Seeked", "x",
                             static_cast<int64_t>(positionUsec));
    m_bus->driver.flush();
}

QJsonObject MprisService::buildMetadata(const Track &track) const
{
    QJsonObject map;
    map.insert(QStringLiteral("mpris:trackid"), trackObjectPath(track));
    if (track.durationMs > 0 || m_durationMs > 0) {
        map.insert(QStringLiteral("mpris:length"), static_cast<qint64>(msToUsec(track.durationMs > 0 ? track.durationMs : m_durationMs)));
    }
    if (const auto path = TrackJson::publicPath(track.path); !path.isEmpty()) {
        map.insert(QStringLiteral("xesam:url"),
                   (track.hasServiceSource() || isExtensionMedia(path))
                       ? path
                       : QString::fromStdString(muzaiten::native::fileUrlFromLocalPath(path.toStdString())));
    }
    const QString title = titleForTrack(track);
    if (!title.isEmpty()) {
        map.insert(QStringLiteral("xesam:title"), title);
    }
    const QString artist = artistForTrack(track);
    if (!artist.isEmpty()) {
        map.insert(QStringLiteral("xesam:artist"), QJsonArray{artist});
    }
    if (!track.albumArtistName.trimmed().isEmpty()) {
        map.insert(QStringLiteral("xesam:albumArtist"), QJsonArray{track.albumArtistName.trimmed()});
    }
    if (!track.albumTitle.trimmed().isEmpty()) {
        map.insert(QStringLiteral("xesam:album"), track.albumTitle.trimmed());
    }
    if (track.trackNumber > 0) {
        map.insert(QStringLiteral("xesam:trackNumber"), track.trackNumber);
    }
    if (!track.date.trimmed().isEmpty()) {
        map.insert(QStringLiteral("xesam:contentCreated"), track.date.trimmed());
    }
    if (track.effectiveRating0To100 >= 0) {
        map.insert(QStringLiteral("xesam:userRating"), static_cast<double>(track.effectiveRating0To100) / 100.0);
    }
    if (!m_artworkUrl.trimmed().isEmpty()) {
        map.insert(QStringLiteral("mpris:artUrl"), m_artworkUrl.trimmed());
    }
    return map;
}

void MprisService::setArtworkUrl(const QString &url)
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

QString MprisService::currentTrackJson(PlaybackBackend::State state) const
{
    const Track &track = m_track;
    const qint64 durationMs = track.durationMs > 0 ? track.durationMs : m_durationMs;
    const qint64 elapsedMs = std::clamp(m_positionMs, qint64{0}, std::max<qint64>(0, durationMs));
    const double duration = round2(secondsFromMs(durationMs));
    const double elapsed = round2(secondsFromMs(elapsedMs));
    const double elapsedPercent = round2(duration > 0.0 ? (elapsed / duration) * 100.0 : 0.0);

    QJsonObject player;
    player.insert(QStringLiteral("name"), QStringLiteral("muzaiten"));
    player.insert(QStringLiteral("identity"), QStringLiteral(MUZAITEN_APP_NAME));
    player.insert(QStringLiteral("source"), QString::fromLatin1(muzaitenPlayerInterface));

    QJsonObject playback;
    playback.insert(QStringLiteral("state"), stateName(state));
    playback.insert(QStringLiteral("duration"), duration);
    playback.insert(QStringLiteral("elapsed"), elapsed);
    playback.insert(QStringLiteral("elapsed_percent"), elapsedPercent);
    playback.insert(QStringLiteral("volume"), static_cast<int>(std::lround(m_volume * 100.0)));
    playback.insert(QStringLiteral("repeat"), repeatModeName(m_repeatMode));
    playback.insert(QStringLiteral("shuffle"), shuffleModeName(m_shuffleMode));
    playback.insert(QStringLiteral("can_go_next"), m_canGoNext);
    playback.insert(QStringLiteral("can_go_previous"), m_canGoPrevious);
    playback.insert(QStringLiteral("can_play"), m_canPlay);
    playback.insert(QStringLiteral("can_pause"), canPause());
    playback.insert(QStringLiteral("can_seek"), canSeek());

    QJsonObject musicbrainz;
    insertString(musicbrainz, QStringLiteral("artist_id"), track.musicBrainz.artistId);
    insertString(musicbrainz, QStringLiteral("album_artist_id"), track.musicBrainz.albumArtistId);
    insertString(musicbrainz, QStringLiteral("release_id"), track.musicBrainz.releaseId);
    insertString(musicbrainz, QStringLiteral("release_group_id"), track.musicBrainz.releaseGroupId);
    insertString(musicbrainz, QStringLiteral("recording_id"), track.musicBrainz.recordingId);
    insertString(musicbrainz, QStringLiteral("track_id"), track.musicBrainz.trackId);
    insertString(musicbrainz, QStringLiteral("work_id"), track.musicBrainz.workId);

    QJsonObject trackObj;
    insertString(trackObj, QStringLiteral("title"), titleForTrack(track));
    insertString(trackObj, QStringLiteral("artist"), artistForTrack(track));
    insertString(trackObj, QStringLiteral("album_artist"), track.albumArtistName);
    insertString(trackObj, QStringLiteral("album"), track.albumTitle);
    insertString(trackObj, QStringLiteral("date"), track.date);
    insertString(trackObj, QStringLiteral("original_date"), track.originalDate);
    insertPositive(trackObj, QStringLiteral("track_number"), track.trackNumber);
    insertPositive(trackObj, QStringLiteral("track_total"), track.trackTotal);
    insertPositive(trackObj, QStringLiteral("disc_number"), track.discNumber);
    insertPositive(trackObj, QStringLiteral("disc_total"), track.discTotal);
    // Rich scanned tags from the metadata blob (muzaiten-only; absent over plain MPRIS).
    insertString(trackObj, QStringLiteral("genre"), metaJoined(m_currentMeta, QStringLiteral("GENRE")));
    insertString(trackObj, QStringLiteral("composer"), metaJoined(m_currentMeta, QStringLiteral("COMPOSER")));
    insertString(trackObj, QStringLiteral("conductor"), metaJoined(m_currentMeta, QStringLiteral("CONDUCTOR")));
    insertString(trackObj, QStringLiteral("label"), metaFirst(m_currentMeta, QStringLiteral("LABEL")));
    insertString(trackObj, QStringLiteral("catalog_number"), metaFirst(m_currentMeta, QStringLiteral("CATALOGNUMBER")));
    insertString(trackObj, QStringLiteral("isrc"), metaFirst(m_currentMeta, QStringLiteral("ISRC")));
    insertString(trackObj, QStringLiteral("work"), metaFirst(m_currentMeta, QStringLiteral("WORK")));
    insertString(trackObj, QStringLiteral("movement"), metaFirst(m_currentMeta, QStringLiteral("MOVEMENTNAME")));
    bool bpmOk = false;
    const int bpm = metaFirst(m_currentMeta, QStringLiteral("BPM")).toInt(&bpmOk);
    if (bpmOk) {
        insertPositive(trackObj, QStringLiteral("bpm"), bpm);
    }
    // Sort/reading names: Latin transliterations (incl. Classical Extras *SORTEN)
    // for non-Latin scripts. The four primaries come from the (already-combined)
    // columns; composer sort from the blob.
    QJsonObject sort;
    insertString(sort, QStringLiteral("title"), track.titleSort);
    insertString(sort, QStringLiteral("artist"), track.artistSort);
    insertString(sort, QStringLiteral("album_artist"), track.albumArtistSort);
    insertString(sort, QStringLiteral("album"), track.albumSort);
    insertString(sort, QStringLiteral("composer"), metaSort(m_currentMeta, QStringLiteral("COMPOSERSORT")));
    if (!sort.isEmpty()) {
        trackObj.insert(QStringLiteral("sort"), sort);
    }
    if (!musicbrainz.isEmpty()) {
        trackObj.insert(QStringLiteral("musicbrainz"), musicbrainz);
    }
    if (!m_artworkUrl.trimmed().isEmpty()) {
        insertString(trackObj, QStringLiteral("artwork_url"), m_artworkUrl.trimmed());
    }

    QJsonObject audio;
    if (const auto rendition = (m_player != nullptr && m_playerAlive)
            ? m_player->activeSource().unverifiedRenditionFor(track) : std::nullopt) {
        audio = rendition->toJson();
        audio.insert(QStringLiteral("verified"), false);
    } else {
        insertString(audio, QStringLiteral("codec"), track.codec);
        insertPositive(audio, QStringLiteral("sample_rate_hz"), track.sampleRateHz);
        insertPositive(audio, QStringLiteral("bitrate_kbps"), track.bitrateKbps);
        insertPositive(audio, QStringLiteral("channels"), track.channels);
        insertPositive(audio, QStringLiteral("bit_depth"), track.bitDepth);
    }
    QJsonObject replaygain;
    insertString(replaygain, QStringLiteral("track_gain"), metaFirst(m_currentMeta, QStringLiteral("REPLAYGAIN_TRACK_GAIN")));
    insertString(replaygain, QStringLiteral("track_peak"), metaFirst(m_currentMeta, QStringLiteral("REPLAYGAIN_TRACK_PEAK")));
    insertString(replaygain, QStringLiteral("album_gain"), metaFirst(m_currentMeta, QStringLiteral("REPLAYGAIN_ALBUM_GAIN")));
    insertString(replaygain, QStringLiteral("album_peak"), metaFirst(m_currentMeta, QStringLiteral("REPLAYGAIN_ALBUM_PEAK")));
    if (!replaygain.isEmpty()) {
        audio.insert(QStringLiteral("replaygain"), replaygain);
    }

    QJsonObject library;
    if (track.rating0To100 >= 0) {
        library.insert(QStringLiteral("rating"), track.rating0To100);
        library.insert(QStringLiteral("rating_stars"), round2(track.rating0To100 / 20.0));
    }
    if (track.effectiveRating0To100 >= 0) {
        library.insert(QStringLiteral("effective_rating"), track.effectiveRating0To100);
        library.insert(QStringLiteral("effective_rating_stars"), round2(track.effectiveRating0To100 / 20.0));
    }
    library.insert(QStringLiteral("rating_source"), ratingSourceName(track.ratingSource));
    library.insert(QStringLiteral("has_user_rating"), track.hasUserRating);
    insertPositive(library, QStringLiteral("play_count"), track.playCount);

    QJsonObject file;
    const auto path = TrackJson::publicPath(track.path);
    if (!path.isEmpty()) {
        const bool serviceTrack = track.hasServiceSource() || isExtensionMedia(path);
        insertString(file, QStringLiteral("path"), path);
        insertString(file, QStringLiteral("url"),
                     serviceTrack ? path : QString::fromStdString(muzaiten::native::fileUrlFromLocalPath(path.toStdString())));
        if (!serviceTrack) {
            insertString(file, QStringLiteral("parent_dir"), track.parentDir);
            insertString(file, QStringLiteral("name"), track.filename);
        }
    }
    insertPositive(file, QStringLiteral("size"), track.fileSize);
    insertPositive(file, QStringLiteral("mtime"), track.fileMtime);

    QJsonObject root;
    root.insert(QStringLiteral("player"), player);
    root.insert(QStringLiteral("playback"), playback);
    root.insert(QStringLiteral("track"), trackObj);
    root.insert(QStringLiteral("audio"), audio);
    root.insert(QStringLiteral("library"), library);
    root.insert(QStringLiteral("file"), file);
    const auto portable = TrackJson::portable(track);
    if (!portable.isEmpty()) root.insert(QStringLiteral("portable"), portable);
    return QString::fromUtf8(QJsonDocument(root).toJson(QJsonDocument::Compact));
}

QString MprisService::trackObjectPath(const Track &track) const
{
    if (track.path.isEmpty()) {
        return QStringLiteral("/org/mpris/MediaPlayer2/TrackList/NoTrack");
    }
    QString key = track.queueOccurrenceId;
    if (key.isEmpty() && track.localCatalogue) key = track.localCatalogue->recording;
    if (key.isEmpty() && track.localFile) key = track.localFile->id;
    if (key.isEmpty()) key = TrackJson::publicPath(track.path);
    if (key.isEmpty()) return QStringLiteral("/org/mpris/MediaPlayer2/TrackList/NoTrack");
    const QByteArray utf8 = key.toUtf8();
    const std::string hash = muzaiten::native::sha256Hex(
        std::string_view(utf8.constData(), static_cast<size_t>(utf8.size())));
    return QStringLiteral("/org/mpris/MediaPlayer2/TrackList/%1")
        .arg(QString::fromLatin1(hash.data(), static_cast<qsizetype>(hash.size())));
}
