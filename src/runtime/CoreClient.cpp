#include "domain/PortableMatch.h"
#include "ipc/PortableReply.h"
#include "runtime/CoreClient.h"

#include "domain/DomainCommands.h"
#include "extensions/ExtensionHost.h"

#include "app/AppCore.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "native/Crypto.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LibraryWriter.h"
#include "runtime/OutputController.h"
#include "runtime/QueueSession.h"
#include "scrobble/LastFmCredentials.h"
#include <QMetaObject>
#include <algorithm>

BackendClient::BackendClient(CoreClient &client) : QObject(&client), m_client(client) {}
PlayerClient::PlayerClient(CoreClient &client) : QObject(&client), m_client(client) {}

PlaybackBackend::State BackendClient::state() const { return m_client.snapshot().state; }
bool BackendClient::hasSource() const { return m_client.snapshot().hasSource; }
qint64 BackendClient::position() const { return m_client.snapshot().positionMs; }
qint64 BackendClient::duration() const { return m_client.snapshot().durationMs; }
OutputStatus BackendClient::outputStatus() const { return m_client.snapshot().output; }
PlaybackBackend::DsdSupport BackendClient::dsdSupport() const { return m_client.snapshot().dsdSupport; }
bool BackendClient::supportsSharedEndpoint() const { return m_client.snapshot().supportsSharedEndpoint; }
void BackendClient::pause() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Pause}); }
void BackendClient::resume() { m_client.player()->play(); }
void BackendClient::stop() { m_client.player()->stop(); }
void BackendClient::seek(qint64 position) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Seek, .number = position}); }
void BackendClient::setVolume(double volume) { m_client.player()->setVolume(volume); }
void BackendClient::setProfile(const PlaybackProfile &profile)
{
    CoreCommand command{.kind = CoreCommand::Kind::ApplyPlaybackProfile};
    command.profile = profile; m_client.post(std::move(command));
}
Async::RequestId BackendClient::sharedEndpoints(const QString &sink, QObject *context,
    std::function<void(Async::Result<QVector<OutputEndpoint>>)> done)
{
    return m_client.queryValue(context, [sink](AppCore &core) { return core.backend()->sharedEndpoints(sink); },
                               std::move(done));
}

