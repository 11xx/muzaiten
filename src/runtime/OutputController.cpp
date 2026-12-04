#include "runtime/OutputController.h"
#include "playback/SilentOutput.h"

#include "core/ThreadGuard.h"
#include "playback/DirectDeviceResolver.h"

#include <QThread>
#include <QUrl>

#include <algorithm>
#include <utility>

namespace {

class DeviceOwnershipWait final : public QObject {
public:
    DeviceOwnershipWait(std::function<bool(const AudioDeviceControl::Snapshot &)> ready,
                        std::function<bool()> current, std::function<void()> done, QObject *parent)
        : QObject(parent), m_ready(std::move(ready)), m_current(std::move(current)), m_done(std::move(done))
    {
        m_next.setParent(this);
        m_next.setSingleShot(true);
        m_next.setInterval(1000);
        connect(&m_next, &QTimer::timeout, this, &DeviceOwnershipWait::check);
    }

    void check()
    {
        if (m_finished || m_readPending) return;
        if (!m_current()) {
            finish(false);
            return;
        }
        m_readPending = true;
        // Ownership changes need a fresh graph even if another query just read it.
        AudioDeviceControl::invalidateSnapshot();
        AudioDeviceControl::readSnapshot(this, [this](const AudioDeviceControl::Snapshot &graph) {
            m_readPending = false;
            if (m_finished) return;
            if (!m_current()) {
                finish(false);
                return;
            }
            if (m_ready(graph) || --m_checksLeft <= 0) {
                finish(true);
            } else {
                m_next.start();
            }
        });
    }

private:
    void finish(bool completed)
    {
        if (m_finished) return;
        m_finished = true;
        m_next.stop();
        auto done = std::exchange(m_done, {});
        deleteLater();
        if (completed && done) done();
    }

    std::function<bool(const AudioDeviceControl::Snapshot &)> m_ready;
    std::function<bool()> m_current;
    std::function<void()> m_done;
    QTimer m_next;
    int m_checksLeft = 11;
    bool m_readPending = false;
    bool m_finished = false;
};

bool deviceErrorLooksLikeBusy(const QString &message)
{
    for (const char *marker : {"internal data stream", "could not open audio device",
                               "device is being used", "resource busy", "device or resource busy", "failed to open"}) {
        if (message.contains(QLatin1String(marker), Qt::CaseInsensitive))
            return true;
    }
    return false;
}

void assertOwner(const QObject *object)
{
    MUZAITEN_ASSERT_NOT_GUI("OutputController");
    Q_ASSERT(object->thread() == QThread::currentThread());
}

} // namespace

OutputController::OutputController(PlayerCore *player, PlaybackBackend *backend,
                                   DirectDeviceResolver *directDevices, QObject *parent)
    : QObject(parent), m_player(player), m_backend(backend), m_directDevices(directDevices)
{
    assertOwner(this);
    Q_ASSERT(player != nullptr && backend != nullptr);
    Q_ASSERT(player->thread() == thread() && backend->thread() == thread());
    m_promptTimer.setInterval(1000);
    connect(&m_promptTimer, &QTimer::timeout, this, [this]() {
        if (--m_promptSeconds <= 0)
            resolveDsdTakeover(m_promptId, false);
        else
            publishDsdPrompt();
    });
    m_releaseTimer.setSingleShot(true);
    connect(&m_releaseTimer, &QTimer::timeout, this, &OutputController::releaseHeldOutputDevice);
    connect(player, &PlayerCore::dsdTakeoverRequested, this, &OutputController::showDsdTakeoverPrompt);
    connect(player, &PlayerCore::currentTrackChanged, this, [this](const Track &track, bool) {
        closeDsdPrompt();
        releaseDsdDeviceForPcmTrack(track);
    });
    connect(player, &PlayerCore::stopAfterTriggered, this, &OutputController::invalidatePendingTransport);
    connect(backend, &PlaybackBackend::positionChanged, this, [this](qint64) { rememberHealthyPosition(); });
    connect(backend, &PlaybackBackend::stateChanged, this, &OutputController::handlePlaybackState);
    connect(backend, &PlaybackBackend::errorOccurred, this, &OutputController::handlePlaybackError);
    connect(backend, &PlaybackBackend::outputStatusChanged, this, [this]() {
        emit outputStatusChanged(m_backend->outputStatus());
    });
    connect(backend, &PlaybackBackend::sharedEndpointChosenExternally, this,
            [this](const QString &name, const QString &label) {
        m_profile.sharedEndpoint = name;
        m_profile.sharedEndpointLabel = label;
        saveProfile();
        emit notice(m_profileSaveError.isEmpty()
                        ? QStringLiteral("Output set to %1, as chosen in a mixer").arg(label.isEmpty() ? name : label)
                        : QStringLiteral("Output changed for this session; could not save it: %1").arg(m_profileSaveError), 6000);
    });
}

