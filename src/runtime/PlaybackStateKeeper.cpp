#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "runtime/JsonQt.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "player/PlayerCore.h"
#include "playback/PlaybackBackend.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace {
QString stateName(PlaybackBackend::State state)
{
    switch (state) {
    case PlaybackBackend::State::Playing:
    case PlaybackBackend::State::Buffering: return QStringLiteral("playing");
    case PlaybackBackend::State::Paused: return QStringLiteral("paused");
    case PlaybackBackend::State::Error: return QStringLiteral("error");
    case PlaybackBackend::State::Stopped: return QStringLiteral("stopped");
    }
    return QStringLiteral("stopped");
}

bool parseStrictIntegralRange(const muzaiten::native::Json &obj, std::string_view key, int minVal, int maxVal, int &out)
{
    const auto *value = muzaiten::native::findField(obj, key);
    if (!value || !value->is_number()) return false;
    const auto integer = muzaiten::native::getInt64(*value);
    if (!integer || *integer < minVal || *integer > maxVal) return false;
    out = static_cast<int>(*integer);
    return true;
}
}

PlaybackStateKeeper::PlaybackStateKeeper(PlayerCore &player, PlaybackBackend &backend, Database &library,
                                         SettingsStore &state, QueueSession &queue)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_player(player), m_backend(backend), m_library(library), m_state(state), m_queue(queue)
    , m_saveTimer(*m_loop)
{
    const auto parsedSettings = muzaiten::native::parseJson(m_library.setting("playback.resumeSettings"));
    const auto settings = (parsedSettings && parsedSettings->is_object()) ? *parsedSettings : muzaiten::native::Json::object();
    m_savePosition = muzaiten::jsonqt::boolField(settings, "savePosition", true);
    m_restoreState = muzaiten::jsonqt::boolField(settings, "restorePlaybackState", true);
    const auto alive = m_alive.token();
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(5000);
    m_saveTimer.onTimeout([this, alive] { if (alive.alive()) save(); });
    m_nativeConns.push_back(m_player.stopAfterTriggered.connectScoped(alive, [this] { invalidateResume(); }));
    m_nativeConns.push_back(m_player.queueChanged.connectScoped(alive, [this] {
        if (!m_issuingResume) {
            if (resumeOccurrenceStillActive()) m_resume->index = m_player.queueIndex();
            else invalidateResume();
        }
        schedule();
    }));
    m_nativeConns.push_back(m_player.queueReset.connectScoped(alive, [this] { invalidateResume(); schedule(); }));
    m_nativeConns.push_back(m_player.currentIndexChanged.connectScoped(alive, [this](int, bool) {
        if (!m_issuingResume) {
            if (resumeOccurrenceStillActive()) m_resume->index = m_player.queueIndex();
            else invalidateResume();
        }
    }));
    m_nativeConns.push_back(m_player.trackStartBlocked.connectScoped(
        alive, [this](const std::string &) { invalidateResume(); }));
    m_nativeConns.push_back(m_player.trackStartSkipped.connectScoped(
        alive, [this](const Track &track, const std::string &, std::string) {
        if (m_resume && m_resume->path.toStdString() == track.path) invalidateResume();
    }));
    m_nativeConns.push_back(m_player.currentTrackChanged.connectScoped(alive, [this, alive](const Track &track, bool) {
        schedule();
        if (!m_resume) return;
        if (m_resume->phase != ResumePhase::PendingStart) {
            if (!resumeOccurrenceStillActive()) invalidateResume();
            return;
        }
        if (m_resume->generation != m_resumeGeneration || m_resume->path.toStdString() != track.path
            || m_resume->index != m_player.queueIndex() || m_player.currentTrack().path != track.path
            || m_player.currentTrack().queueOccurrenceId != m_resume->occurrenceId.toStdString()
            || m_player.pendingDsdTakeoverRequest() || m_player.hasPendingServiceResolution()) return;
        m_resume->phase = ResumePhase::Settling;
        const quint64 generation = m_resume->generation;
        // Queue settlement past the synchronous backend play/loadPaused call so
        // settleResume captures the started source's transport request count.
        muzaiten::native::postGuarded(*m_loop, alive, [this, generation] {
            if (!m_resume || m_resume->generation != generation) return;
            if (!resumeOccurrenceStillActive()) {
                m_resume.reset();
                return;
            }
            settleResume(*m_resume);
        });
    }));
    m_nativeConns.push_back(m_backend.stateChanged.connectScoped(
        alive, [this](PlaybackBackend::State) { schedule(false, 250); }));
    m_nativeConns.push_back(m_backend.positionChanged.connectScoped(
        alive, [this](qint64) { schedule(false, 5000); }));
}

PlaybackStateKeeper::~PlaybackStateKeeper()
{
    m_alive.invalidate();
    m_saveTimer.stop();
}

void PlaybackStateKeeper::setResumeSettings(bool savePosition, bool restoreState)
{
    if (m_stopping) return;
    m_savePosition = savePosition;
    m_restoreState = restoreState;
    const muzaiten::native::Json settings = {{"savePosition", savePosition},
                                             {"restorePlaybackState", restoreState}};
    if (!m_library.setSetting("playback.resumeSettings", muzaiten::native::dumpJson(settings)))
        failed(QString::fromStdString(m_library.lastError()));
}