BackendClient *PlayerClient::backend() const { return m_client.backend(); }
const QVector<Track> &PlayerClient::queue() const { return m_client.snapshot().queue.tracks; }
int PlayerClient::queueIndex() const { return m_client.snapshot().queue.currentIndex; }
int PlayerClient::playNextInsertIndex() const { return m_client.snapshot().queue.playNextInsertIndex; }
QString PlayerClient::currentOccurrenceId() const { return m_client.snapshot().queue.currentOccurrenceId; }
QString PlayerClient::playNextBoundaryOccurrenceId() const { return m_client.snapshot().queue.playNextBoundaryOccurrenceId; }
muzaiten::PlayInstanceId PlayerClient::playInstanceId() const { return m_client.snapshot().playInstanceId; }
muzaiten::PlayInstanceState PlayerClient::playInstanceState() const { return m_client.snapshot().playInstanceState; }
muzaiten::TimebaseSnapshot PlayerClient::timebase() const { return m_client.snapshot().timebase; }
std::optional<muzaiten::RuntimePrompt> PlayerClient::activePrompt() const { return m_client.snapshot().activePrompt; }
Async::Revision PlayerClient::playlistRevision() const { return m_client.snapshot().queue.playlistRevision; }
Async::Revision PlayerClient::playlistDiffRevision() const { return m_client.snapshot().queue.playlistDiffRevision; }
const Track &PlayerClient::currentTrack() const { return m_client.snapshot().currentTrack; }
double PlayerClient::volume() const { return m_client.snapshot().volume; }
RepeatMode PlayerClient::repeatMode() const { return m_client.snapshot().repeatMode; }
ShuffleMode PlayerClient::shuffleMode() const { return m_client.snapshot().shuffleMode; }
int PlayerClient::libraryShufflePercent() const { return m_client.snapshot().libraryShufflePercent; }
int PlayerClient::radioShufflePercent() const { return m_client.snapshot().radioShufflePercent; }
bool PlayerClient::radioActive() const { return m_client.snapshot().radioActive; }
PlayerCore::StopAfterStatus PlayerClient::stopAfterStatus() const { return m_client.snapshot().stopAfter; }
std::optional<PlayerCore::DsdTakeoverRequest> PlayerClient::pendingDsdTakeoverRequest() const
{ return m_client.snapshot().pendingDsdTakeover; }
RowRef PlayerClient::rowRef(int row) const
{
    const auto &queue = m_client.snapshot().queue;
    if (row < 0 || row >= queue.tracks.size()) return {queue.revision, row, {}, {}, m_client.environment().storeGeneration};
    const auto &track = queue.tracks.at(row);
    return {queue.revision, row, track.path, track.queueOccurrenceId, m_client.environment().storeGeneration};
}
void PlayerClient::playAt(int row, bool notify, bool paused, bool jump, bool user)
{ playAt(rowRef(row), notify, paused, jump, user); }
Async::RequestId PlayerClient::playAt(RowRef row, bool notify, bool paused, bool jump, bool user)
{
    CoreCommand command{.kind = CoreCommand::Kind::PlayAt, .row = std::move(row)};
    command.notifyScrobbler = notify; command.startPaused = paused;
    command.explicitJump = jump; command.userInitiated = user;
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::playOccurrence(const QString &occurrenceId, bool notify, bool paused,
                                              bool jump, bool user)
{
    RowRef ref;
    ref.occurrenceId = occurrenceId;
    return playAt(std::move(ref), notify, paused, jump, user);
}
void PlayerClient::next() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Next}); }
void PlayerClient::previous() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Previous}); }
void PlayerClient::togglePlayPause() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::TogglePlayPause}); }
void PlayerClient::play() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Play}); }
void PlayerClient::stop() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Stop}); }
Async::RequestId PlayerClient::pauseInstance(const QString &playInstanceId, bool global)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::Pause};
    cmd.expectedPlayInstanceId = playInstanceId;
    cmd.globalTransport = global;
    return m_client.post(std::move(cmd));
}
Async::RequestId PlayerClient::nextFromInstance(const QString &playInstanceId, bool global)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::Next};
    cmd.expectedPlayInstanceId = playInstanceId;
    cmd.globalTransport = global;
    return m_client.post(std::move(cmd));
}
Async::RequestId PlayerClient::seekInstance(qint64 positionMs, const QString &playInstanceId, bool global)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
    cmd.number = positionMs;
    cmd.expectedPlayInstanceId = playInstanceId;
    cmd.globalTransport = global;
    return m_client.post(std::move(cmd));
}
Async::RequestId PlayerClient::resolveDsdTakeoverPrompt(quint64 requestId, bool accepted)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
    cmd.number = static_cast<qint64>(requestId);
    cmd.flag = accepted;
    return m_client.post(std::move(cmd));
}
void PlayerClient::seekRelative(qint64 offset) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SeekRelative, .number = offset}); }
void PlayerClient::setVolume(double volume) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetVolume, .real = volume}); }
void PlayerClient::setRepeatMode(RepeatMode mode) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetRepeatMode, .number = static_cast<int>(mode)}); }
void PlayerClient::setShuffleMode(ShuffleMode mode) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetShuffleMode, .number = static_cast<int>(mode)}); }
void PlayerClient::setLibraryShufflePercent(int value) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetLibraryShufflePercent, .number = value}); }
void PlayerClient::setRadioShufflePercent(int value) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetRadioShufflePercent, .number = value}); }
void PlayerClient::setRadioActive(bool value) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetRadioActive, .flag = value}); }
void PlayerClient::appendAndPlay(const Track &track) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::AppendAndPlay, .tracks = {track}}); }
void PlayerClient::playTracksNext(const QVector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::PlayTracksNext, .tracks = tracks}); }
void PlayerClient::appendTracks(const QVector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::AppendTracks, .tracks = tracks}); }
void PlayerClient::injectTracks(const QVector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::InjectTracks, .tracks = tracks}); }
void PlayerClient::insertTracksAt(int destination, const QVector<Track> &tracks)
{
    CoreCommand command{.kind = CoreCommand::Kind::InsertTracksAt, .tracks = tracks};
    command.destination = destination;
    m_client.post(std::move(command));
}
void PlayerClient::moveRows(const QVector<int> &rows, int destination)
{
    CoreCommand command{.kind = CoreCommand::Kind::MoveRows};
    const auto &queue = m_client.snapshot().queue;
    command.row.queueRevision = queue.revision;
    QSet<int> movedSet;
    for (int row : rows) {
        command.rows.append(rowRef(row));
        movedSet.insert(row);
    }
    command.destination = destination;
    if (destination == 0) {
        command.moveTargetKind = CoreCommand::MoveTargetKind::BeforeStart;
    } else if (destination > 0 && destination <= queue.tracks.size()) {
        int anchorIdx = destination - 1;
        while (anchorIdx >= 0 && movedSet.contains(anchorIdx)) {
            --anchorIdx;
        }
        if (anchorIdx >= 0 && !queue.tracks.at(anchorIdx).queueOccurrenceId.isEmpty()) {
            command.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
            command.afterOccurrenceId = queue.tracks.at(anchorIdx).queueOccurrenceId;
        } else if (anchorIdx < 0) {
            command.moveTargetKind = CoreCommand::MoveTargetKind::BeforeStart;
        }
    }
    m_client.post(std::move(command));
}
Async::RequestId PlayerClient::moveOccurrences(const QStringList &occurrenceIds, const QString &afterOccurrenceId,
                                               bool beforeStart)
{
    CoreCommand command{.kind = CoreCommand::Kind::MoveRows};
    for (const QString &occ : occurrenceIds) {
        RowRef ref;
        ref.occurrenceId = occ;
        command.rows.append(std::move(ref));
    }
    if (beforeStart) {
        command.moveTargetKind = CoreCommand::MoveTargetKind::BeforeStart;
    } else {
        command.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        command.afterOccurrenceId = afterOccurrenceId;
    }
    return m_client.post(std::move(command));
}
void PlayerClient::removeRows(const QVector<int> &rows)
{
    CoreCommand command{.kind = CoreCommand::Kind::RemoveRows};
    command.row.queueRevision = m_client.snapshot().queue.revision;
    for (int row : rows) command.rows.append(rowRef(row));
    m_client.post(std::move(command));
}
Async::RequestId PlayerClient::removeOccurrences(const QStringList &occurrenceIds)
{
    CoreCommand command{.kind = CoreCommand::Kind::RemoveRows};
    for (const QString &occ : occurrenceIds) {
        RowRef ref;
        ref.occurrenceId = occ;
        command.rows.append(std::move(ref));
    }
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::refreshRadioPicksBelow(const QString &occurrenceId)
{
    CoreCommand command{.kind = CoreCommand::Kind::RefreshRadioPicks};
    command.row.occurrenceId = occurrenceId;
    return m_client.post(std::move(command));
}
void PlayerClient::deduplicateQueue() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::DeduplicateQueue}); }
Async::RequestId PlayerClient::undoQueueEdit(PlayerCore::UndoPolicy policy)
{
    CoreCommand command{.kind = CoreCommand::Kind::UndoQueueEdit};
    command.undoPolicy = policy;
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::redoQueueEdit(PlayerCore::UndoPolicy policy)
{
    CoreCommand command{.kind = CoreCommand::Kind::RedoQueueEdit};
    command.undoPolicy = policy;
    return m_client.post(std::move(command));
}
bool PlayerClient::canUndoQueueEdit() const { return m_client.snapshot().queue.canUndoEdit; }
bool PlayerClient::canRedoQueueEdit() const { return m_client.snapshot().queue.canRedoEdit; }
void PlayerClient::clearKeepingCurrent() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::ClearKeepingCurrent}); }
void PlayerClient::clearAll() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::ClearAll}); }
void PlayerClient::collapsePlayNext() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::CollapsePlayNext}); }
void PlayerClient::patchTracksFromMetadata(const QVector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::PatchTracks, .tracks = tracks}); }
void PlayerClient::markTracksMissing(const QStringList &paths) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::MarkMissing, .paths = paths}); }
void PlayerClient::updateTrackRating(const QString &path, int rating, bool user, const QString &recordingSubject,
                                     const std::optional<ExtensionTrackOwnerKey> &ownerKey)
{
    m_client.post(CoreCommand{.kind = CoreCommand::Kind::UpdateRating, .text = path, .subject = recordingSubject,
                              .ownerKey = ownerKey, .number = rating, .flag = user});
}
void PlayerClient::applyRatingSync(const QString &path, int rating)
{ m_client.post(CoreCommand{.kind = CoreCommand::Kind::ApplyRatingSync, .text = path, .number = rating}); }
void PlayerClient::resetQueue(const QVector<Track> &tracks, int index, int boundary)
{ m_client.post(CoreCommand{.kind = CoreCommand::Kind::ResetQueue, .tracks = tracks, .index = index, .boundary = boundary}); }
Async::RequestId PlayerClient::replaceQueueAbsolute(const QVector<Track> &tracks, int index, int boundary)
{
    CoreCommand command{.kind = CoreCommand::Kind::ReplaceQueueAbsolute, .tracks = tracks,
                        .index = index, .boundary = boundary};
    command.resetIntent = PlayerCore::QueueResetIntent::IntentionalReplace;
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::replaceQueueDerived(const QVector<Track> &tracks,
                                                   Async::Revision expectedQueueRevision,
                                                   std::optional<Async::Revision> expectedPlaylistRevision,
                                                   int index, int boundary)
{
    CoreCommand command{.kind = CoreCommand::Kind::ReplaceQueueDerived, .tracks = tracks,
                        .index = index, .boundary = boundary};
    command.resetIntent = PlayerCore::QueueResetIntent::DerivedEdit;
    command.expectedQueueRevision = expectedQueueRevision;
    command.expectedPlaylistRevision = expectedPlaylistRevision;
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::applyPlaylistDiff(const QVector<Track> &tracks,
                                                 Async::Revision expectedQueueRevision,
                                                 Async::Revision expectedPlaylistRevision,
                                                 const QString &revisionLabel)
{
    CoreCommand command{.kind = CoreCommand::Kind::ApplyPlaylistDiff, .tracks = tracks, .text = revisionLabel};
    command.expectedQueueRevision = expectedQueueRevision;
    command.expectedPlaylistRevision = expectedPlaylistRevision;
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::restorePlaylistRevision(const QVector<Track> &tracks,
                                                       Async::Revision expectedPlaylistRevision,
                                                       const QString &revisionLabel)
{
    CoreCommand command{.kind = CoreCommand::Kind::RestorePlaylistRevision, .tracks = tracks, .text = revisionLabel};
    command.expectedPlaylistRevision = expectedPlaylistRevision;
    return m_client.post(std::move(command));
}
void PlayerClient::replaceAndPlay(const QVector<Track> &tracks, int index, bool notify, bool paused, bool jump, bool user)
{
    CoreCommand command{.kind = CoreCommand::Kind::ReplaceAndPlay, .tracks = tracks, .index = index};
    command.notifyScrobbler = notify; command.startPaused = paused;
    command.explicitJump = jump; command.userInitiated = user;
    m_client.post(std::move(command));
}
void PlayerClient::presentTrack(const Track &track) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::PresentTrack, .tracks = {track}}); }
void PlayerClient::prepareNext() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::PrepareNext}); }
void PlayerClient::armStopAfterMinutes(int minutes) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::ArmStopAfterMinutes, .number = minutes}); }
void PlayerClient::armStopAfterDuration(std::chrono::milliseconds duration) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::ArmStopAfterDuration, .number = duration.count()}); }
void PlayerClient::armStopAfterCompletions(int count) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::ArmStopAfterCompletions, .number = count}); }
void PlayerClient::cancelStopAfter() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::CancelStopAfter}); }
void PlayerClient::resolveDsdTakeover(bool accepted)
{ m_client.post(CoreCommand{.kind = CoreCommand::Kind::ResolveDsdTakeover, .number = static_cast<qint64>(m_client.snapshot().takeoverRequestId), .flag = accepted}); }
void PlayerClient::setPendingDsdResumePosition(qint64 position) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetPendingDsdResumePosition, .number = position}); }

