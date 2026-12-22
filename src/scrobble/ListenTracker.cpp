#include "scrobble/ListenTracker.h"

#include "core/QtEventLoopBridge.h"
#include "native/Json.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <string>

namespace {

constexpr int kThresholdDocumentVersion = 1;

qint64 currentWallSecs() noexcept
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

bool parseStrictIntegralRange(const muzaiten::native::Json &obj, std::string_view key, int minVal, int maxVal, int &out)
{
    const auto *field = muzaiten::native::findField(obj, key);
    if (field == nullptr || !field->is_number()) {
        return false;
    }
    const double number = field->get<double>();
    if (!std::isfinite(number) || std::floor(number) != number) {
        return false;
    }
    if (number < static_cast<double>(minVal) || number > static_cast<double>(maxVal)) {
        return false;
    }
    out = static_cast<int>(number);
    return true;
}

} // namespace

ListenTracker::ListenTracker(muzaiten::native::EventLoop *loop)
    : m_progressTimer(loop != nullptr ? *loop : muzaiten::core::currentOrQtBridgedEventLoop())
{
    m_progressTimer.setInterval(1000);
    m_progressTimer.onTimeout([this]() { checkListenProgress(); });
}

QString ListenTracker::thresholdSettingKey()
{
    return QStringLiteral("scrobble.threshold");
}

std::optional<ListenTracker::Policy> ListenTracker::policyFromJson(const QString &json)
{
    if (json.trimmed().isEmpty()) {
        return std::nullopt;
    }
    const std::string utf8 = json.toStdString();
    const auto parsed = muzaiten::native::parseJson(utf8);
    if (!parsed || !parsed->is_object()) {
        return std::nullopt;
    }
    Policy policy;
    if (!parseStrictIntegralRange(*parsed, "scrobble_percent",
                                  Policy::kMinPercent, Policy::kMaxPercent, policy.percent)
        || !parseStrictIntegralRange(*parsed, "scrobble_min_secs",
                                     Policy::kMinSeconds, Policy::kMaxSeconds, policy.minSecs)) {
        return std::nullopt;
    }
    return policy;
}

QString ListenTracker::policyToJson(Policy policy)
{
    if (!policy.isValid()) {
        policy = Policy{};
    }
    muzaiten::native::Json obj = muzaiten::native::Json::object();
    obj["version"] = kThresholdDocumentVersion;
    obj["scrobble_percent"] = policy.percent;
    obj["scrobble_min_secs"] = policy.minSecs;
    return QString::fromStdString(muzaiten::native::dumpJson(obj));
}

ListenTracker::Policy ListenTracker::loadPolicy(const QString &json)
{
    return policyFromJson(json).value_or(Policy{});
}

qint64 ListenTracker::requiredListenMs(qint64 durationMs, Policy policy) noexcept
{
    if (!policy.isValid()) {
        policy = Policy{};
    }
    const qint64 capMs = static_cast<qint64>(policy.minSecs) * 1000;
    if (durationMs <= 0) {
        return capMs;
    }
    const qint64 percentMs = (durationMs / 100) * policy.percent
        + ((durationMs % 100) * policy.percent) / 100;
    return std::min(percentMs, capMs);
}

bool ListenTracker::setPolicy(Policy policy)
{
    if (!policy.isValid()) {
        return false;
    }
    m_policy = policy;
    return true;
}

bool ListenTracker::setThreshold(int percent, int minSecs)
{
    return setPolicy(Policy{percent, minSecs});
}

bool ListenTracker::isTrackingTrack(const Track &track) const
{
    if (!m_hasCurrentTrack || m_currentTrack.path.isEmpty() || m_currentTrack.path != track.path) {
        return false;
    }
    if (!m_currentTrack.queueOccurrenceId.isEmpty() && !track.queueOccurrenceId.isEmpty()) {
        return m_currentTrack.queueOccurrenceId == track.queueOccurrenceId;
    }
    return true;
}

