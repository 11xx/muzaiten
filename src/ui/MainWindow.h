#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QMainWindow>
#include <QPointer>
#include <QProcess>
#include <QSet>
#include <QStringList>

#include "app/AppCore.h"
#include "core/Artist.h"
#include "core/Playlist.h"
#include "core/Track.h"
#include "core/ScanRoot.h"
#include "playback/PlaybackTypes.h"
#include "scanner/ArtworkCache.h"
#include "ui/AudioAnalysisData.h"
#include "ui/KeybindCatalog.h"
#include "scrobble/ScrobbleDestination.h"
#include "ui/ScrobblingDialog.h"

#include <functional>
#include <memory>

class QJsonObject;
struct SavedQueuePlaylistEntry;
class Database;
class PlaylistDatabase;
class PlaylistImportDialog;
class PlaylistView;
struct PlaylistImportMatch;
class PlaylistDropImportWorker;
struct DropImportJob;
namespace PlaylistImport { struct ImportHeader; }
class SettingsStore;
class AlbumGrid;
class ArtistSidebar;
class FileExplorerView;
class QCloseEvent;
class QDialog;
class QEvent;
class QImage;
class ListenBrainzHub;
class LastFmScrobbler;
class ListenHistoryStore;
class ListenTracker;
class MprisService;
class IpcServer;
class PlayerBar;
class PlayerCore;
class PanelSearchController;
struct MainPanelTarget;
class PlaybackBackend;
class QTimer;
class QLabel;
class DirectDeviceResolver;
class QProgressBar;
class QPushButton;
class QStackedWidget;
class QSplitter;
class QThread;
class MpdImportWorker;
class QueueScreen;
class QueueStore;
class RightSidebar;
class TrackTable;
class MusicExplorerView;
class ScanPipeline;
class ScanController;
class RatingSyncController;
class ViewStatePersistence;
class QueueSnapshotStore;
class ArtworkCache;
class SearchView;
class SemanticSearchDialog;