CoreClient::CoreClient(RuntimeHost &host, QObject *parent)
    : CoreClient(host, PlayerCore::defaultActorId(), parent)
{
}

CoreClient::CoreClient(RuntimeHost &host, QString actorId, QObject *parent)
    : QObject(parent), m_host(&host),
      m_actorId(actorId.isEmpty() ? PlayerCore::defaultActorId() : std::move(actorId)),
      m_player(new PlayerClient(*this)), m_backend(new BackendClient(*this))
{
    connect(&host, &RuntimeHost::environmentReady, this, [this](RuntimeEnvironment environment) {
        m_environment = std::move(environment);
        m_serviceRouting = m_environment.serviceRouting ? m_environment.serviceRouting : ServiceRoutingTable::empty();
        emit environmentReady(m_environment);
        emit serviceRoutingChanged(m_serviceRouting);
    });
    connect(&host, &RuntimeHost::ready, this, [this] {
        m_ready = true;
        if (m_queueSnapshotsRequested && !m_queueSnapshotsLoaded && !m_queueSnapshotsRequestPending) {
            requestQueueSnapshots();
        }
        emit ready();
    });
    connect(&host, &RuntimeHost::stopped, this, [this] {
        m_ready = false;
        m_queueSnapshotsRequestPending = false;
    });
    connect(&host, &RuntimeHost::snapshotChanged, this, &CoreClient::acceptSnapshot);
    connect(&host, &RuntimeHost::commandFinished, this, &CoreClient::commandFinished);
    connect(&host, &RuntimeHost::commandMilestone, this, &CoreClient::commandMilestone);
    connect(&host, &RuntimeHost::notice, this, &CoreClient::notice);
    connect(&host, &RuntimeHost::showWindowRequested, this, &CoreClient::showWindowRequested);
    connect(&host, &RuntimeHost::releaseWindowRequested, this, &CoreClient::releaseWindowRequested);
    connect(&host, &RuntimeHost::quitRequested, this, &CoreClient::quitRequested);
    connect(&host, &RuntimeHost::playerEvent, this, [this](const QString &event, Track track, QString detail, QString code) {
        if (event == QStringLiteral("unresolvable")) emit m_player->trackUnresolvable(track);
        else if (event == QStringLiteral("skipped")) emit m_player->trackStartSkipped(track, detail, code);
        else if (event == QStringLiteral("error")) emit m_backend->errorOccurred(detail);
        else if (event == QStringLiteral("stop-after")) emit m_player->stopAfterTriggered();
    });
    connect(&host, &RuntimeHost::scrobbleCredentialsChanged, this, &CoreClient::scrobbleCredentialsChanged);
    connect(&host, &RuntimeHost::scrobbleRemovalChanged, this, &CoreClient::acceptScrobbleRemoval);
    connect(&host, &RuntimeHost::lastFmAuthenticationUrlReady, this, &CoreClient::lastFmAuthenticationUrlReady);
    connect(&host, &RuntimeHost::lastFmAuthenticationSucceeded, this, &CoreClient::lastFmAuthenticationSucceeded);
    connect(&host, &RuntimeHost::lastFmAuthenticationFailed, this, &CoreClient::lastFmAuthenticationFailed);
    connect(&host, &RuntimeHost::scrobbleTokenValidated, this, &CoreClient::scrobbleTokenValidated);
    connect(&host, &RuntimeHost::scrobbleBacklogProcessed, this, &CoreClient::scrobbleBacklogProcessed);
    connect(&host, &RuntimeHost::scrobbleSubmissionFailed, this, &CoreClient::scrobbleSubmissionFailed);
    connect(&host, &RuntimeHost::scrobbleDestinationDisabled, this, &CoreClient::scrobbleDestinationDisabled);
    connect(&host, &RuntimeHost::extensionsChanged, this, &CoreClient::extensionsChanged);
    connect(&host, &RuntimeHost::serviceRoutingChanged, this, [this](std::shared_ptr<const ServiceRoutingTable> routing) {
        const auto next = routing ? std::move(routing) : ServiceRoutingTable::empty();
        if (m_serviceRouting && *m_serviceRouting == *next) return;
        m_serviceRouting = std::move(next);
        emit serviceRoutingChanged(m_serviceRouting);
    });
    connect(&host, &RuntimeHost::catalogueUpdated, this, &CoreClient::catalogueUpdated);
    connect(&host, &RuntimeHost::catalogueArtworkUpdated, this, &CoreClient::catalogueArtworkUpdated);
    connect(&host, &RuntimeHost::playbackArtworkReady, this, &CoreClient::playbackArtworkReady);
    connect(&host, &RuntimeHost::servicesChanged, this, &CoreClient::servicesChanged);
    connect(&host, &RuntimeHost::scanProgress, this, &CoreClient::scanProgress);
    connect(&host, &RuntimeHost::scanFinished, this, &CoreClient::scanFinished);
    connect(&host, &RuntimeHost::localCatalogueChanged, this, &CoreClient::localCatalogueChanged);
    connect(&host, &RuntimeHost::recoveryFolderChanged, this, &CoreClient::recoveryFolderChanged);
    connect(&host, &RuntimeHost::scanBusyChanged, this, &CoreClient::scanBusyChanged);
    connect(&host, &RuntimeHost::libraryChanged, this, &CoreClient::libraryChanged);
    connect(&host, &RuntimeHost::playlistsChanged, this, &CoreClient::playlistsChanged);
    connect(&host, &RuntimeHost::queueSnapshotsChanged, this, [this](QJsonObject snapshots) {
        const bool changed = !m_queueSnapshotsLoaded || m_queueSnapshots != snapshots;
        m_queueSnapshots = std::move(snapshots);
        m_queueSnapshotsLoaded = true;
        m_queueSnapshotsRequested = false;
        if (changed) emit queueSnapshotsChanged();
    });
    connect(&host, &RuntimeHost::tracksCommitted, this, &CoreClient::tracksCommitted);
    connect(&host, &RuntimeHost::tracksMarkedMissing, this, &CoreClient::tracksMarkedMissing);
    connect(&host, &RuntimeHost::importMpdProgress, this, &CoreClient::importMpdProgress);
    connect(&host, &RuntimeHost::importMpdFinished, this, &CoreClient::importMpdFinished);
    connect(&host, &RuntimeHost::importPlaylistsCreated, this, &CoreClient::importPlaylistsCreated);
    connect(&host, &RuntimeHost::importPlaylistItemsAppended, this, &CoreClient::importPlaylistItemsAppended);
    connect(&host, &RuntimeHost::importPlaylistFinished, this, &CoreClient::importPlaylistFinished);
    connect(&host, &RuntimeHost::importDropFinished, this, &CoreClient::importDropFinished);
    connect(&host, &RuntimeHost::ratingChanged, this, &CoreClient::ratingChanged);
    connect(&host, &RuntimeHost::ratingQueueChanged, this, &CoreClient::ratingQueueChanged);
    connect(&host, &RuntimeHost::ratingProgress, this, &CoreClient::ratingProgress);
    connect(&host, &RuntimeHost::ratingFinished, this, &CoreClient::ratingFinished);
    connect(&host, &RuntimeHost::albumRatingChanged, this, &CoreClient::albumRatingChanged);
    connect(&host, &RuntimeHost::coreRatingsChanged, this, &CoreClient::coreRatingsChanged);
    connect(&host, &RuntimeHost::analysisStatusChanged, this, &CoreClient::analysisStatusChanged);
    connect(&host, &RuntimeHost::analysisFinished, this, &CoreClient::analysisFinished);
    connect(&host, &RuntimeHost::semanticStatusFinished, this, &CoreClient::semanticStatusFinished);
    connect(&host, &RuntimeHost::semanticModelProgress, this, &CoreClient::semanticModelProgress);
    connect(&host, &RuntimeHost::semanticModelFinished, this, &CoreClient::semanticModelFinished);
    connect(&host, &RuntimeHost::backfillStatusChanged, this, &CoreClient::backfillStatusChanged);
    connect(&host, &RuntimeHost::featureIndexMaintenanceFinished, this, &CoreClient::featureIndexMaintenanceFinished);
}