void ListenTracker::trackStarted(const Track &track)
{
    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = true;
    m_listenReached = false;
    m_activePolicy = m_policy;
    m_startedAtSecs = currentWallSecs();
    m_requiredMs = requiredListenMs(track, m_activePolicy);
    m_accumulatedMs = 0;
    m_segmentTimer.restart();
    m_progressTimer.start();
}

void ListenTracker::resumeTrack(const Track &track, qint64 elapsedMs, bool playing)
{
    resumeTrack(track, elapsedMs, playing, ResumeState{});
}

void ListenTracker::resumeTrack(const Track &track, qint64 elapsedMs, bool playing, const ResumeState &state)
{
    const bool sameActivePlay = isTrackingTrack(track);
    const bool wasReached = state.alreadyReached || (sameActivePlay && m_listenReached);
    if (state.policy && state.policy->isValid()) {
        m_activePolicy = *state.policy;
    } else if (!sameActivePlay) {
        m_activePolicy = m_policy;
    }

    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = playing;
    m_requiredMs = requiredListenMs(track, m_activePolicy);
    m_accumulatedMs = std::max<qint64>(0, elapsedMs);
    // Anchor the timestamp to when the track originally began so the listen
    // reports the real start time.
    m_startedAtSecs = currentWallSecs() - m_accumulatedMs / 1000;
    // If we already passed the threshold or the prior session recorded the
    // listen under its frozen policy, do not emit a duplicate listen.
    m_listenReached = wasReached || (m_accumulatedMs >= m_requiredMs);
    m_segmentTimer.restart();

    if (m_playing && !m_listenReached) {
        m_progressTimer.start();
    } else {
        m_progressTimer.stop();
    }
}

void ListenTracker::playbackStateChanged(bool playing)
{
    if (!m_hasCurrentTrack || m_playing == playing) {
        return;
    }

    if (!playing && m_segmentTimer.isValid()) {
        m_accumulatedMs += m_segmentTimer.elapsedMs();
    } else if (playing) {
        m_segmentTimer.restart();
    }

    m_playing = playing;
    if (m_playing && !m_listenReached) {
        m_progressTimer.start();
    } else {
        m_progressTimer.stop();
    }
}

void ListenTracker::updateDuration(qint64 durationMs, bool accountProvenance,
                                   const QString &supplierExtension, const QString &supplierAccount)
{
    if (!m_hasCurrentTrack || durationMs <= 0) {
        return;
    }
    if (m_currentTrack.durationMs > 0 && std::abs(m_currentTrack.durationMs - durationMs) < 1000) {
        if (accountProvenance && m_currentTrack.isPublicExtensionListing()) {
            m_currentTrack.markAccountDisplayField(Track::AccountDisplayDuration, supplierExtension, supplierAccount);
        }
        return;
    }
    const bool hadNoPublicDuration = m_currentTrack.durationMs <= 0
        || (m_currentTrack.extensionAccountDisplayMask & Track::AccountDisplayDuration);
    m_currentTrack.durationMs = durationMs;
    if (accountProvenance && hadNoPublicDuration && m_currentTrack.isPublicExtensionListing()) {
        m_currentTrack.markAccountDisplayField(Track::AccountDisplayDuration, supplierExtension, supplierAccount);
    }
    m_requiredMs = requiredListenMs(m_currentTrack, m_activePolicy);
    checkListenProgress();
}

void ListenTracker::checkListenProgress()
{
    if (!m_playing || !m_hasCurrentTrack || m_listenReached) {
        return;
    }

    if (playedMs() >= m_requiredMs) {
        m_listenReached = true;
        m_progressTimer.stop();
        listenReached(m_currentTrack, m_startedAtSecs);
    }
}

qint64 ListenTracker::requiredListenMs(const Track &track, Policy policy) const
{
    const qint64 durationMs = track.persistedDisplayFields(Track::Destination::Private).durationMs;
    return requiredListenMs(durationMs, policy);
}

qint64 ListenTracker::playedMs() const
{
    return m_accumulatedMs + (m_playing && m_segmentTimer.isValid() ? m_segmentTimer.elapsedMs() : 0);
}
