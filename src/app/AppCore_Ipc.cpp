#include "app/AppCoreInternal.h"

namespace {

using namespace muzaiten::app_core_detail;

constexpr int kDefaultDeferredRadioTimeoutMs = 30000;
constexpr int kMaxDeferredRadioTimeoutMs = 300000;

bool parseDeferredRadioTimeoutMs(const QJsonObject &args, int *outMs, QString *outError)
{
    if (!args.contains(QStringLiteral("timeout_ms"))) {
        *outMs = kDefaultDeferredRadioTimeoutMs;
        return true;
    }
    const QJsonValue value = args.value(QStringLiteral("timeout_ms"));
    if (!value.isDouble()) {
        *outError = QStringLiteral("timeout_ms must be a positive number");
        return false;
    }
    const double ms = value.toDouble();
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
                       std::function<QJsonObject(QJsonObject)> finalizeReply = {},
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
            state->deliver(QJsonObject{{state->key, word}});
        };
        return hooks;
    }

    QJsonObject accepted(quint64 preparationId) const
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
            return {};
        }
        return QJsonObject{{m_key, QStringLiteral("started")}};
    }

    QJsonObject refused(const QString &word) const
    {
        const QJsonObject payload{{m_key, word}};
        if (m_state) {
            if (!m_state->replied) {
                m_state->stopTimer();
                m_state->replied = true;
                m_state->deliver(payload);
            }
            return {};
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
        std::function<QJsonObject(QJsonObject)> finalizeReply;
        std::unordered_map<quint64, int> *activeDeadlines = nullptr;
        QString key;
        QString unavailable;
        quint64 preparationId = 0;
        bool committed = false;
        bool disconnected = false;
        bool timedOut = false;
        bool replied = false;

        void deliver(QJsonObject payload)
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
                deliver(QJsonObject{{QStringLiteral("error"),
                                    QStringLiteral("radio start timed out")}});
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
bool resolveQueueOccurrences(const QJsonArray &rows, const QVector<Track> &queue, QVector<Track> &out)
{
    QHash<QString, const Track *> remaining;
    remaining.reserve(queue.size());
    for (const Track &track : queue) {
        if (!track.queueOccurrenceId.isEmpty()) remaining.insert(track.queueOccurrenceId, &track);
    }
    out.reserve(rows.size());
    for (const auto &row : rows) {
        const auto requested = row.toObject();
        const auto *track = remaining.take(requested.value(QStringLiteral("occurrence_id")).toString());
        if (!track || track->path.isEmpty() || requested.value(QStringLiteral("path")) != track->path)
            return false;
        const auto live = trackJson(*track);
        for (const auto &key : {QStringLiteral("portable"), QStringLiteral("source_file"),
                                QStringLiteral("source_version"), QStringLiteral("source_album"),
                                QStringLiteral("source_track"), QStringLiteral("extension_connection_id"),
                                QStringLiteral("extension_id")}) {
            if (requested.contains(key) && requested.value(key) != live.value(key)) return false;
        }
        out.append(*track);
    }
    return true;
}

QJsonArray reasonComponentsJson(const QList<TrackScorer::Component> &components)
{
    QJsonArray array;
    for (const TrackScorer::Component &component : components) {
        array.append(QJsonObject{
            {QStringLiteral("name"), component.name},
            {QStringLiteral("value"), component.value},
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

QJsonObject AppCore::ipcPromptJson() const
{
    if (!m_output) return {};
    const auto active = m_output->activePrompt();
    if (!active.has_value()) return {};
    QJsonArray allowedTiers;
    for (const auto tier : active->allowedTiers) {
        allowedTiers.append(muzaiten::accessTierName(tier));
    }
    return {
        {QStringLiteral("request_id"), static_cast<qint64>(active->requestId)},
        {QStringLiteral("kind"), QStringLiteral("dsd-takeover")},
        {QStringLiteral("device_label"), active->deviceLabel},
        {QStringLiteral("issued_monotonic_ms"), static_cast<qint64>(active->issuedMonotonicMs)},
        {QStringLiteral("deadline_monotonic_ms"), static_cast<qint64>(active->deadlineMonotonicMs)},
        {QStringLiteral("default_action"), active->defaultAction == muzaiten::RuntimePrompt::Action::Accept
            ? QStringLiteral("accept") : QStringLiteral("decline")},
        {QStringLiteral("allowed_tiers"), allowedTiers},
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
    const QJsonObject payload{
        {QStringLiteral("requested"), true},
        {QStringLiteral("drained"), true},
        {QStringLiteral("clean"), clean},
        {QStringLiteral("exit_code"), clean ? 0 : 1},
        {QStringLiteral("pid"), static_cast<qint64>(::getpid())},
    };
    for (const auto &reply : replies) {
        if (reply) reply(payload);
    }
}

QJsonObject AppCore::ipcRuntimeInfo() const
{
    bool startupComplete = m_startupComplete.load(std::memory_order_acquire);
    if (!startupComplete) {
        const QJsonArray rows = TimingHistory::instance().timeline();
        for (auto it = rows.end(); it != rows.begin();) {
            const QJsonObject row = (*--it).toObject();
            if (row.value(QStringLiteral("phase")).toString() == QLatin1String("runtime_ready")) {
                startupComplete = row.value(QStringLiteral("ok")).toBool();
                break;
            }
        }
    }
    const QString stateDir = !m_ipcStateDir.isEmpty()
        ? m_ipcStateDir
        : AppPaths::stateDir(m_stores.profile(), false);
    const QString version = QString::fromLatin1(muzaiten::buildVersion);
    return {
        {QStringLiteral("protocol_version"), RuntimeIpcV2::kProtocolVersion},
        {QStringLiteral("multiplexed_requests"), true},
        {QStringLiteral("v2_capabilities"), RuntimeIpcV2::v2Capabilities()},
        {QStringLiteral("pid"), static_cast<qint64>(::getpid())},
        {QStringLiteral("headless"), isHeadlessRuntime()},
        {QStringLiteral("version"), version},
        {QStringLiteral("profile"), IpcSocket::profileId(stateDir)},
        {QStringLiteral("generation"), ipcStoreGeneration()},
        {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
        {QStringLiteral("startup_complete"), startupComplete},
        {QStringLiteral("runtime_socket"), m_ipc ? m_ipc->serverPath() : QString{}},
        {QStringLiteral("connected_clients"), m_ipc ? m_ipc->connectedClientCount() : 0},
        {QStringLiteral("queue_total_count"), m_player ? static_cast<int>(m_player->queue().size()) : 0},
    };
}

QHash<QString, QString> AppCore::corePreferencesForTracks(const QVector<Track> &tracks, int offset, int end) const
{
    using namespace muzaiten::domain;
    QHash<QString, QString> out;
    if (!m_selectedHistory || tracks.isEmpty()) return out;
    const int beginIdx = std::clamp(offset, 0, static_cast<int>(tracks.size()));
    const int endIdx = end < 0
        ? static_cast<int>(tracks.size())
        : std::clamp(end, beginIdx, static_cast<int>(tracks.size()));
    if (beginIdx >= endIdx) return out;

    std::vector<std::string> subjects;
    QHash<QString, QStringList> subjectPaths;
    for (int i = beginIdx; i < endIdx; ++i) {
        const Track &track = tracks.at(i);
        if (track.hasCorePreference || track.path.isEmpty() || !track.localCatalogue) continue;
        const QString subj = !track.localCatalogue->canonicalRecording.isEmpty()
            ? track.localCatalogue->canonicalRecording
            : track.localCatalogue->recording;
        if (subj.isEmpty()) continue;
        auto &paths = subjectPaths[subj];
        if (paths.isEmpty()) subjects.push_back(subj.toStdString());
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
        const QString key = QString::fromStdString(subjects[s]);
        for (const QString &path : subjectPaths.value(key)) {
            out.insert(path, value);
        }
    }
    return out;
}

QJsonArray AppCore::ipcQueueArray() const
{
    QJsonArray tracks;
    if (!m_player) return tracks;
    const auto &queue = m_player->queue();
    const QHash<QString, QString> prefs = corePreferencesForTracks(queue);
    RuntimeIpcV2::TrackJsonContext ctx;
    ctx.radioPickPaths = &m_radioPickPaths;
    ctx.preferences = prefs.isEmpty() ? nullptr : &prefs;
    ctx.generatedOccurrenceIds = m_queueSession ? &m_queueSession->generatedOccurrenceIds() : nullptr;
    ctx.core = this;
    for (int i = 0; i < queue.size(); ++i) {
        const auto &track = queue.at(i);
        auto json = trackJson(track, i, &ctx);
        if (m_runtimeIpcV2) {
            m_runtimeIpcV2->addTrackNavigation(json, track);
            m_runtimeIpcV2->addQueueTrackIndicators(json, track, i, m_player->queueIndex(),
                                                     m_player->playNextInsertIndex());
        }
        tracks.append(std::move(json));
    }
    return tracks;
}

QJsonArray AppCore::ipcQueueSlice(const QJsonObject &args, bool defaultSliced, QueueSliceSpec &spec) const
{
    constexpr int kMaxSliceLimit = 1000;
    constexpr int kDefaultSliceLimit = 200;

    const int total = m_player ? static_cast<int>(m_player->queue().size()) : 0;
    const bool hasOffset = args.contains(QStringLiteral("offset"));
    const bool hasLimit = args.contains(QStringLiteral("limit"));
    const bool aroundCurrent = args.value(QStringLiteral("around_current")).toBool(false);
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
        ? args.value(QStringLiteral("limit")).toInteger(kDefaultSliceLimit)
        : kDefaultSliceLimit;
    const int limit = static_cast<int>(std::clamp<qint64>(rawLimit, 0, kMaxSliceLimit));

    int offset = 0;
    if (aroundCurrent) {
        const int current = m_player ? m_player->queueIndex() : -1;
        const int anchor = (current >= 0 && current < total) ? current : 0;
        const int maxStart = std::max(0, total - limit);
        offset = std::clamp(anchor - (limit / 2), 0, maxStart);
    } else {
        const qint64 rawOffset = args.value(QStringLiteral("offset")).toInteger(0);
        offset = static_cast<int>(std::clamp<qint64>(rawOffset, 0, total));
    }

    const int end = std::min(total, offset + limit);
    spec.offset = offset;
    spec.limit = limit;
    spec.hasMore = end < total;

    QJsonArray tracks;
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
        tracks.append(std::move(json));
    }
    return tracks;
}

void AppCore::publishIpcCoveringDelta(const QString &domain, const QStringList &changedKeys,
                                      const QString &actorId, quint64 commandId)
{
    if (!m_ipc) return;
    QJsonObject delta{
        {QStringLiteral("type"), QStringLiteral("delta")},
        {QStringLiteral("domain"), domain},
        {QStringLiteral("revision"), static_cast<qint64>(m_ipcEffectWatermark)},
        {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
        {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
        {QStringLiteral("queue_size"), static_cast<int>(m_player ? m_player->queue().size() : 0)},
        {QStringLiteral("queue_index"), m_player ? m_player->queueIndex() : -1},
        {QStringLiteral("current_occurrence_id"), m_player ? m_player->currentOccurrenceId() : QString{}},
        {QStringLiteral("changed_keys"), QJsonArray::fromStringList(changedKeys)},
        {QStringLiteral("status"), ipcStatus()},
    };
    if (!actorId.isEmpty()) delta.insert(QStringLiteral("actor_id"), actorId);
    if (commandId != 0) delta.insert(QStringLiteral("command_id"), static_cast<qint64>(commandId));
    m_ipc->publishEvent(domain, m_ipcEffectWatermark, delta);
}

void AppCore::publishIpcMilestone(const QString &stage, quint64 commandId, const QString &actorId,
                                  quint64 watermark, const QString &playInstanceId,
                                  const QString &supersededBy, quint64 supersededByCommandId,
                                  const QString &reportingSessionId,
                                  const QString &errorCode, const QString &errorMessage)
{
    if (!m_ipc) return;
    QJsonObject milestone{
        {QStringLiteral("type"), QStringLiteral("milestone")},
        {QStringLiteral("domain"), QStringLiteral("milestones")},
        {QStringLiteral("stage"), stage},
        {QStringLiteral("effect_watermark"), static_cast<qint64>(watermark)},
        {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
        {QStringLiteral("actor_id"), actorId},
    };
    if (commandId != 0) milestone.insert(QStringLiteral("command_id"), static_cast<qint64>(commandId));
    if (!playInstanceId.isEmpty()) milestone.insert(QStringLiteral("play_instance_id"), playInstanceId);
    if (!supersededBy.isEmpty()) milestone.insert(QStringLiteral("superseded_by_play_instance_id"), supersededBy);
    if (supersededByCommandId != 0) milestone.insert(QStringLiteral("superseded_by_command_id"), static_cast<qint64>(supersededByCommandId));
    if (!reportingSessionId.isEmpty()) milestone.insert(QStringLiteral("reporting_session_id"), reportingSessionId);
    if (!errorCode.isEmpty()) milestone.insert(QStringLiteral("error_code"), errorCode);
    if (!errorMessage.isEmpty()) milestone.insert(QStringLiteral("error"), errorMessage);
    m_ipc->publishEvent(QStringLiteral("milestones"), watermark, milestone);
}

QJsonObject AppCore::ipcDiagnosticStatus() const
{
    QJsonObject ipcDiag = m_ipc ? m_ipc->diagnosticsJson(m_ipcEffectWatermark) : QJsonObject{};
    QJsonArray pins = ipcDiag.value(QStringLiteral("external_pins")).toArray();
    if (const auto transfer = m_portableActive.lock()) {
        pins.append(QJsonObject{
            {QStringLiteral("pin_id"), QStringLiteral("portable-transfer-staging")},
            {QStringLiteral("owner"), QStringLiteral("portable-ipc")},
            {QStringLiteral("reason"), QStringLiteral("Active portable bundle staging directory")},
            {QStringLiteral("base_generation"), ipcStoreGeneration()},
            {QStringLiteral("bytes_held"), 0},
            {QStringLiteral("reclaimable"), false},
        });
        ipcDiag.insert(QStringLiteral("external_pins"), pins);
    }

    QJsonObject out{
        {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
        {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
        {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
        {QStringLiteral("status"), ipcStatus()},
        {QStringLiteral("ipc"), ipcDiag},
        {QStringLiteral("dedup_cache"), QJsonObject{
            {QStringLiteral("tracked_actors"), static_cast<int>(m_ipcDedupWindows.size())},
            {QStringLiteral("total_entries"), static_cast<int>(m_ipcDedupGlobalEntries.size())},
            {QStringLiteral("total_bytes"), static_cast<qint64>(m_ipcDedupTotalBytes)},
            {QStringLiteral("max_actors"), m_ipcDedupMaxActors},
            {QStringLiteral("max_total_bytes"), static_cast<qint64>(m_ipcDedupMaxTotalBytes)},
        }},
        {QStringLiteral("external_pins"), pins},
        {QStringLiteral("timing"), QJsonObject{
            {QStringLiteral("startup"), TimingHistory::instance().timeline()},
            {QStringLiteral("playback"), TimingHistory::instance().playback({}, false)},
        }},
    };
    const QString gen = ipcStoreGeneration();
    if (!gen.isEmpty()) {
        out.insert(QStringLiteral("generation"), gen);
    }
    if (m_extensions != nullptr) {
        out.insert(QStringLiteral("extensions"), m_extensions->handleIpc(QStringLiteral("extensions-status"), {}));
    }
    return muzaiten::SecretRedactor::global().redactJson(out);
}

bool AppCore::setupIpcHandler()
{
    m_ipc->setHandler([this](const QString &command, const QJsonObject &args) {
        return handleIpcCommand(command, args);
    });
    if (m_runtimeIpcV2 != nullptr) {
        m_runtimeIpcV2->wireSignals();
    }
    if (!m_ipcWired && m_player != nullptr) {
        m_ipcWired = true;
        const auto alive = m_alive.token();
        m_nativeConns.push_back(m_player->playInstanceChanged.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId, muzaiten::PlayInstanceState piState, const QString &) {
                if (m_inIpcCommand && !playInstanceId.isEmpty()
                    && (piState == muzaiten::PlayInstanceState::Pending
                        || piState == muzaiten::PlayInstanceState::Audible)
                    && m_ipcMintedPlayInstanceId.isEmpty()) {
                    m_ipcMintedPlayInstanceId = playInstanceId;
                    m_ipcTrackedPlayInstances.insert(playInstanceId, IpcTrackedPlayInstance{
                        m_ipcActiveCommandId,
                        m_ipcActiveActorId,
                        playInstanceId,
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
            [this](const muzaiten::PlayInstanceId &playInstanceId, const QString &sessionId) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted || it->durableEmitted) return;
                it->durableEmitted = true;
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("durable"), it->commandId, it->actorId,
                                                       playInstanceId, {}, 0, sessionId, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("durable")},
                                        it->actorId, it->commandId);
                publishIpcMilestone(QStringLiteral("durable"), it->commandId, it->actorId, m_ipcEffectWatermark,
                                    playInstanceId, {}, 0, sessionId);
            }));
        m_nativeConns.push_back(m_player->playInstanceFirstAudible.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("first-audible"), cmdId, actor,
                                                       playInstanceId, {}, 0, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("first_audible")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("first-audible"), cmdId, actor, m_ipcEffectWatermark, playInstanceId);
            }));
        m_nativeConns.push_back(m_player->playInstanceSuperseded.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const muzaiten::PlayInstanceId &supersededByPlayInstanceId) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                const quint64 byCmd = m_inIpcCommand ? m_ipcActiveCommandId : 0;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("superseded"), cmdId, actor,
                                                       playInstanceId, supersededByPlayInstanceId, byCmd, {}, {}, {}});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("superseded")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("superseded"), cmdId, actor, m_ipcEffectWatermark,
                                    playInstanceId, supersededByPlayInstanceId, byCmd);
            }));
        m_nativeConns.push_back(m_player->playInstanceFailed.connectScoped(alive,
            [this](const muzaiten::PlayInstanceId &playInstanceId,
                   const QString &errorCode, const QString &errorMessage) {
                auto it = m_ipcTrackedPlayInstances.find(playInstanceId);
                if (it == m_ipcTrackedPlayInstances.end() || it->terminalEmitted) return;
                it->terminalEmitted = true;
                const quint64 cmdId = it->commandId;
                const QString actor = it->actorId;
                m_ipcTrackedPlayInstances.erase(it);
                if (m_inIpcCommand) {
                    m_ipcDeferredMilestones.push_back({QStringLiteral("failed"), cmdId, actor,
                                                       playInstanceId, {}, 0, {}, errorCode, errorMessage});
                    return;
                }
                ++m_ipcEffectWatermark;
                publishIpcCoveringDelta(QStringLiteral("playback"), {QStringLiteral("play_instance"), QStringLiteral("failed")},
                                        actor, cmdId);
                publishIpcMilestone(QStringLiteral("failed"), cmdId, actor, m_ipcEffectWatermark,
                                    playInstanceId, {}, 0, {}, errorCode, errorMessage);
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
                    m_ipc->publishEvent(QStringLiteral("prompts"), m_ipcEffectWatermark, {
                        {QStringLiteral("type"), QStringLiteral("prompt-opened")},
                        {QStringLiteral("prompt"), ipcPromptJson()},
                    });
                }
            }));
            m_nativeConns.push_back(m_output->takeoverPromptClosed.connectScoped(alive, [this](quint64 requestId) {
                ++m_ipcEffectWatermark;
                if (m_ipc) {
                    m_ipc->publishEvent(QStringLiteral("prompts"), m_ipcEffectWatermark, {
                        {QStringLiteral("type"), QStringLiteral("prompt-closed")},
                        {QStringLiteral("request_id"), static_cast<qint64>(requestId)},
                    });
                }
            }));
        }
    }
    m_ipcStateDir = AppPaths::stateDir(m_stores.profile(), true);
    if (!m_ipc->listenForRuntime(m_ipcStateDir)) {
        muzaiten::native::logWarnf("muzaiten: IPC socket unavailable: %s", qPrintable(m_ipc->lastError()));
        return false;
    }
    return true;
}


