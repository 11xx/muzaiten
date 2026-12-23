#include "runtime/RuntimeHost.h"
#include "core/StartupTiming.h"

#include "app/AppCore.h"
#include "app/RecoveryFolder.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionHost.h"
#include "ipc/IpcServer.h"
#include "ipc/IpcSocket.h"
#include "playback/GStreamerInit.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "runtime/CoreClient.h"
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "runtime/SnapshotPublisher.h"
#include "scanner/CoreScanStore.h"

#include "native/Crypto.h"
#include "native/ScopeGuard.h"
#include "native/Signal.h"

#include <QHash>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <deque>
#include <exception>
#include <mutex>
#include <pthread.h>
#include <thread>

struct RuntimeHost::ThreadRunner {
    muzaiten::native::EventLoop loop;
    std::thread thread;
};

struct RuntimeHost::State {
    struct DedupEntry {
        quint64 commandId = 0;
        QByteArray payloadHash;
        qint64 recordedAtMs = 0;
        CommandReply reply;
        muzaiten::PlayInstanceId playInstanceId;
        Async::Revision effectWatermark = 0;
    };
    struct ActorDedupWindow {
        quint64 evictedFloorId = 0;
        QHash<quint64, DedupEntry> entries;
        std::deque<quint64> order;
    };
    struct TrackedPlayInstance {
        Async::RequestId request = 0;
        quint64 commandId = 0;
        QString actorId;
        muzaiten::PlayInstanceId playInstanceId;
        bool durableEmitted = false;
        bool terminalEmitted = false;
    };

    std::unique_ptr<AppCore> core;
    std::unique_ptr<SnapshotPublisher> publisher;
    muzaiten::native::AliveGuard runtimeAlive;
    std::vector<muzaiten::native::ScopedConnection> nativeConns;
    std::atomic<bool> stopping = false;
    bool waitingForCatalogue = false;
    std::atomic<bool> clean = false;
    std::atomic<bool> reported = false;
    std::atomic<Async::Revision> latestSnapshotRevision = 0;
    mutable std::mutex policyMutex;
    QString storeGeneration;
    quint64 incarnation = 1;
    std::function<qint64()> clock;
    qint64 dedupWindowMs = 60000;
    int dedupMaxEntriesPerActor = 256;
    QHash<QString, ActorDedupWindow> dedupWindows;

    // Runtime-thread-only causal milestone tracking (I10).
    bool inExecuteCommand = false;
    Async::RequestId activeRequest = 0;
    quint64 activeCommandId = 0;
    QString activeActorId;
    muzaiten::PlayInstanceId activeMintedPlayInstanceId;
    QVector<CommandMilestone> deferredMilestones;
    QHash<QString, TrackedPlayInstance> trackedPlayInstances;

    qint64 nowMs() const
    {
        std::function<qint64()> fn;
        {
            std::scoped_lock lock(policyMutex);
            fn = clock;
        }
        return fn ? fn() : static_cast<qint64>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
    }
};

namespace {
StartupStorage::Issue catalogueIssue(const muzaiten::domain::CoreError &error,
    const muzaiten::domain::HistoryPath *pair)
{
    using muzaiten::domain::StoreOperation;
    StartupStorage::Issue issue{QStringLiteral("catalogue"), {}, QString::fromStdString(error.detail)};
    if (pair && error.operation != StoreOperation::None) {
        const bool core = error.operation == StoreOperation::OpenCore;
        issue.store = core ? QStringLiteral("Core") : QStringLiteral("History");
        issue.path = QString::fromStdString(core ? pair->corePath().filePath() : pair->filePath());
        issue.error.prepend(error.operation == StoreOperation::InspectHistory
            ? QStringLiteral("Inspect existing database: ") : QStringLiteral("Open database: "));
    }
    if (error.sqliteResult)
        issue.error += QStringLiteral(" (SQLite result %1)").arg(error.sqliteResult);
    return issue;
}

void deliverCommand(muzaiten::native::EventLoop *hostLoop, RuntimeHost *receiver,
                    muzaiten::native::AliveToken hostAlive, CommandReply reply)
{
    if (!hostLoop || !receiver || !hostAlive.alive()) return;
    muzaiten::native::postGuarded(*hostLoop, std::move(hostAlive), [receiver, reply = std::move(reply)]() mutable {
        receiver->commandFinished(std::move(reply));
    });
}

void deliverMilestone(muzaiten::native::EventLoop *hostLoop, RuntimeHost *receiver,
                      muzaiten::native::AliveToken hostAlive, CommandMilestone milestone)
{
    if (!hostLoop || !receiver || !hostAlive.alive()) return;
    muzaiten::native::postGuarded(*hostLoop, std::move(hostAlive), [receiver, milestone = std::move(milestone)]() mutable {
        receiver->commandMilestone(std::move(milestone));
    });
}

QByteArray computeCommandPayloadHash(const CoreCommand &command)
{
    muzaiten::native::Sha256Hasher hash;
    const auto addInt = [&hash](qint64 v) {
        hash.update(std::string_view(reinterpret_cast<const char *>(&v), sizeof(v)));
    };
    const auto addDouble = [&hash](double v) {
        hash.update(std::string_view(reinterpret_cast<const char *>(&v), sizeof(v)));
    };
    const auto addStr = [&hash, &addInt](const QString &s) {
        const QByteArray utf8 = s.toUtf8();
        addInt(utf8.size());
        hash.update(std::string_view(utf8.constData(), static_cast<std::size_t>(utf8.size())));
    };
    const auto addStdStr = [&hash, &addInt](const std::string &s) {
        addInt(static_cast<qint64>(s.size()));
        hash.update(std::string_view(s.data(), s.size()));
    };
    addInt(static_cast<qint64>(command.kind));
    addStr(command.row.occurrenceId);
    addStr(command.row.path);
    addInt(command.row.row);
    addInt(command.rows.size());
    for (const auto &r : command.rows) {
        addStr(r.occurrenceId);
        addStr(r.path);
        addInt(r.row);
    }
    addInt(static_cast<qint64>(command.moveTargetKind));
    addStr(command.afterOccurrenceId);
    addStr(command.expectedPlayInstanceId);
    addInt(command.globalTransport ? 1 : 0);
    addInt(command.envelope.accessTier ? static_cast<qint64>(*command.envelope.accessTier) : -1);
    addInt(command.tracks.size());
    for (const auto &t : command.tracks) {
        addStdStr(t.path);
        addStdStr(t.queueOccurrenceId);
        addStdStr(t.title);
    }
    addInt(command.paths.size());
    for (const auto &p : command.paths) addStr(p);
    addStr(command.text);
    addStr(command.subject);
    addInt(command.number);
    addInt(command.destination);
    addInt(command.index);
    addInt(command.boundary);
    addDouble(command.real);
    addInt(command.flag ? 1 : 0);
    addInt(command.notifyScrobbler ? 1 : 0);
    addInt(command.startPaused ? 1 : 0);
    addInt(command.explicitJump ? 1 : 0);
    addInt(command.userInitiated ? 1 : 0);
    addInt(static_cast<qint64>(command.resetIntent));
    addInt(command.expectedQueueRevision ? static_cast<qint64>(*command.expectedQueueRevision) : -1);
    addInt(command.expectedPlaylistRevision ? static_cast<qint64>(*command.expectedPlaylistRevision) : -1);
    addInt(static_cast<qint64>(command.undoPolicy));
    const auto digest = hash.finalizeBytes();
    return QByteArray(reinterpret_cast<const char *>(digest.data()), static_cast<qsizetype>(digest.size()));
}

}

CommandReply RuntimeHost::executeCommand(AppCore &core, SnapshotPublisher &publisher,
                                         RuntimeHost::State &hostState,
                                         Async::RequestId request, const CoreCommand &command)
{
    return executeCommandWithMilestones(core, publisher, hostState, request, command).reply;
}

