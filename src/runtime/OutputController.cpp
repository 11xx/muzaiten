#include "runtime/OutputController.h"
#include "playback/SilentOutput.h"

#include "core/ThreadGuard.h"
#include "native/Fs.h"
#include "playback/DirectDeviceResolver.h"

#include <algorithm>
#include <chrono>
#include <memory>
#include <utility>

namespace {

class DeviceOwnershipWait final : public std::enable_shared_from_this<DeviceOwnershipWait> {
public:
    DeviceOwnershipWait(muzaiten::native::EventLoop &loop,
                        muzaiten::native::AliveToken ownerAlive,
                        std::function<bool(const AudioDeviceControl::Snapshot &)> ready,
                        std::function<bool()> current, std::function<void()> done)
        : m_ownerAlive(std::move(ownerAlive))
        , m_ready(std::move(ready))
        , m_current(std::move(current))
        , m_done(std::move(done))
        , m_next(loop)
    {
        m_next.setSingleShot(true);
        m_next.setInterval(1000);
    }

    ~DeviceOwnershipWait()
    {
        m_alive.invalidate();
        m_next.stop();
    }

    void start()
    {
        std::weak_ptr<DeviceOwnershipWait> weak = shared_from_this();
        m_next.onTimeout([weak]() {
            if (auto self = weak.lock()) {
                self->check();
            }
        });
        check();
    }

    void check()
    {
        if (m_finished || m_readPending) return;
        if (!m_ownerAlive.alive() || !m_current()) {
            finish(false);
            return;
        }
        m_readPending = true;
        // Ownership changes need a fresh graph even if another query just read it.
        AudioDeviceControl::invalidateSnapshot();
        auto self = shared_from_this();
        AudioDeviceControl::readSnapshot(m_ownerAlive, [self](const AudioDeviceControl::Snapshot &graph) {
            self->m_readPending = false;
            if (self->m_finished) return;
            if (!self->m_ownerAlive.alive() || !self->m_current()) {
                self->finish(false);
                return;
            }
            if (self->m_ready(graph) || --self->m_checksLeft <= 0) {
                self->finish(true);
            } else {
                self->m_next.start();
            }
        });
    }

private:
    void finish(bool completed)
    {
        if (m_finished) return;
        m_finished = true;
        m_alive.invalidate();
        m_next.stop();
        auto done = std::exchange(m_done, {});
        if (completed && done && m_ownerAlive.alive()) done();
    }