QJsonObject AppCore::ipcStatus() const
{
    QJsonObject status = QJsonDocument::fromJson(m_mpris->currentTrackJson(m_playback->state()).toUtf8()).object();
    status.insert(QStringLiteral("portable_annotations"), m_selectedHistory != nullptr);

    bool mprisTrackStale = false;
    qint64 authoritativeDurationMs = 0;
    if (m_player != nullptr) {
        const Track cur = m_player->currentTrack();
        const QString curPath = TrackJson::publicPath(cur.path);
        const bool isService = cur.hasServiceSource() || isExtensionMedia(curPath);
        QString curTitle = cur.title.trimmed();
        if (curTitle.isEmpty() && !curPath.isEmpty() && !isService) {
            curTitle = cur.filename.trimmed().isEmpty() ? fileNameOf(curPath) : cur.filename.trimmed();
        }
        const QString curArtist = cur.artistName.trimmed().isEmpty()
            ? cur.albumArtistName.trimmed()
            : cur.artistName.trimmed();
        const bool hasCurrentTrack = !curPath.isEmpty() || !curTitle.isEmpty() || !cur.queueOccurrenceId.isEmpty();

        if (hasCurrentTrack) {
            const QJsonObject mprisTrack = status.value(QStringLiteral("track")).toObject();
            const QString mprisPath = status.value(QStringLiteral("file")).toObject().value(QStringLiteral("path")).toString();
            const QString mprisTitle = mprisTrack.value(QStringLiteral("title")).toString();
            const QString mprisOcc = status.value(QStringLiteral("portable")).toObject().value(QStringLiteral("occurrence_id")).toString();
            mprisTrackStale = (!curPath.isEmpty() && curPath != mprisPath)
                || (!curTitle.isEmpty() && curTitle != mprisTitle)
                || (!cur.queueOccurrenceId.isEmpty() && cur.queueOccurrenceId != mprisOcc)
                || (!curArtist.isEmpty() && curArtist != mprisTrack.value(QStringLiteral("artist")).toString())
                || (!cur.albumTitle.trimmed().isEmpty()
                    && cur.albumTitle.trimmed() != mprisTrack.value(QStringLiteral("album")).toString());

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
            if (isService && effectiveCur.extensionArtworkRef.isEmpty()) {
                const auto hint = lookupCachedExtensionArtwork(
                    cur.path, cur.isPublicExtensionListing() ? QString{} : cur.extensionConnectionId);
                if (hint && (cur.extensionAlbumKey.isEmpty() || hint->albumKey.isEmpty()
                             || cur.extensionAlbumKey == hint->albumKey)) {
                    mergeExtensionArtwork(effectiveCur, hint->artworkRef, hint->artworkSha256,
                        hint->width, hint->height, hint->provisional, false,
                        hint->isPublic && !cur.isPublicExtensionListing(), false);
                    if (effectiveCur.extensionListingId.isEmpty() && !hint->listingId.isEmpty()) {
                        effectiveCur.extensionListingId = hint->listingId;
                    }
                }
            }
            const QString curArtworkKey = RuntimeIpcV2::artworkKeyForTrack(effectiveCur);
            const QString dateSource = !cur.date.trimmed().isEmpty() ? cur.date.trimmed() : cur.originalDate.trimmed();
            const QString curYear = dateSource.size() >= 4 ? dateSource.left(4) : QString{};

            QJsonObject trackObj = mprisTrackStale ? QJsonObject{} : mprisTrack;
            const auto setNonEmpty = [](QJsonObject &obj, const QString &k, const QString &v) {
                const QString trimmed = v.trimmed();
                if (!trimmed.isEmpty()) obj.insert(k, trimmed);
            };
            if (mprisTrackStale) {
                setNonEmpty(trackObj, QStringLiteral("title"), curTitle);
                setNonEmpty(trackObj, QStringLiteral("artist"), curArtist);
                setNonEmpty(trackObj, QStringLiteral("album_artist"), cur.albumArtistName);
                setNonEmpty(trackObj, QStringLiteral("album"), cur.albumTitle);
                setNonEmpty(trackObj, QStringLiteral("date"), cur.date);
                setNonEmpty(trackObj, QStringLiteral("original_date"), cur.originalDate);
                if (cur.trackNumber > 0) trackObj.insert(QStringLiteral("track_number"), cur.trackNumber);
                if (cur.trackTotal > 0) trackObj.insert(QStringLiteral("track_total"), cur.trackTotal);
                if (cur.discNumber > 0) trackObj.insert(QStringLiteral("disc_number"), cur.discNumber);
                if (cur.discTotal > 0) trackObj.insert(QStringLiteral("disc_total"), cur.discTotal);
            }
            setNonEmpty(trackObj, QStringLiteral("year"), curYear);
            setNonEmpty(trackObj, QStringLiteral("path"), curPath);
            if (authoritativeDurationMs > 0) {
                trackObj.insert(QStringLiteral("duration_ms"), authoritativeDurationMs);
                trackObj.insert(QStringLiteral("duration_sec"), curDurationSec);
            }
            setNonEmpty(trackObj, QStringLiteral("occurrence_id"), cur.queueOccurrenceId);
            setNonEmpty(trackObj, QStringLiteral("artwork_key"), curArtworkKey);
            trackObj.insert(QStringLiteral("effective_rating"),
                            cur.effectiveRating0To100 >= 0
                                ? QJsonValue(cur.effectiveRating0To100)
                                : QJsonValue(QJsonValue::Null));
            QString extId;
            if (const auto media = MediaRef::fromUri(cur.path)) {
                extId = media->extensionId;
            } else if (cur.extensionListing && !cur.extensionListing->ownerExtension.isEmpty()) {
                extId = cur.extensionListing->ownerExtension;
            }
            setNonEmpty(trackObj, QStringLiteral("extension_id"), extId);
            setNonEmpty(trackObj, QStringLiteral("extension_connection_id"), effectiveCur.extensionConnectionId);
            setNonEmpty(trackObj, QStringLiteral("extension_artwork_ref"), effectiveCur.extensionArtworkRef);
            setNonEmpty(trackObj, QStringLiteral("extension_artwork_sha256"), effectiveCur.extensionArtworkSha256);
            setNonEmpty(trackObj, QStringLiteral("extension_album_key"), effectiveCur.extensionAlbumKey);
            setNonEmpty(trackObj, QStringLiteral("listing_id"), effectiveCur.extensionListingId);
            if (cur.localCatalogue) {
                const QString recId = !cur.localCatalogue->canonicalRecording.isEmpty()
                    ? cur.localCatalogue->canonicalRecording
                    : cur.localCatalogue->recording;
                setNonEmpty(trackObj, QStringLiteral("recording_id"), recId);
                setNonEmpty(trackObj, QStringLiteral("release_id"), cur.localCatalogue->release);
            }
            QString curPreference;
            if (cur.hasCorePreference) {
                if (cur.corePreference == QLatin1String("like")
                    || cur.corePreference == QLatin1String("dislike")) {
                    curPreference = cur.corePreference;
                }
            } else {
                bool coreResolved = false;
                if (m_selectedHistory && cur.localCatalogue) {
                    const QString subj = !cur.localCatalogue->canonicalRecording.isEmpty()
                        ? cur.localCatalogue->canonicalRecording
                        : cur.localCatalogue->recording;
                    if (!subj.isEmpty()) {
                        if (const auto core = muzaiten::domain::CoreStore::open(m_selectedHistory->corePath())) {
                            if (const auto install = core->installation(); install && !install->listener.empty()) {
                                if (const auto pref = core->preferenceView(install->listener, subj.toStdString())) {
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
                if (!coreResolved
                    && (cur.extensionLikeStatus == QLatin1String("like")
                        || cur.extensionLikeStatus == QLatin1String("dislike"))) {
                    curPreference = cur.extensionLikeStatus;
                }
            }
            if (!curPreference.isEmpty()) {
                trackObj.insert(QStringLiteral("preference"), curPreference);
            } else {
                trackObj.remove(QStringLiteral("preference"));
            }
            if (m_runtimeIpcV2) m_runtimeIpcV2->addTrackNavigation(trackObj, cur);
            status.insert(QStringLiteral("track"), trackObj);

            if (mprisTrackStale) {
                QJsonObject fileObj;
                if (!curPath.isEmpty()) {
                    fileObj.insert(QStringLiteral("path"), curPath);
                    fileObj.insert(QStringLiteral("url"), isService ? curPath
                        : QString::fromStdString(muzaiten::native::fileUrlFromLocalPath(curPath.toStdString())));
                    if (!isService) {
                        const QString parentDir = !cur.parentDir.isEmpty()
                            ? cur.parentDir
                            : parentDirPath(curPath);
                        setNonEmpty(fileObj, QStringLiteral("parent_dir"), parentDir);
                        setNonEmpty(fileObj, QStringLiteral("name"),
                                    cur.filename.isEmpty() ? fileNameOf(curPath) : cur.filename);
                    }
                }
                if (cur.fileSize > 0) fileObj.insert(QStringLiteral("size"), cur.fileSize);
                if (cur.fileMtime > 0) fileObj.insert(QStringLiteral("mtime"), cur.fileMtime);
                status.insert(QStringLiteral("file"), fileObj);

                QJsonObject audioObj;
                setNonEmpty(audioObj, QStringLiteral("codec"), cur.codec);
                if (cur.sampleRateHz > 0) audioObj.insert(QStringLiteral("sample_rate_hz"), cur.sampleRateHz);
                if (cur.bitrateKbps > 0) audioObj.insert(QStringLiteral("bitrate_kbps"), cur.bitrateKbps);
                if (cur.channels > 0) audioObj.insert(QStringLiteral("channels"), cur.channels);
                if (cur.bitDepth > 0) audioObj.insert(QStringLiteral("bit_depth"), cur.bitDepth);
                status.insert(QStringLiteral("audio"), audioObj);

                QJsonObject libObj = status.value(QStringLiteral("library")).toObject();
                libObj.remove(QStringLiteral("rating"));
                libObj.remove(QStringLiteral("rating_stars"));
                libObj.remove(QStringLiteral("effective_rating"));
                libObj.remove(QStringLiteral("effective_rating_stars"));
                libObj.remove(QStringLiteral("play_count"));
                if (cur.rating0To100 >= 0) {
                    libObj.insert(QStringLiteral("rating"), cur.rating0To100);
                    libObj.insert(QStringLiteral("rating_stars"), std::round((cur.rating0To100 / 20.0) * 100.0) / 100.0);
                }
                if (cur.effectiveRating0To100 >= 0) {
                    libObj.insert(QStringLiteral("effective_rating"), cur.effectiveRating0To100);
                    libObj.insert(QStringLiteral("effective_rating_stars"),
                                  std::round((cur.effectiveRating0To100 / 20.0) * 100.0) / 100.0);
                }
                libObj.insert(QStringLiteral("has_user_rating"), cur.hasUserRating);
                if (cur.playCount > 0) libObj.insert(QStringLiteral("play_count"), cur.playCount);
                status.insert(QStringLiteral("library"), libObj);

                const QJsonObject portable = TrackJson::portable(cur);
                if (!portable.isEmpty()) {
                    status.insert(QStringLiteral("portable"), portable);
                } else {
                    status.remove(QStringLiteral("portable"));
                }

                QJsonObject playbackObj = status.value(QStringLiteral("playback")).toObject();
                playbackObj.insert(QStringLiteral("duration"), curDurationSec);
                playbackObj.insert(QStringLiteral("can_seek"), authoritativeDurationMs > 0);
                const qint64 elapsedMs = std::clamp<qint64>(
                    m_playback != nullptr ? m_playback->position() : 0, 0, std::max<qint64>(0, authoritativeDurationMs));
                const double elapsedSec = std::round(static_cast<double>(elapsedMs) / 10.0) / 100.0;
                const double elapsedPct = curDurationSec > 0.0
                    ? std::round((elapsedSec / curDurationSec) * 10000.0) / 100.0
                    : 0.0;
                playbackObj.insert(QStringLiteral("elapsed"), elapsedSec);
                playbackObj.insert(QStringLiteral("elapsed_percent"), elapsedPct);
                status.insert(QStringLiteral("playback"), playbackObj);
            } else if (authoritativeDurationMs > 0) {
                QJsonObject playbackObj = status.value(QStringLiteral("playback")).toObject();
                playbackObj.insert(QStringLiteral("duration"), curDurationSec);
                playbackObj.insert(QStringLiteral("can_seek"), true);
                status.insert(QStringLiteral("playback"), playbackObj);
            }
        }

        const QString errorCode = m_player->playbackErrorCode();
        const QString errorMessage = m_player->playbackErrorMessage();
        if (!errorCode.isEmpty() || !errorMessage.isEmpty()) {
            QJsonObject playback = status.value(QStringLiteral("playback")).toObject();
            if (!errorCode.isEmpty()) playback.insert(QStringLiteral("error_code"), errorCode);
            if (!errorMessage.isEmpty()) playback.insert(QStringLiteral("error"), errorMessage);
            status.insert(QStringLiteral("playback"), playback);
        }
    }
    if (const QString generation = ipcStoreGeneration(); !generation.isEmpty()) {
        status.insert(QStringLiteral("generation"), generation);
    }
    status.insert(QStringLiteral("queue_revision"), static_cast<qint64>(m_player->queueRevision()));
    status.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark));
    status.insert(QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation));
    if (m_player != nullptr) {
        const auto piId = m_player->playInstanceId();
        if (!piId.isEmpty()) {
            status.insert(QStringLiteral("play_instance_id"), piId);
        }
        QString piStateName = QStringLiteral("none");
        switch (m_player->playInstanceState()) {
        case muzaiten::PlayInstanceState::None: piStateName = QStringLiteral("none"); break;
        case muzaiten::PlayInstanceState::Pending: piStateName = QStringLiteral("pending"); break;
        case muzaiten::PlayInstanceState::Audible: piStateName = QStringLiteral("audible"); break;
        case muzaiten::PlayInstanceState::Paused: piStateName = QStringLiteral("paused"); break;
        case muzaiten::PlayInstanceState::Ended: piStateName = QStringLiteral("ended"); break;
        case muzaiten::PlayInstanceState::Refused: piStateName = QStringLiteral("refused"); break;
        }
        status.insert(QStringLiteral("play_instance_state"), piStateName);
    }
    status.insert(QStringLiteral("radio"),
                  (m_player != nullptr && m_player->radioActive()) ? QStringLiteral("active")
                                                                   : QStringLiteral("inactive"));
    {
        const PlaybackProfile audioProf = m_output != nullptr ? m_output->profile() : activePlaybackProfile();
        const bool exclusiveMode = audioProf.mode == QLatin1String("bit-perfect");
        QJsonObject audioObj = status.value(QStringLiteral("audio")).toObject();
        audioObj.insert(QStringLiteral("shared_software_volume"), audioProf.sharedSoftwareVolume);
        audioObj.insert(QStringLiteral("exclusive_mode"), exclusiveMode);
        status.insert(QStringLiteral("audio"), audioObj);
    }
    if (m_playback != nullptr) {
        status.insert(QStringLiteral("opening_cache"), QJsonObject{
            {QStringLiteral("used_bytes"), m_playback->serviceOpeningCacheBytes()},
            {QStringLiteral("budget_bytes"), m_playback->serviceOpeningCacheBudgetBytes()}});
        const OutputStatus output = m_playback->outputStatus();
        static const QHash<OutputStatus::Route, QString> routeNames{
            {OutputStatus::Route::System, QStringLiteral("system")},
            {OutputStatus::Route::Preferred, QStringLiteral("preferred")},
            {OutputStatus::Route::Waiting, QStringLiteral("waiting")},
            {OutputStatus::Route::Fallback, QStringLiteral("fallback")},
            {OutputStatus::Route::Direct, QStringLiteral("direct")},
            {OutputStatus::Route::Unsupported, QStringLiteral("unsupported")},
        };
        QJsonObject object{
            {QStringLiteral("route"), routeNames.value(output.route)},
            {QStringLiteral("transport"), output.transport},
        };
        if (!output.transportNote.isEmpty()) {
            object.insert(QStringLiteral("transport_note"), output.transportNote);
        }
        if (!output.preferredEndpoint.isEmpty()) {
            object.insert(QStringLiteral("preferred"), output.preferredEndpoint);
            object.insert(QStringLiteral("preferred_label"), output.preferredLabel);
            object.insert(QStringLiteral("preferred_available"), output.preferredAvailable);
        }
        if (!output.currentEndpoint.isEmpty()) {
            object.insert(QStringLiteral("current"), output.currentEndpoint);
        }
        status.insert(QStringLiteral("output"), object);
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
        QString tbState = QStringLiteral("stopped");
        if (m_playback != nullptr) {
            switch (m_playback->state()) {
            case PlaybackBackend::State::Playing:
            case PlaybackBackend::State::Buffering:
                tbState = QStringLiteral("playing");
                break;
            case PlaybackBackend::State::Paused:
                tbState = QStringLiteral("paused");
                break;
            case PlaybackBackend::State::Stopped:
            case PlaybackBackend::State::Error:
                tbState = QStringLiteral("stopped");
                break;
            }
        } else if (tb.state == muzaiten::PlayInstanceState::Audible) {
            tbState = QStringLiteral("playing");
        } else if (tb.state == muzaiten::PlayInstanceState::Paused) {
            tbState = QStringLiteral("paused");
        }
        status.insert(QStringLiteral("timebase"), QJsonObject{
            {QStringLiteral("position_ms"), positionMs},
            {QStringLiteral("duration_ms"), durationMs},
            {QStringLiteral("rate"), tb.rate},
            {QStringLiteral("monotonic_at_ms"), monotonicMs},
            {QStringLiteral("state"), tbState},
        });
        status.insert(QStringLiteral("play_next_insert_index"), m_player->playNextInsertIndex());
        const QString stall = m_player->playbackStallReason().trimmed();
        status.insert(QStringLiteral("stalled_occurrence_id"), stall.isEmpty()
                          ? QString{} : m_player->currentOccurrenceId());
        status.insert(QStringLiteral("stall_message"), stall);

        const auto sa = m_player->stopAfterStatus();
        QString saKind = QStringLiteral("none");
        if (sa.mode == PlayerCore::StopAfterMode::Deadline) saKind = QStringLiteral("minutes");
        else if (sa.mode == PlayerCore::StopAfterMode::NaturalCompletions) saKind = QStringLiteral("completions");
        status.insert(QStringLiteral("stop_after"), QJsonObject{
            {QStringLiteral("active"), sa.mode != PlayerCore::StopAfterMode::None},
            {QStringLiteral("kind"), saKind},
            {QStringLiteral("remaining_ms"), sa.remainingMs},
            {QStringLiteral("remaining_tracks"), sa.remainingCompletions},
        });
        status.insert(QStringLiteral("library_shuffle_percent"), m_player->libraryShufflePercent());
        status.insert(QStringLiteral("radio_shuffle_percent"), m_player->radioShufflePercent());
        status.insert(QStringLiteral("can_undo"), m_player->canUndoQueueEdit());
        status.insert(QStringLiteral("can_redo"), m_player->canRedoQueueEdit());
    }
    const bool dynHasMore = dynamicQueueHasMore();
    const bool dynLoading = dynamicQueueLoading();
    const bool dynGenerated = dynamicQueueIsGenerated();
    const bool canGenerate = queueCanGenerate();
    const QString continuationKind = queueContinuationKind();
    const QString autoplaySource = queueAutoplaySource();
    const QString autoplaySourceId = queueAutoplaySourceId();
    const QString autoplayPref = queueAutoplayPreference();
    const QString autoplayLabel = queueAutoplayLabel();
    const QString autoplayReason = queueAutoplayReason();
    const QJsonArray autoplaySources = queueAutoplaySourcesJson();
    const QString autoplayRun = queueAutoplayRun();
    const QString observedId = m_queueSession ? m_queueSession->observedId() : QString{};
    QJsonObject queueObj{
        {QStringLiteral("revision"), static_cast<qint64>(m_player != nullptr ? m_player->queueRevision() : 0)},
        {QStringLiteral("count"), m_player != nullptr ? static_cast<int>(m_player->queue().size()) : 0},
        {QStringLiteral("current_index"), m_player != nullptr ? m_player->queueIndex() : -1},
        {QStringLiteral("play_next_insert_index"), m_player != nullptr ? m_player->playNextInsertIndex() : -1},
        {QStringLiteral("can_undo"), m_player != nullptr && m_player->canUndoQueueEdit()},
        {QStringLiteral("can_redo"), m_player != nullptr && m_player->canRedoQueueEdit()},
        {QStringLiteral("autoplay"), queueAutoplay()},
        {QStringLiteral("queue_observed_id"), observedId},
        {QStringLiteral("queue_can_generate"), canGenerate},
        {QStringLiteral("queue_continuation_kind"), continuationKind},
        {QStringLiteral("queue_autoplay_source"), autoplaySource},
        {QStringLiteral("queue_autoplay_source_id"), autoplaySourceId},
        {QStringLiteral("queue_autoplay_preference"), autoplayPref},
        {QStringLiteral("queue_autoplay_label"), autoplayLabel},
        {QStringLiteral("queue_autoplay_reason"), autoplayReason},
        {QStringLiteral("queue_autoplay_sources"), autoplaySources},
        {QStringLiteral("queue_autoplay_run"), autoplayRun},
        {QStringLiteral("queue_generated_start_index"), queueGeneratedStartIndex()},
        {QStringLiteral("dynamic_queue_has_more"), dynHasMore},
        {QStringLiteral("dynamic_queue_loading"), dynLoading},
        {QStringLiteral("dynamic_queue_generated"), dynGenerated},
    };
    const bool playlistSourced = queueIsPlaylistSourced();
    if (m_queueSession != nullptr) {
        const bool liveMirror = m_queueSession->playlistSyncMode() == PlaylistSyncMode::LiveMirror;
        status.insert(QStringLiteral("queue_source"), QJsonObject{
            {QStringLiteral("id"), m_queueSession->queueId()},
            {QStringLiteral("kind"), m_queueSession->sourceKind()},
            {QStringLiteral("name"), m_queueSession->sourceName()},
            {QStringLiteral("playlist_id"), m_queueSession->sourcePlaylistId()},
            {QStringLiteral("core_id"), m_queueSession->sourcePlaylistCoreId()},
            {QStringLiteral("live_mirror"), liveMirror},
            {QStringLiteral("queue_is_playlist_sourced"), playlistSourced},
        });
        queueObj.insert(QStringLiteral("live_mirror"), liveMirror);
        queueObj.insert(QStringLiteral("source_kind"), m_queueSession->sourceKind());
        queueObj.insert(QStringLiteral("source_name"), m_queueSession->sourceName());
        queueObj.insert(QStringLiteral("source_playlist_id"), m_queueSession->sourcePlaylistId());
        queueObj.insert(QStringLiteral("source_playlist_core_id"), m_queueSession->sourcePlaylistCoreId());
    }
    queueObj.insert(QStringLiteral("queue_is_playlist_sourced"), playlistSourced);
    status.insert(QStringLiteral("queue_is_playlist_sourced"), playlistSourced);
    status.insert(QStringLiteral("queue"), queueObj);
    status.insert(QStringLiteral("autoplay"), queueAutoplay());
    status.insert(QStringLiteral("queue_observed_id"), observedId);
    status.insert(QStringLiteral("queue_can_generate"), canGenerate);
    status.insert(QStringLiteral("queue_continuation_kind"), continuationKind);
    status.insert(QStringLiteral("queue_autoplay_source"), autoplaySource);
    status.insert(QStringLiteral("queue_autoplay_source_id"), autoplaySourceId);
    status.insert(QStringLiteral("queue_autoplay_preference"), autoplayPref);
    status.insert(QStringLiteral("queue_autoplay_label"), autoplayLabel);
    status.insert(QStringLiteral("queue_autoplay_reason"), autoplayReason);
    status.insert(QStringLiteral("queue_autoplay_sources"), autoplaySources);
    status.insert(QStringLiteral("queue_autoplay_run"), autoplayRun);
    status.insert(QStringLiteral("dynamic_queue_has_more"), dynHasMore);
    status.insert(QStringLiteral("dynamic_queue_loading"), dynLoading);
    status.insert(QStringLiteral("dynamic_queue_generated"), dynGenerated);
    status.insert(QStringLiteral("active_jobs"), ipcActiveJobsJson());
    status.insert(QStringLiteral("active_prompt"), ipcPromptJson());
    const QString artKey = m_runtimeIpcV2 != nullptr
        ? m_runtimeIpcV2->currentArtworkKey()
        : (m_player != nullptr ? RuntimeIpcV2::artworkKeyForTrack(m_player->currentTrack()) : QString{});
    const QString artPath = m_runtimeIpcV2 != nullptr ? m_runtimeIpcV2->currentArtworkPath() : QString{};
    status.insert(QStringLiteral("artwork_key"), artKey);
    status.insert(QStringLiteral("artwork_path"), artPath);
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

QJsonObject AppCore::ipcActiveJobsJson() const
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
        const bool isListenBrainz = m_backfillStatus.service == ListenHistoryStore::ListenBrainz;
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
                const double completed = st.progress.value(QStringLiteral("completed")).toDouble(-1.0);
                const double total = st.progress.value(QStringLiteral("total")).toDouble(-1.0);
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

    return {
        {QStringLiteral("scan_running"), scanRunning},
        {QStringLiteral("scan_text"), scanText},
        {QStringLiteral("scan_progress"), scanProgress},
        {QStringLiteral("scan_pending_fill_count"), scanPendingFillCount},
        {QStringLiteral("scan_fill_paused"), scanFillPaused},
        {QStringLiteral("scan_settling"), scanSettling},
        {QStringLiteral("backfill_running"), backfillRunning},
        {QStringLiteral("backfill_text"), backfillText},
        {QStringLiteral("backfill_progress"), backfillProgress},
        {QStringLiteral("analysis_running"), analysisRunning},
        {QStringLiteral("analysis_text"), analysisText},
        {QStringLiteral("analysis_progress"), analysisProgress},
    };
}


QJsonObject AppCore::handleIpcCommand(const QString &command, const QJsonObject &args)
{
    const auto codedError = [](const QString &code, const QString &message) {
        QJsonObject out{{QStringLiteral("error"), message}};
        if (!code.isEmpty()) out.insert(QStringLiteral("code"), code);
        return out;
    };

    const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
    const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
    const QString effectiveActor = (req && !req->actorId.isEmpty())
        ? req->actorId
        : (!args.value(QStringLiteral("actor_id")).toString().trimmed().isEmpty()
            ? args.value(QStringLiteral("actor_id")).toString().trimmed()
            : PlayerCore::defaultActorId());
    const quint64 effectiveCommandId = req ? req->commandId : 0;

    // Session negotiation (`hello`) enforces non-escalation via IpcServer::configureCurrentClient.
    if (command == QLatin1String("hello")) {
        std::optional<muzaiten::ipc::ClientCapabilities> requestedCaps;
        const bool hasTier = args.contains(QStringLiteral("access_tier")) || args.contains(QStringLiteral("tier"));
        if (hasTier) {
            const QString tierText = args.contains(QStringLiteral("access_tier"))
                ? args.value(QStringLiteral("access_tier")).toString()
                : args.value(QStringLiteral("tier")).toString();
            const auto parsed = muzaiten::parseAccessTier(tierText);
            if (!parsed.has_value()) {
                return codedError(QStringLiteral("invalid-tier"), QStringLiteral("Unknown access tier"));
            }
            std::optional<bool> interactiveOpt;
            if (args.contains(QStringLiteral("interactive"))) {
                interactiveOpt = args.value(QStringLiteral("interactive")).toBool();
            }
            requestedCaps = muzaiten::ipc::ClientCapabilities::forTier(*parsed, interactiveOpt);
        }
        std::optional<bool> requireGen;
        if (args.contains(QStringLiteral("require_generation"))) {
            requireGen = args.value(QStringLiteral("require_generation")).toBool();
        }
        if (m_ipc != nullptr) {
            QString errCode, errMsg;
            if (!m_ipc->configureCurrentClient(args.value(QStringLiteral("client_id")).toString().trimmed(),
                                               args.value(QStringLiteral("actor_id")).toString().trimmed(),
                                               requestedCaps, requireGen, &errCode, &errMsg)) {
                return codedError(errCode, errMsg);
            }
        }
        const auto *updated = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto effectiveCaps = updated ? updated->capabilities : caps;
        QJsonObject out{
            {QStringLiteral("protocol_version"), RuntimeIpcV2::kProtocolVersion},
            {QStringLiteral("multiplexed_requests"), true},
            {QStringLiteral("v2_capabilities"), RuntimeIpcV2::v2Capabilities()},
            {QStringLiteral("client_id"), updated ? updated->clientId : QString{}},
            {QStringLiteral("actor_id"), updated && !updated->actorId.isEmpty() ? updated->actorId : effectiveActor},
            {QStringLiteral("tier"), muzaiten::accessTierName(effectiveCaps.tier)},
            {QStringLiteral("capabilities"), effectiveCaps.toJson()},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
            {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("telemetry_session_id"), m_runtimeIpcV2 ? m_runtimeIpcV2->telemetrySessionId() : QString{}},
            {QStringLiteral("debug_telemetry"), m_runtimeIpcV2 ? m_runtimeIpcV2->debugTelemetryEnabled() : false},
        };
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        if (m_state) {
            out.insert(QStringLiteral("scan_config"), QJsonObject{
                {QStringLiteral("power"), m_state->setting(QStringLiteral("scan.profile"), QStringLiteral("balanced"))},
                {QStringLiteral("show_placeholders"),
                 m_state->setting(QStringLiteral("scan.guessedPlaceholders"), QStringLiteral("0")) == QLatin1String("1")},
                {QStringLiteral("excluded_directories"), ScanService::excludedDirectoriesJson(*m_state)},
            });
        }
        out.insert(QStringLiteral("queue_play_config"), queuePlayConfigJson());
        return out;
    }

    // I14 / I13: Access-tier gate before any generation/dedup/state mutation.
    QString denial;
    if (!muzaiten::ipc::isRuntimeCommandAllowed(caps, command, args, &denial)) {
        return codedError(QStringLiteral("unauthorized-tier"), denial);
    }

    // I1: Store generation fencing (both envelope and typed occurrence/play_instance refs).
    const QString hostGen = ipcStoreGeneration();
    const bool hasGen = req ? req->hasStoreGeneration : args.contains(QStringLiteral("store_generation"));
    const QString cmdGen = req ? req->storeGeneration : args.value(QStringLiteral("store_generation")).toString();
    const bool requireGen = req && req->requireGeneration;
    const bool genMismatch = (hasGen || (requireGen && !hostGen.isEmpty())) && (cmdGen != hostGen);
    bool typedRefGenMismatch = false;
    for (const QString &refGenKey : {QStringLiteral("occurrence_generation"),
                                     QStringLiteral("after_occurrence_generation"),
                                     QStringLiteral("play_instance_generation")}) {
        if (args.contains(refGenKey)) {
            const QString refGen = args.value(refGenKey).toString();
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
        && !(command == QLatin1String("runtime-shutdown") && args.value(QStringLiteral("wait")).toBool(false))) {
        return codedError(QStringLiteral("shutting-down"), QStringLiteral("Runtime is shutting down"));
    }

    // I8: Runtime incarnation check.
    const quint64 reqIncarnation = req ? req->incarnation : 0;
    if (reqIncarnation != 0 && reqIncarnation != m_ipcIncarnation) {
        QJsonObject out = codedError(QStringLiteral("resync-required"),
                                     QStringLiteral("Runtime incarnation changed; client must resync"));
        out.insert(QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation));
        return out;
    }

    // I8: Globally bounded per-(actor, generation) command idempotency and expiry window.
    // Read-only, session-handshake, and sensitive extension sign-in/vault commands
    // bypass the mutating reply dedup cache so one-time launch URLs and credential
    // operations are never cached or replayed.
    const auto category = muzaiten::ipc::classifyRuntimeCommand(command, args);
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
        payloadHash = req ? req->canonicalPayloadHash : QByteArray{};
        if (auto windowIt = m_ipcDedupWindows.find(dedupKey); windowIt != m_ipcDedupWindows.end()) {
            m_ipcDedupActorLru.splice(m_ipcDedupActorLru.begin(), m_ipcDedupActorLru, windowIt->lruIt);
            windowIt->lastAccessMs = nowMs;
            if (const auto it = windowIt->entries.constFind(effectiveCommandId); it != windowIt->entries.cend()) {
                if (it->payloadHash != payloadHash) {
                    return codedError(QStringLiteral("idempotency-conflict"),
                                      QStringLiteral("Command ID was reused with a different payload"));
                }
                QJsonObject replay = it->reply;
                replay.insert(QStringLiteral("deduplicated"), true);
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
                          queueRevBefore](QJsonObject reply, bool synchronous) -> QJsonObject {
        if (!alive) return reply;
        const QString mintedPlayInstance = synchronous
            ? std::exchange(self->m_ipcMintedPlayInstanceId, {})
            : QString{};
        const auto deferredMilestones = synchronous
            ? std::exchange(self->m_ipcDeferredMilestones, {})
            : decltype(self->m_ipcDeferredMilestones){};
        const bool succeeded = !reply.contains(QStringLiteral("error"));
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
            if (reply.contains(QStringLiteral("status")) && reply.value(QStringLiteral("status")).isObject()) {
                QJsonObject st = reply.value(QStringLiteral("status")).toObject();
                st.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(self->m_ipcEffectWatermark));
                reply.insert(QStringLiteral("status"), st);
            }
        }

        if (isMutating || hasCommandId) {
            if (!reply.contains(QStringLiteral("at_epoch"))) {
                reply.insert(QStringLiteral("at_epoch"), static_cast<qint64>(atEpoch));
            }
            if (!reply.contains(QStringLiteral("effect_watermark"))) {
                reply.insert(QStringLiteral("effect_watermark"), static_cast<qint64>(self->m_ipcEffectWatermark));
            }
            if (!reply.contains(QStringLiteral("incarnation"))) {
                reply.insert(QStringLiteral("incarnation"), static_cast<qint64>(self->m_ipcIncarnation));
            }
            if (!reply.contains(QStringLiteral("actor_id"))) {
                reply.insert(QStringLiteral("actor_id"), effectiveActor);
            }
            if (hasCommandId) {
                reply.insert(QStringLiteral("command_id"), static_cast<qint64>(effectiveCommandId));
                reply.insert(QStringLiteral("deduplicated"), false);
            }
            if (!mintedPlayInstance.isEmpty() && !reply.contains(QStringLiteral("play_instance_id"))) {
                reply.insert(QStringLiteral("play_instance_id"), mintedPlayInstance);
            }
        }

        if (useDedup) {
            const qint64 finishNowMs = self->ipcNowMs();
            const qsizetype entryBytes = QJsonDocument(reply).toJson(QJsonDocument::Compact).size()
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
    m_ipcDeferredFinalizer = [finalizeReply](QJsonObject payload) mutable {
        return finalizeReply(std::move(payload), /*synchronous=*/false);
    };
    const auto finishIpcScope = muzaiten::native::makeScopeGuard([this] {
        m_inIpcCommand = false;
        m_ipcActiveCommandId = 0;
        m_ipcActiveActorId.clear();
        m_ipcDeferredFinalizer = {};
    });

    QJsonObject reply = dispatchIpcCommand(command, args, effectiveActor, effectiveCommandId);
    if (m_ipc && m_ipc->isCurrentCallDeferralRefused()) {
        // IpcServer::onReadyRead answers client-backpressure; leave dedup and watermarks untouched.
        return {};
    }
    if (reply.isEmpty()) {
        // Deferred reply owned by m_ipc->deferReply().
        return {};
    }

    return finalizeReply(std::move(reply), /*synchronous=*/true);
}

QJsonObject AppCore::dispatchIpcCommand(const QString &command, const QJsonObject &args,
                                        const QString &effectiveActor, quint64 effectiveCommandId)
{
    Q_UNUSED(effectiveCommandId);
    const auto error = [](const QString &message, const QString &code = {}) {
        QJsonObject out{{QStringLiteral("error"), message}};
        if (!code.isEmpty()) out.insert(QStringLiteral("code"), code);
        return out;
    };
    const auto status = [this] {
        return QJsonObject{{QStringLiteral("status"), ipcStatus()}};
    };

    if (command == QLatin1String("subscribe")) {
        QStringList domains;
        if (args.contains(QStringLiteral("domains")) && args.value(QStringLiteral("domains")).isArray()) {
            for (const auto &item : args.value(QStringLiteral("domains")).toArray()) {
                if (item.isString() && !item.toString().trimmed().isEmpty()) {
                    domains.append(item.toString().trimmed().toLower());
                }
            }
        }
        if (domains.isEmpty()) {
            domains = {QStringLiteral("queue"), QStringLiteral("playback"),
                       QStringLiteral("milestones"), QStringLiteral("prompts"),
                       QStringLiteral("telemetry")};
        }
        const quint64 sinceRev = args.contains(QStringLiteral("since_revision"))
            ? static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("since_revision")).toInteger(0)))
            : m_ipcEffectWatermark;
        if (m_ipc != nullptr) {
            m_ipc->setCurrentClientSubscribed(true, domains, sinceRev);
        }
        QJsonObject out{
            {QStringLiteral("subscribed"), true},
            {QStringLiteral("domains"), QJsonArray::fromStringList(domains)},
            {QStringLiteral("acknowledged_revision"), static_cast<qint64>(sinceRev)},
            {QStringLiteral("current_revision"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("queue_revision"), static_cast<qint64>(m_player ? m_player->queueRevision() : 0)},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
        };
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        return out;
    }
    if (command == QLatin1String("unsubscribe")) {
        if (m_ipc != nullptr) {
            m_ipc->setCurrentClientSubscribed(false);
        }
        return {{QStringLiteral("subscribed"), false}};
    }
    if (command == QLatin1String("ack")) {
        const quint64 ackRev = static_cast<quint64>(std::max<qint64>(0, args.value(QStringLiteral("revision")).toInteger(0)));
        bool rebaseRequired = false;
        quint64 droppedDeltas = 0;
        if (m_ipc != nullptr) {
            m_ipc->acknowledgeCurrentClientRevision(ackRev, &rebaseRequired, &droppedDeltas);
        }
        return {
            {QStringLiteral("acknowledged_revision"), static_cast<qint64>(ackRev)},
            {QStringLiteral("current_revision"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("rebase_required"), rebaseRequired},
            {QStringLiteral("dropped_deltas"), static_cast<qint64>(droppedDeltas)},
        };
    }
    if (command == QLatin1String("sync")) {
        const quint64 dropped = m_ipc ? m_ipc->clearCurrentClientRebase(m_ipcEffectWatermark) : 0;
        QueueSliceSpec slice;
        const QJsonArray tracks = ipcQueueSlice(args, false, slice);
        const qint64 queueRev = static_cast<qint64>(m_player ? m_player->queueRevision() : 0);
        QJsonObject out{
            {QStringLiteral("rebased"), true},
            {QStringLiteral("rebase_required"), false},
            {QStringLiteral("dropped_deltas"), static_cast<qint64>(dropped)},
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("index"), m_player ? m_player->queueIndex() : -1},
            {QStringLiteral("revision"), queueRev},
            {QStringLiteral("queue_revision"), queueRev},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
            {QStringLiteral("total_count"), slice.totalCount},
            {QStringLiteral("offset"), slice.offset},
            {QStringLiteral("sliced"), slice.sliced},
            {QStringLiteral("play_next_insert_index"), m_player ? m_player->playNextInsertIndex() : -1},
            {QStringLiteral("has_more"), slice.hasMore},
            {QStringLiteral("queue_is_playlist_sourced"), queueIsPlaylistSourced()},
            {QStringLiteral("tracks"), tracks},
        };
        if (slice.sliced) {
            out.insert(QStringLiteral("limit"), slice.limit);
        }
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        if (const QJsonObject prompt = ipcPromptJson(); !prompt.isEmpty()) {
            out.insert(QStringLiteral("active_prompt"), prompt);
        }
        return out;
    }
    if (command == QLatin1String("runtime-info")) {
        return ipcRuntimeInfo();
    }
    if (command == QLatin1String("runtime-shutdown")) {
        const bool wait = args.value(QStringLiteral("wait")).toBool(false);
        if (wait) {
            if (!m_ipc) {
                return error(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            const auto reply = m_ipc->deferReply();
            if (!reply) {
                if (m_ipc->isCurrentCallDeferralRefused()) {
                    return {};
                }
                return error(QStringLiteral("Deferred IPC reply is unavailable"));
            }
            m_pendingShutdownReplies.push_back(reply);
            if (!m_shutdownStarted) {
                muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { quit(); });
            }
            return {};
        }
        if (!m_shutdownStarted) {
            muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this] { quit(); });
        }
        return {
            {QStringLiteral("requested"), true},
            {QStringLiteral("pid"), static_cast<qint64>(::getpid())},
        };
    }
    if (command == QLatin1String("playback-timing")) {
        if (args.contains(QStringLiteral("profile"))
            && args.value(QStringLiteral("profile")).toString() != IpcSocket::profileId(m_ipcStateDir))
            return error(QStringLiteral("The runtime owns a different profile"), QStringLiteral("wrong-profile"));
        return TimingControl::handle(*m_ipc, command, args);
    }
    if (command == QLatin1String("diagnostic-status") || command == QLatin1String("ipc-diagnostics")) {
        return ipcDiagnosticStatus();
    }
    if (command == QLatin1String("prompt-status")) {
        const QJsonObject prompt = ipcPromptJson();
        QJsonObject out{{QStringLiteral("active"), !prompt.isEmpty()}};
        if (!prompt.isEmpty()) out.insert(QStringLiteral("prompt"), prompt);
        return out;
    }
    if (command == QLatin1String("prompt-resolve") || command == QLatin1String("resolve-dsd-takeover")) {
        const qint64 reqIdRaw = args.value(QStringLiteral("request_id")).toInteger(0);
        if (reqIdRaw <= 0) {
            return error(QStringLiteral("prompt-resolve needs a positive \"request_id\""), QStringLiteral("invalid-request"));
        }
        const bool accepted = args.contains(QStringLiteral("accepted"))
            ? args.value(QStringLiteral("accepted")).toBool(false)
            : args.value(QStringLiteral("accept")).toBool(false);
        const auto *req = m_ipc ? m_ipc->currentRequest() : nullptr;
        const auto caps = req ? req->capabilities : muzaiten::ipc::ClientCapabilities::legacyDefault();
        const auto reply = m_output->resolveDsdTakeover(static_cast<quint64>(reqIdRaw), accepted, caps.promptAccessTier());
        if (reply.status != muzaiten::PromptReplyStatus::Accepted) {
            QJsonObject out = error(reply.errorMessage, reply.errorCode);
            out.insert(QStringLiteral("request_id"), reqIdRaw);
            return out;
        }
        return {
            {QStringLiteral("resolved"), true},
            {QStringLiteral("request_id"), reqIdRaw},
            {QStringLiteral("accepted"), accepted},
            {QStringLiteral("status"), ipcStatus()},
        };
    }

    const auto parseTracksArg = [this](const QJsonObject &obj, QVector<Track> &out, bool completePaths = false) -> QString {
        if (completePaths && obj.contains(QStringLiteral("tracks")) && obj.contains(QStringLiteral("paths")))
            return QStringLiteral("Supply either tracks or paths");
        if (obj.contains(QStringLiteral("tracks")) && obj.value(QStringLiteral("tracks")).isArray()) {
            for (const auto &item : obj.value(QStringLiteral("tracks")).toArray()) {
                if (!item.isObject()) return QStringLiteral("Each track entry must be an object");
                const QJsonObject tObj = item.toObject();
                Track t;
                t.path = tObj.value(QStringLiteral("path")).toString();
                if (t.path.isEmpty()) return QStringLiteral("Track entry requires a non-empty \"path\"");
                t.title = tObj.value(QStringLiteral("title")).toString();
                if (t.title.isEmpty()) t.title = completeBaseNameOf(t.path);
                t.artistName = tObj.value(QStringLiteral("artist")).toString();
                t.albumTitle = tObj.value(QStringLiteral("album")).toString();
                t.durationMs = static_cast<qint64>(tObj.value(QStringLiteral("duration_ms")).toDouble(180000));
                t.queueOccurrenceId = tObj.value(QStringLiteral("occurrence_id")).toString();
                t.extensionConnectionId = tObj.value(QStringLiteral("extension_connection_id")).toString();
                out.push_back(std::move(t));
            }
            return {};
        }
        if (obj.contains(QStringLiteral("paths")) && obj.value(QStringLiteral("paths")).isArray()) {
            const auto sources = radioSources();
            for (const auto &item : obj.value(QStringLiteral("paths")).toArray()) {
                const QString p = item.toString();
                if (!completePaths && p.isEmpty()) continue;
                if (completePaths && (p.contains(QChar::Null) || !isReadablePath(p)))
                    return QStringLiteral("A requested queue file is unavailable");
                Track t = ipcPathTrack(sources, p);
                if (completePaths && t.path.isEmpty()) return QStringLiteral("A requested queue file is unavailable");
                if (t.path.isEmpty() && pathExists(p)) {
                    t.path = absoluteFilePath(p);
                    t.title = completeBaseNameOf(t.path);
                }
                if (!t.path.isEmpty()) out.push_back(std::move(t));
            }
            return {};
        }
        return QStringLiteral("Expected \"tracks\" or \"paths\" array");
    };

    // A numeric position and an occurrence anchor must describe the same gap.
    const auto queueDestination = [&](int &dest, const QVector<int> &moving) -> QJsonObject {
        const auto revision = args.value(QStringLiteral("expected_queue_revision"));
        if (!queuePrecondition(args).isEmpty() || (!revision.isUndefined()
            && revision.toInteger(-1) != static_cast<qint64>(m_player->queueRevision()))) {
            return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
        }
        const auto position = args.value(QStringLiteral("destination"));
        const auto start = args.value(QStringLiteral("before_start"));
        const auto after = args.value(QStringLiteral("after_occurrence"));
        if ((!start.isUndefined() && !start.isBool()) || (start.toBool() && !after.isUndefined()))
            return error(QStringLiteral("Invalid queue anchor"), QStringLiteral("invalid-request"));
        if (start.toBool()) {
            dest = 0;
        } else if (!after.isUndefined()) {
            const int index = m_player->indexOfOccurrence(after.toString());
            if (index < 0)
                return error(QStringLiteral("Queue anchor occurrence was not found"), QStringLiteral("anchor-missing"));
            if (moving.contains(index))
                return error(QStringLiteral("Move anchor occurrence cannot be part of the moved set"), QStringLiteral("anchor-in-moved-set"));
            dest = index + 1;
        } else {
            dest = position.toInt(position.isUndefined() ? dest : -1);
        }
        if (dest < 0 || dest > m_player->queue().size() || (!position.isUndefined() && position.toInt(-1) != dest))
            return error(QStringLiteral("Queue destination is invalid or changed"), QStringLiteral("invalid_destination"));
        return {};
    };

    if (command == QLatin1String("queue-append") || command == QLatin1String("queue-insert")) {
        const auto ephemeralArg = args.value(QStringLiteral("ephemeral"));
        if (!ephemeralArg.isUndefined() && !ephemeralArg.isBool()) {
            return error(QStringLiteral("ephemeral must be a boolean"), QStringLiteral("invalid-request"));
        }
        const bool ephemeral = command == QLatin1String("queue-append") && ephemeralArg.toBool();
        if (command == QLatin1String("queue-insert")) {
            int precheckDest = static_cast<int>(m_player->queue().size());
            if (const auto refusal = queueDestination(precheckDest, {}); !refusal.isEmpty()) return refusal;
        } else {
            const auto revision = args.value(QStringLiteral("expected_queue_revision"));
            if (!queuePrecondition(args).isEmpty()
                || (!revision.isUndefined()
                    && revision.toInteger(-1) != static_cast<qint64>(m_player->queueRevision()))) {
                return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
            }
        }
        if (args.contains(QStringLiteral("tracks")) && args.contains(QStringLiteral("paths"))) {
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
            if (!ov.title.isEmpty()) base.title = ov.title;
            if (!ov.artist.isEmpty()) base.artistName = ov.artist;
            if (!ov.album.isEmpty()) base.albumTitle = ov.album;
            if (ov.durationMs) base.durationMs = *ov.durationMs;
            if (!ov.occurrenceId.isEmpty()) base.queueOccurrenceId = ov.occurrenceId;
            if (!ov.extensionConnectionId.isEmpty()) base.extensionConnectionId = ov.extensionConnectionId;
            return base;
        };

        QVector<std::optional<Track>> resolved;
        QHash<qsizetype, RawTrackOverrides> overridesBySlot;
        QStringList unmanagedPaths;
        QHash<QString, QVector<qsizetype>> unmanagedSlots;

        if (args.contains(QStringLiteral("tracks")) && args.value(QStringLiteral("tracks")).isArray()) {
            const auto sources = m_selectedHistory ? std::optional<RadioSources>(radioSources()) : std::nullopt;
            for (const auto &item : args.value(QStringLiteral("tracks")).toArray()) {
                if (!item.isObject()) return error(QStringLiteral("Each track entry must be an object"));
                const QJsonObject tObj = item.toObject();
                const QString path = tObj.value(QStringLiteral("path")).toString();
                if (path.isEmpty()) return error(QStringLiteral("Track entry requires a non-empty \"path\""));
                RawTrackOverrides ov;
                ov.title = tObj.value(QStringLiteral("title")).toString();
                ov.artist = tObj.value(QStringLiteral("artist")).toString();
                ov.album = tObj.value(QStringLiteral("album")).toString();
                if (tObj.contains(QStringLiteral("duration_ms"))) {
                    ov.durationMs = static_cast<qint64>(tObj.value(QStringLiteral("duration_ms")).toDouble(180000));
                }
                ov.occurrenceId = tObj.value(QStringLiteral("occurrence_id")).toString();
                ov.extensionConnectionId = tObj.value(QStringLiteral("extension_connection_id")).toString();

                if (m_selectedHistory && !isExtensionMedia(path)) {
                    if (path.contains(QChar::Null) || TrackJson::publicPath(path) != path
                        || !isRegularFile(path) || !isReadablePath(path)) {
                        return error(QStringLiteral("A requested queue file is unavailable"));
                    }
                    Track known = ipcPathTrack(*sources, path);
                    if (!known.path.isEmpty()) {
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
                    if (isExtensionMedia(path) && !MediaRef::fromUri(path)) {
                        return error(QStringLiteral("A requested queue file is unavailable"));
                    }
                    Track t;
                    t.path = path;
                    t.title = ov.title.isEmpty() ? completeBaseNameOf(path) : ov.title;
                    t.artistName = ov.artist;
                    t.albumTitle = ov.album;
                    t.durationMs = ov.durationMs.value_or(180000);
                    t.queueOccurrenceId = ov.occurrenceId;
                    t.extensionConnectionId = ov.extensionConnectionId;
                    resolved.push_back(std::move(t));
                }
            }
        } else if (args.contains(QStringLiteral("paths")) && args.value(QStringLiteral("paths")).isArray()) {
            const auto sources = radioSources();
            for (const auto &item : args.value(QStringLiteral("paths")).toArray()) {
                const QString p = item.toString();
                if (p.isEmpty() || p.contains(QChar::Null)) {
                    return error(QStringLiteral("A requested queue file is unavailable"));
                }
                if (isExtensionMedia(p)) {
                    if (!MediaRef::fromUri(p)) {
                        return error(QStringLiteral("A requested queue file is unavailable"));
                    }
                    Track t;
                    t.path = p;
                    resolved.push_back(std::move(t));
                    continue;
                }
                if (TrackJson::publicPath(p) != p || !isRegularFile(p) || !isReadablePath(p)) {
                    return error(QStringLiteral("A requested queue file is unavailable"));
                }
                Track t = ipcPathTrack(sources, p);
                if (!t.path.isEmpty()) {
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

        const auto commitQueueAdd = [this, command, args, ephemeral, effectiveActor, error](QVector<Track> tracks) -> QJsonObject {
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
                const auto revision = args.value(QStringLiteral("expected_queue_revision"));
                if (!queuePrecondition(args).isEmpty()
                    || (!revision.isUndefined()
                        && revision.toInteger(-1) != static_cast<qint64>(m_player->queueRevision()))) {
                    return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
                }
                const auto position = args.value(QStringLiteral("destination"));
                const auto start = args.value(QStringLiteral("before_start"));
                const auto after = args.value(QStringLiteral("after_occurrence"));
                if ((!start.isUndefined() && !start.isBool()) || (start.toBool() && !after.isUndefined())) {
                    return error(QStringLiteral("Invalid queue anchor"), QStringLiteral("invalid-request"));
                }
                if (start.toBool()) {
                    dest = 0;
                } else if (!after.isUndefined()) {
                    const int index = m_player->indexOfOccurrence(after.toString());
                    if (index < 0) {
                        return error(QStringLiteral("Queue anchor occurrence was not found"), QStringLiteral("anchor-missing"));
                    }
                    dest = index + 1;
                } else {
                    dest = position.toInt(position.isUndefined() ? dest : -1);
                }
                if (dest < 0 || dest > m_player->queue().size()
                    || (!position.isUndefined() && position.toInt(-1) != dest)) {
                    return error(QStringLiteral("Queue destination is invalid or changed"), QStringLiteral("invalid_destination"));
                }
                m_player->insertTracksAt(dest, tracks, effectiveActor);
            } else {
                const auto revision = args.value(QStringLiteral("expected_queue_revision"));
                if (!queuePrecondition(args).isEmpty()
                    || (!revision.isUndefined()
                        && revision.toInteger(-1) != static_cast<qint64>(m_player->queueRevision()))) {
                    return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
                }
                dest = appendIntendedTracks(tracks, effectiveActor);
            }
            scheduleExtensionQueueBackfill();
            QJsonArray addedIds = QJsonArray::fromStringList(ephemeralIds);
            const auto &q = m_player->queue();
            if (!ephemeral) {
                const int actuallyAdded = std::max(0, static_cast<int>(q.size()) - beforeSize);
                for (int i = dest; i < std::min<int>(dest + actuallyAdded, static_cast<int>(q.size())); ++i) {
                    addedIds.append(q.at(i).queueOccurrenceId);
                }
            }
            return {
                {QStringLiteral("status"), ipcStatus()},
                {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
                {QStringLiteral("added"), static_cast<int>(addedIds.size())},
                {QStringLiteral("occurrence_ids"), addedIds},
                {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
            };
        };

        if (!unmanagedPaths.isEmpty()) {
            if (!m_ipc) return error(QStringLiteral("Deferred IPC reply is unavailable"));
            auto ipcCancel = std::make_shared<std::atomic_bool>(false);
            auto deferred = m_ipc->deferReply([ipcCancel] {
                ipcCancel->store(true, std::memory_order_release);
            });
            if (!deferred) {
                if (m_ipc->isCurrentCallDeferralRefused()) return {};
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
                            && !admitted.items[k].track->path.isEmpty();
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
                        if (!slot || slot->path.isEmpty()) {
                            deferred(error(QStringLiteral("A requested queue file is unavailable")));
                            return;
                        }
                        merged.push_back(std::move(*slot));
                    }
                    deferred(commitQueueAdd(std::move(merged)));
                },
                [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
            return {};
        }

        QVector<Track> tracks;
        tracks.reserve(resolved.size());
        for (auto &slot : resolved) {
            if (slot && !slot->path.isEmpty()) tracks.push_back(std::move(*slot));
        }
        return commitQueueAdd(std::move(tracks));
    }
    if (command == QLatin1String("queue-move") || command == QLatin1String("queue-remove")) {
        QVector<int> rows;
        if (args.contains(QStringLiteral("occurrences")) && args.value(QStringLiteral("occurrences")).isArray()) {
            for (const auto &item : args.value(QStringLiteral("occurrences")).toArray()) {
                const int idx = m_player->indexOfOccurrence(item.toString());
                if (idx < 0) return error(QStringLiteral("One or more target queue occurrences were not found"), QStringLiteral("not-found"));
                rows.append(idx);
            }
        } else if (args.contains(QStringLiteral("rows")) && args.value(QStringLiteral("rows")).isArray()) {
            for (const auto &item : args.value(QStringLiteral("rows")).toArray()) {
                const int idx = item.toInt(-1);
                if (idx < 0 || idx >= m_player->queue().size()) {
                    return error(QStringLiteral("Target queue row is out of bounds"), QStringLiteral("not-found"));
                }
                rows.append(idx);
            }
        } else {
            return error(QStringLiteral("Expected \"occurrences\" or \"rows\" array"));
        }
        if (rows.isEmpty()) return error(QStringLiteral("Target row list is empty"));
        if (command == QLatin1String("queue-remove")) {
            const auto revision = args.value(QStringLiteral("expected_queue_revision"));
            if (!queuePrecondition(args).isEmpty() || (!revision.isUndefined()
                && revision.toInteger(-1) != static_cast<qint64>(m_player->queueRevision()))) {
                return error(QStringLiteral("The queue changed before the edit"), QStringLiteral("stale-precondition"));
            }
            recordUserQueueRemovals(rows);
            m_player->removeRows(rows, effectiveActor);
        } else {
            if ((args.contains(QStringLiteral("occurrences")) && args.contains(QStringLiteral("rows")))
                || QSet<int>(rows.cbegin(), rows.cend()).size() != rows.size())
                return error(QStringLiteral("Queue move requires unique source occurrences"), QStringLiteral("invalid-request"));
            int dest = -1;
            if (const auto refusal = queueDestination(dest, rows); !refusal.isEmpty()) return refusal;
            m_player->moveRows(rows, dest, effectiveActor);
        }
        return {
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == QLatin1String("queue-clear")) {
        if (!m_queueSession->detachObservedQueue())
            return error(QStringLiteral("Could not save the playlist draft."), QStringLiteral("playlist-error"));
        clearDynamicQueueContinuation();
        if (args.value(QStringLiteral("keep_current")).toBool(false)) {
            m_player->clearKeepingCurrent(effectiveActor);
        } else {
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->clearAll(effectiveActor);
        }
        return {
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == QLatin1String("queue-replace")) {
        const bool derived = args.value(QStringLiteral("derived")).toBool(false);
        QVector<Track> tracks;
        if (derived) {
            const auto expected = args.value(QStringLiteral("expected_queue_revision"));
            if (expected.isUndefined()) {
                return error(QStringLiteral("Derived queue replacement requires a queue revision precondition"),
                             QStringLiteral("missing-precondition"));
            }
            if (!queuePrecondition(args).isEmpty()
                || expected.toInteger(-1) != static_cast<qint64>(m_player->queueRevision())) {
                return error(QStringLiteral("The queue changed before the derived replacement was applied"),
                             QStringLiteral("stale-precondition"));
            }
            if (args.contains(QStringLiteral("tracks"))) {
                const auto rows = args.value(QStringLiteral("tracks"));
                if (!rows.isArray() || args.contains(QStringLiteral("paths"))
                    || !resolveQueueOccurrences(rows.toArray(), m_player->queue(), tracks)) {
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
            if (args.contains(QStringLiteral("tracks")) || args.contains(QStringLiteral("paths"))) {
                if (const QString err = parseTracksArg(args, tracks); !err.isEmpty()) return error(err);
            }
            hydrateExtensionTracks(tracks);
        }
        const int idx = args.value(QStringLiteral("index")).toInt(-1);
        const int boundary = args.value(QStringLiteral("boundary")).toInt(-1);
        const bool recordUndo = args.value(QStringLiteral("record_undo")).toBool(true);
        if (!derived) {
            if (!m_queueSession->detachObservedQueue())
                return error(QStringLiteral("Could not save the playlist draft."), QStringLiteral("playlist-error"));
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
        }
        m_player->resetQueue(tracks, idx, boundary,
                             derived ? PlayerCore::QueueResetIntent::DerivedEdit
                                     : PlayerCore::QueueResetIntent::IntentionalReplace,
                             effectiveActor, recordUndo);
        scheduleExtensionQueueBackfill();
        return {
            {QStringLiteral("status"), ipcStatus()},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
        };
    }
    if (command == QLatin1String("queue-undo") || command == QLatin1String("queue-redo")) {
        const QString policyText = args.value(QStringLiteral("policy")).toString().trimmed().toLower();
        const auto policy = (policyText == QLatin1String("refuse-if-would-remove-active"))
            ? PlayerCore::UndoPolicy::RefuseIfWouldRemoveActive
            : PlayerCore::UndoPolicy::PreserveActiveAround;
        const auto outcome = command == QLatin1String("queue-undo")
            ? m_player->undoQueueEditForActor(effectiveActor, policy)
            : m_player->redoQueueEditForActor(effectiveActor, policy);
        if (outcome.status == PlayerCore::UndoStatus::Conflict) {
            QJsonObject out = error(outcome.errorMessage, outcome.errorCode);
            out.insert(QStringLiteral("undo_status"), QStringLiteral("conflict"));
            out.insert(QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor));
            out.insert(QStringLiteral("redo_depth"), m_player->redoDepthForActor(effectiveActor));
            return out;
        }
        return {
            {QStringLiteral("applied"), outcome.status == PlayerCore::UndoStatus::Applied},
            {QStringLiteral("undo_status"), outcome.status == PlayerCore::UndoStatus::Applied
                ? QStringLiteral("applied") : QStringLiteral("empty")},
            {QStringLiteral("undo_depth"), m_player->undoDepthForActor(effectiveActor)},
            {QStringLiteral("redo_depth"), m_player->redoDepthForActor(effectiveActor)},
            {QStringLiteral("revision"), static_cast<qint64>(m_player->queueRevision())},
            {QStringLiteral("status"), ipcStatus()},
        };
    }
    if (command == QLatin1String("queue-history")) {
        QJsonArray entries;
        for (const auto &entry : m_player->queueOperationHistory()) {
            entries.append(QJsonObject{
                {QStringLiteral("seq"), static_cast<qint64>(entry.seq)},
                {QStringLiteral("timestamp_ms"), static_cast<qint64>(entry.timestampMs)},
                {QStringLiteral("actor_id"), entry.actorId},
                {QStringLiteral("operation"), entry.operation},
                {QStringLiteral("occurrence_ids"), QJsonArray::fromStringList(entry.occurrenceIds)},
            });
        }
        return {{QStringLiteral("entries"), entries}};
    }

    if (command == QLatin1String("portable-prepare") || command == QLatin1String("portable-import")
        || command == QLatin1String("portable-export") || command == QLatin1String("portable-match")
        || command == QLatin1String("portable-matches"))
        return handlePortableIpc(command, args);
    if (command == QLatin1String("genre-settings-edit")) {
        using namespace muzaiten::domain;
        if (!args.contains(QStringLiteral("store_generation")))
            return error(QStringLiteral("Select the running Core generation"));
        GenreSettingsEdit edit;
        const auto term = args.value(QStringLiteral("term")).toString();
        const auto action = args.value(QStringLiteral("action")).toString();
        if (action == QLatin1String("set")) {
            edit = EditGenreAlias{term, args.value(QStringLiteral("canonical")).toString()};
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
            reply(result ? QJsonObject{{QStringLiteral("term"), *result}}
                         : error(QString::fromStdString(result.error().detail)));
        });
        return {};
    }
    if (command == QStringLiteral("extensions-reports")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Managing reports requires a running instance"));
        m_extensions->manageReports(args, reply);
        return {};
    }
    if (command == QStringLiteral("extensions-install") || command == QStringLiteral("extensions-check-updates")
        || command == QStringLiteral("extensions-install-update")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Extension releases require a running instance"));
        const auto operation = command.endsWith(QLatin1String("check-updates")) ? QStringLiteral("check")
            : command.endsWith(QLatin1String("install-update")) ? QStringLiteral("download") : QStringLiteral("install");
        if ((args.contains(QStringLiteral("adopt_local")) && !args.value(QStringLiteral("adopt_local")).isBool())
            || (args.contains(QStringLiteral("allow_offline_activation"))
                && !args.value(QStringLiteral("allow_offline_activation")).isBool())) {
            reply(error(QStringLiteral("Invalid extension release option")));
            return {};
        }
        if (operation != QLatin1String("install") && args.value(QStringLiteral("adopt_local")).toBool()) {
            reply(error(QStringLiteral("--adopt-local is only supported for local installs")));
            return {};
        }
        m_extensions->releaseCommand(operation, args, reply);
        return {};
    }
    if (command == QStringLiteral("extensions-auto-update")) {
        if (!args.value("enabled").isBool()) return error(QStringLiteral("Choose on or off"));
        return m_extensions->setAutoUpdate(args.value("id").toString(), args.value("enabled").toBool());
    }
    if (command == QStringLiteral("extensions-online-checks")) {
        if (!args.value("enabled").isBool()) return error(QStringLiteral("Choose on or off"));
        if (!m_extensions->setOnlineReleaseChecks(args.value("enabled").toBool()))
            return error(QStringLiteral("Could not save online check setting"));
        return {{"ok", true}, {"online_checks", m_extensions->onlineReleaseChecks()}};
    }
    if (command == QStringLiteral("extensions-update")) {
        const auto reply = m_ipc->deferReply();
        if (!reply) return error(QStringLiteral("Extension updates require a running IPC owner"));
        QStringList grants;
        const auto list = args.value(QStringLiteral("grants"));
        if (!list.isUndefined()) {
            if (!list.isArray() || list.toArray().size() > 64) {
                reply(error(QStringLiteral("Invalid optional extension capabilities")));
                return {};
            }
            for (const auto &grant : list.toArray()) {
                if (!grant.isString() || grant.toString().isEmpty()) {
                    reply(error(QStringLiteral("Invalid optional extension capability")));
                    return {};
                }
                grants.append(grant.toString());
            }
        }
        m_extensions->approveUpdate(args.value(QStringLiteral("id")).toString(), grants, [reply, error](bool ok, QString reason) {
            reply(ok ? QJsonObject{{QStringLiteral("accepted"), true}} : error(reason));
        });
        return {};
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
        if (args.contains(QStringLiteral("offset_ms")) || args.contains(QStringLiteral("offsetMs"))) {
            const QJsonValue offset = args.contains(QStringLiteral("offset_ms"))
                ? args.value(QStringLiteral("offset_ms"))
                : args.value(QStringLiteral("offsetMs"));
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->seekRelative(static_cast<qint64>(offset.toDouble()));
        } else if (args.contains(QStringLiteral("ms"))) {
            m_output->invalidatePendingTransport();
            m_playbackStateKeeper->invalidateResume();
            m_player->seekTo(std::max<qint64>(0, static_cast<qint64>(args.value(QStringLiteral("ms")).toDouble())));
        } else {
            return error(QStringLiteral("seek needs \"ms\" or \"offset_ms\""));
        }
        return status();
    }
    if (command == QLatin1String("volume")) {
        double percent = 0.0;
        if (args.contains(QStringLiteral("percent"))) {
            percent = args.value(QStringLiteral("percent")).toDouble();
        } else if (args.contains(QStringLiteral("delta_percent")) || args.contains(QStringLiteral("deltaPercent"))) {
            const QJsonValue delta = args.contains(QStringLiteral("delta_percent"))
                ? args.value(QStringLiteral("delta_percent"))
                : args.value(QStringLiteral("deltaPercent"));
            percent = m_player->volume() * 100.0 + delta.toDouble();
        } else {
            return error(QStringLiteral("volume needs \"percent\" or \"delta_percent\""));
        }
        m_player->setVolume(percent / 100.0);
        return status();
    }
    if (command == QLatin1String("repeat")) {
        const QString modeText = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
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
        const QString modeText = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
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
        const QJsonArray tracks = ipcQueueSlice(args, command == QLatin1String("queue-slice"), slice);
        const qint64 queueRev = static_cast<qint64>(m_player ? m_player->queueRevision() : 0);
        QJsonObject out{
            {QStringLiteral("queue_can_generate"), queueCanGenerate()},
            {QStringLiteral("queue_continuation_kind"), queueContinuationKind()},
            {QStringLiteral("queue_autoplay_source"), queueAutoplaySource()},
            {QStringLiteral("queue_autoplay_source_id"), queueAutoplaySourceId()},
            {QStringLiteral("queue_autoplay_preference"), queueAutoplayPreference()},
            {QStringLiteral("queue_autoplay_label"), queueAutoplayLabel()},
            {QStringLiteral("queue_autoplay_reason"), queueAutoplayReason()},
            {QStringLiteral("queue_autoplay_sources"), queueAutoplaySourcesJson()},
            {QStringLiteral("queue_autoplay_run"), queueAutoplayRun()},
            {QStringLiteral("queue_generated_start_index"), queueGeneratedStartIndex()},
            {QStringLiteral("dynamic_queue_has_more"), dynamicQueueHasMore()},
            {QStringLiteral("dynamic_queue_loading"), dynamicQueueLoading()},
            {QStringLiteral("dynamic_queue_generated"), dynamicQueueIsGenerated()},
            {QStringLiteral("autoplay"), queueAutoplay()},
            {QStringLiteral("index"), m_player ? m_player->queueIndex() : -1},
            {QStringLiteral("revision"), queueRev},
            {QStringLiteral("queue_revision"), queueRev},
            {QStringLiteral("effect_watermark"), static_cast<qint64>(m_ipcEffectWatermark)},
            {QStringLiteral("incarnation"), static_cast<qint64>(m_ipcIncarnation)},
            {QStringLiteral("total_count"), slice.totalCount},
            {QStringLiteral("offset"), slice.offset},
            {QStringLiteral("sliced"), slice.sliced},
            {QStringLiteral("play_next_insert_index"), m_player ? m_player->playNextInsertIndex() : -1},
            {QStringLiteral("has_more"), slice.hasMore},
            {QStringLiteral("queue_is_playlist_sourced"), queueIsPlaylistSourced()},
            {QStringLiteral("tracks"), tracks},
        };
        if (slice.sliced) {
            out.insert(QStringLiteral("limit"), slice.limit);
        }
        if (const QString gen = ipcStoreGeneration(); !gen.isEmpty()) {
            out.insert(QStringLiteral("generation"), gen);
        }
        return out;
    }
    if (command == QLatin1String("queue-jump")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const auto &queue = m_player->queue();
        int index = args.value(QStringLiteral("index")).toInt(-1);
        if (args.contains(QStringLiteral("occurrence"))) {
            const auto occurrence = args.value(QStringLiteral("occurrence")).toString();
            const auto row = std::ranges::find(queue, occurrence, &Track::queueOccurrenceId);
            if (args.contains(QStringLiteral("index")) || occurrence.isEmpty() || row == queue.end())
                return error(QStringLiteral("Unknown or ambiguous queue occurrence"));
            index = static_cast<int>(row - queue.begin());
        }
        if (index < 0 || index >= m_player->queue().size()) {
            return error(QStringLiteral("queue-jump needs \"index\" in 0..%1").arg(m_player->queue().size() - 1));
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
        const QString text = args.value(QStringLiteral("query")).toString().trimmed();
        if (text.isEmpty()) {
            return error(QStringLiteral("search needs a non-empty \"query\""));
        }
        const int limit = std::clamp(args.value(QStringLiteral("limit")).toInt(50), 1, 500);
        QJsonArray results;
        if (m_selectedHistory) {
            if (!m_database->beginTransaction()) return error(QStringLiteral("Search snapshot is unavailable"));
            const auto rollback = muzaiten::native::makeScopeGuard([this] { m_database->rollbackTransaction(); });
            try {
                const Search::SelectedSearchSource source(*m_database, m_selectedHistory->corePath());
                Search::SearchIndex index;
                index.append(source.read([] { return false; }));
                for (const auto &match : index.match(Search::SearchQuery::parse(text), false)) {
                    if (results.size() == limit) break;
                    results.append(trackJson(Search::trackFromRecord(match.rec)));
                }
            } catch (const std::exception &) {
                return error(QStringLiteral("Core search is unavailable"));
            }
        } else {
            for (const Track &track : m_database->searchTracksLike(text, limit)) results.append(trackJson(track));
        }
        return QJsonObject{{QStringLiteral("results"), results}};
    }
    const auto portableTarget = [&]() -> std::pair<QString, QString> {
        std::pair<QString, QString> result;
        for (const auto &key : {QStringLiteral("recording"), QStringLiteral("file"),
                                QStringLiteral("occurrence"), QStringLiteral("playlist")}) {
            if (!args.contains(key)) continue;
            if (!result.first.isEmpty()) return {QStringLiteral("ambiguous"), {}};
            result = {key, args.value(key).toString()};
        }
        return result;
    };
    if (command == QLatin1String("play-extension")) {
        const MediaRef ref{args.value(QStringLiteral("extension")).toString(), args.value(QStringLiteral("item")).toString()};
        Track track;
        track.path = ref.toUri();
        if (track.path.isEmpty()) return error(QStringLiteral("Invalid extension or item ID"));
        const auto route = serviceRouting()->routeTrack(track);
        if (route.status != ServiceRouteResult::Status::Routed && route.status != ServiceRouteResult::Status::ConnectionsLoading)
            return error(route.message.isEmpty() ? QStringLiteral("Extension playback is unavailable") : route.message);
        return submitQueueTracks({track}, QueuePlacement::Append, true, 0, effectiveActor);
    }
    if (command == QLatin1String("play-file") || command == QLatin1String("enqueue")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const bool enqueue = command == QLatin1String("enqueue");
        PlayIntent playIntent = PlayIntent::Default;
        if (args.contains(QStringLiteral("placement"))) {
            if (!args.value(QStringLiteral("placement")).isString()) {
                return error(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
            }
            const auto parsed = parsePlayIntent(args.value(QStringLiteral("placement")).toString());
            if (!parsed) {
                return error(QStringLiteral("placement must be \"default\", \"append\", or \"replace\""),
                             QStringLiteral("invalid-request"));
            }
            playIntent = *parsed;
        }
        const auto [kind, id] = portableTarget();
        QVector<Track> tracks;
        if (!kind.isEmpty()) {
            if (args.contains(QStringLiteral("path")) || args.contains(QStringLiteral("paths")))
                return error(QStringLiteral("Use one portable target or local paths"));
            if (!enqueue && m_selectedHistory && kind == QLatin1String("occurrence"))
                return dispatchIpcCommand(QStringLiteral("queue-jump"), args, effectiveActor, effectiveCommandId);
            tracks = portableTracks(kind, id);
            if (tracks.isEmpty()) return error(QStringLiteral("Portable playback target is unavailable"));
        } else {
            QStringList requestedPaths;
            if (enqueue) {
                const auto paths = args.value(QStringLiteral("paths")).toArray();
                if (paths.isEmpty()) return error(QStringLiteral("enqueue needs a non-empty paths array"));
                requestedPaths.reserve(paths.size());
                for (const auto &path : paths) requestedPaths.push_back(path.toString());
            } else {
                requestedPaths.push_back(args.value(QStringLiteral("path")).toString());
            }
            const auto sources = radioSources();
            if (m_selectedHistory) {
                QVector<std::optional<Track>> resolved(requestedPaths.size());
                QVector<qsizetype> unmanagedIndices;
                QStringList unmanagedPaths;
                for (qsizetype i = 0; i < requestedPaths.size(); ++i) {
                    const QString &input = requestedPaths.at(i);
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.isEmpty()) {
                        resolved[i] = std::move(track);
                    } else if (!input.isEmpty() && TrackJson::publicPath(input) == input && !isExtensionMedia(input)) {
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
                    const bool next = enqueue && args.value(QStringLiteral("next")).toBool();
                    const bool play = args.value(QStringLiteral("play")).toBool() && enqueue;
                    const bool hasExpectedRevision = args.contains(QStringLiteral("revision"));
                    const qint64 expectedRevision = args.value(QStringLiteral("revision")).toInteger(-1);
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
                                if (slot && !slot->path.isEmpty()) merged.push_back(std::move(*slot));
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
                            if (enqueue) reply.insert(QStringLiteral("enqueued"), static_cast<int>(merged.size()));
                            deferred(reply);
                        }, [ipcCancel] { return ipcCancel->load(std::memory_order_acquire); });
                    return {};
                }
                for (auto &slot : resolved) {
                    if (slot && !slot->path.isEmpty()) tracks.push_back(std::move(*slot));
                }
            } else {
                for (const QString &input : requestedPaths) {
                    auto track = ipcPathTrack(sources, input);
                    if (!track.path.isEmpty()) tracks.push_back(std::move(track));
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
        const bool next = enqueue && args.value(QStringLiteral("next")).toBool();
        const bool play = args.value(QStringLiteral("play")).toBool() && enqueue;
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
        if (enqueue) reply.insert(QStringLiteral("enqueued"), static_cast<int>(tracks.size()));
        return reply;
    }
    if (command == QLatin1String("rate") || command == QLatin1String("prefer")) {
        if (const auto stale = queuePrecondition(args); !stale.isEmpty()) return error(stale);
        const bool prefer = command == QLatin1String("prefer");
        const auto preference = args.value(QStringLiteral("preference")).toString();
        if (prefer && preference != QLatin1String("like") && preference != QLatin1String("dislike")
            && preference != QLatin1String("clear")) return error(QStringLiteral("prefer needs like, dislike, or clear"));
        const auto [kind, id] = portableTarget();
        if (!m_selectedHistory && (prefer || !kind.isEmpty()))
            return error(QStringLiteral("Portable annotations require a Core generation"));
        int rating = -1;
        if (!prefer && !args.value(QStringLiteral("clear")).toBool()) {
            rating = args.contains(QStringLiteral("rating"))
                ? args.value(QStringLiteral("rating")).toInt(-1)
                : args.value(QStringLiteral("rating0To100")).toInt(-1);
            if (rating < 0 || rating > 100) return error(QStringLiteral("rate needs a rating in 0..100 or clear"));
        }
        Track rated;
        QString recording;
        if (kind.isEmpty()) {
            const QString pathArg = args.value(QStringLiteral("path")).toString();
            const QString connArg = args.value(QStringLiteral("extension_connection_id")).toString().trimmed();
            if (!pathArg.isEmpty()) {
                if (isExtensionMedia(pathArg)) {
                    const auto sameExtensionUri = [](const QString &a, const QString &b) -> bool {
                        if (a == b) return true;
                        const auto ra = MediaRef::fromUri(a);
                        const auto rb = MediaRef::fromUri(b);
                        return ra && rb && ra->extensionId == rb->extensionId && ra->item == rb->item;
                    };
                    QVector<Track> candidates;
                    QVector<Track> publicRouteCandidates;
                    const auto consider = [&](const Track &cand, bool allowPublicOnRoute) {
                        if (cand.path.isEmpty() || !sameExtensionUri(cand.path, pathArg)) return;
                        if (!connArg.isEmpty()) {
                            if (cand.extensionConnectionId == connArg) {
                                candidates.push_back(cand);
                            } else if (allowPublicOnRoute && cand.extensionConnectionId.isEmpty()) {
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
                                    : QStringLiteral("acct:%1").arg(key->account);
                            } else if (!cand.extensionConnectionId.isEmpty()) {
                                owner = QStringLiteral("conn:%1").arg(cand.extensionConnectionId);
                            } else if (cand.extensionListing && cand.extensionListing->accountScoped
                                       && !cand.extensionListing->ownerAccount.isEmpty()) {
                                owner = QStringLiteral("owner:%1").arg(cand.extensionListing->ownerAccount);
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
                    if (rated.path.isEmpty() && m_player != nullptr) {
                        const Track cur = m_player->currentTrack();
                        if (cur.path == pathArg) {
                            rated = cur;
                        } else {
                            for (const Track &queued : m_player->queue()) {
                                if (queued.path == pathArg) {
                                    rated = queued;
                                    break;
                                }
                            }
                        }
                    }
                    if (rated.path.isEmpty() && !m_selectedHistory && m_database != nullptr) {
                        rated = m_database->trackForPath(cleanPath(pathArg));
                    }
                    if (rated.path.isEmpty()) {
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
                if (rated.path.isEmpty()) return error(QStringLiteral("No current track to annotate"));
                if (!connArg.isEmpty() && rated.extensionConnectionId != connArg) {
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
            const auto revision = args.value(QStringLiteral("revision")).toInteger(-1);
            const auto queueRevision = revision >= 0
                ? std::optional(m_player->queueRevisionFence(static_cast<quint64>(revision)))
                : std::nullopt;
            editPortableAnnotation(rated, recording, prefer ? preference : QString(), rating,
                [reply = std::move(reply)](QJsonObject outcome) { if (reply) reply(outcome); }, queueRevision);
            return {};
        }
        const auto oldRating = m_database->trackRatingSnapshot(rated.path);
        bool ok = false;
        if (rating >= 0) {
            ok = m_database->setUserTrackRating(rated.path, rating);
            if (ok) {
                m_database->setPendingTrackRatingWrite(rated.path, rating, QStringLiteral("pending"));
            }
        } else {
            ok = m_database->clearUserTrackRating(rated.path);
            if (ok) {
                m_database->clearPendingTrackRatingWrite(rated.path);
            }
        }
        if (!ok) {
            return error(QStringLiteral("rate failed: %1").arg(m_database->lastError()));
        }
        Track eventTrack = rated;
        if (eventTrack.musicBrainz.recordingId.isEmpty()) {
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
            m_runtimeIpcV2->notifyRatingChanged(rated.path, rating >= 0 ? rating : rated.rating0To100);
        }
        return status();
    }
    if (command == QLatin1String("scrobble-backfill")) {
        const QString service = args.value(QStringLiteral("service")).toString().trimmed().toLower();
        if (service == QLatin1String("cancel")) {
            cancelBackfill();
            return QJsonObject{{QStringLiteral("backfill"), QStringLiteral("cancel-requested")}};
        }
        if (service == QLatin1String("reset")) {
            const QString target = args.value(QStringLiteral("target")).toString().trimmed().toLower();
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
            return QJsonObject{{QStringLiteral("backfill"), result}, {QStringLiteral("service"), target}};
        }
        if (service == QLatin1String("status")) {
            const BackfillStatus current = backfillStatus();
            return QJsonObject{
                {QStringLiteral("service"), current.service},
                {QStringLiteral("running"), current.running},
                {QStringLiteral("processed"), current.processed},
                {QStringLiteral("inserted"), current.inserted},
                {QStringLiteral("reachedTs"), static_cast<double>(current.reachedTs)},
                {QStringLiteral("totalListens"), static_cast<double>(current.totalListens)},
                {QStringLiteral("message"), current.lastMessage},
            };
        }
        const QString result = startBackfill(service);
        if (result == QLatin1String("unknown-service")) {
            return error(QStringLiteral("scrobble-backfill needs \"service\": \"listenbrainz\", \"lastfm\", \"status\", or \"cancel\""));
        }
        return QJsonObject{{QStringLiteral("backfill"), result}, {QStringLiteral("service"), service}};
    }
    const auto cancelDeferredRadio = [this](quint64 preparationId) {
        cancelRadioStartPreparation(preparationId);
    };
    if (command == QLatin1String("start-taste-radio")) {
        const QString name = args.value(QStringLiteral("name")).toString();
        if (!TasteProfiles::validName(name)) {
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
            const auto input = args.value(QStringLiteral("path")).toString();
            if (!input.isEmpty() && TrackJson::publicPath(input) == input && !isExtensionMedia(input))
                path = absoluteFilePath(input);
        } else if (!args.contains(QStringLiteral("path")) && (kind == QLatin1String("file") || kind == QLatin1String("recording"))) {
            const auto tracks = portableTracks(kind, id);
            if (!tracks.isEmpty()) path = tracks.front().path;
        }
        if (path.isEmpty()) return error(QStringLiteral("start-radio needs a library path or playable portable key"));
        const bool started = startRadio(path);
        return QJsonObject{{QStringLiteral("radio"),
                            started ? QStringLiteral("started") : QStringLiteral("unknown-track")}};
    }
    if (command == QLatin1String("start-artist-radio")) {
        const QString artist = args.value(QStringLiteral("artist")).toString().trimmed();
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
        const QString mode = args.value(QStringLiteral("mode")).toString().trimmed().toLower();
        if (!RadioMix::modeFromString(mode)) {
            return QJsonObject{{QStringLiteral("mix"), QStringLiteral("unknown-mode")}};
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
        QJsonArray picks;
        if (m_radioSession) {
            QHash<QString, const Track *> queuedTracks;
            QSet<QString> repeatedPaths;
            for (const Track &track : m_player->queue()) {
                if (track.path.isEmpty()) continue;
                if (queuedTracks.contains(track.path)) repeatedPaths.insert(track.path);
                else queuedTracks.insert(track.path, &track);
            }
            for (const RadioSession::PickReason &reason : m_radioSession->pickReasons()) {
                QJsonObject pick{
                    {QStringLiteral("path"), TrackJson::publicPath(reason.path)},
                    {QStringLiteral("components"), reasonComponentsJson(reason.components)},
                    {QStringLiteral("sentence"), ReasonText::sentence(reason.components)},
                    {QStringLiteral("breakdown"), ReasonText::breakdown(reason.components)},
                };
                if (const auto *queued = queuedTracks.value(reason.path)) {
                    const auto display = trackJson(*queued);
                    auto keys = display.value(QStringLiteral("portable")).toObject();
                    if (repeatedPaths.contains(reason.path)) keys.remove(QStringLiteral("occurrence_id"));
                    if (!keys.isEmpty()) pick.insert(QStringLiteral("portable"), keys);
                    pick.insert(QStringLiteral("artist"), display.value(QStringLiteral("artist")));
                    pick.insert(QStringLiteral("title"), display.value(QStringLiteral("title")));
                }
                picks.append(pick);
            }
        }
        return QJsonObject{
            {QStringLiteral("active"), static_cast<bool>(m_radioSession)},
            {QStringLiteral("kind"), m_radioSessionKind},
            {QStringLiteral("picks"), picks},
        };
    }
    if (command == QLatin1String("stop-radio")) {
        stopRadio();
        return QJsonObject{{QStringLiteral("radio"), QStringLiteral("stopped")}};
    }
    if (m_runtimeIpcV2 != nullptr) {
        if (auto handled = m_runtimeIpcV2->dispatch(command, args, effectiveActor, effectiveCommandId)) {
            return *handled;
        }
    }
    return error(QStringLiteral("unknown command \"%1\"").arg(command));
}