RuntimeHost::ExecutionOutcome RuntimeHost::executeCommandWithMilestones(
    AppCore &core, SnapshotPublisher &publisher,
    RuntimeHost::State &hostState,
    Async::RequestId request, const CoreCommand &command)
{
    QString hostGeneration;
    quint64 hostIncarnation = 1;
    qint64 dedupWindowMs = 60000;
    int dedupMaxEntries = 256;
    {
        std::scoped_lock lock(hostState.policyMutex);
        hostGeneration = hostState.storeGeneration;
        hostIncarnation = hostState.incarnation;
        dedupWindowMs = hostState.dedupWindowMs;
        dedupMaxEntries = hostState.dedupMaxEntriesPerActor;
    }

    const QString effectiveActor = command.envelope.actorId.isEmpty()
        ? QString::fromStdString(PlayerCore::defaultActorId())
        : command.envelope.actorId;
    const quint64 effectiveCommandId = command.envelope.commandId != 0
        ? command.envelope.commandId
        : request;
    ExecutionOutcome execOutcome;
    CommandReply &result = execOutcome.reply;
    result = {request, publisher.queueRevision(), Async::Status::Ok, {}, false, hostIncarnation, effectiveActor};

    // I14: Enforce access-tier boundaries for CoreCommand dispatch.
    if (command.envelope.accessTier.has_value()) {
        const auto tier = *command.envelope.accessTier;
        if (tier == muzaiten::ClientAccessTier::Diagnostic) {
            result.status = Async::Status::Failed;
            result.error = {"unauthorized-tier",
                            "Diagnostic access tier cannot mutate runtime state"};
            return execOutcome;
        }
        if (tier == muzaiten::ClientAccessTier::Semantic) {
            using Kind = CoreCommand::Kind;
            switch (command.kind) {
            case Kind::ApplyPlaybackProfile:
            case Kind::ReleaseOutputDevice:
            case Kind::ShowWindow:
            case Kind::ReleaseWindow:
            case Kind::Quit:
                result.status = Async::Status::Failed;
                result.error = {"unauthorized-tier",
                                "Semantic access tier is not authorized for administrative or desktop commands"};
                return execOutcome;
            default:
                break;
            }
        }
    }

    // I1: Store generation fencing before dedup or any state mutation.
    const QString cmdGeneration = !command.envelope.storeGeneration.isEmpty()
        ? command.envelope.storeGeneration
        : command.storeGeneration;
    const auto generationMatches = [&hostGeneration](const QString &candidate) {
        if (hostGeneration.isEmpty()) {
            return candidate.isEmpty();
        }
        return candidate == hostGeneration;
    };
    bool generationBad = !generationMatches(cmdGeneration);
    if (!generationBad && !command.row.storeGeneration.isEmpty() && command.row.storeGeneration != hostGeneration) {
        generationBad = true;
    }
    if (!generationBad && !command.afterOccurrenceGeneration.isEmpty()
        && command.afterOccurrenceGeneration != hostGeneration) {
        generationBad = true;
    }
    if (!generationBad && !command.expectedPlayInstanceGeneration.isEmpty()
        && command.expectedPlayInstanceGeneration != hostGeneration) {
        generationBad = true;
    }
    for (const auto &r : command.rows) {
        if (!r.storeGeneration.isEmpty() && r.storeGeneration != hostGeneration) {
            generationBad = true;
            break;
        }
    }
    if (generationBad) {
        result.status = Async::Status::Failed;
        result.error = {"wrong-generation",
                        "Command store generation does not match the running instance"};
        return execOutcome;
    }

    // I8: Runtime incarnation check.
    if (command.envelope.incarnation != 0 && command.envelope.incarnation != hostIncarnation) {
        result.status = Async::Status::Failed;
        result.error = {"resync-required",
                        "Runtime incarnation changed; client must resync"};
        return execOutcome;
    }

    // I8: Bounded per-(actor, generation) command idempotency and expiry window.
    const qint64 nowMs = hostState.nowMs();
    const bool hasCommandId = command.envelope.commandId != 0;
    QString dedupKey;
    QByteArray payloadHash;
    if (hasCommandId) {
        dedupKey = effectiveActor + QLatin1Char('\x1f') + hostGeneration;
        payloadHash = command.envelope.payloadHash.isEmpty()
            ? computeCommandPayloadHash(command)
            : command.envelope.payloadHash;

        std::scoped_lock lock(hostState.policyMutex);
        if (!hostState.dedupWindows.contains(dedupKey) && hostState.dedupWindows.size() >= 1024) {
            for (auto it = hostState.dedupWindows.begin(); it != hostState.dedupWindows.end(); ) {
                auto &w = it.value();
                while (!w.order.empty()) {
                    const quint64 oldestId = w.order.front();
                    const auto eIt = w.entries.find(oldestId);
                    if (eIt == w.entries.end()) {
                        w.order.pop_front();
                        continue;
                    }
                    if (dedupWindowMs >= 0 && nowMs - eIt->recordedAtMs > dedupWindowMs) {
                        w.evictedFloorId = std::max(w.evictedFloorId, oldestId);
                        w.entries.erase(eIt);
                        w.order.pop_front();
                    } else {
                        break;
                    }
                }
                if (w.entries.isEmpty()) {
                    it = hostState.dedupWindows.erase(it);
                } else {
                    ++it;
                }
            }
            while (hostState.dedupWindows.size() >= 1024) {
                hostState.dedupWindows.erase(hostState.dedupWindows.begin());
            }
        }
        auto &window = hostState.dedupWindows[dedupKey];
        while (!window.order.empty()) {
            const quint64 oldestId = window.order.front();
            const auto it = window.entries.find(oldestId);
            if (it == window.entries.end()) {
                window.order.pop_front();
                continue;
            }
            if (dedupWindowMs >= 0 && nowMs - it->recordedAtMs > dedupWindowMs) {
                window.evictedFloorId = std::max(window.evictedFloorId, oldestId);
                window.entries.erase(it);
                window.order.pop_front();
            } else {
                break;
            }
        }
        if (const auto it = window.entries.constFind(command.envelope.commandId); it != window.entries.cend()) {
            if (it->payloadHash != payloadHash) {
                result.status = Async::Status::Failed;
                result.error = {"idempotency-conflict",
                                "Command ID was reused with a different payload"};
                return execOutcome;
            }
            execOutcome.reply = it->reply;
            execOutcome.reply.request = request;
            execOutcome.reply.deduplicated = true;
            execOutcome.mintedPlayInstanceId = it->playInstanceId;
            execOutcome.effectWatermark = it->effectWatermark;
            return execOutcome;
        }
        if (command.envelope.commandId <= window.evictedFloorId) {
            result.status = Async::Status::Failed;
            result.error = {"expired",
                            "Command ID fell outside the deduplication window"};
            return execOutcome;
        }
    }

    // I8: Optional remote freshness fence (`not_after`).
    if (command.envelope.notAfterMs.has_value() && nowMs > *command.envelope.notAfterMs) {
        result.status = Async::Status::Failed;
        result.error = {"command-expired",
                        "Command arrived after its freshness deadline"};
        return execOutcome;
    }

    auto recordDedup = [&](const ExecutionOutcome &finalOutcome) {
        if (!hasCommandId) return;
        std::scoped_lock lock(hostState.policyMutex);
        if (!hostState.dedupWindows.contains(dedupKey) && hostState.dedupWindows.size() >= 1024) {
            for (auto it = hostState.dedupWindows.begin(); it != hostState.dedupWindows.end(); ) {
                auto &w = it.value();
                while (!w.order.empty()) {
                    const quint64 oldestId = w.order.front();
                    const auto eIt = w.entries.find(oldestId);
                    if (eIt == w.entries.end()) {
                        w.order.pop_front();
                        continue;
                    }
                    if (dedupWindowMs >= 0 && nowMs - eIt->recordedAtMs > dedupWindowMs) {
                        w.evictedFloorId = std::max(w.evictedFloorId, oldestId);
                        w.entries.erase(eIt);
                        w.order.pop_front();
                    } else {
                        break;
                    }
                }
                if (w.entries.isEmpty()) {
                    it = hostState.dedupWindows.erase(it);
                } else {
                    ++it;
                }
            }
            while (hostState.dedupWindows.size() >= 1024) {
                hostState.dedupWindows.erase(hostState.dedupWindows.begin());
            }
        }
        auto &window = hostState.dedupWindows[dedupKey];
        window.entries.insert(command.envelope.commandId,
                              {command.envelope.commandId, payloadHash, nowMs, finalOutcome.reply,
                               finalOutcome.mintedPlayInstanceId, finalOutcome.effectWatermark});
        window.order.push_back(command.envelope.commandId);
        const int cap = std::max(1, dedupMaxEntries);
        while (window.entries.size() > cap && !window.order.empty()) {
            const quint64 oldestId = window.order.front();
            window.order.pop_front();
            if (window.entries.remove(oldestId) > 0) {
                window.evictedFloorId = std::max(window.evictedFloorId, oldestId);
            }
        }
    };

    auto *player = core.player();
    auto *output = core.outputController();
    using Kind = CoreCommand::Kind;

    // I9: Track-targeted play_instance fence vs expressly global hardware transport.
    if (!command.globalTransport && !command.expectedPlayInstanceId.isEmpty()) {
        const QString activePi = QString::fromStdString(player->playInstanceId());
        const auto activeState = player->playInstanceState();
        const bool activeAddressable = !activePi.isEmpty()
            && activeState != muzaiten::PlayInstanceState::None
            && activeState != muzaiten::PlayInstanceState::Ended
            && activeState != muzaiten::PlayInstanceState::Refused;
        if (!activeAddressable || activePi != command.expectedPlayInstanceId) {
            result.status = Async::Status::Failed;
            result.error = {"stale-play-instance",
                            "Target playback instance is no longer active"};
            recordDedup(execOutcome);
            return execOutcome;
        }
    }

    // I9: Class B occurrence/anchor resolution for row-addressed commands.
    int resolvedPlayAtRow = -1;
    int resolvedRefreshRow = -1;
    QVector<int> rows;
    int resolvedMoveDestination = command.destination;
    if (command.kind == Kind::PlayAt) {
        resolvedPlayAtRow = publisher.resolveOccurrenceRow(command.row);
        if (resolvedPlayAtRow < 0) {
            result.status = Async::Status::Failed;
            result.error = {"not-found",
                            "Target queue occurrence was not found"};
            recordDedup(execOutcome);
            return execOutcome;
        }
    }
    if (command.kind == Kind::RefreshRadioPicks) {
        resolvedRefreshRow = publisher.resolveOccurrenceRow(command.row);
        if (resolvedRefreshRow < 0) {
            result.status = Async::Status::Failed;
            result.error = {"not-found",
                            "Target queue occurrence was not found"};
            recordDedup(execOutcome);
            return execOutcome;
        }
    }
    if (command.kind == Kind::MoveRows || command.kind == Kind::RemoveRows) {
        rows.reserve(command.rows.size());
        for (const auto &rowRef : command.rows) {
            const int resolved = publisher.resolveOccurrenceRow(rowRef);
            if (resolved < 0) {
                result.status = Async::Status::Failed;
                result.error = {"not-found",
                                "One or more target queue occurrences were not found"};
                recordDedup(execOutcome);
                return execOutcome;
            }
            rows.append(resolved);
        }
        if (command.kind == Kind::MoveRows) {
            if (command.moveTargetKind == CoreCommand::MoveTargetKind::BeforeStart) {
                resolvedMoveDestination = 0;
            } else if (command.moveTargetKind == CoreCommand::MoveTargetKind::AfterOccurrence) {
                const int anchorIdx = player->indexOfOccurrence(command.afterOccurrenceId.toStdString());
                if (anchorIdx < 0) {
                    result.status = Async::Status::Failed;
                    result.error = {"anchor-missing",
                                    "Move anchor occurrence was not found in the queue"};
                    recordDedup(execOutcome);
                    return execOutcome;
                }
                if (rows.contains(anchorIdx)) {
                    result.status = Async::Status::Failed;
                    result.error = {"anchor-in-moved-set",
                                    "Move anchor occurrence cannot be part of the moved set"};
                    recordDedup(execOutcome);
                    return execOutcome;
                }
                resolvedMoveDestination = anchorIdx + 1;
            } else if (resolvedMoveDestination < 0 || resolvedMoveDestination > static_cast<int>(player->queue().size())) {
                result.status = Async::Status::Failed;
                result.error = {"invalid_destination",
                                "Queue destination is outside the queue"};
                recordDedup(execOutcome);
                return execOutcome;
            }
        }
    }

    // I9: Class C multi-domain read-set precondition checks for derived queue/playlist writes.
    const bool derivedReset = command.kind == Kind::ReplaceQueueDerived
        || (command.kind == Kind::ResetQueue
            && (command.resetIntent == PlayerCore::QueueResetIntent::DerivedEdit
                || command.expectedQueueRevision.has_value()
                || command.expectedPlaylistRevision.has_value()));
    if (derivedReset) {
        if (command.kind == Kind::ReplaceQueueDerived && !command.expectedQueueRevision.has_value()) {
            result.status = Async::Status::Failed;
            result.error = {"missing-precondition",
                            "Derived queue replacement requires a queue revision precondition"};
            recordDedup(execOutcome);
            return execOutcome;
        }
        if (command.expectedQueueRevision.has_value()
            && *command.expectedQueueRevision != player->queueRevision()) {
            result.status = Async::Status::Failed;
            result.error = {"stale-precondition",
                            "The queue changed before the derived replacement was applied"};
            recordDedup(execOutcome);
            return execOutcome;
        }
        if (command.expectedPlaylistRevision.has_value()
            && *command.expectedPlaylistRevision != core.queueSession()->playlistRevision()) {
            result.status = Async::Status::Failed;
            result.error = {"stale-precondition",
                            "The backing playlist changed before the derived replacement was applied"};
            recordDedup(execOutcome);
            return execOutcome;
        }
    }

    // Track causal milestones minted/triggered synchronously during dispatch (I10).
    hostState.inExecuteCommand = true;
    hostState.activeRequest = request;
    hostState.activeCommandId = effectiveCommandId;
    hostState.activeActorId = effectiveActor;
    hostState.activeMintedPlayInstanceId.clear();
    hostState.deferredMilestones.clear();
    const auto finishExecuteScope = muzaiten::native::makeScopeGuard([&hostState] {
        hostState.inExecuteCommand = false;
        hostState.activeRequest = 0;
        hostState.activeCommandId = 0;
        hostState.activeActorId.clear();
    });

    // A queued output resume must never override a later explicit transport
    // edit. Queue-only and derived edits that keep the active occurrence leave
    // transport resume intact.
    switch (command.kind) {
    case Kind::Stop:
    case Kind::Next: case Kind::Previous: case Kind::Seek: case Kind::SeekRelative:
    case Kind::PlayAt: case Kind::AppendAndPlay: case Kind::ClearAll:
    case Kind::ReplaceAndPlay: case Kind::ReplaceQueueAbsolute:
        output->invalidatePendingTransport();
        core.playbackStateKeeper()->invalidateResume();
        break;
    case Kind::ResetQueue:
        if (!derivedReset) {
            output->invalidatePendingTransport();
            core.playbackStateKeeper()->invalidateResume();
        }
        break;
    default: break;
    }
    const std::string effectiveActorStd = effectiveActor.toStdString();
    switch (command.kind) {
    case Kind::Play: player->play(); break;
    case Kind::Pause: player->pause(); break;
    case Kind::TogglePlayPause: player->togglePlayPause(); break;
    case Kind::Stop: player->stop(); break;
    case Kind::Next: player->next(); break;
    case Kind::Previous: player->previous(); break;
    case Kind::Seek: player->seekTo(command.number); break;
    case Kind::SeekRelative: player->seekRelative(command.number); break;
    case Kind::SetVolume: player->setVolume(command.real); break;
    case Kind::SetRepeatMode: player->setRepeatMode(static_cast<RepeatMode>(command.number)); break;
    case Kind::SetShuffleMode: player->setShuffleMode(static_cast<ShuffleMode>(command.number)); break;
    case Kind::SetLibraryShufflePercent: player->setLibraryShufflePercent(static_cast<int>(command.number)); break;
    case Kind::SetRadioShufflePercent: player->setRadioShufflePercent(static_cast<int>(command.number)); break;
    case Kind::SetRadioActive: player->setRadioActive(command.flag); break;
    case Kind::PlayAt:
        player->playAt(resolvedPlayAtRow, command.notifyScrobbler, command.startPaused,
                       command.explicitJump, command.userInitiated); break;
    case Kind::AppendAndPlay:
        if (!command.tracks.isEmpty()) {
            auto tracks = command.tracks;
            core.hydrateExtensionTracks(tracks);
            player->appendAndPlay(tracks.first(), effectiveActorStd);
            core.scheduleExtensionQueueBackfill();
        }
        break;
    case Kind::PlayTracksNext:
    case Kind::AppendTracks: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        std::vector<Track> trackVec(tracks.begin(), tracks.end());
        if (command.kind == Kind::PlayTracksNext) player->playTracksNext(trackVec, effectiveActorStd);
        else player->appendTracks(trackVec, effectiveActorStd);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::InjectTracks: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->injectTracks(std::vector<Track>(tracks.begin(), tracks.end()));
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::InsertTracksAt: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->insertTracksAt(command.destination, std::vector<Track>(tracks.begin(), tracks.end()), effectiveActorStd);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::MoveRows: player->moveRows(std::vector<int>(rows.begin(), rows.end()), resolvedMoveDestination, effectiveActorStd); break;
    case Kind::RemoveRows: core.recordUserQueueRemovals(rows); player->removeRows(std::vector<int>(rows.begin(), rows.end()), effectiveActorStd); break;
    case Kind::DeduplicateQueue: {
        const int removed = player->deduplicateQueue(effectiveActorStd);
        core.notice(removed > 0
            ? (removed == 1 ? QStringLiteral("Removed 1 duplicate track from queue")
                            : QStringLiteral("Removed %1 duplicate tracks from queue").arg(removed))
            : QStringLiteral("No duplicate tracks in queue"), 3000);
        break;
    }
    case Kind::UndoQueueEdit:
    case Kind::RedoQueueEdit: {
        const auto outcome = command.kind == Kind::UndoQueueEdit
            ? player->undoQueueEditForActor(effectiveActorStd, command.undoPolicy)
            : player->redoQueueEditForActor(effectiveActorStd, command.undoPolicy);
        if (outcome.status == PlayerCore::UndoStatus::Applied) {
            core.notice(command.kind == Kind::UndoQueueEdit
                ? QStringLiteral("Undid queue edit")
                : QStringLiteral("Redid queue edit"), 2500);
        } else if (outcome.status == PlayerCore::UndoStatus::Conflict) {
            result.status = Async::Status::Failed;
            result.error = {outcome.errorCode, outcome.errorMessage};
        }
        break;
    }
    case Kind::ClearKeepingCurrent: player->clearKeepingCurrent(effectiveActorStd); break;
    case Kind::ClearAll: player->clearAll(effectiveActorStd); break;
    case Kind::CollapsePlayNext: player->collapsePlayNext(); break;
    case Kind::ResetQueue:
    case Kind::ReplaceQueueAbsolute:
    case Kind::ReplaceQueueDerived: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        const auto intent = (command.kind == Kind::ReplaceQueueDerived || derivedReset)
            ? PlayerCore::QueueResetIntent::DerivedEdit
            : (command.kind == Kind::ReplaceQueueAbsolute
                ? PlayerCore::QueueResetIntent::IntentionalReplace
                : command.resetIntent);
        player->resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), command.index, command.boundary, intent, effectiveActorStd, command.recordUndo);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::ReplaceAndPlay: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->resetQueue(std::vector<Track>(tracks.begin(), tracks.end()), command.index, command.boundary,
                           PlayerCore::QueueResetIntent::IntentionalReplace,
                           effectiveActorStd, command.recordUndo);
        if (command.index >= 0 && command.index < static_cast<int>(player->queue().size()))
            player->playAt(command.index, command.notifyScrobbler, command.startPaused,
                           command.explicitJump, command.userInitiated);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::ApplyPlaylistDiff:
    case Kind::RestorePlaylistRevision: {
        const QueueSession::PlaylistDiffPrecondition pre{
            command.expectedQueueRevision,
            command.expectedPlaylistRevision,
        };
        if (!pre.expectedPlaylistRevision.has_value()) {
            result.status = Async::Status::Failed;
            result.error = {"missing-precondition",
                            "Playlist diff write requires a playlist revision precondition"};
            break;
        }
        const auto status = core.queueSession()->applyTracksToBackingPlaylistFenced(
            command.tracks, pre, command.text);
        if (status == QueueSession::PreconditionStatus::StaleQueue
            || status == QueueSession::PreconditionStatus::StalePlaylist) {
            result.status = Async::Status::Failed;
            result.error = {"stale-precondition",
                            "Playlist or queue changed before the diff action was applied"};
        } else if (status != QueueSession::PreconditionStatus::Ok) {
            result.status = Async::Status::Failed;
            result.error = {"playlist_write_failed",
                            "Unable to update the backing playlist"};
        }
        break;
    }
    case Kind::PresentTrack: if (!command.tracks.isEmpty()) player->presentTrack(command.tracks.first()); break;
    case Kind::PatchTracks: player->patchTracksFromMetadata(std::vector<Track>(command.tracks.begin(), command.tracks.end())); break;
    case Kind::MarkMissing: {
        std::vector<std::string> pathVec;
        pathVec.reserve(static_cast<std::size_t>(command.paths.size()));
        for (const auto &p : command.paths) pathVec.push_back(p.toStdString());
        player->markTracksMissing(pathVec);
        break;
    }
    case Kind::UpdateRating: player->updateTrackRating(command.text.toStdString(), static_cast<int>(command.number), command.flag, true, command.subject.toStdString(), command.ownerKey); break;
    case Kind::ApplyRatingSync: player->applyRatingSync(command.text.toStdString(), static_cast<int>(command.number)); break;
    case Kind::PrepareNext: player->prepareNext(); break;
    case Kind::ArmStopAfterMinutes: player->armStopAfterMinutes(static_cast<int>(command.number)); break;
    case Kind::ArmStopAfterDuration: player->armStopAfterDuration(std::chrono::milliseconds(command.number)); break;
    case Kind::ArmStopAfterCompletions: player->armStopAfterCompletions(static_cast<int>(command.number)); break;
    case Kind::CancelStopAfter: player->cancelStopAfter(); break;
    case Kind::ResolveDsdTakeover: {
        const auto tier = command.envelope.accessTier.value_or(muzaiten::ClientAccessTier::Interactive);
        const auto promptReply = output->resolveDsdTakeover(static_cast<quint64>(command.number), command.flag, tier);
        if (promptReply.status != muzaiten::PromptReplyStatus::Accepted) {
            result.status = Async::Status::Failed;
            result.error = {promptReply.errorCode, promptReply.errorMessage};
        }
        break;
    }
    case Kind::SetPendingDsdResumePosition: player->setPendingDsdResumePosition(command.number); break;
    case Kind::ApplyPlaybackProfile: core.playbackStateKeeper()->invalidateResume(); output->applyProfile(command.profile); break;
    case Kind::ReleaseOutputDevice: output->releaseHeldOutputDevice(); break;
    case Kind::StartRadio:
        if (!core.startRadio(command.paths)) {
            result.status = Async::Status::Failed;
            result.error = {"radio_unavailable", "Start Radio: these tracks are unavailable in the library"};
        }
        break;
    case Kind::StartArtistRadio:
        if (!core.startArtistRadio(command.text, {.beforeQueueReplaced = {}, .finished = [&core, coreAlive = core.aliveToken()](AppCore::RadioStartOutcome outcome) {
                if (coreAlive.alive() && outcome == AppCore::RadioStartOutcome::Unavailable)
                    core.notice(QStringLiteral("Start Artist Radio: artist or candidate pool is unavailable"), 5000);
            }, .stillAccepted = {}, .commitAcceptance = {}})) result.status = Async::Status::Failed;
        break;
    case Kind::StartTasteRadio: {
        const auto started = core.startTasteRadio(command.text, {.beforeQueueReplaced = {}, .finished = [&core, coreAlive = core.aliveToken()](AppCore::RadioStartOutcome outcome) {
            if (coreAlive.alive() && outcome == AppCore::RadioStartOutcome::Unavailable)
                core.notice(QStringLiteral("Taste radio: seed or candidate pool is unavailable"), 5000);
        }, .stillAccepted = {}, .commitAcceptance = {}});
        if (started != AppCore::TasteRadioStart::Started) {
            result.status = Async::Status::Failed;
            result.error = {"taste_radio_unavailable", started == AppCore::TasteRadioStart::TooLarge
                ? "Taste radio: this seed exceeds 64 KiB once your genre aliases are applied"
                : "Taste radio: seed or candidate pool is unavailable"};
        }
        break;
    }
    case Kind::StartMix:
        if (!core.startMix(command.text, {.beforeQueueReplaced = {}, .finished = [&core, coreAlive = core.aliveToken()](AppCore::RadioStartOutcome outcome) {
                if (coreAlive.alive() && outcome == AppCore::RadioStartOutcome::Unavailable)
                    core.notice(QStringLiteral("Not enough listening data for this mix yet"), 5000);
            }, .stillAccepted = {}, .commitAcceptance = {}})) result.status = Async::Status::Failed;
        break;
    case Kind::StopRadio: core.stopRadio(); break;
    case Kind::RefreshRadioPicks:
        if (!core.refreshRadioPicksBelow(resolvedRefreshRow)) result.status = Async::Status::Failed;
        break;
    case Kind::SetRadioExploration: core.setRadioExploration(static_cast<int>(command.number), command.flag); break;
    case Kind::SetRadioBatchSize: core.setRadioBatchSize(static_cast<int>(command.number)); break;
    case Kind::SetRadioRefillThreshold: core.setRadioRefillThreshold(static_cast<int>(command.number)); break;
    case Kind::SetRadioAnchorMode: core.setRadioAnchorMode(command.text); break;
    case Kind::SetRadioAdventurous: core.setRadioAdventurous(command.flag); break;
    case Kind::ShowWindow: core.showWindow(); break;
    case Kind::ReleaseWindow: core.releaseWindow(); break;
    case Kind::Quit: core.quit(); break;
    }
    if (result.status == Async::Status::Failed) {
        if (result.error.code.empty())
            result.error = {"command_refused", "The requested action is unavailable"};
        core.notice(QString::fromStdString(result.error.message), 5000);
    }
    publisher.publish();
    const Async::Revision watermark = publisher.revision();
    hostState.latestSnapshotRevision.store(watermark, std::memory_order_release);
    result.revision = publisher.queueRevision();
    execOutcome.mintedPlayInstanceId = std::exchange(hostState.activeMintedPlayInstanceId, {});
    execOutcome.effectWatermark = watermark;
    execOutcome.deferredMilestones = std::exchange(hostState.deferredMilestones, {});
    for (auto &milestone : execOutcome.deferredMilestones) {
        milestone.effectWatermark = watermark;
        milestone.queueRevision = result.revision;
    }
    recordDedup(execOutcome);
    return execOutcome;
}