void PlaybackStateKeeper::schedule(bool immediate, int delayMs)
{
    if (!m_restored || m_stopping || (!m_savePosition && !m_restoreState)) return;
    if (immediate) {
        m_saveTimer.stop();
        save();
        return;
    }
    const int targetMs = std::max(0, delayMs);
    if (!m_saveTimer.isActive() || m_saveTimer.remainingTime() > targetMs) {
        m_saveTimer.start(targetMs);
    }
}

std::optional<ListenTracker::ResumeState> PlaybackStateKeeper::takeRestoredListenState(const Track &track)
{
    if (!m_settledListenState || m_settledListenTrack.toStdString() != track.path) {
        return std::nullopt;
    }
    if (!m_settledListenOccurrence.isEmpty() && !track.queueOccurrenceId.empty()
        && m_settledListenOccurrence.toStdString() != track.queueOccurrenceId) {
        return std::nullopt;
    }
    m_settledListenTrack.clear();
    m_settledListenOccurrence.clear();
    return std::exchange(m_settledListenState, std::nullopt);
}

void PlaybackStateKeeper::save(bool force)
{
    if (!m_restored || m_stopping || (!m_savePosition && !m_restoreState)) return;
    const qint64 sourcePosition = m_resume ? m_resume->positionMs : m_backend.resumePosition();
    const qint64 position = m_savePosition ? std::max<qint64>(0, sourcePosition) : 0;
    const QString name = m_resume ? (m_resume->playing ? QStringLiteral("playing") : QStringLiteral("paused"))
                                 : stateName(m_backend.state());
    const QString track = m_resume ? m_resume->path : QString::fromStdString(m_player.currentTrack().path);
    std::optional<ListenTracker::ResumeState> listenState;
    if (m_savePosition) {
        if (m_resume) {
            listenState = m_resume->listenState;
        } else if (m_listenTracker && m_listenTracker->isTrackingTrack(m_player.currentTrack())) {
            listenState = ListenTracker::ResumeState{
                m_listenTracker->isListenReached(),
                m_listenTracker->activePolicy(),
            };
        }
    }
    const bool listenReached = listenState ? listenState->alreadyReached : false;
    const std::optional<ListenTracker::Policy> listenPolicy = listenState ? listenState->policy : std::nullopt;
    if (!force && std::llabs(position - m_lastPosition) < 5000 && name == m_lastState && track == m_lastTrack
        && listenReached == m_lastListenReached && listenPolicy == m_lastListenPolicy) {
        return;
    }
    muzaiten::native::Json root = {
        {"queueIndex", m_resume ? m_resume->index : m_player.queueIndex()},
        {"trackPath", muzaiten::jsonqt::jstr(track)},
        {"positionMs", muzaiten::jsonqt::jstr(QString::number(position))},
        {"state", muzaiten::jsonqt::jstr(name)},
    };
    if (listenState) {
        root["listenReached"] = listenState->alreadyReached;
        if (listenState->policy && listenState->policy->isValid()) {
            root["listenPolicyPercent"] = listenState->policy->percent;
            root["listenPolicyMinSecs"] = listenState->policy->minSecs;
        }
    }
    m_queue.scheduleQueueStateSave(true);
    auto parsedSaved = muzaiten::native::parseJson(m_state.setting("playback.state"));
    auto saved = (parsedSaved && parsedSaved->is_object()) ? std::move(*parsedSaved) : muzaiten::native::Json::object();
    saved.erase("savedAt");
    if (saved == root) return;
    root["savedAt"] = static_cast<qint64>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
    if (!m_state.setSetting("playback.state", muzaiten::native::dumpJson(root))) {
        failed(QString::fromStdString(m_state.lastError()));
        return;
    }
    m_lastPosition = position;
    m_lastState = name;
    m_lastTrack = track;
    m_lastListenReached = listenReached;
    m_lastListenPolicy = listenPolicy;
}

