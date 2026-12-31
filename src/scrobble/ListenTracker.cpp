#include "scrobble/ListenTracker.h"

#include "native/EventLoop.h"
#include "native/Json.h"
#include "native/Utf8.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>

namespace {

constexpr int kThresholdDocumentVersion = 1;

std::int64_t currentWallSecs() noexcept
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
    : m_progressTimer(loop != nullptr ? *loop : muzaiten::native::EventLoop::requireCurrent())
{
    m_progressTimer.setSingleShot(true);
    m_progressTimer.onTimeout([this]() { checkListenProgress(); });
}

std::string ListenTracker::thresholdSettingKey()
{
    return "scrobble.threshold";
}

std::optional<ListenTracker::Policy> ListenTracker::policyFromJson(std::string_view json)
{
    if (muzaiten::native::trimUnicode(json).empty()) {
        return std::nullopt;
    }
    const auto parsed = muzaiten::native::parseJson(json);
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

std::string ListenTracker::policyToJson(Policy policy)
{
    if (!policy.isValid()) {
        policy = Policy{};
    }
    muzaiten::native::Json obj = muzaiten::native::Json::object();
    obj["version"] = kThresholdDocumentVersion;
    obj["scrobble_percent"] = policy.percent;
    obj["scrobble_min_secs"] = policy.minSecs;
    return muzaiten::native::dumpJson(obj);
}

ListenTracker::Policy ListenTracker::loadPolicy(std::string_view json)
{
    return policyFromJson(json).value_or(Policy{});
}

std::int64_t ListenTracker::requiredListenMs(std::int64_t durationMs, Policy policy) noexcept
{
    if (!policy.isValid()) {
        policy = Policy{};
    }
    const std::int64_t capMs = static_cast<std::int64_t>(policy.minSecs) * 1000;
    if (durationMs <= 0) {
        return capMs;
    }
    const std::int64_t percentMs = (durationMs / 100) * policy.percent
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
    if (!m_hasCurrentTrack || m_currentTrack.path.empty() || m_currentTrack.path != track.path) {
        return false;
    }
    if (!m_currentTrack.queueOccurrenceId.empty() && !track.queueOccurrenceId.empty()) {
        return m_currentTrack.queueOccurrenceId == track.queueOccurrenceId;
    }
    return true;
}

void ListenTracker::trackStarted(const Track &track, bool playing)
{
    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = playing;
    m_listenReached = false;
    m_activePolicy = m_policy;
    m_startedAtSecs = currentWallSecs();
    m_requiredMs = requiredListenMs(track, m_activePolicy);
    m_accumulatedMs = 0;
    m_segmentTimer.restart();
    scheduleCheck();
}

void ListenTracker::resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing)
{
    // Without a saved state, a position past the threshold is the only sign
    // that the prior session recorded the listen.
    resumePlay(track, elapsedMs, playing, ResumeState{}, false);
}

void ListenTracker::resumeTrack(const Track &track, std::int64_t elapsedMs, bool playing, const ResumeState &state)
{
    resumePlay(track, elapsedMs, playing, state, true);
}

void ListenTracker::resumePlay(const Track &track, std::int64_t elapsedMs, bool playing, const ResumeState &state,
                               bool stateKnown)
{
    const bool sameActivePlay = isTrackingTrack(track);
    const bool wasReached = state.alreadyReached || (sameActivePlay && m_listenReached);
    if (state.policy && state.policy->isValid()) {
        m_activePolicy = *state.policy;
    } else if (!sameActivePlay) {
        m_activePolicy = m_policy;
    }

    const std::int64_t before = sameActivePlay ? heardMs()
                                               : std::max<std::int64_t>(0, state.heardMs.value_or(elapsedMs));
    m_currentTrack = track;
    m_hasCurrentTrack = true;
    m_playing = playing;
    m_requiredMs = requiredListenMs(track, m_activePolicy);
    m_accumulatedMs = before;
    m_listenReached = wasReached;
    if (!sameActivePlay) {
        if (!wasReached && !state.heardMs && m_accumulatedMs >= m_requiredMs) {
            if (stateKnown) {
                // The listener jumped here: the position is not time heard, so
                // the play has to earn its listen from now on.
                m_accumulatedMs = 0;
            } else {
                m_listenReached = true;
            }
        }
        // Anchor the timestamp to when the track originally began so the listen
        // reports the real start time.
        m_startedAtSecs = currentWallSecs() - m_accumulatedMs / 1000;
    }
    m_segmentTimer.restart();
    scheduleCheck();
}

void ListenTracker::playbackStateChanged(bool playing)
{
    if (!m_hasCurrentTrack || m_playing == playing) {
        return;
    }

    if (playing) {
        if (m_accumulatedMs == 0) m_startedAtSecs = currentWallSecs();
        m_segmentTimer.restart();
    } else {
        checkListenProgress();
        m_accumulatedMs = heardMs();
    }

    m_playing = playing;
    scheduleCheck();
}

void ListenTracker::updateDuration(std::int64_t durationMs, bool accountProvenance,
                                   const std::string &supplierExtension, const std::string &supplierAccount)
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

    if (heardMs() >= m_requiredMs) {
        m_listenReached = true;
        m_progressTimer.stop();
        listenReached(m_currentTrack, m_startedAtSecs);
    } else {
        scheduleCheck();
    }
}

void ListenTracker::scheduleCheck()
{
    if (!m_playing || m_listenReached) {
        m_progressTimer.stop();
        return;
    }
    const std::int64_t remainingMs = std::max<std::int64_t>(0, m_requiredMs - heardMs());
    m_progressTimer.start(static_cast<int>(std::min<std::int64_t>(remainingMs, std::numeric_limits<int>::max())));
}

std::int64_t ListenTracker::requiredListenMs(const Track &track, Policy policy) const
{
    const std::int64_t durationMs = track.persistedDisplayFields(Track::Destination::Private).durationMs;
    return requiredListenMs(durationMs, policy);
}

std::int64_t ListenTracker::heardMs() const
{
    return m_accumulatedMs + (m_playing && m_segmentTimer.isValid() ? m_segmentTimer.elapsedMs() : 0);
}