RuntimeHost::RuntimeHost() : RuntimeHost(Mode::Threaded, {}) {}
RuntimeHost::RuntimeHost(Mode mode, BackendFactory factory)
    : m_hostLoop(&muzaiten::native::EventLoop::requireCurrent())
    , m_state(std::make_shared<State>())
    , m_mode(mode)
    , m_backendFactory(std::move(factory))
{
}

RuntimeHost::~RuntimeHost()
{
    m_alive.invalidate();
    if (!m_stopping) shutdown();
    // A stalled backend owns its thread until process exit. Destruction of the
    // frontend must neither join a stalled thread nor terminate it abruptly.
    if (m_runner && m_runner->thread.joinable()) {
        if (m_drained && m_runner->thread.get_id() != std::this_thread::get_id()) {
            m_runner->thread.join();
        } else {
            m_runner->thread.detach();
        }
    }
}

AppCore *RuntimeHost::inlineRuntime() const
{
    if (m_mode != Mode::Inline || m_runtimeLoop == nullptr || m_runtimeTid != std::this_thread::get_id()) return nullptr;
    return m_state->core.get();
}

SnapshotPublisher *RuntimeHost::inlinePublisher() const
{
    if (m_mode != Mode::Inline || m_runtimeLoop == nullptr || m_runtimeTid != std::this_thread::get_id()) return nullptr;
    return m_state->publisher.get();
}