CommandAdmission CoreClient::submit(CoreCommand command)
{
    using Kind = CoreCommand::Kind;
    switch (command.kind) {
    case Kind::Play: case Kind::Pause: case Kind::TogglePlayPause: case Kind::Stop:
    case Kind::Next: case Kind::Previous: case Kind::Seek: case Kind::SeekRelative:
    case Kind::AppendAndPlay:
    case Kind::ClearAll: case Kind::ResetQueue: case Kind::ReplaceAndPlay:
    case Kind::ReplaceQueueAbsolute:
    case Kind::StartRadio: case Kind::StartArtistRadio: case Kind::StartTasteRadio: case Kind::StartMix:
        emit playbackIntentChanged();
        break;
    case Kind::PlayAt:
        if (command.userInitiated) emit playbackIntentChanged();
        break;
    case Kind::PlayTracksNext:
        if (m_snapshot.queue.currentIndex < 0 && !command.tracks.isEmpty()) emit playbackIntentChanged();
        break;
    default:
        break;
    }
    if (command.envelope.actorId.isEmpty()) {
        command.envelope.actorId = m_actorId;
    }
    if (!command.envelope.accessTier.has_value()) {
        command.envelope.accessTier = m_accessTier;
    }
    if (m_autoStampGeneration && command.storeGeneration.isEmpty() && command.envelope.storeGeneration.isEmpty()) {
        QString gen = m_environment.storeGeneration;
        if (gen.isEmpty() && m_host) gen = m_host->storeGeneration();
        command.storeGeneration = gen;
        command.envelope.storeGeneration = gen;
    }
    const auto request = ++m_nextRequest;
    if (!m_host) {
        const quint64 cmdId = command.envelope.commandId != 0 ? command.envelope.commandId : request;
        return {CommandAdmission::Status::Refused, request, cmdId, 0, 0, command.envelope.actorId, {},
                {QStringLiteral("runtime_gone"), QStringLiteral("Runtime is unavailable")}, false};
    }
    return m_host->admitCommand(request, std::move(command));
}

void CoreClient::requestQueueSnapshots()
{
    if (m_queueSnapshotsLoaded || m_queueSnapshotsRequestPending) return;
    if (!m_ready) {
        m_queueSnapshotsRequested = true;
        return;
    }
    m_queueSnapshotsRequested = false;
    m_queueSnapshotsRequestPending = true;
    query(this, [](AppCore &core) {
        return core.queueSession() ? core.queueSession()->loadQueueSnapshotsRoot() : QJsonObject{};
    }, [this](Async::Result<QJsonObject> result) {
        m_queueSnapshotsRequestPending = false;
        if (!result.ok() || !result.value) return;
        const bool changed = !m_queueSnapshotsLoaded || m_queueSnapshots != *result.value;
        m_queueSnapshots = std::move(*result.value);
        m_queueSnapshotsLoaded = true;
        if (changed) emit queueSnapshotsChanged();
    });
}

Async::RequestId CoreClient::post(CoreCommand command)
{
    using Kind = CoreCommand::Kind;
    switch (command.kind) {
    case Kind::Play: case Kind::Pause: case Kind::TogglePlayPause: case Kind::Stop:
    case Kind::Next: case Kind::Previous: case Kind::Seek: case Kind::SeekRelative:
    case Kind::AppendAndPlay:
    case Kind::ClearAll: case Kind::ResetQueue: case Kind::ReplaceAndPlay:
    case Kind::ReplaceQueueAbsolute:
    case Kind::StartRadio: case Kind::StartArtistRadio: case Kind::StartTasteRadio: case Kind::StartMix:
        emit playbackIntentChanged();
        break;
    case Kind::PlayAt:
        if (command.userInitiated) emit playbackIntentChanged();
        break;
    case Kind::PlayTracksNext:
        if (m_snapshot.queue.currentIndex < 0 && !command.tracks.isEmpty()) emit playbackIntentChanged();
        break;
    default:
        break;
    }
    if (command.envelope.actorId.isEmpty()) {
        command.envelope.actorId = m_actorId;
    }
    if (!command.envelope.accessTier.has_value()) {
        command.envelope.accessTier = m_accessTier;
    }
    if (m_autoStampGeneration && command.storeGeneration.isEmpty() && command.envelope.storeGeneration.isEmpty()) {
        QString gen = m_environment.storeGeneration;
        if (gen.isEmpty() && m_host) gen = m_host->storeGeneration();
        command.storeGeneration = gen;
        command.envelope.storeGeneration = gen;
    }
    const auto request = ++m_nextRequest;
    if (m_host) m_host->enqueue(request, std::move(command));
    else QMetaObject::invokeMethod(this, [this, request] {
        emit commandFinished({request, 0, Async::Status::Canceled, {QStringLiteral("runtime_gone"), QStringLiteral("Runtime is unavailable")}});
    }, Qt::QueuedConnection);
    return request;
}