void PlaybackStateKeeper::restore()
{
    if (m_stopping) return;
    m_restored = true;
    if (!m_restoreState) return;
    const auto parsedRoot = muzaiten::native::parseJson(m_state.setting("playback.state"));
    const auto root = (parsedRoot && parsedRoot->is_object()) ? *parsedRoot : muzaiten::native::Json::object();
    const int index = muzaiten::jsonqt::intField(root, "queueIndex", -1);
    const std::string path = muzaiten::native::getString(root, "trackPath");
    const QString state = muzaiten::jsonqt::qstr(root, "state");
    if (index < 0 || index >= static_cast<int>(m_player.queue().size()) || path.empty()
        || m_player.queue()[static_cast<std::size_t>(index)].path != path
        || (state != QStringLiteral("playing") && state != QStringLiteral("paused"))) return;
    const bool playing = state == QStringLiteral("playing") && !m_player.queue()[static_cast<std::size_t>(index)].hasServiceSource();
    std::optional<ListenTracker::ResumeState> listenState;
    const auto *reachedVal = muzaiten::native::findField(root, "listenReached");
    int savedPct = 0;
    int savedSecs = 0;
    const bool hasPolicy = parseStrictIntegralRange(root, "listenPolicyPercent",
                                                    ListenTracker::Policy::kMinPercent,
                                                    ListenTracker::Policy::kMaxPercent, savedPct)
        && parseStrictIntegralRange(root, "listenPolicyMinSecs",
                                    ListenTracker::Policy::kMinSeconds,
                                    ListenTracker::Policy::kMaxSeconds, savedSecs);
    if ((reachedVal && reachedVal->is_boolean()) || hasPolicy) {
        ListenTracker::ResumeState parsed;
        parsed.alreadyReached = reachedVal && reachedVal->is_boolean() && reachedVal->get<bool>();
        if (hasPolicy) {
            parsed.policy = ListenTracker::Policy{savedPct, savedSecs};
        }
        listenState = parsed;
    }
    resumeAtWithListenState(index, muzaiten::jsonqt::qstr(root, "positionMs").toLongLong(),
                            playing, 250, listenState);
}

void PlaybackStateKeeper::invalidateResume() { ++m_resumeGeneration; m_resume.reset(); }

bool PlaybackStateKeeper::resumeOccurrenceStillActive() const
{
    if (!m_resume) return false;
    const int current = m_player.queueIndex();
    if (current < 0 || current >= static_cast<int>(m_player.queue().size())) return false;
    const Track &row = m_player.queue()[static_cast<std::size_t>(current)];
    const std::string resumePath = m_resume->path.toStdString();
    const std::string resumeOcc = m_resume->occurrenceId.toStdString();
    if (row.path != resumePath || row.queueOccurrenceId != resumeOcc)
        return false;
    if (m_resume->phase == ResumePhase::PendingStart)
        return m_player.pendingDsdTakeoverRequest().has_value() || m_player.hasPendingServiceResolution();
    return m_player.currentTrack().path == resumePath
        && m_player.currentTrack().queueOccurrenceId == resumeOcc;
}

void PlaybackStateKeeper::resumeAt(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs)
{
    resumeAtWithListenState(queueIndex, positionMs, playing, settleDelayMs, std::nullopt);
}

void PlaybackStateKeeper::resumeAtWithListenState(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs,
                                                  std::optional<ListenTracker::ResumeState> listenState)
{
    if (m_stopping || queueIndex < 0 || queueIndex >= static_cast<int>(m_player.queue().size())) return;
    const quint64 generation = ++m_resumeGeneration;
    const Track &row = m_player.queue()[static_cast<std::size_t>(queueIndex)];
    m_resume = ResumeIntent{queueIndex, QString::fromStdString(row.path), QString::fromStdString(row.queueOccurrenceId),
                            positionMs, playing, settleDelayMs, generation, ResumePhase::PendingStart, listenState};
    m_issuingResume = true;
    if (row.hasServiceSource() && !playing) m_player.restoreServicePaused(queueIndex, positionMs);
    else m_player.playAt(queueIndex, false, !playing);
    if (m_player.pendingDsdTakeoverRequest()) {
        m_player.setPendingDsdResumePosition(positionMs, /*seekOnResolve=*/false);
    }
    m_issuingResume = false;
}

void PlaybackStateKeeper::settleResume(const ResumeIntent &intent)
{
    const quint64 requests = m_backend.transportRequests();
    const quint64 generation = intent.generation;
    const auto alive = m_alive.token();
    m_loop->scheduleAfter(std::chrono::milliseconds(std::max(0, intent.settleDelayMs)), [this, alive, generation, requests] {
        if (!alive.alive()) return;
        if (!m_resume || m_resume->generation != generation || generation != m_resumeGeneration) return;
        if (requests != m_backend.transportRequests() || !resumeOccurrenceStillActive()) {
            m_resume.reset();
            return;
        }
        const auto settled = *m_resume;
        m_resume.reset();
        if (settled.positionMs > 0) {
            if (!m_player.currentTrack().hasServiceSource() || settled.playing) m_player.seekTo(settled.positionMs);
            positionRestored(settled.positionMs);
        }
        const bool actuallyPlaying = settled.playing && m_backend.state() == PlaybackBackend::State::Playing;
        const Track current = m_player.currentTrack();
        m_settledListenTrack = QString::fromStdString(current.path);
        m_settledListenOccurrence = QString::fromStdString(current.queueOccurrenceId);
        m_settledListenState = settled.listenState;
        resumeScrobblers(current, std::max<qint64>(0, settled.positionMs), actuallyPlaying);
        m_settledListenState.reset();
        m_settledListenTrack.clear();
        m_settledListenOccurrence.clear();
        const bool restored = actuallyPlaying || (!settled.playing && m_backend.state() == PlaybackBackend::State::Paused);
        resumeSettled(restored, settled.path);
        save(true);
    });
}

void PlaybackStateKeeper::shutdown()
{
    if (m_stopping) return;
    save(true);
    invalidateResume();
    m_saveTimer.stop();
    m_stopping = true;
}