    muzaiten::native::AliveToken m_ownerAlive;
    std::function<bool(const AudioDeviceControl::Snapshot &)> m_ready;
    std::function<bool()> m_current;
    std::function<void()> m_done;
    muzaiten::native::NativeTimer m_next;
    int m_checksLeft = 11;
    bool m_readPending = false;
    bool m_finished = false;
    muzaiten::native::AliveGuard m_alive;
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

} // namespace

void OutputController::assertOwner() const
{
    MUZAITEN_ASSERT_NOT_GUI("OutputController");
    Q_ASSERT(m_ownerTid == std::this_thread::get_id());
}

OutputController::OutputController(PlayerCore *player, PlaybackBackend *backend,
                                   DirectDeviceResolver *directDevices)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_ownerTid(std::this_thread::get_id())
    , m_player(player)
    , m_backend(backend)
    , m_directDevices(directDevices)
    , m_promptTimer(*m_loop)
    , m_releaseTimer(*m_loop)
{
    assertOwner();
    Q_ASSERT(player != nullptr && backend != nullptr);
    const auto alive = m_alive.token();
    m_promptTimer.setSingleShot(true);
    m_promptTimer.onTimeout([this, alive]() {
        if (!alive.alive() || m_promptId == 0)
            return;
        if (pollPromptDeadline())
            return;
        if (!m_clock) {
            const qint64 remaining = std::max<qint64>(1, m_promptDeadlineMs - monotonicNowMs());
            m_promptTimer.start(static_cast<int>(std::min<qint64>(remaining, qint64{60000})));
        }
    });
    m_releaseTimer.setSingleShot(true);
    m_releaseTimer.onTimeout([this, alive]() {
        if (alive.alive()) releaseHeldOutputDevice();
    });
    m_nativeConns.push_back(player->dsdTakeoverRequested.connectScoped(
        alive, [this](const Track &track, const std::string &device) { showDsdTakeoverPrompt(track, QString::fromStdString(device)); }));
    m_nativeConns.push_back(player->queueChanged.connectScoped(alive, [this]() {
        if (m_issuingResume || !m_resume) return;
        if (resumeOccurrenceStillActive()) {
            m_resume->index = m_player->queueIndex();
        } else {
            invalidatePendingResume();
        }
    }));
    m_nativeConns.push_back(player->queueReset.connectScoped(alive, [this]() { invalidatePendingResume(); }));
    m_nativeConns.push_back(player->playbackCleared.connectScoped(alive, [this]() { invalidatePendingResume(); }));
    m_nativeConns.push_back(player->currentIndexChanged.connectScoped(alive, [this](int, bool) {
        if (m_issuingResume || !m_resume) return;
        if (resumeOccurrenceStillActive()) {
            m_resume->index = m_player->queueIndex();
        } else {
            invalidatePendingResume();
        }
    }));
    m_nativeConns.push_back(player->trackStartBlocked.connectScoped(
        alive, [this](const std::string &) { invalidatePendingResume(); }));
    m_nativeConns.push_back(player->trackStartSkipped.connectScoped(
        alive, [this](const Track &track, const std::string &, std::string) {
        if (m_resume && (m_resume->occurrenceId.isEmpty() ? m_resume->path.toStdString() == track.path
                                                          : m_resume->occurrenceId.toStdString() == track.queueOccurrenceId)) {
            invalidatePendingResume();
        }
    }));
    m_nativeConns.push_back(player->trackUnresolvable.connectScoped(alive, [this](const Track &track) {
        if (m_resume && (m_resume->occurrenceId.isEmpty() ? m_resume->path.toStdString() == track.path
                                                          : m_resume->occurrenceId.toStdString() == track.queueOccurrenceId)) {
            invalidatePendingResume();
        }
    }));
    m_nativeConns.push_back(player->outputSwitchResumed.connectScoped(
        alive, [this](const Track &track, qint64 positionMs, bool playing) {
        if (!m_resume || m_resume->phase != ResumePhase::PendingStart)
            return;
        if (m_shuttingDown
            || m_resume->transportGeneration != m_transportGeneration
            || m_resume->transition != m_transition
            || m_resume->path.toStdString() != track.path
            || m_resume->index != m_player->queueIndex()
            || m_player->currentTrack().path != track.path
            || m_player->currentTrack().queueOccurrenceId != m_resume->occurrenceId.toStdString()) {
            return;
        }
        m_resume->phase = ResumePhase::Settling;
        m_resume->alreadySeeked = true;
        m_resume->positionMs = std::max<qint64>(0, positionMs);
        m_resume->playing = playing;
        settleResume(*m_resume);
    }));
    m_nativeConns.push_back(player->currentTrackChanged.connectScoped(alive, [this, alive](const Track &track, bool) {
        closeDsdPrompt();
        releaseDsdDeviceForPcmTrack(track);
        if (!m_resume) return;
        if (m_resume->phase != ResumePhase::PendingStart) {
            if (!resumeOccurrenceStillActive()) invalidatePendingResume();
            return;
        }
        if (m_shuttingDown
            || m_resume->transportGeneration != m_transportGeneration
            || m_resume->transition != m_transition
            || m_resume->path.toStdString() != track.path
            || m_resume->index != m_player->queueIndex()
            || m_player->currentTrack().path != track.path
            || m_player->currentTrack().queueOccurrenceId != m_resume->occurrenceId.toStdString()
            || m_player->pendingDsdTakeoverRequest()
            || m_player->hasPendingServiceResolution()) {
            return;
        }
        m_resume->phase = ResumePhase::Settling;
        m_resume->alreadySeeked = false;
        const quint64 generation = m_resume->resumeGeneration;
        // Queue settlement past the synchronous backend play/loadPaused call so
        // settleResume captures the started source's transport request count.
        muzaiten::native::postGuarded(*m_loop, alive, [this, generation]() {
            if (!m_resume || m_resume->resumeGeneration != generation)
                return;
            if (m_shuttingDown
                || m_resume->transportGeneration != m_transportGeneration
                || m_resume->transition != m_transition
                || !resumeOccurrenceStillActive()) {
                invalidatePendingResume();
                return;
            }
            settleResume(*m_resume);
        });
    }));
    m_nativeConns.push_back(player->stopAfterTriggered.connectScoped(alive, [this]() { invalidatePendingTransport(); }));
    m_nativeConns.push_back(backend->positionChanged.connectScoped(alive, [this](qint64) { rememberHealthyPosition(); }));
    m_nativeConns.push_back(backend->stateChanged.connectScoped(
        alive, [this](PlaybackBackend::State state) { handlePlaybackState(state); }));
    m_nativeConns.push_back(backend->errorOccurred.connectScoped(
        alive, [this](std::string message) { handlePlaybackError(QString::fromStdString(message)); }));
    m_nativeConns.push_back(backend->outputStatusChanged.connectScoped(alive, [this]() {
        outputStatusChanged(m_backend->outputStatus());
    }));
    m_nativeConns.push_back(backend->sharedEndpointChosenExternally.connectScoped(
        alive, [this](const std::string &name, const std::string &label) {
        m_profile.sharedEndpoint = name;
        m_profile.sharedEndpointLabel = label;
        saveProfile();
        const QString qName = QString::fromStdString(name);
        const QString qLabel = QString::fromStdString(label);
        notice(m_profileSaveError.isEmpty()
                        ? QStringLiteral("Output set to %1, as chosen in a mixer").arg(qLabel.isEmpty() ? qName : qLabel)
                        : QStringLiteral("Output changed for this session; could not save it: %1").arg(m_profileSaveError), 6000);
    }));
}

OutputController::~OutputController()
{
    m_alive.invalidate();
    m_promptTimer.stop();
    m_releaseTimer.stop();
}

void OutputController::setProfileSaver(ProfileSaver saver)
{
    assertOwner();
    m_saveProfile = std::move(saver);
}

void OutputController::setClock(Clock clock)
{
    assertOwner();
    m_clock = std::move(clock);
    if (m_clock && m_promptTimer.isActive()) {
        m_promptTimer.stop();
    }
}

void OutputController::setPromptTimeoutMs(qint64 timeoutMs)
{
    assertOwner();
    m_promptTimeoutMs = std::max<qint64>(1, timeoutMs);
}

void OutputController::setTakeoverSettleDelayMs(int delayMs)
{
    assertOwner();
    m_takeoverSettleDelayMs = std::max(0, delayMs);
}

qint64 OutputController::monotonicNowMs() const
{
    if (m_clock) return m_clock();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

int OutputController::takeoverSecondsRemaining() const
{
    if (m_promptId == 0) return 0;
    const qint64 remainingMs = std::max<qint64>(0, m_promptDeadlineMs - monotonicNowMs());
    return static_cast<int>((remainingMs + 999) / 1000);
}

QString OutputController::promptNoticeText() const
{
    return QStringLiteral("DSD needs %1. Take over for bit-perfect playback? Skipping in %2s")
        .arg(m_promptLabel)
        .arg(takeoverSecondsRemaining());
}

bool OutputController::pollPromptDeadline()
{
    assertOwner();
    if (m_promptId == 0) return false;
    if (monotonicNowMs() < m_promptDeadlineMs) return false;
    closeDsdPrompt(muzaiten::PromptReplyStatus::Expired);
    m_player->resolveDsdTakeover(false);
    return true;
}

void OutputController::initializeProfile(const PlaybackProfile &profile)
{
    assertOwner();
    m_profile = profile;
    if (m_directDevices != nullptr && profile.mode == "bit-perfect" && !profile.deviceId.empty()) {
        const auto target = m_directDevices->resolve(profile.deviceId, profile.device);
        if (target.status == AudioDeviceControl::DirectTarget::Status::Resolved)
            m_profile.device = target.hwPath;
    }
    m_backend->setProfile(m_profile);
    profileChanged(m_profile);
    publishActions();
}

void OutputController::saveProfile()
{
    m_profileSaveError.clear();
    if (m_saveProfile && !m_saveProfile(m_profile, &m_profileSaveError)) {
        if (m_profileSaveError.isEmpty())
            m_profileSaveError = QStringLiteral("The output profile could not be saved");
        notice(QStringLiteral("Could not save output profile: %1").arg(m_profileSaveError), 8000);
    }
    profileChanged(m_profile);
    publishActions();
}

PlayerCore::PlaybackStartPlan OutputController::playbackStartPlan(const Track &track) const
{
    assertOwner();
    PlayerCore::PlaybackStartPlan plan;
    if (!isDsdTrack(track))
        return plan;
    const auto skip = [](const QString &reason) {
        PlayerCore::PlaybackStartPlan rejected;
        rejected.action = PlayerCore::PlaybackStartPlan::Action::Skip;
        rejected.reason = reason.toStdString();
        return rejected;
    };
    const auto support = m_backend->dsdSupport();
    if (QString::fromStdString(track.codec).compare(QStringLiteral("dff"), Qt::CaseInsensitive) == 0)
        return skip(QStringLiteral("DFF/DSDIFF playback isn't supported by the installed GStreamer plugins (DSF only)"));
    if (m_profile.mode != "bit-perfect" && m_profile.allowResample) {
        if (support.pcmDecode)
            return plan;
        return skip(QStringLiteral("DSD PCM playback needs gst-plugins-bad and gst-libav"));
    }
    auto isNonLocalUri = [](const QString &path) {
        const qsizetype colon = path.indexOf(u':');
        if (colon <= 0) return false;
        const ushort first = path.at(0).unicode();
        if (!((first >= u'A' && first <= u'Z') || (first >= u'a' && first <= u'z'))) return false;
        for (qsizetype i = 1; i < colon; ++i) {
            const ushort u = path.at(i).unicode();
            if (!((u >= u'A' && u <= u'Z') || (u >= u'a' && u <= u'z')
                  || (u >= u'0' && u <= u'9') || u == u'+' || u == u'-' || u == u'.')) {
                return false;
            }
        }
        if (path.left(colon).compare(QLatin1String("file"), Qt::CaseInsensitive) == 0) {
            const auto local = muzaiten::native::localPathFromFileUrl(path.toUtf8().toStdString());
            return !local || local->empty();
        }
        return true;
    };
    if (isNonLocalUri(QString::fromStdString(track.path)))
        return skip(QStringLiteral("Native DSD playback requires local media"));
    if (!support.nativePassthrough)
        return skip(QStringLiteral("Native DSD playback needs gst-plugins-bad and gst-libav"));
    if (measurementNullOutput()) {
        plan.action = PlayerCore::PlaybackStartPlan::Action::NativeDsd;
        return plan;
    }
    QString device = QString::fromStdString(m_profile.device);
    if (m_profile.mode != "bit-perfect") {
        if (m_profile.deviceId.empty())
            return skip(QStringLiteral("Choose a direct output device in Playback > Output profile before native DSD playback"));
        const auto dev = AudioDeviceControl::findByStableId(m_profile.deviceId);
        if (!dev || dev->hwPath.empty())
            return skip(QStringLiteral("The configured native DSD device is no longer available"));
        if (dev->heldByPipeWire() && !m_frontendAvailable && m_frontendSeen)
            return skip(QStringLiteral("Open the window to approve native DSD device takeover"));
        plan.device = dev->hwPath;
        plan.action = dev->heldByPipeWire() ? PlayerCore::PlaybackStartPlan::Action::DeferForDsdTakeover
                                          : PlayerCore::PlaybackStartPlan::Action::NativeDsd;
        return plan;
    }
    if (device.isEmpty() && m_profile.deviceId.empty())
        return skip(QStringLiteral("Choose a bit-perfect output device before native DSD playback"));
    const std::string deviceStd = device.toStdString();
    const auto target = m_directDevices != nullptr ? m_directDevices->resolve(m_profile.deviceId, deviceStd)
                                                  : AudioDeviceControl::resolveDirect(m_profile.deviceId, deviceStd);
    plan.action = PlayerCore::PlaybackStartPlan::Action::NativeDsd;
    plan.device = target.hwPath.empty() ? deviceStd : target.hwPath;
    return plan;
}

void OutputController::applyProfile(const PlaybackProfile &profile, const QString &manuallyReleasedHw,
                                    int previousSinkNodeId)
{
    assertOwner();
    const PlaybackProfile previous = m_profile;
    m_profile = profile;
    saveProfile();
    const auto priorState = m_backend->state();
    const int index = m_player->queueIndex();
    const qint64 position = m_backend->position();
    const bool playing = priorState == PlaybackBackend::State::Playing || priorState == PlaybackBackend::State::Buffering;
    const bool active = index >= 0 && (playing || priorState == PlaybackBackend::State::Paused);
    if (profile.mode == "bit-perfect" && active) {
        m_profileResumePending = true;
        m_profileTrackPath = QString::fromStdString(m_player->currentTrack().path);
        m_profilePositionMs = position;
        m_profileWasPlaying = playing;
    }
    QString releasedId;
    QString releasedHw = releaseDeviceForProfileSwitch(previous, profile, &previousSinkNodeId, &releasedId);
    if (releasedHw.isEmpty() && profile.mode == "shared"
        && !manuallyReleasedHw.isEmpty() && manuallyReleasedHw.toStdString() == previous.device) {
        releasedHw = manuallyReleasedHw;
        releasedId = QString::fromStdString(previous.deviceId);
    }
    applyOutputProfile(profile, releasedHw, previousSinkNodeId, index, position, active, playing, releasedId);
}

void OutputController::applyOutputProfile(const PlaybackProfile &profile, const QString &releasedHw,
                                          int previousSinkNodeId, int index, qint64 position,
                                          bool active, bool playing, const QString &releasedId)
{
    PlaybackProfile applied = profile;
    if (!releasedHw.isEmpty() && applied.mode == "shared")
        applied.device = releasedHw.toStdString();
    const quint64 transition = ++m_transition;
    invalidatePendingResume();
    const quint64 transport = m_transportGeneration;
    const quint64 requests = m_backend->transportRequests();
    const std::string path = m_player->currentTrack().path;
    const auto apply = [this, applied, releasedId, transition, transport, requests, path, index, position, active, playing]() {
        if (transition != m_transition || m_shuttingDown)
            return;
        PlaybackProfile target = applied;
        if (!releasedId.isEmpty() && !target.device.empty()) {
            const auto dev = AudioDeviceControl::findByStableId(releasedId.toStdString());
            if (!dev || dev->hwPath != target.device)
                target.device.clear();
        }
        const bool resume = active && transport == m_transportGeneration && requests == m_backend->transportRequests()
            && index == m_player->queueIndex() && path == m_player->currentTrack().path;
        m_backend->setProfile(target);
        if (resume)
            resumePlaybackAt(index, position, playing, 600);
        notice(m_profileSaveError.isEmpty() ? QStringLiteral("Playback output updated")
                                                 : QStringLiteral("Output changed for this session; could not save it: %1").arg(m_profileSaveError),
                    m_profileSaveError.isEmpty() ? 3000 : 8000);
    };
    QString waitHw = releasedHw;
    QString waitId = releasedId;
    bool wantHeld = !releasedHw.isEmpty();
    if (waitHw.isEmpty() && profile.mode == "bit-perfect" && !profile.device.empty()) {
        if (const auto dev = AudioDeviceControl::findSelected(profile.deviceId, profile.device); dev && !dev->heldByPipeWire()) {
            waitHw = QString::fromStdString(dev->hwPath);
            waitId = QString::fromStdString(profile.deviceId);
        }
    }
    if (waitHw.isEmpty()) {
        apply();
    } else {
        notice(QStringLiteral("Switching output…"), 10000);
        waitForDeviceOwnership(waitHw, waitId, wantHeld, previousSinkNodeId, apply);
    }
}

void OutputController::waitForDeviceOwnership(const QString &hw, const QString &stableId, bool wantHeld,
                                              int previousSinkNodeId, std::function<void()> done)
{
    const quint64 transition = m_transition;
    const std::string hwStd = hw.toStdString();
    const std::string stableIdStd = stableId.toStdString();
    const auto ready = [hwStd, stableIdStd, wantHeld, previousSinkNodeId](const AudioDeviceControl::Snapshot &graph) {
        const auto dev = AudioDeviceControl::findSelected(graph, stableIdStd, hwStd);
        if (wantHeld) {
            if (!stableIdStd.empty() && !dev)
                return true;
            const int node = AudioDeviceControl::sinkNodeId(graph, dev ? dev->hwPath : hwStd);
            return node >= 0 && (previousSinkNodeId < 0 || node != previousSinkNodeId);
        }
        return !dev || (!dev->heldByPipeWire() && !AudioDeviceControl::sinkNodeReady(graph, dev->hwPath));
    };
    auto wait = std::make_shared<DeviceOwnershipWait>(*m_loop, m_alive.token(), ready, [this, transition]() {
        return !m_shuttingDown && transition == m_transition;
    }, std::move(done));
    wait->start();
}

QString OutputController::releaseDeviceForProfileSwitch(const PlaybackProfile &previous, const PlaybackProfile &next,
                                                        int *previousSinkNodeId, QString *releasedId)
{
    QString hw = m_takenOverDevice;
    QString id = m_takenOverDeviceId;
    int restore = m_restoreProfile;
    if (hw.isEmpty() && previous.mode == "bit-perfect") {
        hw = QString::fromStdString(previous.device);
        id = QString::fromStdString(previous.deviceId);
        restore = -1;
    }
    if (hw.isEmpty() || (next.mode == "bit-perfect"
                        && (id.isEmpty() ? next.device == hw.toStdString() : next.deviceId == id.toStdString())))
        return {};
    const auto dev = AudioDeviceControl::findSelected(id.toStdString(), hw.toStdString());
    if (dev)
        hw = QString::fromStdString(dev->hwPath);
    bool released = false;
    const bool alreadyReleased = dev && dev->heldByPipeWire() && next.mode == "shared";
    if (dev && (!dev->heldByPipeWire() || alreadyReleased)) {
        if (m_backend->state() == PlaybackBackend::State::Playing || m_backend->state() == PlaybackBackend::State::Paused)
            m_backend->stop();
        if (!dev->heldByPipeWire()) {
            if (previousSinkNodeId != nullptr && *previousSinkNodeId < 0)
                *previousSinkNodeId = AudioDeviceControl::sinkNodeId(hw.toStdString());
            std::string error;
            if (!AudioDeviceControl::release(*dev, restore, &error)) {
                notice(QStringLiteral("Could not release %1: %2").arg(hw, QString::fromStdString(error)), 6000);
                return {};
            }
            released = true;
            notice(QStringLiteral("Released %1 back to PipeWire").arg(QString::fromStdString(dev->description)), 3000);
        }
    }
    if (!m_takenOverDevice.isEmpty() && (m_takenOverDeviceId.isEmpty() ? m_takenOverDevice == hw : m_takenOverDeviceId == id)) {
        m_releaseTimer.stop();
        m_takenOverDevice.clear();
        m_takenOverDeviceId.clear();
        m_restoreProfile = -1;
        publishActions();
    }
    if (next.mode != "shared" || (!released && !alreadyReleased))
        return {};
    if (releasedId != nullptr)
        *releasedId = id;
    return hw;
}

void OutputController::attemptDeviceTakeover()
{
    assertOwner();
    ++m_transition;
    invalidatePendingResume();
    const auto dev = AudioDeviceControl::findSelected(m_profile.deviceId, m_profile.device);
    if (!dev) {
        m_takeoverAvailable = false;
        publishActions();
        notice(QStringLiteral("That device is no longer available"), 5000);
        return;
    }
    std::string error;
    if (!AudioDeviceControl::takeOver(*dev, &error)) {
        notice(QStringLiteral("Takeover failed: %1").arg(QString::fromStdString(error)), 8000);
        return;
    }
    m_takeoverAvailable = false;
    publishActions();
    notice(QStringLiteral("Took over %1, retrying playback").arg(QString::fromStdString(dev->description)), 4000);
    const int index = m_player->queueIndex();
    const QString path = QString::fromStdString(m_player->currentTrack().path);
    const std::string pathStd = m_player->currentTrack().path;
    const bool profileTrack = m_profileResumePending && index >= 0 && path == m_profileTrackPath;
    const qint64 position = profileTrack ? m_profilePositionMs : (path == m_lastHealthyTrackPath ? m_lastHealthyPositionMs : 0);
    const bool playing = profileTrack ? m_profileWasPlaying : true;
    const quint64 transport = m_transportGeneration;
    const quint64 requests = m_backend->transportRequests();
    waitForDeviceOwnership(QString::fromStdString(dev->hwPath), QString::fromStdString(m_profile.deviceId), false, -1,
                           [this, index, position, playing, pathStd, transport, requests]() {
        if (transport == m_transportGeneration && requests == m_backend->transportRequests()
            && index == m_player->queueIndex() && pathStd == m_player->currentTrack().path)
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
    if (!m_frontendAvailable && m_frontendSeen) {
        m_player->resolveDsdTakeover(false);
        return;
    }
    m_promptId = ++m_nextPromptId;
    m_promptDevice = device;
    m_promptDeviceId = QString::fromStdString(m_profile.deviceId);
    const auto dev = AudioDeviceControl::findSelected(m_profile.deviceId, device.toStdString());
    m_promptLabel = dev ? QString::fromStdString(dev->description) : device;
    m_promptIssuedMs = monotonicNowMs();
    m_promptDeadlineMs = m_promptIssuedMs + m_promptTimeoutMs;
    m_activePrompt = muzaiten::RuntimePrompt{
        m_promptId,
        muzaiten::RuntimePrompt::Kind::DsdTakeover,
        m_promptLabel.toStdString(),
        m_promptIssuedMs,
        m_promptDeadlineMs,
        muzaiten::RuntimePrompt::Action::Decline,
        {muzaiten::ClientAccessTier::Interactive},
    };
    publishDsdPrompt();
    if (!m_clock) {
        m_promptTimer.start(static_cast<int>(std::min<qint64>(m_promptTimeoutMs, qint64{60000})));
    }
}

void OutputController::publishDsdPrompt()
{
    takeoverPromptChanged(m_promptId, m_promptLabel, takeoverSecondsRemaining());
    if (m_activePrompt) {
        runtimePromptOpened(*m_activePrompt);
    }
    notice(promptNoticeText(), 0);
}

void OutputController::closeDsdPrompt(std::optional<muzaiten::PromptReplyStatus> resolutionStatus)
{
    m_promptTimer.stop();
    const quint64 id = std::exchange(m_promptId, 0);
    m_promptDevice.clear();
    m_promptDeviceId.clear();
    m_promptLabel.clear();
    m_promptIssuedMs = 0;
    m_promptDeadlineMs = 0;
    m_activePrompt.reset();
    if (id != 0) {
        if (resolutionStatus.has_value()) {
            m_resolvedPrompts.insert(id, *resolutionStatus);
        } else if (!m_resolvedPrompts.contains(id)) {
            m_resolvedPrompts.insert(id, muzaiten::PromptReplyStatus::AlreadyResolved);
        }
        takeoverPromptClosed(id);
    }
}

muzaiten::PromptReplyResult OutputController::resolveDsdTakeover(
    quint64 requestId, bool accepted, muzaiten::ClientAccessTier tier)
{
    assertOwner();
    if (requestId == 0) {
        return {muzaiten::PromptReplyStatus::AlreadyResolved,
                "already-resolved",
                "DSD takeover prompt is not active",
                requestId};
    }
    if (requestId != m_promptId) {
        const auto recorded = m_resolvedPrompts.value(requestId, muzaiten::PromptReplyStatus::AlreadyResolved);
        if (recorded == muzaiten::PromptReplyStatus::Expired) {
            return {muzaiten::PromptReplyStatus::Expired,
                    "prompt-expired",
                    "DSD takeover prompt expired before a response arrived",
                    requestId};
        }
        return {muzaiten::PromptReplyStatus::AlreadyResolved,
                "already-resolved",
                "DSD takeover prompt has already been resolved",
                requestId};
    }
    if (monotonicNowMs() >= m_promptDeadlineMs) {
        pollPromptDeadline();
        return {muzaiten::PromptReplyStatus::Expired,
                "prompt-expired",
                "DSD takeover prompt deadline elapsed and safe default was applied",
                requestId};
    }
    if (!m_activePrompt || !m_activePrompt->allowsTier(tier)) {
        return {muzaiten::PromptReplyStatus::Unauthorized,
                "unauthorized-tier",
                "Client access tier is not authorized to respond to this prompt",
                requestId};
    }
    const QString hw = m_promptDevice;
    const QString id = m_promptDeviceId;
    closeDsdPrompt(muzaiten::PromptReplyStatus::AlreadyResolved);
    const muzaiten::PromptReplyResult acceptedReply{
        muzaiten::PromptReplyStatus::Accepted, {}, {}, requestId};
    if (!accepted) {
        m_player->resolveDsdTakeover(false);
        return acceptedReply;
    }
    const auto dev = AudioDeviceControl::findSelected(id.toStdString(), hw.toStdString());
    if (!dev) {
        notice(QStringLiteral("The requested DSD device is no longer available"), 8000);
        m_player->resolveDsdTakeover(false);
        return acceptedReply;
    }
    const quint64 transition = ++m_transition;
    if (m_resume && m_resume->phase == ResumePhase::PendingStart
        && m_player->pendingDsdTakeoverRequest()
        && m_player->pendingDsdTakeoverRequest()->track.queueOccurrenceId == m_resume->occurrenceId.toStdString()) {
        m_resume->transition = transition;
    } else {
        invalidatePendingResume();
    }
    const quint64 transport = m_transportGeneration;
    bool tookOver = false;
    if (dev->heldByPipeWire()) {
        std::string error;
        if (!AudioDeviceControl::takeOver(*dev, &error)) {
            notice(QStringLiteral("DSD takeover failed: %1").arg(QString::fromStdString(error)), 8000);
            m_player->resolveDsdTakeover(false);
            return acceptedReply;
        }
        tookOver = true;
        m_takenOverDevice = QString::fromStdString(dev->hwPath);
        m_takenOverDeviceId = QString::fromStdString(dev->stableId);
        m_restoreProfile = dev->currentProfileIndex;
        notice(QStringLiteral("Took over %1 for native DSD playback").arg(QString::fromStdString(dev->description)), 4000);
        if (m_profile.mode != "bit-perfect") {
            m_profile.mode = "bit-perfect";
            m_profile.sink = "alsa";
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
    if (tookOver && m_takeoverSettleDelayMs > 0) {
        const auto alive = m_alive.token();
        m_loop->scheduleAfter(std::chrono::milliseconds(m_takeoverSettleDelayMs), [alive, start]() {
            if (alive.alive()) start();
        });
    } else {
        start();
    }
    return acceptedReply;
}

bool OutputController::canReleaseOutputDevice() const
{
    return !m_takenOverDevice.isEmpty() || (m_profile.mode == "bit-perfect" && !m_profile.device.empty());
}

bool OutputController::releaseTakenOverDsdDevice()
{
    if (m_takenOverDevice.isEmpty())
        return true;
    m_releaseTimer.stop();
    const auto dev = AudioDeviceControl::findSelected(m_takenOverDeviceId.toStdString(), m_takenOverDevice.toStdString());
    if (dev) {
        if (m_backend->state() == PlaybackBackend::State::Playing || m_backend->state() == PlaybackBackend::State::Paused)
            m_backend->stop();
        std::string error;
        if (!AudioDeviceControl::release(*dev, m_restoreProfile, &error)) {
            notice(QStringLiteral("Could not release %1: %2").arg(QString::fromStdString(dev->description), QString::fromStdString(error)), 8000);
            return false;
        }
        notice(QStringLiteral("Released %1 back to PipeWire").arg(QString::fromStdString(dev->description)), 4000);
    } else {
        notice(QStringLiteral("The taken-over DSD device is no longer available"), 8000);
    }
    m_takenOverDevice.clear();
    m_takenOverDeviceId.clear();
    m_restoreProfile = -1;
    publishActions();
    return true;
}

void OutputController::releaseHeldOutputDevice()
{
    assertOwner();
    if (!canReleaseOutputDevice())
        return;
    if (!m_takenOverDevice.isEmpty()) {
        releaseTakenOverDsdDevice();
        return;
    }
    if (m_profile.mode == "bit-perfect")
        applyProfile(m_profile.toSharedMode());
}

void OutputController::releaseDsdDeviceForPcmTrack(const Track &track)
{
    if (m_takenOverDevice.isEmpty() || isDsdTrack(track) || m_profile.mode == "bit-perfect")
        return;
    const QString hw = m_takenOverDevice;
    const QString id = m_takenOverDeviceId;
    const int index = m_player->queueIndex();
    const std::string path = track.path;
    const qint64 position = m_backend->position();
    const bool playing = m_backend->state() == PlaybackBackend::State::Playing;
    if (!releaseTakenOverDsdDevice())
        return;
    ++m_transition;
    invalidatePendingResume();
    const quint64 transport = m_transportGeneration;
    notice(QStringLiteral("Returning the device for shared playback…"), 10000);
    waitForDeviceOwnership(hw, id, true, -1, [this, index, path, position, playing, transport]() {
        if (transport == m_transportGeneration && index == m_player->queueIndex() && path == m_player->currentTrack().path)
            resumePlaybackAt(index, position, playing, 600);
    });
}

void OutputController::invalidatePendingResume()
{
    ++m_resumeGeneration;
    m_resume.reset();
}

bool OutputController::resumeOccurrenceStillActive() const
{
    if (!m_resume) return false;
    const int current = m_player->queueIndex();
    if (current < 0 || current >= static_cast<int>(m_player->queue().size())) return false;
    const Track &row = m_player->queue()[static_cast<std::size_t>(current)];
    const std::string resumePath = m_resume->path.toStdString();
    const std::string resumeOcc = m_resume->occurrenceId.toStdString();
    if (row.path != resumePath || row.queueOccurrenceId != resumeOcc)
        return false;
    if (m_resume->phase == ResumePhase::PendingStart)
        return m_player->pendingDsdTakeoverRequest().has_value() || m_player->hasPendingServiceResolution();
    return m_player->currentTrack().path == resumePath
        && m_player->currentTrack().queueOccurrenceId == resumeOcc;
}

void OutputController::settleResume(const ResumeIntent &intent)
{
    const quint64 requests = m_backend->transportRequests();
    const quint64 generation = intent.resumeGeneration;
    const auto alive = m_alive.token();
    m_loop->scheduleAfter(std::chrono::milliseconds(std::max(0, intent.settleDelayMs)), [this, alive, generation, requests]() {
        if (!alive.alive())
            return;
        if (!m_resume || m_resume->resumeGeneration != generation || generation != m_resumeGeneration)
            return;
        if (m_shuttingDown
            || m_resume->transportGeneration != m_transportGeneration
            || m_resume->transition != m_transition
            || requests != m_backend->transportRequests()
            || !resumeOccurrenceStillActive()) {
            invalidatePendingResume();
            return;
        }
        const ResumeIntent settled = *m_resume;
        m_resume.reset();
        if (!settled.alreadySeeked && settled.positionMs > 0) {
            if (!m_player->setPendingDsdResumePosition(settled.positionMs))
                m_backend->seek(settled.positionMs);
        }
        const Track current = m_player->currentTrack();
        const bool actuallyPlaying = settled.playing && m_backend->state() == PlaybackBackend::State::Playing;
        playbackResumed(current, std::max<qint64>(0, settled.positionMs), actuallyPlaying);
        if (m_profileResumePending && current.path == m_profileTrackPath.toStdString()
            && (actuallyPlaying || (!settled.playing && m_backend->state() == PlaybackBackend::State::Paused))) {
            m_profileResumePending = false;
        }
    });
}

void OutputController::resumePlaybackAt(int index, qint64 position, bool playing, int settleDelayMs)
{
    if (m_shuttingDown || index < 0 || index >= static_cast<int>(m_player->queue().size()))
        return;
    const quint64 generation = ++m_resumeGeneration;
    const Track &row = m_player->queue()[static_cast<std::size_t>(index)];
    m_resume = ResumeIntent{index, QString::fromStdString(row.path), QString::fromStdString(row.queueOccurrenceId),
                            std::max<qint64>(0, position),
                            playing, std::max(0, settleDelayMs), m_transportGeneration,
                            m_transition, generation, false, ResumePhase::PendingStart};
    const bool sameCurrent = index == m_player->queueIndex()
        && !m_player->currentTrack().queueOccurrenceId.empty()
        && row.queueOccurrenceId == m_player->currentTrack().queueOccurrenceId;
    m_issuingResume = true;
    if (sameCurrent) {
        m_player->resumeCurrentAfterOutputSwitch(index, position, playing);
    } else {
        m_player->playAt(index, false, !playing, false, false);
    }
    if (m_player->pendingDsdTakeoverRequest()) {
        m_player->setPendingDsdResumePosition(position, /*seekOnResolve=*/false);
    }
    m_issuingResume = false;
    if (m_resume && m_resume->resumeGeneration == generation
        && m_resume->phase == ResumePhase::PendingStart && !resumeOccurrenceStillActive()) {
        invalidatePendingResume();
    }
}

void OutputController::rememberHealthyPosition()
{
    if (m_backend->state() == PlaybackBackend::State::Playing || m_backend->state() == PlaybackBackend::State::Paused) {
        m_lastHealthyTrackPath = QString::fromStdString(m_player->currentTrack().path);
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
    if (m_profile.mode == "bit-perfect" && !m_profile.device.empty() && deviceErrorLooksLikeBusy(message)) {
        const auto dev = AudioDeviceControl::findSelected(m_profile.deviceId, m_profile.device);
        m_takeoverAvailable = dev && dev->heldByPipeWire();
    }
    publishActions();
}

void OutputController::publishActions()
{
    deviceActionsChanged(canReleaseOutputDevice(), m_takeoverAvailable);
}

void OutputController::setFrontendAvailable(bool available)
{
    assertOwner();
    m_frontendAvailable = available;
    if (available) {
        m_frontendSeen = true;
        if (m_promptId != 0) {
            if (!pollPromptDeadline() && m_promptId != 0) {
                notice(promptNoticeText(), 0);
            }
        } else if (const auto pending = m_player->pendingDsdTakeoverRequest()) {
            showDsdTakeoverPrompt(pending->track, QString::fromStdString(pending->device));
        }
    } else if (m_promptId != 0) {
        resolveDsdTakeover(m_promptId, false);
    }
}

void OutputController::querySharedEndpoints(quint64 requestId, const QString &sinkChoice)
{
    assertOwner();
    const auto nativeEps = m_backend->sharedEndpoints(sinkChoice.toStdString());
    sharedEndpointsReady(requestId, QVector<OutputEndpoint>(nativeEps.begin(), nativeEps.end()),
                              m_backend->supportsSharedEndpoint(), m_backend->outputStatus());
}

void OutputController::invalidatePendingTransport()
{
    assertOwner();
    ++m_transportGeneration;
    invalidatePendingResume();
    m_profileResumePending = false;
}

void OutputController::shutdown()
{
    assertOwner();
    m_shuttingDown = true;
    ++m_transition;
    ++m_transportGeneration;
    invalidatePendingResume();
    closeDsdPrompt();
    m_releaseTimer.stop();
    // The runtime owns this operation; the frontend never waits for hardware.
    m_backend->stop();
    if (!m_takenOverDevice.isEmpty())
        releaseTakenOverDsdDevice();
}