Async::RequestId CoreClient::query(QObject *context, std::function<QJsonObject(AppCore &)> work,
                                   std::function<void(Async::Result<QJsonObject>)> done)
{
    const auto request = ++m_nextRequest;
    if (m_host) m_host->enqueueWork(request, context ? context : this, std::move(work), std::move(done));
    else {
        QPointer<QObject> receiver(context ? context : this);
        QMetaObject::invokeMethod(receiver, [receiver, done = std::move(done), request] {
            if (receiver && done) done({request, 0, Async::Status::Canceled, {},
                {QStringLiteral("runtime_gone"), QStringLiteral("Runtime is unavailable")}});
        }, Qt::QueuedConnection);
    }
    return request;
}
Async::RequestId CoreClient::post(std::function<void(AppCore &)> work)
{
    return query(this, [work = std::move(work)](AppCore &core) { work(core); return QJsonObject{}; },
                 [this](Async::Result<QJsonObject> reply) {
        emit commandFinished({reply.request, reply.revision, reply.status, reply.error});
    });
}
Async::RequestId CoreClient::barrier(QObject *context, std::function<void()> done)
{
    return query(context, [](AppCore &) { return QJsonObject{}; },
                 [done = std::move(done)](Async::Result<QJsonObject>) { if (done) done(); });
}
void CoreClient::sendCatalogue(QString route, quint64 serial, std::function<void(ExtensionHost &)> work)
{
    queryValue(this, [work = std::move(work)](AppCore &core) {
        auto *host = core.extensionHost();
        if (host) work(*host);
        return host != nullptr;
    }, [this, route, serial](Async::Result<bool> result) {
        if (result.ok() && *result.value) return;
        emit catalogueUpdated({route, serial, {0, 0, Async::Status::Failed, {},
            {QStringLiteral("extension_unavailable"), {}}}});
    });
}
void CoreClient::importPortable(QObject *context, muzaiten::domain::ImportPortable command,
    std::function<void(QJsonObject)> done)
{
    const auto finish = [receiver = QPointer(this), context = QPointer(context), done = std::move(done)](QJsonObject result) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [context, done, result = std::move(result)] {
            if (context && done) done(result);
        }, Qt::QueuedConnection);
    };
    query(context, [command = std::move(command), finish](AppCore &core) mutable {
        core.importPortable(core.aliveToken(), std::move(command), [finish](auto result) {
            finish(result ? IpcSocket::portableReceipt(*result) : IpcSocket::portableError(result.error()));
        });
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) finish({{QStringLiteral("error"), QStringLiteral("Portable import is unavailable")}});
    });
}

void CoreClient::matchPortable(QObject *context, muzaiten::domain::PortableMatch match,
    std::function<void(QJsonObject)> done)
{
    const auto finish = [receiver = QPointer(this), context = QPointer(context), done = std::move(done)](QJsonObject result) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [context, done, result = std::move(result)] {
            if (context && done) done(result);
        }, Qt::QueuedConnection);
    };
    query(context, [match = std::move(match), finish](AppCore &core) mutable {
        core.matchPortable(core.aliveToken(), std::move(match), finish);
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) finish({{QStringLiteral("error"), QStringLiteral("Portable match is unavailable")}});
    });
}

void CoreClient::exportPortable(QObject *context, muzaiten::domain::ExportPortable command,
    std::function<void(QJsonObject)> done)
{
    const auto finish = [receiver = QPointer(this), context = QPointer(context), done = std::move(done)](QJsonObject result) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [context, done, result = std::move(result)] {
            if (context && done) done(result);
        }, Qt::QueuedConnection);
    };
    query(context, [command = std::move(command), finish](AppCore &core) mutable {
        core.exportPortable(core.aliveToken(), std::move(command), finish);
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) finish({{QStringLiteral("error"), QStringLiteral("Portable export is unavailable")}});
    });
}

void CoreClient::editGenreSettings(QObject *context, muzaiten::domain::GenreSettingsEdit edit,
    std::function<void(QString)> done)
{
    const auto finish = [context = QPointer(context), done = std::move(done)](QString error) {
        if (!context) return;
        QMetaObject::invokeMethod(context, [context, done, error = std::move(error)] {
            if (context) done(error);
        }, Qt::QueuedConnection);
    };
    query(context, [edit = std::move(edit), finish](AppCore &core) mutable {
        core.editGenreSettings(std::move(edit), core.aliveToken(), [finish](auto result) {
            finish(result ? QString{} : QString::fromStdString(result.error().detail));
        });
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) finish(result.error.message);
    });
}

void CoreClient::beginLibraryRootsUpdate(QObject *context, std::function<void(bool)> done)
{
    const auto finish = [receiver = QPointer(this), context = QPointer(context ? context : this),
        done = std::move(done)](bool fenced) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [receiver, context, done, fenced] {
            if (!receiver) return;
            if (context && done) {
                done(fenced);
            } else if (fenced) {
                receiver->endLibraryRootsUpdate(std::nullopt);
            }
        }, Qt::QueuedConnection);
    };
    query(this, [finish](AppCore &core) {
        core.beginLibraryRootsUpdate([finish] { finish(true); });
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) finish(false);
    });
}

void CoreClient::endLibraryRootsUpdate(std::optional<QVector<ScanRoot>> updated)
{
    post([updated = std::move(updated)](AppCore &core) mutable {
        core.endLibraryRootsUpdate(std::move(updated));
    });
}

void CoreClient::updateLibraryRoots(LibraryWriter &writer, QVector<ScanRoot> existing, QVector<ScanRoot> updated,
    bool fenceCore, QObject *uiContext, std::function<void(Async::Result<bool>)> uiDone)
{
    struct FenceSettlement {
        QPointer<CoreClient> core;
        bool active = false;
        void finish(std::optional<QVector<ScanRoot>> committed)
        {
            if (!std::exchange(active, false) || !core) return;
            core->endLibraryRootsUpdate(std::move(committed));
        }
        ~FenceSettlement() { finish(std::nullopt); }
    };

    const QPointer<CoreClient> self(this);
    const QPointer<LibraryWriter> writerPtr(&writer);
    const QPointer<QObject> ui(uiContext);
    auto submitWrite = [writerPtr, existing = std::move(existing), updated = std::move(updated),
        ui, uiDone = std::move(uiDone)](std::shared_ptr<FenceSettlement> fence) mutable {
        if (!writerPtr) {
            if (fence) fence->finish(std::nullopt);
            if (ui && uiDone) {
                Async::Result<bool> canceled;
                canceled.status = Async::Status::Canceled;
                canceled.error = {QStringLiteral("writer_gone"), QStringLiteral("Library writer is unavailable")};
                uiDone(std::move(canceled));
            }
            return;
        }
        writerPtr->write(nullptr, 1, LibraryWriter::Store::Library,
            [existing = std::move(existing), updated](LibraryWriter::Stores &stores, QString &error) {
                for (const auto &root : existing) {
                    const bool present = std::ranges::any_of(updated,
                        [&root](const auto &candidate) { return candidate.id == root.id; });
                    if (!present && !stores.library.removeScanRoot(root.id)) {
                        error = stores.library.lastError();
                        return false;
                    }
                }
                for (const auto &root : updated) {
                    if (!stores.library.saveScanRoot(root)) {
                        error = stores.library.lastError();
                        return false;
                    }
                }
                return true;
            },
            [updated, fence = std::move(fence), ui, uiDone = std::move(uiDone)](Async::Result<bool> result) mutable {
                const bool ok = result.ok() && *result.value;
                if (fence) fence->finish(ok ? std::optional(updated) : std::nullopt);
                if (ui && uiDone) uiDone(std::move(result));
            });
    };

    if (!fenceCore) {
        submitWrite({});
        return;
    }
    beginLibraryRootsUpdate(this, [self, ui, uiDone, submitWrite = std::move(submitWrite)](bool ready) mutable {
        if (!ready) {
            if (ui && uiDone) {
                Async::Result<bool> canceled;
                canceled.status = Async::Status::Canceled;
                canceled.error = {QStringLiteral("runtime_gone"), QStringLiteral("Runtime is unavailable")};
                uiDone(std::move(canceled));
            }
            return;
        }
        auto fence = std::make_shared<FenceSettlement>();
        fence->core = self;
        fence->active = true;
        submitWrite(std::move(fence));
    });
}