void OutputController::setProfileSaver(ProfileSaver saver)
{
    assertOwner(this);
    m_saveProfile = std::move(saver);
}

void OutputController::initializeProfile(const PlaybackProfile &profile)
{
    assertOwner(this);
    m_profile = profile;
    if (m_directDevices != nullptr && profile.mode == QStringLiteral("bit-perfect") && !profile.deviceId.isEmpty()) {
        const auto target = m_directDevices->resolve(profile.deviceId, profile.device);
        if (target.status == AudioDeviceControl::DirectTarget::Status::Resolved)
            m_profile.device = target.hwPath;
    }
    m_backend->setProfile(m_profile);
    emit profileChanged(m_profile);
    publishActions();
}

void OutputController::saveProfile()
{
    m_profileSaveError.clear();
    if (m_saveProfile && !m_saveProfile(m_profile, &m_profileSaveError)) {
        if (m_profileSaveError.isEmpty())
            m_profileSaveError = QStringLiteral("The output profile could not be saved");
        emit notice(QStringLiteral("Could not save output profile: %1").arg(m_profileSaveError), 8000);
    }
    emit profileChanged(m_profile);
    publishActions();
}

PlayerCore::PlaybackStartPlan OutputController::playbackStartPlan(const Track &track) const
{
    assertOwner(this);
    PlayerCore::PlaybackStartPlan plan;
    if (!isDsdTrack(track))
        return plan;
    const auto skip = [](const QString &reason) {
        PlayerCore::PlaybackStartPlan rejected;
        rejected.action = PlayerCore::PlaybackStartPlan::Action::Skip;
        rejected.reason = reason;
        return rejected;
    };
    const auto support = m_backend->dsdSupport();
    if (track.codec.compare(QStringLiteral("dff"), Qt::CaseInsensitive) == 0)
        return skip(QStringLiteral("DFF/DSDIFF playback isn't supported by the installed GStreamer plugins (DSF only)"));
    if (m_profile.mode != QStringLiteral("bit-perfect") && m_profile.allowResample) {
        if (support.pcmDecode)
            return plan;
        return skip(QStringLiteral("DSD PCM playback needs gst-plugins-bad and gst-libav"));
    }
    const QUrl source(track.path);
    if (!source.scheme().isEmpty() && !source.isLocalFile())
        return skip(QStringLiteral("Native DSD playback requires local media"));
    if (!support.nativePassthrough)
        return skip(QStringLiteral("Native DSD playback needs gst-plugins-bad and gst-libav"));
    if (measurementNullOutput()) {
        plan.action = PlayerCore::PlaybackStartPlan::Action::NativeDsd;
        return plan;
    }
    QString device = m_profile.device;
    if (m_profile.mode != QStringLiteral("bit-perfect")) {
        if (m_profile.deviceId.isEmpty())
            return skip(QStringLiteral("Choose a direct output device in Playback > Output profile before native DSD playback"));
        const auto dev = AudioDeviceControl::findByStableId(m_profile.deviceId);
        if (!dev || dev->hwPath.isEmpty())
            return skip(QStringLiteral("The configured native DSD device is no longer available"));
        if (dev->heldByPipeWire() && !m_frontendAvailable && m_frontendSeen)
            return skip(QStringLiteral("Open the window to approve native DSD device takeover"));
        plan.device = dev->hwPath;
        plan.action = dev->heldByPipeWire() ? PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover
                                          : PlayerCore::PlaybackStartPlan::Action::NativeDsd;
        return plan;
    }
    if (device.isEmpty() && m_profile.deviceId.isEmpty())
        return skip(QStringLiteral("Choose a bit-perfect output device before native DSD playback"));
    const auto target = m_directDevices != nullptr ? m_directDevices->resolve(m_profile.deviceId, device)
                                                  : AudioDeviceControl::resolveDirect(m_profile.deviceId, device);
    plan.action = PlayerCore::PlaybackStartPlan::Action::NativeDsd;
    plan.device = target.hwPath.isEmpty() ? device : target.hwPath;
    return plan;
}

