#pragma once

#include "core/MetadataBlob.h"
#include "core/Track.h"
#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Signal.h"
#include "playback/PlaybackBackend.h"
#include "player/PlayerCore.h"

#include <initializer_list>
#include <memory>

class Database;

class MprisService final {
public:
    explicit MprisService(bool registerImmediately = true, PlayerCore *player = nullptr,
                          muzaiten::native::EventLoop *loop = nullptr);
    ~MprisService();

    MprisService(const MprisService &) = delete;
    MprisService &operator=(const MprisService &) = delete;

    [[nodiscard]] muzaiten::native::AliveToken aliveToken() const noexcept { return m_alive.token(); }
    void registerService();
    void unregisterService();

    // Optional: lets the service enrich the current track with the full scanned
    // record (audio props, MusicBrainz, sort/reading names, blob tags) for the
    // custom CurrentTrackJson. Read-only; not owned.
    void setDatabase(const Database *database);

    bool isRegistered() const;
    QString serviceName() const;

    QString playbackStatus() const;
    muzaiten::native::Json metadata() const;
    QString currentTrackJson() const;
    QString currentTrackJson(PlaybackBackend::State state) const;
    double volume() const;
    qlonglong positionUsec() const;
    qlonglong durationUsec() const;
    bool canGoNext() const;
    bool canGoPrevious() const;
    bool canPlay() const;
    bool canPause() const;
    bool canSeek() const;
    // MPRIS LoopStatus: "None" / "Track" / "Playlist".
    QString loopStatus() const;
    bool shuffle() const;
    QString currentTrackObjectPath() const;

    void setTrack(const Track &track, MetadataBlob::FullMetadata metadata = {});
    void setPlaybackState(PlaybackBackend::State state);
    void setPositionMs(qint64 positionMs);
    void setDurationMs(qint64 durationMs);
    void setVolume(double volume0To1);
    void setQueueCapabilities(bool canGoPrevious, bool canGoNext, bool canPlay);
    void setRepeatMode(RepeatMode mode);
    void setShuffleMode(ShuffleMode mode);
    void setArtworkUrl(const QString &url);

    muzaiten::native::Signal<> raiseRequested;
    muzaiten::native::Signal<RepeatMode> repeatModeRequested;
    muzaiten::native::Signal<ShuffleMode> shuffleModeRequested;
    muzaiten::native::Signal<> nextRequested;
    muzaiten::native::Signal<> previousRequested;
    muzaiten::native::Signal<> pauseRequested;
    muzaiten::native::Signal<> playPauseRequested;
    muzaiten::native::Signal<> stopRequested;
    muzaiten::native::Signal<> playRequested;
    muzaiten::native::Signal<qint64> seekRequested;
    muzaiten::native::Signal<qint64> relativeSeekRequested;
    muzaiten::native::Signal<double> volumeRequested;

private:
    struct BusState;

    void emitPropertiesChanged(const char *interfaceName, std::initializer_list<const char *> names);
    void emitSeeked(qlonglong positionUsec);
    muzaiten::native::Json buildMetadata(const Track &track) const;

    QString trackObjectPath(const Track &track) const;

    muzaiten::native::EventLoop *m_loop = nullptr;
    muzaiten::native::AliveGuard m_alive;
    const Database *m_database = nullptr;
    PlayerCore *m_player = nullptr;
    muzaiten::native::AliveToken m_playerAlive;
    std::unique_ptr<BusState> m_bus;
    QString m_serviceName;
    bool m_registered = false;
    bool m_serviceRegistered = false;
    bool m_objectRegistered = false;
    Track m_track;
    MetadataBlob::FullMetadata m_currentMeta;  // decoded blob for m_track (rich tags)
    PlaybackBackend::State m_state = PlaybackBackend::State::Stopped;
    qint64 m_positionMs = 0;
    qint64 m_durationMs = 0;
    double m_volume = 1.0;
    bool m_canGoPrevious = false;
    bool m_canGoNext = false;
    bool m_canPlay = false;
    RepeatMode m_repeatMode = RepeatMode::Off;
    ShuffleMode m_shuffleMode = ShuffleMode::Off;
    QString m_artworkUrl;
};
