#include "runtime/SnapshotPublisher.h"

#include "app/AppCore.h"
#include "extensions/ExtensionHost.h"
#include "runtime/AnalysisService.h"
#include "runtime/ImportService.h"
#include "runtime/OutputController.h"
#include "runtime/QueueSession.h"
#include "runtime/RatingSyncService.h"
#include "runtime/ScanService.h"

SnapshotPublisher::SnapshotPublisher(AppCore &core)
    : m_core(core)
{
    auto *player = core.player();
    auto *backend = core.backend();
    const auto alive = m_alive.token();
    const auto structureChanged = [this] {
        ++m_contentRevision;
        invalidateQueueCache();
        invalidatePlaylistDiff();
        publish();
    };
    const auto pub = [this] { publish(); };
    m_nativeConns.push_back(player->queueChanged.connectScoped(alive, structureChanged));
    m_nativeConns.push_back(player->playbackStallChanged.connectScoped(alive, pub));
    m_nativeConns.push_back(player->timebaseChanged.connectScoped(
        alive, [pub](const muzaiten::TimebaseSnapshot &) { pub(); }));
    m_nativeConns.push_back(player->queueUndoStateChanged.connectScoped(alive, pub));
    m_nativeConns.push_back(player->queueReset.connectScoped(
        alive, [this, structureChanged] { ++m_queueResetSerial; structureChanged(); }));
    m_nativeConns.push_back(player->queueTracksChanged.connectScoped(
        alive, [this](const std::vector<int> &) { ++m_contentRevision; invalidateQueueCache(); publish(); }));
    m_nativeConns.push_back(player->currentIndexChanged.connectScoped(alive, [this](int, bool userInitiated) {
        ++m_currentIndexSerial; m_userInitiated = userInitiated; invalidatePlaylistDiff(); publish();
    }));
    m_nativeConns.push_back(player->currentTrackChanged.connectScoped(alive, [this](const Track &, bool notify) {
        ++m_currentTrackSerial; m_notifyScrobbler = notify; publish();
    }));
    m_nativeConns.push_back(player->currentTrackUpdated.connectScoped(alive, [this](const Track &) {
        ++m_contentRevision; invalidateQueueCache(); ++m_currentTrackUpdateSerial; publish();
    }));
    m_nativeConns.push_back(player->playbackCleared.connectScoped(
        alive, [this] { ++m_currentTrackSerial; invalidatePlaylistDiff(); publish(); }));
    m_nativeConns.push_back(player->playNextRangeChanged.connectScoped(
        alive, [this] { invalidatePlaylistDiff(); publish(); }));
    m_nativeConns.push_back(player->volumeChanged.connectScoped(alive, [pub](double) { pub(); }));
    m_nativeConns.push_back(player->repeatModeChanged.connectScoped(alive, [pub](RepeatMode) { pub(); }));
    m_nativeConns.push_back(player->shuffleModeChanged.connectScoped(alive, [pub](ShuffleMode) { pub(); }));
    m_nativeConns.push_back(player->libraryShufflePercentChanged.connectScoped(alive, [pub](int) { pub(); }));
    m_nativeConns.push_back(player->radioShufflePercentChanged.connectScoped(alive, [pub](int) { pub(); }));
    m_nativeConns.push_back(player->radioActiveChanged.connectScoped(alive, [pub](bool) { pub(); }));
    m_nativeConns.push_back(player->stopAfterChanged.connectScoped(alive, pub));
    m_nativeConns.push_back(backend->stateChanged.connectScoped(alive, [pub](PlaybackBackend::State) { pub(); }));
    m_nativeConns.push_back(backend->positionChanged.connectScoped(alive, [pub](std::int64_t) { pub(); }));
    m_nativeConns.push_back(backend->durationChanged.connectScoped(alive, [pub](std::int64_t) { pub(); }));
    m_nativeConns.push_back(backend->outputStatusChanged.connectScoped(alive, pub));
    m_nativeConns.push_back(backend->technicalInfoChanged.connectScoped(alive, [this](std::string text) {
        m_technicalInfo = std::move(text); publish();
    }));
    m_nativeConns.push_back(core.extensionHost()->playbackArtworkChanged.connectScoped(alive, pub));
    m_nativeConns.push_back(core.scanService()->busyChanged.connectScoped(alive, [pub](bool) { pub(); }));
    m_nativeConns.push_back(core.analysisService()->statusChanged.connectScoped(alive, [pub](const AnalysisStatus &) { pub(); }));
    m_nativeConns.push_back(core.analysisService()->semanticModelProgress.connectScoped(alive, [pub](const muzaiten::native::Json &) { pub(); }));
    m_nativeConns.push_back(core.analysisService()->semanticModelFinished.connectScoped(alive, [pub](const std::string &) { pub(); }));
    m_nativeConns.push_back(core.importService()->mpdProgress.connectScoped(alive, [pub](int, int) { pub(); }));
    m_nativeConns.push_back(core.importService()->mpdFinished.connectScoped(alive, [pub](int, const std::string &, bool) { pub(); }));
    m_nativeConns.push_back(core.ratingSyncService()->progress.connectScoped(alive, [pub](int, int) { pub(); }));
    m_nativeConns.push_back(core.ratingSyncService()->finished.connectScoped(alive, [pub](const RatingTagSyncSummary &, const std::string &) { pub(); }));
    m_nativeConns.push_back(core.backfillStatusChanged.connectScoped(alive, pub));
    m_nativeConns.push_back(core.featureIndexMaintenanceFinished.connectScoped(alive, pub));
    m_nativeConns.push_back(core.radioLoadingChanged.connectScoped(alive, [pub](bool) { pub(); }));
    m_nativeConns.push_back(core.dynamicQueueStateChanged.connectScoped(alive, pub));
    m_nativeConns.push_back(core.queueAutoplayChanged.connectScoped(alive, [pub](bool) { pub(); }));
    m_nativeConns.push_back(core.queueSession()->sourceChanged.connectScoped(alive, [this] { invalidatePlaylistDiff(); publish(); }));
    m_nativeConns.push_back(core.queueSession()->playlistItemsChanged.connectScoped(alive, [this] { invalidatePlaylistDiff(); publish(); }));
    m_nativeConns.push_back(core.queueSession()->snapshotsChanged.connectScoped(alive, pub));
    if (auto *output = core.outputController()) {
        m_nativeConns.push_back(output->profileChanged.connectScoped(alive, [pub](const PlaybackProfile &) { pub(); }));
        m_nativeConns.push_back(output->takeoverPromptChanged.connectScoped(alive, [pub](std::uint64_t, const std::string &, int) { pub(); }));
        m_nativeConns.push_back(output->takeoverPromptClosed.connectScoped(alive, [pub](std::uint64_t) { pub(); }));
        m_nativeConns.push_back(output->deviceActionsChanged.connectScoped(alive, [pub](bool, bool) { pub(); }));
    }
}