void OutputController::applyProfile(const PlaybackProfile &profile, const QString &manuallyReleasedHw,
                                    int previousSinkNodeId)
{
    assertOwner(this);
    const PlaybackProfile previous = m_profile;
    m_profile = profile;
    saveProfile();
    const auto priorState = m_backend->state();
    const int index = m_player->queueIndex();
    const qint64 position = m_backend->position();
    const bool playing = priorState == PlaybackBackend::State::Playing || priorState == PlaybackBackend::State::Buffering;
    const bool active = index >= 0 && (playing || priorState == PlaybackBackend::State::Paused);
    if (profile.mode == QStringLiteral("bit-perfect") && active) {
        m_profileResumePending = true;
        m_profileTrackPath = m_player->currentTrack().path;
        m_profilePositionMs = position;
        m_profileWasPlaying = playing;
    }
    QString releasedId;
    QString releasedHw = releaseDeviceForProfileSwitch(previous, profile, &previousSinkNodeId, &releasedId);
    if (releasedHw.isEmpty() && profile.mode == QStringLiteral("shared")
        && !manuallyReleasedHw.isEmpty() && manuallyReleasedHw == previous.device) {
        releasedHw = manuallyReleasedHw;
        releasedId = previous.deviceId;
    }
    applyOutputProfile(profile, releasedHw, previousSinkNodeId, index, position, active, playing, releasedId);
}

void OutputController::applyOutputProfile(const PlaybackProfile &profile, const QString &releasedHw,
                                          int previousSinkNodeId, int index, qint64 position,
                                          bool active, bool playing, const QString &releasedId)
{
    PlaybackProfile applied = profile;
    if (!releasedHw.isEmpty() && applied.mode == QStringLiteral("shared"))
        applied.device = releasedHw;
    const quint64 transition = ++m_transition;
    const quint64 transport = m_transportGeneration;
    const quint64 requests = m_backend->transportRequests();
    const QString path = m_player->currentTrack().path;
    const auto apply = [this, applied, releasedId, transition, transport, requests, path, index, position, active, playing]() {
        if (transition != m_transition || m_shuttingDown)
            return;
        PlaybackProfile target = applied;
        if (!releasedId.isEmpty() && !target.device.isEmpty()) {
            const auto dev = AudioDeviceControl::findByStableId(releasedId);
            if (!dev || dev->hwPath != target.device)
                target.device.clear();
        }
        const bool resume = active && transport == m_transportGeneration && requests == m_backend->transportRequests()
            && index == m_player->queueIndex() && path == m_player->currentTrack().path;
        m_backend->setProfile(target);
        if (resume)
            resumePlaybackAt(index, position, playing, 600);
        emit notice(m_profileSaveError.isEmpty() ? QStringLiteral("Playback output updated")
                                                 : QStringLiteral("Output changed for this session; could not save it: %1").arg(m_profileSaveError),
                    m_profileSaveError.isEmpty() ? 3000 : 8000);
    };
    QString waitHw = releasedHw;
    QString waitId = releasedId;
    bool wantHeld = !releasedHw.isEmpty();
    if (waitHw.isEmpty() && profile.mode == QStringLiteral("bit-perfect") && !profile.device.isEmpty()) {
        if (const auto dev = AudioDeviceControl::findSelected(profile.deviceId, profile.device); dev && !dev->heldByPipeWire()) {
            waitHw = dev->hwPath;
            waitId = profile.deviceId;
        }
    }
    if (waitHw.isEmpty()) {
        apply();
    } else {
        emit notice(QStringLiteral("Switching output…"), 10000);
        waitForDeviceOwnership(waitHw, waitId, wantHeld, previousSinkNodeId, apply);
    }
}

