#include "domain/PortableMatch.h"
#include "ipc/PortableReply.h"
#include "runtime/CoreClient.h"

#include "domain/DomainCommands.h"
#include "extensions/ExtensionHost.h"

#include "app/AppCore.h"
#include "db/Database.h"
#include "db/SettingsMirror.h"
#include "native/Crypto.h"
#include "native/Utf8.h"
#include "runtime/CoreErrorClassify.h"
#include "runtime/LibraryWriter.h"
#include "runtime/OutputController.h"
#include "runtime/QueueSession.h"
#include "scrobble/LastFmCredentials.h"

#include <algorithm>
#include <cstdlib>
#include <unordered_set>

namespace {
std::string envTrimmed(const char *name)
{
    const char *raw = std::getenv(name);
    if (!raw) return {};
    return muzaiten::native::trimUnicode(raw);
}
} // namespace

BackendClient::BackendClient(CoreClient &client) : m_client(client) {}
PlayerClient::PlayerClient(CoreClient &client) : m_client(client) {}

PlaybackBackend::State BackendClient::state() const { return m_client.snapshot().state; }
bool BackendClient::hasSource() const { return m_client.snapshot().hasSource; }
std::int64_t BackendClient::position() const { return m_client.snapshot().positionMs; }
std::int64_t BackendClient::duration() const { return m_client.snapshot().durationMs; }
OutputStatus BackendClient::outputStatus() const { return m_client.snapshot().output; }
PlaybackBackend::DsdSupport BackendClient::dsdSupport() const { return m_client.snapshot().dsdSupport; }
bool BackendClient::supportsSharedEndpoint() const { return m_client.snapshot().supportsSharedEndpoint; }
void BackendClient::pause() { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Pause}); }
void BackendClient::resume() { m_client.player()->play(); }
void BackendClient::stop() { m_client.player()->stop(); }
void BackendClient::seek(std::int64_t position) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::Seek, .number = position}); }
void BackendClient::setVolume(double volume) { m_client.player()->setVolume(volume); }
void BackendClient::setProfile(const PlaybackProfile &profile)
{
    CoreCommand command{.kind = CoreCommand::Kind::ApplyPlaybackProfile};
    command.profile = profile; m_client.post(std::move(command));
}
Async::RequestId BackendClient::sharedEndpoints(const std::string &sink, muzaiten::native::AliveToken context,
    std::function<void(Async::Result<std::vector<OutputEndpoint>>)> done)
{
    return m_client.queryValue(std::move(context), [sink](AppCore &core) {
        return core.backend()->sharedEndpoints(sink);
    }, std::move(done));
}