void CoreClient::editContentGroupPin(QObject *context, qint64 groupId, const QString &path,
    std::function<void(Async::Result<bool>)> done)
{
    const auto finish = [context = QPointer(context ? context : this), done = std::move(done)](Async::Result<bool> outcome) {
        if (!context) return;
        QMetaObject::invokeMethod(context, [context, done, outcome = std::move(outcome)]() mutable {
            if (context && done) done(std::move(outcome));
        }, Qt::QueuedConnection);
    };
    query(context, [groupId, path, finish](AppCore &core) mutable {
        core.editContentGroupPin(groupId, path, core.aliveToken(), [finish](muzaiten::domain::CoreResult<void> result) {
            Async::Result<bool> outcome;
            if (result) {
                outcome.status = Async::Status::Ok;
                outcome.value = true;
            } else {
                outcome.error = Async::errorFromCore(result.error(), QStringLiteral("content_group_pin"));
                outcome.status = outcome.error.kind == Async::ErrorKind::Cancelled
                    ? Async::Status::Canceled : Async::Status::Failed;
            }
            finish(std::move(outcome));
        });
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) {
            Async::Result<bool> outcome;
            outcome.request = result.request;
            outcome.revision = result.revision;
            outcome.status = result.status;
            outcome.error = result.error.kind == Async::ErrorKind::None
                ? Async::classifyStorageMessage(result.error.message, QStringLiteral("content_group_pin"))
                : std::move(result.error);
            finish(std::move(outcome));
        }
    });
}

void CoreClient::submitPlaylist(QObject *context, muzaiten::domain::PlaylistCommand command,
    std::function<void(QString, QStringList, QString)> done)
{
    if (m_host) m_host->enqueuePlaylist(context, muzaiten::native::randomUuidV4(),
        std::move(command), std::move(done));
    else if (done) done({}, {}, QStringLiteral("Runtime is unavailable"));
}

void CoreClient::readPair(
    QObject *context,
    std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                     const std::function<bool()> &)> scan,
    std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done)
{
    if (m_host) {
        m_host->enqueueReadPair(context ? context : this, std::move(scan), std::move(done));
    } else if (done) {
        done({0, 0, Async::Status::Canceled, std::nullopt,
              {QStringLiteral("runtime_gone"), QStringLiteral("Runtime is unavailable"),
               Async::ErrorKind::Cancelled}});
    }
}

void CoreClient::admitLocalFiles(QObject *context, QStringList paths,
    std::function<void(AppCore::LocalFileAdmissionResult)> done,
    std::shared_ptr<const std::atomic_bool> cancelled)
{
    QObject *target = context ? context : this;
    Q_ASSERT(target->thread() == thread());
    const QPointer<QObject> interest(target);
    auto localCancel = std::make_shared<std::atomic_bool>(false);
    const auto closed = connect(target, &QObject::destroyed, this, [localCancel] {
        localCancel->store(true, std::memory_order_release);
    });
    auto combinedCancel = cancelled;
    if (!combinedCancel) {
        combinedCancel = localCancel;
    } else {
        // Also cancel localCancel if the caller's token is already set.
        if (combinedCancel->load(std::memory_order_acquire))
            localCancel->store(true, std::memory_order_release);
    }
    const auto finish = [receiver = QPointer(this), interest, closed, done = std::move(done)]
        (AppCore::LocalFileAdmissionResult result) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [interest, closed, done, result = std::move(result)]() mutable {
            QObject::disconnect(closed);
            if (interest && done) done(std::move(result));
        }, Qt::QueuedConnection);
    };
    query(target, [paths = std::move(paths), finish, localCancel, cancelled](AppCore &core) mutable {
        auto isCancelled = [localCancel, cancelled]() {
            return localCancel->load(std::memory_order_acquire)
                || (cancelled && cancelled->load(std::memory_order_acquire));
        };
        if (isCancelled()) {
            finish({{}, QStringLiteral("Cancelled")});
            return QJsonObject{};
        }
        core.admitLocalFiles(&core, std::move(paths),
            [finish, isCancelled](AppCore::LocalFileAdmissionResult result) mutable {
                if (isCancelled()) return;
                finish(std::move(result));
            }, isCancelled);
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) {
            finish({{}, result.error.message.isEmpty()
                ? QStringLiteral("Runtime is unavailable") : result.error.message});
        }
    });
}

void CoreClient::admitExtensionTracks(QObject *context, QVector<Track> tracks,
    std::function<void(AppCore::LocalFileAdmissionResult)> done,
    std::shared_ptr<const std::atomic_bool> cancelled)
{
    QObject *target = context ? context : this;
    Q_ASSERT(target->thread() == thread());
    const QPointer<QObject> interest(target);
    auto localCancel = std::make_shared<std::atomic_bool>(false);
    const auto closed = connect(target, &QObject::destroyed, this, [localCancel] {
        localCancel->store(true, std::memory_order_release);
    });
    if (cancelled && cancelled->load(std::memory_order_acquire))
        localCancel->store(true, std::memory_order_release);
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [receiver = QPointer(this), interest, closed, settled, done = std::move(done)]
        (AppCore::LocalFileAdmissionResult result) {
        if (!receiver || settled->exchange(true, std::memory_order_acq_rel)) return;
        QMetaObject::invokeMethod(receiver, [interest, closed, done, result = std::move(result)]() mutable {
            QObject::disconnect(closed);
            if (interest && done) done(std::move(result));
        }, Qt::QueuedConnection);
    };
    query(target, [tracks = std::move(tracks), localCancel, cancelled, finish](AppCore &core) mutable {
        auto isCancelled = [localCancel, cancelled]() {
            return localCancel->load(std::memory_order_acquire)
                || (cancelled && cancelled->load(std::memory_order_acquire));
        };
        if (isCancelled()) {
            finish({{}, QStringLiteral("Cancelled")});
            return QJsonObject{};
        }
        core.admitExtensionTracks(&core, std::move(tracks),
            [finish, isCancelled](AppCore::LocalFileAdmissionResult result) mutable {
                if (isCancelled()) return;
                finish(std::move(result));
            }, isCancelled);
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) {
            finish({{}, result.error.message.isEmpty()
                ? QStringLiteral("Runtime is unavailable") : result.error.message});
        }
    });
}