void SnapshotPublisher::setHostSink(std::function<bool()> hostHasListeners,
                                    std::function<void(Async::Revision)> onRevisionPublished,
                                    std::function<void(PlayerSnapshot)> onSnapshot)
{
    m_hostHasListeners = std::move(hostHasListeners);
    m_onRevisionPublished = std::move(onRevisionPublished);
    m_onHostSnapshot = std::move(onSnapshot);
}

Async::Revision SnapshotPublisher::queueRevision() const
{
    return m_core.player()->queueRevision();
}

void SnapshotPublisher::invalidatePlaylistDiff()
{
    m_playlistDiffDirty = true;
}

void SnapshotPublisher::invalidateQueueCache()
{
    m_cachedQueueTracks.reset();
}

std::shared_ptr<const std::vector<Track>> SnapshotPublisher::cachedQueueTracks(
    Async::Revision currentQueueRevision) const
{
    if (m_cachedQueueTracks
        && m_cachedQueueRevision == currentQueueRevision
        && m_cachedContentRevision == m_contentRevision) {
        return m_cachedQueueTracks;
    }
    ++m_queueCopyCount;
    m_cachedQueueTracks = std::make_shared<const std::vector<Track>>(m_core.player()->queue());
    m_cachedQueueRevision = currentQueueRevision;
    m_cachedContentRevision = m_contentRevision;
    return m_cachedQueueTracks;
}

