#include "core/ThreadJoin.h"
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
#include "native/Signal.h"

#include <QCoreApplication>
#include <QHash>
#include <QMetaObject>
#include "native/ScopeGuard.h"
#include <QThread>
#include <QTimer>
#include <atomic>
#include <algorithm>
#include <chrono>
#include <deque>
#include <exception>
#include <mutex>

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

    QPointer<AppCore> core;
    QPointer<SnapshotPublisher> publisher;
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
        issue.path = core ? pair->corePath().filePath() : pair->filePath();
        issue.error.prepend(error.operation == StoreOperation::InspectHistory
            ? QStringLiteral("Inspect existing database: ") : QStringLiteral("Open database: "));
    }
    if (error.sqliteResult)
        issue.error += QStringLiteral(" (SQLite result %1)").arg(error.sqliteResult);
    return issue;
}

void deliverCommand(const QPointer<RuntimeHost> &receiver, CommandReply reply)
{
    if (!receiver) return;
    QMetaObject::invokeMethod(receiver, [receiver, reply = std::move(reply)] {
        if (receiver) emit receiver->commandFinished(reply);
    }, Qt::QueuedConnection);
}

void deliverMilestone(const QPointer<RuntimeHost> &receiver, CommandMilestone milestone)
{
    if (!receiver) return;
    QMetaObject::invokeMethod(receiver, [receiver, milestone = std::move(milestone)] {
        if (receiver) emit receiver->commandMilestone(milestone);
    }, Qt::QueuedConnection);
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
        addStr(t.path);
        addStr(t.queueOccurrenceId);
        addStr(t.title);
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
        ? PlayerCore::defaultActorId()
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
            result.error = {QStringLiteral("unauthorized-tier"),
                            QStringLiteral("Diagnostic access tier cannot mutate runtime state")};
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
                result.error = {QStringLiteral("unauthorized-tier"),
                                QStringLiteral("Semantic access tier is not authorized for administrative or desktop commands")};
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
        result.error = {QStringLiteral("wrong-generation"),
                        QStringLiteral("Command store generation does not match the running instance")};
        return execOutcome;
    }

    // I8: Runtime incarnation check.
    if (command.envelope.incarnation != 0 && command.envelope.incarnation != hostIncarnation) {
        result.status = Async::Status::Failed;
        result.error = {QStringLiteral("resync-required"),
                        QStringLiteral("Runtime incarnation changed; client must resync")};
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
                result.error = {QStringLiteral("idempotency-conflict"),
                                QStringLiteral("Command ID was reused with a different payload")};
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
            result.error = {QStringLiteral("expired"),
                            QStringLiteral("Command ID fell outside the deduplication window")};
            return execOutcome;
        }
    }

    // I8: Optional remote freshness fence (`not_after`).
    if (command.envelope.notAfterMs.has_value() && nowMs > *command.envelope.notAfterMs) {
        result.status = Async::Status::Failed;
        result.error = {QStringLiteral("command-expired"),
                        QStringLiteral("Command arrived after its freshness deadline")};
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
        const QString activePi = player->playInstanceId();
        const auto activeState = player->playInstanceState();
        const bool activeAddressable = !activePi.isEmpty()
            && activeState != muzaiten::PlayInstanceState::None
            && activeState != muzaiten::PlayInstanceState::Ended
            && activeState != muzaiten::PlayInstanceState::Refused;
        if (!activeAddressable || activePi != command.expectedPlayInstanceId) {
            result.status = Async::Status::Failed;
            result.error = {QStringLiteral("stale-play-instance"),
                            QStringLiteral("Target playback instance is no longer active")};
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
            result.error = {QStringLiteral("not-found"),
                            QStringLiteral("Target queue occurrence was not found")};
            recordDedup(execOutcome);
            return execOutcome;
        }
    }
    if (command.kind == Kind::RefreshRadioPicks) {
        resolvedRefreshRow = publisher.resolveOccurrenceRow(command.row);
        if (resolvedRefreshRow < 0) {
            result.status = Async::Status::Failed;
            result.error = {QStringLiteral("not-found"),
                            QStringLiteral("Target queue occurrence was not found")};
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
                result.error = {QStringLiteral("not-found"),
                                QStringLiteral("One or more target queue occurrences were not found")};
                recordDedup(execOutcome);
                return execOutcome;
            }
            rows.append(resolved);
        }
        if (command.kind == Kind::MoveRows) {
            if (command.moveTargetKind == CoreCommand::MoveTargetKind::BeforeStart) {
                resolvedMoveDestination = 0;
            } else if (command.moveTargetKind == CoreCommand::MoveTargetKind::AfterOccurrence) {
                const int anchorIdx = player->indexOfOccurrence(command.afterOccurrenceId);
                if (anchorIdx < 0) {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("anchor-missing"),
                                    QStringLiteral("Move anchor occurrence was not found in the queue")};
                    recordDedup(execOutcome);
                    return execOutcome;
                }
                if (rows.contains(anchorIdx)) {
                    result.status = Async::Status::Failed;
                    result.error = {QStringLiteral("anchor-in-moved-set"),
                                    QStringLiteral("Move anchor occurrence cannot be part of the moved set")};
                    recordDedup(execOutcome);
                    return execOutcome;
                }
                resolvedMoveDestination = anchorIdx + 1;
            } else if (resolvedMoveDestination < 0 || resolvedMoveDestination > player->queue().size()) {
                result.status = Async::Status::Failed;
                result.error = {QStringLiteral("invalid_destination"),
                                QStringLiteral("Queue destination is outside the queue")};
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
            result.error = {QStringLiteral("missing-precondition"),
                            QStringLiteral("Derived queue replacement requires a queue revision precondition")};
            recordDedup(execOutcome);
            return execOutcome;
        }
        if (command.expectedQueueRevision.has_value()
            && *command.expectedQueueRevision != player->queueRevision()) {
            result.status = Async::Status::Failed;
            result.error = {QStringLiteral("stale-precondition"),
                            QStringLiteral("The queue changed before the derived replacement was applied")};
            recordDedup(execOutcome);
            return execOutcome;
        }
        if (command.expectedPlaylistRevision.has_value()
            && *command.expectedPlaylistRevision != core.queueSession()->playlistRevision()) {
            result.status = Async::Status::Failed;
            result.error = {QStringLiteral("stale-precondition"),
                            QStringLiteral("The backing playlist changed before the derived replacement was applied")};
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
            player->appendAndPlay(tracks.first(), effectiveActor);
            core.scheduleExtensionQueueBackfill();
        }
        break;
    case Kind::PlayTracksNext:
    case Kind::AppendTracks: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        if (command.kind == Kind::PlayTracksNext) player->playTracksNext(tracks, effectiveActor);
        else player->appendTracks(tracks, effectiveActor);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::InjectTracks: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->injectTracks(tracks);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::InsertTracksAt: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->insertTracksAt(command.destination, tracks, effectiveActor);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::MoveRows: player->moveRows(rows, resolvedMoveDestination, effectiveActor); break;
    case Kind::RemoveRows: core.recordUserQueueRemovals(rows); player->removeRows(rows, effectiveActor); break;
    case Kind::DeduplicateQueue: {
        const int removed = player->deduplicateQueue(effectiveActor);
        emit core.notice(removed > 0
            ? (removed == 1 ? QStringLiteral("Removed 1 duplicate track from queue")
                            : QStringLiteral("Removed %1 duplicate tracks from queue").arg(removed))
            : QStringLiteral("No duplicate tracks in queue"), 3000);
        break;
    }
    case Kind::UndoQueueEdit:
    case Kind::RedoQueueEdit: {
        const auto outcome = command.kind == Kind::UndoQueueEdit
            ? player->undoQueueEditForActor(effectiveActor, command.undoPolicy)
            : player->redoQueueEditForActor(effectiveActor, command.undoPolicy);
        if (outcome.status == PlayerCore::UndoStatus::Applied) {
            emit core.notice(command.kind == Kind::UndoQueueEdit
                ? QStringLiteral("Undid queue edit")
                : QStringLiteral("Redid queue edit"), 2500);
        } else if (outcome.status == PlayerCore::UndoStatus::Conflict) {
            result.status = Async::Status::Failed;
            result.error = {outcome.errorCode, outcome.errorMessage};
        }
        break;
    }
    case Kind::ClearKeepingCurrent: player->clearKeepingCurrent(effectiveActor); break;
    case Kind::ClearAll: player->clearAll(effectiveActor); break;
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
        player->resetQueue(tracks, command.index, command.boundary, intent, effectiveActor, command.recordUndo);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::ReplaceAndPlay: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->resetQueue(tracks, command.index, command.boundary,
                           PlayerCore::QueueResetIntent::IntentionalReplace,
                           effectiveActor, command.recordUndo);
        if (command.index >= 0 && command.index < player->queue().size())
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
            result.error = {QStringLiteral("missing-precondition"),
                            QStringLiteral("Playlist diff write requires a playlist revision precondition")};
            break;
        }
        const auto status = core.queueSession()->applyTracksToBackingPlaylistFenced(
            command.tracks, pre, command.text);
        if (status == QueueSession::PreconditionStatus::StaleQueue
            || status == QueueSession::PreconditionStatus::StalePlaylist) {
            result.status = Async::Status::Failed;
            result.error = {QStringLiteral("stale-precondition"),
                            QStringLiteral("Playlist or queue changed before the diff action was applied")};
        } else if (status != QueueSession::PreconditionStatus::Ok) {
            result.status = Async::Status::Failed;
            result.error = {QStringLiteral("playlist_write_failed"),
                            QStringLiteral("Unable to update the backing playlist")};
        }
        break;
    }
    case Kind::PresentTrack: if (!command.tracks.isEmpty()) player->presentTrack(command.tracks.first()); break;
    case Kind::PatchTracks: player->patchTracksFromMetadata(command.tracks); break;
    case Kind::MarkMissing: player->markTracksMissing(command.paths); break;
    case Kind::UpdateRating: player->updateTrackRating(command.text, static_cast<int>(command.number), command.flag, true, command.subject, command.ownerKey); break;
    case Kind::ApplyRatingSync: player->applyRatingSync(command.text, static_cast<int>(command.number)); break;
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
            result.error = {QStringLiteral("radio_unavailable"), QStringLiteral("Start Radio: these tracks are unavailable in the library")};
        }
        break;
    case Kind::StartArtistRadio:
        if (!core.startArtistRadio(command.text, {.beforeQueueReplaced = {}, .finished = [owner = QPointer<AppCore>(&core)](AppCore::RadioStartOutcome outcome) {
                if (owner && outcome == AppCore::RadioStartOutcome::Unavailable)
                    emit owner->notice(QStringLiteral("Start Artist Radio: artist or candidate pool is unavailable"), 5000);
            }, .stillAccepted = {}, .commitAcceptance = {}})) result.status = Async::Status::Failed;
        break;
    case Kind::StartTasteRadio: {
        const auto started = core.startTasteRadio(command.text, {.beforeQueueReplaced = {}, .finished = [owner = QPointer<AppCore>(&core)](AppCore::RadioStartOutcome outcome) {
            if (owner && outcome == AppCore::RadioStartOutcome::Unavailable)
                emit owner->notice(QStringLiteral("Taste radio: seed or candidate pool is unavailable"), 5000);
        }, .stillAccepted = {}, .commitAcceptance = {}});
        if (started != AppCore::TasteRadioStart::Started) {
            result.status = Async::Status::Failed;
            result.error = {QStringLiteral("taste_radio_unavailable"), started == AppCore::TasteRadioStart::TooLarge
                ? QStringLiteral("Taste radio: this seed exceeds 64 KiB once your genre aliases are applied")
                : QStringLiteral("Taste radio: seed or candidate pool is unavailable")};
        }
        break;
    }
    case Kind::StartMix:
        if (!core.startMix(command.text, {.beforeQueueReplaced = {}, .finished = [owner = QPointer<AppCore>(&core)](AppCore::RadioStartOutcome outcome) {
                if (owner && outcome == AppCore::RadioStartOutcome::Unavailable)
                    emit owner->notice(QStringLiteral("Not enough listening data for this mix yet"), 5000);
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
        if (result.error.code.isEmpty())
            result.error = {QStringLiteral("command_refused"), QStringLiteral("The requested action is unavailable")};
        emit core.notice(result.error.message, 5000);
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

namespace {

bool isHeadlessRuntimeProcess()
{
    const auto *app = QCoreApplication::instance();
    if (!app) return false;
    if (app->property("muzaiten.headlessRuntime").isValid()) {
        return app->property("muzaiten.headlessRuntime").toBool();
    }
    return !app->inherits("QGuiApplication");
}

} // namespace

RuntimeHost::RuntimeHost(QObject *parent) : RuntimeHost(Mode::Threaded, {}, parent) {}
RuntimeHost::RuntimeHost(Mode mode, BackendFactory factory, QObject *parent)
    : QObject(parent), m_state(std::make_shared<State>()), m_mode(mode), m_backendFactory(std::move(factory))
{
    qRegisterMetaType<std::shared_ptr<const ServiceRoutingTable>>("std::shared_ptr<const ServiceRoutingTable>");
    // The desktop runtime plays through GStreamer and overlaps its plugin scan
    // with window construction. Headless runtime defers GStreamer init lazily
    // until first playback or audio-device inspection.
    if (m_mode == Mode::Threaded && !m_backendFactory && !isHeadlessRuntimeProcess()) GStreamerInit::begin();
}

RuntimeHost::~RuntimeHost()
{
    if (!m_stopping) shutdown();
    // A stalled backend owns its thread until process exit. Destruction of the
    // frontend must neither join it nor destroy a running QThread.
    if (m_thread != nullptr) disconnect(m_thread, nullptr, this, nullptr);
}

AppCore *RuntimeHost::inlineRuntime() const
{
    if (m_mode != Mode::Inline || !m_dispatcher || m_dispatcher->thread() != QThread::currentThread()) return nullptr;
    return m_state->core.data();
}

SnapshotPublisher *RuntimeHost::inlinePublisher() const
{
    if (m_mode != Mode::Inline || !m_dispatcher || m_dispatcher->thread() != QThread::currentThread()) return nullptr;
    return m_state->publisher.data();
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
    } else if (m_dispatcher) {
        const auto state = m_state;
        QMetaObject::invokeMethod(m_dispatcher, [state, generation = std::move(generation)]() mutable {
            if (state->core) state->core->setIpcStoreGeneration(std::move(generation));
        }, Qt::QueuedConnection);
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
    } else if (m_dispatcher) {
        const auto state = m_state;
        QMetaObject::invokeMethod(m_dispatcher, [state] {
            if (state->core) state->core->bumpIpcIncarnation();
        }, Qt::QueuedConnection);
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
    } else if (m_dispatcher) {
        const auto state = m_state;
        QMetaObject::invokeMethod(m_dispatcher, [state, clock = std::move(clock)]() mutable {
            if (state->core) state->core->setIpcClock(std::move(clock));
        }, Qt::QueuedConnection);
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
    } else if (m_dispatcher) {
        const auto state = m_state;
        QMetaObject::invokeMethod(m_dispatcher, [state, windowMs, capped] {
            if (state->core) state->core->setIpcDedupPolicy(windowMs, capped);
        }, Qt::QueuedConnection);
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
        ? PlayerCore::defaultActorId()
        : command.envelope.actorId;
    quint64 hostIncarnation = 1;
    {
        std::scoped_lock lock(m_state->policyMutex);
        hostIncarnation = m_state->incarnation;
    }

    if (m_stopping || !m_dispatcher) {
        return {CommandAdmission::Status::Refused, request, effectiveCommandId, 0, hostIncarnation,
                effectiveActor, {}, {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}, false};
    }

    const QPointer<RuntimeHost> receiver(this);
    if (m_mode == Mode::Inline && m_dispatcher->thread() == QThread::currentThread()) {
        if (m_state->stopping || m_state->waitingForCatalogue || !m_state->core || !m_state->publisher) {
            return {CommandAdmission::Status::Refused, request, effectiveCommandId, 0, hostIncarnation,
                    effectiveActor, {}, {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}, false};
        }
        const Async::Revision atEpoch = m_state->publisher->revision();
        ExecutionOutcome outcome;
        try {
            outcome = executeCommandWithMilestones(*m_state->core, *m_state->publisher, *m_state, request, command);
        } catch (...) {
            CommandReply failed{request, m_state->publisher->queueRevision(), Async::Status::Failed,
                                {QStringLiteral("command_failed"), QStringLiteral("The runtime command failed")},
                                false, hostIncarnation, effectiveActor};
            deliverCommand(receiver, failed);
            return {CommandAdmission::Status::Refused, request, effectiveCommandId, atEpoch, hostIncarnation,
                    effectiveActor, {}, failed.error, false};
        }

        deliverCommand(receiver, outcome.reply);
        if (outcome.reply.status == Async::Status::Failed) {
            return {CommandAdmission::Status::Refused, request, effectiveCommandId, atEpoch,
                    outcome.reply.incarnation, outcome.reply.actorId, {}, outcome.reply.error,
                    outcome.reply.deduplicated};
        }

        if (!outcome.reply.deduplicated) {
            // Covering snapshot at outcome.effectWatermark has already been queued
            // onto `receiver` via SnapshotPublisher::publish(), so FIFO delivery
            // guarantees subscribed channels observe state >= effectWatermark first.
            deliverMilestone(receiver, CommandMilestone{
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
                deliverMilestone(receiver, milestone);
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
                    {QStringLiteral("unauthorized-tier"),
                     QStringLiteral("Client access tier is not authorized for this command")},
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
                {QStringLiteral("wrong-generation"),
                 QStringLiteral("Command store generation does not match the running instance")},
                false};
    }
    if (command.envelope.incarnation != 0 && command.envelope.incarnation != hostIncarnation) {
        return {CommandAdmission::Status::Refused, request, effectiveCommandId,
                m_state->latestSnapshotRevision.load(std::memory_order_acquire), hostIncarnation,
                effectiveActor, {},
                {QStringLiteral("resync-required"),
                 QStringLiteral("Runtime incarnation changed; client must resync")},
                false};
    }
    if (command.envelope.notAfterMs.has_value() && m_state->nowMs() > *command.envelope.notAfterMs) {
        return {CommandAdmission::Status::Refused, request, effectiveCommandId,
                m_state->latestSnapshotRevision.load(std::memory_order_acquire), hostIncarnation,
                effectiveActor, {},
                {QStringLiteral("command-expired"),
                 QStringLiteral("Command arrived after its freshness deadline")},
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
    auto pair = generation.selectedHistory();
    if (catalogue) {
        try {
            generation.checkIsolatedProfile();
        } catch (const StoreGeneration::Refusal &failure) {
            const StartupStorage::Report report{{{QStringLiteral("catalogue"), failure.path,
                QString::fromUtf8(failure.what()), true}}, QStringLiteral("initialize")};
            QMetaObject::invokeMethod(this, [this, report] { emit startupFailed(report); }, Qt::QueuedConnection);
            return;
        }
        auto path = HistoryPath::checked(generation.profile(), *catalogue);
        if (!path) {
            const StartupStorage::Report report{{{QStringLiteral("catalogue"), {},
                QString::fromStdString(path.error().detail), true}}, QStringLiteral("initialize")};
            QMetaObject::invokeMethod(this, [this, report] { emit startupFailed(report); }, Qt::QueuedConnection);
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
    m_dispatcher = new QObject;
    if (m_mode == Mode::Threaded) {
        m_thread = new QThread;
        m_thread->setObjectName(QStringLiteral("muzaiten-runtime"));
        m_dispatcher->moveToThread(m_thread);
        connect(m_thread, &QThread::finished, m_dispatcher, &QObject::deleteLater);
        connect(m_thread, &QThread::finished, m_thread, [thread = m_thread.data()] {
            ThreadJoin::deleteWhenJoined(thread);
        });
    }
    const QPointer<RuntimeHost> receiver(this);
    const auto state = m_state;
    const QPointer<QObject> dispatcher = m_dispatcher;
    const auto factory = m_backendFactory;
    const bool demo = qApp && !qApp->property("muzaiten.demoScreensDir").toString().isEmpty();
    const bool awaitGStreamer = m_mode == Mode::Threaded && !factory && !isHeadlessRuntimeProcess();
    const auto construct = [receiver, state, dispatcher, factory, generation, demo, pair = std::move(pair)] {
        if (state->stopping || !dispatcher) return;
        try {
            state->waitingForCatalogue = bool(pair);
            state->core = new AppCore(generation, factory ? factory() : nullptr, dispatcher,
                pair ? &*pair : nullptr, demo);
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
            state->publisher = new SnapshotPublisher(core, dispatcher);
            auto *publisher = state->publisher.data();
            auto *host = receiver.data();
            if (!host) return;
            QObject::connect(publisher, &SnapshotPublisher::snapshotChanged, host, [receiver, state](PlayerSnapshot snapshot) {
                state->latestSnapshotRevision.store(snapshot.revision, std::memory_order_release);
                if (receiver) emit receiver->snapshotChanged(std::move(snapshot));
            }, Qt::QueuedConnection);
            const QPointer<QObject> dispGuard(dispatcher);
            core.player()->playInstanceChanged.connect(
                [dispGuard, state](const muzaiten::PlayInstanceId &playInstanceId, muzaiten::PlayInstanceState piState, const QString &) {
                    if (!dispGuard || playInstanceId.isEmpty()) return;
                    if (piState == muzaiten::PlayInstanceState::None) {
                        state->trackedPlayInstances.remove(playInstanceId);
                        return;
                    }
                    if (piState == muzaiten::PlayInstanceState::Ended
                        || piState == muzaiten::PlayInstanceState::Refused) {
                        // playInstanceFailed / playInstanceSuperseded fire synchronously right
                        // after playInstanceChanged and erase the entry themselves. Defer
                        // fallback cleanup so terminal transitions that do not emit a milestone
                        // (such as Paused -> Ended) cannot leak tracked entries.
                        QMetaObject::invokeMethod(dispGuard.data(), [dispGuard, state, playInstanceId] {
                            if (dispGuard) state->trackedPlayInstances.remove(playInstanceId);
                        }, Qt::QueuedConnection);
                        return;
                    }
                    if (!state->inExecuteCommand) return;
                    if ((piState == muzaiten::PlayInstanceState::Pending
                         || piState == muzaiten::PlayInstanceState::Audible)
                        && state->activeMintedPlayInstanceId.isEmpty()) {
                        state->activeMintedPlayInstanceId = playInstanceId;
                        state->trackedPlayInstances.insert(playInstanceId, RuntimeHost::State::TrackedPlayInstance{
                            state->activeRequest,
                            state->activeCommandId,
                            state->activeActorId,
                            playInstanceId,
                            false,
                            false,
                        });
                    }
                });
            core.player()->playInstanceDurable.connect(
                [dispGuard, receiver, state](const muzaiten::PlayInstanceId &playInstanceId, const QString &sessionId) {
                    if (!dispGuard) return;
                    auto it = state->trackedPlayInstances.find(playInstanceId);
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
                        sessionId,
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
                    deliverMilestone(receiver, std::move(milestone));
                });
            core.player()->playInstanceFirstAudible.connect(
                [dispGuard, receiver, state](const muzaiten::PlayInstanceId &playInstanceId) {
                    if (!dispGuard) return;
                    auto it = state->trackedPlayInstances.find(playInstanceId);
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
                    deliverMilestone(receiver, std::move(milestone));
                });
            core.player()->playInstanceSuperseded.connect(
                [dispGuard, receiver, state](const muzaiten::PlayInstanceId &playInstanceId,
                                             const muzaiten::PlayInstanceId &supersededByPlayInstanceId) {
                    if (!dispGuard) return;
                    auto it = state->trackedPlayInstances.find(playInstanceId);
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
                    deliverMilestone(receiver, std::move(milestone));
                });
            core.player()->playInstanceFailed.connect(
                [dispGuard, receiver, state](const muzaiten::PlayInstanceId &playInstanceId,
                                             const QString &errorCode, const QString &errorMessage) {
                    if (!dispGuard) return;
                    auto it = state->trackedPlayInstances.find(playInstanceId);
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
                    deliverMilestone(receiver, std::move(milestone));
                });
            QObject::connect(&core, &AppCore::notice, host, &RuntimeHost::notice, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::showWindowRequested, host, &RuntimeHost::showWindowRequested, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::releaseWindowRequested, host, &RuntimeHost::releaseWindowRequested, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::quitRequested, host, &RuntimeHost::quitRequested, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::backfillStatusChanged, host, &RuntimeHost::backfillStatusChanged, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::scrobbleDestinationDisabled, host, &RuntimeHost::scrobbleDestinationDisabled, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::featureIndexMaintenanceFinished, host, &RuntimeHost::featureIndexMaintenanceFinished, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::lastFmAuthenticationUrlReady, host, &RuntimeHost::lastFmAuthenticationUrlReady, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::lastFmAuthenticationSucceeded, host, &RuntimeHost::lastFmAuthenticationSucceeded, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::lastFmAuthenticationFailed, host, &RuntimeHost::lastFmAuthenticationFailed, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::scrobbleCredentialsChanged, host, &RuntimeHost::scrobbleCredentialsChanged, Qt::QueuedConnection);
            QObject::connect(&core, &AppCore::scrobbleRemovalChanged, host, &RuntimeHost::scrobbleRemovalChanged, Qt::QueuedConnection);
            state->nativeConns.push_back(core.listenBrainzHub()->tokenValidated.connectScoped(
                [receiver](const QString &id, quint64 requestId, const ScrobbleTestResult &result) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, id, requestId, result] {
                        if (receiver) emit receiver->scrobbleTokenValidated(id, requestId, result);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.listenBrainzHub()->backlogProcessed.connectScoped(
                [receiver](const QString &id, int sent, int skipped, int remaining) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, id, sent, skipped, remaining] {
                        if (receiver) emit receiver->scrobbleBacklogProcessed(id, sent, skipped, remaining);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.listenBrainzHub()->submissionFailed.connectScoped(
                [receiver](const QString &id, const QString &message) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, id, message] {
                        if (receiver) emit receiver->scrobbleSubmissionFailed(id, message);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.lastFmScrobbler()->backlogProcessed.connectScoped(
                [receiver](int sent, int skipped, int remaining) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, sent, skipped, remaining] {
                        if (receiver) emit receiver->scrobbleBacklogProcessed(
                            ScrobbleDestinationConfig::lastFmId(), sent, skipped, remaining);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.lastFmScrobbler()->submissionFailed.connectScoped(
                [receiver](const QString &message) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, message] {
                        if (receiver) emit receiver->scrobbleSubmissionFailed(
                            ScrobbleDestinationConfig::lastFmId(), message);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.extensionHost()->extensionsChanged.connectScoped([receiver] {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver] {
                    if (receiver) emit receiver->extensionsChanged();
                }, Qt::QueuedConnection);
            }));
            state->nativeConns.push_back(core.extensionHost()->serviceRoutingChanged.connectScoped(
                [receiver](std::shared_ptr<const ServiceRoutingTable> routing) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, routing = std::move(routing)] {
                        if (receiver) emit receiver->serviceRoutingChanged(routing);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.extensionHost()->catalogueUpdated.connectScoped(
                [receiver](const ExtensionCatalogue::Update &update) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, update] {
                        if (receiver) emit receiver->catalogueUpdated(update);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.extensionHost()->catalogueArtworkUpdated.connectScoped(
                [receiver](const ExtensionArtwork::RouteImage &update) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, update] {
                        if (receiver) emit receiver->catalogueArtworkUpdated(update);
                    }, Qt::QueuedConnection);
                }));
            state->nativeConns.push_back(core.extensionHost()->playbackArtworkReady.connectScoped(
                [receiver](const ExtensionArtwork::PlaybackImage &update) {
                    if (!receiver) return;
                    QMetaObject::invokeMethod(receiver, [receiver, update] {
                        if (receiver) emit receiver->playbackArtworkReady(update);
                    }, Qt::QueuedConnection);
                }));
            QObject::connect(core.scanService(), &ScanService::progress, host, &RuntimeHost::scanProgress, Qt::QueuedConnection);
            QObject::connect(core.scanService(), &ScanService::finished, host, &RuntimeHost::scanFinished, Qt::QueuedConnection);
            QObject::connect(core.scanService(), &ScanService::busyChanged, host, &RuntimeHost::scanBusyChanged, Qt::QueuedConnection);
            QObject::connect(core.scanService(), &ScanService::libraryChanged, host, &RuntimeHost::libraryChanged, Qt::QueuedConnection);
            QObject::connect(core.scanService(), &ScanService::playlistsChanged, host, &RuntimeHost::playlistsChanged, Qt::QueuedConnection);
            QObject::connect(core.scanService(), &ScanService::tracksCommitted, host, &RuntimeHost::tracksCommitted, Qt::QueuedConnection);
            QObject::connect(core.scanService(), &ScanService::tracksMarkedMissing, host, &RuntimeHost::tracksMarkedMissing, Qt::QueuedConnection);
            QObject::connect(core.importService(), &ImportService::mpdProgress, host, &RuntimeHost::importMpdProgress, Qt::QueuedConnection);
            QObject::connect(core.importService(), &ImportService::mpdFinished, host, &RuntimeHost::importMpdFinished, Qt::QueuedConnection);
            if (!pair) {
                QObject::connect(core.importService(), &ImportService::playlistsCreated, host, &RuntimeHost::importPlaylistsCreated, Qt::QueuedConnection);
                QObject::connect(core.importService(), &ImportService::playlistItemsAppended, host, &RuntimeHost::importPlaylistItemsAppended, Qt::QueuedConnection);
                QObject::connect(core.importService(), &ImportService::playlistFinished, host, &RuntimeHost::importPlaylistFinished, Qt::QueuedConnection);
                QObject::connect(core.importService(), &ImportService::dropFinished, host, &RuntimeHost::importDropFinished, Qt::QueuedConnection);
            }
            QObject::connect(core.ratingSyncService(), &RatingSyncService::ratingChanged, host, &RuntimeHost::ratingChanged, Qt::QueuedConnection);
            QObject::connect(core.ratingSyncService(), &RatingSyncService::queueChanged, host, &RuntimeHost::ratingQueueChanged, Qt::QueuedConnection);
            QObject::connect(core.ratingSyncService(), &RatingSyncService::progress, host, &RuntimeHost::ratingProgress, Qt::QueuedConnection);
            QObject::connect(core.ratingSyncService(), &RatingSyncService::finished, host, &RuntimeHost::ratingFinished, Qt::QueuedConnection);
            QObject::connect(core.ratingSyncService(), &RatingSyncService::albumRatingChanged, host, &RuntimeHost::albumRatingChanged, Qt::QueuedConnection);
            QObject::connect(core.analysisService(), &AnalysisService::statusChanged, host, &RuntimeHost::analysisStatusChanged, Qt::QueuedConnection);
            QObject::connect(core.analysisService(), &AnalysisService::finished, host, &RuntimeHost::analysisFinished, Qt::QueuedConnection);
            QObject::connect(core.analysisService(), &AnalysisService::semanticStatusFinished, host, &RuntimeHost::semanticStatusFinished, Qt::QueuedConnection);
            QObject::connect(core.analysisService(), &AnalysisService::semanticModelProgress, host, &RuntimeHost::semanticModelProgress, Qt::QueuedConnection);
            QObject::connect(core.analysisService(), &AnalysisService::semanticModelFinished, host, &RuntimeHost::semanticModelFinished, Qt::QueuedConnection);
            core.player()->trackUnresolvable.connect([receiver](const Track &track) {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver, track] {
                    if (receiver) emit receiver->playerEvent(QStringLiteral("unresolvable"), track, {});
                }, Qt::QueuedConnection);
            });
            core.player()->trackStartSkipped.connect([receiver](const Track &track, const QString &reason, QString code) {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver, track, reason, code = std::move(code)] {
                    if (receiver) emit receiver->playerEvent(QStringLiteral("skipped"), track, reason, code);
                }, Qt::QueuedConnection);
            });
            core.player()->stopAfterTriggered.connect([receiver] {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver] {
                    if (receiver) emit receiver->playerEvent(QStringLiteral("stop-after"), {}, {});
                }, Qt::QueuedConnection);
            });
            core.backend()->errorOccurred.connect([receiver](QString reason) {
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver, reason = std::move(reason)] {
                    if (receiver) emit receiver->playerEvent(QStringLiteral("error"), {}, reason);
                }, Qt::QueuedConnection);
            });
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
                generation.features(false), generation.artwork(false), core.storageWarnings(),
                core.ratingSyncService()->isolated(),
                pair ? std::make_shared<const CorePath>(pair->corePath()) : nullptr, core.m_selectedHistory, core.m_deliveryPath,
                core.extensionHost()->serviceRouting(), activeGeneration};
            QMetaObject::invokeMethod(host, [receiver, environment = std::move(environment)] {
                if (receiver) emit receiver->environmentReady(environment);
            }, Qt::QueuedConnection);
            publisher->publish();
            const auto ready = [receiver, state, pair](CoreResult<void> opened) {
                if (opened) {
                    if (pair) StartupTiming::mark("storage_ready");
                    state->waitingForCatalogue = false;
                    if (!state->stopping && state->core && state->core->m_coreScanStore) {
                        auto &runtime = *state->core;
                        runtime.m_coreScanStore->refreshPendingCount();
                        runtime.m_recoveryFolder = new RecoveryFolder(*runtime.m_catalogueOwner, runtime.stores().profile(), &runtime);
                        runtime.updateRecoveryBulkActivity();
                        if (receiver)
                            QObject::connect(runtime.m_recoveryFolder, &RecoveryFolder::changed, receiver,
                                &RuntimeHost::recoveryFolderChanged, Qt::QueuedConnection);
                        runtime.m_selectedSessionStarted = true;
                        runtime.m_extensions->startReportStorage();
                        runtime.sweepOrphanScrobbleTokens();
                        runtime.recoverScrobbleDelivery();
                        state->core->recoverSelectedSessionListens();
                        state->core->reconfigureScrobblers();
                        QTimer::singleShot(20000, state->core.data(), &AppCore::maybeAutoResumeListenBrainzBackfill);
                        StartupTiming::mark("recovery_ready");
                        state->core->restoreQueueSession();
                        if (!state->core->publishExternalControls() && state->core->isHeadlessRuntime()) {
                            const QString err = state->core->ipc()
                                ? state->core->ipc()->lastError()
                                : QStringLiteral("IPC socket unavailable");
                            const StartupStorage::Report report{{{QStringLiteral("ipc"),
                                IpcSocket::serverPath(AppPaths::stateDir(state->core->stores().profile(), false)),
                                err, true}}, QStringLiteral("initialize")};
                            if (receiver) {
                                QMetaObject::invokeMethod(receiver, [receiver, report] {
                                    if (!receiver || receiver->m_stopping) return;
                                    emit receiver->startupFailed(report);
                                }, Qt::QueuedConnection);
                            }
                            return;
                        }
                        const QPointer<AppCore> coreGuard(state->core.data());
                        const auto scheduleStartupJob = [state, coreGuard](int delayMs, auto &&job) {
                            QTimer::singleShot(delayMs, state->core.data(),
                                [state, coreGuard, job = std::forward<decltype(job)>(job)]() mutable {
                                    if (!state || state->stopping || !coreGuard) return;
                                    job(*coreGuard);
                                });
                        };
                        scheduleStartupJob(250, [](AppCore &c) { c.ratingSyncService()->startCoreRatingWorker(); });
                        scheduleStartupJob(750, [state, coreGuard](AppCore &c) {
                            auto afterBindings = [state, coreGuard] {
                                if (!state || state->stopping || !coreGuard) return;
                                QTimer::singleShot(500, coreGuard.data(), [state, coreGuard] {
                                    if (!state || state->stopping || !coreGuard) return;
                                    coreGuard->scanService()->pumpMetadataFill();
                                });
                                QTimer::singleShot(1500, coreGuard.data(), [state, coreGuard] {
                                    if (!state || state->stopping || !coreGuard) return;
                                    coreGuard->scheduleLegacyIdentityReconciliation();
                                });
                                QTimer::singleShot(2500, coreGuard.data(), [state, coreGuard] {
                                    if (!state || state->stopping || !coreGuard) return;
                                    coreGuard->scheduleFeaturesProjectionMaintenance();
                                });
                                coreGuard->scheduleFileSummaryBackfill();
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
                if (!receiver) return;
                QMetaObject::invokeMethod(receiver, [receiver, pair, opened = std::move(opened)] {
                    if (!receiver || receiver->m_stopping) return;
                    if (!opened) {
                        const StartupStorage::Report report{{catalogueIssue(opened.error(), pair.get())},
                            QStringLiteral("initialize")};
                        emit receiver->startupFailed(report);
                        return;
                    }
                    receiver->m_ready = true;
                    StartupTiming::mark("runtime_ready");
                    emit receiver->ready();
                }, Qt::QueuedConnection);
            };
            if (pair) {
                auto owner = std::make_unique<DomainCoordinator>(*pair, DomainOpen::ExistingPair, ready);
                owner->observeCatalogueChanges(core.aliveToken(), [&core, receiver] {
                    core.notifyCoreCatalogueChanged();
                    if (receiver) QMetaObject::invokeMethod(receiver, [receiver] {
                        if (receiver) emit receiver->localCatalogueChanged();
                    }, Qt::QueuedConnection);
                });
                owner->observeRatingChanges(core.aliveToken(), [&core, receiver] {
                    core.notifyCoreRatingsChanged();
                    if (receiver) QMetaObject::invokeMethod(receiver, [receiver] {
                        if (receiver) emit receiver->coreRatingsChanged();
                    }, Qt::QueuedConnection);
                });
                owner->observePlaylistChanges(core.aliveToken(), [&core, receiver, session = core.queueSession()] {
                    if (session) session->bumpPlaylistRevision();
                    else core.notifyCorePlaylistsChanged();
                    if (receiver) QMetaObject::invokeMethod(receiver, [receiver] {
                        if (receiver) emit receiver->playlistsChanged();
                    }, Qt::QueuedConnection);
                });
                auto *ownerPtr = owner.get();
                core.m_catalogueOwner = std::move(owner);
                core.onCoreCatalogueBound();
                core.queueSession()->bindCore(*ownerPtr);
                QObject::connect(core.queueSession(), &QueueSession::snapshotsChanged, host, [receiver, state, session = core.queueSession()] {
                    if (state->stopping) return;
                    const auto snapshots = session->loadQueueSnapshotsRoot();
                    QMetaObject::invokeMethod(receiver, [receiver, snapshots] {
                        if (receiver) emit receiver->queueSnapshotsChanged(snapshots);
                    }, Qt::QueuedConnection);
                }, Qt::DirectConnection);
                core.importService()->bindCore(*ownerPtr);
                core.ratingSyncService()->bindCoreOwner(*ownerPtr);
                core.extensionHost()->bindCatalogueOwner(*ownerPtr);
                core.m_coreScanStore->bind(*ownerPtr);
            } else {
                ready({});
            }
        } catch (const StartupStorage::Failure &failure) {
            QMetaObject::invokeMethod(receiver, [receiver, report = failure.report] {
                if (receiver) emit receiver->startupFailed(report);
            }, Qt::QueuedConnection);
        } catch (const std::exception &) {
            const StartupStorage::Report report{{{QStringLiteral("runtime"), {},
                QStringLiteral("Runtime initialization failed"), true}}, QStringLiteral("initialize")};
            QMetaObject::invokeMethod(receiver, [receiver, report] {
                if (receiver) emit receiver->startupFailed(report);
            }, Qt::QueuedConnection);
        } catch (...) {
            const StartupStorage::Report report{{{QStringLiteral("runtime"), {},
                QStringLiteral("Runtime initialization failed"), true}}, QStringLiteral("initialize")};
            QMetaObject::invokeMethod(receiver, [receiver, report] {
                if (receiver) emit receiver->startupFailed(report);
            }, Qt::QueuedConnection);
        }
    };
    QMetaObject::invokeMethod(dispatcher, [state, dispatcher, awaitGStreamer, construct] {
        StartupTiming::mark("runtime_start");
        if (state->stopping || !dispatcher) return;
        if (!awaitGStreamer || GStreamerInit::isReady()) return construct();
        // The services need an initialized GStreamer. Waiting for it on the
        // event loop instead of inside their construction lets a quit that
        // arrives during a slow registry scan stop the runtime at once.
        StartupTiming::mark("runtime_gst_wait");
        GStreamerInit::whenReady(dispatcher, [construct] {
            StartupTiming::mark("runtime_gst_ready");
            construct();
        });
    }, Qt::QueuedConnection);
    if (m_thread != nullptr) m_thread->start();
}

void RuntimeHost::enqueue(Async::RequestId request, CoreCommand command)
{
    const QPointer<RuntimeHost> receiver(this);
    const auto state = m_state;
    if (m_stopping) {
        deliverCommand(receiver, {request, 0, Async::Status::Canceled,
            {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}});
        return;
    }
    if (!m_dispatcher) {
        QMetaObject::invokeMethod(this, [receiver, request] {
            deliverCommand(receiver, {request, 0, Async::Status::Canceled,
                {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}});
        }, Qt::QueuedConnection);
        return;
    }
    QMetaObject::invokeMethod(m_dispatcher, [state, receiver, request, command = std::move(command)] {
        if (state->stopping || state->waitingForCatalogue || !state->core || !state->publisher) {
            deliverCommand(receiver, {request, 0, Async::Status::Canceled,
                {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}});
            return;
        }
        try {
            const quint64 effectiveCommandId = command.envelope.commandId != 0
                ? command.envelope.commandId
                : request;
            auto outcome = RuntimeHost::executeCommandWithMilestones(*state->core, *state->publisher, *state, request, command);
            deliverCommand(receiver, outcome.reply);
            if (outcome.reply.status == Async::Status::Ok && !outcome.reply.deduplicated) {
                deliverMilestone(receiver, CommandMilestone{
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
                    deliverMilestone(receiver, std::move(milestone));
                }
            } else if (outcome.reply.status == Async::Status::Failed && !outcome.reply.deduplicated) {
                deliverMilestone(receiver, CommandMilestone{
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
            deliverCommand(receiver, {request, state->publisher->queueRevision(), Async::Status::Failed,
                {QStringLiteral("command_failed"), QStringLiteral("The runtime command failed")}});
        }
    }, Qt::QueuedConnection);
}

void RuntimeHost::enqueuePlaylist(QObject *context, std::string id, muzaiten::domain::PlaylistCommand command,
    std::function<void(QString, QStringList, QString)> done)
{
    using namespace muzaiten::domain;
    const QPointer<QObject> receiver(context);
    const auto finish = [receiver, done = std::move(done)](CoreResult<CoreCommandOutcome> result) {
        if (!receiver || !done) return;
        QMetaObject::invokeMethod(receiver, [receiver, done, result = std::move(result)] {
            if (!receiver) return;
            if (!result) {
                done({}, {}, QString::fromStdString(result.error().detail));
                return;
            }
            QStringList occurrences;
            for (const auto &occurrence : result->occurrenceIds) occurrences.push_back(QString::fromStdString(occurrence));
            done(QString::fromStdString(result->playlistId.value_or("")), std::move(occurrences), {});
        }, Qt::QueuedConnection);
    };
    const auto unavailable = std::unexpected(CoreError{CoreErrorCode::Unopened, "Core playlist store is unavailable"});
    if (m_stopping || !m_dispatcher) {
        finish(unavailable);
        return;
    }
    const auto state = m_state;
    QMetaObject::invokeMethod(m_dispatcher, [state, id = std::move(id), command = std::move(command), finish, unavailable]() mutable {
        if (state->stopping || state->waitingForCatalogue || !state->core || !state->core->m_catalogueOwner) {
            finish(unavailable);
            return;
        }
        auto *owner = state->core->m_catalogueOwner.get();
        const auto admitted = owner->submit(owner->aliveToken(), muzaiten::domain::CoreCommand{std::move(id), std::move(command), {}}, finish);
        if (!admitted) finish(std::unexpected(admitted.error()));
    }, Qt::QueuedConnection);
}

void RuntimeHost::enqueueWork(Async::RequestId request, QObject *context,
    std::function<QJsonObject(AppCore &)> work, std::function<void(Async::Result<QJsonObject>)> done)
{
    const QPointer<QObject> receiver(context);
    const auto state = m_state;
    const auto finish = [receiver, done = std::move(done)](Async::Result<QJsonObject> result) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [receiver, done, result = std::move(result)]() mutable {
            if (receiver && done) done(std::move(result));
        }, Qt::QueuedConnection);
    };
    if (m_stopping) {
        finish({request, 0, Async::Status::Canceled, {},
            {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}});
        return;
    }
    if (!m_dispatcher) {
        finish({request, 0, Async::Status::Canceled, {},
            {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}});
        return;
    }
    QMetaObject::invokeMethod(m_dispatcher, [state, receiver, request, work = std::move(work), finish] {
        if (state->stopping || state->waitingForCatalogue || !state->core || !state->publisher) {
            finish({request, 0, Async::Status::Canceled, {},
                {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable")}});
            return;
        }
        Async::Result<QJsonObject> result;
        result.request = request;
        result.revision = state->publisher->queueRevision();
        try {
            result.value = work(*state->core);
            result.status = Async::Status::Ok;
            state->publisher->publish();
        } catch (...) {
            result.error = {QStringLiteral("request_failed"), QStringLiteral("The runtime request failed")};
        }
        finish(std::move(result));
    }, Qt::QueuedConnection);
}

void RuntimeHost::enqueueReadPair(
    QObject *context,
    std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                     const std::function<bool()> &)> scan,
    std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done)
{
    using namespace muzaiten::domain;
    const QPointer<QObject> receiver(context ? context : this);
    const auto finish = [receiver, done = std::move(done)](Async::Result<PairedCut> result) {
        if (!receiver || !done) return;
        QMetaObject::invokeMethod(receiver, [receiver, done, result = std::move(result)]() mutable {
            if (receiver && done) done(std::move(result));
        }, Qt::QueuedConnection);
    };
    if (m_stopping || !m_dispatcher) {
        finish({0, 0, Async::Status::Canceled, std::nullopt,
                {QStringLiteral("runtime_unavailable"), QStringLiteral("Runtime is unavailable"),
                 Async::ErrorKind::Cancelled}});
        return;
    }
    const auto state = m_state;
    QMetaObject::invokeMethod(m_dispatcher, [state, scan = std::move(scan), finish]() mutable {
        if (state->stopping || state->waitingForCatalogue || !state->core || !state->core->m_catalogueOwner) {
            finish({0, 0, Async::Status::Failed, std::nullopt,
                    {QStringLiteral("catalogue_unavailable"), QStringLiteral("Domain coordinator is unavailable"),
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
                            {cut.error().code == CoreErrorCode::Busy ? QStringLiteral("busy")
                                                                     : QStringLiteral("read_pair_failed"),
                             QString::fromStdString(cut.error().detail), kind}});
                }
            });
        if (!admitted) {
            const auto kind = admitted.error().code == CoreErrorCode::Busy
                ? Async::ErrorKind::Busy
                : Async::ErrorKind::None;
            finish({0, 0, Async::Status::Failed, std::nullopt,
                    {admitted.error().code == CoreErrorCode::Busy ? QStringLiteral("busy")
                                                                  : QStringLiteral("read_pair_refused"),
                     QString::fromStdString(admitted.error().detail), kind}});
        }
    }, Qt::QueuedConnection);
}

void RuntimeHost::shutdown(std::chrono::milliseconds budget)
{
    if (m_stopping) return;
    m_stopping = true;
    m_ready = false;
    const auto state = m_state;
    const QPointer<RuntimeHost> receiver(this);
    const QPointer<QObject> dispatcher = m_dispatcher;
    const QPointer<QThread> thread(m_thread);
    if (!dispatcher) {
        m_drained = true;
        if (!state->reported.exchange(true)) QMetaObject::invokeMethod(this, [receiver] {
            if (receiver) emit receiver->stopped(true);
        }, Qt::QueuedConnection);
        return;
    }
    if (thread) {
        connect(thread, &QObject::destroyed, this, [receiver, state] {
            if (!receiver) return;
            receiver->m_drained = true;
            if (!state->reported.exchange(true))
                emit receiver->stopped(state->clean && !receiver->m_shutdownDeadlineExceeded);
        });
    }
    QMetaObject::invokeMethod(dispatcher, [receiver, state, dispatcher, thread, budget] {
        // Items already in the dispatcher queue run before this one and must
        // not be mistaken for commands arriving after the shutdown request.
        state->stopping = true;
        delete state->publisher.data();
        if (state->waitingForCatalogue && state->core && state->core->m_catalogueOwner)
            state->core->m_catalogueOwner->close({});
        const auto finish = [receiver, state, dispatcher, thread](bool clean) {
            state->nativeConns.clear();
            if (state->core) {
                state->core->completeShutdownReplies(clean);
                delete state->core.data();
                state->core = nullptr;
            }
            state->clean = clean;
            if (thread) thread->quit();
            else {
                if (dispatcher) dispatcher->deleteLater();
                if (receiver) QMetaObject::invokeMethod(receiver, [receiver, state] {
                    if (!receiver) return;
                    receiver->m_drained = true;
                    if (!state->reported.exchange(true))
                        emit receiver->stopped(state->clean && !receiver->m_shutdownDeadlineExceeded);
                }, Qt::QueuedConnection);
            }
        };
        const auto stopOwner = [state, finish](bool clean) {
            if (state->core && state->core->m_catalogueOwner)
                state->core->m_catalogueOwner->close([finish, clean] { finish(clean); });
            else finish(clean);
        };
        if (state->core) state->core->beginShutdown(stopOwner, budget);
        else stopOwner(true);
    }, Qt::QueuedConnection);
    const qint64 timeout = std::max<qint64>(0, budget.count());
    QTimer::singleShot(std::chrono::milliseconds(timeout), this, [receiver] {
        if (!receiver || receiver->m_drained) return;
        receiver->m_shutdownDeadlineExceeded = true;
        StartupTiming::mark("runtime_shutdown_deadline", false);
    });
}