void CoreClient::openCatalogue(QString route, quint64 serial, QString extension, QString destination)
{
    sendCatalogue(route, serial, [route, serial, extension = std::move(extension), destination = std::move(destination)](ExtensionHost &host) {
        host.openCatalogueRoute(route, serial, extension, destination);
    });
}
void CoreClient::queryCatalogue(QString route, quint64 serial, ExtensionCatalogue::Query request,
                                const QString &accountPin)
{
    sendCatalogue(route, serial, [route, serial, request = std::move(request), accountPin](ExtensionHost &host) mutable {
        host.queryCatalogueRoute(route, serial, std::move(request), accountPin);
    });
}
void CoreClient::admitCatalogue(QObject &requester, ExtensionCatalogue::AdmissionRequest request,
                               ExtensionCatalogue::AdmissionReply reply)
{
    using namespace muzaiten::domain;
    Q_ASSERT(requester.thread() == thread());
    const QPointer<QObject> interest(&requester);
    const auto live = std::make_shared<std::atomic_bool>(true);
    const auto closed = connect(&requester, &QObject::destroyed, this, [live] { live->store(false); });
    const auto finish = [receiver = QPointer(this), interest, closed, reply = std::move(reply)]
        (ExtensionCatalogue::AdmissionResult result) {
        if (!receiver) return;
        QMetaObject::invokeMethod(receiver, [interest, closed, reply, result = std::move(result)]() mutable {
            QObject::disconnect(closed);
            if (interest && reply) reply(std::move(result));
        }, Qt::QueuedConnection);
    };
    query(this, [live, request = std::move(request), finish](AppCore &core) mutable {
        if (live->load()) core.extensionHost()->admitCatalogue(std::move(request), finish);
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok())
            finish(std::unexpected(CoreError{CoreErrorCode::Unopened, "Catalogue runtime is unavailable"}));
    });
}
void CoreClient::closeCatalogueDetail(QString route)
{
    post([route](AppCore &core) { if (auto *host = core.extensionHost()) host->closeCatalogueDetail(route); });
}
void CoreClient::requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
{
    const auto route = request.route;
    const auto token = request.token;
    queryValue(this, [request = std::move(request)](AppCore &core) mutable {
        auto *host = core.extensionHost();
        if (host) host->requestCatalogueArtwork(std::move(request));
        return host != nullptr;
    }, [this, route, token](Async::Result<bool> result) {
        if (!result.ok() || !*result.value) emit catalogueArtworkUpdated({route, token, {}, {}});
    });
}
void CoreClient::requestPlaybackArtwork(QString handle, std::optional<ExtensionArtwork::CachedRendition> cached)
{
    post([handle, cached = std::move(cached)](AppCore &core) mutable {
        core.extensionHost()->requestPlaybackArtwork(handle, std::move(cached));
    });
}
void CoreClient::closeCatalogue(QString route)
{
    post([route](AppCore &core) { if (auto *host = core.extensionHost()) host->closeCatalogueRoute(route); });
}
void CoreClient::submitDirectCatalogueAction(QObject *context, ExtensionCatalogue::DirectActionSelection selection,
                                             std::function<void(QJsonObject)> reply)
{
    QObject *target = context ? context : this;
    Q_ASSERT(target->thread() == thread());
    const QPointer<QObject> interest(target);
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [receiver = QPointer(this), interest, settled, reply = std::move(reply)](QJsonObject res) {
        if (!receiver || settled->exchange(true, std::memory_order_acq_rel)) return;
        QMetaObject::invokeMethod(receiver, [interest, reply, res = std::move(res)]() mutable {
            if (interest && reply) reply(std::move(res));
        }, Qt::QueuedConnection);
    };
    query(target, [selection = std::move(selection), finish](AppCore &core) mutable {
        core.submitDirectCatalogueAction(std::move(selection), finish);
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) {
            finish({{QStringLiteral("error"), result.error.message.isEmpty()
                ? QStringLiteral("Runtime is unavailable.") : result.error.message}});
        }
    });
}
void CoreClient::approveExtensionUpdate(QObject *context, QString id, QStringList optionalGrants,
                                        std::function<void(bool, QString)> done)
{
    QObject *target = context ? context : this;
    Q_ASSERT(target->thread() == thread());
    const QPointer<QObject> interest(target);
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [receiver = QPointer(this), interest, settled, done = std::move(done)](bool ok, QString err) {
        if (!receiver || settled->exchange(true, std::memory_order_acq_rel)) return;
        QMetaObject::invokeMethod(receiver, [interest, done, ok, err = std::move(err)]() mutable {
            if (interest && done) done(ok, std::move(err));
        }, Qt::QueuedConnection);
    };
    query(target, [id = std::move(id), optionalGrants = std::move(optionalGrants), finish](AppCore &core) mutable {
        if (auto *host = core.extensionHost())
            host->approveUpdate(id, optionalGrants, finish);
        else
            finish(false, QStringLiteral("Extension host is unavailable."));
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) {
            finish(false, result.error.message.isEmpty()
                ? QStringLiteral("Runtime is unavailable.") : result.error.message);
        }
    });
}
void CoreClient::listExtensionAccounts(QObject *context, QString id,
                                       std::function<void(Async::Result<QVector<ExtensionAccountEntry>>)> done)
{
    QObject *target = context ? context : this;
    Q_ASSERT(target->thread() == thread());
    const QPointer<QObject> interest(target);
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [receiver = QPointer(this), interest, settled, done = std::move(done)]
        (Async::Result<QVector<ExtensionAccountEntry>> res) {
        if (!receiver || settled->exchange(true, std::memory_order_acq_rel)) return;
        QMetaObject::invokeMethod(receiver, [interest, done, res = std::move(res)]() mutable {
            if (interest && done) done(std::move(res));
        }, Qt::QueuedConnection);
    };
    query(target, [id = std::move(id), finish](AppCore &core) mutable {
        if (auto *host = core.extensionHost())
            host->listAccounts(id, finish);
        else
            finish({0, 0, Async::Status::Failed, {}, {QStringLiteral("extension_unavailable"), QStringLiteral("Extension host is unavailable")}});
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) {
            finish({0, 0, result.status, {}, result.error});
        }
    });
}
void CoreClient::switchExtensionAccount(QObject *context, QString id, QString accountId, QString label, QString handle,
                                        std::function<void(Async::Result<QJsonObject>)> done)
{
    QObject *target = context ? context : this;
    Q_ASSERT(target->thread() == thread());
    const QPointer<QObject> interest(target);
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [receiver = QPointer(this), interest, settled, done = std::move(done)](Async::Result<QJsonObject> res) {
        if (!receiver || settled->exchange(true, std::memory_order_acq_rel)) return;
        QMetaObject::invokeMethod(receiver, [interest, done, res = std::move(res)]() mutable {
            if (interest && done) done(std::move(res));
        }, Qt::QueuedConnection);
    };
    query(target, [id = std::move(id), accountId = std::move(accountId), label = std::move(label),
                   handle = std::move(handle), finish](AppCore &core) mutable {
        if (auto *host = core.extensionHost())
            host->switchAccount(id, accountId, label, handle, finish);
        else
            finish({0, 0, Async::Status::Failed, {}, {QStringLiteral("extension_unavailable"), QStringLiteral("Extension host is unavailable")}});
        return QJsonObject{};
    }, [finish](Async::Result<QJsonObject> result) {
        if (!result.ok()) finish(result);
    });
}
void CoreClient::showWindow() { post(CoreCommand{.kind = CoreCommand::Kind::ShowWindow}); }
void CoreClient::releaseWindow() { post(CoreCommand{.kind = CoreCommand::Kind::ReleaseWindow}); }
void CoreClient::quit() { post(CoreCommand{.kind = CoreCommand::Kind::Quit}); }

