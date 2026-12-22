#pragma once
#include "core/Album.h"

#include <QByteArray>
#include <QMainWindow>
#include <QPointer>
#include <QSet>
#include <QStringList>

#include "runtime/CoreClient.h"
#include "runtime/LibraryReader.h"
#include "runtime/LibraryWriter.h"
#include "db/SettingsMirror.h"
#include "core/Artist.h"
#include "core/Playlist.h"
#include "core/Track.h"
#include "core/ScanRoot.h"
#include "extensions/ServiceRouting.h"
#include "playback/PlaybackTypes.h"
#include "scanner/ArtworkCache.h"
#include "features/AudioAnalysisData.h"
#include "ui/KeybindCatalog.h"
#include "scrobble/ScrobbleDestination.h"
#include "ui/ScrobblingDialog.h"

#include <functional>
#include <memory>

class QJsonObject;
struct SavedQueuePlaylistEntry;
class PlaylistImportDialog;
class PlaylistView;
struct PlaylistImportMatch;
namespace PlaylistImport { struct ImportHeader; }
class AlbumGrid;
class ArtistSidebar;
class FileExplorerView;
class QCloseEvent;
class QDialog;
class QEvent;
class QImage;
class PlayerBar;
class NavigationBar;
class PanelSearchController;
struct MainPanelTarget;
class QTimer;
class QLabel;
class QProgressBar;
class QPushButton;
class QShortcut;
class QStackedWidget;
class QSplitter;
class QueueScreen;
class QueueStore;
class ReadFailureBanner;
class RightSidebar;
class TrackTable;
class MusicExplorerView;
class ScanController;
class RatingSyncController;
class ViewStatePersistence;
class QueueSnapshotStore;
class ArtworkCache;
class SearchView;
class SemanticSearchDialog;
class ExtensionCatalogueView;

enum class LibrarySource { Local, Mpd };
enum class MainView { LibraryPanels, LibraryMusicExplorer, LibraryFileExplorer, FreeRoamFileExplorer, Search, Queue, Playlist, ExtensionCatalogue };
enum class QueueAddMode { Append, PlayNext };
// Outcome of the warning shown when adding to a queue that is mirroring a
// playlist: append to both queue and playlist, append to the queue only
// (temporary, saved nowhere), or do nothing.
enum class PlaylistMirrorChoice { AddToPlaylist, QueueOnly, Cancel };

class MainWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(CoreClient *core, QWidget *parent = nullptr);
    void attachRuntime(LibraryReader *reader, LibraryWriter *writer, SettingsMirror *state,
                       SettingsMirror *librarySettings, ArtworkCache *artwork);
    MainWindow(CoreClient *core, LibraryReader *reader, LibraryWriter *writer,
               SettingsMirror *state, SettingsMirror *librarySettings, ArtworkCache *artwork,
               QWidget *parent = nullptr);
    ~MainWindow() override;

    void showStartupFailure(const QString &summary);
    bool runtimeAttached() const { return !m_loadingPage; }
    bool navigateTarget(const QString &target);
    QJsonObject uiState() const;
    void persistViewState();
    void setCloseHandler(std::function<void()> handler);
    void setLegacyAdoptionHandler(std::function<void()> handler);
    bool showDemoArtist(const QString &artistName);
    bool showDemoAlbum(const QString &artistName, const QString &albumTitle, QString *error = nullptr);
    void showDemoNowPlaying(const QString &query, bool playing, double positionRatio, std::function<void(bool, QString)> done);
    void showDemoPlaylist(const QString &name, const QString &trackQuery);
    void showDemoLibraryTrack(const QString &query);
    void showDemoQueue(const QString &query);
    void showDemoFileExplorer(bool library, const QString &path, const QString &trackQuery);
    bool hasTakenOverDsdDevice() const { return m_core->snapshot().canReleaseOutputDevice; }
    bool audioAnalysisRunning() const { return m_core->snapshot().analysisRunning; }