void OutputController::waitForDeviceOwnership(const QString &hw, const QString &stableId, bool wantHeld,
                                              int previousSinkNodeId, std::function<void()> done)
{
    const quint64 transition = m_transition;
    const auto ready = [hw, stableId, wantHeld, previousSinkNodeId](const AudioDeviceControl::Snapshot &graph) {
        const auto dev = AudioDeviceControl::findSelected(graph, stableId, hw);
        if (wantHeld) {
            if (!stableId.isEmpty() && !dev)
                return true;
            const int node = AudioDeviceControl::sinkNodeId(graph, dev ? dev->hwPath : hw);
            return node >= 0 && (previousSinkNodeId < 0 || node != previousSinkNodeId);
        }
        return !dev || (!dev->heldByPipeWire() && !AudioDeviceControl::sinkNodeReady(graph, dev->hwPath));
    };
    auto *wait = new DeviceOwnershipWait(ready, [this, transition]() {
        return !m_shuttingDown && transition == m_transition;
    }, std::move(done), this);
    wait->check();
}

QString OutputController::releaseDeviceForProfileSwitch(const PlaybackProfile &previous, const PlaybackProfile &next,
                                                        int *previousSinkNodeId, QString *releasedId)
{
    QString hw = m_takenOverDevice;
    QString id = m_takenOverDeviceId;
    int restore = m_restoreProfile;
    if (hw.isEmpty() && previous.mode == QStringLiteral("bit-perfect")) {
        hw = previous.device;
        id = previous.deviceId;
        restore = -1;
    }
    if (hw.isEmpty() || (next.mode == QStringLiteral("bit-perfect")
                        && (id.isEmpty() ? next.device == hw : next.deviceId == id)))
        return {};
    const auto dev = AudioDeviceControl::findSelected(id, hw);
    if (dev)
        hw = dev->hwPath;
    bool released = false;
    const bool alreadyReleased = dev && dev->heldByPipeWire() && next.mode == QStringLiteral("shared");
    if (dev && (!dev->heldByPipeWire() || alreadyReleased)) {
        if (m_backend->state() == PlaybackBackend::State::Playing || m_backend->state() == PlaybackBackend::State::Paused)
            m_backend->stop();
        if (!dev->heldByPipeWire()) {
            if (previousSinkNodeId != nullptr && *previousSinkNodeId < 0)
                *previousSinkNodeId = AudioDeviceControl::sinkNodeId(hw);
            QString error;
            if (!AudioDeviceControl::release(*dev, restore, &error)) {
                emit notice(QStringLiteral("Could not release %1: %2").arg(hw, error), 6000);
                return {};
            }
            released = true;
            emit notice(QStringLiteral("Released %1 back to PipeWire").arg(dev->description), 3000);
        }
    }
    if (!m_takenOverDevice.isEmpty() && (m_takenOverDeviceId.isEmpty() ? m_takenOverDevice == hw : m_takenOverDeviceId == id)) {
        m_releaseTimer.stop();
        m_takenOverDevice.clear();
        m_takenOverDeviceId.clear();
        m_restoreProfile = -1;
        publishActions();
    }
    if (next.mode != QStringLiteral("shared") || (!released && !alreadyReleased))
        return {};
    if (releasedId != nullptr)
        *releasedId = id;
    return hw;
}

