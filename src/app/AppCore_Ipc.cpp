#include "app/AppCoreInternal.h"

namespace {

using namespace muzaiten::app_core_detail;
using muzaiten::native::Json;
namespace jsonqt = muzaiten::jsonqt;

constexpr int kDefaultDeferredRadioTimeoutMs = 30000;
constexpr int kMaxDeferredRadioTimeoutMs = 300000;

bool parseDeferredRadioTimeoutMs(const Json &args, int *outMs, QString *outError)
{
    const Json *value = jsonqt::findField(args, "timeout_ms");
    if (!value) {
        *outMs = kDefaultDeferredRadioTimeoutMs;
        return true;
    }
    if (!value->is_number()) {
        *outError = QStringLiteral("timeout_ms must be a positive number");
        return false;
    }
    const double ms = value->get<double>();
    if (!std::isfinite(ms) || ms <= 0.0) {
        *outError = QStringLiteral("timeout_ms must be a positive number");
        return false;
    }
    if (ms > static_cast<double>(kMaxDeferredRadioTimeoutMs)) {
        *outError = QStringLiteral("timeout_ms must not exceed %1 ms").arg(kMaxDeferredRadioTimeoutMs);
        return false;
    }
    *outMs = std::max(1, static_cast<int>(std::ceil(ms)));
    return true;
}

// The IPC answer to an artist, mix or taste-seed radio start. Inside an IPC
// request the answer waits for the start's outcome ("started", the given
// unavailable word, or "canceled" when a later start, Stop, client disconnect,
// or server deadline ended it); a direct call is answered "started" as soon as
// the start is accepted.
class DeferredRadioReply {
public:
    DeferredRadioReply(muzaiten::native::EventLoop *loop, muzaiten::native::AliveToken ownerAlive,
                       IpcServer *ipc, QString key, QString unavailable,
                       std::function<void(quint64)> cancelPreparation,
                       int deadlineMs = kDefaultDeferredRadioTimeoutMs,
                       std::function<Json(Json)> finalizeReply = {},
                       std::unordered_map<quint64, int> *activeDeadlines = nullptr)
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
        state->finalizeReply = std::move(finalizeReply);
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
            if (state->replied || state->disconnected || state->timedOut) {
                return;
            }
            state->replied = true;
            QString word = QStringLiteral("started");
            if (outcome == AppCore::RadioStartOutcome::Unavailable) {
                word = state->unavailable;
            } else if (outcome == AppCore::RadioStartOutcome::Canceled) {
                word = QStringLiteral("canceled");
            }
            state->deliver(Json{{jsonqt::jstr(state->key), jsonqt::jstr(word)}});
        };
        return hooks;
    }

    Json accepted(quint64 preparationId) const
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
                        const qint64 remaining = state->deadline.remainingTimeMs();
                        state->timer->start(static_cast<int>(std::clamp<qint64>(remaining, 1, kMaxDeferredRadioTimeoutMs)));
                    }
                });
                const qint64 remaining = m_state->deadline.remainingTimeMs();
                const int intervalMs = static_cast<int>(std::clamp<qint64>(remaining, 0, kMaxDeferredRadioTimeoutMs));
                m_state->timer->start(intervalMs);
                if (m_state->activeDeadlines != nullptr) {
                    (*m_state->activeDeadlines)[preparationId] = m_deadlineMs;
                }
            }
            return Json::object();
        }
        return Json{{jsonqt::jstr(m_key), "started"}};
    }

    Json refused(const QString &word) const
    {
        const Json payload{{jsonqt::jstr(m_key), jsonqt::jstr(word)}};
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
        quint64 requester = 0;
        IpcServer::Reply reply;
        std::unique_ptr<muzaiten::native::NativeTimer> timer;
        muzaiten::native::Deadline deadline;
        std::function<void(quint64)> cancelPreparation;
        std::function<Json(Json)> finalizeReply;
        std::unordered_map<quint64, int> *activeDeadlines = nullptr;
        QString key;
        QString unavailable;
        quint64 preparationId = 0;
        bool committed = false;
        bool disconnected = false;
        bool timedOut = false;
        bool replied = false;

        void deliver(Json payload)
        {
            if (finalizeReply) {
                payload = finalizeReply(std::move(payload));
            }
            reply(payload);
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
    QString m_key;
    int m_deadlineMs = kDefaultDeferredRadioTimeoutMs;
    bool m_refused = false;
};

// Radio settings defaults/limits (plans/music-recommendation-plan.md, "Batch
// radio queue"). batchSize == 1 must reproduce the pre-batch, pure-JIT

// A sync row identifies a live occurrence. Its display fields cannot reconstruct
// the private catalogue, service routing or queue data needed for playback.
bool resolveQueueOccurrences(const Json &rows, const std::vector<Track> &queue, QVector<Track> &out)
{
    if (!rows.is_array()) return false;
    std::unordered_map<std::string, const Track *> remaining;
    remaining.reserve(queue.size());
    for (const Track &track : queue) {
        if (!track.queueOccurrenceId.empty()) remaining.emplace(track.queueOccurrenceId, &track);
    }
    out.reserve(static_cast<qsizetype>(rows.size()));
    for (const auto &requested : rows) {
        if (!requested.is_object()) return false;
        const std::string occId = jsonqt::qstr(requested, "occurrence_id").toStdString();
        const auto it = remaining.find(occId);
        if (it == remaining.end()) return false;
        const Track *track = it->second;
        remaining.erase(it);
        if (!track || track->path.empty() || jsonqt::qstr(requested, "path").toStdString() != track->path)
            return false;
        const auto live = trackJson(*track);
        for (const char *key : {"portable", "source_file", "source_version", "source_album",
                                "source_track", "extension_connection_id", "extension_id"}) {
            if (const Json *reqVal = jsonqt::findField(requested, key)) {
                const Json *liveVal = jsonqt::findField(live, key);
                if (!liveVal || *reqVal != *liveVal) return false;
            }
        }
        out.append(*track);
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

QString AppCore::ipcStoreGeneration() const
{
    if (m_selectedHistory) {
        return QString::fromStdString(m_selectedHistory->corePath().generationId().text());
    }
    return m_ipcStoreGeneration;
}

void AppCore::setIpcStoreGeneration(QString generation)
{
    m_ipcStoreGeneration = std::move(generation);
}

void AppCore::bumpIpcIncarnation()
{
    ++m_ipcIncarnation;
    m_ipcDedupWindows.clear();
    m_ipcDedupActorLru.clear();
    m_ipcDedupGlobalEntries.clear();
    m_ipcDedupTotalBytes = 0;
}

void AppCore::setIpcClock(std::function<qint64()> clock)
{
    m_ipcClock = std::move(clock);
}

void AppCore::setIpcDedupPolicy(qint64 windowMs, int maxEntriesPerActor)
{
    m_ipcDedupWindowMs = windowMs;
    m_ipcDedupMaxEntries = std::max(1, maxEntriesPerActor);
}

void AppCore::setIpcDedupBounds(int maxActors, qsizetype maxTotalBytes)
{
    m_ipcDedupMaxActors = std::max(1, maxActors);
    m_ipcDedupMaxTotalBytes = std::max<qsizetype>(1024, maxTotalBytes);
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

void AppCore::evictIpcDedupEntry(const QString &dedupKey, quint64 commandId, bool updateFloor)
{
    auto windowIt = m_ipcDedupWindows.find(dedupKey);
    if (windowIt == m_ipcDedupWindows.end()) {
        return;
    }
    auto entryIt = windowIt->entries.find(commandId);
    if (entryIt == windowIt->entries.end()) {
        return;
    }
    m_ipcDedupGlobalEntries.erase(entryIt->globalIt);
    const qsizetype bytes = entryIt->estimatedBytes;
    windowIt->totalBytes = std::max<qsizetype>(0, windowIt->totalBytes - bytes);
    m_ipcDedupTotalBytes = std::max<qsizetype>(0, m_ipcDedupTotalBytes - bytes);
    if (updateFloor) {
        windowIt->evictedFloorId = std::max(windowIt->evictedFloorId, commandId);
    }
    windowIt->entries.erase(entryIt);
    while (!windowIt->order.empty() && !windowIt->entries.contains(windowIt->order.front())) {
        windowIt->order.pop_front();
    }
}

void AppCore::sweepExpiredIpcDedupEntries(qint64 nowMs)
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
    const QString victimKey = m_ipcDedupActorLru.back();
    m_ipcDedupActorLru.pop_back();
    auto victimIt = m_ipcDedupWindows.find(victimKey);
    if (victimIt == m_ipcDedupWindows.end()) {
        return;
    }
    for (auto it = victimIt->entries.begin(); it != victimIt->entries.end(); ++it) {
        m_ipcDedupGlobalEntries.erase(it->globalIt);
    }
    m_ipcDedupTotalBytes = std::max<qsizetype>(0, m_ipcDedupTotalBytes - victimIt->totalBytes);
    m_ipcDedupWindows.erase(victimIt);
}

void AppCore::enforceIpcDedupBounds(qsizetype incomingBytes)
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

qint64 AppCore::ipcNowMs() const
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
        allowedTiers.push_back(jsonqt::jstr(muzaiten::accessTierName(tier)));
    }
    return Json{
        {"request_id", static_cast<int64_t>(active->requestId)},
        {"kind", "dsd-takeover"},
        {"device_label", jsonqt::jstr(active->deviceLabel)},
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
    if (replies.isEmpty()) return;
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
                if (jsonqt::qstr(row, "phase") == QLatin1String("runtime_ready")) {
                    startupComplete = jsonqt::boolField(row, "ok");
                    break;
                }
            }
        }
    }
    const std::string stateDir = !m_ipcStateDir.isEmpty()
        ? m_ipcStateDir.toStdString()
        : AppPaths::stateDir(m_stores.profile(), false);
    return Json{
        {"protocol_version", RuntimeIpcV2::kProtocolVersion},
        {"multiplexed_requests", true},
        {"v2_capabilities", RuntimeIpcV2::v2Capabilities()},
        {"pid", static_cast<int64_t>(::getpid())},
        {"headless", isHeadlessRuntime()},
        {"version", std::string(muzaiten::buildVersion)},
        {"profile", IpcSocket::profileId(stateDir)},
        {"generation", jsonqt::jstr(ipcStoreGeneration())},
        {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
        {"startup_complete", startupComplete},
        {"runtime_socket", m_ipc ? m_ipc->serverPath() : std::string{}},
        {"connected_clients", m_ipc ? m_ipc->connectedClientCount() : 0},
        {"queue_total_count", m_player ? static_cast<int>(m_player->queue().size()) : 0},
    };
}

QHash<QString, QString> AppCore::corePreferencesForTracks(const std::vector<Track> &tracks, int offset, int end) const
{
    using namespace muzaiten::domain;
    QHash<QString, QString> out;
    if (!m_selectedHistory || tracks.empty()) return out;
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

    const auto core = CoreStore::open(m_selectedHistory->corePath());
    if (!core) return out;
    const auto install = core->installation();
    if (!install || install->listener.empty()) return out;
    const auto prefs = core->activePreferences(install->listener, subjects);
    if (!prefs || prefs->size() != subjects.size()) return out;

    for (std::size_t s = 0; s < subjects.size(); ++s) {
        const auto &pref = prefs->at(s);
        if (pref.state == PersonalState::Unobserved) continue;
        QString value = QStringLiteral("clear");
        if (pref.state == PersonalState::Set && pref.value) {
            value = *pref.value == Preference::Like
                ? QStringLiteral("like")
                : QStringLiteral("dislike");
        }
        for (const std::string &path : subjectPaths[subjects[s]]) {
            out.insert(QString::fromStdString(path), value);
        }
    }
    return out;
}

