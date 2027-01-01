#include "app/AppCoreInternal.h"
#include "app/LegacyUpgrade.h"
#include <cassert>
#include <charconv>
#include <cstdlib>
#include <format>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "native/Utf8.h"
#include "native/Json.h"

namespace {

using namespace muzaiten::app_core_detail;
using muzaiten::native::Json;
namespace nj = muzaiten::native;

constexpr int kDefaultDeferredRadioTimeoutMs = 30000;
constexpr int kMaxDeferredRadioTimeoutMs = 300000;

bool parseDeferredRadioTimeoutMs(const Json &args, int *outMs, std::string *outError)
{
    const Json *value = nj::findField(args, "timeout_ms");
    if (!value) {
        *outMs = kDefaultDeferredRadioTimeoutMs;
        return true;
    }
    if (!value->is_number()) {
        *outError = "timeout_ms must be a positive number";
        return false;
    }
    const double ms = value->get<double>();
    if (!std::isfinite(ms) || ms <= 0.0) {
        *outError = "timeout_ms must be a positive number";
        return false;
    }
    if (ms > static_cast<double>(kMaxDeferredRadioTimeoutMs)) {
        *outError = std::format("timeout_ms must not exceed {} ms", kMaxDeferredRadioTimeoutMs);
        return false;
    }
    *outMs = std::max(1, static_cast<int>(std::ceil(ms)));
    return true;
}

// Reports the end of one IPC command: its answer, or null when every copy of
// its deferred reply is gone without one.
class IpcCommandEnd {
public:
    IpcCommandEnd(muzaiten::native::EventLoop &loop, muzaiten::native::AliveToken ownerAlive,
                  std::function<void(const Json *)> ended)
        : m_loop(loop), m_ownerAlive(std::move(ownerAlive)), m_ended(std::move(ended)) {}
    IpcCommandEnd(const IpcCommandEnd &) = delete;
    IpcCommandEnd &operator=(const IpcCommandEnd &) = delete;
    ~IpcCommandEnd()
    {
        if (m_ended && m_ownerAlive)
            muzaiten::native::postGuarded(m_loop, m_ownerAlive, [ended = std::move(m_ended)] { ended(nullptr); });
    }

    void end(const Json *reply)
    {
        if (const auto ended = std::exchange(m_ended, {}); ended && m_ownerAlive) ended(reply);
    }

private:
    muzaiten::native::EventLoop &m_loop;
    muzaiten::native::AliveToken m_ownerAlive;
    std::function<void(const Json *)> m_ended;
};

// The IPC answer to an artist, mix or taste-seed radio start. Inside an IPC
// request the answer waits for the start's outcome ("started", the given
// unavailable word, or "canceled" when a later start, Stop, client disconnect,
// or server deadline ended it); a direct call is answered "started" as soon as
// the start is accepted.
class DeferredRadioReply {
public:
    DeferredRadioReply(muzaiten::native::EventLoop *loop, muzaiten::native::AliveToken ownerAlive,
                       IpcServer *ipc, std::string key, std::string unavailable,
                       std::function<void(std::uint64_t)> cancelPreparation,
                       int deadlineMs = kDefaultDeferredRadioTimeoutMs,
                       std::unordered_map<std::uint64_t, int> *activeDeadlines = nullptr)
        : m_key(std::move(key))
        , m_deadlineMs(deadlineMs > 0 ? std::min(deadlineMs, kMaxDeferredRadioTimeoutMs)
                                      : kDefaultDeferredRadioTimeoutMs)
    {
        if (ipc == nullptr) {
            return;
        }
        auto state = std::make_shared<State>();
        state->loop = loop;
        state->ownerAlive = std::move(ownerAlive);
        state->ipc = ipc;
        state->ipcAlive = ipc->aliveToken();
        state->requester = ipc->requester();
        state->key = m_key;
        state->unavailable = std::move(unavailable);
        state->cancelPreparation = std::move(cancelPreparation);
        state->activeDeadlines = activeDeadlines;
        state->deadline = muzaiten::native::Deadline(m_deadlineMs);
        state->reply = ipc->deferReply([state]() {
            state->disconnected = true;
            state->stopTimer();
            if (!state->committed && state->cancelPreparation && state->preparationId != 0) {
                state->cancelPreparation(state->preparationId);
            }
        });
        if (state->reply) {
            m_state = std::move(state);
        } else if (ipc->isCurrentCallDeferralRefused()) {
            m_refused = true;
        }
    }

    bool refusedDeferral() const { return m_refused; }

    AppCore::RadioStartHooks hooks() const
    {
        if (!m_state) {
            return {};
        }
        AppCore::RadioStartHooks hooks;
        hooks.stillAccepted = [state = m_state]() {
            if (state->disconnected || state->replied || state->expireIfOverdue()) {
                return false;
            }
            return state->ipcAlive && state->ipc != nullptr
                && state->ipc->isRequesterConnected(state->requester);
        };
        hooks.commitAcceptance = [state = m_state]() {
            return state->commit();
        };
        hooks.finished = [state = m_state](AppCore::RadioStartOutcome outcome) {
            if (!state->committed && state->expireIfOverdue()) {
                return;
            }
            state->stopTimer();
            // A start that was committed has happened, also without its client.
            if (state->replied || state->timedOut || (state->disconnected && !state->committed)) {
                return;
            }
            state->replied = true;
            std::string word = "started";
            if (outcome == AppCore::RadioStartOutcome::Unavailable) {
                word = state->unavailable;
            } else if (outcome == AppCore::RadioStartOutcome::Canceled) {
                word = "canceled";
            }
            state->deliver(Json{{state->key, word}});
        };
        return hooks;
    }

    Json accepted(std::uint64_t preparationId) const
    {
        if (m_state) {
            m_state->preparationId = preparationId;
            if (!m_state->expireIfOverdue() && m_state->ownerAlive && m_state->loop != nullptr) {
                m_state->timer = std::make_unique<muzaiten::native::NativeTimer>(*m_state->loop);
                m_state->timer->setSingleShot(true);
                m_state->timer->onTimeout([state = m_state]() {
                    if (!state->ownerAlive || state->replied || state->disconnected || state->timedOut || state->committed) {
                        state->stopTimer();
                        return;
                    }
                    if (!state->expireIfOverdue() && state->timer != nullptr) {
                        const std::int64_t remaining = state->deadline.remainingTimeMs();
                        state->timer->start(static_cast<int>(std::clamp<std::int64_t>(remaining, 1, kMaxDeferredRadioTimeoutMs)));
                    }
                });
                const std::int64_t remaining = m_state->deadline.remainingTimeMs();
                const int intervalMs = static_cast<int>(std::clamp<std::int64_t>(remaining, 0, kMaxDeferredRadioTimeoutMs));
                m_state->timer->start(intervalMs);
                if (m_state->activeDeadlines != nullptr) {
                    (*m_state->activeDeadlines)[preparationId] = m_deadlineMs;
                }
            }
            return Json::object();
        }
        return Json{{m_key, "started"}};
    }

    Json refused(const std::string &word) const
    {
        const Json payload{{m_key, word}};
        if (m_state) {
            if (!m_state->replied) {
                m_state->stopTimer();
                m_state->replied = true;
                m_state->deliver(payload);
            }
            return Json::object();
        }
        return payload;
    }

private:
    struct State {
        muzaiten::native::EventLoop *loop = nullptr;
        muzaiten::native::AliveToken ownerAlive;
        IpcServer *ipc = nullptr;
        muzaiten::native::AliveToken ipcAlive;
        std::uint64_t requester = 0;
        IpcServer::Reply reply;
        std::unique_ptr<muzaiten::native::NativeTimer> timer;
        muzaiten::native::Deadline deadline;
        std::function<void(std::uint64_t)> cancelPreparation;
        std::unordered_map<std::uint64_t, int> *activeDeadlines = nullptr;
        std::string key;
        std::string unavailable;
        std::uint64_t preparationId = 0;
        bool committed = false;
        bool disconnected = false;
        bool timedOut = false;
        bool replied = false;

        void deliver(Json payload)
        {
            reply(std::move(payload));
        }

        bool commit()
        {
            if (committed) {
                return true;
            }
            if (disconnected || replied || expireIfOverdue()) {
                return false;
            }
            if (!ipcAlive || ipc == nullptr || !ipc->isRequesterConnected(requester)) {
                disconnected = true;
                stopTimer();
                return false;
            }
            committed = true;
            stopTimer();
            return true;
        }

        bool expireIfOverdue()
        {
            if (committed) {
                return false;
            }
            if (timedOut) {
                return true;
            }
            if (deadline.isForever() || !deadline.hasExpired()) {
                return false;
            }
            stopTimer();
            timedOut = true;
            if (!replied && !disconnected) {
                replied = true;
                if (cancelPreparation && preparationId != 0) {
                    cancelPreparation(preparationId);
                }
                deliver(Json{{"error", "radio start timed out"}});
            }
            return true;
        }

        void stopTimer()
        {
            if (ownerAlive && activeDeadlines != nullptr && preparationId != 0) {
                activeDeadlines->erase(preparationId);
            }
            if (timer != nullptr) {
                timer->stop();
                timer.reset();
            }
        }
    };

    std::shared_ptr<State> m_state;
    std::string m_key;
    int m_deadlineMs = kDefaultDeferredRadioTimeoutMs;
    bool m_refused = false;
};

// Radio settings defaults/limits (plans/music-recommendation-plan.md, "Batch
// radio queue"). batchSize == 1 must reproduce the pre-batch, pure-JIT

// A sync row identifies a live occurrence. Its display fields cannot reconstruct
// the private catalogue, service routing or queue data needed for playback.
bool resolveQueueOccurrences(const Json &rows, const std::vector<Track> &queue, std::vector<Track> &out)
{
    if (!rows.is_array()) return false;
    std::unordered_map<std::string, const Track *> remaining;
    remaining.reserve(queue.size());
    for (const Track &track : queue) {
        if (!track.queueOccurrenceId.empty()) remaining.emplace(track.queueOccurrenceId, &track);
    }
    out.reserve(static_cast<std::ptrdiff_t>(rows.size()));
    for (const auto &requested : rows) {
        if (!requested.is_object()) return false;
        const std::string occId = nj::getString(requested, "occurrence_id");
        const auto it = remaining.find(occId);
        if (it == remaining.end()) return false;
        const Track *track = it->second;
        remaining.erase(it);
        if (!track || track->path.empty() || nj::getString(requested, "path") != track->path)
            return false;
        const auto live = trackJson(*track);
        for (const char *key : {"portable", "source_file", "source_version", "source_album",
                                "source_track", "extension_connection_id", "extension_id"}) {
            if (const Json *reqVal = nj::findField(requested, key)) {
                const Json *liveVal = nj::findField(live, key);
                if (!liveVal || *reqVal != *liveVal) return false;
            }
        }
        out.push_back(*track);
    }
    return true;
}

Json reasonComponentsJson(const std::vector<TrackScorer::Component> &components)
{
    Json array = Json::array();
    for (const TrackScorer::Component &component : components) {
        array.push_back(Json{
            {"name", component.name},
            {"value", component.value},
        });
    }
    return array;
}

} // namespace

std::string AppCore::ipcStoreGeneration() const
{
    if (m_selectedHistory) {
        return m_selectedHistory->corePath().generationId().text();
    }
    return m_ipcStoreGeneration;
}

void AppCore::setIpcStoreGeneration(std::string generation)
{
    m_ipcStoreGeneration = std::move(generation);
}

void AppCore::setIpcIncarnation(std::uint64_t incarnation)
{
    m_ipcIncarnation = incarnation;
}

void AppCore::bumpIpcIncarnation()
{
    ++m_ipcIncarnation;
    m_ipcDedupWindows.clear();
    m_ipcDedupActorLru.clear();
    m_ipcDedupGlobalEntries.clear();
    m_ipcDedupTotalBytes = 0;
}

void AppCore::setIpcClock(std::function<std::int64_t()> clock)
{
    m_ipcClock = std::move(clock);
}

void AppCore::setIpcDedupPolicy(std::int64_t windowMs, int maxEntriesPerActor)
{
    m_ipcDedupWindowMs = windowMs;
    m_ipcDedupMaxEntries = std::max(1, maxEntriesPerActor);
}

void AppCore::setIpcDedupBounds(int maxActors, std::size_t maxTotalBytes)
{
    m_ipcDedupMaxActors = std::max(1, maxActors);
    m_ipcDedupMaxTotalBytes = std::max<std::size_t>(1024, maxTotalBytes);
    enforceIpcDedupBounds(0);
}

AppCore::IpcDedupStats AppCore::ipcDedupStats() const
{
    return {
        static_cast<int>(m_ipcDedupWindows.size()),
        static_cast<int>(m_ipcDedupGlobalEntries.size()),
        m_ipcDedupTotalBytes,
        m_ipcDedupMaxActors,
        m_ipcDedupMaxTotalBytes,
    };
}

void AppCore::evictIpcDedupEntry(const std::string &dedupKey, std::uint64_t commandId, bool updateFloor)
{
    auto windowIt = m_ipcDedupWindows.find(dedupKey);
    if (windowIt == m_ipcDedupWindows.end()) {
        return;
    }
    auto &window = windowIt->second;
    auto entryIt = window.entries.find(commandId);
    if (entryIt == window.entries.end()) {
        return;
    }
    m_ipcDedupGlobalEntries.erase(entryIt->second.globalIt);
    const std::size_t bytes = static_cast<std::size_t>(entryIt->second.estimatedBytes);
    window.totalBytes = window.totalBytes > bytes ? window.totalBytes - bytes : 0;
    m_ipcDedupTotalBytes = m_ipcDedupTotalBytes > bytes ? m_ipcDedupTotalBytes - bytes : 0;
    if (updateFloor) {
        window.evictedFloorId = std::max(window.evictedFloorId, commandId);
    }
    window.entries.erase(entryIt);
    while (!window.order.empty() && !window.entries.contains(window.order.front())) {
        window.order.pop_front();
    }
}

void AppCore::sweepExpiredIpcDedupEntries(std::int64_t nowMs)
{
    if (m_ipcDedupWindowMs < 0) {
        return;
    }
    while (!m_ipcDedupGlobalEntries.empty()) {
        const IpcDedupGlobalRef front = m_ipcDedupGlobalEntries.front();
        if (nowMs - front.recordedAtMs <= m_ipcDedupWindowMs) {
            break;
        }
        const auto sizeBefore = m_ipcDedupGlobalEntries.size();
        evictIpcDedupEntry(front.dedupKey, front.commandId, /*updateFloor=*/true);
        if (m_ipcDedupGlobalEntries.size() == sizeBefore) {
            m_ipcDedupGlobalEntries.pop_front();
        }
    }
}

void AppCore::evictOldestIpcDedupActor()
{
    if (m_ipcDedupActorLru.empty()) {
        return;
    }
    const std::string victimKey = m_ipcDedupActorLru.back();
    m_ipcDedupActorLru.pop_back();
    auto victimIt = m_ipcDedupWindows.find(victimKey);
    if (victimIt == m_ipcDedupWindows.end()) {
        return;
    }
    for (auto it = victimIt->second.entries.begin(); it != victimIt->second.entries.end(); ++it) {
        m_ipcDedupGlobalEntries.erase(it->second.globalIt);
    }
    const std::size_t victimBytes = static_cast<std::size_t>(victimIt->second.totalBytes);
    m_ipcDedupTotalBytes = m_ipcDedupTotalBytes > victimBytes ? m_ipcDedupTotalBytes - victimBytes : 0;
    m_ipcDedupWindows.erase(victimIt);
}

void AppCore::enforceIpcDedupBounds(std::size_t incomingBytes)
{
    while (static_cast<int>(m_ipcDedupWindows.size()) > m_ipcDedupMaxActors && !m_ipcDedupActorLru.empty()) {
        evictOldestIpcDedupActor();
    }
    while (!m_ipcDedupGlobalEntries.empty()
           && m_ipcDedupTotalBytes + incomingBytes > m_ipcDedupMaxTotalBytes) {
        const IpcDedupGlobalRef front = m_ipcDedupGlobalEntries.front();
        const auto sizeBefore = m_ipcDedupGlobalEntries.size();
        evictIpcDedupEntry(front.dedupKey, front.commandId, /*updateFloor=*/true);
        if (m_ipcDedupGlobalEntries.size() == sizeBefore) {
            m_ipcDedupGlobalEntries.pop_front();
        }
    }
}

std::int64_t AppCore::ipcNowMs() const
{
    return m_ipcClock ? m_ipcClock() : nowEpochMs();
}

Json AppCore::ipcPromptJson() const
{
    if (!m_output) return Json::object();
    const auto active = m_output->activePrompt();
    if (!active.has_value()) return Json::object();
    Json allowedTiers = Json::array();
    for (const auto tier : active->allowedTiers) {
        allowedTiers.push_back(muzaiten::accessTierName(tier));
    }
    return Json{
        {"request_id", static_cast<int64_t>(active->requestId)},
        {"kind", "dsd-takeover"},
        {"device_label", active->deviceLabel},
        {"issued_monotonic_ms", static_cast<int64_t>(active->issuedMonotonicMs)},
        {"deadline_monotonic_ms", static_cast<int64_t>(active->deadlineMonotonicMs)},
        {"default_action", active->defaultAction == muzaiten::RuntimePrompt::Action::Accept ? "accept" : "decline"},
        {"allowed_tiers", std::move(allowedTiers)},
    };
}

bool AppCore::isHeadlessRuntime() const
{
    return true;
}

void AppCore::completeShutdownReplies(bool clean)
{
    const auto replies = std::exchange(m_pendingShutdownReplies, {});
    if (replies.empty()) return;
    const Json payload{
        {"requested", true},
        {"drained", true},
        {"clean", clean},
        {"exit_code", clean ? 0 : 1},
        {"pid", static_cast<int64_t>(::getpid())},
    };
    for (const auto &reply : replies) {
        if (reply) reply(payload);
    }
}