void OutputController::attemptDeviceTakeover()
{
    assertOwner(this);
    ++m_transition;
    const auto dev = AudioDeviceControl::findSelected(m_profile.deviceId, m_profile.device);
    if (!dev) {
        m_takeoverAvailable = false;
        publishActions();
        emit notice(QStringLiteral("That device is no longer available"), 5000);
        return;
    }
    QString error;
    if (!AudioDeviceControl::takeOver(*dev, &error)) {
        emit notice(QStringLiteral("Takeover failed: %1").arg(error), 8000);
        return;
    }
    m_takeoverAvailable = false;
    publishActions();
    emit notice(QStringLiteral("Took over %1, retrying playback").arg(dev->description), 4000);
    const int index = m_player->queueIndex();
    const QString path = m_player->currentTrack().path;
    const bool profileTrack = m_profileResumePending && index >= 0 && path == m_profileTrackPath;
    const qint64 position = profileTrack ? m_profilePositionMs : (path == m_lastHealthyTrackPath ? m_lastHealthyPositionMs : 0);
    const bool playing = profileTrack ? m_profileWasPlaying : true;
    const quint64 transport = m_transportGeneration;
    const quint64 requests = m_backend->transportRequests();
    waitForDeviceOwnership(dev->hwPath, m_profile.deviceId, false, -1,
                           [this, index, position, playing, path, transport, requests]() {
        if (transport == m_transportGeneration && requests == m_backend->transportRequests()
            && index == m_player->queueIndex() && path == m_player->currentTrack().path)
            resumePlaybackAt(index, position, playing, 250);
    });
}

void OutputController::showDsdTakeoverPrompt(const Track &, const QString &device)
{
    closeDsdPrompt();
    if (device.isEmpty() || m_shuttingDown) {
        m_player->resolveDsdTakeover(false);
        return;
    }
    if (!m_frontendAvailable) {
        if (m_frontendSeen) m_player->resolveDsdTakeover(false);
        return;
    }
    m_promptId = ++m_nextPromptId;
    m_promptDevice = device;
    m_promptDeviceId = m_profile.deviceId;
    const auto dev = AudioDeviceControl::findSelected(m_promptDeviceId, device);
    m_promptLabel = dev ? dev->description : device;
    m_promptSeconds = 10;
    publishDsdPrompt();
    m_promptTimer.start();
}

void OutputController::publishDsdPrompt()
{
    emit takeoverPromptChanged(m_promptId, m_promptLabel, m_promptSeconds);
    emit notice(QStringLiteral("DSD needs %1. Take over for bit-perfect playback? Skipping in %2s")
                    .arg(m_promptLabel).arg(m_promptSeconds), 0);
}

void OutputController::closeDsdPrompt()
{
    m_promptTimer.stop();
    const quint64 id = std::exchange(m_promptId, 0);
    m_promptDevice.clear();
    m_promptDeviceId.clear();
    m_promptLabel.clear();
    m_promptSeconds = 0;
    if (id != 0)
        emit takeoverPromptClosed(id);
}

void OutputController::resolveDsdTakeover(quint64 requestId, bool accepted)
{
    assertOwner(this);
    if (requestId == 0 || requestId != m_promptId)
        return;
    const QString hw = m_promptDevice;
    const QString id = m_promptDeviceId;
    closeDsdPrompt();
    if (!accepted) {
        m_player->resolveDsdTakeover(false);
        return;
    }
    const auto dev = AudioDeviceControl::findSelected(id, hw);
    if (!dev) {
        emit notice(QStringLiteral("The requested DSD device is no longer available"), 8000);
        m_player->resolveDsdTakeover(false);
        return;
    }
    const quint64 transition = ++m_transition;
    const quint64 transport = m_transportGeneration;
    bool tookOver = false;
    if (dev->heldByPipeWire()) {
        QString error;
        if (!AudioDeviceControl::takeOver(*dev, &error)) {
            emit notice(QStringLiteral("DSD takeover failed: %1").arg(error), 8000);
            m_player->resolveDsdTakeover(false);
            return;
        }
        tookOver = true;
        m_takenOverDevice = dev->hwPath;
        m_takenOverDeviceId = dev->stableId;
        m_restoreProfile = dev->currentProfileIndex;
        emit notice(QStringLiteral("Took over %1 for native DSD playback").arg(dev->description), 4000);
        if (m_profile.mode != QStringLiteral("bit-perfect")) {
            m_profile.mode = QStringLiteral("bit-perfect");
            m_profile.sink = QStringLiteral("alsa");
            m_profile.device = dev->hwPath;
            m_profile.deviceId = dev->stableId;
            m_profile.deviceLabel = dev->description;
            m_profile.softwareVolume = false;
            m_profile.allowResample = false;
            m_profile.releaseSinkOnPause = true;
            saveProfile();
            m_backend->setProfile(m_profile);
        }
        publishActions();
    }
    const auto start = [this, transition, transport, requestId]() {
        if (m_shuttingDown)
            return;
        if (transition == m_transition && transport == m_transportGeneration && requestId == m_nextPromptId) {
            m_player->resolveDsdTakeover(true);
            return;
        }
        // A newer prompt owns the pending takeover; declining this superseded
        // start would skip the track that prompt is asking about.
        if (requestId == m_nextPromptId)
            m_player->resolveDsdTakeover(false);
    };
    if (tookOver)
        QTimer::singleShot(400, this, start);
    else
        start();
}