Json AppCore::ipcQueueArray() const
{
    Json tracks = Json::array();
    if (!m_player) return tracks;
    const auto &queue = m_player->queue();
    const QHash<QString, QString> prefs = corePreferencesForTracks(queue);
    RuntimeIpcV2::TrackJsonContext ctx;
    ctx.radioPickPaths = &m_radioPickPaths;
    ctx.preferences = prefs.isEmpty() ? nullptr : &prefs;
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
    const bool hasOffset = jsonqt::hasField(args, "offset");
    const bool hasLimit = jsonqt::hasField(args, "limit");
    const bool aroundCurrent = jsonqt::boolField(args, "around_current", false);
    const bool sliced = defaultSliced || hasOffset || hasLimit || aroundCurrent;

    spec.totalCount = total;
    spec.sliced = sliced;

    if (!sliced) {
        spec.offset = 0;
        spec.limit = 0;
        spec.hasMore = false;
        return ipcQueueArray();
    }

    const qint64 rawLimit = hasLimit
        ? jsonqt::int64Field(args, "limit", kDefaultSliceLimit)
        : kDefaultSliceLimit;
    const int limit = static_cast<int>(std::clamp<qint64>(rawLimit, 0, kMaxSliceLimit));

    int offset = 0;
    if (aroundCurrent) {
        const int current = m_player ? m_player->queueIndex() : -1;
        const int anchor = (current >= 0 && current < total) ? current : 0;
        const int maxStart = std::max(0, total - limit);
        offset = std::clamp(anchor - (limit / 2), 0, maxStart);
    } else {
        const qint64 rawOffset = jsonqt::int64Field(args, "offset", 0);
        offset = static_cast<int>(std::clamp<qint64>(rawOffset, 0, total));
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
    const QHash<QString, QString> prefs = corePreferencesForTracks(queue, offset, end);
    RuntimeIpcV2::TrackJsonContext ctx;
    ctx.radioPickPaths = &m_radioPickPaths;
    ctx.preferences = prefs.isEmpty() ? nullptr : &prefs;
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

void AppCore::publishIpcCoveringDelta(const QString &domain, const QStringList &changedKeys,
                                      const QString &actorId, quint64 commandId)
{
    if (!m_ipc) return;
    Json delta{
        {"type", "delta"},
        {"domain", jsonqt::jstr(domain)},
        {"revision", static_cast<int64_t>(m_ipcEffectWatermark)},
        {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
        {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
        {"queue_size", static_cast<int>(m_player ? m_player->queue().size() : 0)},
        {"queue_index", m_player ? m_player->queueIndex() : -1},
        {"current_occurrence_id", m_player ? m_player->currentOccurrenceId() : std::string{}},
        {"changed_keys", jsonqt::toJsonStringArray(changedKeys)},
        {"status", ipcStatus()},
    };
    if (!actorId.isEmpty()) delta["actor_id"] = jsonqt::jstr(actorId);
    if (commandId != 0) delta["command_id"] = static_cast<int64_t>(commandId);
    m_ipc->publishEvent(domain.toStdString(), m_ipcEffectWatermark, delta);
}

void AppCore::publishIpcMilestone(const QString &stage, quint64 commandId, const QString &actorId,
                                  quint64 watermark, const QString &playInstanceId,
                                  const QString &supersededBy, quint64 supersededByCommandId,
                                  const QString &reportingSessionId,
                                  const QString &errorCode, const QString &errorMessage)
{
    if (!m_ipc) return;
    Json milestone{
        {"type", "milestone"},
        {"domain", "milestones"},
        {"stage", jsonqt::jstr(stage)},
        {"effect_watermark", static_cast<int64_t>(watermark)},
        {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
        {"actor_id", jsonqt::jstr(actorId)},
    };
    if (commandId != 0) milestone["command_id"] = static_cast<int64_t>(commandId);
    if (!playInstanceId.isEmpty()) milestone["play_instance_id"] = jsonqt::jstr(playInstanceId);
    if (!supersededBy.isEmpty()) milestone["superseded_by_play_instance_id"] = jsonqt::jstr(supersededBy);
    if (supersededByCommandId != 0) milestone["superseded_by_command_id"] = static_cast<int64_t>(supersededByCommandId);
    if (!reportingSessionId.isEmpty()) milestone["reporting_session_id"] = jsonqt::jstr(reportingSessionId);
    if (!errorCode.isEmpty()) milestone["error_code"] = jsonqt::jstr(errorCode);
    if (!errorMessage.isEmpty()) milestone["error"] = jsonqt::jstr(errorMessage);
    m_ipc->publishEvent("milestones", watermark, milestone);
}

Json AppCore::ipcDiagnosticStatus() const
{
    Json ipcDiag = m_ipc ? m_ipc->diagnosticsJson(m_ipcEffectWatermark) : Json::object();
    Json pins = jsonqt::fieldArray(ipcDiag, "external_pins");
    if (const auto transfer = m_portableActive.lock()) {
        pins.push_back(Json{
            {"pin_id", "portable-transfer-staging"},
            {"owner", "portable-ipc"},
            {"reason", "Active portable bundle staging directory"},
            {"base_generation", jsonqt::jstr(ipcStoreGeneration())},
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
    const QString gen = ipcStoreGeneration();
    if (!gen.isEmpty()) {
        out["generation"] = jsonqt::jstr(gen);
    }
    if (m_extensions != nullptr) {
        out["extensions"] = m_extensions->handleIpc(QStringLiteral("extensions-status"), Json::object());
    }
    return muzaiten::SecretRedactor::global().redactJson(out);
}

bool AppCore::setupIpcHandler()
{
    m_ipc->setHandler([this](const std::string &command, const Json &args) {
        return handleIpcCommand(QString::fromStdString(command), args);
    });
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->wireSignals();
    }
    if (!m_ipcWired && m_player != nullptr) {
        m_ipcWired = true;
        const auto alive = m_alive.token();
        m_nativeConns.push_back(m_player->playInstanceChanged.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId, muzaiten::PlayInstanceState piState, const std::string &) {
                const QString qId = QString::fromStdString(playInstanceId);
                if (m_inIpcCommand && !qId.isEmpty()
                    && (piState == muzaiten::PlayInstanceState::Pending
                        || piState == muzaiten::PlayInstanceState::Audible)
                    && m_ipcMintedPlayInstanceId.isEmpty()) {
                    m_ipcMintedPlayInstanceId = qId;
                    m_ipcTrackedPlayInstances.insert(qId, IpcTrackedPlayInstance{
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
                    publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance")});
                }
            }));
        m_nativeConns.push_back(m_player->playInstanceDurable.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId, const std::string &sessionIdStd) {
                const QString qId = QString::fromStdString(playInstanceId);
                const QString sessionId = QString::fromStdString(sessionIdStd);
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted || it->durableEmitted) return;
                it->durableEmitted = true;
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("durable"), it->commandId, it->actorId,
                                                       qId, {}, 0, sessionId, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("durable")},
                                        it->actorId, it->commandId);
                publishIpcMilestone(QStringLiteral("durable"), it->commandId, it->actorId, m_ipcEffectWatermark,
                                    qId, {}, 0, sessionId);
            }));
        m_nativeConns.push_back(m_player->playInstanceFirstAudible.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId) {
                const QString qId = QString::fromStdString(playInstanceId);
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("first-audible"), cmdId, actor,
                                                       qId, {}, 0, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("first_audible")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("first-audible"), cmdId, actor, m_ipcEffectWatermark, qId);
            }));
        m_nativeConns.push_back(m_player->playInstanceSuperseded.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const muzaiten::PlayInstanceId &supersededByPlayInstanceId) {
                const QString qId = QString::fromStdString(playInstanceId);
                const QString qBy = QString::fromStdString(supersededByPlayInstanceId);
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                const quint64 byCmd = m_inIpcCommand ? m_ipcActiveCommandId : 0;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("superseded"), cmdId, actor,
                                                       qId, qBy, byCmd, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("superseded")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("superseded"), cmdId, actor, m_ipcEffectWatermark,
                                    qId, qBy, byCmd);
            }));
        m_nativeConns.push_back(m_player->playInstanceFailed.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const std::string &errorCodeStd, const std::string &errorMessageStd) {
                const QString qId = QString::fromStdString(playInstanceId);
                const QString errorCode = QString::fromStdString(errorCodeStd);
                const QString errorMessage = QString::fromStdString(errorMessageStd);
                auto it = m_ipcTrackedPlayInstances.find(qId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("failed"), cmdId, actor,
                                                       qId, {}, 0, {}, errorCode, errorMessage});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("failed")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("failed"), cmdId, actor, m_ipcEffectWatermark,
                                    qId, {}, 0, {}, errorCode, errorMessage);
            }));
        const auto notifyQueueDelta = [this](const QString &key) {
            if (m_inIpcCommand) return;
            ++m_ipcEffectWatermark;
            publishIpcCoveringDelta(QStringLiteral("queue"), {key});
        };
        m_nativeConns.push_back(m_player->queueChanged.connectScoped(
            alive, [notifyQueueDelta] { notifyQueueDelta(QStringLiteral("queue")); }));
        m_nativeConns.push_back(m_player->queueReset.connectScoped(
            alive, [notifyQueueDelta] { notifyQueueDelta(QStringLiteral("queue_reset")); }));
        m_nativeConns.push_back(m_player->volumeChanged.connectScoped(
            alive, [notifyQueueDelta](double) { notifyQueueDelta(QStringLiteral("volume")); }));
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
            m_nativeConns.push_back(m_output->takeoverPromptClosed.connectScoped(alive, [this](quint64 requestId) {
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
    m_ipcStateDir = QString::fromStdString(stateDirStd);
    if (!m_ipc->listenForRuntime(stateDirStd)) {
        muzaiten::native::logWarnf("muzaiten: IPC socket unavailable: %s", m_ipc->lastError().c_str());
        return false;
    }
    return true;
}


Json AppCore::ipcStatus() const
{
    Json status = jsonqt::parseJsonObject(QByteArray::fromStdString(m_mpris->currentTrackJson(m_playback->state()))).value_or(Json::object());
    status["portable_annotations"] = m_selectedHistory != nullptr;

    bool mprisTrackStale = false;
    qint64 authoritativeDurationMs = 0;
    if (m_player != nullptr) {
        const Track cur = m_player->currentTrack();
        const QString curPath = QString::fromStdString(TrackJson::publicPath(cur.path));
        const bool isService = cur.hasServiceSource() || isExtensionMedia(cur.path);
        QString curTitle = QString::fromStdString(cur.title).trimmed();
        if (curTitle.isEmpty() && !curPath.isEmpty() && !isService) {
            const QString fname = QString::fromStdString(cur.filename).trimmed();
            curTitle = fname.isEmpty() ? fileNameOf(curPath) : fname;
        }
        const QString curArtistRaw = QString::fromStdString(cur.artistName).trimmed();
        const QString curArtist = curArtistRaw.isEmpty()
            ? QString::fromStdString(cur.albumArtistName).trimmed()
            : curArtistRaw;
        const QString curOcc = QString::fromStdString(cur.queueOccurrenceId);
        const QString curAlbum = QString::fromStdString(cur.albumTitle).trimmed();
        const bool hasCurrentTrack = !curPath.isEmpty() || !curTitle.isEmpty() || !curOcc.isEmpty();

        if (hasCurrentTrack) {
            const Json mprisTrack = jsonqt::fieldObject(status, "track");
            const QString mprisPath = jsonqt::qstr(jsonqt::fieldObject(status, "file"), "path");
            const QString mprisTitle = jsonqt::qstr(mprisTrack, "title");
            const QString mprisOcc = jsonqt::qstr(jsonqt::fieldObject(status, "portable"), "occurrence_id");
            mprisTrackStale = (!curPath.isEmpty() && curPath != mprisPath)
                || (!curTitle.isEmpty() && curTitle != mprisTitle)
                || (!curOcc.isEmpty() && curOcc != mprisOcc)
                || (!curArtist.isEmpty() && curArtist != jsonqt::qstr(mprisTrack, "artist"))
                || (!curAlbum.isEmpty() && curAlbum != jsonqt::qstr(mprisTrack, "album"));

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
                std::round(static_cast<double>(std::max<qint64>(0, authoritativeDurationMs)) / 10.0) / 100.0;
            Track effectiveCur = cur;
            if (isService && effectiveCur.extensionArtworkRef.empty()) {
                const auto hint = lookupCachedExtensionArtwork(
                    QString::fromStdString(cur.path),
                    cur.isPublicExtensionListing() ? QString{} : QString::fromStdString(cur.extensionConnectionId));
                if (hint && (cur.extensionAlbumKey.empty() || hint->albumKey.isEmpty()
                             || cur.extensionAlbumKey == hint->albumKey.toStdString())) {
                    mergeExtensionArtwork(effectiveCur, hint->artworkRef.toStdString(), hint->artworkSha256.toStdString(),
                        hint->width, hint->height, hint->provisional, false,
                        hint->isPublic && !cur.isPublicExtensionListing(), false);
                    if (effectiveCur.extensionListingId.empty() && !hint->listingId.isEmpty()) {
                        effectiveCur.extensionListingId = hint->listingId.toStdString();
                    }
                }
            }
            const QString curArtworkKey = RuntimeIpcV2::artworkKeyForTrack(effectiveCur);
            const QString curDateTrim = QString::fromStdString(cur.date).trimmed();
            const QString dateSource = !curDateTrim.isEmpty() ? curDateTrim : QString::fromStdString(cur.originalDate).trimmed();
            const QString curYear = dateSource.size() >= 4 ? dateSource.left(4) : QString{};

            Json trackObj = mprisTrackStale ? Json::object() : mprisTrack;
            const auto setNonEmpty = [](Json &obj, const char *k, const QString &v) {
                const QString trimmed = v.trimmed();
                if (!trimmed.isEmpty()) obj[k] = jsonqt::jstr(trimmed);
            };
            const auto setNonEmptyStd = [&setNonEmpty](Json &obj, const char *k, const std::string &v) {
                setNonEmpty(obj, k, QString::fromStdString(v));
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
            QString extId;
            if (const auto media = MediaRef::fromUri(cur.path)) {
                extId = QString::fromStdString(media->extensionId);
            } else if (cur.extensionListing && !cur.extensionListing->ownerExtension.empty()) {
                extId = QString::fromStdString(cur.extensionListing->ownerExtension);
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
            QString curPreference;
            if (cur.hasCorePreference) {
                if (cur.corePreference == "like" || cur.corePreference == "dislike") {
                    curPreference = QString::fromStdString(cur.corePreference);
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
                                                ? QStringLiteral("like")
                                                : QStringLiteral("dislike");
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                if (!coreResolved && (cur.extensionLikeStatus == "like" || cur.extensionLikeStatus == "dislike")) {
                    curPreference = QString::fromStdString(cur.extensionLikeStatus);
                }
            }
            if (!curPreference.isEmpty()) {
                trackObj["preference"] = jsonqt::jstr(curPreference);
            } else {
                trackObj.erase("preference");
            }
            if (m_runtimeIpcV2) m_runtimeIpcV2->addTrackNavigation(trackObj, cur);
            status["track"] = std::move(trackObj);

            if (mprisTrackStale) {
                Json fileObj = Json::object();
                if (!curPath.isEmpty()) {
                    fileObj["path"] = jsonqt::jstr(curPath);
                    fileObj["url"] = isService ? jsonqt::jstr(curPath)
                        : muzaiten::native::fileUrlFromLocalPath(curPath.toStdString());
                    if (!isService) {
                        const QString parentDir = !cur.parentDir.empty()
                            ? QString::fromStdString(cur.parentDir)
                            : parentDirPath(curPath);
                        setNonEmpty(fileObj, "parent_dir", parentDir);
                        setNonEmpty(fileObj, "name",
                                    cur.filename.empty() ? fileNameOf(curPath) : QString::fromStdString(cur.filename));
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

                Json libObj = jsonqt::fieldObject(status, "library");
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

                Json playbackObj = jsonqt::fieldObject(status, "playback");
                playbackObj["duration"] = curDurationSec;
                playbackObj["can_seek"] = authoritativeDurationMs > 0;
                const qint64 elapsedMs = std::clamp<qint64>(
                    m_playback != nullptr ? m_playback->position() : 0, 0, std::max<qint64>(0, authoritativeDurationMs));
                const double elapsedSec = std::round(static_cast<double>(elapsedMs) / 10.0) / 100.0;
                const double elapsedPct = curDurationSec > 0.0
                    ? std::round((elapsedSec / curDurationSec) * 10000.0) / 100.0
                    : 0.0;
                playbackObj["elapsed"] = elapsedSec;
                playbackObj["elapsed_percent"] = elapsedPct;
                status["playback"] = std::move(playbackObj);
            } else if (authoritativeDurationMs > 0) {
                Json playbackObj = jsonqt::fieldObject(status, "playback");
                playbackObj["duration"] = curDurationSec;
                playbackObj["can_seek"] = true;
                status["playback"] = std::move(playbackObj);
            }
        }

        const QString errorCode = QString::fromStdString(m_player->playbackErrorCode());
        const QString errorMessage = QString::fromStdString(m_player->playbackErrorMessage());
        if (!errorCode.isEmpty() || !errorMessage.isEmpty()) {
            Json playback = jsonqt::fieldObject(status, "playback");
            if (!errorCode.isEmpty()) playback["error_code"] = jsonqt::jstr(errorCode);
            if (!errorMessage.isEmpty()) playback["error"] = jsonqt::jstr(errorMessage);
            status["playback"] = std::move(playback);
        }
    }
    if (const QString generation = ipcStoreGeneration(); !generation.isEmpty()) {
        status["generation"] = jsonqt::jstr(generation);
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
        const bool exclusiveMode = audioProf.mode == QLatin1String("bit-perfect");
        Json audioObj = jsonqt::fieldObject(status, "audio");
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
        static const QHash<OutputStatus::Route, QString> routeNames{
            {OutputStatus::Route::System, QStringLiteral("system")},
            {OutputStatus::Route::Preferred, QStringLiteral("preferred")},
            {OutputStatus::Route::Waiting, QStringLiteral("waiting")},
            {OutputStatus::Route::Fallback, QStringLiteral("fallback")},
            {OutputStatus::Route::Direct, QStringLiteral("direct")},
            {OutputStatus::Route::Unsupported, QStringLiteral("unsupported")},
        };
        Json object{
            {"route", jsonqt::jstr(routeNames.value(output.route))},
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
        status["output"] = std::move(object);
    }
    if (m_player != nullptr) {
        const auto tb = m_player->timebaseSnapshot();
        const qint64 durationMs = ((mprisTrackStale || m_inCurrentTrackChanged) && authoritativeDurationMs > 0)
            ? authoritativeDurationMs
            : ((m_playback != nullptr && m_playback->duration() > 0)
                   ? m_playback->duration()
                   : m_player->currentTrack().durationMs);
        const qint64 positionMs = tb.monotonicAtMs > 0
            ? tb.positionMs
            : (m_playback != nullptr ? m_playback->position() : 0);
        const qint64 monotonicMs = tb.monotonicAtMs > 0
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
        const QString stall = QString::fromStdString(m_player->playbackStallReason()).trimmed();
        status["stalled_occurrence_id"] = stall.isEmpty() ? std::string{} : m_player->currentOccurrenceId();
        status["stall_message"] = jsonqt::jstr(stall);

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
    const std::string continuationKind = jsonqt::jstr(queueContinuationKind());
    const std::string autoplaySource = jsonqt::jstr(queueAutoplaySource());
    const std::string autoplaySourceId = jsonqt::jstr(queueAutoplaySourceId());
    const std::string autoplayPref = jsonqt::jstr(queueAutoplayPreference());
    const std::string autoplayLabel = jsonqt::jstr(queueAutoplayLabel());
    const std::string autoplayReason = jsonqt::jstr(queueAutoplayReason());
    const Json autoplaySources = queueAutoplaySourcesJson();
    const std::string autoplayRun = jsonqt::jstr(queueAutoplayRun());
    const std::string observedId = jsonqt::jstr(m_queueSession ? m_queueSession->observedId() : QString{});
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
    };
    const bool playlistSourced = queueIsPlaylistSourced();
    if (m_queueSession != nullptr) {
        const bool liveMirror = m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror;
        const std::string sourceKind = jsonqt::jstr(m_queueSession->sourceKind());
        const std::string sourceName = jsonqt::jstr(m_queueSession->sourceName());
        const std::string sourceCoreId = jsonqt::jstr(m_queueSession->sourcePlaylistCoreId());
        status["queue_source"] = Json{
            {"id", jsonqt::jstr(m_queueSession->queueId())},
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
    status["active_jobs"] = ipcActiveJobsJson();
    status["active_prompt"] = ipcPromptJson();
    const QString artKey = m_runtimeIpcV2 != nullptr
        ? m_runtimeIpcV2->currentArtworkKey()
        : (m_player != nullptr ? RuntimeIpcV2::artworkKeyForTrack(m_player->currentTrack()) : QString{});
    const QString artPath = m_runtimeIpcV2 != nullptr ? m_runtimeIpcV2->currentArtworkPath() : QString{};
    status["artwork_key"] = jsonqt::jstr(artKey);
    status["artwork_path"] = jsonqt::jstr(artPath);
    return muzaiten::SecretRedactor::global().redactJson(status);
}

bool AppCore::queueIsPlaylistSourced() const
{
    if (m_queueSession == nullptr) {
        return false;
    }
    return m_queueSession->sourceKind() == QStringLiteral("playlist")
        && (m_selectedHistory ? !m_queueSession->sourcePlaylistCoreId().isEmpty()
                              : m_queueSession->sourcePlaylistId() > 0);
}

Json AppCore::ipcActiveJobsJson() const
{
    // 1. Library scan / background metadata fill
    const bool scanRunning = m_scanService != nullptr && m_scanService->running();
    const int scanPendingFillCount = m_scanService != nullptr ? std::max(0, m_scanService->pendingFillCount()) : 0;
    const bool scanFillPaused = m_scanService != nullptr && m_scanService->fillPaused() && scanPendingFillCount > 0;
    const bool scanSettling = m_scanService != nullptr && m_scanService->settling();
    QString scanText;
    double scanProgress = -1.0;
    if (scanRunning) {
        if (scanSettling) {
            scanText = QStringLiteral("Finishing scan...");
            scanProgress = -1.0;
        } else if (m_activeScanState.hasProgress) {
            if (m_activeScanState.background) {
                const qint64 liveRemaining = scanPendingFillCount > 0
                    ? static_cast<qint64>(scanPendingFillCount)
                    : m_activeScanState.remaining;
                if (m_activeScanState.phase == QLatin1String("filling")
                    && (m_activeScanState.total > 0 || liveRemaining > 0)) {
                    scanText = QStringLiteral("Filling metadata: %1 tracks remaining").arg(liveRemaining);
                    if (liveRemaining <= 0) {
                        scanProgress = 1.0;
                    } else {
                        const qint64 initial = std::max<qint64>(
                            m_fillSessionInitialPending, liveRemaining + m_activeScanState.processed);
                        if (initial > 0) {
                            const qint64 done = std::max<qint64>(0, initial - liveRemaining);
                            scanProgress = std::clamp(
                                static_cast<double>(done) / static_cast<double>(initial), 0.0, 0.99);
                        }
                    }
                } else {
                    scanText = QStringLiteral("Filling metadata...");
                }
            } else if (m_activeScanState.phase == QLatin1String("enumerating")) {
                scanText = QStringLiteral("Scanning: enumerating files...");
            } else if (m_activeScanState.total > 0) {
                scanText = QStringLiteral("Scanning: %1 of %2 (%3 found)")
                    .arg(m_activeScanState.processed)
                    .arg(m_activeScanState.total)
                    .arg(m_activeScanState.enumerated);
                scanProgress = std::clamp(
                    static_cast<double>(m_activeScanState.processed) / static_cast<double>(m_activeScanState.total),
                    0.0, 1.0);
            } else {
                scanText = QStringLiteral("Scanning: %1 files found").arg(m_activeScanState.enumerated);
            }
        } else {
            scanText = QStringLiteral("Scanning library...");
        }
    }

    // 2. Scrobble backfill
    const bool backfillRunning = m_backfillStatus.running || m_backfillCredentialPending;
    QString backfillText;
    double backfillProgress = -1.0;
    if (m_backfillStatus.running) {
        const bool isListenBrainz = m_backfillStatus.service.toStdString() == ListenHistoryStore::ListenBrainz;
        const QString label = isListenBrainz ? QStringLiteral("ListenBrainz import") : QStringLiteral("Last.fm sync");
        const int storedCount = m_backfillStatus.storedTotal > 0 ? m_backfillStatus.storedTotal : m_backfillStatus.inserted;
        QString storedStr = QString::number(storedCount);
        if (m_backfillStatus.totalListens > 0) {
            storedStr += QStringLiteral(" of ~%1").arg(m_backfillStatus.totalListens);
            const double numerator = static_cast<double>(storedCount > 0 ? storedCount : m_backfillStatus.processed);
            backfillProgress = std::clamp(numerator / static_cast<double>(m_backfillStatus.totalListens), 0.0, 1.0);
        }
        backfillText = QStringLiteral("%1: %2 processed, %3 stored")
            .arg(label)
            .arg(m_backfillStatus.processed)
            .arg(storedStr);
    } else if (m_backfillCredentialPending) {
        backfillText = QStringLiteral("Loading scrobble credentials...");
    }

    // 3. Audio / feature analysis and feature index maintenance
    const bool serviceRunning = m_analysisService != nullptr && m_analysisService->running();
    const bool indexMaint = featureIndexMaintenanceRunning();
    const bool analysisRunning = m_analysisRunning || serviceRunning || indexMaint;
    QString analysisText;
    double analysisProgress = -1.0;
    if (analysisRunning) {
        if (serviceRunning) {
            const AnalysisStatus st = m_analysisService->status();
            if (st.cancelRequested) {
                analysisText = QStringLiteral("Canceling analysis...");
            } else {
                const double completed = jsonqt::doubleField(st.progress, "completed", -1.0);
                const double total = jsonqt::doubleField(st.progress, "total", -1.0);
                if (total > 0.0 && completed >= 0.0) {
                    analysisProgress = std::clamp(completed / total, 0.0, 1.0);
                }
                const QString phase = st.phase.trimmed().toLower();
                QString phaseText = QStringLiteral("Analyzing audio");
                if (phase == QLatin1String("grouping")) {
                    phaseText = QStringLiteral("Grouping tracks");
                } else if (phase == QLatin1String("scalar-features") || phase == QLatin1String("features")) {
                    phaseText = QStringLiteral("Writing audio features");
                } else if (phase == QLatin1String("semantic-embeddings")) {
                    phaseText = QStringLiteral("Generating semantic embeddings");
                } else if (phase == QLatin1String("semantic-neighbors")) {
                    phaseText = QStringLiteral("Building similarity neighbors");
                } else if (phase == QLatin1String("model-download")) {
                    phaseText = QStringLiteral("Downloading semantic model");
                } else if (phase == QLatin1String("model-convert")) {
                    phaseText = QStringLiteral("Preparing semantic model");
                }
                if (total > 0.0 && completed >= 0.0) {
                    if (phase == QLatin1String("model-download")) {
                        analysisText = QStringLiteral("%1: %2%").arg(phaseText).arg(analysisProgress * 100.0, 0, 'f', 1);
                    } else {
                        analysisText = QStringLiteral("%1: %2/%3")
                            .arg(phaseText)
                            .arg(static_cast<qint64>(std::llround(completed)))
                            .arg(static_cast<qint64>(std::llround(total)));
                    }
                } else {
                    analysisText = phaseText + QStringLiteral("...");
                }
            }
        } else if (indexMaint) {
            analysisText = QStringLiteral("Updating feature store indexes...");
        } else {
            analysisText = QStringLiteral("Analyzing audio features...");
        }
    }

    return Json{
        {"scan_running", scanRunning},
        {"scan_text", jsonqt::jstr(scanText)},
        {"scan_progress", scanProgress},
        {"scan_pending_fill_count", scanPendingFillCount},
        {"scan_fill_paused", scanFillPaused},
        {"scan_settling", scanSettling},
        {"backfill_running", backfillRunning},
        {"backfill_text", jsonqt::jstr(backfillText)},
        {"backfill_progress", backfillProgress},
        {"analysis_running", analysisRunning},
        {"analysis_text", jsonqt::jstr(analysisText)},
        {"analysis_progress", analysisProgress},
    };
}


Json AppCore::handleIpcCommand(const QString &command, const Json &args)
{
    const auto codedError = [](const QString &code, const QString &message) {
        Json out{{"error", jsonqt::jstr(message)}};
        if (!code.isEmpty()) out["code"] = jsonqt::jstr(code);
        return out;
    };

    const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
    const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
    const QString argsActor = jsonqt::qstr(args, "actor_id").trimmed();
    const QString effectiveActor = (req && !req->actorId.empty())
        ? QString::fromStdString(req->actorId)
        : (!argsActor.isEmpty() ? argsActor : QString::fromStdString(PlayerCore::defaultActorId()));
    const quint64 effectiveCommandId = req ? req->commandId : 0;

    // Session negotiation (`hello`) enforces non-escalation via IpcServer::configureCurrentClient.
    if (command == QLatin1String("hello")) {
        std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps;
        const bool hasTier = jsonqt::hasField(args, "access_tier") || jsonqt::hasField(args, "tier");
        if (hasTier) {
            const QString tierText = jsonqt::hasField(args, "access_tier")
                ? jsonqt::qstr(args, "access_tier")
                : jsonqt::qstr(args, "tier");
            const auto parsed = muzaiten::parseAccessTier(tierText.toStdString());
            if (!parsed.has_value()) {
                return codedError(QStringLiteral("invalid-tier"), QStringLiteral("Unknown access tier"));
            }
            std::optional<bool> interactiveOpt;
            if (jsonqt::hasField(args, "interactive")) {
                interactiveOpt = jsonqt::boolField(args, "interactive");
            }
            requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsed, interactiveOpt);
        }
        std::optional<bool> requireGen;
        if (jsonqt::hasField(args, "require_generation")) {
            requireGen = jsonqt::boolField(args, "require_generation");
        }
        if (m_ipc != nullptr) {
            std::string errCode, errMsg;
            if (!m_ipc->configureCurrentClient(jsonqt::qstr(args, "client_id").trimmed().toStdString(),
                                               jsonqt::qstr(args, "actor_id").trimmed().toStdString(),
                                               requestedCaps, requireGen, &errCode, &errMsg)) {
                return codedError(QString::fromStdString(errCode), QString::fromStdString(errMsg));
            }
        }
        const auto *updated = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto effectiveCaps = updated ? updated->capabilities : caps;
        Json out{
            {"protocol_version", RuntimeIpcV2::kProtocolVersion},
            {"multiplexed_requests", true},
            {"v2_capabilities", RuntimeIpcV2::v2Capabilities()},
            {"client_id", updated ? updated->clientId : std::string{}},
            {"actor_id", updated && !updated->actorId.empty() ? updated->actorId : effectiveActor.toStdString()},
            {"tier", std::string(muzaiten::accessTierName(effectiveCaps.tier))},
            {"capabilities", effectiveCaps.toJson()},
            {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
            {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
            {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"telemetry_session_id", jsonqt::jstr(m_runtimeIpcV2 ? m_runtimeIpcV2->telemetrySessionId() : QString{})},
            {"debug_telemetry", m_runtimeIpcV2 ? m_runtimeIpcV2->debugTelemetryEnabled() : false},
        };
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out["generation"] = jsonqt::jstr(gen);
        }
        if (m_state) {
            out["scan_config"] = Json{
                {"power", m_state->setting("scan.profile", "balanced")},
                {"show_placeholders", m_state->setting("scan.guessedPlaceholders", "0") == "1"},
                {"excluded_directories", ScanService::excludedDirectoriesJson(*m_state)},
            };
        }
        out["queue_play_config"] = queuePlayConfigJson();
        return out;
    }

    // I14 / I13: Access-tier gate before any generation/dedup/state mutation.
    std::string denial;
    if (!muzaiten::ipc::isRuntimeCommandAllowed(caps, command.toStdString(), args, &denial)) {
        return codedError(QStringLiteral("unauthorized-tier"), QString::fromStdString(denial));
    }

    // I1: Store generation fencing (both envelope and typed occurrence/play_instance refs).
    const QString hostGen = ipcStoreGeneration();
    const bool hasGen = req ? req->hasStoreGeneration : jsonqt::hasField(args, "store_generation");
    const QString cmdGen = req ? QString::fromStdString(req->storeGeneration) : jsonqt::qstr(args, "store_generation");
    const bool requireGen = req && req->requireGeneration;
    const bool genMismatch = (hasGen || (requireGen && !hostGen.isEmpty())) && (cmdGen != hostGen);
    bool typedRefGenMismatch = false;
    for (const char *refGenKey : {"occurrence_generation", "after_occurrence_generation", "play_instance_generation"}) {
        if (jsonqt::hasField(args, refGenKey)) {
            const QString refGen = jsonqt::qstr(args, refGenKey);
            if (!refGen.isEmpty() && refGen != hostGen) {
                typedRefGenMismatch = true;
                break;
            }
        }
    }
    if (genMismatch || typedRefGenMismatch) {
        return codedError(command.startsWith(QLatin1String("portable-"))
                              ? QStringLiteral("wrong-owner")
                              : QStringLiteral("wrong-generation"),
                          QStringLiteral("The running instance has a different store generation"));
    }

    if (m_shutdownStarted && command != QLatin1String("status")
        && command != QLatin1String("diagnostic-status")
        && command != QLatin1String("ipc-diagnostics")
        && command != QLatin1String("runtime-info")
        && !(command == QLatin1String("runtime-shutdown") && jsonqt::boolField(args, "wait", false))) {
        return codedError(QStringLiteral("shutting-down"), QStringLiteral("Runtime is shutting down"));
    }

    // I8: Runtime incarnation check.
    const quint64 reqIncarnation = req ? req->incarnation : 0;
    if (reqIncarnation != 0 && reqIncarnation != m_ipcIncarnation) {
        Json out = codedError(QStringLiteral("resync-required"),
                              QStringLiteral("Runtime incarnation changed; client must resync"));
        out["incarnation"] = static_cast<int64_t>(m_ipcIncarnation);
        return out;
    }

    // I8: Globally bounded per-(actor, generation) command idempotency and expiry window.
    // Read-only, session-handshake, and sensitive extension sign-in/vault commands
    // bypass the mutating reply dedup cache so one-time launch URLs and credential
    // operations are never cached or replayed.
    const auto category = muzaiten::ipc::classifyRuntimeCommand(command.toStdString(), args);
    const bool isSensitiveAuthOrVault = command.startsWith(QLatin1String("extension-signin-"))
        || command.startsWith(QLatin1String("extension-vault-"))
        || command == QLatin1String("scrobbler-add")
        || command == QLatin1String("scrobbler-credentials-set")
        || command == QLatin1String("scrobbler-lastfm-auth-begin")
        || command == QLatin1String("scrobbler-test");
    const bool isAdminRead = command == QLatin1String("extension-signin-view")
        || command == QLatin1String("extension-vault-status")
        || command == QLatin1String("extension-settings-get")
        || command == QLatin1String("extension-management-options")
        || command == QLatin1String("semantic-provider-status")
        || command == QLatin1String("debug-telemetry-status")
        || command == QLatin1String("debug-telemetry-explain-artwork")
        || command == QLatin1String("portable-matches");
    const bool isReadOnly = category == muzaiten::ipc::CommandCategory::SessionHandshake
        || category == muzaiten::ipc::CommandCategory::SemanticRead
        || category == muzaiten::ipc::CommandCategory::DiagnosticRead
        || isAdminRead;
    const qint64 nowMs = ipcNowMs();
    const bool hasCommandId = effectiveCommandId != 0;
    const bool useDedup = hasCommandId && !isReadOnly && !isSensitiveAuthOrVault;
    QString dedupKey;
    QByteArray payloadHash;
    if (useDedup) {
        sweepExpiredIpcDedupEntries(nowMs);
        dedupKey = effectiveActor + QLatin1Char('\x1f') + hostGen;
        payloadHash = req
            ? QByteArray(reinterpret_cast<const char *>(req->canonicalPayloadHash.data()),
                         static_cast<qsizetype>(req->canonicalPayloadHash.size()))
            : QByteArray{};
        if (auto windowIt = m_ipcDedupWindows.find(dedupKey); windowIt != m_ipcDedupWindows.end()) {
            m_ipcDedupActorLru.splice(m_ipcDedupActorLru.begin(), m_ipcDedupActorLru, windowIt->lruIt);
            windowIt->lastAccessMs = nowMs;
            if (const auto it = windowIt->entries.constFind(effectiveCommandId); it != windowIt->entries.cend()) {
                if (it->payloadHash != payloadHash) {
                    return codedError(QStringLiteral("idempotency-conflict"),
                                      QStringLiteral("Command ID was reused with a different payload"));
                }
                Json replay = it->reply;
                replay["deduplicated"] = true;
                return replay;
            }
            if (effectiveCommandId <= windowIt->evictedFloorId) {
                return codedError(QStringLiteral("expired"),
                                  QStringLiteral("Command ID fell outside the deduplication window"));
            }
        }
    }

    // I8: Optional remote freshness fence (`not_after_ms`).
    if (req && req->notAfterMs.has_value() && nowMs > *req->notAfterMs) {
        return codedError(QStringLiteral("command-expired"),
                          QStringLiteral("Command arrived after its freshness deadline"));
    }

    const quint64 atEpoch = m_ipcEffectWatermark;
    const quint64 queueRevBefore = m_player ? m_player->queueRevision() : 0;
    const bool isMutating = !isAdminRead && (category == muzaiten::ipc::CommandCategory::SemanticWrite
        || category == muzaiten::ipc::CommandCategory::PrivilegedPrompt
        || category == muzaiten::ipc::CommandCategory::Administrative);

    auto finalizeReply = [self = this, alive = m_alive.token(), command, effectiveActor, effectiveCommandId,
                          hasCommandId, isMutating, useDedup, dedupKey, payloadHash, atEpoch,
                          queueRevBefore](Json reply, bool synchronous) -> Json {
        if (!alive) return reply;
        const QString mintedPlayInstance = synchronous
            ? std::exchange(self->m_ipcMintedPlayInstanceId, {})
            : QString{};
        const auto deferredMilestones = synchronous
            ? std::exchange(self->m_ipcDeferredMilestones, {})
            : decltype(self->m_ipcDeferredMilestones){};
        const bool succeeded = !jsonqt::hasField(reply, "error");
        const quint64 queueRevAfter = self->m_player ? self->m_player->queueRevision() : 0;
        const bool queueChanged = queueRevAfter != queueRevBefore
            || command.startsWith(QLatin1String("queue-"))
            || command == QLatin1String("enqueue")
            || command == QLatin1String("play-file");

        if (succeeded && (isMutating || queueRevAfter != queueRevBefore || !mintedPlayInstance.isEmpty())) {
            ++self->m_ipcEffectWatermark;
            const bool extensionDomain = command.startsWith(QLatin1String("extensions-"))
                || command.startsWith(QLatin1String("extension-"));
            const bool scrobbleDomain = command.startsWith(QLatin1String("scrobbler-"))
                || command.startsWith(QLatin1String("scrobblers-"));
            const bool radioDomain = command.startsWith(QLatin1String("radio-"))
                || command.startsWith(QLatin1String("taste-profile-"))
                || command == QLatin1String("start-artist-radio")
                || command == QLatin1String("start-taste-radio")
                || command == QLatin1String("start-mix");
            const bool libraryDomain = command.startsWith(QLatin1String("library-"))
                || command.startsWith(QLatin1String("genre-curation-"))
                || command.startsWith(QLatin1String("analysis-"))
                || command == QLatin1String("recovery-folder-set");
            const bool playlistDomain = command.startsWith(QLatin1String("playlist-"));
            const QString deltaDomain = queueChanged
                ? QStringLiteral("queue")
                : (extensionDomain ? QStringLiteral("extensions")
                    : (scrobbleDomain ? QStringLiteral("scrobble")
                        : (radioDomain ? QStringLiteral("radio")
                            : (playlistDomain ? QStringLiteral("playlists")
                                : (libraryDomain ? QStringLiteral("library")
                                    : QStringLiteral("playback"))))));
            QStringList changedKeys{command};
            if (queueChanged) changedKeys.append(QStringLiteral("queue"));
            if (!mintedPlayInstance.isEmpty()) changedKeys.append(QStringLiteral("play_instance"));
            // I10: Covering state delta MUST hit subscribed channels ahead of Executed/later milestones.
            self->publishIpcCoveringDelta(deltaDomain, changedKeys, effectiveActor, effectiveCommandId);
            self->publishIpcMilestone(QStringLiteral("executed"), effectiveCommandId, effectiveActor,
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
            if (!jsonqt::hasField(reply, "at_epoch")) {
                reply["at_epoch"] = static_cast<int64_t>(atEpoch);
            }
            if (!jsonqt::hasField(reply, "effect_watermark")) {
                reply["effect_watermark"] = static_cast<int64_t>(self->m_ipcEffectWatermark);
            }
            if (!jsonqt::hasField(reply, "incarnation")) {
                reply["incarnation"] = static_cast<int64_t>(self->m_ipcIncarnation);
            }
            if (!jsonqt::hasField(reply, "actor_id")) {
                reply["actor_id"] = jsonqt::jstr(effectiveActor);
            }
            if (hasCommandId) {
                reply["command_id"] = static_cast<int64_t>(effectiveCommandId);
                reply["deduplicated"] = false;
            }
            if (!mintedPlayInstance.isEmpty() && !jsonqt::hasField(reply, "play_instance_id")) {
                reply["play_instance_id"] = jsonqt::jstr(mintedPlayInstance);
            }
        }

        if (useDedup) {
            const qint64 finishNowMs = self->ipcNowMs();
            const qsizetype entryBytes = static_cast<qsizetype>(muzaiten::native::dumpJsonSafe(reply).size())
                + payloadHash.size() + static_cast<qsizetype>(sizeof(IpcDedupEntry));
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
                windowIt = self->m_ipcDedupWindows.insert(dedupKey, std::move(newWindow));
            } else {
                self->m_ipcDedupActorLru.splice(self->m_ipcDedupActorLru.begin(), self->m_ipcDedupActorLru,
                                                windowIt->lruIt);
                windowIt->lastAccessMs = finishNowMs;
            }
            if (entryBytes <= self->m_ipcDedupMaxTotalBytes) {
                if (windowIt->entries.contains(effectiveCommandId)) {
                    self->evictIpcDedupEntry(dedupKey, effectiveCommandId, /*updateFloor=*/false);
                }
                self->enforceIpcDedupBounds(entryBytes);
                windowIt = self->m_ipcDedupWindows.find(dedupKey);
                if (windowIt != self->m_ipcDedupWindows.end()) {
                    self->m_ipcDedupGlobalEntries.push_back({dedupKey, effectiveCommandId, finishNowMs});
                    const auto globalIt = std::prev(self->m_ipcDedupGlobalEntries.end());
                    windowIt->entries.insert(effectiveCommandId,
                                             {effectiveCommandId, payloadHash, finishNowMs, entryBytes, reply, globalIt});
                    windowIt->order.push_back(effectiveCommandId);
                    windowIt->totalBytes += entryBytes;
                    self->m_ipcDedupTotalBytes += entryBytes;
                    const int cap = std::max(1, self->m_ipcDedupMaxEntries);
                    while (windowIt->entries.size() > cap && !windowIt->order.empty()) {
                        const quint64 oldestId = windowIt->order.front();
                        windowIt->order.pop_front();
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
    m_ipcDeferredFinalizer = [finalizeReply](Json payload) mutable {
        return finalizeReply(std::move(payload), /*synchronous=*/false);
    };
    const auto finishIpcScope = muzaiten::native::makeScopeGuard([this] {
        m_inIpcCommand = false;
        m_ipcActiveCommandId = 0;
        m_ipcActiveActorId.clear();
        m_ipcDeferredFinalizer = {};
    });

    Json reply = dispatchIpcCommand(command, args, effectiveActor, effectiveCommandId);
    if (m_ipc && m_ipc->isCurrentCallDeferralRefused()) {
        // IpcServer::onReadyRead answers client-backpressure; leave dedup and watermarks untouched.
        return Json::object();
    }
    if (!reply.is_object() || reply.empty()) {
        // Deferred reply owned by m_ipc->deferReply().
        return Json::object();
    }

    return finalizeReply(std::move(reply), /*synchronous=*/true);
}

Json AppCore::dispatchIpcCommand(const QString &command, const Json &args,
                                 const QString &effectiveActor, quint64 effectiveCommandId)
{
    Q_UNUSED(effectiveCommandId);
    const auto error = [](const QString &message, const QString &code = {}) {
        Json out{{"error", jsonqt::jstr(message)}};
        if (!code.isEmpty()) out["code"] = jsonqt::jstr(code);
        return out;
    };
    const auto status = [this] {
        return Json{{"status", ipcStatus()}};
    };

    if (command == QLatin1String("subscribe")) {
        QStringList domains;
        if (const Json *domField = jsonqt::findField(args, "domains"); domField && domField->is_array()) {
            for (const auto &item : *domField) {
                if (item.is_string()) {
                    const QString d = jsonqt::qstrVal(item).trimmed().toLower();
                    if (!d.isEmpty()) domains.append(d);
                }
            }
        }
        if (domains.isEmpty()) {
            domains = {QStringLiteral("queue"), QStringLiteral("playback"),
                       QStringLiteral("milestones"), QStringLiteral("prompts"),
                       QStringLiteral("telemetry")};
        }
        const quint64 sinceRev = jsonqt::hasField(args, "since_revision")
            ? static_cast<quint64>(std::max<qint64>(0, jsonqt::int64Field(args, "since_revision", 0)))
            : m_ipcEffectWatermark;
        if (m_ipc != nullptr) {
            std::vector<std::string> stdDomains;
            stdDomains.reserve(static_cast<std::size_t>(domains.size()));
            for (const QString &d : domains) stdDomains.push_back(d.toStdString());
            m_ipc->setCurrentClientSubscribed(true, stdDomains, sinceRev);
        }
        Json out{
            {"subscribed", true},
            {"domains", jsonqt::toJsonStringArray(domains)},
            {"acknowledged_revision", static_cast<int64_t>(sinceRev)},
            {"current_revision", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"queue_revision", static_cast<int64_t>(m_player ? m_player->queueRevision() : 0)},
            {"effect_watermark", static_cast<int64_t>(m_ipcEffectWatermark)},
            {"incarnation", static_cast<int64_t>(m_ipcIncarnation)},
        };
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out["generation"] = jsonqt::jstr(gen);
        }
        return out;
    }
    if (command == QLatin1String("unsubscribe")) {
        if (m_ipc != nullptr) {
            m_ipc->setCurrentClientSubscribed(false);
        }
        return Json{{"subscribed", false}};
    }
    if (command == QLatin1String("ack")) {
        const quint64 ackRev = static_cast<quint64>(std::max<qint64>(0, jsonqt::int64Field(args, "revision", 0)));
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
    if (command == QLatin1String("sync")) {
        const quint64 dropped = m_ipc ? m_ipc->clearCurrentClientRebase(m_ipcEffectWatermark) : 0;
        QueueSliceSpec slice;
        const Json tracks = ipcQueueSlice(args, false, slice);
        const qint64 queueRev = static_cast<qint64>(m_player ? m_player->queueRevision() : 0);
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
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out["generation"] = jsonqt::jstr(gen);
        }
        if (const Json prompt = ipcPromptJson(); !prompt.empty()) {
            out["active_prompt"] = prompt;
        }
        return out;
    }
    if (command == QLatin1String("runtime-info")) {
        return ipcRuntimeInfo();
    }
    if (command == QLatin1String("runtime-shutdown")) {
        const bool wait = jsonqt::boolField(args, "wait", false);
        if (wait) {
            if (!m_ipc) {
                return error(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            const auto reply = m_ipc->deferReply();
            if (!reply) {
                if (m_ipc->isCurrentCallDeferralRefused()) {
                    return Json::object();
                }
                return error(QStringLiteral("Deferred IPC reply is unavailable"));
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
    if (command == QLatin1String("playback-timing")) {
        if (jsonqt::hasField(args, "profile")
            && jsonqt::qstr(args, "profile") != QString::fromStdString(IpcSocket::profileId(m_ipcStateDir.toStdString())))
            return error(QStringLiteral("The runtime owns a different profile"), QStringLiteral("wrong-profile"));
        return TimingControl::handle(*m_ipc, command, args);
    }
    if (command == QLatin1String("diagnostic-status") || command == QLatin1String("ipc-diagnostics")) {
        return ipcDiagnosticStatus();
    }
    if (command == QLatin1String("prompt-status")) {
        const Json prompt = ipcPromptJson();
        Json out{{"active", !prompt.empty()}};
        if (!prompt.empty()) out["prompt"] = prompt;
        return out;
    }
    if (command == QLatin1String("prompt-resolve") || command == QLatin1String("resolve-dsd-takeover")) {
        const qint64 reqIdRaw = jsonqt::int64Field(args, "request_id", 0);
        if (reqIdRaw <= 0) {
            return error(QStringLiteral("prompt-resolve needs a positive \"request_id\""), QStringLiteral("invalid-request"));
        }
        const bool accepted = jsonqt::hasField(args, "accepted")
            ? jsonqt::boolField(args, "accepted", false)
            : jsonqt::boolField(args, "accept", false);
        const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
        const auto reply = m_output->resolveDsdTakeover(static_cast<quint64>(reqIdRaw), accepted, caps.promptAccessTier());
        if (reply.status != muzaiten::PromptReplyStatus::Accepted) {
            Json out = error(QString::fromStdString(reply.errorMessage), QString::fromStdString(reply.errorCode));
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

    const auto parseTracksArg = [this](const Json &obj, QVector<Track> &out, bool completePaths = false) -> QString {
        if (completePaths && jsonqt::hasField(obj, "tracks") && jsonqt::hasField(obj, "paths"))
            return QStringLiteral("Supply either tracks or paths");
        if (const Json *tracksField = jsonqt::findField(obj, "tracks"); tracksField && tracksField->is_array()) {
            for (const auto &tObj : *tracksField) {
                if (!tObj.is_object()) return QStringLiteral("Each track entry must be an object");
                Track t;
                const QString path = jsonqt::qstr(tObj, "path");
                if (path.isEmpty()) return QStringLiteral("Track entry requires a non-empty \"path\"");
                t.path = path.toStdString();
                const QString title = jsonqt::qstr(tObj, "title");
                t.title = (title.isEmpty() ? completeBaseNameOf(path) : title).toStdString();
                t.artistName = jsonqt::qstr(tObj, "artist").toStdString();
                t.albumTitle = jsonqt::qstr(tObj, "album").toStdString();
                t.durationMs = static_cast<qint64>(jsonqt::doubleField(tObj, "duration_ms", 180000.0));
                t.queueOccurrenceId = jsonqt::qstr(tObj, "occurrence_id").toStdString();
                t.extensionConnectionId = jsonqt::qstr(tObj, "extension_connection_id").toStdString();
                out.push_back(std::move(t));
            }
            return {};
        }
        if (const Json *pathsField = jsonqt::findField(obj, "paths"); pathsField && pathsField->is_array()) {
            const auto sources = radioSources();
            for (const auto &item : *pathsField) {
                const QString p = jsonqt::qstrVal(item);
                if (!completePaths && p.isEmpty()) continue;
                if (completePaths && (p.contains(QChar::Null) || !isReadablePath(p)))
                    return QStringLiteral("A requested queue file is unavailable");
                Track t = ipcPathTrack(sources, p);
                if (completePaths && t.path.empty()) return QStringLiteral("A requested queue file is unavailable");
                if (t.path.empty() && pathExists(p)) {
                    const QString abs = absoluteFilePath(p);
                    t.path = abs.toStdString();
                    t.title = completeBaseNameOf(abs).toStdString();
                }
                if (!t.path.empty()) out.push_back(std::move(t));
            }
            return {};
        }
        return QStringLiteral("Expected \"tracks\" or \"paths\" array");
    };

    // A numeric position and an occurrence anchor must describe the same gap.
    const auto queueDestination = [&](int &dest, const QVector<int> &moving) -> Json {
        const Json *revision = jsonqt::findField(args, "expected_queue_revision");
        if (!queuePrecondition(args).isEmpty() || (revision
            && jsonqt::int64Val(*revision, -1) != static_cast<qint64>(m_player->queueRevision()))) {
            return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
        }
        const Json *position = jsonqt::findField(args, "destination");
        const Json *start = jsonqt::findField(args, "before_start");
        const Json *after = jsonqt::findField(args, "after_occurrence");
        if ((start && !start->is_boolean()) || (start && start->get<bool>() && after))
            return error(QStringLiteral("Invalid queue anchor"), QStringLiteral("invalid-request"));
        if (start && start->get<bool>()) {
            dest = 0;
        } else if (after) {
            const int index = m_player->indexOfOccurrence(jsonqt::qstrVal(*after).toStdString());
            if (index < 0)
                return error(QStringLiteral("Queue anchor occurrence was not found"), QStringLiteral("anchor-missing"));
            if (moving.contains(index))
                return error(QStringLiteral("Move anchor occurrence cannot be part of the moved set"), QStringLiteral("anchor-in-moved-set"));
            dest = index + 1;
        } else {
            dest = position ? jsonqt::intVal(*position, -1) : dest;
        }
        if (dest < 0 || dest > static_cast<int>(m_player->queue().size()) || (position && jsonqt::intVal(*position, -1) != dest))
            return error(QStringLiteral("Queue destination is invalid or changed"), QStringLiteral("invalid_destination"));
        return Json::object();
    };

    if (command == QLatin1String("queue-append") || command == QLatin1String("queue-insert")) {
        const Json *ephemeralArg = jsonqt::findField(args, "ephemeral");
        if (ephemeralArg && !ephemeralArg->is_boolean()) {
            return error(QStringLiteral("ephemeral must be a boolean"), QStringLiteral("invalid-request"));
        }
        const bool ephemeral = command == QLatin1String("queue-append") && ephemeralArg && ephemeralArg->get<bool>();
        if (command == QLatin1String("queue-insert")) {
            int precheckDest = static_cast<int>(m_player->queue().size());
            if (const auto refusal = queueDestination(precheckDest, {}); !refusal.empty()) return refusal;
        } else {
            const Json *revision = jsonqt::findField(args, "expected_queue_revision");
            if (!queuePrecondition(args).isEmpty()
                || (revision && jsonqt::int64Val(*revision, -1) != static_cast<qint64>(m_player->queueRevision()))) {
                return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
            }
        }
        if (jsonqt::hasField(args, "tracks") && jsonqt::hasField(args, "paths")) {
            return error(QStringLiteral("Supply either tracks or paths"));
        }

        struct RawTrackOverrides {
            QString title;
            QString artist;
            QString album;
            std::optional<qint64> durationMs;
            QString occurrenceId;
            QString extensionConnectionId;
        };
        const auto applyTrackOverrides = [](Track base, const RawTrackOverrides &ov) {
            if (!ov.title.isEmpty()) base.title = ov.title.toStdString();
            if (!ov.artist.isEmpty()) base.artistName = ov.artist.toStdString();
            if (!ov.album.isEmpty()) base.albumTitle = ov.album.toStdString();
            if (ov.durationMs) base.durationMs = *ov.durationMs;
            if (!ov.occurrenceId.isEmpty()) base.queueOccurrenceId = ov.occurrenceId.toStdString();
            if (!ov.extensionConnectionId.isEmpty()) base.extensionConnectionId = ov.extensionConnectionId.toStdString();
            return base;
        };

        QVector<std::optional<Track>> resolved;
        QHash<qsizetype, RawTrackOverrides> overridesBySlot;
        QStringList unmanagedPaths;
        QHash<QString, QVector<qsizetype>> unmanagedSlots;

        if (const Json *tracksField = jsonqt::findField(args, "tracks"); tracksField && tracksField->is_array()) {
            const auto sources = m_selectedHistory ? std::optional<RadioSources>(radioSources()) : std::nullopt;
            for (const auto &tObj : *tracksField) {
                if (!tObj.is_object()) return error(QStringLiteral("Each track entry must be an object"));
                const QString path = jsonqt::qstr(tObj, "path");
                if (path.isEmpty()) return error(QStringLiteral("Track entry requires a non-empty \"path\""));
                const std::string pathStd = path.toStdString();
                RawTrackOverrides ov;
                ov.title = jsonqt::qstr(tObj, "title");
                ov.artist = jsonqt::qstr(tObj, "artist");
                ov.album = jsonqt::qstr(tObj, "album");
                if (jsonqt::hasField(tObj, "duration_ms")) {
                    ov.durationMs = static_cast<qint64>(jsonqt::doubleField(tObj, "duration_ms", 180000.0));
                }
                ov.occurrenceId = jsonqt::qstr(tObj, "occurrence_id");
                ov.extensionConnectionId = jsonqt::qstr(tObj, "extension_connection_id");

                if (m_selectedHistory && !isExtensionMedia(pathStd)) {
                    if (path.contains(QChar::Null) || TrackJson::publicPath(pathStd) != pathStd
                        || !isRegularFile(path) || !isReadablePath(path)) {
                        return error(QStringLiteral("A requested queue file is unavailable"));
                    }
                    Track known = ipcPathTrack(*sources, path);
                    if (!known.path.empty()) {
                        resolved.push_back(applyTrackOverrides(std::move(known), ov));
                    } else {
                        const qsizetype slot = resolved.size();
                        resolved.push_back(std::nullopt);
                        overridesBySlot.insert(slot, std::move(ov));
                        auto &slotIndices = unmanagedSlots[path];
                        if (slotIndices.isEmpty()) unmanagedPaths.push_back(path);
                        slotIndices.push_back(slot);
                    }
                } else {
                    if (isExtensionMedia(pathStd) && !MediaRef::fromUri(pathStd)) {
                        return error(QStringLiteral("A requested queue file is unavailable"));
                    }
                    Track t;
                    t.path = pathStd;
                    t.title = (ov.title.isEmpty() ? completeBaseNameOf(path) : ov.title).toStdString();
                    t.artistName = ov.artist.toStdString();
                    t.albumTitle = ov.album.toStdString();
                    t.durationMs = ov.durationMs.value_or(180000);
                    t.queueOccurrenceId = ov.occurrenceId.toStdString();
                    t.extensionConnectionId = ov.extensionConnectionId.toStdString();
                    resolved.push_back(std::move(t));
                }
            }
        } else if (const Json *pathsField = jsonqt::findField(args, "paths"); pathsField && pathsField->is_array()) {
            const auto sources = radioSources();
            for (const auto &item : *pathsField) {
                const QString p = jsonqt::qstrVal(item);
                if (p.isEmpty() || p.contains(QChar::Null)) {
                    return error(QStringLiteral("A requested queue file is unavailable"));
                }
                const std::string pStd = p.toStdString();
                if (isExtensionMedia(pStd)) {
                    if (!MediaRef::fromUri(pStd)) {
                        return error(QStringLiteral("A requested queue file is unavailable"));
                    }
                    Track t;
                    t.path = pStd;
                    resolved.push_back(std::move(t));
                    continue;
                }
                if (TrackJson::publicPath(pStd) != pStd || !isRegularFile(p) || !isReadablePath(p)) {
                    return error(QStringLiteral("A requested queue file is unavailable"));
                }
                Track t = ipcPathTrack(sources, p);
                if (!t.path.empty()) {
                    resolved.push_back(std::move(t));
                } else if (m_selectedHistory) {
                    const qsizetype slot = resolved.size();
                    resolved.push_back(std::nullopt);
                    auto &slotIndices = unmanagedSlots[p];
                    if (slotIndices.isEmpty()) unmanagedPaths.push_back(p);
                    slotIndices.push_back(slot);
                } else {
                    return error(QStringLiteral("A requested queue file is unavailable"));
                }
            }
        } else {
            return error(QStringLiteral("Expected \"tracks\" or \"paths\" array"));
        }

        if (resolved.isEmpty()) return error(QStringLiteral("No tracks supplied"));

        const auto commitQueueAdd = [this, command, args, ephemeral, effectiveActor, error](QVector<Track> tracks) -> Json {
            hydrateExtensionTracks(tracks);
            if (m_selectedHistory && !std::ranges::all_of(tracks, admittedCoreTrack)) {
                return error(QStringLiteral("A requested track cannot be queued"), QStringLiteral("invalid-request"));
            }
            const int beforeSize = static_cast<int>(m_player->queue().size());
            int dest = beforeSize;
            QStringList ephemeralIds;
            if (ephemeral && m_queueSession) {
                ephemeralIds = m_queueSession->enqueueEphemeral(tracks, false, effectiveActor);
            } else if (command == QLatin1String("queue-insert")) {
                const Json *revision = jsonqt::findField(args, "expected_queue_revision");
                if (!queuePrecondition(args).isEmpty()
                    || (revision && jsonqt::int64Val(*revision, -1) != static_cast<qint64>(m_player->queueRevision()))) {
                    return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
                }
                const Json *position = jsonqt::findField(args, "destination");
                const Json *start = jsonqt::findField(args, "before_start");
                const Json *after = jsonqt::findField(args, "after_occurrence");
                if ((start && !start->is_boolean()) || (start && start->get<bool>() && after)) {
                    return error(QStringLiteral("Invalid queue anchor"), QStringLiteral("invalid-request"));
                }
                if (start && start->get<bool>()) {
                    dest = 0;
                } else if (after) {
                    const int index = m_player->indexOfOccurrence(jsonqt::qstrVal(*after).toStdString());
                    if (index < 0) {
                        return error(QStringLiteral("Queue anchor occurrence was not found"), QStringLiteral("anchor-missing"));
                    }
                    dest = index + 1;
                } else {
                    dest = position ? jsonqt::intVal(*position, -1) : dest;
                }
                if (dest < 0 || dest > static_cast<int>(m_player->queue().size())
                    || (position && jsonqt::intVal(*position, -1) != dest)) {
                    return error(QStringLiteral("Queue destination is invalid or changed"), QStringLiteral("invalid_destination"));
                }
                m_player->insertTracksAt(dest, std::vector<Track>(tracks.cbegin(), tracks.cend()), effectiveActor.toStdString());
            } else {
                const Json *revision = jsonqt::findField(args, "expected_queue_revision");
                if (!queuePrecondition(args).isEmpty()
                    || (revision && jsonqt::int64Val(*revision, -1) != static_cast<qint64>(m_player->queueRevision()))) {
                    return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
                }
                dest = appendIntendedTracks(tracks, effectiveActor);
            }
            scheduleExtensionQueueBackfill();
            Json addedIds = jsonqt::toJsonStringArray(ephemeralIds);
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
                {"undo_depth", m_player->undoDepthForActor(effectiveActor.toStdString())},
            };
        };

        if (!unmanagedPaths.isEmpty()) {
            if (!m_ipc) return error(QStringLiteral("Deferred IPC reply is unavailable"));
            auto ipcCancel = std::make_shared<std::atomic_bool>(false);
            auto deferred = m_ipc->deferReply([ipcCancel] {
                ipcCancel->store(true, std::memory_order_release);
            });
            if (!deferred) {
                if (m_ipc->isCurrentCallDeferralRefused()) return Json::object();
                return error(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            const QStringList requestedUnmanaged = unmanagedPaths;
            admitLocalFiles(m_alive.token(), std::move(unmanagedPaths),
                [this, ipcCancel, deferred = std::move(deferred), error, commitQueueAdd,
                 applyTrackOverrides, resolved = std::move(resolved),
                 overridesBySlot = std::move(overridesBySlot),
                 requestedUnmanaged, unmanagedSlots = std::move(unmanagedSlots)](LocalFileAdmissionResult admitted) mutable {
                    if (ipcCancel->load(std::memory_order_acquire)) return;
                    if (m_shutdownStarted) {
                        deferred(error(QStringLiteral("Runtime is shutting down")));
                        return;
                    }
                    QString firstError = admitted.error;
                    for (qsizetype k = 0; k < requestedUnmanaged.size(); ++k) {
                        const bool ok = k < admitted.items.size() && admitted.items[k].track.has_value()
                            && !admitted.items[k].track->path.empty();
                        if (!ok) {
                            if (firstError.isEmpty() && k < admitted.items.size() && !admitted.items[k].error.isEmpty()) {
                                firstError = admitted.items[k].error;
                            }
                            deferred(error(LocalFileError::formatPlaybackError(resolved.size(), firstError)));
                            return;
                        }
                        const Track &admittedTrack = *admitted.items[k].track;
                        for (const qsizetype slot : unmanagedSlots.value(requestedUnmanaged.at(k))) {
                            if (const auto ovIt = overridesBySlot.constFind(slot); ovIt != overridesBySlot.cend()) {
                                resolved[slot] = applyTrackOverrides(admittedTrack, ovIt.value());
                            } else {
                                resolved[slot] = admittedTrack;
                            }
                        }
                    }
                    QVector<Track> merged;
                    merged.reserve(resolved.size());
                    for (auto &slot : resolved) {
                        if (!slot || slot->path.empty()) {
                            deferred(error(QStringLiteral("A requested queue file is unavailable")));
                            return;
                        }
                        merged.push_back(std::move(*slot));
                    }
                    deferred(commitQueueAdd(std::move(merged)));
                },
                [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
            return Json::object();
        }

        QVector<Track> tracks;
        tracks.reserve(resolved.size());
        for (auto &slot : resolved) {
            if (slot && !slot->path.empty()) tracks.push_back(std::move(*slot));
        }
        return commitQueueAdd(std::move(tracks));
    }
    if (command == QLatin1String("queue-move") || command == QLatin1String("queue-remove")) {
        QVector<int> rows;
        if (const Json *occField = jsonqt::findField(args, "occurrences"); occField && occField->is_array()) {
            for (const auto &item : *occField) {
                const int idx = m_player->indexOfOccurrence(jsonqt::qstrVal(item).toStdString());
                if (idx < 0) return error(QStringLiteral("One or more target queue occurrences were not found"), QStringLiteral("not-found"));
                rows.append(idx);
            }
        } else if (const Json *rowsField = jsonqt::findField(args, "rows"); rowsField && rowsField->is_array()) {
            for (const auto &item : *rowsField) {
                const int idx = jsonqt::intVal(item, -1);
                if (idx < 0 || idx >= static_cast<int>(m_player->queue().size())) {
                    return error(QStringLiteral("Target queue row is out of bounds"), QStringLiteral("not-found"));
                }
                rows.append(idx);
            }
        } else {
            return error(QStringLiteral("Expected \"occurrences\" or \"rows\" array"));
        }
        if (rows.isEmpty()) return error(QStringLiteral("Target row list is empty"));
        const std::vector<int> stdRows(rows.cbegin(), rows.cend());
        if (command == QLatin1String("queue-remove")) {
            const Json *revision = jsonqt::findField(args, "expected_queue_revision");
            if (!queuePrecondition(args).isEmpty() || (revision
                && jsonqt::int64Val(*revision, -1) != static_cast<qint64>(m_player->queueRevision()))) {
                return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
            }
            recordUserQueueRemovals(rows);
            m_player->removeRows(stdRows, effectiveActor.toStdString());
        } else {
            if ((jsonqt::hasField(args, "occurrences") && jsonqt::hasField(args, "rows"))
                || QSet<int>(rows.cbegin(), rows.cend()).size() != rows.size())
                return error(QStringLiteral("Queue move requires unique source occurrences"), QStringLiteral("invalid-request"));
            int dest = -1;
            if (const auto refusal = queueDestination(dest, rows); !refusal.empty()) return refusal;
            m_player->moveRows(stdRows, dest, effectiveActor.toStdString());
        }
        return Json{
            {"status", ipcStatus()},
            {"revision", static_cast<int64_t>(m_player->queueRevision())},
            {"undo_depth", m_player->undoDepthForActor(effectiveActor.toStdString())},
        };
    }
    if (command == QLatin1String("queue-clear")) {
        if (!m_queueSession->detachObservedQueue())
            return error(QStringLiteral("Could not save the playlist draft."), QStringLiteral("playlist-error"));
        clearDynamicQueueContinuation();
        if (jsonqt::boolField(args, "keep_current", false)) {
            m_player->clearKeepingCurrent(effectiveActor.toStdString());
        } else {
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->clearAll(effectiveActor.toStdString());
        }
        return Json{
            {"status", ipcStatus()},
            {"revision", static_cast<int64_t>(m_player->queueRevision())},
            {"undo_depth", m_player->undoDepthForActor(effectiveActor.toStdString())},
        };
    }
    if (command == QLatin1String("queue-replace")) {
        const bool derived = jsonqt::boolField(args, "derived", false);
        QVector<Track> tracks;
        if (derived) {
            const Json *expected = jsonqt::findField(args, "expected_queue_revision");
            if (!expected) {
                return error(QStringLiteral("Derived queue replacement requires a queue revision precondition"),
                             QStringLiteral("missing-precondition"));
            }
            if (!queuePrecondition(args).isEmpty()
                || jsonqt::int64Val(*expected, -1) != static_cast<qint64>(m_player->queueRevision())) {
                return error(QStringLiteral("The queue changed before the derived replacement was applied"),
                             QStringLiteral("stale-precondition"));
            }
            if (const Json *rows = jsonqt::findField(args, "tracks")) {
                if (!rows->is_array() || jsonqt::hasField(args, "paths")
                    || !resolveQueueOccurrences(*rows, m_player->queue(), tracks)) {
                    return error(QStringLiteral("Expected unique current queue occurrences with matching sources"),
                                 QStringLiteral("invalid-request"));
                }
            } else if (const QString err = parseTracksArg(args, tracks, true); !err.isEmpty()) {
                return error(err, QStringLiteral("invalid-request"));
            }
            if (m_coreScanStore && !std::ranges::all_of(tracks, admittedCoreTrack)) {
                return error(QStringLiteral("A requested track cannot be queued"), QStringLiteral("invalid-request"));
            }
        } else {
            if (jsonqt::hasField(args, "tracks") || jsonqt::hasField(args, "paths")) {
                if (const QString err = parseTracksArg(args, tracks); !err.isEmpty()) return error(err);
            }
            hydrateExtensionTracks(tracks);
        }
        const int idx = jsonqt::intField(args, "index", -1);
        const int boundary = jsonqt::intField(args, "boundary", -1);
        const bool recordUndo = jsonqt::boolField(args, "record_undo", true);
        if (!derived) {
            if (!m_queueSession->detachObservedQueue())
                return error(QStringLiteral("Could not save the playlist draft."), QStringLiteral("playlist-error"));
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
        }
        m_player->resetQueue(std::vector<Track>(tracks.cbegin(), tracks.cend()), idx, boundary,
                             derived ? PlayerCore::QueueResetIntent::DerivedEdit
                                     : PlayerCore::QueueResetIntent::IntentionalReplace,
                             effectiveActor.toStdString(), recordUndo);
        scheduleExtensionQueueBackfill();
        return Json{
            {"status", ipcStatus()},
            {"revision", static_cast<int64_t>(m_player->queueRevision())},
            {"undo_depth", m_player->undoDepthForActor(effectiveActor.toStdString())},
        };
    }
    if (command == QLatin1String("queue-undo") || command == QLatin1String("queue-redo")) {
        const QString policyText = jsonqt::qstr(args, "policy").trimmed().toLower();
        const auto policy = (policyText == QLatin1String("refuse-if-would-remove-active"))
            ? PlayerCore::UndoPolicy::RefuseIfWouldRemoveActive
            : PlayerCore::UndoPolicy::PreserveActiveAround;
        const std::string actorStd = effectiveActor.toStdString();
        const auto outcome = command == QLatin1String("queue-undo")
            ? m_player->undoQueueEditForActor(actorStd, policy)
            : m_player->redoQueueEditForActor(actorStd, policy);
        if (outcome.status == PlayerCore::UndoStatus::Conflict) {
            Json out = error(QString::fromStdString(outcome.errorMessage), QString::fromStdString(outcome.errorCode));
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
    if (command == QLatin1String("queue-history")) {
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

    if (command == QLatin1String("portable-prepare") || command == QLatin1String("portable-import")
        || command == QLatin1String("portable-export") || command == QLatin1String("portable-match")
        || command == QLatin1String("portable-matches"))
        return handlePortableIpc(command, args);
    if (command == QLatin1String("genre-settings-edit")) {
        using namespace muzaiten::domain;
        if (!jsonqt::hasField(args, "store_generation"))
            return error(QStringLiteral("Select the running Core generation"));
        GenreSettingsEdit edit;
        const auto term = jsonqt::qstr(args, "term").toStdString();
        const auto action = jsonqt::qstr(args, "action");
        if (action == QLatin1String("set")) {
            edit = EditGenreAlias{term, jsonqt::qstr(args, "canonical").toStdString()};
        } else if (action == QLatin1String("remove")) {
            edit = EditGenreAlias{term, std::nullopt};
        } else if (action == QLatin1String("ignore") || action == QLatin1String("unignore")) {
            edit = EditIgnoredRadioGenre{term, action == QLatin1String("ignore"), true};
        } else {
            return error(QStringLiteral("Invalid genre settings action"));
        }
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Genre settings require a running IPC owner"));
        editGenreSettings(std::move(edit), m_alive.token(), [reply, error](CoreResult<QString> result) {
            reply(result ? Json{{"term", jsonqt::jstr(*result)}}
                         : error(QString::fromStdString(result.error().detail)));
        });
        return Json::object();
    }
    if (command == QStringLiteral("extensions-reports")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Managing reports requires a running instance"));
        m_extensions->manageReports(args, reply);
        return Json::object();
    }
    if (command == QStringLiteral("extensions-install") || command == QStringLiteral("extensions-check-updates")
        || command == QStringLiteral("extensions-install-update")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Extension releases require a running instance"));
        const auto operation = command.endsWith(QLatin1String("check-updates")) ? QStringLiteral("check")
            : command.endsWith(QLatin1String("install-update")) ? QStringLiteral("download") : QStringLiteral("install");
        const Json *adoptLocal = jsonqt::findField(args, "adopt_local");
        const Json *allowOffline = jsonqt::findField(args, "allow_offline_activation");
        if ((adoptLocal && !adoptLocal->is_boolean()) || (allowOffline && !allowOffline->is_boolean())) {
            reply(error(QStringLiteral("Invalid extension release option")));
            return Json::object();
        }
        if (operation != QLatin1String("install") && adoptLocal && adoptLocal->get<bool>()) {
            reply(error(QStringLiteral("--adopt-local is only supported for local installs")));
            return Json::object();
        }
        m_extensions->releaseCommand(operation, args, reply);
        return Json::object();
    }
    if (command == QStringLiteral("extensions-auto-update")) {
        const Json *en = jsonqt::findField(args, "enabled");
        if (!en || !en->is_boolean()) return error(QStringLiteral("Choose on or off"));
        return m_extensions->setAutoUpdate(jsonqt::qstr(args, "id"), en->get<bool>());
    }
    if (command == QStringLiteral("extensions-online-checks")) {
        const Json *en = jsonqt::findField(args, "enabled");
        if (!en || !en->is_boolean()) return error(QStringLiteral("Choose on or off"));
        if (!m_extensions->setOnlineReleaseChecks(en->get<bool>()))
            return error(QStringLiteral("Could not save online check setting"));
        return Json{{"ok", true}, {"online_checks", m_extensions->onlineReleaseChecks()}};
    }
    if (command == QStringLiteral("extensions-update")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Extension updates require a running IPC owner"));
        QStringList grants;
        if (const Json *list = jsonqt::findField(args, "grants")) {
            if (!list->is_array() || list->size() > 64) {
                reply(error(QStringLiteral("Invalid optional extension capabilities")));
                return Json::object();
            }
            for (const auto &grant : *list) {
                if (!grant.is_string() || jsonqt::qstrVal(grant).isEmpty()) {
                    reply(error(QStringLiteral("Invalid optional extension capability")));
                    return Json::object();
                }
                grants.append(jsonqt::qstrVal(grant));
            }
        }
        m_extensions->approveUpdate(jsonqt::qstr(args, "id"), grants, [reply, error](bool ok, QString reason) {
            reply(ok ? Json{{"accepted", true}} : error(reason));
        });
        return Json::object();
    }
    if (command.startsWith(QStringLiteral("extensions-"))) {
        return m_extensions->handleIpc(command, args);
    }
    if (command == QLatin1String("status")) {
        return ipcStatus();
    }
    if (command == QLatin1String("raise")) {
        if (isHeadlessRuntime()) {
            return error(QStringLiteral("Headless runtime has no desktop window to raise"),
                         QStringLiteral("headless-runtime"));
        }
        muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this]() { showWindow(); });
        return status();
    }
    if (command == QLatin1String("play")) {
        m_player->play();
        return status();
    }
    if (command == QLatin1String("pause")) {
        m_player->pause();
        return status();
    }
    if (command == QLatin1String("play-pause")) {
        m_player->togglePlayPause();
        return status();
    }
    if (command == QLatin1String("stop")) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->stop();
        return status();
    }
    if (command == QLatin1String("next")) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->next();
        return status();
    }
    if (command == QLatin1String("prev")) {
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->previous();
        return status();
    }
    if (command == QLatin1String("seek")) {
        if (jsonqt::hasField(args, "offset_ms") || jsonqt::hasField(args, "offsetMs")) {
            const double offset = jsonqt::hasField(args, "offset_ms")
                ? jsonqt::doubleField(args, "offset_ms")
                : jsonqt::doubleField(args, "offsetMs");
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->seekRelative(static_cast<qint64>(offset));
        } else if (jsonqt::hasField(args, "ms")) {
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->seekTo(std::max<qint64>(0, static_cast<qint64>(jsonqt::doubleField(args, "ms"))));
        } else {
            return error(QStringLiteral("seek needs \"ms\" or \"offset_ms\""));
        }
        return status();
    }
    if (command == QLatin1String("volume")) {
        double percent = 0.0;
        if (jsonqt::hasField(args, "percent")) {
            percent = jsonqt::doubleField(args, "percent");
        } else if (jsonqt::hasField(args, "delta_percent") || jsonqt::hasField(args, "deltaPercent")) {
            const double delta = jsonqt::hasField(args, "delta_percent")
                ? jsonqt::doubleField(args, "delta_percent")
                : jsonqt::doubleField(args, "deltaPercent");
            percent = m_player->volume() * 100.0 + delta;
        } else {
            return error(QStringLiteral("volume needs \"percent\" or \"delta_percent\""));
        }
        m_player->setVolume(percent / 100.0);
        return status();
    }
    if (command == QLatin1String("repeat")) {
        const QString modeText = jsonqt::qstr(args, "mode").trimmed().toLower();
        RepeatMode mode = RepeatMode::Off;
        if (modeText == QLatin1String("off")) {
            mode = RepeatMode::Off;
        } else if (modeText == QLatin1String("one")) {
            mode = RepeatMode::One;
        } else if (modeText == QLatin1String("all")) {
            mode = RepeatMode::All;
        } else {
            return error(QStringLiteral("repeat needs \"mode\" of off, one, or all"),
                         QStringLiteral("invalid-mode"));
        }
        m_player->setRepeatMode(mode);
        return status();
    }
    if (command == QLatin1String("shuffle")) {
        const QString modeText = jsonqt::qstr(args, "mode").trimmed().toLower();
        ShuffleMode mode = ShuffleMode::Off;
        if (modeText == QLatin1String("off")) {
            mode = ShuffleMode::Off;
        } else if (modeText == QLatin1String("queue")) {
            mode = ShuffleMode::Queue;
        } else if (modeText == QLatin1String("library")) {
            mode = ShuffleMode::Library;
        } else if (modeText == QLatin1String("radio")) {
            mode = ShuffleMode::Radio;
        } else {
            return error(QStringLiteral("shuffle needs \"mode\" of off, queue, library, or radio"),
                         QStringLiteral("invalid-mode"));
        }
        m_player->setShuffleMode(mode);
        return status();
    }
    if (command == QLatin1String("queue") || command == QLatin1String("queue-slice")) {
        QueueSliceSpec slice;
        const Json tracks = ipcQueueSlice(args, command == QLatin1String("queue-slice"), slice);
        const qint64 queueRev = static_cast<qint64>(m_player ? m_player->queueRevision() : 0);
        Json out{
            {"queue_can_generate", queueCanGenerate()},
            {"queue_continuation_kind", jsonqt::jstr(queueContinuationKind())},
            {"queue_autoplay_source", jsonqt::jstr(queueAutoplaySource())},
            {"queue_autoplay_source_id", jsonqt::jstr(queueAutoplaySourceId())},
            {"queue_autoplay_preference", jsonqt::jstr(queueAutoplayPreference())},
            {"queue_autoplay_label", jsonqt::jstr(queueAutoplayLabel())},
            {"queue_autoplay_reason", jsonqt::jstr(queueAutoplayReason())},
            {"queue_autoplay_sources", queueAutoplaySourcesJson()},
            {"queue_autoplay_run", jsonqt::jstr(queueAutoplayRun())},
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
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out["generation"] = jsonqt::jstr(gen);
        }
        return out;
    }
    if (command == QLatin1String("queue-jump")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const auto &queue = m_player->queue();
        int index = jsonqt::intField(args, "index", -1);
        if (jsonqt::hasField(args, "occurrence")) {
            const auto occurrence = jsonqt::qstr(args, "occurrence").toStdString();
            const auto row = std::ranges::find(queue, occurrence, &Track::queueOccurrenceId);
            if (jsonqt::hasField(args, "index") || occurrence.empty() || row == queue.end())
                return error(QStringLiteral("Unknown or ambiguous queue occurrence"));
            index = static_cast<int>(row - queue.begin());
        }
        if (index < 0 || index >= static_cast<int>(m_player->queue().size())) {
            return error(QStringLiteral("queue-jump needs \"index\" in 0..%1").arg(static_cast<int>(m_player->queue().size()) - 1));
        }
        m_output->invalidatePendingTransport();
        m_playbackStateKeeper->invalidateResume();
        m_player->playAt(index, true, false, /*explicitJump=*/true);
        return status();
    }
    if (command == QLatin1String("search")) {
        if (m_runtimeIpcV2 != nullptr) {
            if (auto handled = m_runtimeIpcV2->dispatch(command, args, effectiveActor, effectiveCommandId)) {
                return *handled;
            }
        }
        const QString text = jsonqt::qstr(args, "query").trimmed();
        if (text.isEmpty()) {
            return error(QStringLiteral("search needs a non-empty \"query\""));
        }
        const int limit = std::clamp(jsonqt::intField(args, "limit", 50), 1, 500);
        Json results = Json::array();
        if (m_selectedHistory) {
            if (!m_database->beginTransaction()) return error(QStringLiteral("Search snapshot is unavailable"));
            const auto rollback = muzaiten::native::makeScopeGuard([this] { m_database->rollbackTransaction(); });
            try {
                const Search::SelectedSearchSource source(*m_database, m_selectedHistory->corePath());
                Search::SearchIndex index;
                index.append(source.read([] { return false; }));
                for (const auto &match : index.match(Search::SearchQuery::parse(text.toStdString()), false)) {
                    if (static_cast<int>(results.size()) == limit) break;
                    results.push_back(trackJson(Search::trackFromRecord(match.rec)));
                }
            } catch (const std::exception &) {
                return error(QStringLiteral("Core search is unavailable"));
            }
        } else {
            for (const Track &track : m_database->searchTracksLike(text.toStdString(), limit)) results.push_back(trackJson(track));
        }
        return Json{{"results", std::move(results)}};
    }
    const auto portableTarget = [&]() -> std::pair<QString, QString> {
        std::pair<QString, QString> result;
        for (const char *key : {"recording", "file", "occurrence", "playlist"}) {
            if (!jsonqt::hasField(args, key)) continue;
            if (!result.first.isEmpty()) return {QStringLiteral("ambiguous"), {}};
            result = {QString::fromLatin1(key), jsonqt::qstr(args, key)};
        }
        return result;
    };
    if (command == QLatin1String("play-extension")) {
        const MediaRef ref{jsonqt::qstr(args, "extension").toStdString(), jsonqt::qstr(args, "item").toStdString()};
        Track track;
        track.path = ref.toUri();
        if (track.path.empty()) return error(QStringLiteral("Invalid extension or item ID"));
        const auto route = serviceRouting()->routeTrack(track);
        if (route.status != ServiceRouteResult::Status::Routed && route.status != ServiceRouteResult::Status::ConnectionsLoading)
            return error(route.message.empty() ? QStringLiteral("Extension playback is unavailable") : QString::fromStdString(route.message));
        return submitQueueTracks({track}, QueuePlacement::Append, true, 0, effectiveActor);
    }
    if (command == QLatin1String("play-file") || command == QLatin1String("enqueue")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const bool enqueue = command == QLatin1String("enqueue");
        PlayIntent playIntent = PlayIntent::Default;
        if (const Json *placementVal = jsonqt::findField(args, "placement")) {
            if (!placementVal->is_string()) {
                return error(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
            }
            const auto parsed = parsePlayIntent(jsonqt::qstrVal(*placementVal));
            if (!parsed) {
                return error(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
            }
            playIntent = *parsed;
        }
        const auto [kind, id] = portableTarget();
        QVector<Track> tracks;
        if (!kind.isEmpty()) {
            if (jsonqt::hasField(args, "path") || jsonqt::hasField(args, "paths"))
                return error(QStringLiteral("Use one portable target or local paths"));
            if (!enqueue && m_selectedHistory && kind == QLatin1String("occurrence"))
                return dispatchIpcCommand(QStringLiteral("queue-jump"), args, effectiveActor, effectiveCommandId);
            tracks = portableTracks(kind, id);
            if (tracks.isEmpty()) return error(QStringLiteral("Portable playback target is unavailable"));
        } else {
            QStringList requestedPaths;
            if (enqueue) {
                const auto paths = jsonqt::fieldArray(args, "paths");
                if (paths.empty()) return error(QStringLiteral("enqueue needs a non-empty paths array"));
                requestedPaths.reserve(static_cast<qsizetype>(paths.size()));
                for (const auto &path : paths) requestedPaths.push_back(jsonqt::qstrVal(path));
            } else {
                requestedPaths.push_back(jsonqt::qstr(args, "path"));
            }
            const auto sources = radioSources();
            if (m_selectedHistory) {
                QVector<std::optional<Track>> resolved(requestedPaths.size());
                QVector<qsizetype> unmanagedIndices;
                QStringList unmanagedPaths;
                for (qsizetype i = 0; i < requestedPaths.size(); ++i) {
                    const QString &input = requestedPaths.at(i);
                    const std::string inputStd = input.toStdString();
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.empty()) {
                        resolved[i] = std::move(track);
                    } else if (!inputStd.empty() && TrackJson::publicPath(inputStd) == inputStd && !isExtensionMedia(inputStd)) {
                        unmanagedIndices.push_back(i);
                        unmanagedPaths.push_back(input);
                    }
                }
                if (!unmanagedPaths.isEmpty()) {
                    auto ipcCancel = std::make_shared<std::atomic_bool>(false);
                    auto deferred = m_ipc->deferReply([ipcCancel] {
                        ipcCancel->store(true, std::memory_order_release);
                    });
                    if (!deferred) return error(QStringLiteral("Deferred IPC reply is unavailable"));
                    const bool next = enqueue && jsonqt::boolField(args, "next");
                    const bool play = jsonqt::boolField(args, "play") && enqueue;
                    const bool hasExpectedRevision = jsonqt::hasField(args, "revision");
                    const qint64 expectedRevision = jsonqt::int64Field(args, "revision", -1);
                    const qsizetype requestedCount = requestedPaths.size();
                    admitLocalFiles(m_alive.token(), std::move(unmanagedPaths),
                        [this, ipcCancel, deferred = std::move(deferred), error, enqueue, next, play, playIntent,
                         effectiveActor, hasExpectedRevision, expectedRevision, requestedCount,
                         resolved = std::move(resolved),
                         unmanagedIndices = std::move(unmanagedIndices)](LocalFileAdmissionResult admitted) mutable {
                            if (ipcCancel->load(std::memory_order_acquire)) return;
                            if (m_shutdownStarted) {
                                deferred(error(QStringLiteral("Runtime is shutting down")));
                                return;
                            }
                            if (hasExpectedRevision && (expectedRevision < 0
                                || static_cast<quint64>(expectedRevision) != m_player->queueRevision())) {
                                deferred(error(QStringLiteral("Queue revision is stale or invalid")));
                                return;
                            }
                            QString firstError = admitted.error;
                            for (qsizetype k = 0; k < unmanagedIndices.size() && k < admitted.items.size(); ++k) {
                                if (admitted.items[k].track) {
                                    resolved[unmanagedIndices[k]] = std::move(*admitted.items[k].track);
                                } else if (firstError.isEmpty() && !admitted.items[k].error.isEmpty()) {
                                    firstError = admitted.items[k].error;
                                }
                            }
                            QVector<Track> merged;
                            merged.reserve(resolved.size());
                            for (auto &slot : resolved) {
                                if (slot && !slot->path.empty()) merged.push_back(std::move(*slot));
                            }
                            if (merged.isEmpty()) {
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
                for (const QString &input : requestedPaths) {
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.empty()) tracks.push_back(std::move(track));
                }
            }
            if (tracks.isEmpty()) {
                QString reason;
                if (!m_selectedHistory) {
                    const auto enabledRoots = m_database
                        ? LocalCatalogue::configuredLocalRoots(*m_database, {})
                        : std::optional<std::vector<std::string>>{};
                    for (const QString &input : requestedPaths) {
                        reason = LocalFileError::probePathReason(input, enabledRoots);
                        if (!reason.isEmpty()) break;
                    }
                }
                return error(LocalFileError::formatPlaybackError(requestedPaths.size(), reason));
            }
        }
        if (tracks.isEmpty()) {
            return error(LocalFileError::formatPlaybackError(1, {}));
        }
        const bool next = enqueue && jsonqt::boolField(args, "next");
        const bool play = jsonqt::boolField(args, "play") && enqueue;
        const bool isPortablePlaylist = kind == QLatin1String("playlist");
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
    if (command == QLatin1String("rate") || command == QLatin1String("prefer")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const bool prefer = command == QLatin1String("prefer");
        const auto preference = jsonqt::qstr(args, "preference");
        if (prefer && preference != QLatin1String("like") && preference != QLatin1String("dislike")
            && preference != QLatin1String("clear")) return error(QStringLiteral("prefer needs like, dislike, or clear"));
        const auto [kind, id] = portableTarget();
        if (!m_selectedHistory && (prefer || !kind.isEmpty()))
            return error(QStringLiteral("Portable annotations require a Core generation"));
        int rating = -1;
        if (!prefer && !jsonqt::boolField(args, "clear")) {
            rating = jsonqt::hasField(args, "rating")
                ? jsonqt::intField(args, "rating", -1)
                : jsonqt::intField(args, "rating0To100", -1);
            if (rating < 0 || rating > 100) return error(QStringLiteral("rate needs a rating in 0..100 or clear"));
        }
        Track rated;
        QString recording;
        if (kind.isEmpty()) {
            const QString pathArg = jsonqt::qstr(args, "path");
            const std::string pathArgStd = pathArg.toStdString();
            const QString connArg = jsonqt::qstr(args, "extension_connection_id").trimmed();
            const std::string connArgStd = connArg.toStdString();
            if (!pathArg.isEmpty()) {
                if (isExtensionMedia(pathArgStd)) {
                    const auto sameExtensionUri = [](const std::string &a, const std::string &b) -> bool {
                        if (a == b) return true;
                        const auto ra = MediaRef::fromUri(a);
                        const auto rb = MediaRef::fromUri(b);
                        return ra && rb && ra->extensionId == rb->extensionId && ra->item == rb->item;
                    };
                    QVector<Track> candidates;
                    QVector<Track> publicRouteCandidates;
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
                    if (candidates.isEmpty() && !publicRouteCandidates.isEmpty()) {
                        candidates = std::move(publicRouteCandidates);
                    }
                    if (candidates.isEmpty()) {
                        return error(QStringLiteral("Unknown track path to annotate"), QStringLiteral("not-found"));
                    }
                    if (connArg.isEmpty() && candidates.size() > 1) {
                        const auto routing = serviceRouting();
                        QSet<QString> owners;
                        for (const Track &cand : candidates) {
                            QString owner;
                            if (const auto key = extensionTrackOwnerKey(cand, routing.get()); key && key->valid()) {
                                owner = key->isPublic()
                                    ? QStringLiteral("public")
                                    : QStringLiteral("acct:%1").arg(QString::fromStdString(key->account));
                            } else if (!cand.extensionConnectionId.empty()) {
                                owner = QStringLiteral("conn:%1").arg(QString::fromStdString(cand.extensionConnectionId));
                            } else if (cand.extensionListing && cand.extensionListing->accountScoped
                                       && !cand.extensionListing->ownerAccount.empty()) {
                                owner = QStringLiteral("owner:%1").arg(QString::fromStdString(cand.extensionListing->ownerAccount));
                            } else {
                                owner = QStringLiteral("default");
                            }
                            owners.insert(owner);
                        }
                        if (owners.size() > 1) {
                            return error(QStringLiteral("Ambiguous extension track across multiple accounts; specify extension_connection_id"),
                                         QStringLiteral("ambiguous"));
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
                        rated = m_database->trackForPath(cleanPath(pathArg).toStdString());
                    }
                    if (rated.path.empty()) {
                        return error(QStringLiteral("Unknown track path to annotate"), QStringLiteral("not-found"));
                    }
                }
                if (rated.hasServiceSource() && !rated.localCatalogue) {
                    QVector<Track> batch{std::move(rated)};
                    hydrateExtensionTracks(batch);
                    rated = std::move(batch.front());
                }
            } else {
                rated = m_player->currentTrack();
                if (rated.path.empty()) return error(QStringLiteral("No current track to annotate"));
                if (!connArgStd.empty() && rated.extensionConnectionId != connArgStd) {
                    return error(QStringLiteral("Unknown track path to annotate"), QStringLiteral("not-found"));
                }
            }
        } else if (kind == QLatin1String("recording") && !id.isEmpty() && id.size() <= 128) {
            recording = id;
        } else if (kind == QLatin1String("file") || kind == QLatin1String("occurrence")) {
            const auto tracks = portableTracks(kind, id);
            if (tracks.isEmpty()) return error(QStringLiteral("Unknown portable annotation target"));
            rated = tracks.front();
        } else {
            return error(QStringLiteral("Invalid portable annotation target"));
        }
        if (m_selectedHistory) {
            auto reply = m_ipc->deferReply();
            if (!reply) return error(QStringLiteral("Deferred IPC reply is unavailable"));
            const auto revision = jsonqt::int64Field(args, "revision", -1);
            const auto queueRevision = revision >= 0
                ? std::optional(m_player->queueRevisionFence(static_cast<quint64>(revision)))
                : std::nullopt;
            editPortableAnnotation(rated, recording, prefer ? preference : QString(), rating,
                [reply = std::move(reply)](Json outcome) { if (reply) reply(outcome); }, queueRevision);
            return Json::object();
        }
        const auto oldRating = m_database->trackRatingSnapshot(rated.path);
        bool ok = false;
        if (rating >= 0) {
            ok = m_database->setUserTrackRating(rated.path, rating);
            if (ok) {
                m_database->setPendingTrackRatingWrite(rated.path, rating, "pending");
            }
        } else {
            ok = m_database->clearUserTrackRating(rated.path);
            if (ok) {
                m_database->clearPendingTrackRatingWrite(rated.path);
            }
        }
        if (!ok) {
            return error(QStringLiteral("rate failed: %1").arg(QString::fromStdString(m_database->lastError())));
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
                          QStringLiteral("ipc"));
        m_player->updateTrackRating(rated.path, rating >= 0 ? rating : rated.rating0To100, rating >= 0);
        if (m_runtimeIpcV2 != nullptr) {
            m_runtimeIpcV2->notifyRatingChanged(QString::fromStdString(rated.path), rating >= 0 ? rating : rated.rating0To100);
        }
        return status();
    }
    if (command == QLatin1String("scrobble-backfill")) {
        const QString service = jsonqt::qstr(args, "service").trimmed().toLower();
        if (service == QLatin1String("cancel")) {
            cancelBackfill();
            return Json{{"backfill", "cancel-requested"}};
        }
        if (service == QLatin1String("reset")) {
            const QString target = jsonqt::qstr(args, "target").trimmed().toLower();
            const QString result = resetBackfill(target);
            if (result == QLatin1String("unknown-service")) {
                return error(QStringLiteral("scrobble-backfill reset needs a service: listenbrainz or lastfm"));
            }
            if (result == QLatin1String("already-running")) {
                return error(QStringLiteral("cannot reset while a backfill is running; cancel it first"));
            }
            if (result == QLatin1String("history-unavailable")) {
                return error(QStringLiteral("listen history store is unavailable"));
            }
            return Json{{"backfill", jsonqt::jstr(result)}, {"service", jsonqt::jstr(target)}};
        }
        if (service == QLatin1String("status")) {
            const BackfillStatus current = backfillStatus();
            return Json{
                {"service", jsonqt::jstr(current.service)},
                {"running", current.running},
                {"processed", current.processed},
                {"inserted", current.inserted},
                {"reachedTs", static_cast<double>(current.reachedTs)},
                {"totalListens", static_cast<double>(current.totalListens)},
                {"message", jsonqt::jstr(current.lastMessage)},
            };
        }
        const QString result = startBackfill(service);
        if (result == QLatin1String("unknown-service")) {
            return error(QStringLiteral("scrobble-backfill needs \"service\": \"listenbrainz\", \"lastfm\", \"status\", or \"cancel\""));
        }
        return Json{{"backfill", jsonqt::jstr(result)}, {"service", jsonqt::jstr(service)}};
    }
    const auto cancelDeferredRadio = [this](quint64 preparationId) {
        cancelRadioStartPreparation(preparationId);
    };
    if (command == QLatin1String("start-taste-radio")) {
        const QString name = jsonqt::qstr(args, "name");
        if (!TasteProfiles::validName(name.toStdString())) {
            return error(QStringLiteral("start-taste-radio needs a local seed name."));
        }
        int timeoutMs = 0;
        QString timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        const QString unavailable = QStringLiteral("unavailable-taste-seed");
        DeferredRadioReply reply(m_loop, m_alive.token(), m_ipc, QStringLiteral("radio"), unavailable,
                                 cancelDeferredRadio, timeoutMs, m_ipcDeferredFinalizer, &m_activeDeferredRadioDeadlines);
        if (reply.refusedDeferral()) {
            return error(QStringLiteral("Too many pending deferred replies on this connection"),
                         QStringLiteral("client-backpressure"));
        }
        switch (startTasteRadio(name, reply.hooks())) {
        case TasteRadioStart::Started:
            return reply.accepted(m_radioStartPreparationId);
        case TasteRadioStart::TooLarge:
            return reply.refused(QStringLiteral("taste-seed-too-large"));
        case TasteRadioStart::Unavailable:
            break;
        }
        return reply.refused(unavailable);
    }
    if (command == QLatin1String("start-radio")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const auto [kind, id] = portableTarget();
        QString path;
        if (kind.isEmpty()) {
            const auto input = jsonqt::qstr(args, "path");
            const std::string inputStd = input.toStdString();
            if (!inputStd.empty() && TrackJson::publicPath(inputStd) == inputStd && !isExtensionMedia(inputStd))
                path = absoluteFilePath(input);
        } else if (!jsonqt::hasField(args, "path") && (kind == QLatin1String("file") || kind == QLatin1String("recording"))) {
            const auto tracks = portableTracks(kind, id);
            if (!tracks.isEmpty()) path = QString::fromStdString(tracks.front().path);
        }
        if (path.isEmpty()) return error(QStringLiteral("start-radio needs a library path or playable portable key"));
        const bool started = startRadio(path);
        return Json{{"radio", started ? "started" : "unknown-track"}};
    }
    if (command == QLatin1String("start-artist-radio")) {
        const QString artist = jsonqt::qstr(args, "artist").trimmed();
        if (artist.isEmpty()) {
            return error(QStringLiteral("start-artist-radio needs an \"artist\""));
        }
        int timeoutMs = 0;
        QString timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        DeferredRadioReply reply(m_loop, m_alive.token(), m_ipc, QStringLiteral("radio"), QStringLiteral("unknown-artist"),
                                 cancelDeferredRadio, timeoutMs, m_ipcDeferredFinalizer, &m_activeDeferredRadioDeadlines);
        if (reply.refusedDeferral()) {
            return error(QStringLiteral("Too many pending deferred replies on this connection"),
                         QStringLiteral("client-backpressure"));
        }
        return startArtistRadio(artist, reply.hooks())
            ? reply.accepted(m_radioStartPreparationId)
            : reply.refused(QStringLiteral("unknown-artist"));
    }
    if (command == QLatin1String("start-mix")) {
        const QString mode = jsonqt::qstr(args, "mode").trimmed().toLower();
        if (!RadioMix::modeFromString(mode.toStdString())) {
            return Json{{"mix", "unknown-mode"}};
        }
        int timeoutMs = 0;
        QString timeoutError;
        if (!parseDeferredRadioTimeoutMs(args, &timeoutMs, &timeoutError)) {
            return error(timeoutError);
        }
        DeferredRadioReply reply(m_loop, m_alive.token(), m_ipc, QStringLiteral("mix"), QStringLiteral("empty-pool"),
                                 cancelDeferredRadio, timeoutMs, m_ipcDeferredFinalizer, &m_activeDeferredRadioDeadlines);
        if (reply.refusedDeferral()) {
            return error(QStringLiteral("Too many pending deferred replies on this connection"),
                         QStringLiteral("client-backpressure"));
        }
        return startMix(mode, reply.hooks())
            ? reply.accepted(m_radioStartPreparationId)
            : reply.refused(QStringLiteral("empty-pool"));
    }
    if (command == QLatin1String("radio-reasons")) {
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
                    auto keys = jsonqt::fieldObject(display, "portable");
                    if (repeatedPaths.contains(reason.path)) keys.erase("occurrence_id");
                    if (!keys.empty()) pick["portable"] = std::move(keys);
                    if (const Json *artistVal = jsonqt::findField(display, "artist")) pick["artist"] = *artistVal;
                    if (const Json *titleVal = jsonqt::findField(display, "title")) pick["title"] = *titleVal;
                }
                picks.push_back(std::move(pick));
            }
        }
        return Json{
            {"active", static_cast<bool>(m_radioSession)},
            {"kind", jsonqt::jstr(m_radioSessionKind)},
            {"picks", std::move(picks)},
        };
    }
    if (command == QLatin1String("stop-radio")) {
        stopRadio();
        return Json{{"radio", "stopped"}};
    }
    if (m_runtimeIpcV2 != nullptr) {
        if (auto handled = m_runtimeIpcV2->dispatch(command, args, effectiveActor, effectiveCommandId)) {
            return *handled;
        }
    }
    return error(QStringLiteral("unknown command \"%1\"").arg(command));
}