QString RuntimeHost::storeGeneration() const
{
    std::scoped_lock lock(m_state->policyMutex);
    return m_state->storeGeneration;
}

void RuntimeHost::setStoreGeneration(QString generation)
{
    {
        std::scoped_lock lock(m_state->policyMutex);
        m_state->storeGeneration = generation;
    }
    if (m_mode == Mode::Inline && m_state->core) {
        m_state->core->setIpcStoreGeneration(generation);
    } else if (m_runtimeLoop != nullptr) {
        const auto state = m_state;
        muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(), [state, generation = std::move(generation)]() mutable {
            if (state->core) state->core->setIpcStoreGeneration(std::move(generation));
        });
    }
}

quint64 RuntimeHost::incarnation() const
{
    std::scoped_lock lock(m_state->policyMutex);
    return m_state->incarnation;
}

void RuntimeHost::bumpIncarnation()
{
    {
        std::scoped_lock lock(m_state->policyMutex);
        ++m_state->incarnation;
        m_state->dedupWindows.clear();
    }
    if (m_mode == Mode::Inline && m_state->core) {
        m_state->core->bumpIpcIncarnation();
    } else if (m_runtimeLoop != nullptr) {
        const auto state = m_state;
        muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(), [state] {
            if (state->core) state->core->bumpIpcIncarnation();
        });
    }
}

void RuntimeHost::setClock(std::function<qint64()> clock)
{
    {
        std::scoped_lock lock(m_state->policyMutex);
        m_state->clock = clock;
    }
    if (m_mode == Mode::Inline && m_state->core) {
        m_state->core->setIpcClock(clock);
    } else if (m_runtimeLoop != nullptr) {
        const auto state = m_state;
        muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(), [state, clock = std::move(clock)]() mutable {
            if (state->core) state->core->setIpcClock(std::move(clock));
        });
    }
}

void RuntimeHost::setDedupPolicy(qint64 windowMs, int maxEntriesPerActor)
{
    const int capped = std::max(1, maxEntriesPerActor);
    {
        std::scoped_lock lock(m_state->policyMutex);
        m_state->dedupWindowMs = windowMs;
        m_state->dedupMaxEntriesPerActor = capped;
    }
    if (m_mode == Mode::Inline && m_state->core) {
        m_state->core->setIpcDedupPolicy(windowMs, capped);
    } else if (m_runtimeLoop != nullptr) {
        const auto state = m_state;
        muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(), [state, windowMs, capped] {
            if (state->core) state->core->setIpcDedupPolicy(windowMs, capped);
        });
    }
}

bool RuntimeHost::pollPromptDeadlines()
{
    if (m_mode != Mode::Inline || !m_state->core || !m_state->core->outputController()) {
        return false;
    }
    return m_state->core->outputController()->pollPromptDeadline();
}