BackendClient *PlayerClient::backend() const { return m_client.backend(); }
const std::vector<Track> &PlayerClient::queue() const { return m_client.snapshot().queue.trackList(); }
int PlayerClient::queueIndex() const { return m_client.snapshot().queue.currentIndex; }
int PlayerClient::playNextInsertIndex() const { return m_client.snapshot().queue.playNextInsertIndex; }
std::string PlayerClient::currentOccurrenceId() const { return m_client.snapshot().queue.currentOccurrenceId; }
std::string PlayerClient::playNextBoundaryOccurrenceId() const { return m_client.snapshot().queue.playNextBoundaryOccurrenceId; }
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
    const auto &tracks = queue.trackList();
    if (row < 0 || static_cast<std::size_t>(row) >= tracks.size())
        return {queue.revision, row, {}, {}, m_client.environment().storeGeneration};
    const auto &track = tracks.at(static_cast<std::size_t>(row));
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
Async::RequestId PlayerClient::playOccurrence(const std::string &occurrenceId, bool notify, bool paused,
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
Async::RequestId PlayerClient::pauseInstance(const std::string &playInstanceId, bool global)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::Pause};
    cmd.expectedPlayInstanceId = playInstanceId;
    cmd.globalTransport = global;
    return m_client.post(std::move(cmd));
}
Async::RequestId PlayerClient::nextFromInstance(const std::string &playInstanceId, bool global)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::Next};
    cmd.expectedPlayInstanceId = playInstanceId;
    cmd.globalTransport = global;
    return m_client.post(std::move(cmd));
}
Async::RequestId PlayerClient::seekInstance(std::int64_t positionMs, const std::string &playInstanceId, bool global)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::Seek};
    cmd.number = positionMs;
    cmd.expectedPlayInstanceId = playInstanceId;
    cmd.globalTransport = global;
    return m_client.post(std::move(cmd));
}
Async::RequestId PlayerClient::resolveDsdTakeoverPrompt(std::uint64_t requestId, bool accepted)
{
    CoreCommand cmd{.kind = CoreCommand::Kind::ResolveDsdTakeover};
    cmd.number = static_cast<std::int64_t>(requestId);
    cmd.flag = accepted;
    return m_client.post(std::move(cmd));
}
void PlayerClient::seekRelative(std::int64_t offset) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SeekRelative, .number = offset}); }
void PlayerClient::setVolume(double volume) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetVolume, .real = volume}); }
void PlayerClient::setRepeatMode(RepeatMode mode) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetRepeatMode, .number = static_cast<int>(mode)}); }
void PlayerClient::setShuffleMode(ShuffleMode mode) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetShuffleMode, .number = static_cast<int>(mode)}); }
void PlayerClient::setLibraryShufflePercent(int value) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetLibraryShufflePercent, .number = value}); }
void PlayerClient::setRadioShufflePercent(int value) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetRadioShufflePercent, .number = value}); }
void PlayerClient::setRadioActive(bool value) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetRadioActive, .flag = value}); }
void PlayerClient::appendAndPlay(const Track &track) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::AppendAndPlay, .tracks = {track}}); }
void PlayerClient::playTracksNext(const std::vector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::PlayTracksNext, .tracks = tracks}); }
void PlayerClient::appendTracks(const std::vector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::AppendTracks, .tracks = tracks}); }
void PlayerClient::injectTracks(const std::vector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::InjectTracks, .tracks = tracks}); }
void PlayerClient::insertTracksAt(int destination, const std::vector<Track> &tracks)
{
    CoreCommand command{.kind = CoreCommand::Kind::InsertTracksAt, .tracks = tracks};
    command.destination = destination;
    m_client.post(std::move(command));
}
void PlayerClient::moveRows(const std::vector<int> &rows, int destination)
{
    CoreCommand command{.kind = CoreCommand::Kind::MoveRows};
    const auto &queue = m_client.snapshot().queue;
    command.row.queueRevision = queue.revision;
    std::unordered_set<int> movedSet;
    for (int row : rows) {
        command.rows.push_back(rowRef(row));
        movedSet.insert(row);
    }
    command.destination = destination;
    const auto &tracks = queue.trackList();
    if (destination == 0) {
        command.moveTargetKind = CoreCommand::MoveTargetKind::BeforeStart;
    } else if (destination > 0 && static_cast<std::size_t>(destination) <= tracks.size()) {
        int anchorIdx = destination - 1;
        while (anchorIdx >= 0 && movedSet.contains(anchorIdx)) {
            --anchorIdx;
        }
        if (anchorIdx >= 0 && !tracks.at(static_cast<std::size_t>(anchorIdx)).queueOccurrenceId.empty()) {
            command.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
            command.afterOccurrenceId = tracks.at(static_cast<std::size_t>(anchorIdx)).queueOccurrenceId;
        } else if (anchorIdx < 0) {
            command.moveTargetKind = CoreCommand::MoveTargetKind::BeforeStart;
        }
    }
    m_client.post(std::move(command));
}
Async::RequestId PlayerClient::moveOccurrences(const std::vector<std::string> &occurrenceIds, const std::string &afterOccurrenceId,
                                               bool beforeStart)
{
    CoreCommand command{.kind = CoreCommand::Kind::MoveRows};
    for (const std::string &occ : occurrenceIds) {
        RowRef ref;
        ref.occurrenceId = occ;
        command.rows.push_back(std::move(ref));
    }
    if (beforeStart) {
        command.moveTargetKind = CoreCommand::MoveTargetKind::BeforeStart;
    } else {
        command.moveTargetKind = CoreCommand::MoveTargetKind::AfterOccurrence;
        command.afterOccurrenceId = afterOccurrenceId;
    }
    return m_client.post(std::move(command));
}
void PlayerClient::removeRows(const std::vector<int> &rows)
{
    CoreCommand command{.kind = CoreCommand::Kind::RemoveRows};
    command.row.queueRevision = m_client.snapshot().queue.revision;
    for (int row : rows) command.rows.push_back(rowRef(row));
    m_client.post(std::move(command));
}
Async::RequestId PlayerClient::removeOccurrences(const std::vector<std::string> &occurrenceIds)
{
    CoreCommand command{.kind = CoreCommand::Kind::RemoveRows};
    for (const std::string &occ : occurrenceIds) {
        RowRef ref;
        ref.occurrenceId = occ;
        command.rows.push_back(std::move(ref));
    }
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::refreshRadioPicksBelow(const std::string &occurrenceId)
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
void PlayerClient::patchTracksFromMetadata(const std::vector<Track> &tracks) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::PatchTracks, .tracks = tracks}); }
void PlayerClient::markTracksMissing(const std::vector<std::string> &paths) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::MarkMissing, .paths = paths}); }
void PlayerClient::updateTrackRating(const std::string &path, int rating, bool user, const std::string &recordingSubject,
                                     const std::optional<ExtensionTrackOwnerKey> &ownerKey)
{
    m_client.post(CoreCommand{.kind = CoreCommand::Kind::UpdateRating, .text = path, .subject = recordingSubject,
                              .ownerKey = ownerKey, .number = rating, .flag = user});
}
void PlayerClient::applyRatingSync(const std::string &path, int rating)
{ m_client.post(CoreCommand{.kind = CoreCommand::Kind::ApplyRatingSync, .text = path, .number = rating}); }
void PlayerClient::resetQueue(const std::vector<Track> &tracks, int index, int boundary)
{ m_client.post(CoreCommand{.kind = CoreCommand::Kind::ResetQueue, .tracks = tracks, .index = index, .boundary = boundary}); }
Async::RequestId PlayerClient::replaceQueueAbsolute(const std::vector<Track> &tracks, int index, int boundary)
{
    CoreCommand command{.kind = CoreCommand::Kind::ReplaceQueueAbsolute, .tracks = tracks,
                        .index = index, .boundary = boundary};
    command.resetIntent = PlayerCore::QueueResetIntent::IntentionalReplace;
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::replaceQueueDerived(const std::vector<Track> &tracks,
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
Async::RequestId PlayerClient::applyPlaylistDiff(const std::vector<Track> &tracks,
                                                 Async::Revision expectedQueueRevision,
                                                 Async::Revision expectedPlaylistRevision,
                                                 const std::string &revisionLabel)
{
    CoreCommand command{.kind = CoreCommand::Kind::ApplyPlaylistDiff, .tracks = tracks, .text = revisionLabel};
    command.expectedQueueRevision = expectedQueueRevision;
    command.expectedPlaylistRevision = expectedPlaylistRevision;
    return m_client.post(std::move(command));
}
Async::RequestId PlayerClient::restorePlaylistRevision(const std::vector<Track> &tracks,
                                                       Async::Revision expectedPlaylistRevision,
                                                       const std::string &revisionLabel)
{
    CoreCommand command{.kind = CoreCommand::Kind::RestorePlaylistRevision, .tracks = tracks, .text = revisionLabel};
    command.expectedPlaylistRevision = expectedPlaylistRevision;
    return m_client.post(std::move(command));
}
void PlayerClient::replaceAndPlay(const std::vector<Track> &tracks, int index, bool notify, bool paused, bool jump, bool user)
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
{ m_client.post(CoreCommand{.kind = CoreCommand::Kind::ResolveDsdTakeover, .number = static_cast<std::int64_t>(m_client.snapshot().takeoverRequestId), .flag = accepted}); }
void PlayerClient::setPendingDsdResumePosition(std::int64_t position) { m_client.post(CoreCommand{.kind = CoreCommand::Kind::SetPendingDsdResumePosition, .number = position}); }

CoreClient::CoreClient(RuntimeHost &host)
    : CoreClient(host, PlayerCore::defaultActorId())
{
}

CoreClient::CoreClient(RuntimeHost &host, std::string actorId)
    : m_loop(&muzaiten::native::EventLoop::requireCurrent())
    , m_host(&host)
    , m_hostAlive(host.aliveToken())
    , m_actorId(actorId.empty() ? PlayerCore::defaultActorId() : std::move(actorId))
    , m_player(std::make_unique<PlayerClient>(*this))
    , m_backend(std::make_unique<BackendClient>(*this))
{
    const auto alive = m_alive.token();
    const auto forward = [&](auto &srcSignal, auto CoreClient::*dstMember) {
        m_hostConns.push_back(srcSignal.connectScoped(alive, [this, dstMember](auto... args) {
            (this->*dstMember)(std::move(args)...);
        }));
    };

    m_hostConns.push_back(host.environmentReady.connectScoped(alive, [this](RuntimeEnvironment environment) {
        m_environment = std::move(environment);
        m_serviceRouting = m_environment.serviceRouting ? m_environment.serviceRouting : ServiceRoutingTable::empty();
        environmentReady(m_environment);
        serviceRoutingChanged(m_serviceRouting);
    }));
    m_hostConns.push_back(host.ready.connectScoped(alive, [this] {
        m_ready = true;
        if (m_queueSnapshotsRequested && !m_queueSnapshotsLoaded && !m_queueSnapshotsRequestPending) {
            requestQueueSnapshots();
        }
        ready();
    }));
    m_hostConns.push_back(host.stopped.connectScoped(alive, [this](bool) {
        m_ready = false;
        m_queueSnapshotsRequestPending = false;
    }));
    m_hostConns.push_back(host.snapshotChanged.connectScoped(alive, [this](const PlayerSnapshot &snapshot) {
        acceptSnapshot(snapshot);
    }));
    forward(host.commandFinished, &CoreClient::commandFinished);
    forward(host.commandMilestone, &CoreClient::commandMilestone);
    forward(host.notice, &CoreClient::notice);
    forward(host.showWindowRequested, &CoreClient::showWindowRequested);
    forward(host.releaseWindowRequested, &CoreClient::releaseWindowRequested);
    forward(host.quitRequested, &CoreClient::quitRequested);
    m_hostConns.push_back(host.playerEvent.connectScoped(alive, [this](const std::string &event, Track track, std::string detail, std::string code) {
        if (event == "unresolvable") m_player->trackUnresolvable(track);
        else if (event == "skipped") m_player->trackStartSkipped(track, detail, code);
        else if (event == "error") m_backend->errorOccurred(detail);
        else if (event == "stop-after") m_player->stopAfterTriggered();
    }));
    forward(host.scrobbleCredentialsChanged, &CoreClient::scrobbleCredentialsChanged);
    m_hostConns.push_back(host.scrobbleRemovalChanged.connectScoped(alive, [this](const std::string &id, ScrobbleRemovalStatus status) {
        acceptScrobbleRemoval(id, status);
    }));
    forward(host.lastFmAuthenticationUrlReady, &CoreClient::lastFmAuthenticationUrlReady);
    forward(host.lastFmAuthenticationSucceeded, &CoreClient::lastFmAuthenticationSucceeded);
    forward(host.lastFmAuthenticationFailed, &CoreClient::lastFmAuthenticationFailed);
    forward(host.scrobbleTokenValidated, &CoreClient::scrobbleTokenValidated);
    forward(host.scrobbleBacklogProcessed, &CoreClient::scrobbleBacklogProcessed);
    forward(host.scrobbleSubmissionFailed, &CoreClient::scrobbleSubmissionFailed);
    forward(host.scrobbleDestinationDisabled, &CoreClient::scrobbleDestinationDisabled);
    forward(host.extensionsChanged, &CoreClient::extensionsChanged);
    m_hostConns.push_back(host.serviceRoutingChanged.connectScoped(alive, [this](std::shared_ptr<const ServiceRoutingTable> routing) {
        const auto next = routing ? std::move(routing) : ServiceRoutingTable::empty();
        if (m_serviceRouting && *m_serviceRouting == *next) return;
        m_serviceRouting = std::move(next);
        serviceRoutingChanged(m_serviceRouting);
    }));
    forward(host.catalogueUpdated, &CoreClient::catalogueUpdated);
    forward(host.catalogueArtworkUpdated, &CoreClient::catalogueArtworkUpdated);
    forward(host.playbackArtworkReady, &CoreClient::playbackArtworkReady);
    forward(host.servicesChanged, &CoreClient::servicesChanged);
    forward(host.scanProgress, &CoreClient::scanProgress);
    forward(host.scanFinished, &CoreClient::scanFinished);
    forward(host.localCatalogueChanged, &CoreClient::localCatalogueChanged);
    forward(host.recoveryFolderChanged, &CoreClient::recoveryFolderChanged);
    forward(host.scanBusyChanged, &CoreClient::scanBusyChanged);
    forward(host.libraryChanged, &CoreClient::libraryChanged);
    forward(host.playlistsChanged, &CoreClient::playlistsChanged);
    m_hostConns.push_back(host.queueSnapshotsChanged.connectScoped(alive, [this](muzaiten::native::Json snapshots) {
        const bool changed = !m_queueSnapshotsLoaded || m_queueSnapshots != snapshots;
        m_queueSnapshots = std::move(snapshots);
        m_queueSnapshotsLoaded = true;
        m_queueSnapshotsRequested = false;
        if (changed) queueSnapshotsChanged();
    }));
    forward(host.tracksCommitted, &CoreClient::tracksCommitted);
    forward(host.tracksMarkedMissing, &CoreClient::tracksMarkedMissing);
    forward(host.importMpdProgress, &CoreClient::importMpdProgress);
    forward(host.importMpdFinished, &CoreClient::importMpdFinished);
    forward(host.importPlaylistsCreated, &CoreClient::importPlaylistsCreated);
    forward(host.importPlaylistItemsAppended, &CoreClient::importPlaylistItemsAppended);
    forward(host.importPlaylistFinished, &CoreClient::importPlaylistFinished);
    forward(host.importDropFinished, &CoreClient::importDropFinished);
    forward(host.ratingChanged, &CoreClient::ratingChanged);
    forward(host.ratingQueueChanged, &CoreClient::ratingQueueChanged);
    forward(host.ratingProgress, &CoreClient::ratingProgress);
    forward(host.ratingFinished, &CoreClient::ratingFinished);
    forward(host.albumRatingChanged, &CoreClient::albumRatingChanged);
    forward(host.coreRatingsChanged, &CoreClient::coreRatingsChanged);
    forward(host.analysisStatusChanged, &CoreClient::analysisStatusChanged);
    forward(host.analysisFinished, &CoreClient::analysisFinished);
    forward(host.semanticStatusFinished, &CoreClient::semanticStatusFinished);
    forward(host.semanticModelProgress, &CoreClient::semanticModelProgress);
    forward(host.semanticModelFinished, &CoreClient::semanticModelFinished);
    forward(host.backfillStatusChanged, &CoreClient::backfillStatusChanged);
    forward(host.featureIndexMaintenanceFinished, &CoreClient::featureIndexMaintenanceFinished);
}

CoreClient::~CoreClient()
{
    m_alive.invalidate();
    m_hostConns.clear();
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
        playbackIntentChanged();
        break;
    case Kind::PlayAt:
        if (command.userInitiated) playbackIntentChanged();
        break;
    case Kind::PlayTracksNext:
        if (m_snapshot.queue.currentIndex < 0 && !command.tracks.empty()) playbackIntentChanged();
        break;
    default:
        break;
    }
    if (command.envelope.actorId.empty()) {
        command.envelope.actorId = m_actorId;
    }
    if (!command.envelope.accessTier.has_value()) {
        command.envelope.accessTier = m_accessTier;
    }
    if (m_autoStampGeneration && command.storeGeneration.empty() && command.envelope.storeGeneration.empty()) {
        std::string gen = m_environment.storeGeneration;
        if (gen.empty() && hasHost()) gen = m_host->storeGeneration();
        command.storeGeneration = gen;
        command.envelope.storeGeneration = gen;
    }
    const auto request = ++m_nextRequest;
    if (!hasHost()) {
        const std::uint64_t cmdId = command.envelope.commandId != 0 ? command.envelope.commandId : request;
        return {CommandAdmission::Status::Refused, request, cmdId, 0, 0, command.envelope.actorId, {},
                {"runtime_gone", "Runtime is unavailable"}, false};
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
    query(m_alive.token(), [](AppCore &core) {
        if (core.queueSession() && core.queueSession()->requestCoreSnapshots()) return muzaiten::native::Json{};
        return core.queueSession() ? core.queueSession()->loadQueueSnapshotsRoot() : muzaiten::native::Json::object();
    }, [this](Async::Result<muzaiten::native::Json> result) {
        m_queueSnapshotsRequestPending = false;
        if (!result.ok() || !result.value || result.value->is_null()) return;
        const bool changed = !m_queueSnapshotsLoaded || m_queueSnapshots != *result.value;
        m_queueSnapshots = std::move(*result.value);
        m_queueSnapshotsLoaded = true;
        if (changed) queueSnapshotsChanged();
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
        playbackIntentChanged();
        break;
    case Kind::PlayAt:
        if (command.userInitiated) playbackIntentChanged();
        break;
    case Kind::PlayTracksNext:
        if (m_snapshot.queue.currentIndex < 0 && !command.tracks.empty()) playbackIntentChanged();
        break;
    default:
        break;
    }
    if (command.envelope.actorId.empty()) {
        command.envelope.actorId = m_actorId;
    }
    if (!command.envelope.accessTier.has_value()) {
        command.envelope.accessTier = m_accessTier;
    }
    if (m_autoStampGeneration && command.storeGeneration.empty() && command.envelope.storeGeneration.empty()) {
        std::string gen = m_environment.storeGeneration;
        if (gen.empty() && hasHost()) gen = m_host->storeGeneration();
        command.storeGeneration = gen;
        command.envelope.storeGeneration = gen;
    }
    const auto request = ++m_nextRequest;
    if (hasHost()) m_host->enqueue(request, std::move(command));
    else muzaiten::native::postGuarded(*m_loop, m_alive.token(), [this, request] {
        commandFinished({request, 0, Async::Status::Canceled, {"runtime_gone", "Runtime is unavailable"}});
    });
    return request;
}

Async::RequestId CoreClient::query(muzaiten::native::AliveToken context, std::function<muzaiten::native::Json(AppCore &)> work,
                                   std::function<void(Async::Result<muzaiten::native::Json>)> done)
{
    const auto request = ++m_nextRequest;
    const auto receiver = !context.isEmpty() ? std::move(context) : m_alive.token();
    if (hasHost()) m_host->enqueueWork(request, receiver, std::move(work), std::move(done));
    else {
        muzaiten::native::postGuarded(*m_loop, receiver, [done = std::move(done), request] {
            if (done) done({request, 0, Async::Status::Canceled, {},
                {"runtime_gone", "Runtime is unavailable"}});
        });
    }
    return request;
}
Async::RequestId CoreClient::post(std::function<void(AppCore &)> work)
{
    return query(m_alive.token(), [work = std::move(work)](AppCore &core) { work(core); return muzaiten::native::Json::object(); },
                 [this](Async::Result<muzaiten::native::Json> reply) {
        commandFinished({reply.request, reply.revision, reply.status, reply.error});
    });
}
Async::RequestId CoreClient::barrier(muzaiten::native::AliveToken context, std::function<void()> done)
{
    return query(std::move(context), [](AppCore &) { return muzaiten::native::Json::object(); },
                 [done = std::move(done)](Async::Result<muzaiten::native::Json>) { if (done) done(); });
}
void CoreClient::sendCatalogue(std::string route, std::uint64_t serial, std::function<void(ExtensionHost &)> work)
{
    queryValue(m_alive.token(), [work = std::move(work)](AppCore &core) {
        auto *host = core.extensionHost();
        if (host) work(*host);
        return host != nullptr;
    }, [this, route, serial](Async::Result<bool> result) {
        if (result.ok() && *result.value) return;
        catalogueUpdated({route, serial, {0, 0, Async::Status::Failed, {},
            {"extension_unavailable", {}}}});
    });
}
void CoreClient::importPortable(muzaiten::native::AliveToken context, muzaiten::domain::ImportPortable command,
    std::function<void(muzaiten::native::Json)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    const auto finish = [loop, alive, interest, done = std::move(done)](muzaiten::native::Json result) {
        if (!alive.alive() || !interest.alive()) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, result = std::move(result)] {
            if (interest.alive() && done) done(result);
        });
    };
    query(interest, [command = std::move(command), finish](AppCore &core) mutable {
        core.importPortable(core.aliveToken(), std::move(command), [finish](auto result) {
            finish(result ? IpcSocket::portableReceipt(*result) : IpcSocket::portableError(result.error()));
        });
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) finish(muzaiten::native::Json{{"error", "Portable import is unavailable"}});
    });
}