enum class LibrarySource { Local, Mpd };
enum class MainView { LibraryPanels, LibraryMusicExplorer, LibraryFileExplorer, FreeRoamFileExplorer, Search, Queue, Playlist };
enum class QueueAddMode { Append, PlayNext };
// Outcome of the warning shown when adding to a queue that is mirroring a
// playlist: append to both queue and playlist, append to the queue only
// (temporary, saved nowhere), or do nothing.
enum class PlaylistMirrorChoice { AddToPlaylist, QueueOnly, Cancel };

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(AppCore *core, QWidget *parent = nullptr);
    ~MainWindow() override;

    // Called by AppCore::releaseWindow() to durably save every view setting
    // before the widget tree is destroyed.
    void persistViewState();
    bool showDemoArtist(const QString &artistName);
    bool showDemoAlbum(const QString &artistName, const QString &albumTitle, QString *error = nullptr);
    bool showDemoNowPlaying(const QString &query, bool playing, double positionRatio, QString *error = nullptr);
    void showDemoPlaylist(const QString &name, const QString &trackQuery);
    void showDemoLibraryTrack(const QString &query);
    void showDemoQueue(const QString &query);
    void showDemoFileExplorer(bool library, const QString &path, const QString &trackQuery);
    // AppCore keeps the widget tree alive while it owns a PipeWire takeover, so
    // the release timers can restore the card even when the window is tray-hidden.
    bool hasTakenOverDsdDevice() const { return !m_takenOverDsdDevice.isEmpty(); }
    bool audioAnalysisRunning() const { return m_audioAnalysisProcess != nullptr; }

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    friend class ScanController;
    friend class RatingSyncController;
    friend class ViewStatePersistence;
    friend class QueueSnapshotStore;
    void openLibraryFolder();
    void loadExistingLibrary();
    void refreshArtists();
    void selectArtist(const QString &artistName);
    void showArtist(const QString &artistName, bool forceReload, bool clearAlbumSelectionOnArtistChange);
    void selectAlbumFilter(const QString &albumTitle);
    void narrowAlbumFilters(const QStringList &albumTitles);
    void setAlbumNarrowFromGrid(const QStringList &albumTitles);
    void clearAlbumFilter();
    void refreshAlbumGrid(bool freshLoad = false);
    void refreshTrackTable();
    void applyTrackRating(const Track &track, int rating0To100, const QString &sourceSurface);
    void applyAlbumRating(const QString &albumArtistName, const QString &albumTitle, int rating0To100);
    void startRatingTagSync(const QVector<Track> &tracks, int scope);
    void schedulePendingRatingTagSync();
    void syncCurrentTrackRatingTags();
    void syncCurrentArtistRatingTags();
    void syncAllSavedRatingTags();
    void retryPendingRatingTags();
    void loadViewSettings();
    void saveTrackTableViewSettings();
    void saveAlbumGridViewSettings();
    void saveMusicExplorerAlbumGridViewSettings();
    void saveArtistSidebarViewSettings();
    void saveRightSidebarViewSettings();
    void saveQueueScreenViewSettings();
    void savePlaylistViewSettings();
    void saveMainWindowViewSettings(bool captureSplitterSizes = false);
    void saveAllViewSettings();
    void resetViewPreferences();
    void resetPanelOrder();
    void restylePanelBorders();
    void openPanelOrderDialog();
    QueueScreen *ensureQueueScreen();
    SearchView *ensureSearchView();
    void ensureFileExplorers();
    FileExplorerView *ensureLibraryFileExplorer();
    FileExplorerView *ensureFreeRoamFileExplorer();
    MusicExplorerView *ensureMusicExplorerView();
    PlaylistView *ensurePlaylistView();
    MainPanelTarget libraryAlbumsPanelTarget();
    MainPanelTarget libraryTracksPanelTarget();
    MainPanelTarget musicExplorerAlbumsPanelTarget(MusicExplorerView *musicExplorer);
    MainPanelTarget musicExplorerTracksPanelTarget(MusicExplorerView *musicExplorer);
    void installLibraryMainPanelTargets();
    void installMusicExplorerMainPanelTargets(MusicExplorerView *musicExplorer);
    void switchMainView(MainView view);
    void toggleFileExplorerView();
    void jumpToPlayingSong();
    void revealTrackInLibrary(const Track &track);
    void setLibraryExplorerDirectory(const QString &path);
    void setFreeRoamDirectory(const QString &path);
    static QString browsableDirectoryPath(const QString &path);
    static QString restoredFreeRoamDirectory(const QString &path);
    void refreshLibraryFileExplorer();
    void adoptQueueSession();
    void saveQueueState();
    void scheduleQueueStateSave(bool immediate = false);
    QJsonObject queueSnapshotObject(const QString &name, const QString &source = {}) const;
    QVector<Track> tracksFromSnapshotObject(const QJsonObject &snapshot) const;
    QJsonObject loadQueueSnapshotsRoot() const;
    void saveQueueSnapshotsRoot(const QJsonObject &root);
    QVector<SavedQueuePlaylistEntry> savedQueuePlaylistEntries() const;
    QJsonObject queueSnapshotByKey(const QString &keyOrId) const;
    void refreshSavedQueuePlaylistEntries();
    void playQueueSnapshotById(const QString &id, int startIndex);
    void addQueueSnapshotByIdToQueue(const QString &id);
    void playNextQueueSnapshotById(const QString &id);
    void deleteQueueSnapshotById(const QString &id);
    // Bulk path: PlaylistView already confirmed the whole selection, so this
    // removes without another prompt.
    void deleteQueueSnapshotsConfirmed(const QStringList &ids);
    void configureSavedQueueLimit();
    void ensureCurrentQueueIdentity();
    bool currentQueueBacklogEligible() const;
    void pushCurrentQueueToBacklog(const QString &name, const QString &source = {});
    void adoptQueueSnapshot(const QJsonObject &snapshot, const QVector<Track> &tracks, int playIndex);
    void markQueueAsSpontaneous(const QString &id = {});
    void loadExplorerState();
    void saveExplorerState();
    void applySharedTableSettings();
    void loadPlaybackProfile();
    void savePlaybackProfile();
    void loadPlaybackResumeSettings();
    void savePlaybackResumeSettings();
    void schedulePlaybackStateSave(bool immediate = false);
    void savePlaybackState(bool force = false);
    void restoreSavedPlaybackState();
    // Reopen the current queue entry and seek to positionMs without telling the
    // scrobblers a new track started (the listen session resumes at the restored
    // position). settleDelayMs waits for the backend to preroll before seeking.
    void resumePlaybackAt(int queueIndex, qint64 positionMs, bool playing, int settleDelayMs);
    void configurePlaybackProfile();
    // Shared output-transition path used by the profile dialog, the Release-device
    // action and the idle auto-release timer: persist `next`, free any held card
    // and rebuild the sink, resuming the current track. `manuallyReleasedHw`/
    // `manualSinkNodeId` carry a hand-back a caller (the dialog) already performed.
    void applyProfileTransition(const PlaybackProfile &previous, const PlaybackProfile &next,
                                const QString &manuallyReleasedHw = {}, int manualSinkNodeId = -1);
    // Single device target: hand an exclusively-held card (bit-perfect, or a DSD
    // takeover) back to PipeWire when the new profile stops wanting it that way,
    // so a shared sink aimed at the same card isn't left silent. Returns the hw
    // path it released (empty if it released nothing).
    QString releaseDeviceForProfileSwitch(const PlaybackProfile &previous, const PlaybackProfile &next,
                                          int *previousSinkNodeId, QString *releasedId = nullptr);
    // Build the new output sink and restore playback, but first wait (poll, ~10s
    // budget) for any cross-profile device-ownership change to settle — a card
    // takes a couple of seconds to change hands, and building the sink onto a
    // half-transitioned device plays silently or fails to preroll.
    // |releasedId| is the returned card's stable id, when it has one.
    void applyOutputProfile(const PlaybackProfile &next, const QString &releasedHw,
                            int previousSinkNodeId, int queueIndex, qint64 positionMs,
                            bool wasActive, bool wasPlaying, const QString &releasedId = QString());
    // Poll until the requested cross-server hand-off is truly usable (a new
    // shared sink after release, or no shared sink before direct ALSA open), or
    // the ~10s budget elapses. Calls done immediately when already ready. With
    // a stable id the card is followed by identity at every poll, so a card
    // that vanishes or is renumbered meanwhile is never mistaken for another
    // holding the same number. done is dropped when a newer output transition
    // has started since, so it cannot restore an obsolete target.
    void waitForDeviceOwnership(const QString &hw, const QString &stableId, bool wantHeld,
                                int previousSinkNodeId, std::function<void()> done);
    void configurePlaybackResume();
    // A shared-mode PCM track can't reach a card we hold off for native DSD;
    // hand the card back, wait for PipeWire to rebuild its sink, then restart the
    // track so it routes to the live device instead of silence. No-op in
    // bit-perfect (PCM plays straight to the ALSA device) or for a DSD follow-up.
    void releaseDsdDeviceForPcmTrack(const Track &track);
    void showDsdTakeoverPrompt(const Track &track, const QString &device);
    void resolveDsdTakeoverPrompt(bool accepted);
    void releaseTakenOverDsdDevice();
    // Menu-driven "Release device": hands back whatever card is held — a tracked
    // DSD takeover, or a bit-perfect profile's exclusive device (switching output
    // to shared so it won't immediately re-grab).
    void releaseHeldOutputDevice();
    bool canReleaseOutputDevice() const;
    // Show, in the status bar, an output that is waiting, falling back, or
    // configured beyond what the transport can do; hidden otherwise.
    void updateOutputIndicator();
    // Reflect a preferred endpoint chosen in a mixer in this window.
    void adoptSharedEndpoint(const QString &name, const QString &label);
    void scheduleHeldDeviceRelease(int delayMs);
    void updateDsdTakeoverPromptText();
    void configureLinkRoots();
    void configureSourceDirectories();
    void findTrackFile(const Track &track);
    void showTrackProperties(const Track &track);
    void configureTrackInfoPanel();
    void configureAlbumArtResolution();
    void configureArtworkCache();
    int nowPlayingArtSize() const;
    // Sends the library size, view sizes and the user's budget to the artwork
    // cache, coalescing bursts of changes (startup, window resizes).
    void scheduleArtworkBudgetUpdate();
    void pushArtworkBudgetInputs();
    void noteLibraryAlbumCount(const QVector<Artist> &artists);
    void configurePlaylistMetadataDisplay();
    void configureSearchRanking();
    void configureMemoryReclaim();
    void configureKeybindings();
    // The user's saved key changes for one editable screen (KeyBindingScopeId).
    KeyBindingOverrides savedKeyBindingOverrides(const char *scopeId) const;
    void loadSearchRankingConfig();
    int idleReleaseMs() const;
    int deepReleaseMs() const;
    void jumpToTrackInfoArtist(const QString &artistName);
    void jumpToTrackInfoAlbum(const QString &artistName, const QString &albumTitle);
    void showRadioCustomization();
    void showGenreCuration();
    void showAnalysisStatus();
    void configureSemanticProvider();
    void downloadSemanticModel();
    void startSemanticStatusRequest(bool forDownload);
    void cancelSemanticStatusRequest();
    void stopSemanticStatusProcess();
    bool semanticStatusRequestCurrent(quint64 generation) const;
    void finishSemanticStatusRequest(quint64 generation, bool forDownload,
                                     const QJsonObject &semantic, const QString &error);
    void showSemanticProviderSetup(quint64 generation, const QJsonObject &status,
                                   const QString &error);
    void showSemanticModelConsent(quint64 generation, const QJsonObject &semantic);
    void startSemanticModelDownload(const QString &binary, const QString &components);
    void showDuplicateCopies();
    void startAudioAnalysis();
    void cancelAudioAnalysis();
    void readAudioAnalysisStdout();
    void readAudioAnalysisStderr();
    void finishAudioAnalysis(int exitCode, QProcess::ExitStatus exitStatus);
    void handleAudioAnalysisProgressLine(const QString &line);
    AudioAnalysisData::LiveStatus audioAnalysisLiveStatus() const;
    QString resolveMuzaitenIndexBinary() const;
    void configureMpdSource();
    void importMpdLibraryMetadata();
    QString mpdMusicDirectory() const;
    void configureListenBrainz();
    // The one dialog that manages every scrobbling destination.
    void manageScrobblers();
    void showScrobblingDialog(ScrobblingDialog::Tab tab);
    // The scrobblers panel while its window is open, so state changed elsewhere
    // reaches the working copy it holds.
    QPointer<ScrobblersPanel> m_openScrobblersPanel;
    // Display name for a destination id, for status and dialog text.
    QString scrobbleDestinationName(const QString &destinationId) const;
    // Flips one destination's enabled state and reconfigures the hub.
    void setScrobbleDestinationEnabled(const QString &destinationId, bool enabled);
    void showListeningHistory();
    void triggerScrobbleUpload(const QString &service);
    void updateScrobbleBacklogActions();
    // Refreshes the Scrobblers menu's backfill status section from
    // AppCore::backfillStatus() + the ListenBrainz resume cursor/canceled
    // flag. Called both when the menu opens and on every backfillStatusChanged.
    void updateBackfillStatusDisplay();
    void configureLastFm();
    void setScrobbleOffline(bool offline);
    bool scrobbleOffline() const;
    QString listenHistoryPath() const;
    void showLastFmSettings();
    QString lastFmApiKey() const;
    QString lastFmSharedSecret() const;
    bool hasDefaultLastFmCredentials() const;
    void onLibrarySourceChanged(int index);
    void presentNowPlaying(const Track &track);
    void presentTrack(const Track &track, bool notifyScrobbler = true);
    void presentCurrentTrackUpdate(const Track &track);
    void clearPresentedTrack();
    void onPlayerIndexChanged(int index, bool userInitiated);
    void appendAndPlayTrack(const Track &track);
    void playNextTracks(const QVector<Track> &tracks);
    void addTracksToQueue(const QVector<Track> &tracks);
    void enqueueTracksFromUi(const QVector<Track> &tracks, QueueAddMode mode);
    // Menu-driven queue adds funnel through here so that, when the queue is
    // mirroring a playlist, the user is warned that the tracks would also be
    // saved to the playlist (with an option to add them to the queue only).
    // temporary=true is the explicit "(don't save to playlist)" path: it skips
    // the prompt and never mirrors. The raw playNextTracks/addTracksToQueue above
    // stay mirror-by-default and are reserved for internal, non-menu callers.
    void enqueueTracksFromMenu(const QVector<Track> &tracks, QueueAddMode mode, bool temporary);
    bool queueIsPlaylistSourced() const;
    void unlinkQueueFromPlaylist();
    PlaylistMirrorChoice promptPlaylistMirror(int trackCount);
    void moveQueueRows(const QVector<int> &rows, int destinationRow);
    void removeQueueRows(const QVector<int> &rows);
    void clearQueue();
    void clearPlayNextPriority();
    void syncRadioUiState();
    // Snapshots the current queue to the backlog (same as Clear queue) so
    // "Restore previous queue" can undo a radio start, then hands the seed
    // paths to AppCore::startRadio(). Shows a status message on an unknown seed.
    void startRadioFromSeeds(const QStringList &paths);
    void startRadioFromSeed(const QString &path);
    // Same snapshot policy as Start Radio, but seeds the session from an album
    // artist name instead of one track path. The snapshot is taken when the
    // prepared session replaces the queue.
    void startArtistRadio(const QString &artistName);
    void applyTrackFlag(const Track &track, const QString &flag, bool on);
    // Same queue-snapshot policy as Start Artist Radio, but starts a seedless
    // mix over the user's listening history.
    void startMix(const QString &mode);
    // Snapshots the queue when a prepared start replaces it, and shows
    // unavailableMessage when the start cannot produce a session.
    AppCore::RadioStartHooks radioStartHooks(const QString &unavailableMessage);
    void patchQueueTracksFromMetadata(const QVector<Track> &tracks);
    void patchQueueRows(const QVector<int> &rows);
    void refreshPlayNextRange();
    // Handler for PlayerCore::queueChanged: re-derives and pushes every piece
    // of queue-dependent UI/persisted state (queue store snapshot, queue
    // identity, panel search, saved queue state) from the player's canonical
    // queue triple.
    void syncQueueState();
    // Pushes queueIsPlaylistSourced() to every view + the PlayerBar merge action.
    // Called from syncQueueState and from the queue-replace paths (play/restore),
    // which use resetQueue() and so never emit queueChanged.
    void refreshQueueSourceDependentUi();
    // Tells the playlist view which track is playing and which playlist (if any)
    // feeds the queue, so it can tint the matching tracklist row.
    void refreshPlaylistNowPlaying();
    // Rebuild the live queue after an edit to the playlist that currently backs
    // it, without restarting the current track.
    void syncPlaylistBackedQueue(qint64 playlistId);
    void playAlbumNow(const QString &albumTitle);
    void playAlbumsNow(const QStringList &albumTitles);
    void playAlbumsReplacingQueue(const QStringList &albumTitles);
    void playArtistReplacingQueue(const QString &artistName);
    void addArtistToQueue(const QString &artistName);
    void startRadioFromAlbum(const QString &albumTitle);
    void playNextAlbum(const QString &albumTitle);
    void addAlbumToQueue(const QString &albumTitle);
    void playNextAlbumTemporary(const QString &albumTitle);
    void addAlbumToQueueTemporary(const QString &albumTitle);
    QVector<Track> tracksForAlbumTitle(const QString &albumTitle) const;
    QVector<Track> tracksForArtistName(const QString &artistName) const;
    // Queue snapshots (stored in state.sqlite, distinct from library playlists).
    // Spontaneous queues keep a stable id and are moved through a short backlog
    // when displaced, so restoring/mutating one does not create duplicate queue
    // identities.
    void replaceQueueWithTracks(const QVector<Track> &tracks, int playIndex,
                                const QString &sourceKind = {},
                                qint64 sourcePlaylistId = 0,
                                const QString &sourceName = {});
    void snapshotCurrentQueueAsPrevious(const QString &source = {});
    void restorePreviousQueue();
    void saveCurrentQueueAs();
    void mergeSavedQueueViaPlayNext();
    int savedQueueLimitSetting() const;
    int radioSavedQueueLimitSetting() const;
    bool savedQueueUnlimitedSetting() const;
    bool radioSavedQueueUnlimitedSetting() const;
    // explicitJump=true marks a user-activated jump (clicking a queue row),
    // which collapses play-next priority and refreshes the shuffle bucket.
    void playQueueIndex(int index, bool notifyScrobbler = true, bool startPaused = false, bool explicitJump = false);
    void playPreviousTrack();
    void playNextTrack();
    void togglePlayback();
    void playFromMpris();
    void setVolumeFromMpris(double volume0To1);
    void applyPlayerVolume(double volume0To1);
    void seekRelativeFromMpris(qint64 offsetMs);
    void updatePlaybackPosition();
    void startScan(const QString &rootPath);
    void startScan(const QString &rootPath, int scanRootId);
    void scanEnabledSourceDirectories();
    void forceRescanEnabledSourceDirectories();
    void scanSourceRoots(const QVector<ScanRoot> &roots);
    void startNextQueuedSourceScan();
    void cancelScan();
    // Free the bit-perfect target device from PipeWire and retry playback.
    void attemptDeviceTakeover();
    void ingestScanBatch(const QVector<Track> &tracks);
    void ingestEnumeratedPlaceholders(const QVector<Track> &tracks);
    // Lazy background metadata fill of placeholder rows.
    void pumpMetadataFill();
    void startMetadataFill(const QStringList &paths);
    void finishMetadataFill(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled);
    void ensureDirectoryScanned(const QString &directory);
    QStringList nextFillChunk();
    int scanProfileSetting() const;  // 0 Background, 1 Balanced, 2 Turbo
    int analysisPowerSetting() const; // 0 Background, 1 Balanced, 2 Turbo
    bool guessedPlaceholdersEnabled() const;  // scan.guessedPlaceholders setting (default on)
    void scheduleIncrementalRefresh();  // throttled browse/explorer refresh during ingest
    void flushIncrementalRefresh();     // force a refresh now and stop the throttle
    void ensureIngestSession();
    void endIngestSessionIfIdle();
    void markScannedTracksMissing(const QStringList &paths);
    void removeMissingTracks();
    void finishScan(qint64 enumerated, qint64 indexed, qint64 skipped, bool canceled);
    void onArtworkReady(const QString &token, const QImage &image, quint64 generation);
    void onArtworkMissing(const QString &token, quint64 generation);
    QString databasePath() const;
    QString playlistDatabasePath() const;
    QVector<Track> tracksForPaths(const QStringList &paths) const;
    void openPlaylistAddModal(qint64 playlistId);
    void openPlaylistImportDialog(qint64 playlistId);
    void importAsNewPlaylist();
    void importDroppedFiles(const QStringList &paths);
    void commitImportResults(qint64 playlistId, const PlaylistImportDialog &dialog);
    void commitImportItems(qint64 playlistId, const QVector<PlaylistImportMatch> &matches,
                           const PlaylistImport::ImportHeader &header,
                           const QHash<int, QString> &resolved);
    // One auto-resolved playlist item from a matcher outcome (no triage) — used for
    // both the bulk commit and the streamed live drop-import.
    PlaylistItem playlistItemFromImportMatch(const PlaylistImportMatch &match);
    // Background, interruptible drop-import: creates placeholder playlists at once,
    // then fills each live as the matcher streams results.
    void cancelDropImport();
    void onDropImportItemMatched(qint64 playlistId, const PlaylistImportMatch &match);
    void onDropImportPlaylistFinished(qint64 playlistId);
    void stopPlaylistImport(qint64 playlistId);
    void finishDropImport(bool interrupted);
    QString uniquePlaylistName(const QString &base) const;
    void openPlaylistEditModal(qint64 playlistId, qint64 itemId, const QString &query);
    void resolvePlaylistMultiMatches(qint64 playlistId);
    void openAddToPlaylistDialog(const QVector<Track> &tracks);
    // Ctrl+S: describe-the-music search over CLAP embeddings. Lazily built,
    // kept alive across opens so its loaded embeddings matrix survives.
    void openSemanticSearchDialog();
    QString resolvedReadPathForTrack(const Track &track) const;
    void updateCurrentAlbumArt();
    void applyTrackInfoPaneVisible(bool visible);
    void applyCompactMenu(bool compact);
    void rememberCurrentSourceSelection();
    void restoreCurrentSourceSelection();

    ArtistSidebar *m_artistSidebar = nullptr;
    QStackedWidget *m_mainStack = nullptr;
    QSplitter *m_rootSplitter = nullptr;
    QStackedWidget *m_libraryCenterStack = nullptr;
    QSplitter *m_centerSplitter = nullptr;
    PlayerBar *m_playerBar = nullptr;
    AlbumGrid *m_albumGrid = nullptr;
    TrackTable *m_trackTable = nullptr;
    MusicExplorerView *m_musicExplorerView = nullptr;
    RightSidebar *m_rightSidebar = nullptr;
    QueueScreen *m_queueScreen = nullptr;
    QueueStore *m_queueStore = nullptr;
    FileExplorerView *m_libraryFileExplorer = nullptr;
    FileExplorerView *m_freeRoamFileExplorer = nullptr;
    SearchView       *m_searchView = nullptr;
    SemanticSearchDialog *m_semanticSearchDialog = nullptr;
    PlaylistView     *m_playlistView = nullptr;
    PanelSearchController *m_panelSearch = nullptr;
    QProgressBar *m_scanProgress = nullptr;
    QProgressBar *m_radioProgress = nullptr;
    QPushButton *m_stopScanButton = nullptr;
    // Offered in the status bar only when bit-perfect playback fails because
    // PipeWire is holding the target device; click frees it and retries.
    QPushButton *m_takeOverDeviceButton = nullptr;
    QLabel *m_outputIndicator = nullptr;
    QTimer *m_dsdTakeoverPromptTimer = nullptr;
    QTimer *m_takenOverDsdReleaseTimer = nullptr;
    bool m_dsdTakeoverPromptActive = false;
    int m_dsdTakeoverSecondsRemaining = 0;
    QString m_pendingDsdTakeoverDevice;
    // The prompt's device label, looked up once when the prompt opens.
    QString m_pendingDsdTakeoverName;
    QString m_takenOverDsdDevice;
    QString m_takenOverDsdDeviceId;
    int m_takenOverDsdRestoreProfile = -1;
    DirectDeviceResolver *m_directDevices = nullptr;  // borrowed from AppCore
    // Bumped by every output transition; delayed steps of an older one check
    // it and stand down.
    quint64 m_outputTransitionGeneration = 0;
    // Core engine pointers — borrowed from AppCore (non-owning)
    AppCore        *m_core = nullptr;
    PlayerCore     *m_player = nullptr;
    PlaybackBackend *m_playback = nullptr;  // cached m_core->backend(); sole backend accessor used below
    Database       *m_database = nullptr;
    PlaylistDatabase *m_playlistDb = nullptr;
    SettingsStore  *m_state = nullptr;
    QString m_currentArtist;
    QString m_selectedAlbumTitle;
    QStringList m_selectedAlbumTitles;
    QString m_loadedPanelArtist;
    QString m_loadedPanelAlbumFilter;
    QString m_localArtist;
    QString m_localAlbumTitle;
    QString m_mpdArtist;
    QString m_mpdAlbumTitle;
    PlaybackProfile m_playbackProfile;
    // Playlist id for which the user ticked "don't ask again" in the mirror
    // warning. Auto-expires when a different playlist (or no playlist) backs the
    // queue, since it is compared against the session's source playlist id.
    qint64 m_mirrorPromptSuppressedForPlaylist = 0;
    // The choice the user locked in alongside "don't ask again" — replayed for
    // every later add while that playlist backs the queue, so ticking the box on
    // "Queue only" keeps queueing rather than silently switching to saving.
    PlaylistMirrorChoice m_rememberedMirrorChoice = PlaylistMirrorChoice::AddToPlaylist;
    LibrarySource m_librarySource = LibrarySource::Local;
    LibrarySource m_loadedPanelSource = LibrarySource::Local;
    MainView m_mainView = MainView::LibraryPanels;
    QString m_libraryExplorerDirectory;
    QString m_freeRoamDirectory;
    QThread *m_scanThread = nullptr;
    ScanController *m_scanController = nullptr;
    RatingSyncController *m_ratingSyncController = nullptr;
    ViewStatePersistence *m_viewStatePersistence = nullptr;
    QueueSnapshotStore *m_queueSnapshotStore = nullptr;
    ScanPipeline *m_scanPipeline = nullptr;
    bool m_forceFullRescan = false;
    // Background metadata fill (lazy tag read of enumerated-only placeholders).
    QThread *m_fillThread = nullptr;
    ScanPipeline *m_fillPipeline = nullptr;
    QString m_priorityFillDir;       // directory to fill next (on-access prioritization)
    bool m_ingestSessionActive = false;  // spans scan + fill for the artist/album id cache
    QTimer *m_incrementalRefreshTimer = nullptr;  // throttles browse/explorer refresh during ingest
    bool m_incrementalRefreshDirty = false;
    ArtworkCache  *m_artworkCache = nullptr;
    QTimer        *m_artworkBudgetTimer = nullptr;
    qint64         m_libraryAlbumCount = -1;
    ArtworkCacheUsage m_artworkUsage;
    quint64 m_currentArtGeneration = 0;
    ListenHistoryStore *m_listenHistory = nullptr;
    ListenTracker *m_listenTracker = nullptr;
    ListenBrainzHub *m_listenBrainzHub = nullptr;
    LastFmScrobbler *m_lastFmScrobbler = nullptr;
    // Tracks the previous backfillStatusChanged running state so a
    // running->idle transition (finished/failed) can pop a transient
    // status-bar message exactly once, instead of on every progress tick.
    bool m_backfillWasRunning = false;
    QProcess *m_audioAnalysisProcess = nullptr;
    QByteArray m_audioAnalysisStdout;
    QByteArray m_audioAnalysisStdoutBuffer;
    QByteArray m_audioAnalysisStderr;
    QByteArray m_audioAnalysisStderrBuffer;
    bool m_audioAnalysisCancelRequested = false;
    bool m_audioAnalysisRestartPending = false;  // power changed mid-run: stop, then relaunch
    bool m_audioAnalysisAwaitingIndexes = false;  // starts once the index run releases the store
    AudioAnalysisData::LiveStatus m_audioAnalysisRunState;
    // Wall clock for the running analysis: the JSONL progress protocol has
    // no elapsed field, so the GUI keeps its own.
    QElapsedTimer m_audioAnalysisRunClock;
    QProcess *m_semanticModelProcess = nullptr;
    quint64 m_semanticStatusGeneration = 0;
    QPointer<QProcess> m_semanticStatusProcess;
    QPointer<QTimer> m_semanticStatusTimeout;
    QPointer<QDialog> m_semanticStatusDialog;
    QTimer *m_semanticStatusPathTimer = nullptr;
    QString m_semanticStatusBinary;
    QString m_semanticStatusFeaturesPath;
    QString m_semanticStatusProviderPath;
    QThread *m_mpdImportThread = nullptr;
    MpdImportWorker *m_mpdImportWorker = nullptr;
    QThread *m_dropImportThread = nullptr;
    PlaylistDropImportWorker *m_dropImportWorker = nullptr;
    QSet<qint64> m_dropImportPlaylists;  // placeholders still being filled
    QVector<DropImportJob> m_pendingDropJobs;  // drops queued onto a running import
    MprisService *m_mpris = nullptr;
    IpcServer *m_ipc = nullptr;
    bool m_ratingTagSyncRunning = false;
    bool m_ratingTagSyncPending = false;
    QVector<ScanRoot> m_pendingScanRoots;
    int m_activeScanRootId = 0;
    QString m_activeScanRootPath;
    QTimer *m_playbackStateSaveTimer = nullptr;
    bool m_savePlaybackPositionEnabled = true;
    bool m_restorePlaybackStateEnabled = true;
    qint64 m_lastSavedPlaybackPositionMs = -1;
    QString m_lastSavedPlaybackTrackPath;
    QString m_lastSavedPlaybackState;
    // Last position/track seen while playback was healthy (Playing/Paused), used
    // to resume after a bit-perfect takeover that left the pipeline in Error.
    QString m_lastHealthyTrackPath;
    qint64 m_lastHealthyPositionMs = 0;
    // Exact transport snapshot for a shared → BP switch that initially fails
    // because PipeWire still owns the card. This outlives the backend Error
    // state, whose zero position must never overwrite the requested resume.
    bool m_profileTakeoverResumePending = false;
    quint64 m_stopAfterTriggerGeneration = 0;
    QString m_profileTakeoverTrackPath;
    qint64 m_profileTakeoverPositionMs = 0;
    bool m_profileTakeoverWasPlaying = false;
    bool m_loadingViewSettings = false;
    bool m_applyingTrackTableViewSettings = false;
};