Json AppCore::ipcRuntimeInfo() const
{
    bool startupComplete = m_startupComplete.load(std::memory_order_acquire);
    if (!startupComplete) {
        const Json rows = TimingHistory::instance().timeline();
        if (rows.is_array()) {
            for (auto it = rows.end(); it != rows.begin();) {
                const Json &row = *--it;
                if (nj::getString(row, "phase") == "runtime_ready") {
                    startupComplete = nj::getBool(row, "ok");
                    break;
                }
            }
        }
    }
    const std::string stateDir = !m_ipcStateDir.empty()
        ? m_ipcStateDir
        : AppPaths::stateDir(m_stores.profile(), false);
    Json info{
        {"protocol_version", RuntimeIpcV2::kProtocolVersion},
        {"multiplexed_requests", true},
        {"v2_capabilities", RuntimeIpcV2::v2Capabilities()},
        {"pid", static_cast<int64_t>(::getpid())},
        {"headless", isHeadlessRuntime()},
        {"version", std::string(muzaiten::buildVersion)},
        {"profile", IpcSocket::profileId(stateDir)},
        {"generation", ipcStoreGeneration()},
        {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
        {"startup_complete", startupComplete},
        {"runtime_socket", m_ipc ? m_ipc->serverPath() : std::string{}},
        {"connected_clients", m_ipc ? m_ipc->connectedClientCount() : 0},
        {"queue_total_count", m_player ? static_cast<int>(m_player->queue().size()) : 0},
    };
    if (!m_libraryNotice.empty()) info["upgrade"] = m_libraryNotice;
    return info;
}

std::unordered_map<std::string, std::string> AppCore::corePreferencesForTracks(const std::vector<Track> &tracks, int offset, int end) const
{
    if (!m_selectedHistory) return {};
    return corePreferencesFrom(m_selectedHistory->corePath(), tracks, offset, end);
}

std::unordered_map<std::string, std::string> AppCore::corePreferencesFrom(const muzaiten::domain::CorePath &corePath,
                                                                          const std::vector<Track> &tracks,
                                                                          int offset, int end)
{
    using namespace muzaiten::domain;
    std::unordered_map<std::string, std::string> out;
    if (tracks.empty()) return out;
    const int beginIdx = std::clamp(offset, 0, static_cast<int>(tracks.size()));
    const int endIdx = end < 0
        ? static_cast<int>(tracks.size())
        : std::clamp(end, beginIdx, static_cast<int>(tracks.size()));
    if (beginIdx >= endIdx) return out;

    std::vector<std::string> subjects;
    std::unordered_map<std::string, std::vector<std::string>> subjectPaths;
    for (int i = beginIdx; i < endIdx; ++i) {
        const Track &track = tracks[static_cast<std::size_t>(i)];
        if (track.hasCorePreference || track.path.empty() || !track.localCatalogue) continue;
        const std::string &subj = !track.localCatalogue->canonicalRecording.empty()
            ? track.localCatalogue->canonicalRecording
            : track.localCatalogue->recording;
        if (subj.empty()) continue;
        auto &paths = subjectPaths[subj];
        if (paths.empty()) subjects.push_back(subj);
        paths.push_back(track.path);
    }
    if (subjects.empty()) return out;

    const auto core = CoreStore::open(corePath);
    if (!core) return out;
    const auto install = core->installation();
    if (!install || install->listener.empty()) return out;
    const auto prefs = core->activePreferences(install->listener, subjects);
    if (!prefs || prefs->size() != subjects.size()) return out;

    for (std::size_t s = 0; s < subjects.size(); ++s) {
        const auto &pref = prefs->at(s);
        if (pref.state == PersonalState::Unobserved) continue;
        std::string value = "clear";
        if (pref.state == PersonalState::Set && pref.value) {
            value = *pref.value == Preference::Like
                ? "like"
                : "dislike";
        }
        for (const std::string &path : subjectPaths[subjects[s]]) {
            out.insert_or_assign(path, value);
        }
    }
    return out;
}

Json AppCore::ipcQueueArray() const
{
    Json tracks = Json::array();
    if (!m_player) return tracks;
    const auto &queue = m_player->queue();
    const std::unordered_map<std::string, std::string> prefs = corePreferencesForTracks(queue);
    RuntimeIpcV2::TrackJsonContext ctx;
    ctx.radioPickPaths = &m_radioPickPaths;
    ctx.preferences = prefs.empty() ? nullptr : &prefs;
    ctx.generatedOccurrenceIds = m_queueSession ? &m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = this;
    for (std::size_t i = 0; i < queue.size(); ++i) {
        const auto &track = queue[i];
        auto json = trackJson(track, static_cast<int>(i), &ctx);
        if (m_runtimeIpcV2) {
            m_runtimeIpcV2->addTrackNavigation(json, track);
            m_runtimeIpcV2->addQueueTrackIndicators(json, track, static_cast<int>(i), m_player->queueIndex(),
                                                     m_player->playNextInsertIndex());
        }
        tracks.push_back(std::move(json));
    }
    return tracks;
}

Json AppCore::ipcQueueSlice(const Json &args, bool defaultSliced, QueueSliceSpec &spec) const
{
    constexpr int kMaxSliceLimit = 1000;
    constexpr int kDefaultSliceLimit = 200;

    const int total = m_player ? static_cast<int>(m_player->queue().size()) : 0;
    const bool hasOffset = nj::hasField(args, "offset");
    const bool hasLimit = nj::hasField(args, "limit");
    const bool aroundCurrent = nj::getBool(args, "around_current", false);
    const bool sliced = defaultSliced || hasOffset || hasLimit || aroundCurrent;

    spec.totalCount = total;
    spec.sliced = sliced;

    if (!sliced) {
        spec.offset = 0;
        spec.limit = 0;
        spec.hasMore = false;
        return ipcQueueArray();
    }

    const std::int64_t rawLimit = hasLimit
        ? nj::getInt64(args, "limit", kDefaultSliceLimit)
        : kDefaultSliceLimit;
    const int limit = static_cast<int>(std::clamp<std::int64_t>(rawLimit, 0, kMaxSliceLimit));

    int offset = 0;
    if (aroundCurrent) {
        const int current = m_player ? m_player->queueIndex() : -1;
        const int anchor = (current >= 0 && current < total) ? current : 0;
        const int maxStart = std::max(0, total - limit);
        offset = std::clamp(anchor - (limit / 2), 0, maxStart);
    } else {
        const std::int64_t rawOffset = nj::getInt64(args, "offset", 0);
        offset = static_cast<int>(std::clamp<std::int64_t>(rawOffset, 0, total));
    }

    const int end = std::min(total, offset + limit);
    spec.offset = offset;
    spec.limit = limit;
    spec.hasMore = end < total;

    Json tracks = Json::array();
    if (!m_player || offset >= end) {
        return tracks;
    }
    const auto &queue = m_player->queue();
    const std::unordered_map<std::string, std::string> prefs = corePreferencesForTracks(queue, offset, end);
    RuntimeIpcV2::TrackJsonContext ctx;
    ctx.radioPickPaths = &m_radioPickPaths;
    ctx.preferences = prefs.empty() ? nullptr : &prefs;
    ctx.generatedOccurrenceIds = m_queueSession ? &m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = this;
    for (int i = offset; i < end; ++i) {
        const auto &track = queue.at(i);
        auto json = trackJson(track, i, &ctx);
        if (m_runtimeIpcV2) {
            m_runtimeIpcV2->addTrackNavigation(json, track);
            m_runtimeIpcV2->addQueueTrackIndicators(json, track, i, m_player->queueIndex(),
                                                     m_player->playNextInsertIndex());
        }
        tracks.push_back(std::move(json));
    }
    return tracks;
}

void AppCore::publishIpcCoveringDelta(const std::string &domain, const std::vector<std::string> &changedKeys,
                                      const std::string &actorId, std::uint64_t commandId)
{
    if (!m_ipc) return;
    if (m_ipcSkipRun && commandId == 0) {
        auto held = std::ranges::find(m_ipcHeldDeltas, domain, &decltype(m_ipcHeldDeltas)::value_type::first);
        if (held == m_ipcHeldDeltas.end()) held = m_ipcHeldDeltas.insert(held, {domain, {}});
        for (const std::string &key : changedKeys) {
            if (!std::ranges::contains(held->second, key)) held->second.push_back(key);
        }
        return;
    }
    Json delta{
        {"type", "delta"},
        {"domain", domain},
        {"revision", static_cast<int64_t>(m_ipcEffectWatermark)},
        {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
        {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
        {"queue_size", static_cast<int>(m_player ? m_player->queue().size() : 0)},
        {"queue_index", m_player ? m_player->queueIndex() : -1},
        {"current_occurrence_id", m_player ? m_player->currentOccurrenceId() : std::string{}},
        {"changed_keys", nj::toJsonStringArray(changedKeys)},
        {"status", ipcStatus()},
    };
    if (!actorId.empty()) delta["actor_id"] = actorId;
    if (commandId != 0) delta["command_id"] = static_cast<int64_t>(commandId);
    m_ipc->publishEvent(domain, m_ipcEffectWatermark, delta);
}

void AppCore::holdIpcDeltasForSkipRun()
{
    if (m_ipcSkipRun || m_inIpcCommand) return;
    m_ipcSkipRun = true;
    m_loop->post([this, alive = m_alive.token()] {
        if (!alive) return;
        m_ipcSkipRun = false;
        for (const auto &[domain, changedKeys] : std::exchange(m_ipcHeldDeltas, {})) {
            publishIpcCoveringDelta(domain, changedKeys);
        }
    });
}

void AppCore::publishIpcMilestone(const std::string &stage, std::uint64_t commandId, const std::string &actorId,
                                  std::uint64_t watermark, const std::string &playInstanceId,
                                  const std::string &supersededBy, std::uint64_t supersededByCommandId,
                                  const std::string &reportingSessionId,
                                  const std::string &errorCode, const std::string &errorMessage)
{
    if (!m_ipc) return;
    Json milestone{
        {"type", "milestone"},
        {"domain", "milestones"},
        {"stage", stage},
        {"effect_watermark", static_cast<int64_t>(watermark)},
        {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
        {"actor_id", actorId},
    };
    if (commandId != 0) milestone["command_id"] = static_cast<int64_t>(commandId);
    if (!playInstanceId.empty()) milestone["play_instance_id"] = playInstanceId;
    if (!supersededBy.empty()) milestone["superseded_by_play_instance_id"] = supersededBy;
    if (supersededByCommandId != 0) milestone["superseded_by_command_id"] = static_cast<int64_t>(supersededByCommandId);
    if (!reportingSessionId.empty()) milestone["reporting_session_id"] = reportingSessionId;
    if (!errorCode.empty()) milestone["error_code"] = errorCode;
    if (!errorMessage.empty()) milestone["error"] = errorMessage;
    m_ipc->publishEvent("milestones", watermark, milestone);
}

Json AppCore::ipcDiagnosticStatus() const
{
    Json ipcDiag = m_ipc ? m_ipc->diagnosticsJson(m_ipcEffectWatermark) : Json::object();
    Json pins = nj::getArrayOrEmpty(ipcDiag, "external_pins");
    if (const auto transfer = m_portableActive.lock()) {
        pins.push_back(Json{
            {"pin_id", "portable-transfer-staging"},
            {"owner", "portable-ipc"},
            {"reason", "Active portable bundle staging directory"},
            {"base_generation", ipcStoreGeneration()},
            {"bytes_held", 0},
            {"reclaimable", false},
        });
        ipcDiag["external_pins"] = pins;
    }

    Json out{
        {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
        {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
        {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
        {"status", ipcStatus()},
        {"ipc", ipcDiag},
        {"dedup_cache", Json{
            {"tracked_actors", static_cast<int>(m_ipcDedupWindows.size())},
            {"total_entries", static_cast<int>(m_ipcDedupGlobalEntries.size())},
            {"total_bytes", static_cast<int64_t>(m_ipcDedupTotalBytes)},
            {"max_actors", m_ipcDedupMaxActors},
            {"max_total_bytes", static_cast<int64_t>(m_ipcDedupMaxTotalBytes)},
        }},
        {"external_pins", std::move(pins)},
        {"timing", Json{
            {"startup", TimingHistory::instance().timeline()},
            {"playback", TimingHistory::instance().playback({}, false)},
        }},
    };
    const std::string gen = ipcStoreGeneration();
    if (!gen.empty()) {
        out["generation"] = gen;
    }
    if (m_extensions != nullptr) {
        out["extensions"] = m_extensions->handleIpc("extensions-status", Json::object());
    }
    return muzaiten::SecretRedactor::global().redactJson(out);
}

bool AppCore::setupIpcHandler()
{
    m_ipc->setHandler([this](const std::string &command, const Json &args) {
        return handleIpcCommand(command, args);
    });
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->wireSignals();
    }
    if (!m_ipcWired && m_player != nullptr) {
        m_ipcWired = true;
        const auto alive = m_alive.token();
        m_nativeConns.push_back(m_player->playInstanceChanged.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId, muzaiten::PlayInstanceState piState, const std::string &) {
                const std::string qId = playInstanceId;
                if (m_inIpcCommand && !qId.empty()
                    && (piState == muzaiten::PlayInstanceState::Pending
                        || piState == muzaiten::PlayInstanceState::Audible)
                    && m_ipcMintedPlayInstanceId.empty()) {
                    m_ipcMintedPlayInstanceId = qId;
                    m_ipcTrackedPlayInstances.insert_or_assign(qId, IpcTrackedPlayInstance{
                        m_ipcActiveCommandId,
                        m_ipcActiveActorId,
                        qId,
                        false,
                        false,
                    });
                    return;
                }
                if (!m_inIpcCommand) {
                    ++m_ipcEffectWatermark;
                    publishIpcCoveringDelta("playback", {"play_instance"});
                }
            }));
        m_nativeConns.push_back(m_player->playInstanceDurable.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId, const std::string &sessionIdStd) {
                const std::string qId = playInstanceId;
                const std::string sessionId = sessionIdStd;
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->second.terminalEmitted || it->second.durableEmitted) return;
                it->second.durableEmitted = true;
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({"durable", it->second.commandId, it->second.actorId,
                                                       qId, {}, 0, sessionId, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta("playback", {"play_instance", "durable"},
                                        it->second.actorId, it->second.commandId);
                publishIpcMilestone("durable", it->second.commandId, it->second.actorId, m_ipcEffectWatermark,
                                    qId, {}, 0, sessionId);
            }));
        m_nativeConns.push_back(m_player->playInstanceFirstAudible.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId) {
                const std::string qId = playInstanceId;
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->second.terminalEmitted) return;
                it->second.terminalEmitted = true;
                const std::uint64_t cmdId = it->second.commandId;
                const std::string actor = it->second.actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({"first-audible", cmdId, actor,
                                                       qId, {}, 0, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta("playback", {"play_instance", "first_audible"},
                                        actor, cmdId);
                publishIpcMilestone("first-audible", cmdId, actor, m_ipcEffectWatermark, qId);
            }));
        m_nativeConns.push_back(m_player->playInstanceSuperseded.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const muzaiten::PlayInstanceId &supersededByPlayInstanceId) {
                const std::string qId = playInstanceId;
                const std::string qBy = supersededByPlayInstanceId;
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->second.terminalEmitted) return;
                it->second.terminalEmitted = true;
                const std::uint64_t cmdId = it->second.commandId;
                const std::string actor = it->second.actorId;
                const std::uint64_t byCmd = m_inIpcCommand ? m_ipcActiveCommandId : 0;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({"superseded", cmdId, actor,
                                                       qId, qBy, byCmd, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta("playback", {"play_instance", "superseded"},
                                        actor, cmdId);
                publishIpcMilestone("superseded", cmdId, actor, m_ipcEffectWatermark,
                                    qId, qBy, byCmd);
            }));
        m_nativeConns.push_back(m_player->playInstanceFailed.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const std::string &errorCodeStd, const std::string &errorMessageStd) {
                const std::string qId = playInstanceId;
                const std::string errorCode = errorCodeStd;
                const std::string errorMessage = errorMessageStd;
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->second.terminalEmitted) return;
                it->second.terminalEmitted = true;
                const std::uint64_t cmdId = it->second.commandId;
                const std::string actor = it->second.actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({"failed", cmdId, actor,
                                                       qId, {}, 0, {}, errorCode, errorMessage});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta("playback", {"play_instance", "failed"},
                                        actor, cmdId);
                publishIpcMilestone("failed", cmdId, actor, m_ipcEffectWatermark,
                                    qId, {}, 0, {}, errorCode, errorMessage);
            }));
        m_nativeConns.push_back(m_player->trackUnresolvable.connectScoped(
            alive, [this](const Track &) { holdIpcDeltasForSkipRun(); }));
        m_nativeConns.push_back(m_player->trackStartSkipped.connectScoped(
            alive, [this](const Track &, const std::string &, const std::string &) { holdIpcDeltasForSkipRun(); }));
        const auto notifyQueueDelta = [this](const std::string &key) {
            if (m_inIpcCommand) return;
            ++m_ipcEffectWatermark;
            publishIpcCoveringDelta("queue", {key});
        };
        m_nativeConns.push_back(m_player->queueChanged.connectScoped(
            alive, [notifyQueueDelta] { notifyQueueDelta("queue"); }));
        m_nativeConns.push_back(m_player->queueReset.connectScoped(
            alive, [notifyQueueDelta] { notifyQueueDelta("queue_reset"); }));
        m_nativeConns.push_back(m_player->volumeChanged.connectScoped(
            alive, [notifyQueueDelta](double) { notifyQueueDelta("volume"); }));
        if (m_output != nullptr) {
            m_nativeConns.push_back(m_output->runtimePromptOpened.connectScoped(alive, [this](const muzaiten::RuntimePrompt &) {
                ++m_ipcEffectWatermark;
                if (m_ipc) {
                    m_ipc->publishEvent("prompts", m_ipcEffectWatermark, Json{
                        {"type", "prompt-opened"},
                        {"prompt", ipcPromptJson()},
                    });
                }
            }));
            m_nativeConns.push_back(m_output->takeoverPromptClosed.connectScoped(alive, [this](std::uint64_t requestId) {
                ++m_ipcEffectWatermark;
                if (m_ipc) {
                    m_ipc->publishEvent("prompts", m_ipcEffectWatermark, Json{
                        {"type", "prompt-closed"},
                        {"request_id", static_cast<int64_t>(requestId)},
                    });
                }
            }));
        }
    }
    const std::string stateDirStd = AppPaths::stateDir(m_stores.profile(), true);
    m_ipcStateDir = stateDirStd;
    if (!m_ipc->listenForRuntime(stateDirStd)) {
        muzaiten::native::logWarnf("muzaiten: IPC socket unavailable: %s", m_ipc->lastError().c_str());
        return false;
    }
    return true;
}