void CoreClient::matchPortable(muzaiten::native::AliveToken context, muzaiten::domain::PortableMatch match,
    std::function<void(muzaiten::native::Json)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    const auto finish = [loop, alive, interest, done = std::move(done)](muzaiten::native::Json result) {
        if (!alive.alive() || !interest.alive()) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, result = std::move(result)] {
            if (interest.alive() && done) done(result);
        });
    };
    query(interest, [match = std::move(match), finish](AppCore &core) mutable {
        core.matchPortable(core.aliveToken(), std::move(match), finish);
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) finish(muzaiten::native::Json{{"error", "Portable match is unavailable"}});
    });
}

void CoreClient::exportPortable(muzaiten::native::AliveToken context, muzaiten::domain::ExportPortable command,
    std::function<void(muzaiten::native::Json)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    const auto finish = [loop, alive, interest, done = std::move(done)](muzaiten::native::Json result) {
        if (!alive.alive() || !interest.alive()) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, result = std::move(result)] {
            if (interest.alive() && done) done(result);
        });
    };
    query(interest, [command = std::move(command), finish](AppCore &core) mutable {
        core.exportPortable(core.aliveToken(), std::move(command), finish);
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) finish(muzaiten::native::Json{{"error", "Portable export is unavailable"}});
    });
}

