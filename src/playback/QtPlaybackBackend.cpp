#include "playback/QtPlaybackBackend.h"

#include "playback/PlaybackRedaction.h"

#include <QAudioOutput>
#include <QMediaPlayer>

#include <algorithm>

namespace {

PlaybackBackend::State toBackendState(QMediaPlayer::PlaybackState state)
{
    switch (state) {
    case QMediaPlayer::StoppedState:
        return PlaybackBackend::State::Stopped;
    case QMediaPlayer::PlayingState:
        return PlaybackBackend::State::Playing;
    case QMediaPlayer::PausedState:
        return PlaybackBackend::State::Paused;
    }
    return PlaybackBackend::State::Stopped;
}

} // namespace

QtPlaybackBackend::QtPlaybackBackend(QObject *parent)
    : PlaybackBackend(parent)
{
    m_audioOutput = new QAudioOutput(this);
    m_audioOutput->setVolume(1.0);

    m_player = new QMediaPlayer(this);
    m_player->setAudioOutput(m_audioOutput);

    connect(m_player, &QMediaPlayer::positionChanged, this, &PlaybackBackend::positionChanged);
    connect(m_player, &QMediaPlayer::durationChanged, this, &PlaybackBackend::durationChanged);
    connect(m_player, &QMediaPlayer::playbackStateChanged, this, [this](QMediaPlayer::PlaybackState state) {
        m_state = toBackendState(state);
        emit stateChanged(m_state);
    });
    connect(m_player, &QMediaPlayer::mediaStatusChanged, this, [this](QMediaPlayer::MediaStatus status) {
        if (status == QMediaPlayer::EndOfMedia) {
            emit finished();
        }
    });
    connect(m_player, &QMediaPlayer::errorOccurred, this, [this](QMediaPlayer::Error, const QString &errorString) {
        m_state = State::Error;
        emit stateChanged(m_state);
        QStringList sources = m_redactedSourceUris;
        sources.append(QString::fromUtf8(m_player->source().toEncoded()));
        emit errorOccurred(PlaybackRedaction::error(errorString, sources, !m_redactedSourceUris.isEmpty()));
    });
}

void QtPlaybackBackend::setProfile(const PlaybackProfile &profile)
{
    m_profile = profile;
    // Qt Multimedia always plays through the system's default output.
    emit technicalInfoChanged(outputStatus().route == OutputStatus::Route::Unsupported
                                  ? QStringLiteral("Qt Multimedia backend: cannot choose an output; "
                                                   "playing through the system default")
                                  : QStringLiteral("Qt Multimedia backend"));
    emit outputStatusChanged();
}

OutputStatus QtPlaybackBackend::outputStatus() const
{
    OutputStatus status;
    status.transport = QStringLiteral("Qt Multimedia");
    status.preferredEndpoint = m_profile.mode == QStringLiteral("bit-perfect") ? QString() : m_profile.sharedEndpoint;
    status.preferredLabel = status.preferredEndpoint.isEmpty() ? QString() : m_profile.sharedEndpointLabel;
    const bool destinationConfigured = m_profile.mode == QStringLiteral("bit-perfect")
        || !m_profile.sharedEndpoint.isEmpty();
    status.route = destinationConfigured ? OutputStatus::Route::Unsupported : OutputStatus::Route::System;
    return status;
}

void QtPlaybackBackend::play(const QUrl &url)
{
    if (url.isEmpty()) {
        return;
    }
    noteTransportRequest();
    m_player->setSource(url);
    m_player->play();
}

void QtPlaybackBackend::loadPaused(const QUrl &url)
{
    if (url.isEmpty()) {
        return;
    }
    noteTransportRequest();
    m_player->setSource(url);
    m_player->pause();
}

void QtPlaybackBackend::setSourceIdentity(const QString &stableMediaUri, const QUrl &resolvedUrl)
{
    const QString uri = QString::fromUtf8(resolvedUrl.toEncoded());
    const QString current = QString::fromUtf8(m_player->source().toEncoded());
    m_redactedSourceUris.removeIf([&current, &uri](const QString &registered) { return registered != current && registered != uri; });
    if (stableMediaUri.startsWith(QStringLiteral("muzaiten-ext:")) || PlaybackRedaction::isRemote(uri)) {
        m_redactedSourceUris.removeAll(uri);
        m_redactedSourceUris.append(uri);
    }
}

void QtPlaybackBackend::prepareNext(const QUrl &url)
{
    Q_UNUSED(url)
}

void QtPlaybackBackend::pause()
{
    m_player->pause();
}

void QtPlaybackBackend::resume()
{
    m_player->play();
}

void QtPlaybackBackend::stop()
{
    noteTransportRequest();
    m_player->stop();
}

void QtPlaybackBackend::seek(qint64 positionMs)
{
    noteTransportRequest();
    m_player->setPosition(positionMs);
}

void QtPlaybackBackend::setVolume(double volume0To1)
{
    m_audioOutput->setVolume(static_cast<float>(std::clamp(volume0To1, 0.0, 1.0)));
}

PlaybackBackend::State QtPlaybackBackend::state() const
{
    return m_state;
}

bool QtPlaybackBackend::hasSource() const
{
    return !m_player->source().isEmpty();
}

qint64 QtPlaybackBackend::position() const
{
    return m_player->position();
}

qint64 QtPlaybackBackend::duration() const
{
    return m_player->duration();
}