bool OutputController::canReleaseOutputDevice() const
{
    return !m_takenOverDevice.isEmpty() || (m_profile.mode == QStringLiteral("bit-perfect") && !m_profile.device.isEmpty());
}

bool OutputController::releaseTakenOverDsdDevice()
{
    if (m_takenOverDevice.isEmpty())
        return true;
    m_releaseTimer.stop();
    const auto dev = AudioDeviceControl::findSelected(m_takenOverDeviceId, m_takenOverDevice);
    if (dev) {
        if (m_backend->state() == PlaybackBackend::State::Playing || m_backend->state() == PlaybackBackend::State::Paused)
            m_backend->stop();
        QString error;
        if (!AudioDeviceControl::release(*dev, m_restoreProfile, &error)) {
            emit notice(QStringLiteral("Could not release %1: %2").arg(dev->description, error), 8000);
            return false;
        }
        emit notice(QStringLiteral("Released %1 back to PipeWire").arg(dev->description), 4000);
    } else {
        emit notice(QStringLiteral("The taken-over DSD device is no longer available"), 8000);
    }
    m_takenOverDevice.clear();
    m_takenOverDeviceId.clear();
    m_restoreProfile = -1;
    publishActions();
    return true;
}

void OutputController::releaseHeldOutputDevice()
{
    assertOwner(this);
    if (!canReleaseOutputDevice())
        return;
    if (!m_takenOverDevice.isEmpty()) {
        releaseTakenOverDsdDevice();
        return;
    }
    if (m_profile.mode == QStringLiteral("bit-perfect"))
        applyProfile(m_profile.toSharedMode());
}

void OutputController::releaseDsdDeviceForPcmTrack(const Track &track)
{
    if (m_takenOverDevice.isEmpty() || isDsdTrack(track) || m_profile.mode == QStringLiteral("bit-perfect"))
        return;
    const QString hw = m_takenOverDevice;
    const QString id = m_takenOverDeviceId;
    const int index = m_player->queueIndex();
    const QString path = track.path;
    const qint64 position = m_backend->position();
    const bool playing = m_backend->state() == PlaybackBackend::State::Playing;
    if (!releaseTakenOverDsdDevice())
        return;
    ++m_transition;
    const quint64 transport = m_transportGeneration;
    emit notice(QStringLiteral("Returning the device for shared playback…"), 10000);
    waitForDeviceOwnership(hw, id, true, -1, [this, index, path, position, playing, transport]() {
        if (transport == m_transportGeneration && index == m_player->queueIndex() && path == m_player->currentTrack().path)
            resumePlaybackAt(index, position, playing, 600);
    });
}