void CoreClient::editGenreSettings(muzaiten::native::AliveToken context, muzaiten::domain::GenreSettingsEdit edit,
    std::function<void(std::string)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto finish = [loop, interest, done = std::move(done)](std::string error) {
        if (!interest.alive()) return;
        muzaiten::native::postGuarded(*loop, interest, [done, error = std::move(error)] {
            if (done) done(error);
        });
    };
    query(interest, [edit = std::move(edit), finish](AppCore &core) mutable {
        core.editGenreSettings(std::move(edit), core.aliveToken(), [finish](auto result) {
            finish(result ? std::string{} : result.error().detail);
        });
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) finish(result.error.message);
    });
}

void CoreClient::beginLibraryRootsUpdate(muzaiten::native::AliveToken context, std::function<void(bool)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    const auto finish = [this, loop, alive, interest, done = std::move(done)](bool fenced) {
        if (!alive.alive()) return;
        muzaiten::native::postGuarded(*loop, alive, [this, interest, done, fenced] {
            if (interest.alive() && done) {
                done(fenced);
            } else if (fenced) {
                endLibraryRootsUpdate(std::nullopt);
            }
        });
    };
    query(m_alive.token(), [finish](AppCore &core) {
        core.beginLibraryRootsUpdate([finish] { finish(true); });
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) finish(false);
    });
}