protected:
    void closeEvent(QCloseEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    friend class ScanController;
    friend class RatingSyncController;
    friend class ViewStatePersistence;
    friend class QueueSnapshotStore;
    template <typename Work, typename Done>
    void readLibrary(QObject *context, Work work, Done done)
    {
        const auto revision = ++m_readRevisions[context];
        m_libraryReader->read(context, revision, std::move(work),
            [this, context, revision, done = std::move(done)](auto result) mutable {
                if (revision != m_readRevisions.value(context)) return;
                if (result.ok()) done(std::move(*result.value));
                else if (result.status == Async::Status::Failed)
                    showLibraryReadError(context, result.error);
            });
    }
    template <typename Work, typename Done>
    void readLibrary(Work work, Done done)
    {
        auto *context = new QObject(this);
        m_libraryReader->read(context, 1, std::move(work),
            [this, context, done = std::move(done)](auto result) mutable {
                context->deleteLater();
                if (result.ok()) done(std::move(*result.value));
                else if (result.status == Async::Status::Failed)
                    showStorageError(result.error);
            });
    }
    bool browsingLocalCatalogue() const;
    void readLocalCatalogue(QObject *context, LibraryReader::CatalogueQuery query,
        std::function<void(LibraryReader::CatalogueRows)> done);
    void validateCatalogueTracks(const QVector<Track> &tracks, std::function<void(QVector<Track>)> done,
        bool resolveSelectedRecordings = false);
    void writeLibrary(LibraryWriter::StoreMask stores,
                      std::function<bool(LibraryWriter::Stores &, QString &)> work, std::function<void()> done = {});
    void showLibraryReadError(QObject *request, const Async::Error &error);
    void showStorageError(const Async::Error &error);
    void showStorageError(const QString &message);
    void loadTrackAnnotations(const QVector<Track> &tracks, QObject *context);
    void loadTrackAnnotationsForPaths(const QStringList &paths, QObject *context);
    QString trackFlagKey(const Track &track) const;
    std::optional<bool> cachedTrackFlag(const Track &track, const QString &flag) const;
    std::optional<bool> cachedTrackFlag(const QString &path, const QString &flag) const;
    void readArtistTracks(const QString &artist, const QStringList &albums,
                          std::function<void(QVector<Track>)> done);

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
    void restylePanelBorders(bool force = false);
    void openPanelOrderDialog();
    void applyTabBarVisible(bool visible);
    void openCustomizeTabBarDialog();
    void rebuildNavigationShortcuts();
    void triggerNavigationAction(const QString &actionId);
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
    ExtensionCatalogueView *ensureCatalogueView();
    void openCatalogue(const QString &extensionId, const QString &destinationId);
    void openExtensionTrackDetail(const Track &track, ExtensionCatalogue::SubjectKind kind,
                                  const QString &displayTitle = {});
    void toggleFileExplorerView();
    void jumpToPlayingSong();
    void revealTrackInLibrary(const Track &track);
    void clearPendingReveal();
    void setLibraryExplorerDirectory(const QString &path);
    void setFreeRoamDirectory(const QString &path);
    static QString browsableDirectoryPath(const QString &path);
    static QString restoredFreeRoamDirectory(const QString &path);
    void refreshLibraryFileExplorer(std::function<void()> loaded = {}, bool prioritizePending = false);
    void adoptQueueSession();
    void saveQueueState();
    void scheduleQueueStateSave(bool immediate = false);
    QJsonObject queueSnapshotObject(const QString &name, const QString &source = {}) const;
    QVector<Track> tracksFromSnapshotObject(const QJsonObject &snapshot) const;
    QJsonObject loadQueueSnapshotsRoot() const;
    QVector<SavedQueuePlaylistEntry> savedQueuePlaylistEntries() const;
    QJsonObject queueSnapshotByKey(const QString &keyOrId) const;
    void refreshSavedQueuePlaylistEntries();
    void playQueueSnapshotById(const QString &id, int startIndex);
    void enqueueSavedQueueTracks(const QVector<Track> &tracks, bool playNext);
    void addQueueSnapshotByIdToQueue(const QString &id);
    void playNextQueueSnapshotById(const QString &id);
    void deleteQueueSnapshotById(const QString &id);
    void deleteQueueSnapshotsConfirmed(const QStringList &ids);
    void configureSavedQueueLimit();
    void ensureCurrentQueueIdentity();
    bool currentQueueBacklogEligible() const;
    void pushCurrentQueueToBacklog(const QString &name, const QString &source = {});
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
    void configurePlaybackProfile();
    void applyProfileTransition(const PlaybackProfile &previous, const PlaybackProfile &next,
                                const QString &manuallyReleasedHw = {}, int manualSinkNodeId = -1);
    void configurePlaybackResume();
    void showDsdTakeoverPrompt(const Track &track, const QString &device);
    void resolveDsdTakeoverPrompt(bool accepted);
    void releaseHeldOutputDevice();
    bool canReleaseOutputDevice() const;
    void updateOutputIndicator();
    void updateDsdTakeoverPromptText();
    void configureLinkRoots();
    void configureSourceDirectories();
    void findTrackFile(const Track &track);
    void showTrackProperties(const Track &track);
    void withCurrentLocalFile(const Track &track, std::function<void(Track, MetadataBlob::FullMetadata)> use);
    void configureTrackInfoPanel();
    void configureAlbumArtResolution();
    void configureArtworkCache();
    int nowPlayingArtSize() const;
    void scheduleArtworkBudgetUpdate();
    void pushArtworkBudgetInputs();
    void noteLibraryAlbumCount(const QVector<Artist> &artists);
    void configurePlaylistMetadataDisplay();
    void configureSearchRanking();
    void configureKeybindings();
    KeyBindingOverrides savedKeyBindingOverrides(const char *scopeId) const;
    void loadSearchRankingConfig();
    void jumpToTrackInfoArtist(const QString &artistName);
    void jumpToTrackInfoAlbum(const QString &artistName, const QString &albumTitle);
    void showRadioCustomization();
    void showGenreCuration();
    void showAnalysisStatus();
    void configureSemanticProvider();
    void downloadSemanticModel();
    void startSemanticStatusRequest(bool forDownload);
    void cancelSemanticStatusRequest();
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
    bool handleAudioAnalysisProgressLine(const QString &line);
    AudioAnalysisData::LiveStatus audioAnalysisLiveStatus() const;
    QString resolveMuzaitenIndexBinary() const;
    void configureMpdSource();
    void importMpdLibraryMetadata();
    QString mpdMusicDirectory() const;
    void configureListenBrainz();
    void manageScrobblers();
    void showScrobblingDialog(ScrobblingDialog::Tab tab);
    QPointer<ScrobblersPanel> m_openScrobblersPanel;
    QString scrobbleDestinationName(const QString &destinationId) const;
    void setScrobbleDestinationEnabled(const QString &destinationId, bool enabled);
    void showListeningHistory();
    void triggerScrobbleUpload(const QString &service);
    void updateScrobbleBacklogActions();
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
    void readLibraryFileForPlayback(bool fillFinished);
    void cancelLibraryFilePlayback();
    void refuseLibraryFilePlayback(const QString &reason);
    void playNextTracks(const QVector<Track> &tracks);
    void addTracksToQueue(const QVector<Track> &tracks);
    void enqueueTracksFromUi(const QVector<Track> &tracks, QueueAddMode mode);
    void enqueueValidatedTracks(const QVector<Track> &tracks, QueueAddMode mode, bool temporary);
    void enqueueTracksFromMenu(const QVector<Track> &tracks, QueueAddMode mode, bool temporary);
    bool queueIsPlaylistSourced() const;
    void unlinkQueueFromPlaylist();
    void openQueuePlaylistDiffDialog();
    void pushTracksToRemotePlaylist(const QString &suggestedTitle, const QVector<Track> &tracks);
    void startExtensionRadioFromTrack(const QString &extensionId, const Track &seedTrack);
    void startExtensionRadioFromTrackImpl(const QString &extensionId, const Track &seedTrack, bool appendOnly);
    void tuneActiveExtensionRadio(const QString &chipId);
    void loadMoreExtensionRadio();
    void dismissActiveExtensionRadio();
    void updateQueueLoadMoreState();
    void requestMoreQueueTracks();
    void setQueueAutoplay(bool enabled, bool fromUi);
    void maybeAutoplayQueueTopUp();
    void fetchExtensionTrackThumbnail(const Track &track, std::function<void(QImage)> done);
    void onExtensionThumbCacheReady(QUuid route, quint64 token, ArtworkImage cached);
    void requestExtensionTrackThumbnailFromHost(const QString &extId, const QString &connId,
                                                const QString &artRef, const QString &sha256,
                                                std::function<void(QImage)> done);
    QHash<QString, std::pair<int, QString>> lookupExtensionTrackRatings(const QVector<Track> &tracks) const;
    void sendExtensionTrackFeedback(const QString &extensionId, const QString &itemKey, const QString &feedback);
    void refreshExtensionQueueCapabilities();
    PlaylistMirrorChoice promptPlaylistMirror(int trackCount);
    void moveQueueRows(const QVector<int> &rows, int destinationRow);
    void removeQueueRows(const QVector<int> &rows);
    void clearQueue();
    void clearPlayNextPriority();
    void syncRadioUiState();
    void startRadioFromTracks(const QVector<Track> &tracks);
    void startRadioFromSeeds(const QStringList &paths);
    void startRadioFromSeed(const QString &path);
    void startArtistRadio(const QString &artistName);
    void applyTrackFlag(const Track &track, const QString &flag, bool on);
    void dispatchTrackFlagBatch(const QString &flag);
    void startMix(const QString &mode);
    void patchQueueTracksFromMetadata(const QVector<Track> &tracks);
    void patchQueueRows(const QVector<int> &rows);
    void refreshPlayNextRange();
    void syncQueueState();
    void refreshQueueSourceDependentUi();
    void refreshPlaylistNowPlaying();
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
    void replaceQueueWithTracks(const QVector<Track> &tracks, int playIndex,
                                const QString &sourceKind = {},
                                qint64 sourcePlaylistId = 0,
                                const QString &sourceName = {}, const QString &coreId = {});
    quint64 beginQueueReplaceIntent();
    void snapshotCurrentQueueAsPrevious(const QString &source = {});
    void restorePreviousQueue();
    void saveCurrentQueueAs();
    void mergeSavedQueueViaPlayNext();
    int savedQueueLimitSetting() const;
    int radioSavedQueueLimitSetting() const;
    bool savedQueueUnlimitedSetting() const;
    bool radioSavedQueueUnlimitedSetting() const;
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
    void cancelScan();
    void attemptDeviceTakeover();
    void pumpMetadataFill();
    void startMetadataFill(const QStringList &paths);
    void ensureDirectoryScanned(const QString &directory);
    int scanProfileSetting() const;  // 0 Background, 1 Balanced, 2 Turbo
    int analysisPowerSetting() const; // 0 Background, 1 Balanced, 2 Turbo
    bool guessedPlaceholdersEnabled() const;  // scan.guessedPlaceholders setting (default on)
    void scheduleIncrementalRefresh();  // throttled browse/explorer refresh during ingest
    void flushIncrementalRefresh();     // force a refresh now and stop the throttle
    void removeMissingTracks();
    void applyCurrentArtwork(const QImage &image);
    void onArtworkReady(const QString &token, const ArtworkImage &image, quint64 generation);
    void onArtworkMissing(const QString &token, quint64 generation);
    StoreFile databasePath() const;
    void openPlaylistAddModal(qint64 playlistId);
    void openCorePlaylistModal(qint64 playlistId, qint64 itemId, const QString &query);
    void validatePlaylistTracks(const QVector<Track> &tracks, std::function<void(QVector<Track>)> done);
    void openPlaylistImportDialog(qint64 playlistId);
    void importAsNewPlaylist();
    void importDroppedFiles(const QStringList &paths);
    void commitImportResults(qint64 playlistId, const PlaylistImportDialog &dialog);
    void commitImportItems(qint64 playlistId, const QVector<PlaylistImportMatch> &matches,
                           const PlaylistImport::ImportHeader &header,
                           const QHash<int, QString> &resolved);
    void cancelDropImport();
    void onDropImportPlaylistFinished(qint64 playlistId);
    void stopPlaylistImport(qint64 playlistId);
    void finishDropImport(bool interrupted, const QString &error);
    void openPlaylistEditModal(qint64 playlistId, qint64 itemId, const QString &query);
    void resolvePlaylistMultiMatches(qint64 playlistId);
    void openAddToPlaylistDialog(const QVector<Track> &tracks);
    void openSemanticSearchDialog();
    // keepShown leaves the cover on screen until the reply replaces it, for a
    // refresh of the same track.
    void updateCurrentAlbumArt(bool keepShown = false);
    void updateServiceAlbumArt();
    void sendServiceAlbumArt(QUuid handle, quint64 generation, ArtworkImage cached = {});
    void applyTrackInfoPaneVisible(bool visible);
    void applyCompactMenu(bool compact);
    void rememberCurrentSourceSelection();
    void restoreCurrentSourceSelection();

    QLabel *m_loadingPage = nullptr;
    std::optional<MainView> m_requestedView;
    std::optional<bool> m_requestedCompactMenu;
    std::function<void()> m_afterLoading;
    ArtistSidebar *m_artistSidebar = nullptr;
    QStackedWidget *m_mainStack = nullptr;
    ExtensionCatalogueView *m_catalogueView = nullptr;
    QVector<ExtensionStatus> m_extensions;
    struct ActiveExtensionRadio {
        QString extensionId;
        QString sessionId;
        QString title;
        QVector<ExtensionRadioChip> chips;
        QString nextCursor;
        bool loadingMore = false;
        QString accountPin;
    };
    std::optional<ActiveExtensionRadio> m_activeExtensionRadio;
    bool m_settingExtensionRadioQueue = false;
    bool m_queueAutoplay = false;
    bool m_autoplayTopUpInFlight = false;
    QString m_autoplayLastSeedKey;
    QPointer<QWidget> m_preCatalogueFocus;
    MainView m_preCatalogueView = MainView::LibraryPanels;
    QSplitter *m_rootSplitter = nullptr;
    QStackedWidget *m_libraryCenterStack = nullptr;
    QSplitter *m_centerSplitter = nullptr;
    PlayerBar *m_playerBar = nullptr;
    NavigationBar *m_navBar = nullptr;
    QVector<QShortcut *> m_navigationShortcuts;
    ReadFailureBanner *m_albumFailureBanner = nullptr;
    AlbumGrid *m_albumGrid = nullptr;
    ReadFailureBanner *m_trackFailureBanner = nullptr;
    TrackTable *m_trackTable = nullptr;
    MusicExplorerView *m_musicExplorerView = nullptr;
    RightSidebar *m_rightSidebar = nullptr;
    QueueScreen *m_queueScreen = nullptr;
    QueueStore *m_queueStore = nullptr;
    FileExplorerView *m_libraryFileExplorer = nullptr;
    QString m_statusCode;
    bool m_fileExplorerReady = false;
    FileExplorerView *m_freeRoamFileExplorer = nullptr;
    SearchView       *m_searchView = nullptr;
    SemanticSearchDialog *m_semanticSearchDialog = nullptr;
    PlaylistView     *m_playlistView = nullptr;
    PanelSearchController *m_panelSearch = nullptr;
    QProgressBar *m_scanProgress = nullptr;
    QProgressBar *m_radioProgress = nullptr;
    QPushButton *m_stopScanButton = nullptr;
    QPushButton *m_takeOverDeviceButton = nullptr;
    QLabel *m_outputIndicator = nullptr;
    bool m_dsdTakeoverPromptActive = false;
    int m_dsdTakeoverSecondsRemaining = 0;
    QString m_pendingDsdTakeoverName;
    CoreClient *m_core = nullptr;
    std::function<void()> m_closeHandler;
    PlayerClient *m_player = nullptr;
    BackendClient *m_playback = nullptr;
    LibraryReader *m_libraryReader = nullptr;
    LibraryWriter *m_libraryWriter = nullptr;
    SettingsMirror *m_state = nullptr;
    SettingsMirror *m_librarySettings = nullptr;
    QObject *m_artistRequests = nullptr;
    QObject *m_albumRequests = nullptr;
    QObject *m_trackRequests = nullptr;
    QObject *m_directoryRequests = nullptr;
    struct LibraryFilePlay {
        QUuid request;
        Track selection;
    };
    std::optional<LibraryFilePlay> m_libraryFilePlay;
    QObject *m_libraryFilePlayRequests = nullptr;
    std::shared_ptr<std::atomic_bool> m_adHocPlayCancel;
    Async::Revision m_playbackIntent = 0;
    std::shared_ptr<quint64> m_queueReplaceRevision = std::make_shared<quint64>(0);
    bool m_librarySourcesChanging = false;
    QObject *m_queueAnnotationRequests = nullptr;
    QObject *m_bulkAnnotationRequests = nullptr;
    QHash<QObject *, Async::Revision> m_readRevisions;
    quint64 m_extensionsGeneration = 0;
    bool m_extensionApprovalsSettled = false;
    QString m_lastExtensionArtTriggerSig;
    quint64 m_catalogueEpoch = 0;
    QTimer *m_catalogueRefresh = nullptr;
    QTimer *m_playlistRefresh = nullptr;
    bool m_catalogueChangedWhileScanning = false;
    bool m_searchInvalidationDeferred = false;
    struct AnnotationLoad {
        QObject *receiver;
        Async::Revision revision = 0;
    };
    QHash<QObject *, AnnotationLoad> m_annotationLoads;
    quint64 m_flagWriteEpoch = 0;
    struct FlagWrite {
        quint64 edit = 0;
        quint64 committed = 0;
    };
    struct PendingFlagEdit {
        QString path;
        std::optional<ExtensionTrackOwnerKey> ownerKey;
        QString recordingId;
        QString extensionListingId;
        QString queueOccurrenceId;
        bool serviceTrack = false;
        std::optional<bool> confirmed;
        bool desired = false;
        bool inFlight = false;
        bool inFlightValue = false;
        quint64 editEpoch = 0;
        quint64 inFlightEpoch = 0;
    };
    QHash<QString, QHash<QString, FlagWrite>> m_trackFlagWrites;
    QHash<QPair<QString, QString>, PendingFlagEdit> m_pendingFlagEdits;
    QSet<QString> m_inFlightFlagKinds;
    QHash<QString, QHash<QString, bool>> m_trackFlags;
    std::optional<Async::Error> m_queueAnnotationError;
    bool m_queueAnnotationErrorRefresh = false;
    bool m_hasConfirmedArtists = false;
    LibrarySource m_confirmedArtistsSource = LibrarySource::Local;
    QString m_confirmedAlbumsArtist;
    LibrarySource m_confirmedAlbumsSource = LibrarySource::Local;
    QString m_confirmedTracksArtist;
    QString m_confirmedTracksAlbumFilter;
    LibrarySource m_confirmedTracksSource = LibrarySource::Local;
    QString m_confirmedExplorerDirectory;
    bool m_hasConfirmedExplorerDirectory = false;
    QHash<QString, QString> m_pickReasons;
    QVector<Album> m_visibleAlbums;
    qint64 m_mpdSourceId = 0;
    quint64 m_takeoverRequestId = 0;
    QString m_currentArtist;
    QString m_selectedAlbumTitle;
    QStringList m_selectedAlbumTitles;
    // A reveal whose artist rows are still loading. Applied when the matching
    // artist and album finish loading, cleared by the next user selection.
    QString m_pendingRevealPath;
    QString m_pendingRevealTrackKey;
    QString m_pendingRevealArtist;
    QString m_pendingRevealAlbum;
    bool m_pendingRevealMusicExplorer = false;
    QString m_loadedPanelArtist;
    QString m_loadedPanelAlbumFilter;
    QString m_localArtist;
    QString m_coreArtist;
    QString m_coreAlbums;
    QString m_localAlbumTitle;
    QString m_mpdArtist;
    QString m_mpdAlbumTitle;
    PlaybackProfile m_playbackProfile;
    qint64 m_mirrorPromptSuppressedForPlaylist = 0;
    PlaylistMirrorChoice m_rememberedMirrorChoice = PlaylistMirrorChoice::AddToPlaylist;
    LibrarySource m_librarySource = LibrarySource::Local;
    LibrarySource m_loadedPanelSource = LibrarySource::Local;
    MainView m_mainView = MainView::LibraryPanels;
    QString m_libraryExplorerDirectory;
    QString m_freeRoamDirectory;
    ScanController *m_scanController = nullptr;
    RatingSyncController *m_ratingSyncController = nullptr;
    ViewStatePersistence *m_viewStatePersistence = nullptr;
    QueueSnapshotStore *m_queueSnapshotStore = nullptr;
    ArtworkCache  *m_artworkCache = nullptr;
    QTimer        *m_artworkBudgetTimer = nullptr;
    qint64         m_libraryAlbumCount = -1;
    ArtworkCacheUsage m_artworkUsage;
    quint64 m_currentArtGeneration = 0;
    std::optional<QString> m_serviceArtOccurrence;
    QUuid m_serviceArtHandle;
    struct PendingThumbCacheLookup {
        QString extId;
        QString connId;
        QString artRef;
        QString sha256;
        std::function<void(QImage)> done;
    };
    QUuid m_thumbCacheRoute = QUuid::createUuid();
    quint64 m_thumbCacheToken = 0;
    QHash<quint64, PendingThumbCacheLookup> m_pendingThumbLookups;
    bool m_restylingPanelBorders = false;
    bool m_backfillWasRunning = false;
    AudioAnalysisData::LiveStatus m_audioAnalysisRunState;
    bool m_audioAnalysisRestartPending = false;
    bool m_semanticStatusForDownload = false;
    quint64 m_semanticStatusGeneration = 0;
    QPointer<QDialog> m_semanticStatusDialog;
    QTimer *m_semanticStatusPathTimer = nullptr;
    QString m_semanticStatusBinary;
    QString m_semanticStatusDataDir;
    QString m_semanticStatusProviderPath;
    QSet<qint64> m_dropImportPlaylists;  // placeholders still being filled
    bool m_dropImportSelectNext = false;
    bool m_savePlaybackPositionEnabled = true;
    bool m_restorePlaybackStateEnabled = true;
    bool m_loadingViewSettings = false;
    bool m_applyingTrackTableViewSettings = false;
};