CommandAdmission RuntimeHost::admitCommand(Async::RequestId request, CoreCommand command)
{
    const quint64 effectiveCommandId = command.envelope.commandId != 0
        ? command.envelope.commandId
        : request;
    const QString effectiveActor = command.envelope.actorId.isEmpty()
        ? QString::fromStdString(PlayerCore::defaultActorId())
        : command.envelope.actorId;
    quint64 hostIncarnation = 1;
    {
        std::scoped_lock lock(m_state->policyMutex);
        hostIncarnation = m_state->incarnation;
    }

    if (m_stopping || m_runtimeLoop == nullptr) {
        return {CommandAdmission::Status::Refused, request, effectiveCommandId, 0, hostIncarnation,
                effectiveActor, {}, {"runtime_unavailable", "Runtime is unavailable"}, false};
    }

    const auto hostAlive = m_alive.token();
    if (m_mode == Mode::Inline && m_runtimeTid == std::this_thread::get_id()) {
        if (m_state->stopping || m_state->waitingForCatalogue || !m_state->core || !m_state->publisher) {
            return {CommandAdmission::Status::Refused, request, effectiveCommandId, 0, hostIncarnation,
                    effectiveActor, {}, {"runtime_unavailable", "Runtime is unavailable"}, false};
        }
        const Async::Revision atEpoch = m_state->publisher->revision();
        ExecutionOutcome outcome;
        try {
            outcome = executeCommandWithMilestones(*m_state->core, *m_state->publisher, *m_state, request, command);
        } catch (...) {
            CommandReply failed{request, m_state->publisher->queueRevision(), Async::Status::Failed,
                                {"command_failed", "The runtime command failed"},
                                false, hostIncarnation, effectiveActor};
            deliverCommand(m_hostLoop, this, hostAlive, failed);
            return {CommandAdmission::Status::Refused, request, effectiveCommandId, atEpoch, hostIncarnation,
                    effectiveActor, {}, failed.error, false};
        }

        deliverCommand(m_hostLoop, this, hostAlive, outcome.reply);
        if (outcome.reply.status == Async::Status::Failed) {
            return {CommandAdmission::Status::Refused, request, effectiveCommandId, atEpoch,
                    outcome.reply.incarnation, outcome.reply.actorId, {}, outcome.reply.error,
                    outcome.reply.deduplicated};
        }

        if (!outcome.reply.deduplicated) {
            // Covering snapshot at outcome.effectWatermark has already been queued
            // onto `this` via SnapshotPublisher::publish(), so FIFO delivery
            // guarantees subscribed channels observe state >= effectWatermark first.
            deliverMilestone(m_hostLoop, this, hostAlive, CommandMilestone{
                request,
                effectiveCommandId,
                outcome.reply.actorId,
                CommandMilestone::Stage::Executed,
                outcome.effectWatermark,
                outcome.reply.revision,
                outcome.mintedPlayInstanceId,
                {},
                0,
                {},
                {},
            });
            for (const auto &milestone : outcome.deferredMilestones) {
                deliverMilestone(m_hostLoop, this, hostAlive, milestone);
            }
        }
        return {CommandAdmission::Status::Admitted, request, effectiveCommandId, atEpoch,
                outcome.reply.incarnation, outcome.reply.actorId, outcome.mintedPlayInstanceId,
                {}, outcome.reply.deduplicated};
    }

    // Threaded mode: perform synchronous tier / generation / incarnation / freshness
    // admission on the caller thread, then queue execution onto the runtime thread.
    if (command.envelope.accessTier.has_value()) {
        const auto tier = *command.envelope.accessTier;
        const bool tierDenied = tier == muzaiten::ClientAccessTier::Diagnostic
            || (tier == muzaiten::ClientAccessTier::Semantic
                && (command.kind == CoreCommand::Kind::ApplyPlaybackProfile
                    || command.kind == CoreCommand::Kind::ReleaseOutputDevice
                    || command.kind == CoreCommand::Kind::ShowWindow
                    || command.kind == CoreCommand::Kind::ReleaseWindow
                    || command.kind == CoreCommand::Kind::Quit));
        if (tierDenied) {
            return {CommandAdmission::Status::Refused, request, effectiveCommandId,
                    m_state->latestSnapshotRevision.load(std::memory_order_acquire), hostIncarnation,
                    effectiveActor, {},
                    {"unauthorized-tier",
                     "Client access tier is not authorized for this command"},
                    false};
        }
    }
    QString hostGeneration;
    {
        std::scoped_lock lock(m_state->policyMutex);
        hostGeneration = m_state->storeGeneration;
    }
    const QString cmdGeneration = !command.envelope.storeGeneration.isEmpty()
        ? command.envelope.storeGeneration
        : command.storeGeneration;
    const bool genMismatch = hostGeneration.isEmpty() ? !cmdGeneration.isEmpty() : (cmdGeneration != hostGeneration);
    if (genMismatch) {
        return {CommandAdmission::Status::Refused, request, effectiveCommandId,
                m_state->latestSnapshotRevision.load(std::memory_order_acquire), hostIncarnation,
                effectiveActor, {},
                {"wrong-generation",
                 "Command store generation does not match the running instance"},
                false};
    }
    if (command.envelope.incarnation != 0 && command.envelope.incarnation != hostIncarnation) {
        return {CommandAdmission::Status::Refused, request, effectiveCommandId,
                m_state->latestSnapshotRevision.load(std::memory_order_acquire), hostIncarnation,
                effectiveActor, {},
                {"resync-required",
                 "Runtime incarnation changed; client must resync"},
                false};
    }
    if (command.envelope.notAfterMs.has_value() && m_state->nowMs() > *command.envelope.notAfterMs) {
        return {CommandAdmission::Status::Refused, request, effectiveCommandId,
                m_state->latestSnapshotRevision.load(std::memory_order_acquire), hostIncarnation,
                effectiveActor, {},
                {"command-expired",
                 "Command arrived after its freshness deadline"},
                false};
    }
    const Async::Revision atEpoch = m_state->latestSnapshotRevision.load(std::memory_order_acquire);
    enqueue(request, std::move(command));
    return {CommandAdmission::Status::Admitted, request, effectiveCommandId, atEpoch,
            hostIncarnation, effectiveActor, {}, {}, false};
}

void RuntimeHost::start(const StoreGeneration &generation)
{
    startWithCatalogue(generation, nullptr);
}

void RuntimeHost::start(const StoreGeneration &generation, const muzaiten::domain::GenerationId &catalogue)
{
    startWithCatalogue(generation, &catalogue);
}