void CoreClient::endLibraryRootsUpdate(std::optional<std::vector<ScanRoot>> updated)
{
    post([updated = std::move(updated)](AppCore &core) mutable {
        core.endLibraryRootsUpdate(std::move(updated));
    });
}

void CoreClient::updateLibraryRoots(LibraryWriter &writer, std::vector<ScanRoot> existing, std::vector<ScanRoot> updated,
    bool fenceCore, muzaiten::native::AliveToken uiContext, std::function<void(Async::Result<bool>)> uiDone)
{
    struct FenceSettlement {
        CoreClient *core = nullptr;
        muzaiten::native::AliveToken coreAlive;
        bool active = false;
        void finish(std::optional<std::vector<ScanRoot>> committed)
        {
            if (!std::exchange(active, false) || !core || !coreAlive.alive()) return;
            core->endLibraryRootsUpdate(std::move(committed));
        }
        ~FenceSettlement() { finish(std::nullopt); }
    };

    const auto selfAlive = m_alive.token();
    auto *writerPtr = &writer;
    const auto writerAlive = writer.aliveToken();
    const auto ui = std::move(uiContext);
    auto submitWrite = [writerPtr, writerAlive, existing = std::move(existing), updated = std::move(updated),
        ui, uiDone = std::move(uiDone)](std::shared_ptr<FenceSettlement> fence) mutable {
        if (!writerAlive.alive()) {
            if (fence) fence->finish(std::nullopt);
            if ((ui.isEmpty() || ui.alive()) && uiDone) {
                Async::Result<bool> canceled;
                canceled.status = Async::Status::Canceled;
                canceled.error = {"writer_gone", "Library writer is unavailable"};
                uiDone(std::move(canceled));
            }
            return;
        }
        writerPtr->write({}, 1, LibraryWriter::Store::Library,
            [existing = std::move(existing), updated](LibraryWriter::Stores &stores, std::string &error) {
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
                if ((ui.isEmpty() || ui.alive()) && uiDone) uiDone(std::move(result));
            });
    };

    if (!fenceCore) {
        submitWrite({});
        return;
    }
    beginLibraryRootsUpdate(m_alive.token(), [this, selfAlive, ui, uiDone, submitWrite = std::move(submitWrite)](bool fenceReady) mutable {
        if (!fenceReady) {
            if ((ui.isEmpty() || ui.alive()) && uiDone) {
                Async::Result<bool> canceled;
                canceled.status = Async::Status::Canceled;
                canceled.error = {"runtime_gone", "Runtime is unavailable"};
                uiDone(std::move(canceled));
            }
            return;
        }
        auto fence = std::make_shared<FenceSettlement>();
        fence->core = this;
        fence->coreAlive = selfAlive;
        fence->active = true;
        submitWrite(std::move(fence));
    });
}

void CoreClient::editContentGroupPin(muzaiten::native::AliveToken context, std::int64_t groupId, const std::string &path,
    std::function<void(Async::Result<bool>)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto finish = [loop, interest, done = std::move(done)](Async::Result<bool> outcome) {
        if (!interest.alive()) return;
        muzaiten::native::postGuarded(*loop, interest, [done, outcome = std::move(outcome)]() mutable {
            if (done) done(std::move(outcome));
        });
    };
    query(interest, [groupId, path, finish](AppCore &core) mutable {
        core.editContentGroupPin(groupId, path, core.aliveToken(), [finish](muzaiten::domain::CoreResult<void> result) {
            Async::Result<bool> outcome;
            if (result) {
                outcome.status = Async::Status::Ok;
                outcome.value = true;
            } else {
                outcome.error = Async::errorFromCore(result.error(), "content_group_pin");
                outcome.status = outcome.error.kind == Async::ErrorKind::Cancelled
                    ? Async::Status::Canceled : Async::Status::Failed;
            }
            finish(std::move(outcome));
        });
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) {
            Async::Result<bool> outcome;
            outcome.request = result.request;
            outcome.revision = result.revision;
            outcome.status = result.status;
            outcome.error = result.error.kind == Async::ErrorKind::None
                ? Async::classifyStorageMessage(result.error.message, "content_group_pin")
                : std::move(result.error);
            finish(std::move(outcome));
        }
    });
}