Json AppCore::ipcStatus() const
{
    Json status = nj::parseJsonObject(m_mpris->currentTrackJson(m_playback->state())).value_or(Json::object());
    status["portable_annotations"] = m_selectedHistory != nullptr;

    bool mprisTrackStale = false;
    std::int64_t authoritativeDurationMs = 0;
    if (m_player != nullptr) {
        const Track cur = m_player->currentTrack();
        const std::string curPath = TrackJson::publicPath(cur.path);
        const bool isService = cur.hasServiceSource() || isExtensionMedia(cur.path);
        std::string curTitle = muzaiten::native::trimUnicode(cur.title);
        if (curTitle.empty() && !curPath.empty() && !isService) {
            const std::string fname = muzaiten::native::trimUnicode(cur.filename);
            curTitle = fname.empty() ? fileNameOf(curPath) : fname;
        }
        const std::string curArtistRaw = muzaiten::native::trimUnicode(cur.artistName);
        const std::string curArtist = curArtistRaw.empty()
            ? muzaiten::native::trimUnicode(cur.albumArtistName)
            : curArtistRaw;
        const std::string curOcc = cur.queueOccurrenceId;
        const std::string curAlbum = muzaiten::native::trimUnicode(cur.albumTitle);
        const bool hasCurrentTrack = !curPath.empty() || !curTitle.empty() || !curOcc.empty();

        if (hasCurrentTrack) {
            const Json mprisTrack = nj::getObjectOrEmpty(status, "track");
            const std::string mprisPath = nj::getString(nj::getObjectOrEmpty(status, "file"), "path");
            const std::string mprisTitle = nj::getString(mprisTrack, "title");
            const std::string mprisOcc = nj::getString(nj::getObjectOrEmpty(status, "portable"), "occurrence_id");
            mprisTrackStale = (!curPath.empty() && curPath != mprisPath)
                || (!curTitle.empty() && curTitle != mprisTitle)
                || (!curOcc.empty() && curOcc != mprisOcc)
                || (!curArtist.empty() && curArtist != nj::getString(mprisTrack, "artist"))
                || (!curAlbum.empty() && curAlbum != nj::getString(mprisTrack, "album"));

            // During mid-transition signals and currentTrackChanged (before the
            // backend opens the new URI), m_playback->duration() can still belong
            // to the outgoing track; prefer the new track's known duration.
            if ((mprisTrackStale || m_inCurrentTrackChanged) && cur.durationMs > 0) {
                authoritativeDurationMs = cur.durationMs;
            } else {
                authoritativeDurationMs = (m_playback != nullptr && m_playback->duration() > 0)
                    ? m_playback->duration()
                    : cur.durationMs;
            }
            const double curDurationSec =
                std::round(static_cast<double>(std::max<std::int64_t>(0, authoritativeDurationMs)) / 10.0) / 100.0;
            Track effectiveCur = cur;
            if (isService && effectiveCur.extensionArtworkRef.empty()) {
                const auto hint = lookupCachedExtensionArtwork(
                    cur.path,
                    cur.isPublicExtensionListing() ? std::string{} : cur.extensionConnectionId);
                if (hint && (cur.extensionAlbumKey.empty() || hint->albumKey.empty()
                             || cur.extensionAlbumKey == hint->albumKey)) {
                    mergeExtensionArtwork(effectiveCur, hint->artworkRef, hint->artworkSha256,
                        hint->width, hint->height, hint->provisional, false,
                        hint->isPublic && !cur.isPublicExtensionListing(), false);
                    if (effectiveCur.extensionListingId.empty() && !hint->listingId.empty()) {
                        effectiveCur.extensionListingId = hint->listingId;
                    }
                }
            }
            const std::string curArtworkKey = RuntimeIpcV2::artworkKeyForTrack(effectiveCur);
            const std::string curDateTrim = muzaiten::native::trimUnicode(cur.date);
            const std::string dateSource = !curDateTrim.empty() ? curDateTrim : muzaiten::native::trimUnicode(cur.originalDate);
            const std::string curYear = dateSource.size() >= 4 ? dateSource.substr(0, 4) : std::string{};

            Json trackObj = mprisTrackStale ? Json::object() : mprisTrack;
            const auto setNonEmpty = [](Json &obj, const char *k, const std::string &v) {
                const std::string trimmed = muzaiten::native::trimUnicode(v);
                if (!trimmed.empty()) obj[k] = trimmed;
            };
            const auto setNonEmptyStd = [&setNonEmpty](Json &obj, const char *k, const std::string &v) {
                setNonEmpty(obj, k, v);
            };
            if (mprisTrackStale) {
                setNonEmpty(trackObj, "title", curTitle);
                setNonEmpty(trackObj, "artist", curArtist);
                setNonEmptyStd(trackObj, "album_artist", cur.albumArtistName);
                setNonEmptyStd(trackObj, "album", cur.albumTitle);
                setNonEmptyStd(trackObj, "date", cur.date);
                setNonEmptyStd(trackObj, "original_date", cur.originalDate);
                if (cur.trackNumber > 0) trackObj["track_number"] = cur.trackNumber;
                if (cur.trackTotal > 0) trackObj["track_total"] = cur.trackTotal;
                if (cur.discNumber > 0) trackObj["disc_number"] = cur.discNumber;
                if (cur.discTotal > 0) trackObj["disc_total"] = cur.discTotal;
            }
            setNonEmpty(trackObj, "year", curYear);
            setNonEmpty(trackObj, "path", curPath);
            if (authoritativeDurationMs > 0) {
                trackObj["duration_ms"] = authoritativeDurationMs;
                trackObj["duration_sec"] = curDurationSec;
            }
            setNonEmptyStd(trackObj, "occurrence_id", cur.queueOccurrenceId);
            setNonEmpty(trackObj, "artwork_key", curArtworkKey);
            trackObj["effective_rating"] = cur.effectiveRating0To100 >= 0
                ? Json(cur.effectiveRating0To100)
                : Json(nullptr);
            std::string extId;
            if (const auto media = MediaRef::fromUri(cur.path)) {
                extId = media->extensionId;
            } else if (cur.extensionListing && !cur.extensionListing->ownerExtension.empty()) {
                extId = cur.extensionListing->ownerExtension;
            }
            setNonEmpty(trackObj, "extension_id", extId);
            setNonEmptyStd(trackObj, "extension_connection_id", effectiveCur.extensionConnectionId);
            setNonEmptyStd(trackObj, "extension_artwork_ref", effectiveCur.extensionArtworkRef);
            setNonEmptyStd(trackObj, "extension_artwork_sha256", effectiveCur.extensionArtworkSha256);
            setNonEmptyStd(trackObj, "extension_album_key", effectiveCur.extensionAlbumKey);
            setNonEmptyStd(trackObj, "listing_id", effectiveCur.extensionListingId);
            if (cur.localCatalogue) {
                const std::string &recId = !cur.localCatalogue->canonicalRecording.empty()
                    ? cur.localCatalogue->canonicalRecording
                    : cur.localCatalogue->recording;
                setNonEmptyStd(trackObj, "recording_id", recId);
                setNonEmptyStd(trackObj, "release_id", cur.localCatalogue->release);
            }
            std::string curPreference;
            if (cur.hasCorePreference) {
                if (cur.corePreference == "like" || cur.corePreference == "dislike") {
                    curPreference = cur.corePreference;
                }
            } else {
                bool coreResolved = false;
                if (m_selectedHistory && cur.localCatalogue) {
                    const std::string &subj = !cur.localCatalogue->canonicalRecording.empty()
                        ? cur.localCatalogue->canonicalRecording
                        : cur.localCatalogue->recording;
                    if (!subj.empty()) {
                        if (const auto core = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath())) {
                            if (const auto install = core->installation(); install && !install->listener.empty()) {
                                if (const auto pref = core->preferenceView(install->listener, subj)) {
                                    if (pref->state != muzaiten::domain::PersonalState::Unobserved) {
                                        coreResolved = true;
                                        if (pref->state == muzaiten::domain::PersonalState::Set && pref->value) {
                                            curPreference = *pref->value == muzaiten::domain::Preference::Like
                                                ? "like"
                                                : "dislike";
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!coreResolved && (cur.extensionLikeStatus == "like" || cur.extensionLikeStatus == "dislike")) {
                    curPreference = cur.extensionLikeStatus;
                }
            }
            if (!curPreference.empty()) {
                trackObj["preference"] = curPreference;
            } else {
                trackObj.erase("preference");
            }
            if (m_runtimeIpcV2) m_runtimeIpcV2->addTrackNavigation(trackObj, cur);
            status["track"] = std::move(trackObj);

            if (mprisTrackStale) {
                Json fileObj = Json::object();
                if (!curPath.empty()) {
                    fileObj["path"] = curPath;
                    fileObj["url"] = isService ? curPath
                        : muzaiten::native::fileUrlFromLocalPath(curPath);
                    if (!isService) {
                        const std::string parentDir = !cur.parentDir.empty()
                            ? cur.parentDir
                            : parentDirPath(curPath);
                        setNonEmpty(fileObj, "parent_dir", parentDir);
                        setNonEmpty(fileObj, "name",
                                    cur.filename.empty() ? fileNameOf(curPath) : cur.filename);
                    }
                }
                if (cur.fileSize > 0) fileObj["size"] = cur.fileSize;
                if (cur.fileMtime > 0) fileObj["mtime"] = cur.fileMtime;
                status["file"] = std::move(fileObj);

                Json audioObj = Json::object();
                setNonEmptyStd(audioObj, "codec", cur.codec);
                if (cur.sampleRateHz > 0) audioObj["sample_rate_hz"] = cur.sampleRateHz;
                if (cur.bitrateKbps > 0) audioObj["bitrate_kbps"] = cur.bitrateKbps;
                if (cur.channels > 0) audioObj["channels"] = cur.channels;
                if (cur.bitDepth > 0) audioObj["bit_depth"] = cur.bitDepth;
                status["audio"] = std::move(audioObj);

                Json libObj = nj::getObjectOrEmpty(status, "library");
                libObj.erase("rating");
                libObj.erase("rating_stars");
                libObj.erase("effective_rating");
                libObj.erase("effective_rating_stars");
                libObj.erase("play_count");
                if (cur.rating0To100 >= 0) {
                    libObj["rating"] = cur.rating0To100;
                    libObj["rating_stars"] = std::round((cur.rating0To100 / 20.0) * 100.0) / 100.0;
                }
                if (cur.effectiveRating0To100 >= 0) {
                    libObj["effective_rating"] = cur.effectiveRating0To100;
                    libObj["effective_rating_stars"] = std::round((cur.effectiveRating0To100 / 20.0) * 100.0) / 100.0;
                }
                libObj["has_user_rating"] = cur.hasUserRating;
                if (cur.playCount > 0) libObj["play_count"] = cur.playCount;
                status["library"] = std::move(libObj);

                const Json portable = TrackJson::portable(cur);
                if (!portable.empty()) {
                    status["portable"] = portable;
                } else {
                    status.erase("portable");
                }

                Json playbackObj = nj::getObjectOrEmpty(status, "playback");
                playbackObj["duration"] = curDurationSec;
                playbackObj["can_seek"] = authoritativeDurationMs > 0;
                const std::int64_t elapsedMs = std::clamp<std::int64_t>(
                    m_playback != nullptr ? m_playback->position() : 0, 0, std::max<std::int64_t>(0, authoritativeDurationMs));
                const double elapsedSec = std::round(static_cast<double>(elapsedMs) / 10.0) / 100.0;
                const double elapsedPct = curDurationSec > 0.0
                    ? std::round((elapsedSec / curDurationSec) * 10000.0) / 100.0
                    : 0.0;
                playbackObj["elapsed"] = elapsedSec;
                playbackObj["elapsed_percent"] = elapsedPct;
                status["playback"] = std::move(playbackObj);
            } else if (authoritativeDurationMs > 0) {
                Json playbackObj = nj::getObjectOrEmpty(status, "playback");
                playbackObj["duration"] = curDurationSec;
                playbackObj["can_seek"] = true;
                status["playback"] = std::move(playbackObj);
            } else if (m_playback != nullptr && !m_inCurrentTrackChanged) {
                // MprisService bounds elapsed time by the length, which nobody
                // knows here. During a song change the position may still be
                // the outgoing song's.
                Json playbackObj = nj::getObjectOrEmpty(status, "playback");
                const std::int64_t elapsedMs = std::max<std::int64_t>(0, m_playback->position());
                playbackObj["elapsed"] = std::round(static_cast<double>(elapsedMs) / 10.0) / 100.0;
                status["playback"] = std::move(playbackObj);
            }
        }

        const std::string errorCode = m_player->playbackErrorCode();
        const std::string errorMessage = m_player->playbackErrorMessage();
        if (!errorCode.empty() || !errorMessage.empty()) {
            Json playback = nj::getObjectOrEmpty(status, "playback");
            if (!errorCode.empty()) playback["error_code"] = errorCode;
            if (!errorMessage.empty()) playback["error"] = errorMessage;
            status["playback"] = std::move(playback);
        }
    }
    if (const std::string generation = ipcStoreGeneration(); !generation.empty()) {
        status["generation"] = generation;
    }
    status["queue_revision"] = static_cast<int64_t>(m_player->queueRevision());
    status["effect_watermark"] = static_cast<int64_t>(m_ipcEffectWatermark);
    status["incarnation"] = static_cast<int64_t>(m_ipcIncarnation);
    if (m_player != nullptr) {
        const auto piId = m_player->playInstanceId();
        if (!piId.empty()) {
            status["play_instance_id"] = piId;
        }
        const char *piStateName = "none";
        switch (m_player->playInstanceState()) {
        case muzaiten::PlayInstanceState::None: piStateName = "none"; break;
        case muzaiten::PlayInstanceState::Pending: piStateName = "pending"; break;
        case muzaiten::PlayInstanceState::Audible: piStateName = "audible"; break;
        case muzaiten::PlayInstanceState::Paused: piStateName = "paused"; break;
        case muzaiten::PlayInstanceState::Ended: piStateName = "ended"; break;
        case muzaiten::PlayInstanceState::Refused: piStateName = "refused"; break;
        }
        status["play_instance_state"] = piStateName;
    }
    status["radio"] = (m_player != nullptr && m_player->radioActive()) ? "active" : "inactive";
    {
        const PlaybackProfile audioProf = m_output != nullptr ? m_output->profile() : activePlaybackProfile();
        const bool exclusiveMode = audioProf.mode == "bit-perfect";
        Json audioObj = nj::getObjectOrEmpty(status, "audio");
        audioObj["shared_software_volume"] = audioProf.sharedSoftwareVolume;
        audioObj["exclusive_mode"] = exclusiveMode;
        status["audio"] = std::move(audioObj);
    }
    if (m_playback != nullptr) {
        status["opening_cache"] = Json{
            {"used_bytes", m_playback->serviceOpeningCacheBytes()},
            {"budget_bytes", m_playback->serviceOpeningCacheBudgetBytes()},
        };
        const OutputStatus output = m_playback->outputStatus();
        static const std::unordered_map<OutputStatus::Route, std::string> routeNames{
            {OutputStatus::Route::System, "system"},
            {OutputStatus::Route::Preferred, "preferred"},
            {OutputStatus::Route::Waiting, "waiting"},
            {OutputStatus::Route::Fallback, "fallback"},
            {OutputStatus::Route::Direct, "direct"},
            {OutputStatus::Route::Unsupported, "unsupported"},
        };
        Json object{
            {"route", mapValue(routeNames, output.route)},
            {"transport", output.transport},
        };
        if (!output.transportNote.empty()) {
            object["transport_note"] = output.transportNote;
        }
        if (!output.preferredEndpoint.empty()) {
            object["preferred"] = output.preferredEndpoint;
            object["preferred_label"] = output.preferredLabel;
            object["preferred_available"] = output.preferredAvailable;
        }
        if (!output.currentEndpoint.empty()) {
            object["current"] = output.currentEndpoint;
        }
        if (const SignalPath signal = m_playback->signalPath(); signal.known()) {
            const auto describe = [](const SampleFormat &format) {
                return Json{{"rate", format.rate}, {"bits", format.bits},
                            {"channels", format.channels}, {"float", format.floating}};
            };
            object["signal"] = Json{
                {"decoded", describe(signal.decoded)},
                {"output", describe(signal.output)},
                {"intact", signal.intact()},
            };
        }
        status["output"] = std::move(object);
    }
    if (m_player != nullptr) {
        const auto tb = m_player->timebaseSnapshot();
        const std::int64_t durationMs = ((mprisTrackStale || m_inCurrentTrackChanged) && authoritativeDurationMs > 0)
            ? authoritativeDurationMs
            : ((m_playback != nullptr && m_playback->duration() > 0)
                   ? m_playback->duration()
                   : m_player->currentTrack().durationMs);
        const std::int64_t positionMs = tb.monotonicAtMs > 0
            ? tb.positionMs
            : (m_playback != nullptr ? m_playback->position() : 0);
        const std::int64_t monotonicMs = tb.monotonicAtMs > 0
            ? tb.monotonicAtMs
            : std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now().time_since_epoch()).count();
        const char *tbState = "stopped";
        if (m_playback != nullptr) {
            switch (m_playback->state()) {
            case PlaybackBackend::State::Playing:
            case PlaybackBackend::State::Buffering:
                tbState = "playing";
                break;
            case PlaybackBackend::State::Paused:
                tbState = "paused";
                break;
            case PlaybackBackend::State::Stopped:
            case PlaybackBackend::State::Error:
                tbState = "stopped";
                break;
            }
        } else if (tb.state == muzaiten::PlayInstanceState::Audible) {
            tbState = "playing";
        } else if (tb.state == muzaiten::PlayInstanceState::Paused) {
            tbState = "paused";
        }
        status["timebase"] = Json{
            {"position_ms", positionMs},
            {"duration_ms", durationMs},
            {"rate", tb.rate},
            {"monotonic_at_ms", monotonicMs},
            {"state", tbState},
        };
        status["play_next_insert_index"] = m_player->playNextInsertIndex();
        const std::string stall = muzaiten::native::trimUnicode(m_player->playbackStallReason());
        status["stalled_occurrence_id"] = stall.empty() ? std::string{} : m_player->currentOccurrenceId();
        status["stall_message"] = stall;

        const auto sa = m_player->stopAfterStatus();
        const char *saKind = "none";
        if (sa.mode == PlayerCore::StopAfterMode::Deadline) saKind = "minutes";
        else if (sa.mode == PlayerCore::StopAfterMode::NaturalCompletions) saKind = "completions";
        status["stop_after"] = Json{
            {"active", sa.mode != PlayerCore::StopAfterMode::None},
            {"kind", saKind},
            {"remaining_ms", sa.remainingMs},
            {"remaining_tracks", sa.remainingCompletions},
        };
        status["library_shuffle_percent"] = m_player->libraryShufflePercent();
        status["radio_shuffle_percent"] = m_player->radioShufflePercent();
        status["can_undo"] = m_player->canUndoQueueEdit();
        status["can_redo"] = m_player->canRedoQueueEdit();
    }
    const bool dynHasMore = dynamicQueueHasMore();
    const bool dynLoading = dynamicQueueLoading();
    const bool dynGenerated = dynamicQueueIsGenerated();
    const bool canGenerate = queueCanGenerate();
    const std::string continuationKind = queueContinuationKind();
    const std::string autoplaySource = queueAutoplaySource();
    const std::string autoplaySourceId = queueAutoplaySourceId();
    const std::string autoplayPref = queueAutoplayPreference();
    const std::string autoplayLabel = queueAutoplayLabel();
    const std::string autoplayReason = queueAutoplayReason();
    const Json autoplaySources = queueAutoplaySourcesJson();
    const std::string autoplayRun = queueAutoplayRun();
    const std::string observedId = m_queueSession ? m_queueSession->observedId() : std::string{};
    Json queueObj{
        {"revision", static_cast<int64_t>(m_player != nullptr ? m_player->queueRevision() : 0)},
        {"count", m_player != nullptr ? static_cast<int>(m_player->queue().size()) : 0},
        {"current_index", m_player != nullptr ? m_player->queueIndex() : -1},
        {"play_next_insert_index", m_player != nullptr ? m_player->playNextInsertIndex() : -1},
        {"can_undo", m_player != nullptr && m_player->canUndoQueueEdit()},
        {"can_redo", m_player != nullptr && m_player->canRedoQueueEdit()},
        {"autoplay", queueAutoplay()},
        {"queue_observed_id", observedId},
        {"queue_can_generate", canGenerate},
        {"queue_continuation_kind", continuationKind},
        {"queue_autoplay_source", autoplaySource},
        {"queue_autoplay_source_id", autoplaySourceId},
        {"queue_autoplay_preference", autoplayPref},
        {"queue_autoplay_label", autoplayLabel},
        {"queue_autoplay_reason", autoplayReason},
        {"queue_autoplay_sources", autoplaySources},
        {"queue_autoplay_run", autoplayRun},
        {"queue_generated_start_index", queueGeneratedStartIndex()},
        {"dynamic_queue_has_more", dynHasMore},
        {"dynamic_queue_loading", dynLoading},
        {"dynamic_queue_generated", dynGenerated},
        {"queue_radio_start", queueRadioStartJson()},
    };
    const bool playlistSourced = queueIsPlaylistSourced();
    if (m_queueSession != nullptr) {
        const bool liveMirror = m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror;
        const std::string sourceKind = m_queueSession->sourceKind();
        const std::string sourceName = m_queueSession->sourceName();
        const std::string sourceCoreId = m_queueSession->sourcePlaylistCoreId();
        status["queue_source"] = Json{
            {"id", m_queueSession->queueId()},
            {"kind", sourceKind},
            {"name", sourceName},
            {"playlist_id", m_queueSession->sourcePlaylistId()},
            {"core_id", sourceCoreId},
            {"live_mirror", liveMirror},
            {"queue_is_playlist_sourced", playlistSourced},
        };
        queueObj["live_mirror"] = liveMirror;
        queueObj["source_kind"] = sourceKind;
        queueObj["source_name"] = sourceName;
        queueObj["source_playlist_id"] = m_queueSession->sourcePlaylistId();
        queueObj["source_playlist_core_id"] = sourceCoreId;
    }
    queueObj["queue_is_playlist_sourced"] = playlistSourced;
    status["queue_is_playlist_sourced"] = playlistSourced;
    status["queue"] = std::move(queueObj);
    status["autoplay"] = queueAutoplay();
    status["queue_observed_id"] = observedId;
    status["queue_can_generate"] = canGenerate;
    status["queue_continuation_kind"] = continuationKind;
    status["queue_autoplay_source"] = autoplaySource;
    status["queue_autoplay_source_id"] = autoplaySourceId;
    status["queue_autoplay_preference"] = autoplayPref;
    status["queue_autoplay_label"] = autoplayLabel;
    status["queue_autoplay_reason"] = autoplayReason;
    status["queue_autoplay_sources"] = autoplaySources;
    status["queue_autoplay_run"] = autoplayRun;
    status["dynamic_queue_has_more"] = dynHasMore;
    status["dynamic_queue_loading"] = dynLoading;
    status["dynamic_queue_generated"] = dynGenerated;
    status["queue_radio_start"] = queueRadioStartJson();
    status["active_jobs"] = ipcActiveJobsJson();
    status["active_prompt"] = ipcPromptJson();
    const std::string artKey = m_runtimeIpcV2 != nullptr
        ? m_runtimeIpcV2->currentArtworkKey()
        : (m_player != nullptr ? RuntimeIpcV2::artworkKeyForTrack(m_player->currentTrack()) : std::string{});
    const std::string artPath = m_runtimeIpcV2 != nullptr ? m_runtimeIpcV2->currentArtworkPath() : std::string{};
    status["artwork_key"] = artKey;
    status["artwork_path"] = artPath;
    return muzaiten::SecretRedactor::global().redactJson(status);
}

bool AppCore::queueIsPlaylistSourced() const
{
    if (m_queueSession == nullptr) {
        return false;
    }
    return m_queueSession->sourceKind() == "playlist"
        && (m_selectedHistory ? !m_queueSession->sourcePlaylistCoreId().empty()
                              : m_queueSession->sourcePlaylistId() > 0);
}

Json AppCore::ipcActiveJobsJson() const
{
    // 1. Library scan / background metadata fill
    const bool scanRunning = m_scanService != nullptr && m_scanService->running();
    const int scanPendingFillCount = m_scanService != nullptr ? std::max(0, m_scanService->pendingFillCount()) : 0;
    const bool scanFillPaused = m_scanService != nullptr && m_scanService->fillPaused() && scanPendingFillCount > 0;
    const bool scanSettling = m_scanService != nullptr && m_scanService->settling();
    std::string scanText;
    double scanProgress = -1.0;
    if (scanRunning) {
        if (scanSettling) {
            scanText = "Finishing scan...";
            scanProgress = -1.0;
        } else if (m_activeScanState.hasProgress) {
            if (m_activeScanState.background) {
                const std::int64_t liveRemaining = scanPendingFillCount > 0
                    ? static_cast<std::int64_t>(scanPendingFillCount)
                    : m_activeScanState.remaining;
                if (m_activeScanState.phase == "filling"
                    && (m_activeScanState.total > 0 || liveRemaining > 0)) {
                    scanText = std::format("Filling metadata: {} tracks remaining", liveRemaining);
                    if (liveRemaining <= 0) {
                        scanProgress = 1.0;
                    } else {
                        const std::int64_t initial = std::max<std::int64_t>(
                            m_fillSessionInitialPending, liveRemaining + m_activeScanState.processed);
                        if (initial > 0) {
                            const std::int64_t done = std::max<std::int64_t>(0, initial - liveRemaining);
                            scanProgress = std::clamp(
                                static_cast<double>(done) / static_cast<double>(initial), 0.0, 0.99);
                        }
                    }
                } else {
                    scanText = "Filling metadata...";
                }
            } else if (m_activeScanState.phase == "enumerating") {
                scanText = "Scanning: enumerating files...";
            } else if (m_activeScanState.total > 0) {
                scanText = std::format("Scanning: {} of {} ({} found)", m_activeScanState.processed, m_activeScanState.total, m_activeScanState.enumerated);
                scanProgress = std::clamp(
                    static_cast<double>(m_activeScanState.processed) / static_cast<double>(m_activeScanState.total),
                    0.0, 1.0);
            } else {
                scanText = std::format("Scanning: {} files found", m_activeScanState.enumerated);
            }
        } else {
            scanText = "Scanning library...";
        }
    }

    // 2. Scrobble backfill
    const bool backfillRunning = m_backfillStatus.running || m_backfillCredentialPending;
    std::string backfillText;
    double backfillProgress = -1.0;
    if (m_backfillStatus.running) {
        const bool isListenBrainz = m_backfillStatus.service == ListenHistoryStore::ListenBrainz;
        const std::string label = isListenBrainz ? "ListenBrainz import" : "Last.fm sync";
        const int storedCount = m_backfillStatus.storedTotal > 0 ? m_backfillStatus.storedTotal : m_backfillStatus.inserted;
        std::string storedStr = std::to_string(storedCount);
        if (m_backfillStatus.totalListens > 0) {
            storedStr += std::format(" of ~{}", m_backfillStatus.totalListens);
            const double numerator = static_cast<double>(storedCount > 0 ? storedCount : m_backfillStatus.processed);
            backfillProgress = std::clamp(numerator / static_cast<double>(m_backfillStatus.totalListens), 0.0, 1.0);
        }
        backfillText = std::format("{}: {} processed, {} stored", label, m_backfillStatus.processed, storedStr);
    } else if (m_backfillCredentialPending) {
        backfillText = "Loading scrobble credentials...";
    }

    // 3. Audio / feature analysis and feature index maintenance
    const bool serviceRunning = m_analysisService != nullptr && m_analysisService->running();
    const bool indexMaint = featureIndexMaintenanceRunning();
    const bool analysisRunning = m_analysisRunning || serviceRunning || indexMaint;
    std::string analysisText;
    double analysisProgress = -1.0;
    if (analysisRunning) {
        if (serviceRunning) {
            const AnalysisStatus st = m_analysisService->status();
            if (st.cancelRequested) {
                analysisText = "Canceling analysis...";
            } else {
                const double completed = nj::getDouble(st.progress, "completed", -1.0);
                const double total = nj::getDouble(st.progress, "total", -1.0);
                if (total > 0.0 && completed >= 0.0) {
                    analysisProgress = std::clamp(completed / total, 0.0, 1.0);
                }
                const std::string phase = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(st.phase));
                std::string phaseText = "Analyzing audio";
                if (phase == "grouping") {
                    phaseText = "Grouping tracks";
                } else if (phase == "scalar-features" || phase == "features") {
                    phaseText = "Writing audio features";
                } else if (phase == "semantic-embeddings") {
                    phaseText = "Generating semantic embeddings";
                } else if (phase == "semantic-neighbors") {
                    phaseText = "Building similarity neighbors";
                } else if (phase == "model-download") {
                    phaseText = "Downloading semantic model";
                } else if (phase == "model-convert") {
                    phaseText = "Preparing semantic model";
                }
                if (total > 0.0 && completed >= 0.0) {
                    if (phase == "model-download") {
                        analysisText = std::format("{}: {:.1f}%", phaseText, analysisProgress * 100.0);
                    } else {
                        analysisText = std::format("{}: {}/{}", phaseText, static_cast<std::int64_t>(std::llround(completed)), static_cast<std::int64_t>(std::llround(total)));
                    }
                } else {
                    analysisText = phaseText + "...";
                }
            }
        } else if (indexMaint) {
            analysisText = "Updating feature store indexes...";
        } else {
            analysisText = "Analyzing audio features...";
        }
    }

    return Json{
        {"scan_running", scanRunning},
        {"scan_text", scanText},
        {"scan_progress", scanProgress},
        {"scan_pending_fill_count", scanPendingFillCount},
        {"scan_fill_paused", scanFillPaused},
        {"scan_settling", scanSettling},
        {"backfill_running", backfillRunning},
        {"backfill_text", backfillText},
        {"backfill_progress", backfillProgress},
        {"analysis_running", analysisRunning},
        {"analysis_text", analysisText},
        {"analysis_progress", analysisProgress},
    };
}


Json AppCore::handleIpcCommand(const std::string &command, const Json &args)
{
    const auto codedError = [](const std::string &code, const std::string &message) {
        Json out{{"error", message}};
        if (!code.empty()) out["code"] = code;
        return out;
    };

    const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
    const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
    const std::string argsActor = muzaiten::native::trimUnicode(nj::getString(args, "actor_id"));
    const std::string effectiveActor = (req && !req->actorId.empty())
        ? req->actorId
        : (!argsActor.empty() ? argsActor : PlayerCore::defaultActorId());
    const std::uint64_t effectiveCommandId = req ? req->commandId : 0;

    // Session negotiation (`hello`) enforces non-escalation via IpcServer::configureCurrentClient.
    if (command == "hello") {
        std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps;
        const bool hasTier = nj::hasField(args, "access_tier") || nj::hasField(args, "tier");
        if (hasTier) {
            const std::string tierText = nj::hasField(args, "access_tier")
                ? nj::getString(args, "access_tier")
                : nj::getString(args, "tier");
            const auto parsed = muzaiten::parseAccessTier(tierText);
            if (!parsed.has_value()) {
                return codedError("invalid-tier", "Unknown access tier");
            }
            std::optional<bool> interactiveOpt;
            if (nj::hasField(args, "interactive")) {
                interactiveOpt = nj::getBool(args, "interactive");
            }
            requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsed, interactiveOpt);
        }
        std::optional<bool> requireGen;
        if (nj::hasField(args, "require_generation")) {
            requireGen = nj::getBool(args, "require_generation");
        }
        if (m_ipc != nullptr) {
            std::string errCode, errMsg;
            if (!m_ipc->configureCurrentClient(muzaiten::native::trimUnicode(nj::getString(args, "client_id")),
                                               muzaiten::native::trimUnicode(nj::getString(args, "actor_id")),
                                               requestedCaps, requireGen, &errCode, &errMsg)) {
                return codedError(errCode, errMsg);
            }
        }
        const auto *updated = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto effectiveCaps = updated ? updated->capabilities : caps;
        Json out{
            {"protocol_version", RuntimeIpcV2::kProtocolVersion},
            {"multiplexed_requests", true},
            {"v2_capabilities", RuntimeIpcV2::v2Capabilities()},
            {"client_id", updated ? updated->clientId : std::string{}},
            {"actor_id", updated && !updated->actorId.empty() ? updated->actorId : effectiveActor},
            {"tier", std::string(muzaiten::accessTierName(effectiveCaps.tier))},
            {"capabilities", effectiveCaps.toJson()},
            {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
            {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
            {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"telemetry_session_id", m_runtimeIpcV2 ? m_runtimeIpcV2->telemetrySessionId() : std::string{}},
            {"debug_telemetry", m_runtimeIpcV2 ? m_runtimeIpcV2->debugTelemetryEnabled() : false},
        };
        if (const std::string gen = ipcStoreGeneration(); !gen.empty()) {
            out["generation"] = gen;
        }
        if (m_state) {
            out["scan_config"] = Json{
                {"power", m_state->setting("scan.profile", "balanced")},
                {"show_placeholders", m_state->setting("scan.guessedPlaceholders", "0") == "1"},
                {"excluded_directories", ScanService::excludedDirectoriesJson(*m_state)},
            };
        }
        out["queue_play_config"] = queuePlayConfigJson();
        if (!m_libraryNotice.empty()) out["upgrade"] = m_libraryNotice;
        return out;
    }

    // I14 / I13: Access-tier gate before any generation/dedup/state mutation.
    std::string denial;
    if (!muzaiten::ipc::isRuntimeCommandAllowed(caps, command, args, &denial)) {
        return codedError("unauthorized-tier", denial);
    }

    // I1: Store generation fencing (both envelope and typed occurrence/play_instance refs).
    const std::string hostGen = ipcStoreGeneration();
    const bool hasGen = req ? req->hasStoreGeneration : nj::hasField(args, "store_generation");
    const std::string cmdGen = req ? req->storeGeneration : nj::getString(args, "store_generation");
    const bool requireGen = req && req->requireGeneration;
    const bool genMismatch = (hasGen || (requireGen && !hostGen.empty())) && (cmdGen != hostGen);
    bool typedRefGenMismatch = false;
    for (const char *refGenKey : {"occurrence_generation", "after_occurrence_generation", "play_instance_generation"}) {
        if (nj::hasField(args, refGenKey)) {
            const std::string refGen = nj::getString(args, refGenKey);
            if (!refGen.empty() && refGen != hostGen) {
                typedRefGenMismatch = true;
                break;
            }
        }
    }
    if (genMismatch || typedRefGenMismatch) {
        return codedError(command.starts_with("portable-")
                              ? "wrong-owner"
                              : "wrong-generation",
                          "The running instance has a different store generation");
    }

    if (m_shutdownStarted && command != "status"
        && command != "diagnostic-status"
        && command != "ipc-diagnostics"
        && command != "runtime-info"
        && !(command == "runtime-shutdown" && nj::getBool(args, "wait", false))) {
        return codedError("shutting-down", "Runtime is shutting down");
    }

    // I8: Runtime incarnation check.
    const std::uint64_t reqIncarnation = req ? req->incarnation : 0;
    if (reqIncarnation != 0 && reqIncarnation != m_ipcIncarnation) {
        Json out = codedError("resync-required",
                              "Runtime incarnation changed; client must resync");
        out["incarnation"] = static_cast<int64_t>(m_ipcIncarnation);
        return out;
    }

    // I8: Globally bounded per-(actor, generation) command idempotency and expiry window.
    // Read-only, session-handshake, and sensitive extension sign-in/vault commands
    // bypass the mutating reply dedup cache so one-time launch URLs and credential
    // operations are never cached or replayed.
    const auto category = muzaiten::ipc::classifyRuntimeCommand(command, args);
    const bool isSensitiveAuthOrVault = command.starts_with("extension-signin-")
        || command.starts_with("extension-vault-")
        || command == "scrobbler-add"
        || command == "scrobbler-credentials-set"
        || command == "scrobbler-lastfm-auth-begin"
        || command == "scrobbler-test";
    const bool isAdminRead = command == "extension-signin-view"
        || command == "extension-vault-status"
        || command == "extension-settings-get"
        || command == "extension-management-options"
        || command == "semantic-provider-status"
        || command == "debug-telemetry-status"
        || command == "debug-telemetry-explain-artwork"
        || command == "portable-matches"
        || command == "files-list"
        || (command == "queue-playlist-remote" && nj::getString(args, "action", "destinations") != "commit");
    const bool isReadOnly = category == muzaiten::ipc::CommandCategory::SessionHandshake
        || category == muzaiten::ipc::CommandCategory::SemanticRead
        || category == muzaiten::ipc::CommandCategory::DiagnosticRead
        || isAdminRead;
    const std::int64_t nowMs = ipcNowMs();
    const bool hasCommandId = effectiveCommandId != 0;
    const bool useDedup = hasCommandId && !isReadOnly && !isSensitiveAuthOrVault;
    std::string dedupKey;
    std::string payloadHash;
    std::string runningKey;
    if (useDedup) {
        sweepExpiredIpcDedupEntries(nowMs);
        dedupKey = effectiveActor + '\x1f' + hostGen;
        payloadHash = req
            ? std::string(reinterpret_cast<const char *>(req->canonicalPayloadHash.data()),
                         static_cast<std::ptrdiff_t>(req->canonicalPayloadHash.size()))
            : std::string{};
        runningKey = dedupKey + '\x1f' + std::to_string(effectiveCommandId);
        if (const auto running = m_ipcRunningCommands.find(runningKey); running != m_ipcRunningCommands.end()) {
            if (running->second.payloadHash != payloadHash) {
                return codedError("idempotency-conflict",
                                  "Command ID was reused with a different payload");
            }
            // The first request has not been answered yet. Both get its answer.
            auto repeat = m_ipc ? m_ipc->deferReply() : IpcServer::Reply{};
            if (repeat) running->second.repeats.push_back(std::move(repeat));
            return Json::object();
        }
        if (auto windowIt = m_ipcDedupWindows.find(dedupKey); windowIt != m_ipcDedupWindows.end()) {
            auto &window = windowIt->second;
            m_ipcDedupActorLru.splice(m_ipcDedupActorLru.begin(), m_ipcDedupActorLru, window.lruIt);
            window.lastAccessMs = nowMs;
            if (const auto it = window.entries.find(effectiveCommandId); it != window.entries.cend()) {
                if (it->second.payloadHash != payloadHash) {
                    return codedError("idempotency-conflict",
                                      "Command ID was reused with a different payload");
                }
                Json replay = it->second.reply;
                replay["deduplicated"] = true;
                return replay;
            }
            if (effectiveCommandId <= window.evictedFloorId) {
                return codedError("expired",
                                  "Command ID fell outside the deduplication window");
            }
        }
    }

    // I8: Optional remote freshness fence (`not_after_ms`).
    if (req && req->notAfterMs.has_value() && nowMs > *req->notAfterMs) {
        return codedError("command-expired",
                          "Command arrived after its freshness deadline");
    }

    const std::uint64_t atEpoch = m_ipcEffectWatermark;
    const std::uint64_t queueRevBefore = m_player ? m_player->queueRevision() : 0;
    const bool isMutating = !isAdminRead && (category == muzaiten::ipc::CommandCategory::SemanticWrite
        || category == muzaiten::ipc::CommandCategory::PrivilegedPrompt
        || category == muzaiten::ipc::CommandCategory::Administrative);

    auto finalizeReply = [self = this, alive = m_alive.token(), command, effectiveActor, effectiveCommandId,
                          hasCommandId, isMutating, useDedup, dedupKey, payloadHash, atEpoch,
                          queueRevBefore](Json reply, bool synchronous, bool remember = true) -> Json {
        if (!alive) return reply;
        const std::string mintedPlayInstance = synchronous
            ? std::exchange(self->m_ipcMintedPlayInstanceId, {})
            : std::string{};
        const auto deferredMilestones = synchronous
            ? std::exchange(self->m_ipcDeferredMilestones, {})
            : decltype(self->m_ipcDeferredMilestones){};
        const bool succeeded = !nj::hasField(reply, "error");
        const std::uint64_t queueRevAfter = self->m_player ? self->m_player->queueRevision() : 0;
        const bool queueChanged = queueRevAfter != queueRevBefore
            || command.starts_with("queue-")
            || command == "enqueue"
            || command == "play-file";

        // Queue edits during a deferred read belong to other commands.
        if (succeeded && !self->m_shutdownStarted && (isMutating || (synchronous && queueRevAfter != queueRevBefore) || !mintedPlayInstance.empty())) {
            ++self->m_ipcEffectWatermark;
            const bool extensionDomain = command.starts_with("extensions-")
                || command.starts_with("extension-");
            const bool scrobbleDomain = command.starts_with("scrobbler-")
                || command.starts_with("scrobblers-");
            const bool radioDomain = command.starts_with("radio-")
                || command.starts_with("taste-profile-")
                || command == "start-artist-radio"
                || command == "start-taste-radio"
                || command == "start-mix";
            const bool libraryDomain = command.starts_with("library-")
                || command.starts_with("genre-curation-")
                || command.starts_with("analysis-")
                || command == "recovery-folder-set";
            const bool playlistDomain = command.starts_with("playlist-");
            const std::string deltaDomain = queueChanged
                ? "queue"
                : (extensionDomain ? "extensions"
                    : (scrobbleDomain ? "scrobble"
                        : (radioDomain ? "radio"
                            : (playlistDomain ? "playlists"
                                : (libraryDomain ? "library"
                                    : "playback")))));
            std::vector<std::string> changedKeys{command};
            if (queueChanged) changedKeys.push_back("queue");
            if (!mintedPlayInstance.empty()) changedKeys.push_back("play_instance");
            // I10: Covering state delta MUST hit subscribed channels ahead of Executed/later milestones.
            self->publishIpcCoveringDelta(deltaDomain, changedKeys, effectiveActor, effectiveCommandId);
            self->publishIpcMilestone("executed", effectiveCommandId, effectiveActor,
                                      self->m_ipcEffectWatermark, mintedPlayInstance);
            for (const auto &ms : deferredMilestones) {
                self->publishIpcMilestone(ms.stage, ms.commandId, ms.actorId, self->m_ipcEffectWatermark,
                                          ms.playInstanceId, ms.supersededBy, ms.supersededByCommandId,
                                          ms.reportingSessionId, ms.errorCode, ms.errorMessage);
            }
            if (auto it = reply.find("status"); it != reply.end() && it->is_object()) {
                (*it)["effect_watermark"] = static_cast<int64_t>(self->m_ipcEffectWatermark);
            }
        }

        if (isMutating || hasCommandId) {
            if (!nj::hasField(reply, "at_epoch")) {
                reply["at_epoch"] = static_cast<int64_t>(atEpoch);
            }
            if (!nj::hasField(reply, "effect_watermark")) {
                reply["effect_watermark"] = static_cast<int64_t>(self->m_ipcEffectWatermark);
            }
            if (!nj::hasField(reply, "incarnation")) {
                reply["incarnation"] = static_cast<int64_t>(self->m_ipcIncarnation);
            }
            if (!nj::hasField(reply, "actor_id")) {
                reply["actor_id"] = effectiveActor;
            }
            if (hasCommandId) {
                reply["command_id"] = static_cast<int64_t>(effectiveCommandId);
                reply["deduplicated"] = false;
            }
            if (!mintedPlayInstance.empty() && !nj::hasField(reply, "play_instance_id")) {
                reply["play_instance_id"] = mintedPlayInstance;
            }
        }

        if (useDedup && remember) {
            const std::int64_t finishNowMs = self->ipcNowMs();
            const std::size_t entryBytes = muzaiten::native::dumpJsonSafe(reply).size()
                + payloadHash.size() + sizeof(IpcDedupEntry);
            auto windowIt = self->m_ipcDedupWindows.find(dedupKey);
            if (windowIt == self->m_ipcDedupWindows.end()) {
                while (static_cast<int>(self->m_ipcDedupWindows.size()) >= self->m_ipcDedupMaxActors
                       && !self->m_ipcDedupActorLru.empty()) {
                    self->evictOldestIpcDedupActor();
                }
                self->m_ipcDedupActorLru.push_front(dedupKey);
                IpcActorDedupWindow newWindow;
                newWindow.lastAccessMs = finishNowMs;
                newWindow.lruIt = self->m_ipcDedupActorLru.begin();
                windowIt = self->m_ipcDedupWindows.emplace(dedupKey, std::move(newWindow)).first;
            } else {
                self->m_ipcDedupActorLru.splice(self->m_ipcDedupActorLru.begin(), self->m_ipcDedupActorLru,
                                                windowIt->second.lruIt);
                windowIt->second.lastAccessMs = finishNowMs;
            }
            if (entryBytes <= self->m_ipcDedupMaxTotalBytes) {
                if (windowIt->second.entries.contains(effectiveCommandId)) {
                    self->evictIpcDedupEntry(dedupKey, effectiveCommandId, /*updateFloor=*/false);
                }
                self->enforceIpcDedupBounds(entryBytes);
                windowIt = self->m_ipcDedupWindows.find(dedupKey);
                if (windowIt != self->m_ipcDedupWindows.end()) {
                    auto &window = windowIt->second;
                    self->m_ipcDedupGlobalEntries.push_back({dedupKey, effectiveCommandId, finishNowMs});
                    const auto globalIt = std::prev(self->m_ipcDedupGlobalEntries.end());
                    window.entries.insert_or_assign(effectiveCommandId,
                                                    IpcDedupEntry{effectiveCommandId, payloadHash, finishNowMs, entryBytes, reply, globalIt});
                    window.order.push_back(effectiveCommandId);
                    window.totalBytes += entryBytes;
                    self->m_ipcDedupTotalBytes += entryBytes;
                    const std::size_t cap = static_cast<std::size_t>(std::max(1, self->m_ipcDedupMaxEntries));
                    while (window.entries.size() > cap && !window.order.empty()) {
                        const std::uint64_t oldestId = window.order.front();
                        window.order.pop_front();
                        self->evictIpcDedupEntry(dedupKey, oldestId, /*updateFloor=*/true);
                    }
                }
            }
        }
        return reply;
    };

    m_inIpcCommand = true;
    m_ipcActiveCommandId = effectiveCommandId;
    m_ipcActiveActorId = effectiveActor;
    m_ipcMintedPlayInstanceId.clear();
    m_ipcDeferredMilestones.clear();
    // A repeat waits for this command until it is answered, or until its last
    // deferred reply is dropped, which can happen on a worker thread.
    if (useDedup) m_ipcRunningCommands.insert_or_assign(runningKey, IpcRunningCommand{payloadHash, {}});
    const auto running = std::make_shared<IpcCommandEnd>(*m_loop, m_alive.token(),
        [this, runningKey](const Json *reply) { endIpcCommand(runningKey, reply); });
    const auto handling = std::make_shared<bool>(true);
    if (m_ipc) {
        m_ipc->setCurrentReplyEnding([this, finalizeReply, running, handling, requester = m_ipc->requester()](Json payload) mutable {
            // Losing its client can make a command fail. The repeat may then run.
            const bool remember = !nj::hasField(payload, "error") || m_ipc->isRequesterConnected(requester);
            payload = finalizeReply(std::move(payload), /*synchronous=*/*handling, remember);
            running->end(&payload);
            return payload;
        });
    }
    const auto finishIpcScope = muzaiten::native::makeScopeGuard([this] {
        m_inIpcCommand = false;
        m_ipcActiveCommandId = 0;
        m_ipcActiveActorId.clear();
    });
    const auto stopHandling = muzaiten::native::makeScopeGuard([handling] { *handling = false; });

    Json reply = dispatchIpcCommand(command, args, effectiveActor, effectiveCommandId);
    if (m_ipc && m_ipc->isCurrentCallDeferralRefused()) {
        // IpcServer::onReadyRead answers client-backpressure; leave dedup and watermarks untouched.
        running->end(nullptr);
        return Json::object();
    }
    if (!reply.is_object() || reply.empty()) {
        // Deferred reply owned by m_ipc->deferReply().
        return Json::object();
    }

    reply = finalizeReply(std::move(reply), /*synchronous=*/true);
    running->end(&reply);
    return reply;
}

void AppCore::endIpcCommand(const std::string &runningKey, const Json *reply)
{
    const auto command = m_ipcRunningCommands.extract(runningKey);
    if (!command) return;
    for (const auto &repeat : command.mapped().repeats) {
        Json answer = reply ? *reply
                            : Json{{"error", "The first request with this command ID ended without an answer"},
                                   {"code", "command-unanswered"}};
        if (reply) answer["deduplicated"] = true;
        repeat(std::move(answer));
    }
}

Json AppCore::dispatchIpcCommand(const std::string &command, const Json &args,
                                 const std::string &effectiveActor, std::uint64_t effectiveCommandId)
{
    (void)(effectiveCommandId);
    const auto error = [](const std::string &message, const std::string &code = {}) {
        Json out{{"error", message}};
        if (!code.empty()) out["code"] = code;
        return out;
    };
    const auto status = [this] {
        return Json{{"status", ipcStatus()}};
    };

    if (command == "subscribe") {
        std::vector<std::string> domains;
        if (const Json *domField = nj::findField(args, "domains"); domField && domField->is_array()) {
            for (const auto &item : *domField) {
                if (item.is_string()) {
                    const std::string d = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getStringOr(item)));
                    if (!d.empty()) domains.push_back(d);
                }
            }
        }
        if (domains.empty()) {
            domains = {"queue", "playback",
                       "milestones", "prompts",
                       "telemetry"};
        }
        const std::uint64_t sinceRev = nj::hasField(args, "since_revision")
            ? static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "since_revision", 0)))
            : m_ipcEffectWatermark;
        if (m_ipc != nullptr) {
            std::vector<std::string> stdDomains;
            stdDomains.reserve(static_cast<std::size_t>(domains.size()));
            for (const std::string &d : domains) stdDomains.push_back(d);
            m_ipc->setCurrentClientSubscribed(true, stdDomains, sinceRev);
        }
        Json out{
            {"subscribed", true},
            {"domains", nj::toJsonStringArray(domains)},
            {"acknowledged_revision", static_cast<int64_t>(sinceRev)},
            {"current_revision", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
            {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
        };
        if (const std::string gen = ipcStoreGeneration(); !gen.empty()) {
            out["generation"] = gen;
        }
        return out;
    }
    if (command == "unsubscribe") {
        if (m_ipc != nullptr) {
            m_ipc->setCurrentClientSubscribed(false);
        }
        return Json{{"subscribed", false}};
    }
    if (command == "ack") {
        const std::uint64_t ackRev = static_cast<std::uint64_t>(std::max<std::int64_t>(0, nj::getInt64(args, "revision", 0)));
        bool rebaseRequired = false;
        std::uint64_t droppedDeltas = 0;
        if (m_ipc != nullptr) {
            m_ipc->acknowledgeCurrentClientRevision(ackRev, &rebaseRequired, &droppedDeltas);
        }
        return Json{
            {"acknowledged_revision", static_cast<int64_t>(ackRev)},
            {"current_revision", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"rebase_required", rebaseRequired},
            {"dropped_deltas", static_cast<int64_t>(droppedDeltas)},
        };
    }
    if (command == "sync") {
        const std::uint64_t dropped = m_ipc ? m_ipc->clearCurrentClientRebase(m_ipcEffectWatermark) : 0;
        QueueSliceSpec slice;
        const Json tracks = ipcQueueSlice(args, false, slice);
        const std::int64_t queueRev = static_cast<std::int64_t>(m_player ? m_player->queueRevision() : 0);
        Json out{
            {"rebased", true},
            {"rebase_required", false},
            {"dropped_deltas", static_cast<int64_t>(dropped)},
            {"status", ipcStatus()},
            {"index", m_player ? m_player->queueIndex() : -1},
            {"revision", queueRev},
            {"queue_revision", queueRev},
            {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
            {"total_count", slice.totalCount},
            {"offset", slice.offset},
            {"sliced", slice.sliced},
            {"play_next_insert_index", m_player ? m_player->playNextInsertIndex() : -1},
            {"has_more", slice.hasMore},
            {"queue_is_playlist_sourced", queueIsPlaylistSourced()},
            {"tracks", tracks},
        };
        if (slice.sliced) {
            out["limit"] = slice.limit;
        }
        if (const std::string gen = ipcStoreGeneration(); !gen.empty()) {
            out["generation"] = gen;
        }
        if (const Json prompt = ipcPromptJson(); !prompt.empty()) {
            out["active_prompt"] = prompt;
        }
        return out;
    }
    if (command == "runtime-info") {
        return ipcRuntimeInfo();
    }
    if (command == "library-notice-dismiss") {
        const auto state = nj::getString(m_libraryNotice, "state");
        if (state == "refused" || state == "failed")
            (void)LegacyUpgrade::recordDismissal(m_stores.profile(), nj::getString(m_libraryNotice, "reason"));
        m_libraryNotice = {};
        return Json{{"dismissed", true}};
    }
    if (command == "runtime-shutdown") {
        const bool wait = nj::getBool(args, "wait", false);
        if (wait) {
            if (!m_ipc) {
                return error("Deferred IPC reply is unavailable");
            }
            const auto reply = m_ipc->deferReply();
            if (!reply) {
                if (m_ipc->isCurrentCallDeferralRefused()) {
                    return Json::object();
                }
                return error("Deferred IPC reply is unavailable");
            }
            m_pendingShutdownReplies.push_back(reply);
            if (!m_shutdownStarted) {
                muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { quit(); });
            }
            return Json::object();
        }
        if (!m_shutdownStarted) {
            muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { quit(); });
        }
        return Json{
            {"requested", true},
            {"pid", static_cast<int64_t>(::getpid())},
        };
    }
    if (command == "playback-timing") {
        if (nj::hasField(args, "profile")
            && nj::getString(args, "profile") != IpcSocket::profileId(m_ipcStateDir))
            return error("The runtime owns a different profile", "wrong-profile");
        return TimingControl::handle(*m_ipc, command, args);
    }
    if (command == "diagnostic-status" || command == "ipc-diagnostics") {
        return ipcDiagnosticStatus();
    }
    if (command == "prompt-status") {
        const Json prompt = ipcPromptJson();
        Json out{{"active", !prompt.empty()}};
        if (!prompt.empty()) out["prompt"] = prompt;
        return out;
    }
    if (command == "prompt-resolve" || command == "resolve-dsd-takeover") {
        const std::int64_t reqIdRaw = nj::getInt64(args, "request_id", 0);
        if (reqIdRaw <= 0) {
            return error("prompt-resolve needs a positive \"request_id\"", "invalid-request");
        }
        const bool accepted = nj::hasField(args, "accepted")
            ? nj::getBool(args, "accepted", false)
            : nj::getBool(args, "accept", false);
        const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
        const auto reply = m_output->resolveDsdTakeover(static_cast<std::uint64_t>(reqIdRaw), accepted, caps.promptAccessTier());
        if (reply.status != muzaiten::PromptReplyStatus::Accepted) {
            Json out = error(reply.errorMessage, reply.errorCode);
            out["request_id"] = reqIdRaw;
            return out;
        }
        return Json{
            {"resolved", true},
            {"request_id", reqIdRaw},
            {"accepted", accepted},
            {"status", ipcStatus()},
        };
    }

    const auto parseTracksArg = [this](const Json &obj, std::vector<Track> &out, bool completePaths = false) -> std::string {
        if (completePaths && nj::hasField(obj, "tracks") && nj::hasField(obj, "paths"))
            return "Supply either tracks or paths";
        if (const Json *tracksField = nj::findField(obj, "tracks"); tracksField && tracksField->is_array()) {
            for (const auto &tObj : *tracksField) {
                if (!tObj.is_object()) return "Each track entry must be an object";
                Track t;
                const std::string path = nj::getString(tObj, "path");
                if (path.empty()) return "Track entry requires a non-empty \"path\"";
                t.path = path;
                const std::string title = nj::getString(tObj, "title");
                t.title = (title.empty() ? completeBaseNameOf(path) : title);
                t.artistName = nj::getString(tObj, "artist");
                t.albumTitle = nj::getString(tObj, "album");
                t.durationMs = static_cast<std::int64_t>(nj::getDouble(tObj, "duration_ms", 180000.0));
                t.queueOccurrenceId = nj::getString(tObj, "occurrence_id");
                t.extensionConnectionId = nj::getString(tObj, "extension_connection_id");
                out.push_back(std::move(t));
            }
            return {};
        }
        if (const Json *pathsField = nj::findField(obj, "paths"); pathsField && pathsField->is_array()) {
            const auto sources = radioSources();
            for (const auto &item : *pathsField) {
                const std::string p = nj::getStringOr(item);
                if (!completePaths && p.empty()) continue;
                if (completePaths && (p.contains('\0') || !isReadablePath(p)))
                    return "A requested queue file is unavailable";
                Track t = ipcPathTrack(sources, p);
                if (completePaths && t.path.empty()) return "A requested queue file is unavailable";
                if (t.path.empty() && pathExists(p)) {
                    const std::string abs = absoluteFilePath(p);
                    t.path = abs;
                    t.title = completeBaseNameOf(abs);
                }
                if (!t.path.empty()) out.push_back(std::move(t));
            }
            return {};
        }
        return "Expected \"tracks\" or \"paths\" array";
    };

    // A numeric position and an occurrence anchor must describe the same gap.
    const auto queueDestination = [&](int &dest, const std::vector<int> &moving) -> Json {
        const Json *revision = nj::findField(args, "expected_queue_revision");
        if (!queuePrecondition(args).empty() || (revision
            && nj::getInt64Or(*revision, -1) != static_cast<std::int64_t>(m_player->queueRevision()))) {
            return error("The queue changed before the edit", "stale-precondition");
        }
        const Json *position = nj::findField(args, "destination");
        const Json *start = nj::findField(args, "before_start");
        const Json *after = nj::findField(args, "after_occurrence");
        if ((start && !start->is_boolean()) || (start && start->get<bool>() && after))
            return error("Invalid queue anchor", "invalid-request");
        if (start && start->get<bool>()) {
            dest = 0;
        } else if (after) {
            const int index = m_player->indexOfOccurrence(nj::getStringOr(*after));
            if (index < 0)
                return error("Queue anchor occurrence was not found", "anchor-missing");
            if ((std::ranges::find(moving, index) != moving.end()))
                return error("Move anchor occurrence cannot be part of the moved set", "anchor-in-moved-set");
            dest = index + 1;
        } else {
            dest = position ? nj::getIntOr(*position, -1) : dest;
        }
        if (dest < 0 || dest > static_cast<int>(m_player->queue().size()) || (position && nj::getIntOr(*position, -1) != dest))
            return error("Queue destination is invalid or changed", "invalid_destination");
        return Json::object();
    };

    if (command == "queue-append" || command == "queue-insert") {
        const Json *ephemeralArg = nj::findField(args, "ephemeral");
        if (ephemeralArg && !ephemeralArg->is_boolean()) {
            return error("ephemeral must be a boolean", "invalid-request");
        }
        const bool ephemeral = command == "queue-append" && ephemeralArg && ephemeralArg->get<bool>();
        if (command == "queue-insert") {
            int precheckDest = static_cast<int>(m_player->queue().size());
            if (const auto refusal = queueDestination(precheckDest, {}); !refusal.empty()) return refusal;
        } else {
            const Json *revision = nj::findField(args, "expected_queue_revision");
            if (!queuePrecondition(args).empty()
                || (revision && nj::getInt64Or(*revision, -1) != static_cast<std::int64_t>(m_player->queueRevision()))) {
                return error("The queue changed before the edit", "stale-precondition");
            }
        }
        if (nj::hasField(args, "tracks") && nj::hasField(args, "paths")) {
            return error("Supply either tracks or paths");
        }

        struct RawTrackOverrides {
            std::string title;
            std::string artist;
            std::string album;
            std::optional<std::int64_t> durationMs;
            std::string occurrenceId;
            std::string extensionConnectionId;
        };
        const auto applyTrackOverrides = [](Track base, const RawTrackOverrides &ov) {
            if (!ov.title.empty()) base.title = ov.title;
            if (!ov.artist.empty()) base.artistName = ov.artist;
            if (!ov.album.empty()) base.albumTitle = ov.album;
            if (ov.durationMs) base.durationMs = *ov.durationMs;
            if (!ov.occurrenceId.empty()) base.queueOccurrenceId = ov.occurrenceId;
            if (!ov.extensionConnectionId.empty()) base.extensionConnectionId = ov.extensionConnectionId;
            return base;
        };

        std::vector<std::optional<Track>> resolved;
        std::unordered_map<std::ptrdiff_t, RawTrackOverrides> overridesBySlot;
        std::vector<std::string> unmanagedPaths;
        std::unordered_map<std::string, std::vector<std::ptrdiff_t>> unmanagedSlots;

        if (const Json *tracksField = nj::findField(args, "tracks"); tracksField && tracksField->is_array()) {
            const auto sources = m_selectedHistory ? std::optional<RadioSources>(radioSources()) : std::nullopt;
            for (const auto &tObj : *tracksField) {
                if (!tObj.is_object()) return error("Each track entry must be an object");
                const std::string path = nj::getString(tObj, "path");
                if (path.empty()) return error("Track entry requires a non-empty \"path\"");
                const std::string pathStd = path;
                RawTrackOverrides ov;
                ov.title = nj::getString(tObj, "title");
                ov.artist = nj::getString(tObj, "artist");
                ov.album = nj::getString(tObj, "album");
                if (nj::hasField(tObj, "duration_ms")) {
                    ov.durationMs = static_cast<std::int64_t>(nj::getDouble(tObj, "duration_ms", 180000.0));
                }
                ov.occurrenceId = nj::getString(tObj, "occurrence_id");
                ov.extensionConnectionId = nj::getString(tObj, "extension_connection_id");

                if (m_selectedHistory && !isExtensionMedia(pathStd)) {
                    if (path.contains('\0') || TrackJson::publicPath(pathStd) != pathStd
                        || !isRegularFile(path) || !isReadablePath(path)) {
                        return error("A requested queue file is unavailable");
                    }
                    Track known = ipcPathTrack(*sources, path);
                    if (!known.path.empty()) {
                        resolved.push_back(applyTrackOverrides(std::move(known), ov));
                    } else {
                        const std::ptrdiff_t slot = resolved.size();
                        resolved.push_back(std::nullopt);
                        overridesBySlot.insert_or_assign(slot, std::move(ov));
                        auto &slotIndices = unmanagedSlots[path];
                        if (slotIndices.empty()) unmanagedPaths.push_back(path);
                        slotIndices.push_back(slot);
                    }
                } else {
                    if (isExtensionMedia(pathStd) && !MediaRef::fromUri(pathStd)) {
                        return error("A requested queue file is unavailable");
                    }
                    Track t;
                    t.path = pathStd;
                    t.title = (ov.title.empty() ? completeBaseNameOf(path) : ov.title);
                    t.artistName = ov.artist;
                    t.albumTitle = ov.album;
                    t.durationMs = ov.durationMs.value_or(180000);
                    t.queueOccurrenceId = ov.occurrenceId;
                    t.extensionConnectionId = ov.extensionConnectionId;
                    resolved.push_back(std::move(t));
                }
            }
        } else if (const Json *pathsField = nj::findField(args, "paths"); pathsField && pathsField->is_array()) {
            const auto sources = radioSources();
            for (const auto &item : *pathsField) {
                const std::string p = nj::getStringOr(item);
                if (p.empty() || p.contains('\0')) {
                    return error("A requested queue file is unavailable");
                }
                const std::string pStd = p;
                if (isExtensionMedia(pStd)) {
                    if (!MediaRef::fromUri(pStd)) {
                        return error("A requested queue file is unavailable");
                    }
                    Track t;
                    t.path = pStd;
                    resolved.push_back(std::move(t));
                    continue;
                }
                if (TrackJson::publicPath(pStd) != pStd || !isRegularFile(p) || !isReadablePath(p)) {
                    return error("A requested queue file is unavailable");
                }
                Track t = ipcPathTrack(sources, p);
                if (!t.path.empty()) {
                    resolved.push_back(std::move(t));
                } else if (m_selectedHistory) {
                    const std::ptrdiff_t slot = resolved.size();
                    resolved.push_back(std::nullopt);
                    auto &slotIndices = unmanagedSlots[p];
                    if (slotIndices.empty()) unmanagedPaths.push_back(p);
                    slotIndices.push_back(slot);
                } else {
                    return error("A requested queue file is unavailable");
                }
            }
        } else {
            return error("Expected \"tracks\" or \"paths\" array");
        }

        if (resolved.empty()) return error("No tracks supplied");

        const auto commitQueueAdd = [this, command, args, ephemeral, effectiveActor, error](std::vector<Track> tracks) -> Json {
            hydrateExtensionTracks(tracks);
            if (m_selectedHistory && !std::ranges::all_of(tracks, admittedCoreTrack)) {
                return error("A requested track cannot be queued", "invalid-request");
            }
            const int beforeSize = static_cast<int>(m_player->queue().size());
            int dest = beforeSize;
            std::vector<std::string> ephemeralIds;
            if (ephemeral && m_queueSession) {
                ephemeralIds = m_queueSession->enqueueEphemeral(tracks, false, effectiveActor);
            } else if (command == "queue-insert") {
                const Json *revision = nj::findField(args, "expected_queue_revision");
                if (!queuePrecondition(args).empty()
                    || (revision && nj::getInt64Or(*revision, -1) != static_cast<std::int64_t>(m_player->queueRevision()))) {
                    return error("The queue changed before the edit", "stale-precondition");
                }
                const Json *position = nj::findField(args, "destination");
                const Json *start = nj::findField(args, "before_start");
                const Json *after = nj::findField(args, "after_occurrence");
                if ((start && !start->is_boolean()) || (start && start->get<bool>() && after)) {
                    return error("Invalid queue anchor", "invalid-request");
                }
                if (start && start->get<bool>()) {
                    dest = 0;
                } else if (after) {
                    const int index = m_player->indexOfOccurrence(nj::getStringOr(*after));
                    if (index < 0) {
                        return error("Queue anchor occurrence was not found", "anchor-missing");
                    }
                    dest = index + 1;
                } else {
                    dest = position ? nj::getIntOr(*position, -1) : dest;
                }
                if (dest < 0 || dest > static_cast<int>(m_player->queue().size())
                    || (position && nj::getIntOr(*position, -1) != dest)) {
                    return error("Queue destination is invalid or changed", "invalid_destination");
                }
                m_player->insertTracksAt(dest, std::vector<Track>(tracks.cbegin(), tracks.cend()), effectiveActor);
            } else {
                const Json *revision = nj::findField(args, "expected_queue_revision");
                if (!queuePrecondition(args).empty()
                    || (revision && nj::getInt64Or(*revision, -1) != static_cast<std::int64_t>(m_player->queueRevision()))) {
                    return error("The queue changed before the edit", "stale-precondition");
                }
                dest = appendIntendedTracks(tracks, effectiveActor);
            }
            scheduleExtensionQueueBackfill();
            Json addedIds = nj::toJsonStringArray(ephemeralIds);
            const auto &q = m_player->queue();
            if (!ephemeral) {
                const int actuallyAdded = std::max(0, static_cast<int>(q.size()) - beforeSize);
                for (int i = dest; i < std::min<int>(dest + actuallyAdded, static_cast<int>(q.size())); ++i) {
                    addedIds.push_back(q[static_cast<std::size_t>(i)].queueOccurrenceId);
                }
            }
            return Json{
                {"status", ipcStatus()},
                {"revision", static_cast<int64_t>(m_player->queueRevision())},
                {"added", static_cast<int>(addedIds.size())},
                {"occurrence_ids", std::move(addedIds)},
                {"undo_depth", m_player->undoDepthForActor(effectiveActor)},
            };
        };

        if (!unmanagedPaths.empty()) {
            if (!m_ipc) return error("Deferred IPC reply is unavailable");
            auto ipcCancel = std::make_shared<std::atomic_bool>(false);
            auto deferred = m_ipc->deferReply([ipcCancel] {
                ipcCancel->store(true, std::memory_order_release);
            });
            if (!deferred) {
                if (m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return error("Deferred IPC reply is unavailable");
            }
            const std::vector<std::string> requestedUnmanaged = unmanagedPaths;
            admitLocalFiles(m_alive.token(), std::move(unmanagedPaths),
                [this, ipcCancel, deferred = std::move(deferred), error, commitQueueAdd,
                 applyTrackOverrides, resolved = std::move(resolved),
                 overridesBySlot = std::move(overridesBySlot),
                 requestedUnmanaged, unmanagedSlots = std::move(unmanagedSlots)](LocalFileAdmissionResult admitted) mutable {
                    if (ipcCancel->load(std::memory_order_acquire)) return;
                    if (m_shutdownStarted) {
                        deferred(error("Runtime is shutting down"));
                        return;
                    }
                    std::string firstError = admitted.error;
                    for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(requestedUnmanaged.size()); ++k) {
                        const bool ok = k < static_cast<std::ptrdiff_t>(admitted.items.size()) && admitted.items[k].track.has_value()
                            && !admitted.items[k].track->path.empty();
                        if (!ok) {
                            if (firstError.empty() && k < static_cast<std::ptrdiff_t>(admitted.items.size()) && !admitted.items[k].error.empty()) {
                                firstError = admitted.items[k].error;
                            }
                            deferred(error(LocalFileError::formatPlaybackError(resolved.size(), firstError)));
                            return;
                        }
                        const Track &admittedTrack = *admitted.items[k].track;
                        for (const std::ptrdiff_t slot : mapValue(unmanagedSlots, requestedUnmanaged.at(k))) {
                            if (const auto ovIt = overridesBySlot.find(slot); ovIt != overridesBySlot.cend()) {
                                resolved[slot] = applyTrackOverrides(admittedTrack, ovIt->second);
                            } else {
                                resolved[slot] = admittedTrack;
                            }
                        }
                    }
                    std::vector<Track> merged;
                    merged.reserve(resolved.size());
                    for (auto &slot : resolved) {
                        if (!slot || slot->path.empty()) {
                            deferred(error("A requested queue file is unavailable"));
                            return;
                        }
                        merged.push_back(std::move(*slot));
                    }
                    deferred(commitQueueAdd(std::move(merged)));
                },
                [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
            return Json::object();
        }

        std::vector<Track> tracks;
        tracks.reserve(resolved.size());
        for (auto &slot : resolved) {
            if (slot && !slot->path.empty()) tracks.push_back(std::move(*slot));
        }
        return commitQueueAdd(std::move(tracks));
    }
    if (command == "queue-move" || command == "queue-remove") {
        std::vector<int> rows;
        if (const Json *occField = nj::findField(args, "occurrences"); occField && occField->is_array()) {
            for (const auto &item : *occField) {
                const int idx = m_player->indexOfOccurrence(nj::getStringOr(item));
                if (idx < 0) return error("One or more target queue occurrences were not found", "not-found");
                rows.push_back(idx);
            }
        } else if (const Json *rowsField = nj::findField(args, "rows"); rowsField && rowsField->is_array()) {
            for (const auto &item : *rowsField) {
                const int idx = nj::getIntOr(item, -1);
                if (idx < 0 || idx >= static_cast<int>(m_player->queue().size())) {
                    return error("Target queue row is out of bounds", "not-found");
                }
                rows.push_back(idx);
            }
        } else {
            return error("Expected \"occurrences\" or \"rows\" array");
        }
        if (rows.empty()) return error("Target row list is empty");
        const std::vector<int> stdRows(rows.cbegin(), rows.cend());
        if (command == "queue-remove") {
            const Json *revision = nj::findField(args, "expected_queue_revision");
            if (!queuePrecondition(args).empty() || (revision
                && nj::getInt64Or(*revision, -1) != static_cast<std::int64_t>(m_player->queueRevision()))) {
                return error("The queue changed before the edit", "stale-precondition");
            }
            recordUserQueueRemovals(rows);
            m_player->removeRows(stdRows, effectiveActor);
        } else {
            if ((nj::hasField(args, "occurrences") && nj::hasField(args, "rows"))
                || std::unordered_set<int>(rows.cbegin(), rows.cend()).size() != rows.size())
                return error("Queue move requires unique source occurrences", "invalid-request");
            int dest = -1;
            if (const auto refusal = queueDestination(dest, rows); !refusal.empty()) return refusal;
            m_player->moveRows(stdRows, dest, effectiveActor);
        }
        return Json{
            {"status", ipcStatus()},
            {"revision", static_cast<int64_t>(m_player->queueRevision())},
            {"undo_depth", m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == "queue-clear") {
        if (!m_queueSession->detachObservedQueue())
            return error("Could not save the playlist draft.", "playlist-error");
        clearDynamicQueueContinuation();
        if (nj::getBool(args, "keep_current", false)) {
            m_player->clearKeepingCurrent(effectiveActor);
        } else {
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->clearAll(effectiveActor);
        }
        return Json{
            {"status", ipcStatus()},
            {"revision", static_cast<int64_t>(m_player->queueRevision())},
            {"undo_depth", m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == "queue-replace") {
        const bool derived = nj::getBool(args, "derived", false);
        std::vector<Track> tracks;
        if (derived) {
            const Json *expected = nj::findField(args, "expected_queue_revision");
            if (!expected) {
                return error("Derived queue replacement requires a queue revision precondition",
                             "missing-precondition");
            }
            if (!queuePrecondition(args).empty()
                || nj::getInt64Or(*expected, -1) != static_cast<std::int64_t>(m_player->queueRevision())) {
                return error("The queue changed before the derived replacement was applied",
                             "stale-precondition");
            }
            if (const Json *rows = nj::findField(args, "tracks")) {
                if (!rows->is_array() || nj::hasField(args, "paths")
                    || !resolveQueueOccurrences(*rows, m_player->queue(), tracks)) {
                    return error("Expected unique current queue occurrences with matching sources",
                                 "invalid-request");
                }
            } else if (const std::string err = parseTracksArg(args, tracks, true); !err.empty()) {
                return error(err, "invalid-request");
            }
            if (m_coreScanStore && !std::ranges::all_of(tracks, admittedCoreTrack)) {
                return error("A requested track cannot be queued", "invalid-request");
            }
        } else {
            if (nj::hasField(args, "tracks") || nj::hasField(args, "paths")) {
                if (const std::string err = parseTracksArg(args, tracks); !err.empty()) return error(err);
            }
            hydrateExtensionTracks(tracks);
        }
        const int idx = nj::getInt(args, "index", -1);
        const int boundary = nj::getInt(args, "boundary", -1);
        const bool recordUndo = nj::getBool(args, "record_undo", true);
        if (!derived) {
            if (!m_queueSession->detachObservedQueue())
                return error("Could not save the playlist draft.", "playlist-error");
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
        }
        m_player->resetQueue(std::vector<Track>(tracks.cbegin(), tracks.cend()), idx, boundary,
                             derived ? PlayerCore::QueueResetIntent::DerivedEdit
                                     : PlayerCore::QueueResetIntent::IntentionalReplace,
                             effectiveActor, recordUndo);
        scheduleExtensionQueueBackfill();
        return Json{
            {"status", ipcStatus()},
            {"revision", static_cast<int64_t>(m_player->queueRevision())},
            {"undo_depth", m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == "queue-undo" || command == "queue-redo") {
        const std::string policyText = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "policy")));
        const auto policy = (policyText == "refuse-if-would-remove-active")
            ? PlayerCore::UndoPolicy::RefuseIfWouldRemoveActive
            : PlayerCore::UndoPolicy::PreserveActiveAround;
        const std::string actorStd = effectiveActor;
        const auto outcome = command == "queue-undo"
            ? m_player->undoQueueEditForActor(actorStd, policy)
            : m_player->redoQueueEditForActor(actorStd, policy);
        if (outcome.status == PlayerCore::UndoStatus::Conflict) {
            Json out = error(outcome.errorMessage, outcome.errorCode);
            out["undo_status"] = "conflict";
            out["undo_depth"] = m_player->undoDepthForActor(actorStd);
            out["redo_depth"] = m_player->redoDepthForActor(actorStd);
            return out;
        }
        return Json{
            {"applied", outcome.status == PlayerCore::UndoStatus::Applied},
            {"undo_status", outcome.status == PlayerCore::UndoStatus::Applied ? "applied" : "empty"},
            {"undo_depth", m_player->undoDepthForActor(actorStd)},
            {"redo_depth", m_player->redoDepthForActor(actorStd)},
            {"revision", static_cast<int64_t>(m_player->queueRevision())},
            {"status", ipcStatus()},
        };
    }
    if (command == "queue-history") {
        Json entries = Json::array();
        for (const auto &entry : m_player->queueOperationHistory()) {
            entries.push_back(Json{
                {"seq", static_cast<int64_t>(entry.seq)},
                {"timestamp_ms", static_cast<int64_t>(entry.timestampMs)},
                {"actor_id", entry.actorId},
                {"operation", entry.operation},
                {"occurrence_ids", entry.occurrenceIds},
            });
        }
        return Json{{"entries", std::move(entries)}};
    }

    if (command == "portable-prepare" || command == "portable-import"
        || command == "portable-export" || command == "portable-match"
        || command == "portable-matches")
        return handlePortableIpc(command, args);
    if (command == "genre-settings-edit") {
        using namespace muzaiten::domain;
        if (!nj::hasField(args, "store_generation"))
            return error("Select the running Core generation");
        GenreSettingsEdit edit;
        const auto term = nj::getString(args, "term");
        const auto action = nj::getString(args, "action");
        if (action == "set") {
            edit = EditGenreAlias{term, nj::getString(args, "canonical")};
        } else if (action == "remove") {
            edit = EditGenreAlias{term, std::nullopt};
        } else if (action == "ignore" || action == "unignore") {
            edit = EditIgnoredRadioGenre{term, action == "ignore", true};
        } else {
            return error("Invalid genre settings action");
        }
        const auto reply = m_ipc->deferReply();
        if (!reply) return error("Genre settings require a running IPC owner");
        editGenreSettings(std::move(edit), m_alive.token(), [reply, error](CoreResult<std::string> result) {
            reply(result ? Json{{"term", *result}}
                         : error(result.error().detail));
        });
        return Json::object();
    }
    if (command == "extensions-reports") {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error("Managing reports requires a running instance");
        m_extensions->manageReports(args, reply);
        return Json::object();
    }
    if (command == "extensions-install" || command == "extensions-check-updates"
        || command == "extensions-install-update") {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error("Extension releases require a running instance");
        const std::string_view operation = command.ends_with("check-updates") ? "check"
            : command.ends_with("install-update") ? "download" : "install";
        const Json *adoptLocal = nj::findField(args, "adopt_local");
        const Json *allowOffline = nj::findField(args, "allow_offline_activation");
        if ((adoptLocal && !adoptLocal->is_boolean()) || (allowOffline && !allowOffline->is_boolean())) {
            reply(error("Invalid extension release option"));
            return Json::object();
        }
        if (operation != "install" && adoptLocal && adoptLocal->get<bool>()) {
            reply(error("--adopt-local is only supported for local installs"));
            return Json::object();
        }
        m_extensions->releaseCommand(std::string(operation), args, reply);
        return Json::object();
    }
    if (command == "extensions-auto-update") {
        const Json *en = nj::findField(args, "enabled");
        if (!en || !en->is_boolean()) return error("Choose on or off");
        return m_extensions->setAutoUpdate(nj::getString(args, "id"), en->get<bool>());
    }
    if (command == "extensions-online-checks") {
        const Json *en = nj::findField(args, "enabled");
        if (!en || !en->is_boolean()) return error("Choose on or off");
        if (!m_extensions->setOnlineReleaseChecks(en->get<bool>()))
            return error("Could not save online check setting");
        return Json{{"ok", true}, {"online_checks", m_extensions->onlineReleaseChecks()}};
    }
    if (command == "extensions-update") {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error("Extension updates require a running IPC owner");
        std::vector<std::string> grants;
        if (const Json *list = nj::findField(args, "grants")) {
            if (!list->is_array() || list->size() > 64) {
                reply(error("Invalid optional extension capabilities"));
                return Json::object();
            }
            for (const auto &grant : *list) {
                if (!grant.is_string() || nj::getStringOr(grant).empty()) {
                    reply(error("Invalid optional extension capability"));
                    return Json::object();
                }
                grants.push_back(nj::getStringOr(grant));
            }
        }
        m_extensions->approveUpdate(nj::getString(args, "id"), grants, [reply, error](bool ok, std::string reason) {
            reply(ok ? Json{{"accepted", true}} : error(reason));
        });
        return Json::object();
    }
    if (command.starts_with("extensions-")) {
        return m_extensions->handleIpc(command, args);
    }
    if (command == "status") {
        return ipcStatus();
    }
    if (command == "raise") {
        if (isHeadlessRuntime()) {
            return error("Headless runtime has no desktop window to raise",
                         "headless-runtime");
        }
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this]() { showWindow(); });
        return status();
    }
    if (command == "play") {
        m_player->play();
        return status();
    }
    if (command == "pause") {
        m_player->pause();
        return status();
    }
    if (command == "play-pause") {
        m_player->togglePlayPause();
        return status();
    }
    if (command == "stop") {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->stop();
        return status();
    }
    if (command == "next") {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->next();
        return status();
    }
    if (command == "prev") {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->previous();
        return status();
    }
    if (command == "seek") {
        if (nj::hasField(args, "offset_ms") || nj::hasField(args, "offsetMs")) {
            const double offset = nj::hasField(args, "offset_ms")
                ? nj::getDouble(args, "offset_ms")
                : nj::getDouble(args, "offsetMs");
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->seek([&] { m_player->seekRelative(static_cast<std::int64_t>(offset)); });
        } else if (nj::hasField(args, "ms")) {
            m_output->invalidatePendingTransport();
            const auto target = std::max<std::int64_t>(0, static_cast<std::int64_t>(nj::getDouble(args, "ms")));
            m_playbackStateKeeper->seek([&] { m_player->seekTo(target); });
        } else {
            return error("seek needs \"ms\" or \"offset_ms\"");
        }
        return status();
    }
    if (command == "volume") {
        double percent = 0.0;
        if (nj::hasField(args, "percent")) {
            percent = nj::getDouble(args, "percent");
        } else if (nj::hasField(args, "delta_percent") || nj::hasField(args, "deltaPercent")) {
            const double delta = nj::hasField(args, "delta_percent")
                ? nj::getDouble(args, "delta_percent")
                : nj::getDouble(args, "deltaPercent");
            percent = m_player->volume() * 100.0 + delta;
        } else {
            return error("volume needs \"percent\" or \"delta_percent\"");
        }
        m_player->setVolume(percent / 100.0);
        return status();
    }
    if (command == "repeat") {
        const std::string modeText = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "mode")));
        RepeatMode mode = RepeatMode::Off;
        if (modeText == "off") {
            mode = RepeatMode::Off;
        } else if (modeText == "one") {
            mode = RepeatMode::One;
        } else if (modeText == "all") {
            mode = RepeatMode::All;
        } else {
            return error("repeat needs \"mode\" of off, one, or all",
                         "invalid-mode");
        }
        m_player->setRepeatMode(mode);
        return status();
    }
    if (command == "shuffle") {
        const std::string modeText = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "mode")));
        ShuffleMode mode = ShuffleMode::Off;
        if (modeText == "off") {
            mode = ShuffleMode::Off;
        } else if (modeText == "queue") {
            mode = ShuffleMode::Queue;
        } else if (modeText == "library") {
            mode = ShuffleMode::Library;
        } else if (modeText == "radio") {
            mode = ShuffleMode::Radio;
        } else {
            return error("shuffle needs \"mode\" of off, queue, library, or radio",
                         "invalid-mode");
        }
        m_player->setShuffleMode(mode);
        return status();
    }
    if (command == "queue" || command == "queue-slice") {
        QueueSliceSpec slice;
        const Json tracks = ipcQueueSlice(args, command == "queue-slice", slice);
        const std::int64_t queueRev = static_cast<std::int64_t>(m_player ? m_player->queueRevision() : 0);
        Json out{
            {"queue_can_generate", queueCanGenerate()},
            {"queue_continuation_kind", queueContinuationKind()},
            {"queue_autoplay_source", queueAutoplaySource()},
            {"queue_autoplay_source_id", queueAutoplaySourceId()},
            {"queue_autoplay_preference", queueAutoplayPreference()},
            {"queue_autoplay_label", queueAutoplayLabel()},
            {"queue_autoplay_reason", queueAutoplayReason()},
            {"queue_autoplay_sources", queueAutoplaySourcesJson()},
            {"queue_autoplay_run", queueAutoplayRun()},
            {"queue_generated_start_index", queueGeneratedStartIndex()},
            {"dynamic_queue_has_more", dynamicQueueHasMore()},
            {"dynamic_queue_loading", dynamicQueueLoading()},
            {"dynamic_queue_generated", dynamicQueueIsGenerated()},
            {"autoplay", queueAutoplay()},
            {"index", m_player ? m_player->queueIndex() : -1},
            {"revision", queueRev},
            {"queue_revision", queueRev},
            {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
            {"total_count", slice.totalCount},
            {"offset", slice.offset},
            {"sliced", slice.sliced},
            {"play_next_insert_index", m_player ? m_player->playNextInsertIndex() : -1},
            {"has_more", slice.hasMore},
            {"queue_is_playlist_sourced", queueIsPlaylistSourced()},
            {"tracks", tracks},
        };
        if (slice.sliced) {
            out["limit"] = slice.limit;
        }
        if (const std::string gen = ipcStoreGeneration(); !gen.empty()) {
            out["generation"] = gen;
        }
        return out;
    }
    if (command == "queue-jump") {
        if (const auto stale = queuePrecondition(args); !stale.empty()) return error(stale);
        const auto &queue = m_player->queue();
        int index = nj::getInt(args, "index", -1);
        if (nj::hasField(args, "occurrence")) {
            const auto occurrence = nj::getString(args, "occurrence");
            const auto row = std::ranges::find(queue, occurrence, &Track::queueOccurrenceId);
            if (nj::hasField(args, "index") || occurrence.empty() || row == queue.end())
                return error("Unknown or ambiguous queue occurrence");
            index = static_cast<int>(row - queue.begin());
        }
        if (index < 0 || index >= static_cast<int>(m_player->queue().size())) {
            return error(std::format("queue-jump needs \"index\" in 0..{}", static_cast<int>(m_player->queue().size()) - 1));
        }
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->playAt(index, true, false, /*explicitJump=*/true);
        return status();
    }
    if (command == "search") {
        if (m_runtimeIpcV2 != nullptr) {
            if (auto handled = m_runtimeIpcV2->dispatch(command, args, effectiveActor, effectiveCommandId)) {
                return *handled;
            }
        }
        const std::string text = muzaiten::native::trimUnicode(nj::getString(args, "query"));
        if (text.empty()) {
            return error("search needs a non-empty \"query\"");
        }
        const int limit = std::clamp(nj::getInt(args, "limit", 50), 1, 500);
        Json results = Json::array();
        if (m_selectedHistory) {
            if (!m_database->beginTransaction()) return error("Search snapshot is unavailable");
            const auto rollback = muzaiten::native::makeScopeGuard([this] { m_database->rollbackTransaction(); });
            try {
                const Search::SelectedSearchSource source(*m_database, m_selectedHistory->corePath());
                Search::SearchIndex index;
                index.append(source.read([] { return false; }));
                for (const auto &match : index.match(Search::SearchQuery::parse(text), false)) {
                    if (static_cast<int>(results.size()) == limit) break;
                    results.push_back(trackJson(Search::trackFromRecord(match.rec)));
                }
            } catch (const std::exception &) {
                return error("Core search is unavailable");
            }
        } else {
            for (const Track &track : m_database->searchTracksLike(text, limit)) results.push_back(trackJson(track));
        }
        return Json{{"results", std::move(results)}};
    }
    const auto portableTarget = [&]() -> std::pair<std::string, std::string> {
        std::pair<std::string, std::string> result;
        for (const char *key : {"recording", "file", "occurrence", "playlist"}) {
            if (!nj::hasField(args, key)) continue;
            if (!result.first.empty()) return {"ambiguous", {}};
            result = {std::string(key), nj::getString(args, key)};
        }
        return result;
    };
    if (command == "play-extension") {
        const MediaRef ref{nj::getString(args, "extension"), nj::getString(args, "item")};
        Track track;
        track.path = ref.toUri();
        if (track.path.empty()) return error("Invalid extension or item ID");
        const auto route = serviceRouting()->routeTrack(track);
        if (route.status != ServiceRouteResult::Status::Routed && route.status != ServiceRouteResult::Status::ConnectionsLoading)
            return error(route.message.empty() ? "Extension playback is unavailable" : route.message);
        return submitQueueTracks({track}, QueuePlacement::Append, true, 0, effectiveActor);
    }
    if (command == "play-file" || command == "enqueue") {
        if (const auto stale = queuePrecondition(args); !stale.empty()) return error(stale);
        const bool enqueue = command == "enqueue";
        PlayIntent playIntent = PlayIntent::Default;
        if (const Json *placementVal = nj::findField(args, "placement")) {
            if (!placementVal->is_string()) {
                return error("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
            }
            const auto parsed = parsePlayIntent(nj::getStringOr(*placementVal));
            if (!parsed) {
                return error("placement must be \"default\", \"append\", or \"replace\"",
                             "invalid-request");
            }
            playIntent = *parsed;
        }
        const auto [kind, id] = portableTarget();
        std::vector<Track> tracks;
        if (!kind.empty()) {
            if (nj::hasField(args, "path") || nj::hasField(args, "paths"))
                return error("Use one portable target or local paths");
            if (!enqueue && m_selectedHistory && kind == "occurrence")
                return dispatchIpcCommand("queue-jump", args, effectiveActor, effectiveCommandId);
            tracks = portableTracks(kind, id);
            if (tracks.empty()) return error("Portable playback target is unavailable");
        } else {
            std::vector<std::string> requestedPaths;
            if (enqueue) {
                const auto paths = nj::getArrayOrEmpty(args, "paths");
                if (paths.empty()) return error("enqueue needs a non-empty paths array");
                requestedPaths.reserve(static_cast<std::ptrdiff_t>(paths.size()));
                for (const auto &path : paths) requestedPaths.push_back(nj::getStringOr(path));
            } else {
                requestedPaths.push_back(nj::getString(args, "path"));
            }
            const auto sources = radioSources();
            if (m_selectedHistory) {
                std::vector<std::optional<Track>> resolved(requestedPaths.size());
                std::vector<std::ptrdiff_t> unmanagedIndices;
                std::vector<std::string> unmanagedPaths;
                for (std::ptrdiff_t i = 0; i < static_cast<std::ptrdiff_t>(requestedPaths.size()); ++i) {
                    const std::string &input = requestedPaths.at(i);
                    const std::string inputStd = input;
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.empty()) {
                        resolved[i] = std::move(track);
                    } else if (!inputStd.empty() && TrackJson::publicPath(inputStd) == inputStd && !isExtensionMedia(inputStd)) {
                        unmanagedIndices.push_back(i);
                        unmanagedPaths.push_back(input);
                    }
                }
                if (!unmanagedPaths.empty()) {
                    auto ipcCancel = std::make_shared<std::atomic_bool>(false);
                    auto deferred = m_ipc->deferReply([ipcCancel] {
                        ipcCancel->store(true, std::memory_order_release);
                    });
                    if (!deferred) return error("Deferred IPC reply is unavailable");
                    const bool next = enqueue && nj::getBool(args, "next");
                    const bool play = nj::getBool(args, "play") && enqueue;
                    const bool hasExpectedRevision = nj::hasField(args, "revision");
                    const std::int64_t expectedRevision = nj::getInt64(args, "revision", -1);
                    const std::ptrdiff_t requestedCount = requestedPaths.size();
                    admitLocalFiles(m_alive.token(), std::move(unmanagedPaths),
                        [this, ipcCancel, deferred = std::move(deferred), error, enqueue, next, play, playIntent,
                         effectiveActor, hasExpectedRevision, expectedRevision, requestedCount,
                         resolved = std::move(resolved),
                         unmanagedIndices = std::move(unmanagedIndices)](LocalFileAdmissionResult admitted) mutable {
                            if (ipcCancel->load(std::memory_order_acquire)) return;
                            if (m_shutdownStarted) {
                                deferred(error("Runtime is shutting down"));
                                return;
                            }
                            if (hasExpectedRevision && (expectedRevision < 0
                                || static_cast<std::uint64_t>(expectedRevision) != m_player->queueRevision())) {
                                deferred(error("Queue revision is stale or invalid"));
                                return;
                            }
                            std::string firstError = admitted.error;
                            for (std::ptrdiff_t k = 0; k < static_cast<std::ptrdiff_t>(unmanagedIndices.size()) && k < static_cast<std::ptrdiff_t>(admitted.items.size()); ++k) {
                                if (admitted.items[k].track) {
                                    resolved[unmanagedIndices[k]] = std::move(*admitted.items[k].track);
                                } else if (firstError.empty() && !admitted.items[k].error.empty()) {
                                    firstError = admitted.items[k].error;
                                }
                            }
                            std::vector<Track> merged;
                            merged.reserve(resolved.size());
                            for (auto &slot : resolved) {
                                if (slot && !slot->path.empty()) merged.push_back(std::move(*slot));
                            }
                            if (merged.empty()) {
                                deferred(error(LocalFileError::formatPlaybackError(requestedCount, firstError)));
                                return;
                            }
                            QueuePlacement placement = QueuePlacement::Append;
                            if (!enqueue) {
                                placement = resolvePlayPlacement(PlayItemClass::Item, playIntent, merged.size() == 1);
                            } else if (next) {
                                placement = QueuePlacement::Next;
                            } else if (play) {
                                placement = resolvePlayPlacement(PlayItemClass::Item, playIntent, merged.size() == 1);
                            }
                            auto reply = submitQueueTracks(merged, placement, play || !enqueue, 0, effectiveActor);
                            if (enqueue) reply["enqueued"] = static_cast<int>(merged.size());
                            deferred(reply);
                        }, [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
                    return Json::object();
                }
                for (auto &slot : resolved) {
                    if (slot && !slot->path.empty()) tracks.push_back(std::move(*slot));
                }
            } else {
                for (const std::string &input : requestedPaths) {
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.empty()) tracks.push_back(std::move(track));
                }
            }
            if (tracks.empty()) {
                std::string reason;
                if (!m_selectedHistory) {
                    const auto enabledRoots = m_database
                        ? LocalCatalogue::configuredLocalRoots(*m_database, {})
                        : std::optional<std::vector<std::string>>{};
                    for (const std::string &input : requestedPaths) {
                        reason = LocalFileError::probePathReason(input, enabledRoots);
                        if (!reason.empty()) break;
                    }
                }
                return error(LocalFileError::formatPlaybackError(requestedPaths.size(), reason));
            }
        }
        if (tracks.empty()) {
            return error(LocalFileError::formatPlaybackError(1, {}));
        }
        const bool next = enqueue && nj::getBool(args, "next");
        const bool play = nj::getBool(args, "play") && enqueue;
        const bool isPortablePlaylist = kind == "playlist";
        QueuePlacement placement = QueuePlacement::Append;
        if (!enqueue) {
            const auto itemClass = isPortablePlaylist ? PlayItemClass::Collection : PlayItemClass::Item;
            placement = resolvePlayPlacement(itemClass, playIntent,
                                             tracks.size() == 1 && itemClass == PlayItemClass::Item);
        } else if (next) {
            placement = QueuePlacement::Next;
        } else if (play) {
            const auto itemClass = isPortablePlaylist ? PlayItemClass::Collection : PlayItemClass::Item;
            placement = resolvePlayPlacement(itemClass, playIntent,
                                             tracks.size() == 1 && itemClass == PlayItemClass::Item);
        }
        auto reply = submitQueueTracks(tracks, placement, play || !enqueue, 0, effectiveActor);
        if (enqueue) reply["enqueued"] = static_cast<int>(tracks.size());
        return reply;
    }
    if (command == "rate" || command == "prefer") {
        if (const auto stale = queuePrecondition(args); !stale.empty()) return error(stale);
        const bool prefer = command == "prefer";
        const auto preference = nj::getString(args, "preference");
        if (prefer && preference != "like" && preference != "dislike"
            && preference != "clear") return error("prefer needs like, dislike, or clear");
        const auto [kind, id] = portableTarget();
        if (!m_selectedHistory && (prefer || !kind.empty()))
            return error("Portable annotations require a Core generation");
        int rating = -1;
        if (!prefer && !nj::getBool(args, "clear")) {
            rating = nj::hasField(args, "rating")
                ? nj::getInt(args, "rating", -1)
                : nj::getInt(args, "rating0To100", -1);
            if (rating < 0 || rating > 100) return error("rate needs a rating in 0..100 or clear");
        }
        Track rated;
        std::string recording;
        if (kind.empty()) {
            const std::string pathArg = nj::getString(args, "path");
            const std::string pathArgStd = pathArg;
            const std::string connArg = muzaiten::native::trimUnicode(nj::getString(args, "extension_connection_id"));
            const std::string connArgStd = connArg;
            if (!pathArg.empty()) {
                if (isExtensionMedia(pathArgStd)) {
                    const auto sameExtensionUri = [](const std::string &a, const std::string &b) -> bool {
                        if (a == b) return true;
                        const auto ra = MediaRef::fromUri(a);
                        const auto rb = MediaRef::fromUri(b);
                        return ra && rb && ra->extensionId == rb->extensionId && ra->item == rb->item;
                    };
                    std::vector<Track> candidates;
                    std::vector<Track> publicRouteCandidates;
                    const auto consider = [&](const Track &cand, bool allowPublicOnRoute) {
                        if (cand.path.empty() || !sameExtensionUri(cand.path, pathArgStd)) return;
                        if (!connArgStd.empty()) {
                            if (cand.extensionConnectionId == connArgStd) {
                                candidates.push_back(cand);
                            } else if (allowPublicOnRoute && cand.extensionConnectionId.empty()) {
                                publicRouteCandidates.push_back(cand);
                            }
                            return;
                        }
                        candidates.push_back(cand);
                    };
                    if (m_player != nullptr) {
                        consider(m_player->currentTrack(), false);
                        for (const Track &queued : m_player->queue()) {
                            consider(queued, false);
                        }
                    }
                    if (m_runtimeIpcV2 != nullptr) {
                        for (const Track &cached : m_runtimeIpcV2->findCachedExtensionTracks(pathArg, connArg)) {
                            consider(cached, true);
                        }
                    }
                    if (candidates.empty() && !publicRouteCandidates.empty()) {
                        candidates = std::move(publicRouteCandidates);
                    }
                    if (candidates.empty()) {
                        return error("Unknown track path to annotate", "not-found");
                    }
                    if (connArg.empty() && candidates.size() > 1) {
                        const auto routing = serviceRouting();
                        std::unordered_set<std::string> owners;
                        for (const Track &cand : candidates) {
                            std::string owner;
                            if (const auto key = extensionTrackOwnerKey(cand, routing.get()); key && key->valid()) {
                                owner = key->isPublic()
                                    ? "public"
                                    : std::format("acct:{}", key->account);
                            } else if (!cand.extensionConnectionId.empty()) {
                                owner = std::format("conn:{}", cand.extensionConnectionId);
                            } else if (cand.extensionListing && cand.extensionListing->accountScoped
                                       && !cand.extensionListing->ownerAccount.empty()) {
                                owner = std::format("owner:{}", cand.extensionListing->ownerAccount);
                            } else {
                                owner = "default";
                            }
                            owners.insert(owner);
                        }
                        if (owners.size() > 1) {
                            return error("Ambiguous extension track across multiple accounts; specify extension_connection_id",
                                         "ambiguous");
                        }
                    }
                    rated = std::move(candidates.front());
                } else {
                    const auto sources = radioSources();
                    rated = ipcPathTrack(sources, pathArg);
                    if (rated.path.empty() && m_player != nullptr) {
                        const Track cur = m_player->currentTrack();
                        if (cur.path == pathArgStd) {
                            rated = cur;
                        } else {
                            for (const Track &queued : m_player->queue()) {
                                if (queued.path == pathArgStd) {
                                    rated = queued;
                                    break;
                                }
                            }
                        }
                    }
                    if (rated.path.empty() && !m_selectedHistory && m_database != nullptr) {
                        rated = m_database->trackForPath(cleanPath(pathArg));
                    }
                    if (rated.path.empty()) {
                        return error("Unknown track path to annotate", "not-found");
                    }
                }
                if (rated.hasServiceSource() && !rated.localCatalogue) {
                    std::vector<Track> batch{std::move(rated)};
                    hydrateExtensionTracks(batch);
                    rated = std::move(batch.front());
                }
            } else {
                rated = m_player->currentTrack();
                if (rated.path.empty()) return error("No current track to annotate");
                if (!connArgStd.empty() && rated.extensionConnectionId != connArgStd) {
                    return error("Unknown track path to annotate", "not-found");
                }
            }
        } else if (kind == "recording" && !id.empty() && id.size() <= 128) {
            recording = id;
        } else if (kind == "file" || kind == "occurrence") {
            const auto tracks = portableTracks(kind, id);
            if (tracks.empty()) return error("Unknown portable annotation target");
            rated = tracks.front();
        } else {
            return error("Invalid portable annotation target");
        }
        if (m_selectedHistory) {
            auto reply = m_ipc->deferReply();
            if (!reply) return error("Deferred IPC reply is unavailable");
            const auto revision = nj::getInt64(args, "revision", -1);
            const auto queueRevision = revision >= 0
                ? std::optional(m_player->queueRevisionFence(static_cast<std::uint64_t>(revision)))
                : std::nullopt;
            editPortableAnnotation(rated, recording, prefer ? preference : std::string(), rating,
                [reply = std::move(reply)](Json outcome) { if (reply) reply(outcome); }, queueRevision);
            return Json::object();
        }
        const auto oldRating = m_database->trackRatingSnapshot(rated.path);
        // One transaction: a rating counts only together with its pending file
        // write, and a cleared one only once that write is gone.
        if (!m_database->beginImmediateTransaction()) {
            return error(std::format("rate failed: {}", m_database->lastError()));
        }
        const bool saved = rating >= 0
            ? m_database->setUserTrackRating(rated.path, rating)
                && m_database->setPendingTrackRatingWrite(rated.path, rating, "pending")
            : m_database->clearUserTrackRating(rated.path)
                && m_database->clearPendingTrackRatingWrite(rated.path);
        if (!saved || !m_database->commitTransaction()) {
            const std::string reason = m_database->lastError();
            m_database->rollbackTransaction();
            return error(std::format("rate failed: {}", reason));
        }
        Track eventTrack = rated;
        if (eventTrack.musicBrainz.recordingId.empty()) {
            eventTrack.musicBrainz.recordingId = oldRating.mbRecordingId;
        }
        recordRatingEvent(eventTrack,
                          oldRating.hasUserRating,
                          oldRating.userRating0To100,
                          oldRating.effectiveRating0To100,
                          rating,
                          "ipc");
        m_player->updateTrackRating(rated.path, rating >= 0 ? rating : rated.rating0To100, rating >= 0);
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyRatingChanged(rated.path, rating >= 0 ? rating : rated.rating0To100);
        }
        return status();
    }
    if (command == "scrobble-backfill") {
        const std::string service = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "service")));
        if (service == "cancel") {
            cancelBackfill();
            return Json{{"backfill", "cancel-requested"}};
        }
        if (service == "reset") {
            const std::string target = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "target")));
            const std::string result = resetBackfill(target);
            if (result == "unknown-service") {
                return error("scrobble-backfill reset needs a service: listenbrainz or lastfm");
            }
            if (result == "already-running") {
                return error("cannot reset while a backfill is running; cancel it first");
            }
            if (result == "history-unavailable") {
                return error("listen history store is unavailable");
            }
            return Json{{"backfill", result}, {"service", target}};
        }
        if (service == "status") {
            const BackfillStatus current = backfillStatus();
            return Json{
                {"service", current.service},
                {"running", current.running},
                {"processed", current.processed},
                {"inserted", current.inserted},
                {"reachedTs", static_cast<double>(current.reachedTs)},
                {"totalListens", static_cast<double>(current.totalListens)},
                {"message", current.lastMessage},
            };
        }
        const std::string result = startBackfill(service);
        if (result == "unknown-service") {
            return error("scrobble-backfill needs \"service\": \"listenbrainz\", \"lastfm\", \"status\", or \"cancel\"");
        }
        return Json{{"backfill", result}, {"service", service}};
    }
    const auto cancelDeferredRadio = [this](std::uint64_t preparationId) {
        cancelRadioStartPreparation(preparationId);
    };
    if (command == "start-taste-radio") {
        const std::string name = nj::getString(args, "name");
        if (!TasteProfiles::validName(name)) {
            return error("start-taste-radio needs a local seed name.");
        }
        int timeoutMs = 0;
        std::string timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        const std::string unavailable = "unavailable-taste-seed";
        DeferredRadioReply reply(m_loop, m_alive.token(), m_ipc, "radio", unavailable,
                                 cancelDeferredRadio, timeoutMs, &m_activeDeferredRadioDeadlines);
        if (reply.refusedDeferral()) {
            return error("Too many pending deferred replies on this connection",
                         "client-backpressure");
        }
        switch (startTasteRadio(name, reply.hooks())) {
        case TasteRadioStart::Started:
            return reply.accepted(m_radioStartPreparationId);
        case TasteRadioStart::TooLarge:
            return reply.refused("taste-seed-too-large");
        case TasteRadioStart::Unavailable:
            break;
        }
        return reply.refused(unavailable);
    }
    if (command == "start-radio") {
        if (const auto stale = queuePrecondition(args); !stale.empty()) return error(stale);
        const auto [kind, id] = portableTarget();
        std::string path;
        if (kind.empty()) {
            const auto input = nj::getString(args, "path");
            const std::string inputStd = input;
            if (!inputStd.empty() && TrackJson::publicPath(inputStd) == inputStd && !isExtensionMedia(inputStd))
                path = absoluteFilePath(input);
        } else if (!nj::hasField(args, "path") && (kind == "file" || kind == "recording")) {
            const auto tracks = portableTracks(kind, id);
            if (!tracks.empty()) path = tracks.front().path;
        }
        if (path.empty()) return error("start-radio needs a library path or playable portable key");
        const bool started = startRadio(path);
        return Json{{"radio", started ? "started" : "unknown-track"}};
    }
    if (command == "start-artist-radio") {
        const std::string artist = muzaiten::native::trimUnicode(nj::getString(args, "artist"));
        if (artist.empty()) {
            return error("start-artist-radio needs an \"artist\"");
        }
        int timeoutMs = 0;
        std::string timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        DeferredRadioReply reply(m_loop, m_alive.token(), m_ipc, "radio", "unknown-artist",
                                 cancelDeferredRadio, timeoutMs, &m_activeDeferredRadioDeadlines);
        if (reply.refusedDeferral()) {
            return error("Too many pending deferred replies on this connection",
                         "client-backpressure");
        }
        return startArtistRadio(artist, reply.hooks())
            ? reply.accepted(m_radioStartPreparationId)
            : reply.refused("unknown-artist");
    }
    if (command == "start-mix") {
        const std::string mode = muzaiten::native::toLowerAscii(muzaiten::native::trimUnicode(nj::getString(args, "mode")));
        if (!RadioMix::modeFromString(mode)) {
            return Json{{"mix", "unknown-mode"}};
        }
        int timeoutMs = 0;
        std::string timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        DeferredRadioReply reply(m_loop, m_alive.token(), m_ipc, "mix", "empty-pool",
                                 cancelDeferredRadio, timeoutMs, &m_activeDeferredRadioDeadlines);
        if (reply.refusedDeferral()) {
            return error("Too many pending deferred replies on this connection",
                         "client-backpressure");
        }
        return startMix(mode, reply.hooks())
            ? reply.accepted(m_radioStartPreparationId)
            : reply.refused("empty-pool");
    }
    if (command == "radio-reasons") {
        Json picks = Json::array();
        if (m_radioSession) {
            std::unordered_map<std::string, const Track *> queuedTracks;
            std::unordered_set<std::string> repeatedPaths;
            for (const Track &track : m_player->queue()) {
                if (track.path.empty()) continue;
                if (queuedTracks.contains(track.path)) repeatedPaths.insert(track.path);
                else queuedTracks.emplace(track.path, &track);
            }
            for (const RadioSession::PickReason &reason : m_radioSession->pickReasons()) {
                Json pick{
                    {"path", TrackJson::publicPath(reason.path)},
                    {"components", reasonComponentsJson(reason.components)},
                    {"sentence", ReasonText::sentence(reason.components)},
                    {"breakdown", ReasonText::breakdown(reason.components)},
                };
                if (const auto it = queuedTracks.find(reason.path); it != queuedTracks.end()) {
                    const auto display = trackJson(*it->second);
                    auto keys = nj::getObjectOrEmpty(display, "portable");
                    if (repeatedPaths.contains(reason.path)) keys.erase("occurrence_id");
                    if (!keys.empty()) pick["portable"] = std::move(keys);
                    if (const Json *artistVal = nj::findField(display, "artist")) pick["artist"] = *artistVal;
                    if (const Json *titleVal = nj::findField(display, "title")) pick["title"] = *titleVal;
                }
                picks.push_back(std::move(pick));
            }
        }
        return Json{
            {"active", static_cast<bool>(m_radioSession)},
            {"kind", m_radioSessionKind},
            {"picks", std::move(picks)},
        };
    }
    if (command == "stop-radio") {
        stopRadio();
        return Json{{"radio", "stopped"}};
    }
    if (m_runtimeIpcV2 != nullptr) {
        if (auto handled = m_runtimeIpcV2->dispatch(command, args, effectiveActor, effectiveCommandId)) {
            return *handled;
        }
    }
    return error(std::format("unknown command \"{}\"", command));
}