void RuntimeHost::startWithCatalogue(const StoreGeneration &generation, const muzaiten::domain::GenerationId *catalogue)
{
    using namespace muzaiten::domain;
    if (m_started || m_stopping) return;
    m_started = true;
    auto *hostLoop = m_hostLoop;
    const auto hostAlive = m_alive.token();
    auto pair = generation.selectedHistory();
    if (catalogue) {
        try {
            generation.checkIsolatedProfile();
        } catch (const StoreGeneration::Refusal &failure) {
            const StartupStorage::Report report{{{QStringLiteral("catalogue"), QString::fromStdString(failure.path),
                QString::fromUtf8(failure.what()), true}}, QStringLiteral("initialize")};
            muzaiten::native::postGuarded(*hostLoop, hostAlive, [this, report] { startupFailed(report); });
            return;
        }
        auto path = HistoryPath::checked(generation.profile(), *catalogue);
        if (!path) {
            const StartupStorage::Report report{{{QStringLiteral("catalogue"), {},
                QString::fromStdString(path.error().detail), true}}, QStringLiteral("initialize")};
            muzaiten::native::postGuarded(*hostLoop, hostAlive, [this, report] { startupFailed(report); });
            return;
        }
        pair = std::make_shared<const HistoryPath>(std::move(*path));
    }
    if (pair) {
        std::scoped_lock lock(m_state->policyMutex);
        if (m_state->storeGeneration.isEmpty()) {
            m_state->storeGeneration = QString::fromStdString(pair->corePath().generationId().text());
        }
    }
    if (m_mode == Mode::Threaded) {
        m_runner = std::make_shared<ThreadRunner>();
        m_runtimeLoop = &m_runner->loop;
    } else {
        m_runtimeLoop = m_hostLoop;
        m_runtimeTid = std::this_thread::get_id();
    }
    auto *runtimeLoop = m_runtimeLoop;
    const auto state = m_state;
    const auto runtimeAlive = state->runtimeAlive.token();
    const auto factory = m_backendFactory;
    auto *receiver = this;
    const auto postHost = [hostLoop, hostAlive](muzaiten::native::EventLoop::Task fn) {
        muzaiten::native::postGuarded(*hostLoop, hostAlive, std::move(fn));
    };
    const auto construct = [receiver, hostLoop, hostAlive, runtimeLoop, runtimeAlive, state, factory, generation, pair = std::move(pair), postHost] {
        if (state->stopping || !runtimeAlive.alive()) return;
        try {
            state->waitingForCatalogue = bool(pair);
            state->core = std::make_unique<AppCore>(generation, factory ? factory() : nullptr,
                pair ? &*pair : nullptr, false);
            auto &core = *state->core;
            {
                QString initialGen;
                quint64 initialInc = 1;
                std::function<qint64()> initialClock;
                qint64 initialWindowMs = 60000;
                int initialMaxEntries = 256;
                {
                    std::scoped_lock lock(state->policyMutex);
                    initialGen = state->storeGeneration;
                    initialInc = state->incarnation;
                    initialClock = state->clock;
                    initialWindowMs = state->dedupWindowMs;
                    initialMaxEntries = state->dedupMaxEntriesPerActor;
                }
                if (!initialGen.isEmpty()) core.setIpcStoreGeneration(initialGen);
                while (core.ipcIncarnation() < initialInc) core.bumpIpcIncarnation();
                if (initialClock) core.setIpcClock(std::move(initialClock));
                core.setIpcDedupPolicy(initialWindowMs, initialMaxEntries);
            }
            StartupTiming::mark("runtime_services_constructed");
            state->publisher = std::make_unique<SnapshotPublisher>(core);
            auto *publisher = state->publisher.get();
            if (!hostAlive.alive()) return;
            state->nativeConns.push_back(publisher->snapshotChanged.connectScoped(
                runtimeAlive, [receiver, state, postHost](PlayerSnapshot snapshot) {
                    state->latestSnapshotRevision.store(snapshot.revision, std::memory_order_release);
                    postHost([receiver, snapshot = std::move(snapshot)]() mutable {
                        receiver->snapshotChanged(std::move(snapshot));
                    });
                }));
            state->nativeConns.push_back(core.player()->playInstanceChanged.connectScoped(
                runtimeAlive,
                [runtimeLoop, runtimeAlive, state](const muzaiten::PlayInstanceId &playInstanceId, muzaiten::PlayInstanceState piState, const std::string &) {
                    if (playInstanceId.empty()) return;
                    const QString qId = QString::fromStdString(playInstanceId);
                    if (piState == muzaiten::PlayInstanceState::None) {
                        state->trackedPlayInstances.remove(qId);
                        return;
                    }
                    if (piState == muzaiten::PlayInstanceState::Ended
                        || piState == muzaiten::PlayInstanceState::Refused) {
                        // playInstanceFailed / playInstanceSuperseded fire synchronously right
                        // after playInstanceChanged and erase the entry themselves. Defer
                        // fallback cleanup so terminal transitions that do not emit a milestone
                        // (such as Paused -> Ended) cannot leak tracked entries.
                        muzaiten::native::postGuarded(*runtimeLoop, runtimeAlive, [state, qId] {
                            state->trackedPlayInstances.remove(qId);
                        });
                        return;
                    }
                    if (!state->inExecuteCommand) return;
                    if ((piState == muzaiten::PlayInstanceState::Pending
                         || piState == muzaiten::PlayInstanceState::Audible)
                        && state->activeMintedPlayInstanceId.empty()) {
                        state->activeMintedPlayInstanceId = playInstanceId;
                        state->trackedPlayInstances.insert(qId, RuntimeHost::State::TrackedPlayInstance{
                            state->activeRequest,
                            state->activeCommandId,
                            state->activeActorId,
                            playInstanceId,
                            false,
                            false,
                        });
                    }
                }));
            state->nativeConns.push_back(core.player()->playInstanceDurable.connectScoped(
                runtimeAlive,
                [hostLoop, receiver, hostAlive, state](const muzaiten::PlayInstanceId &playInstanceId, const std::string &sessionId) {
                    auto it = state->trackedPlayInstances.find(QString::fromStdString(playInstanceId));
                    if (it == state->trackedPlayInstances.end() || it->terminalEmitted || it->durableEmitted) return;
                    it->durableEmitted = true;
                    CommandMilestone milestone{
                        it->request,
                        it->commandId,
                        it->actorId,
                        CommandMilestone::Stage::Durable,
                        0,
                        0,
                        playInstanceId,
                        {},
                        0,
                        QString::fromStdString(sessionId),
                        {},
                    };
                    if (state->inExecuteCommand) {
                        state->deferredMilestones.push_back(std::move(milestone));
                        return;
                    }
                    if (!state->publisher) return;
                    state->publisher->publish();
                    milestone.effectWatermark = state->publisher->revision();
                    milestone.queueRevision = state->publisher->queueRevision();
                    state->latestSnapshotRevision.store(milestone.effectWatermark, std::memory_order_release);
                    deliverMilestone(hostLoop, receiver, hostAlive, std::move(milestone));
                }));
            state->nativeConns.push_back(core.player()->playInstanceFirstAudible.connectScoped(
                runtimeAlive,
                [hostLoop, receiver, hostAlive, state](const muzaiten::PlayInstanceId &playInstanceId) {
                    auto it = state->trackedPlayInstances.find(QString::fromStdString(playInstanceId));
                    if (it == state->trackedPlayInstances.end() || it->terminalEmitted) return;
                    it->terminalEmitted = true;
                    CommandMilestone milestone{
                        it->request,
                        it->commandId,
                        it->actorId,
                        CommandMilestone::Stage::FirstAudible,
                        0,
                        0,
                        playInstanceId,
                        {},
                        0,
                        {},
                        {},
                    };
                    state->trackedPlayInstances.erase(it);
                    if (state->inExecuteCommand) {
                        state->deferredMilestones.push_back(std::move(milestone));
                        return;
                    }
                    if (!state->publisher) return;
                    state->publisher->publish();
                    milestone.effectWatermark = state->publisher->revision();
                    milestone.queueRevision = state->publisher->queueRevision();
                    state->latestSnapshotRevision.store(milestone.effectWatermark, std::memory_order_release);
                    deliverMilestone(hostLoop, receiver, hostAlive, std::move(milestone));
                }));
            state->nativeConns.push_back(core.player()->playInstanceSuperseded.connectScoped(
                runtimeAlive,
                [hostLoop, receiver, hostAlive, state](const muzaiten::PlayInstanceId &playInstanceId,
                                                       const muzaiten::PlayInstanceId &supersededByPlayInstanceId) {
                    auto it = state->trackedPlayInstances.find(QString::fromStdString(playInstanceId));
                    if (it == state->trackedPlayInstances.end() || it->terminalEmitted) return;
                    it->terminalEmitted = true;
                    CommandMilestone milestone{
                        it->request,
                        it->commandId,
                        it->actorId,
                        CommandMilestone::Stage::Superseded,
                        0,
                        0,
                        playInstanceId,
                        supersededByPlayInstanceId,
                        state->inExecuteCommand ? state->activeCommandId : 0,
                        {},
                        {},
                    };
                    state->trackedPlayInstances.erase(it);
                    if (state->inExecuteCommand) {
                        state->deferredMilestones.push_back(std::move(milestone));
                        return;
                    }
                    if (!state->publisher) return;
                    state->publisher->publish();
                    milestone.effectWatermark = state->publisher->revision();
                    milestone.queueRevision = state->publisher->queueRevision();
                    state->latestSnapshotRevision.store(milestone.effectWatermark, std::memory_order_release);
                    deliverMilestone(hostLoop, receiver, hostAlive, std::move(milestone));
                }));
            state->nativeConns.push_back(core.player()->playInstanceFailed.connectScoped(
                runtimeAlive,
                [hostLoop, receiver, hostAlive, state](const muzaiten::PlayInstanceId &playInstanceId,
                                                       const std::string &errorCode, const std::string &errorMessage) {
                    auto it = state->trackedPlayInstances.find(QString::fromStdString(playInstanceId));
                    if (it == state->trackedPlayInstances.end() || it->terminalEmitted) return;
                    it->terminalEmitted = true;
                    CommandMilestone milestone{
                        it->request,
                        it->commandId,
                        it->actorId,
                        CommandMilestone::Stage::Failed,
                        0,
                        0,
                        playInstanceId,
                        {},
                        0,
                        {},
                        {errorCode, errorMessage},
                    };
                    state->trackedPlayInstances.erase(it);
                    if (state->inExecuteCommand) {
                        state->deferredMilestones.push_back(std::move(milestone));
                        return;
                    }
                    if (!state->publisher) return;
                    state->publisher->publish();
                    milestone.effectWatermark = state->publisher->revision();
                    milestone.queueRevision = state->publisher->queueRevision();
                    state->latestSnapshotRevision.store(milestone.effectWatermark, std::memory_order_release);
                    deliverMilestone(hostLoop, receiver, hostAlive, std::move(milestone));
                }));

            const auto forward = [&](auto &srcSignal, auto RuntimeHost::*dstMember) {
                state->nativeConns.push_back(srcSignal.connectScoped(
                    runtimeAlive,
                    [receiver, postHost, dstMember](auto... args) {
                        postHost([receiver, dstMember, ...args = std::move(args)]() mutable {
                            (receiver->*dstMember)(std::move(args)...);
                        });
                    }));
            };

            forward(core.notice, &RuntimeHost::notice);
            forward(core.showWindowRequested, &RuntimeHost::showWindowRequested);
            forward(core.releaseWindowRequested, &RuntimeHost::releaseWindowRequested);
            forward(core.quitRequested, &RuntimeHost::quitRequested);
            forward(core.backfillStatusChanged, &RuntimeHost::backfillStatusChanged);
            forward(core.scrobbleDestinationDisabled, &RuntimeHost::scrobbleDestinationDisabled);
            forward(core.featureIndexMaintenanceFinished, &RuntimeHost::featureIndexMaintenanceFinished);
            forward(core.lastFmAuthenticationUrlReady, &RuntimeHost::lastFmAuthenticationUrlReady);
            forward(core.lastFmAuthenticationSucceeded, &RuntimeHost::lastFmAuthenticationSucceeded);
            forward(core.lastFmAuthenticationFailed, &RuntimeHost::lastFmAuthenticationFailed);
            forward(core.scrobbleCredentialsChanged, &RuntimeHost::scrobbleCredentialsChanged);
            forward(core.scrobbleRemovalChanged, &RuntimeHost::scrobbleRemovalChanged);
            state->nativeConns.push_back(core.listenBrainzHub()->tokenValidated.connectScoped(
                runtimeAlive, [receiver, postHost](const std::string &dest, std::uint64_t id, ScrobbleTestResult res) {
                    postHost([receiver, dest = QString::fromStdString(dest), id, res = std::move(res)]() mutable {
                        receiver->scrobbleTokenValidated(dest, id, std::move(res));
                    });
                }));
            state->nativeConns.push_back(core.listenBrainzHub()->backlogProcessed.connectScoped(
                runtimeAlive, [receiver, postHost](const std::string &dest, int sent, int skipped, int remaining) {
                    postHost([receiver, dest = QString::fromStdString(dest), sent, skipped, remaining] {
                        receiver->scrobbleBacklogProcessed(dest, sent, skipped, remaining);
                    });
                }));
            state->nativeConns.push_back(core.listenBrainzHub()->submissionFailed.connectScoped(
                runtimeAlive, [receiver, postHost](const std::string &dest, const std::string &msg) {
                    postHost([receiver, dest = QString::fromStdString(dest), msg = QString::fromStdString(msg)] {
                        receiver->scrobbleSubmissionFailed(dest, msg);
                    });
                }));
            state->nativeConns.push_back(core.lastFmScrobbler()->backlogProcessed.connectScoped(
                runtimeAlive, [receiver, postHost](int sent, int skipped, int remaining) {
                    postHost([receiver, sent, skipped, remaining] {
                        receiver->scrobbleBacklogProcessed(QString::fromStdString(ScrobbleDestinationConfig::lastFmId()), sent, skipped, remaining);
                    });
                }));
            state->nativeConns.push_back(core.lastFmScrobbler()->submissionFailed.connectScoped(
                runtimeAlive, [receiver, postHost](const std::string &message) {
                    postHost([receiver, message = QString::fromStdString(message)] {
                        receiver->scrobbleSubmissionFailed(QString::fromStdString(ScrobbleDestinationConfig::lastFmId()), message);
                    });
                }));
            forward(core.extensionHost()->extensionsChanged, &RuntimeHost::extensionsChanged);
            forward(core.extensionHost()->serviceRoutingChanged, &RuntimeHost::serviceRoutingChanged);
            forward(core.extensionHost()->catalogueUpdated, &RuntimeHost::catalogueUpdated);
            forward(core.extensionHost()->catalogueArtworkUpdated, &RuntimeHost::catalogueArtworkUpdated);
            forward(core.extensionHost()->playbackArtworkReady, &RuntimeHost::playbackArtworkReady);
            forward(core.scanService()->progress, &RuntimeHost::scanProgress);
            forward(core.scanService()->finished, &RuntimeHost::scanFinished);
            forward(core.scanService()->busyChanged, &RuntimeHost::scanBusyChanged);
            forward(core.scanService()->libraryChanged, &RuntimeHost::libraryChanged);
            forward(core.scanService()->playlistsChanged, &RuntimeHost::playlistsChanged);
            forward(core.scanService()->tracksCommitted, &RuntimeHost::tracksCommitted);
            forward(core.scanService()->tracksMarkedMissing, &RuntimeHost::tracksMarkedMissing);
            forward(core.importService()->mpdProgress, &RuntimeHost::importMpdProgress);
            forward(core.importService()->mpdFinished, &RuntimeHost::importMpdFinished);
            if (!pair) {
                forward(core.importService()->playlistsCreated, &RuntimeHost::importPlaylistsCreated);
                forward(core.importService()->playlistItemsAppended, &RuntimeHost::importPlaylistItemsAppended);
                forward(core.importService()->playlistFinished, &RuntimeHost::importPlaylistFinished);
                forward(core.importService()->dropFinished, &RuntimeHost::importDropFinished);
            }
            forward(core.ratingSyncService()->ratingChanged, &RuntimeHost::ratingChanged);
            forward(core.ratingSyncService()->queueChanged, &RuntimeHost::ratingQueueChanged);
            forward(core.ratingSyncService()->progress, &RuntimeHost::ratingProgress);
            forward(core.ratingSyncService()->finished, &RuntimeHost::ratingFinished);
            forward(core.ratingSyncService()->albumRatingChanged, &RuntimeHost::albumRatingChanged);
            forward(core.analysisService()->statusChanged, &RuntimeHost::analysisStatusChanged);
            forward(core.analysisService()->finished, &RuntimeHost::analysisFinished);
            forward(core.analysisService()->semanticStatusFinished, &RuntimeHost::semanticStatusFinished);
            forward(core.analysisService()->semanticModelProgress, &RuntimeHost::semanticModelProgress);
            forward(core.analysisService()->semanticModelFinished, &RuntimeHost::semanticModelFinished);

            state->nativeConns.push_back(core.player()->trackUnresolvable.connectScoped(
                runtimeAlive, [receiver, postHost](const Track &track) {
                    postHost([receiver, track] {
                        receiver->playerEvent(QStringLiteral("unresolvable"), track, {}, {});
                    });
                }));
            state->nativeConns.push_back(core.player()->trackStartSkipped.connectScoped(
                runtimeAlive, [receiver, postHost](const Track &track, const std::string &reason, std::string code) {
                    postHost([receiver, track, reason = QString::fromStdString(reason), code = QString::fromStdString(code)] {
                        receiver->playerEvent(QStringLiteral("skipped"), track, reason, code);
                    });
                }));
            state->nativeConns.push_back(core.player()->stopAfterTriggered.connectScoped(
                runtimeAlive, [receiver, postHost] {
                    postHost([receiver] {
                        receiver->playerEvent(QStringLiteral("stop-after"), {}, {}, {});
                    });
                }));
            state->nativeConns.push_back(core.backend()->errorOccurred.connectScoped(
                runtimeAlive, [receiver, postHost](std::string reason) {
                    postHost([receiver, reason = QString::fromStdString(reason)] {
                        receiver->playerEvent(QStringLiteral("error"), {}, reason, {});
                    });
                }));
            RetainedLastFmApplicationConfig retainedLastFm;
            if (core.m_deliveryPath.legacyBridge && core.m_selectedHistory) {
                retainedLastFm.apiKey = core.m_retainedScrobbles.value(QStringLiteral("lastfm.apiKey")).trimmed();
                retainedLastFm.sharedSecret = core.m_retainedScrobbles.value(QStringLiteral("lastfm.sharedSecret")).trimmed();
            }
            QString activeGeneration;
            {
                std::scoped_lock lock(state->policyMutex);
                activeGeneration = state->storeGeneration;
            }
            RuntimeEnvironment environment{core.settings()->mirror(), core.database()->settingsMirror(),
                core.scrobbleSettings().settingsMirror(), std::move(retainedLastFm),
                generation.library(false), pair ? StoreFile{} : generation.playlists(false), core.legacyHistoryFile(), generation.settings(false),
                QString::fromStdString(generation.features(false)), QString::fromStdString(generation.artwork(false)), core.storageWarnings(),
                core.ratingSyncService()->isolated(),
                pair ? std::make_shared<const CorePath>(pair->corePath()) : nullptr, core.m_selectedHistory, core.m_deliveryPath,
                core.extensionHost()->serviceRouting(), activeGeneration};
            postHost([receiver, environment = std::move(environment)]() mutable {
                receiver->environmentReady(std::move(environment));
            });
            publisher->publish();
            const auto onOpened = [receiver, runtimeLoop, runtimeAlive, state, pair, postHost](CoreResult<void> opened) {
                if (opened) {
                    if (pair) StartupTiming::mark("storage_ready");
                    state->waitingForCatalogue = false;
                    if (!state->stopping && state->core && state->core->m_coreScanStore) {
                        auto &runtime = *state->core;
                        runtime.m_coreScanStore->refreshPendingCount();
                        runtime.m_recoveryFolder = std::make_unique<RecoveryFolder>(*runtime.m_catalogueOwner, runtime.stores().profile());
                        runtime.updateRecoveryBulkActivity();
                        state->nativeConns.push_back(runtime.m_recoveryFolder->changed.connectScoped(
                            runtimeAlive, [receiver, postHost] {
                                postHost([receiver] { receiver->recoveryFolderChanged(); });
                            }));
                        runtime.m_selectedSessionStarted = true;
                        runtime.m_extensions->startReportStorage();
                        runtime.sweepOrphanScrobbleTokens();
                        runtime.recoverScrobbleDelivery();
                        state->core->recoverSelectedSessionListens();
                        state->core->reconfigureScrobblers();
                        const auto coreAlive = state->core->aliveToken();
                        auto *corePtr = state->core.get();
                        runtimeLoop->scheduleAfter(std::chrono::milliseconds(20000), [corePtr, coreAlive] {
                            if (coreAlive.alive()) corePtr->maybeAutoResumeListenBrainzBackfill();
                        });
                        StartupTiming::mark("recovery_ready");
                        state->core->restoreQueueSession();
                        if (!state->core->publishExternalControls() && state->core->isHeadlessRuntime()) {
                            const QString err = state->core->ipc()
                                ? QString::fromStdString(state->core->ipc()->lastError())
                                : QStringLiteral("IPC socket unavailable");
                            const StartupStorage::Report report{{{QStringLiteral("ipc"),
                                QString::fromStdString(IpcSocket::serverPath(AppPaths::stateDir(state->core->stores().profile(), false))),
                                err, true}}, QStringLiteral("initialize")};
                            postHost([receiver, report] {
                                if (receiver->m_stopping) return;
                                receiver->startupFailed(report);
                            });
                            return;
                        }
                        const auto scheduleStartupJob = [runtimeLoop, state, corePtr, coreAlive](int delayMs, auto &&job) {
                            runtimeLoop->scheduleAfter(std::chrono::milliseconds(delayMs),
                                [state, corePtr, coreAlive, job = std::forward<decltype(job)>(job)]() mutable {
                                    if (!state || state->stopping || !coreAlive.alive()) return;
                                    job(*corePtr);
                                });
                        };
                        scheduleStartupJob(250, [](AppCore &c) { c.ratingSyncService()->startCoreRatingWorker(); });
                        scheduleStartupJob(750, [runtimeLoop, state, corePtr, coreAlive](AppCore &c) {
                            auto afterBindings = [runtimeLoop, state, corePtr, coreAlive] {
                                if (!state || state->stopping || !coreAlive.alive()) return;
                                runtimeLoop->scheduleAfter(std::chrono::milliseconds(500), [state, corePtr, coreAlive] {
                                    if (!state || state->stopping || !coreAlive.alive()) return;
                                    corePtr->scanService()->pumpMetadataFill();
                                });
                                runtimeLoop->scheduleAfter(std::chrono::milliseconds(1500), [state, corePtr, coreAlive] {
                                    if (!state || state->stopping || !coreAlive.alive()) return;
                                    corePtr->scheduleLegacyIdentityReconciliation();
                                });
                                runtimeLoop->scheduleAfter(std::chrono::milliseconds(2500), [state, corePtr, coreAlive] {
                                    if (!state || state->stopping || !coreAlive.alive()) return;
                                    corePtr->scheduleFeaturesProjectionMaintenance();
                                });
                                corePtr->scheduleFileSummaryBackfill();
                            };
                            if (c.m_coreScanStore) {
                                c.m_coreScanStore->settleBindings(0, true, std::move(afterBindings));
                            } else {
                                afterBindings();
                            }
                        });
                    }
                    if (!state->stopping && state->core) {
                        state->core->markStartupComplete();
                    }
                }
                postHost([receiver, pair, opened = std::move(opened)] {
                    if (receiver->m_stopping) return;
                    if (!opened) {
                        const StartupStorage::Report report{{catalogueIssue(opened.error(), pair.get())},
                            QStringLiteral("initialize")};
                        receiver->startupFailed(report);
                        return;
                    }
                    receiver->m_ready = true;
                    StartupTiming::mark("runtime_ready");
                    receiver->ready();
                });
            };
            if (pair) {
                auto owner = std::make_unique<DomainCoordinator>(*pair, DomainOpen::ExistingPair, onOpened);
                owner->observeCatalogueChanges(core.aliveToken(), [&core, receiver, postHost] {
                    core.notifyCoreCatalogueChanged();
                    postHost([receiver] { receiver->localCatalogueChanged(); });
                });
                owner->observeRatingChanges(core.aliveToken(), [&core, receiver, postHost] {
                    core.notifyCoreRatingsChanged();
                    postHost([receiver] { receiver->coreRatingsChanged(); });
                });
                owner->observePlaylistChanges(core.aliveToken(), [&core, receiver, postHost, session = core.queueSession()] {
                    if (session) session->bumpPlaylistRevision();
                    else core.notifyCorePlaylistsChanged();
                    postHost([receiver] { receiver->playlistsChanged(); });
                });
                auto *ownerPtr = owner.get();
                core.m_catalogueOwner = std::move(owner);
                core.onCoreCatalogueBound();
                core.queueSession()->bindCore(*ownerPtr);
                state->nativeConns.push_back(core.queueSession()->snapshotsChanged.connectScoped(
                    runtimeAlive, [receiver, state, postHost, session = core.queueSession()] {
                        if (state->stopping) return;
                        const auto snapshots = session->loadQueueSnapshotsRoot();
                        postHost([receiver, snapshots] { receiver->queueSnapshotsChanged(snapshots); });
                    }));
                core.importService()->bindCore(*ownerPtr);
                core.ratingSyncService()->bindCoreOwner(*ownerPtr);
                core.extensionHost()->bindCatalogueOwner(*ownerPtr);
                core.m_coreScanStore->bind(*ownerPtr);
            } else {
                onOpened({});
            }
        } catch (const StartupStorage::Failure &failure) {
            postHost([receiver, report = failure.report] { receiver->startupFailed(report); });
        } catch (const std::exception &) {
            const StartupStorage::Report report{{{QStringLiteral("runtime"), {},
                QStringLiteral("Runtime initialization failed"), true}}, QStringLiteral("initialize")};
            postHost([receiver, report] { receiver->startupFailed(report); });
        } catch (...) {
            const StartupStorage::Report report{{{QStringLiteral("runtime"), {},
                QStringLiteral("Runtime initialization failed"), true}}, QStringLiteral("initialize")};
            postHost([receiver, report] { receiver->startupFailed(report); });
        }
    };
    muzaiten::native::postGuarded(*runtimeLoop, runtimeAlive, [state, runtimeAlive, construct] {
        StartupTiming::mark("runtime_start");
        if (state->stopping || !runtimeAlive.alive()) return;
        construct();
    });
    if (m_runner != nullptr) {
        auto runner = m_runner;
        runner->thread = std::thread([runner, state, hostLoop, hostAlive, receiver]() {
            ::pthread_setname_np(::pthread_self(), "muzaiten-runtime");
            runner->loop.run();
            if (hostAlive.alive()) {
                muzaiten::native::postGuarded(*hostLoop, hostAlive, [receiver, state, runner]() {
                    if (runner->thread.joinable() && runner->thread.get_id() != std::this_thread::get_id()) {
                        runner->thread.join();
                    }
                    receiver->m_drained = true;
                    if (!state->reported.exchange(true)) {
                        receiver->stopped(state->clean && !receiver->m_shutdownDeadlineExceeded);
                    }
                });
            }
        });
    }
}