void CoreClient::submitPlaylist(muzaiten::native::AliveToken context, muzaiten::domain::PlaylistCommand command,
    std::function<void(std::string, std::vector<std::string>, std::string)> done)
{
    if (hasHost()) m_host->enqueuePlaylist(std::move(context), muzaiten::native::randomUuidV4(),
        std::move(command), std::move(done));
    else if (done) done({}, {}, "Runtime is unavailable");
}

void CoreClient::readPair(
    muzaiten::native::AliveToken context,
    std::function<muzaiten::domain::CoreResult<void>(const muzaiten::domain::PairedRead &,
                                                     const std::function<bool()> &)> scan,
    std::function<void(Async::Result<muzaiten::domain::PairedCut>)> done)
{
    if (hasHost()) {
        m_host->enqueueReadPair(!context.isEmpty() ? std::move(context) : m_alive.token(), std::move(scan), std::move(done));
    } else if (done) {
        done({0, 0, Async::Status::Canceled, std::nullopt,
              {"runtime_gone", "Runtime is unavailable",
               Async::ErrorKind::Cancelled}});
    }
}

void CoreClient::admitLocalFiles(muzaiten::native::AliveToken context, std::vector<std::string> paths,
    std::function<void(AppCore::LocalFileAdmissionResult)> done,
    std::shared_ptr<const std::atomic_bool> cancelled)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    const auto finish = [loop, alive, interest, done = std::move(done)]
        (AppCore::LocalFileAdmissionResult result) {
        if (!alive.alive()) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, result = std::move(result)]() mutable {
            if (interest.alive() && done) done(std::move(result));
        });
    };
    query(interest, [paths = std::move(paths), finish, interest, cancelled](AppCore &core) mutable {
        auto isCancelled = [interest, cancelled]() {
            return !interest.alive()
                || (cancelled && cancelled->load(std::memory_order_acquire));
        };
        if (isCancelled()) {
            finish({{}, "Cancelled"});
            return muzaiten::native::Json::object();
        }
        core.admitLocalFiles(core.aliveToken(), std::move(paths),
            [finish, isCancelled](AppCore::LocalFileAdmissionResult result) mutable {
                if (isCancelled()) return;
                finish(std::move(result));
            }, isCancelled);
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) {
            finish({{}, result.error.message.empty()
                ? std::string("Runtime is unavailable") : result.error.message});
        }
    });
}

void CoreClient::admitExtensionTracks(muzaiten::native::AliveToken context, std::vector<Track> tracks,
    std::function<void(AppCore::LocalFileAdmissionResult)> done,
    std::shared_ptr<const std::atomic_bool> cancelled)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [loop, alive, interest, settled, done = std::move(done)]
        (AppCore::LocalFileAdmissionResult result) {
        if (!alive.alive() || settled->exchange(true, std::memory_order_acq_rel)) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, result = std::move(result)]() mutable {
            if (interest.alive() && done) done(std::move(result));
        });
    };
    query(interest, [tracks = std::move(tracks), interest, cancelled, finish](AppCore &core) mutable {
        auto isCancelled = [interest, cancelled]() {
            return !interest.alive()
                || (cancelled && cancelled->load(std::memory_order_acquire));
        };
        if (isCancelled()) {
            finish({{}, "Cancelled"});
            return muzaiten::native::Json::object();
        }
        core.admitExtensionTracks(core.aliveToken(), std::move(tracks),
            [finish, isCancelled](AppCore::LocalFileAdmissionResult result) mutable {
                if (isCancelled()) return;
                finish(std::move(result));
            }, isCancelled);
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) {
            finish({{}, result.error.message.empty()
                ? std::string("Runtime is unavailable") : result.error.message});
        }
    });
}