void SnapshotPublisher::refreshPlaylistDiffIfNeeded() const
{
    const auto *player = m_core.player();
    const auto *session = m_core.queueSession();
    const std::vector<Async::Revision> currentTokens{
        player->queueRevision(),
        session->playlistRevision(),
        static_cast<Async::Revision>(player->queueIndex() >= 0 ? player->queueIndex() + 1 : 0),
        static_cast<Async::Revision>(player->playNextInsertIndex() >= 0 ? player->playNextInsertIndex() : 0),
    };
    const std::string sourceKind = session->sourceKind();
    const std::string playNextBoundaryOcc = player->playNextBoundaryOccurrenceId();
    if (!m_playlistDiffDirty && m_playlistDiff.valid
        && m_playlistDiff.inputTokens == currentTokens
        && m_lastDiffSourceKind == sourceKind
        && m_lastDiffPlayNextBoundaryOcc == playNextBoundaryOcc) {
        return;
    }
    m_playlistDiffDirty = false;
    m_lastDiffSourceKind = sourceKind;
    m_lastDiffPlayNextBoundaryOcc = playNextBoundaryOcc;
    m_playlistDiff.inputTokens = currentTokens;
    m_playlistDiff.valid = true;
    if (sourceKind == "playlist") {
        ++m_playlistDiffComputeCount;
        const auto diff = session->currentPlaylistDiff(/*includeEphemeral=*/false);
        m_playlistDiff.value = {diff.addedCount, diff.removedCount, diff.movedCount, diff.ephemeralCount};
    } else {
        m_playlistDiff.value = {};
    }
    ++m_playlistDiff.revision;
}

PlayerSnapshot SnapshotPublisher::snapshot() const
{
    const auto *player = m_core.player();
    const auto *backend = m_core.backend();
    const auto *session = m_core.queueSession();
    refreshPlaylistDiffIfNeeded();
    ++m_snapshotBuildCount;
    const Async::Revision currentQueueRev = queueRevision();
    PlayerSnapshot result;
    result.revision = m_revision;
    result.queue.revision = currentQueueRev;
    result.queue.contentRevision = m_contentRevision;
    result.queue.playlistRevision = session->playlistRevision();
    result.queue.playlistDiffRevision = m_playlistDiff.revision;
    result.queue.resetSerial = m_queueResetSerial;
    result.queue.tracks = cachedQueueTracks(currentQueueRev);
    result.queue.currentIndex = player->queueIndex();
    result.queue.playNextInsertIndex = player->playNextInsertIndex();
    result.queue.currentOccurrenceId = player->currentOccurrenceId();
    result.queue.playNextBoundaryOccurrenceId = player->playNextBoundaryOccurrenceId();
    result.queue.canUndoEdit = player->canUndoQueueEdit();
    result.queue.canRedoEdit = player->canRedoQueueEdit();
    result.queue.id = session->queueId();
    result.queue.sourceKind = session->sourceKind();
    result.queue.sourcePlaylistId = session->sourcePlaylistId();
    result.queue.sourcePlaylistCoreId = session->sourcePlaylistCoreId();
    result.queue.sourceName = session->sourceName();
    result.queue.playlistLiveMirror = session->playlistSyncMode() == PlaylistSyncMode::LiveMirror;
    if (result.queue.sourceKind == "playlist") {
        result.queue.playlistDiffAdded = m_playlistDiff.value.added;
        result.queue.playlistDiffRemoved = m_playlistDiff.value.removed;
        result.queue.playlistDiffMoved = m_playlistDiff.value.moved;
        result.queue.playlistDiffEphemeral = m_playlistDiff.value.ephemeral;
    }
    result.currentTrack = player->currentTrack();
    result.unverifiedRendition = player->activeSource().unverifiedRenditionFor(result.currentTrack);
    result.playbackArtwork = m_core.extensionHost()->playbackArtwork();
    result.currentTrackSerial = m_currentTrackSerial;
    result.currentTrackUpdateSerial = m_currentTrackUpdateSerial;
    result.currentIndexSerial = m_currentIndexSerial;
    result.notifyScrobbler = m_notifyScrobbler;
    result.userInitiated = m_userInitiated;
    result.volume = player->volume();
    result.repeatMode = player->repeatMode();
    result.shuffleMode = player->shuffleMode();
    result.libraryShufflePercent = player->libraryShufflePercent();
    result.radioShufflePercent = player->radioShufflePercent();
    result.radioActive = player->radioActive();
    result.radioLoading = m_core.radioLoading();
    result.dynamicQueueHasMore = m_core.dynamicQueueHasMore();
    result.dynamicQueueLoading = m_core.dynamicQueueLoading();
    result.dynamicQueueIsGenerated = m_core.dynamicQueueIsGenerated();
    result.queueAutoplay = m_core.queueAutoplay();
    result.radioExploration = m_core.radioExploration();
    result.radioBatchSize = m_core.radioBatchSize();
    result.radioRefillThreshold = m_core.radioRefillThreshold();
    result.radioAnchorMode = m_core.radioAnchorMode();
    result.radioAdventurous = m_core.radioAdventurous();
    result.activeTasteSeedName = m_core.activeTasteSeedName();
    result.analysisRunning = m_core.analysisService()->running();
    result.semanticModelRunning = m_core.analysisService()->modelRunning();
    result.scanBusy = m_core.scanService()->scanning();
    result.mpdImportRunning = m_core.importService()->mpdRunning();
    result.ratingSyncRunning = m_core.ratingSyncService()->running();
    result.featureIndexMaintenanceRunning = m_core.featureIndexMaintenanceRunning();
    result.backfill = m_core.backfillStatus();
    result.scrobbleOffline = m_core.scrobbleOffline();
    result.stopAfter = player->stopAfterStatus();
    result.pendingDsdTakeover = player->pendingDsdTakeoverRequest();
    result.playbackStallReason = player->playbackStallReason();
    result.playbackErrorCode = player->playbackErrorCode();
    result.playbackErrorMessage = player->playbackErrorMessage();
    result.state = backend->state();
    result.hasSource = backend->hasSource();
    result.positionMs = backend->position();
    result.durationMs = backend->duration();
    result.playInstanceId = player->playInstanceId();
    result.playInstanceState = player->playInstanceState();
    result.timebase = player->timebaseSnapshot();
    result.technicalInfo = m_technicalInfo;
    result.output = backend->outputStatus();
    result.playbackProfile = m_core.activePlaybackProfile();
    if (backend->isOutputInitialized()) {
        result.dsdSupport = backend->dsdSupport();
    }
    result.supportsSharedEndpoint = backend->supportsSharedEndpoint();
    if (auto *output = m_core.outputController()) {
        result.canReleaseOutputDevice = output->canReleaseOutputDevice();
        result.canTakeOverOutputDevice = output->takeoverAvailable();
        result.takeoverRequestId = output->takeoverRequestId();
        result.takeoverDeviceLabel = output->takeoverDeviceLabel();
        result.takeoverDeadlineMonotonicMs = output->takeoverDeadlineMonotonicMs();
        result.takeoverSecondsRemaining = output->takeoverSecondsRemaining();
        result.activePrompt = output->activePrompt();
    }
    return result;
}