void RuntimeHost::enqueue(Async::RequestId request, CoreCommand command)
{
    auto *hostLoop = m_hostLoop;
    const auto hostAlive = m_alive.token();
    const auto state = m_state;
    if (m_stopping || m_runtimeLoop == nullptr) {
        deliverCommand(hostLoop, this, hostAlive, {request, 0, Async::Status::Canceled,
            {"runtime_unavailable", "Runtime is unavailable"}});
        return;
    }
    auto *receiver = this;
    muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(),
        [state, hostLoop, hostAlive, receiver, request, command = std::move(command)] {
            if (state->stopping || state->waitingForCatalogue || !state->core || !state->publisher) {
                deliverCommand(hostLoop, receiver, hostAlive, {request, 0, Async::Status::Canceled,
                    {"runtime_unavailable", "Runtime is unavailable"}});
                return;
            }
            try {
                const quint64 effectiveCommandId = command.envelope.commandId != 0
                    ? command.envelope.commandId
                    : request;
                auto outcome = RuntimeHost::executeCommandWithMilestones(*state->core, *state->publisher, *state, request, command);
                deliverCommand(hostLoop, receiver, hostAlive, outcome.reply);
                if (outcome.reply.status == Async::Status::Ok && !outcome.reply.deduplicated) {
                    deliverMilestone(hostLoop, receiver, hostAlive, CommandMilestone{
                        request,
                        effectiveCommandId,
                        outcome.reply.actorId,
                        CommandMilestone::Stage::Executed,
                        outcome.effectWatermark,
                        outcome.reply.revision,
                        outcome.mintedPlayInstanceId,
                        {},
                        0,
                        {},
                        {},
                    });
                    for (auto &milestone : outcome.deferredMilestones) {
                        deliverMilestone(hostLoop, receiver, hostAlive, std::move(milestone));
                    }
                } else if (outcome.reply.status == Async::Status::Failed && !outcome.reply.deduplicated) {
                    deliverMilestone(hostLoop, receiver, hostAlive, CommandMilestone{
                        request,
                        effectiveCommandId,
                        outcome.reply.actorId,
                        CommandMilestone::Stage::Failed,
                        outcome.effectWatermark,
                        outcome.reply.revision,
                        {},
                        {},
                        0,
                        {},
                        outcome.reply.error,
                    });
                }
            } catch (...) {
                deliverCommand(hostLoop, receiver, hostAlive, {request, state->publisher->queueRevision(), Async::Status::Failed,
                    {"command_failed", "The runtime command failed"}});
            }
        });
}