void CoreClient::openCatalogue(std::string route, std::uint64_t serial, std::string extension, std::string destination)
{
    sendCatalogue(route, serial, [route, serial, extension = std::move(extension), destination = std::move(destination)](ExtensionHost &host) {
        host.openCatalogueRoute(route, serial, extension, destination);
    });
}
void CoreClient::queryCatalogue(std::string route, std::uint64_t serial, ExtensionCatalogue::Query request,
                                const std::string &accountPin)
{
    sendCatalogue(route, serial, [route, serial, request = std::move(request), accountPin](ExtensionHost &host) mutable {
        host.queryCatalogueRoute(route, serial, std::move(request), accountPin);
    });
}
void CoreClient::admitCatalogue(muzaiten::native::AliveToken requester, ExtensionCatalogue::AdmissionRequest request,
                               ExtensionCatalogue::AdmissionReply reply)
{
    using namespace muzaiten::domain;
    const auto interest = !requester.isEmpty() ? std::move(requester) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    const auto finish = [loop, alive, interest, reply = std::move(reply)]
        (ExtensionCatalogue::AdmissionResult result) {
        if (!alive.alive()) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, reply, result = std::move(result)]() mutable {
            if (interest.alive() && reply) reply(std::move(result));
        });
    };
    query(m_alive.token(), [interest, request = std::move(request), finish](AppCore &core) mutable {
        if (interest.alive()) core.extensionHost()->admitCatalogue(std::move(request), finish);
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok())
            finish(std::unexpected(CoreError{CoreErrorCode::Unopened, "Catalogue runtime is unavailable"}));
    });
}
void CoreClient::closeCatalogueDetail(std::string route)
{
    post([route](AppCore &core) { if (auto *host = core.extensionHost()) host->closeCatalogueDetail(route); });
}
void CoreClient::requestCatalogueArtwork(ExtensionArtwork::RouteRequest request)
{
    const auto route = request.route;
    const auto token = request.token;
    queryValue(m_alive.token(), [request = std::move(request)](AppCore &core) mutable {
        auto *host = core.extensionHost();
        if (host) host->requestCatalogueArtwork(std::move(request));
        return host != nullptr;
    }, [this, route, token](Async::Result<bool> result) {
        if (!result.ok() || !*result.value) catalogueArtworkUpdated({route, token, {}, {}});
    });
}
void CoreClient::requestPlaybackArtwork(std::string handle, std::optional<ExtensionArtwork::CachedRendition> cached)
{
    post([handle, cached = std::move(cached)](AppCore &core) mutable {
        core.extensionHost()->requestPlaybackArtwork(handle, std::move(cached));
    });
}
void CoreClient::closeCatalogue(std::string route)
{
    post([route](AppCore &core) { if (auto *host = core.extensionHost()) host->closeCatalogueRoute(route); });
}
void CoreClient::submitDirectCatalogueAction(muzaiten::native::AliveToken context, ExtensionCatalogue::DirectActionSelection selection,
                                             std::function<void(muzaiten::native::Json)> reply)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [loop, alive, interest, settled, reply = std::move(reply)](muzaiten::native::Json res) {
        if (!alive.alive() || settled->exchange(true, std::memory_order_acq_rel)) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, reply, res = std::move(res)]() mutable {
            if (interest.alive() && reply) reply(std::move(res));
        });
    };
    query(interest, [selection = std::move(selection), finish](AppCore &core) mutable {
        core.submitDirectCatalogueAction(std::move(selection), finish);
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) {
            const std::string msg = result.error.message.empty()
                ? std::string("Runtime is unavailable.") : result.error.message;
            finish(muzaiten::native::Json{{"error", msg}});
        }
    });
}
void CoreClient::approveExtensionUpdate(muzaiten::native::AliveToken context, std::string id, std::vector<std::string> optionalGrants,
                                        std::function<void(bool, std::string)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [loop, alive, interest, settled, done = std::move(done)](bool ok, std::string err) {
        if (!alive.alive() || settled->exchange(true, std::memory_order_acq_rel)) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, ok, err = std::move(err)]() mutable {
            if (interest.alive() && done) done(ok, std::move(err));
        });
    };
    query(interest, [id = std::move(id), optionalGrants = std::move(optionalGrants), finish](AppCore &core) mutable {
        if (auto *host = core.extensionHost())
            host->approveUpdate(id, optionalGrants, finish);
        else
            finish(false, "Extension host is unavailable.");
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) {
            finish(false, result.error.message.empty()
                ? std::string("Runtime is unavailable.") : result.error.message);
        }
    });
}
void CoreClient::listExtensionAccounts(muzaiten::native::AliveToken context, std::string id,
                                       std::function<void(Async::Result<std::vector<ExtensionAccountEntry>>)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [loop, alive, interest, settled, done = std::move(done)]
        (Async::Result<std::vector<ExtensionAccountEntry>> res) {
        if (!alive.alive() || settled->exchange(true, std::memory_order_acq_rel)) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, res = std::move(res)]() mutable {
            if (interest.alive() && done) done(std::move(res));
        });
    };
    query(interest, [id = std::move(id), finish](AppCore &core) mutable {
        if (auto *host = core.extensionHost())
            host->listAccounts(id, finish);
        else
            finish({0, 0, Async::Status::Failed, {}, {"extension_unavailable", "Extension host is unavailable"}});
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
        if (!result.ok()) {
            finish({0, 0, result.status, {}, result.error});
        }
    });
}
void CoreClient::switchExtensionAccount(muzaiten::native::AliveToken context, std::string id, std::string accountId, std::string label, std::string handle,
                                        std::function<void(Async::Result<muzaiten::native::Json>)> done)
{
    const auto interest = !context.isEmpty() ? std::move(context) : m_alive.token();
    auto *loop = m_loop;
    const auto alive = m_alive.token();
    auto settled = std::make_shared<std::atomic_bool>(false);
    const auto finish = [loop, alive, interest, settled, done = std::move(done)](Async::Result<muzaiten::native::Json> res) {
        if (!alive.alive() || settled->exchange(true, std::memory_order_acq_rel)) return;
        muzaiten::native::postGuarded(*loop, alive, [interest, done, res = std::move(res)]() mutable {
            if (interest.alive() && done) done(std::move(res));
        });
    };
    query(interest, [id = std::move(id), accountId = std::move(accountId), label = std::move(label),
                   handle = std::move(handle), finish](AppCore &core) mutable {
        if (auto *host = core.extensionHost())
            host->switchAccount(id, accountId, label, handle, finish);
        else
            finish({0, 0, Async::Status::Failed, {}, {"extension_unavailable", "Extension host is unavailable"}});
        return muzaiten::native::Json::object();
    }, [finish](Async::Result<muzaiten::native::Json> result) {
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
    if (old.queue.resetSerial != current.queue.resetSerial) m_player->queueReset();
    else if (old.queue.revision != current.queue.revision) m_player->queueChanged();
    else if (old.queue.contentRevision != current.queue.contentRevision) {
        const auto &tracks = current.queue.trackList();
        std::vector<int> rows; rows.reserve(tracks.size());
        for (std::size_t i = 0; i < tracks.size(); ++i) rows.push_back(static_cast<int>(i));
        m_player->queueTracksChanged(rows);
    }
    if (old.currentIndexSerial != current.currentIndexSerial)
        m_player->currentIndexChanged(current.queue.currentIndex, current.userInitiated);
    if (old.currentTrackSerial != current.currentTrackSerial) {
        if (current.currentTrack.path.empty()) m_player->playbackCleared();
        else m_player->currentTrackChanged(current.currentTrack, current.notifyScrobbler);
    } else if (old.currentTrackUpdateSerial != current.currentTrackUpdateSerial
               || old.unverifiedRendition != current.unverifiedRendition) {
        m_player->currentTrackUpdated(current.currentTrack);
    }
    if (old.queue.playNextInsertIndex != current.queue.playNextInsertIndex) m_player->playNextRangeChanged();
    if (old.volume != current.volume) m_player->volumeChanged(current.volume);
    if (old.repeatMode != current.repeatMode) m_player->repeatModeChanged(current.repeatMode);
    if (old.shuffleMode != current.shuffleMode) m_player->shuffleModeChanged(current.shuffleMode);
    if (old.libraryShufflePercent != current.libraryShufflePercent) m_player->libraryShufflePercentChanged(current.libraryShufflePercent);
    if (old.radioShufflePercent != current.radioShufflePercent) m_player->radioShufflePercentChanged(current.radioShufflePercent);
    if (old.radioActive != current.radioActive) m_player->radioActiveChanged(current.radioActive);
    if (old.radioLoading != current.radioLoading) radioLoadingChanged(current.radioLoading);
    if (old.dynamicQueueHasMore != current.dynamicQueueHasMore
        || old.dynamicQueueLoading != current.dynamicQueueLoading
        || old.dynamicQueueIsGenerated != current.dynamicQueueIsGenerated) {
        dynamicQueueStateChanged(current.dynamicQueueHasMore, current.dynamicQueueLoading);
    }
    if (old.queueAutoplay != current.queueAutoplay) {
        queueAutoplayChanged(current.queueAutoplay);
    }
    if (old.stopAfter.mode != current.stopAfter.mode || old.stopAfter.remainingMs != current.stopAfter.remainingMs
        || old.stopAfter.remainingCompletions != current.stopAfter.remainingCompletions) m_player->stopAfterChanged();
    if (old.state != current.state) m_backend->stateChanged(current.state);
    if (old.positionMs != current.positionMs) m_backend->positionChanged(current.positionMs);
    if (old.durationMs != current.durationMs) m_backend->durationChanged(current.durationMs);
    if (old.technicalInfo != current.technicalInfo) m_backend->technicalInfoChanged(current.technicalInfo);
    if (!(old.output == current.output)) m_backend->outputStatusChanged();
    if (old.takeoverRequestId != current.takeoverRequestId && current.pendingDsdTakeover)
        m_player->dsdTakeoverRequested(current.pendingDsdTakeover->track, current.pendingDsdTakeover->device);
    if (old.playbackArtwork != current.playbackArtwork) playbackArtworkChanged();
    snapshotChanged(current);
}

ScrobbleDestinationSet CoreClient::scrobbleDestinations() const
{
    const auto settings = m_environment.scrobbleSettings ? m_environment.scrobbleSettings : m_environment.librarySettings;
    return ScrobbleDestinationConfig::load([settings](const std::string &key) {
        return settings ? settings->setting(key) : std::string();
    });
}

std::string CoreClient::retainedLastFmApplicationSetting(const std::string &key) const
{
    const bool isApiKey = (key == "lastfm.apiKey");
    const bool isSecret = (key == "lastfm.sharedSecret");
    if (!isApiKey && !isSecret) return {};
    if (m_environment.scrobbleDelivery.legacyBridge && m_environment.selectedHistory) {
        return muzaiten::native::trimUnicode(isApiKey
            ? m_environment.retainedLastFmApplication.apiKey
            : m_environment.retainedLastFmApplication.sharedSecret);
    }
    if (m_environment.scrobbleSettings && m_environment.librarySettings
        && m_environment.scrobbleSettings != m_environment.librarySettings) {
        return muzaiten::native::trimUnicode(m_environment.librarySettings->setting(key));
    }
    return {};
}

CoreClient::LastFmApplicationFallback CoreClient::lastFmApplicationFallback(const std::string &key) const
{
    const bool isApiKey = (key == "lastfm.apiKey");
    const bool isSecret = (key == "lastfm.sharedSecret");
    if (!isApiKey && !isSecret) return LastFmApplicationFallback::None;
    if (!retainedLastFmApplicationSetting(key).empty()) {
        return LastFmApplicationFallback::RetainedProfile;
    }
    const char *envVar = isApiKey ? "LASTFM_API_KEY" : "LASTFM_SHARED_SECRET";
    if (!envTrimmed(envVar).empty()) {
        return LastFmApplicationFallback::Environment;
    }
    const std::string buildDefault = isApiKey ? LastFmCredentials::defaultApiKey()
                                              : LastFmCredentials::defaultSharedSecret();
    if (!muzaiten::native::trimUnicode(buildDefault).empty()) {
        return LastFmApplicationFallback::BuiltInDefault;
    }
    return LastFmApplicationFallback::None;
}

std::string CoreClient::scrobbleApplicationSetting(const std::string &key) const
{
    if (key != "lastfm.apiKey" && key != "lastfm.sharedSecret") {
        return {};
    }
    const auto operational = m_environment.scrobbleSettings ? m_environment.scrobbleSettings : m_environment.librarySettings;
    const std::string configured = operational ? operational->setting(key) : std::string();
    if (!configured.empty()) return configured;
    return retainedLastFmApplicationSetting(key);
}

std::pair<std::string, std::string> CoreClient::lastFmApplicationCredentials() const
{
    std::string key = muzaiten::native::trimUnicode(scrobbleApplicationSetting("lastfm.apiKey"));
    if (key.empty()) key = envTrimmed("LASTFM_API_KEY");
    if (key.empty()) key = muzaiten::native::trimUnicode(LastFmCredentials::defaultApiKey());
    std::string secret = muzaiten::native::trimUnicode(scrobbleApplicationSetting("lastfm.sharedSecret"));
    if (secret.empty()) secret = envTrimmed("LASTFM_SHARED_SECRET");
    if (secret.empty()) secret = muzaiten::native::trimUnicode(LastFmCredentials::defaultSharedSecret());
    return {key, secret};
}

void CoreClient::removeScrobbleDestination(const std::string &id, LibraryWriter &writer)
{
    using Stage = ScrobbleRemovalStatus::Stage;
    if (!ScrobbleDestinationConfig::isCustomId(id)) return;
    const auto pending = m_scrobbleRemovals.find(id);
    if (pending != m_scrobbleRemovals.end() && pending->second.stage == Stage::Removing) return;
    acceptScrobbleRemoval(id, {Stage::Removing});
    // Drain accepted History-tab writes before the runtime deletes delivery rows.
    const auto store = writer.usesSelectedHistory() ? LibraryWriter::Store::ScrobbleDelivery : LibraryWriter::Store::History;
    writer.write(m_alive.token(), 0, store,
        [](LibraryWriter::Stores &, std::string &) { return true; },
        [this, id](Async::Result<bool> barrier) {
            if (!barrier.ok()) {
                acceptScrobbleRemoval(id, {Stage::HistoryQueueFailed});
                return;
            }
            post([id](AppCore &core) { core.removeScrobbleDestination(id); });
        });
}

void CoreClient::acceptScrobbleRemoval(const std::string &id, ScrobbleRemovalStatus status)
{
    if (status.stage == ScrobbleRemovalStatus::Stage::Removed) m_scrobbleRemovals.erase(id);
    else m_scrobbleRemovals.insert_or_assign(id, status);
    scrobbleRemovalChanged(id, status);
}