void CoreClient::acceptSnapshot(PlayerSnapshot snapshot)
{
    if (!m_stateSubscribed) return;
    if (snapshot.revision < m_snapshot.revision) return;
    const PlayerSnapshot old = std::move(m_snapshot);
    m_snapshot = std::move(snapshot);
    const auto &current = m_snapshot;
    if (old.queue.resetSerial != current.queue.resetSerial) emit m_player->queueReset();
    else if (old.queue.revision != current.queue.revision) emit m_player->queueChanged();
    else if (old.queue.contentRevision != current.queue.contentRevision) {
        QVector<int> rows; rows.reserve(current.queue.tracks.size());
        for (qsizetype i = 0; i < current.queue.tracks.size(); ++i) rows.append(static_cast<int>(i));
        emit m_player->queueTracksChanged(rows);
    }
    if (old.currentIndexSerial != current.currentIndexSerial)
        emit m_player->currentIndexChanged(current.queue.currentIndex, current.userInitiated);
    if (old.currentTrackSerial != current.currentTrackSerial) {
        if (current.currentTrack.path.isEmpty()) emit m_player->playbackCleared();
        else emit m_player->currentTrackChanged(current.currentTrack, current.notifyScrobbler);
    } else if (old.currentTrackUpdateSerial != current.currentTrackUpdateSerial
               || old.unverifiedRendition != current.unverifiedRendition) {
        emit m_player->currentTrackUpdated(current.currentTrack);
    }
    if (old.queue.playNextInsertIndex != current.queue.playNextInsertIndex) emit m_player->playNextRangeChanged();
    if (old.volume != current.volume) emit m_player->volumeChanged(current.volume);
    if (old.repeatMode != current.repeatMode) emit m_player->repeatModeChanged(current.repeatMode);
    if (old.shuffleMode != current.shuffleMode) emit m_player->shuffleModeChanged(current.shuffleMode);
    if (old.libraryShufflePercent != current.libraryShufflePercent) emit m_player->libraryShufflePercentChanged(current.libraryShufflePercent);
    if (old.radioShufflePercent != current.radioShufflePercent) emit m_player->radioShufflePercentChanged(current.radioShufflePercent);
    if (old.radioActive != current.radioActive) emit m_player->radioActiveChanged(current.radioActive);
    if (old.radioLoading != current.radioLoading) emit radioLoadingChanged(current.radioLoading);
    if (old.dynamicQueueHasMore != current.dynamicQueueHasMore
        || old.dynamicQueueLoading != current.dynamicQueueLoading
        || old.dynamicQueueIsGenerated != current.dynamicQueueIsGenerated) {
        emit dynamicQueueStateChanged(current.dynamicQueueHasMore, current.dynamicQueueLoading);
    }
    if (old.queueAutoplay != current.queueAutoplay) {
        emit queueAutoplayChanged(current.queueAutoplay);
    }
    if (old.stopAfter.mode != current.stopAfter.mode || old.stopAfter.remainingMs != current.stopAfter.remainingMs
        || old.stopAfter.remainingCompletions != current.stopAfter.remainingCompletions) emit m_player->stopAfterChanged();
    if (old.state != current.state) emit m_backend->stateChanged(current.state);
    if (old.positionMs != current.positionMs) emit m_backend->positionChanged(current.positionMs);
    if (old.durationMs != current.durationMs) emit m_backend->durationChanged(current.durationMs);
    if (old.technicalInfo != current.technicalInfo) emit m_backend->technicalInfoChanged(current.technicalInfo);
    if (!(old.output == current.output)) emit m_backend->outputStatusChanged();
    if (old.takeoverRequestId != current.takeoverRequestId && current.pendingDsdTakeover)
        emit m_player->dsdTakeoverRequested(current.pendingDsdTakeover->track, current.pendingDsdTakeover->device);
    if (old.playbackArtwork != current.playbackArtwork) emit playbackArtworkChanged();
    emit snapshotChanged(current);
}

ScrobbleDestinationSet CoreClient::scrobbleDestinations() const
{
    const auto settings = m_environment.scrobbleSettings ? m_environment.scrobbleSettings : m_environment.librarySettings;
    return ScrobbleDestinationConfig::load([settings](const QString &key) {
        return settings ? settings->setting(key) : QString();
    });
}

QString CoreClient::retainedLastFmApplicationSetting(const QString &key) const
{
    const bool isApiKey = (key == QLatin1String("lastfm.apiKey"));
    const bool isSecret = (key == QLatin1String("lastfm.sharedSecret"));
    if (!isApiKey && !isSecret) return {};
    if (m_environment.scrobbleDelivery.legacyBridge && m_environment.selectedHistory) {
        return isApiKey ? m_environment.retainedLastFmApplication.apiKey.trimmed()
                        : m_environment.retainedLastFmApplication.sharedSecret.trimmed();
    }
    if (m_environment.scrobbleSettings && m_environment.librarySettings
        && m_environment.scrobbleSettings != m_environment.librarySettings) {
        return m_environment.librarySettings->setting(key).trimmed();
    }
    return {};
}

CoreClient::LastFmApplicationFallback CoreClient::lastFmApplicationFallback(const QString &key) const
{
    const bool isApiKey = (key == QLatin1String("lastfm.apiKey"));
    const bool isSecret = (key == QLatin1String("lastfm.sharedSecret"));
    if (!isApiKey && !isSecret) return LastFmApplicationFallback::None;
    if (!retainedLastFmApplicationSetting(key).isEmpty()) {
        return LastFmApplicationFallback::RetainedProfile;
    }
    const char *envVar = isApiKey ? "LASTFM_API_KEY" : "LASTFM_SHARED_SECRET";
    if (!QString::fromLocal8Bit(qgetenv(envVar)).trimmed().isEmpty()) {
        return LastFmApplicationFallback::Environment;
    }
    const std::string buildDefault = isApiKey ? LastFmCredentials::defaultApiKey()
                                              : LastFmCredentials::defaultSharedSecret();
    if (!QString::fromStdString(buildDefault).trimmed().isEmpty()) {
        return LastFmApplicationFallback::BuiltInDefault;
    }
    return LastFmApplicationFallback::None;
}

QString CoreClient::scrobbleApplicationSetting(const QString &key) const
{
    if (key != QLatin1String("lastfm.apiKey") && key != QLatin1String("lastfm.sharedSecret")) {
        return {};
    }
    const auto operational = m_environment.scrobbleSettings ? m_environment.scrobbleSettings : m_environment.librarySettings;
    const QString configured = operational ? operational->setting(key) : QString();
    if (!configured.isEmpty()) return configured;
    return retainedLastFmApplicationSetting(key);
}

QPair<QString, QString> CoreClient::lastFmApplicationCredentials() const
{
    QString key = scrobbleApplicationSetting(QStringLiteral("lastfm.apiKey")).trimmed();
    if (key.isEmpty()) key = QString::fromLocal8Bit(qgetenv("LASTFM_API_KEY")).trimmed();
    if (key.isEmpty()) key = QString::fromStdString(LastFmCredentials::defaultApiKey()).trimmed();
    QString secret = scrobbleApplicationSetting(QStringLiteral("lastfm.sharedSecret")).trimmed();
    if (secret.isEmpty()) secret = QString::fromLocal8Bit(qgetenv("LASTFM_SHARED_SECRET")).trimmed();
    if (secret.isEmpty()) secret = QString::fromStdString(LastFmCredentials::defaultSharedSecret()).trimmed();
    return {key, secret};
}

void CoreClient::removeScrobbleDestination(const QString &id, LibraryWriter &writer)
{
    using Stage = ScrobbleRemovalStatus::Stage;
    if (!ScrobbleDestinationConfig::isCustomId(id)) return;
    const auto pending = m_scrobbleRemovals.constFind(id);
    if (pending != m_scrobbleRemovals.cend() && pending->stage == Stage::Removing) return;
    acceptScrobbleRemoval(id, {Stage::Removing});
    // Drain accepted History-tab writes before the runtime deletes delivery rows.
    const auto store = writer.usesSelectedHistory() ? LibraryWriter::Store::ScrobbleDelivery : LibraryWriter::Store::History;
    writer.write(this, 0, store,
        [](LibraryWriter::Stores &, QString &) { return true; },
        [this, id](Async::Result<bool> barrier) {
            if (!barrier.ok()) {
                acceptScrobbleRemoval(id, {Stage::HistoryQueueFailed});
                return;
            }
            post([id](AppCore &core) { core.removeScrobbleDestination(id); });
        });
}

void CoreClient::acceptScrobbleRemoval(const QString &id, ScrobbleRemovalStatus status)
{
    if (status.stage == ScrobbleRemovalStatus::Stage::Removed) m_scrobbleRemovals.remove(id);
    else m_scrobbleRemovals.insert(id, status);
    emit scrobbleRemovalChanged(id, status);
}