int SnapshotPublisher::resolveOccurrenceRow(const RowRef &row) const
{
    const auto &queue = m_core.player()->queue();
    if (!row.occurrenceId.empty()) {
        for (int i = 0; i < static_cast<int>(queue.size()); ++i) {
            if (queue[static_cast<std::size_t>(i)].queueOccurrenceId == row.occurrenceId) {
                return i;
            }
        }
        return -1;
    }
    if (row.row >= 0 && row.row < static_cast<int>(queue.size())
        && (row.path.empty() || queue[static_cast<std::size_t>(row.row)].path == row.path)) {
        return row.row;
    }
    return -1;
}

bool SnapshotPublisher::accepts(const RowRef &row) const
{
    return resolveOccurrenceRow(row) >= 0;
}

bool SnapshotPublisher::accepts(const std::vector<RowRef> &rows, Async::Revision /*revision*/) const
{
    for (const auto &row : rows) if (!accepts(row)) return false;
    return true;
}

void SnapshotPublisher::publish()
{
    ++m_revision;
    if (m_onRevisionPublished) {
        m_onRevisionPublished(m_revision);
    }
    const bool needSignal = !snapshotChanged.empty();
    const bool needHost = m_onHostSnapshot && (!m_hostHasListeners || m_hostHasListeners());
    if (!needSignal && !needHost) {
        return;
    }
    PlayerSnapshot snap = snapshot();
    if (needSignal) {
        snapshotChanged(snap);
    }
    if (needHost) {
        m_onHostSnapshot(std::move(snap));
    }
}
