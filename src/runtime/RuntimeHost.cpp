#include "core/ThreadJoin.h"
#include "runtime/RuntimeHost.h"
#include "core/StartupTiming.h"

#include "app/AppCore.h"
#include "app/RecoveryFolder.h"
#include "db/Database.h"
#include "db/SettingsStore.h"
#include "domain/DomainCoordinator.h"
#include "extensions/ExtensionHost.h"
#include "playback/GStreamerInit.h"
#include "scrobble/LastFmScrobbler.h"
#include "scrobble/ListenBrainzHub.h"
#include "runtime/CoreClient.h"
#include "runtime/OutputController.h"
#include "runtime/PlaybackStateKeeper.h"
#include "runtime/QueueSession.h"
#include "runtime/SnapshotPublisher.h"
#include "scanner/CoreScanStore.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QThread>
#include <QTimer>
#include <atomic>
#include <algorithm>
#include <exception>

struct RuntimeHost::State {
    QPointer<AppCore> core;
    QPointer<SnapshotPublisher> publisher;
    std::atomic<bool> stopping = false;
    bool waitingForCatalogue = false;
    std::atomic<bool> clean = false;
    std::atomic<bool> reported = false;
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

CommandReply executeCommand(AppCore &core, SnapshotPublisher &publisher,
                            Async::RequestId request, const CoreCommand &command)
{
    CommandReply result{request, publisher.queueRevision(), Async::Status::Ok, {}};
    auto *player = core.player();
    auto *output = core.outputController();
    using Kind = CoreCommand::Kind;
    if (command.kind == Kind::PlayAt && !publisher.accepts(command.row)) {
        result.status = Async::Status::Superseded;
    }
    if ((command.kind == Kind::MoveRows || command.kind == Kind::RemoveRows)
        && !publisher.accepts(command.rows, command.row.queueRevision)) {
        result.status = Async::Status::Superseded;
    }
    if (result.status != Async::Status::Ok) {
        result.error = {QStringLiteral("queue_changed"), QStringLiteral("The queue changed before the command was applied")};
        return result;
    }
    QVector<int> rows;
    for (const auto &row : command.rows) rows.append(row.row);
    if (command.kind == Kind::MoveRows && (command.destination < 0 || command.destination > player->queue().size())) {
        result.status = Async::Status::Failed;
        result.error = {QStringLiteral("invalid_destination"), QStringLiteral("Queue destination is outside the queue")};
        return result;
    }
    // A queued output resume must never override a later explicit transport
    // edit. Queue-only edits leave the current track in place, and the resumed
    // row is checked against the queue when the resume runs.
    switch (command.kind) {
    case Kind::Stop:
    case Kind::Next: case Kind::Previous: case Kind::Seek: case Kind::SeekRelative:
    case Kind::PlayAt: case Kind::AppendAndPlay: case Kind::ClearAll: case Kind::ResetQueue:
    case Kind::ReplaceAndPlay:
        output->invalidatePendingTransport();
        core.playbackStateKeeper()->invalidateResume();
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
        player->playAt(command.row.row, command.notifyScrobbler, command.startPaused,
                       command.explicitJump, command.userInitiated); break;
    case Kind::AppendAndPlay:
        if (!command.tracks.isEmpty()) {
            auto tracks = command.tracks;
            core.hydrateExtensionTracks(tracks);
            player->appendAndPlay(tracks.first());
            core.scheduleExtensionQueueBackfill();
        }
        break;
    case Kind::PlayTracksNext:
    case Kind::AppendTracks: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        if (command.kind == Kind::PlayTracksNext) player->playTracksNext(tracks);
        else player->appendTracks(tracks);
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
        player->insertTracksAt(command.destination, tracks);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::MoveRows: player->moveRows(rows, command.destination); break;
    case Kind::RemoveRows: core.recordUserQueueRemovals(rows); player->removeRows(rows); break;
    case Kind::DeduplicateQueue: {
        const int removed = player->deduplicateQueue();
        emit core.notice(removed > 0
            ? (removed == 1 ? QStringLiteral("Removed 1 duplicate track from queue")
                            : QStringLiteral("Removed %1 duplicate tracks from queue").arg(removed))
            : QStringLiteral("No duplicate tracks in queue"), 3000);
        break;
    }
    case Kind::UndoQueueEdit:
    case Kind::RedoQueueEdit: {
        if (command.kind == Kind::UndoQueueEdit) {
            if (player->undoQueueEdit()) emit core.notice(QStringLiteral("Undid queue edit"), 2500);
        } else if (player->redoQueueEdit()) {
            emit core.notice(QStringLiteral("Redid queue edit"), 2500);
        }
        break;
    }
    case Kind::ClearKeepingCurrent: player->clearKeepingCurrent(); break;
    case Kind::ClearAll: player->clearAll(); break;
    case Kind::CollapsePlayNext: player->collapsePlayNext(); break;
    case Kind::ResetQueue: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->resetQueue(tracks, command.index, command.boundary);
        core.scheduleExtensionQueueBackfill();
        break;
    }
    case Kind::ReplaceAndPlay: {
        auto tracks = command.tracks;
        core.hydrateExtensionTracks(tracks);
        player->resetQueue(tracks, command.index);
        if (command.index >= 0 && command.index < player->queue().size())
            player->playAt(command.index, command.notifyScrobbler, command.startPaused,
                           command.explicitJump, command.userInitiated);
        core.scheduleExtensionQueueBackfill();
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
    case Kind::ResolveDsdTakeover: output->resolveDsdTakeover(static_cast<quint64>(command.number), command.flag); break;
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
        if (!publisher.accepts(command.row)) result.status = Async::Status::Superseded;
        else if (!core.refreshRadioPicksBelow(command.row.row)) result.status = Async::Status::Failed;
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
    result.revision = publisher.queueRevision();
    return result;
}
}

RuntimeHost::RuntimeHost(QObject *parent) : RuntimeHost(Mode::Threaded, {}, parent) {}
RuntimeHost::RuntimeHost(Mode mode, BackendFactory factory, QObject *parent)
    : QObject(parent), m_state(std::make_shared<State>()), m_mode(mode), m_backendFactory(std::move(factory))
{
    qRegisterMetaType<std::shared_ptr<const ServiceRoutingTable>>("std::shared_ptr<const ServiceRoutingTable>");
    // The production runtime plays through GStreamer. Its initialization
    // overlaps the window's construction and never blocks the runtime thread.
    if (m_mode == Mode::Threaded && !m_backendFactory) GStreamerInit::begin();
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
    const bool awaitGStreamer = m_mode == Mode::Threaded && !factory;
    const auto construct = [receiver, state, dispatcher, factory, generation, demo, pair = std::move(pair)] {
        if (state->stopping || !dispatcher) return;
        try {
            state->waitingForCatalogue = bool(pair);
            state->core = new AppCore(generation, factory ? factory() : nullptr, dispatcher,
                pair ? &*pair : nullptr, demo);
            auto &core = *state->core;
            StartupTiming::mark("runtime_services_constructed");
            state->publisher = new SnapshotPublisher(core, dispatcher);
            auto *publisher = state->publisher.data();
            auto *host = receiver.data();
            if (!host) return;
            QObject::connect(publisher, &SnapshotPublisher::snapshotChanged, host, &RuntimeHost::snapshotChanged, Qt::QueuedConnection);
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
            QObject::connect(core.listenBrainzHub(), &ListenBrainzHub::tokenValidated, host, &RuntimeHost::scrobbleTokenValidated, Qt::QueuedConnection);
            QObject::connect(core.listenBrainzHub(), &ListenBrainzHub::backlogProcessed, host, &RuntimeHost::scrobbleBacklogProcessed, Qt::QueuedConnection);
            QObject::connect(core.listenBrainzHub(), &ListenBrainzHub::submissionFailed, host, &RuntimeHost::scrobbleSubmissionFailed, Qt::QueuedConnection);
            QObject::connect(core.lastFmScrobbler(), &LastFmScrobbler::backlogProcessed, host,
                [receiver](int sent, int skipped, int remaining) {
                    if (receiver) emit receiver->scrobbleBacklogProcessed(ScrobbleDestinationConfig::lastFmId(), sent, skipped, remaining);
                }, Qt::QueuedConnection);
            QObject::connect(core.lastFmScrobbler(), &LastFmScrobbler::submissionFailed, host,
                [receiver](const QString &message) {
                    if (receiver) emit receiver->scrobbleSubmissionFailed(ScrobbleDestinationConfig::lastFmId(), message);
                }, Qt::QueuedConnection);
            QObject::connect(core.extensionHost(), &ExtensionHost::extensionsChanged, host, &RuntimeHost::extensionsChanged, Qt::QueuedConnection);
            QObject::connect(core.extensionHost(), &ExtensionHost::serviceRoutingChanged, host, &RuntimeHost::serviceRoutingChanged, Qt::QueuedConnection);
            QObject::connect(core.extensionHost(), &ExtensionHost::catalogueUpdated, host, &RuntimeHost::catalogueUpdated, Qt::QueuedConnection);
            QObject::connect(core.extensionHost(), &ExtensionHost::catalogueArtworkUpdated, host,
                             &RuntimeHost::catalogueArtworkUpdated, Qt::QueuedConnection);
            QObject::connect(core.extensionHost(), &ExtensionHost::playbackArtworkReady, host,
                             &RuntimeHost::playbackArtworkReady, Qt::QueuedConnection);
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
            QObject::connect(core.player(), &PlayerCore::trackUnresolvable, host, [receiver](Track track) {
                if (receiver) emit receiver->playerEvent(QStringLiteral("unresolvable"), track, {});
            }, Qt::QueuedConnection);
            QObject::connect(core.player(), &PlayerCore::trackStartSkipped, host, [receiver](Track track, QString reason, QString code) {
                if (receiver) emit receiver->playerEvent(QStringLiteral("skipped"), track, reason, code);
            }, Qt::QueuedConnection);
            QObject::connect(core.player(), &PlayerCore::stopAfterTriggered, host, [receiver] {
                if (receiver) emit receiver->playerEvent(QStringLiteral("stop-after"), {}, {});
            }, Qt::QueuedConnection);
            QObject::connect(core.backend(), &PlaybackBackend::errorOccurred, host, [receiver](QString reason) {
                if (receiver) emit receiver->playerEvent(QStringLiteral("error"), {}, reason);
            }, Qt::QueuedConnection);
            RetainedLastFmApplicationConfig retainedLastFm;
            if (core.m_deliveryPath.legacyBridge && core.m_selectedHistory) {
                retainedLastFm.apiKey = core.m_retainedScrobbles.value(QStringLiteral("lastfm.apiKey")).trimmed();
                retainedLastFm.sharedSecret = core.m_retainedScrobbles.value(QStringLiteral("lastfm.sharedSecret")).trimmed();
            }
            RuntimeEnvironment environment{core.settings()->mirror(), core.database()->settingsMirror(),
                core.scrobbleSettings().settingsMirror(), std::move(retainedLastFm),
                generation.library(false), pair ? StoreFile{} : generation.playlists(false), core.legacyHistoryFile(), generation.settings(false),
                generation.features(false), generation.artwork(false), core.storageWarnings(),
                core.ratingSyncService()->isolated(),
                pair ? std::make_shared<const CorePath>(pair->corePath()) : nullptr, core.m_selectedHistory, core.m_deliveryPath,
                core.extensionHost()->serviceRouting()};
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
                        state->core->publishExternalControls();
                        const QPointer<AppCore> coreGuard(state->core.data());
                        const auto scheduleStartupJob = [state, coreGuard](int delayMs, auto &&job) {
                            QTimer::singleShot(delayMs, state->core.data(),
                                [state, coreGuard, job = std::forward<decltype(job)>(job)]() mutable {
                                    if (!state || state->stopping || !coreGuard) return;
                                    job(*coreGuard);
                                });
                        };
                        scheduleStartupJob(250, [](AppCore &c) { c.ratingSyncService()->startCoreRatingWorker(); });
                        scheduleStartupJob(750, [](AppCore &c) {
                            if (c.m_coreScanStore) c.m_coreScanStore->settleBindings(0, true, [] {});
                        });
                        scheduleStartupJob(1500, [](AppCore &c) { c.scanService()->pumpMetadataFill(); });
                        scheduleStartupJob(2500, [](AppCore &c) { c.scheduleLegacyIdentityReconciliation(); });
                        scheduleStartupJob(3500, [](AppCore &c) { c.scheduleFeaturesProjectionMaintenance(); });
                        state->core->scheduleFileSummaryBackfill();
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
                auto *owner = new DomainCoordinator(*pair, DomainOpen::ExistingPair, ready);
                owner->setParent(&core);
                owner->observeCatalogueChanges(&core, [receiver] {
                    if (receiver) QMetaObject::invokeMethod(receiver, [receiver] {
                        if (receiver) emit receiver->localCatalogueChanged();
                    }, Qt::QueuedConnection);
                });
                owner->observeRatingChanges(&core, [receiver] {
                    if (receiver) QMetaObject::invokeMethod(receiver, [receiver] {
                        if (receiver) emit receiver->coreRatingsChanged();
                    }, Qt::QueuedConnection);
                });
                owner->observePlaylistChanges(&core, [receiver] {
                    if (receiver) QMetaObject::invokeMethod(receiver, [receiver] {
                        if (receiver) emit receiver->playlistsChanged();
                    }, Qt::QueuedConnection);
                });
                core.m_catalogueOwner = owner;
                core.queueSession()->bindCore(*owner);
                QObject::connect(core.queueSession(), &QueueSession::snapshotsChanged, host, [receiver, state, session = core.queueSession()] {
                    if (state->stopping) return;
                    const auto snapshots = session->loadQueueSnapshotsRoot();
                    QMetaObject::invokeMethod(receiver, [receiver, snapshots] {
                        if (receiver) emit receiver->queueSnapshotsChanged(snapshots);
                    }, Qt::QueuedConnection);
                }, Qt::DirectConnection);
                core.importService()->bindCore(*owner);
                core.ratingSyncService()->bindCoreOwner(*owner);
                core.extensionHost()->bindCatalogueOwner(*owner);
                core.m_coreScanStore->bind(*owner);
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
            deliverCommand(receiver, executeCommand(*state->core, *state->publisher, request, command));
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
        auto *owner = state->core->m_catalogueOwner.data();
        const auto admitted = owner->submit(owner, muzaiten::domain::CoreCommand{std::move(id), std::move(command), {}}, finish);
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
            if (state->core) { delete state->core.data(); state->core = nullptr; }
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