void RuntimeHost::enqueuePlaylist(muzaiten::native::AliveToken context, std::string id, muzaiten::domain::PlaylistCommand command,
    std::function<void(QString, QStringList, QString)> done)
{
    using namespace muzaiten::domain;
    auto *callerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto receiver = !context.isEmpty() ? std::move(context) : m_alive.token();
    const auto finish = [callerLoop, receiver, done = std::move(done)](CoreResult<CoreCommandOutcome> result) {
        if (!receiver.alive() || !done) return;
        muzaiten::native::postGuarded(*callerLoop, receiver, [done, result = std::move(result)] {
            if (!result) {
                done({}, {}, QString::fromStdString(result.error().detail));
                return;
            }
            QStringList occurrences;
            for (const auto &occurrence : result->occurrenceIds) occurrences.push_back(QString::fromStdString(occurrence));
            done(QString::fromStdString(result->playlistId.value_or("")), std::move(occurrences), {});
        });
    };
    const auto unavailable = std::unexpected(CoreError{CoreErrorCode::Unopened, "Core playlist store is unavailable"});
    if (m_stopping || m_runtimeLoop == nullptr) {
        finish(unavailable);
        return;
    }
    const auto state = m_state;
    muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(),
        [state, id = std::move(id), command = std::move(command), finish, unavailable]() mutable {
            if (state->stopping || state->waitingForCatalogue || !state->core || !state->core->m_catalogueOwner) {
                finish(unavailable);
                return;
            }
            auto *owner = state->core->m_catalogueOwner.get();
            const auto admitted = owner->submit(owner->aliveToken(), muzaiten::domain::CoreCommand{std::move(id), std::move(command), {}}, finish);
            if (!admitted) finish(std::unexpected(admitted.error()));
        });
}

void RuntimeHost::enqueueWork(Async::RequestId request, muzaiten::native::AliveToken context,
    std::function<muzaiten::native::Json(AppCore &)> work, std::function<void(Async::Result<muzaiten::native::Json>)> done)
{
    auto *callerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto receiver = !context.isEmpty() ? std::move(context) : m_alive.token();
    const auto state = m_state;
    const auto finish = [callerLoop, receiver, done = std::move(done)](Async::Result<muzaiten::native::Json> result) {
        if (!receiver.alive() || !done) return;
        muzaiten::native::postGuarded(*callerLoop, receiver, [done, result = std::move(result)]() mutable {
            done(std::move(result));
        });
    };
    if (m_stopping || m_runtimeLoop == nullptr) {
        finish({request, 0, Async::Status::Canceled, {},
            {"runtime_unavailable", "Runtime is unavailable"}});
        return;
    }
    muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(),
        [state, request, work = std::move(work), finish] {
            if (state->stopping || state->waitingForCatalogue || !state->core || !state->publisher) {
                finish({request, 0, Async::Status::Canceled, {},
                    {"runtime_unavailable", "Runtime is unavailable"}});
                return;
            }
            Async::Result<muzaiten::native::Json> result;
            result.request = request;
            result.revision = state->publisher->queueRevision();
            try {
                result.value = work(*state->core);
                result.status = Async::Status::Ok;
                state->publisher->publish();
            } catch (...) {
                result.error = {"request_failed", "The runtime request failed"};
            }
            finish(std::move(result));
        });
}

void RuntimeHost::enqueueReadPair(
    muzaiten::native::AliveToken context,
    std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                     const std::function<bool()> &)> scan,
    std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done)
{
    using namespace muzaiten::domain;
    auto *callerLoop = &muzaiten::native::EventLoop::requireCurrent();
    const auto receiver = !context.isEmpty() ? std::move(context) : m_alive.token();
    const auto finish = [callerLoop, receiver, done = std::move(done)](Async::Result<PairedCut> result) {
        if (!receiver.alive() || !done) return;
        muzaiten::native::postGuarded(*callerLoop, receiver, [done, result = std::move(result)]() mutable {
            done(std::move(result));
        });
    };
    if (m_stopping || m_runtimeLoop == nullptr) {
        finish({0, 0, Async::Status::Canceled, std::nullopt,
                {"runtime_unavailable", "Runtime is unavailable",
                 Async::ErrorKind::Cancelled}});
        return;
    }
    const auto state = m_state;
    muzaiten::native::postGuarded(*m_runtimeLoop, state->runtimeAlive.token(),
        [state, scan = std::move(scan), finish]() mutable {
            if (state->stopping || state->waitingForCatalogue || !state->core || !state->core->m_catalogueOwner) {
                finish({0, 0, Async::Status::Failed, std::nullopt,
                        {"catalogue_unavailable", "Domain coordinator is unavailable",
                         Async::ErrorKind::None}});
                return;
            }
            auto *owner = state->core->m_catalogueOwner.get();
            const auto admitted = owner->readPair(
                owner->aliveToken(),
                std::move(scan),
                [finish](CoreResult<PairedCut> cut) mutable {
                    if (cut) {
                        finish({0, 0, Async::Status::Ok, std::move(*cut), {}});
                    } else {
                        const auto kind = cut.error().code == CoreErrorCode::Busy
                            ? Async::ErrorKind::Busy
                            : (cut.error().code == CoreErrorCode::Cancelled ? Async::ErrorKind::Cancelled
                                                                            : Async::ErrorKind::None);
                        finish({0, 0,
                                cut.error().code == CoreErrorCode::Cancelled ? Async::Status::Canceled
                                                                             : Async::Status::Failed,
                                std::nullopt,
                                {cut.error().code == CoreErrorCode::Busy ? "busy" : "read_pair_failed",
                                 cut.error().detail, kind}});
                    }
                });
            if (!admitted) {
                const auto kind = admitted.error().code == CoreErrorCode::Busy
                    ? Async::ErrorKind::Busy
                    : Async::ErrorKind::None;
                finish({0, 0, Async::Status::Failed, std::nullopt,
                        {admitted.error().code == CoreErrorCode::Busy ? "busy" : "read_pair_refused",
                         admitted.error().detail, kind}});
            }
        });
}

void RuntimeHost::shutdown(std::chrono::milliseconds budget)
{
    if (m_stopping) return;
    m_stopping = true;
    m_ready = false;
    const auto state = m_state;
    auto *hostLoop = m_hostLoop;
    const auto hostAlive = m_alive.token();
    auto *receiver = this;
    auto runner = m_runner;
    if (m_runtimeLoop == nullptr) {
        m_drained = true;
        if (!state->reported.exchange(true)) {
            muzaiten::native::postGuarded(*hostLoop, hostAlive, [receiver] { receiver->stopped(true); });
        }
        return;
    }
    m_runtimeLoop->post([receiver, hostLoop, hostAlive, state, runner, budget] {
        // Items already in the runtime queue run before this one and must
        // not be mistaken for commands arriving after the shutdown request.
        state->stopping = true;
        state->publisher.reset();
        if (state->waitingForCatalogue && state->core && state->core->m_catalogueOwner)
            state->core->m_catalogueOwner->close({});
        const auto finish = [receiver, hostLoop, hostAlive, state, runner](bool clean) {
            state->nativeConns.clear();
            state->runtimeAlive.invalidate();
            if (state->core) {
                state->core->completeShutdownReplies(clean);
                state->core.reset();
            }
            state->clean = clean;
            if (runner != nullptr) {
                runner->loop.quit();
            } else {
                muzaiten::native::postGuarded(*hostLoop, hostAlive, [receiver, state] {
                    receiver->m_drained = true;
                    if (!state->reported.exchange(true)) {
                        receiver->stopped(state->clean && !receiver->m_shutdownDeadlineExceeded);
                    }
                });
            }
        };
        const auto stopOwner = [state, finish](bool clean) {
            if (state->core && state->core->m_catalogueOwner)
                state->core->m_catalogueOwner->close([finish, clean] { finish(clean); });
            else finish(clean);
        };
        if (state->core) state->core->beginShutdown(stopOwner, budget);
        else stopOwner(true);
    });
    const qint64 timeout = std::max<qint64>(0, budget.count());
    hostLoop->scheduleAfter(std::chrono::milliseconds(timeout), [receiver, hostAlive] {
        if (!hostAlive.alive() || receiver->m_drained) return;
        receiver->m_shutdownDeadlineExceeded = true;
        StartupTiming::mark("runtime_shutdown_deadline", false);
    });
}