void OutputController::resumePlaybackAt(int index, qint64 position, bool playing, int settleDelayMs)
{
    if (index < 0 || index >= m_player->queue().size())
        return;
    const quint64 transport = m_transportGeneration;
    const quint64 transition = m_transition;
    const bool sameCurrent = index == m_player->queueIndex()
        && !m_player->currentTrack().queueOccurrenceId.isEmpty()
        && m_player->queue().at(index).queueOccurrenceId == m_player->currentTrack().queueOccurrenceId;
    if (sameCurrent) {
        m_player->resumeCurrentAfterOutputSwitch(index, position, playing);
    } else {
        m_player->playAt(index, false, !playing, false, false);
    }
    const quint64 requests = m_backend->transportRequests();
    const QString path = m_player->currentTrack().path;
    QTimer::singleShot(settleDelayMs, this, [this, index, position, playing, transport, transition, requests, path]() {
        if (m_shuttingDown || transport != m_transportGeneration || transition != m_transition
            || requests != m_backend->transportRequests() || index != m_player->queueIndex()
            || path != m_player->currentTrack().path)
            return;
        if (position > 0) {
            if (!m_player->setPendingDsdResumePosition(position))
                m_backend->seek(position);
        }
        const bool actuallyPlaying = playing && m_backend->state() == PlaybackBackend::State::Playing;
        emit playbackResumed(m_player->currentTrack(), std::max<qint64>(0, position), actuallyPlaying);
        if (m_profileResumePending && path == m_profileTrackPath
            && (actuallyPlaying || (!playing && m_backend->state() == PlaybackBackend::State::Paused)))
            m_profileResumePending = false;
    });
}

void OutputController::rememberHealthyPosition()
{
    if (m_backend->state() == PlaybackBackend::State::Playing || m_backend->state() == PlaybackBackend::State::Paused) {
        m_lastHealthyTrackPath = m_player->currentTrack().path;
        m_lastHealthyPositionMs = std::max<qint64>(0, m_backend->position());
    }
}

void OutputController::handlePlaybackState(PlaybackBackend::State state)
{
    if (state != PlaybackBackend::State::Error)
        m_takeoverAvailable = false;
    if (state == PlaybackBackend::State::Playing) {
        m_releaseTimer.stop();
    } else if (!m_shuttingDown && canReleaseOutputDevice() && m_profile.autoReleaseExclusiveDevice
               && (state == PlaybackBackend::State::Paused || state == PlaybackBackend::State::Stopped)) {
        m_releaseTimer.start(std::clamp(m_profile.autoReleaseTimeoutSec, 1, 600) * 1000);
    }
    publishActions();
}

void OutputController::handlePlaybackError(const QString &message)
{
    m_takeoverAvailable = false;
    if (m_profile.mode == QStringLiteral("bit-perfect") && !m_profile.device.isEmpty() && deviceErrorLooksLikeBusy(message)) {
        const auto dev = AudioDeviceControl::findSelected(m_profile.deviceId, m_profile.device);
        m_takeoverAvailable = dev && dev->heldByPipeWire();
    }
    publishActions();
}

void OutputController::publishActions()
{
    emit deviceActionsChanged(canReleaseOutputDevice(), m_takeoverAvailable);
}

void OutputController::setFrontendAvailable(bool available)
{
    assertOwner(this);
    m_frontendAvailable = available;
    if (available) {
        m_frontendSeen = true;
        if (m_promptId == 0) {
            if (const auto pending = m_player->pendingDsdTakeoverRequest())
                showDsdTakeoverPrompt(pending->track, pending->device);
        }
    } else if (m_promptId != 0) {
        resolveDsdTakeover(m_promptId, false);
    }
}

void OutputController::querySharedEndpoints(quint64 requestId, const QString &sinkChoice)
{
    assertOwner(this);
    emit sharedEndpointsReady(requestId, m_backend->sharedEndpoints(sinkChoice),
                              m_backend->supportsSharedEndpoint(), m_backend->outputStatus());
}

void OutputController::invalidatePendingTransport()
{
    assertOwner(this);
    ++m_transportGeneration;
    m_profileResumePending = false;
}

void OutputController::shutdown()
{
    assertOwner(this);
    m_shuttingDown = true;
    ++m_transition;
    ++m_transportGeneration;
    closeDsdPrompt();
    m_releaseTimer.stop();
    // The runtime owns this operation; the frontend never waits for hardware.
    m_backend->stop();
    if (!m_takenOverDevice.isEmpty())
        releaseTakenOverDsdDevice();
}
