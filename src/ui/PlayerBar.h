#pragma once

#include "player/PlayerCore.h"
#include "extensions/ExtensionTypes.h"
#include <functional>
#include <optional>
#include <variant>

#include <QElapsedTimer>
#include <QList>
#include <QWidget>

class QAction;
class QLabel;
class QMenu;
class QSlider;
class QImage;
class AlbumArtView;

class PlayerBar final : public QWidget {
    Q_OBJECT

public:
    explicit PlayerBar(QWidget *parent = nullptr);

    void setStartupPending(bool pending);
    void setExtensions(const QVector<ExtensionStatus> &extensions);
    void setTrackText(const QString &text);
    void setTrackInfo(const QString &title, const QString &subtitle, int rating0To100);
    struct PersonalControls {
        int rating;
        QString ratingDescription, preferenceDescription, heartAction, detailsAction;
        std::function<void(int)> rate;
        std::function<void()> heart, clearDislike, inspect;
        std::function<void(QMenu &)> preferenceMenu;
    };
    void setPersonalControls(bool selected, std::optional<PersonalControls> controls = {});
    void setTrackInfoPaneVisible(bool visible);
    void setTabBarVisible(bool visible);
    void setScrobbleOffline(bool offline);
    // running: show live status text + Cancel, disable the start actions.
    // idle: hide status unless statusText carries a last-outcome message,
    // hide Cancel, re-enable the start actions. lbResumable relabels the
    // ListenBrainz action to "Resume…" when a prior import was interrupted.
    void setBackfillStatus(bool running, const QString &statusText, bool lbResumable);
    void setAudioAnalysisRunStatus(bool running, const QString &statusText);
    void setListUnsupportedFiles(bool show);
    // 0 = Background, 1 = Balanced, 2 = Turbo (matches ScanPipeline::Profile order).
    void setScanProfile(int profile);
    void setAnalysisPower(int power);
    void setSemanticAnalysisEnabled(bool enabled);
    void setShowGuessedPlaceholders(bool show);
    void setExplorerOptionsVisible(bool visible);
    // The small album art sits in the player bar on every screen that does not
    // already show artwork of its own; the library views show it in the right
    // sidebar, so the bar leaves it out there.
    void setAlbumArtVisible(bool visible);
    void setPlaylistViewActionsActive(bool active);
    // Disabled while the queue is mirroring a playlist: merging a saved queue
    // there is almost never intended (it would silently append to the playlist).
    void setMergeSavedQueueEnabled(bool enabled);
    void setAlbumArt(const QString &imagePath);
    void setAlbumArt(const QImage &image);
    void setCompactMenu(bool compact);
    void setAlwaysShowTray(bool enabled);
    // Native DSD can temporarily take a card away from PipeWire. Surface the
    // release command only while muzaiten owns such a takeover.
    void setReleaseDeviceVisible(bool visible);
    void setPlaying(bool playing);
    void setPosition(qint64 positionMs, qint64 durationMs);
    void setStopAfterStatus(const PlayerCore::StopAfterStatus &status);
    void setVolume(int volume0To100);
    int volume() const;
    void setVolumeControlEnabled(bool enabled);
    // Reflect externally-driven mode state (persisted settings, MPRIS) on the
    // transport buttons without re-emitting a change request.
    void setRepeatMode(RepeatMode mode);
    void setShuffleMode(ShuffleMode mode);
    // Hidden while no radio session is running; shown (checked) while one is
    // active. Driven by PlayerCore::radioActiveChanged via MainWindow.
    void setRadioActive(bool active);
    // Reflects AppCore::radioAdventurous() on the right-click menu's checkable
    // action; synced by MainWindow on radioMenuAboutToShow. Signal-blocked while
    // set so this never re-emits radioAdventurousChanged.
    void setRadioAdventurous(bool on);
    void setRadioAnchorMode(const QString &mode);
    // Cycle the modes as a left-click would; lets keyboard shortcuts share the
    // exact same behaviour as the buttons.
    void cycleRepeatMode();
    void cycleShuffleMode();
    void scheduleThemeRefresh();
    void setRecoveryFolderAvailable(bool available);
    void setLegacyAdoptionAvailable(bool available);

protected:
    void changeEvent(QEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;

signals:
    void extensionsMenuAboutToShow();
    void recoveryFolderRequested();
    void legacyAdoptionRequested();
    void manageExtensionsRequested();
    void extensionActionRequested(QString extensionId, ExtensionAction action);
    void extensionDestinationRequested(QString extensionId, QString destination);
    void openLibraryRequested();
    void sourceDirectoriesRequested();
    void scanEnabledSourcesRequested();
    void forceRescanRequested();
    void scanProfileChanged(int profile);
    void analysisPowerChanged(int power);
    void showGuessedPlaceholdersChanged(bool show);
    void removeMissingTracksRequested();
    void syncCurrentTrackRatingTagsRequested();
    void syncCurrentArtistRatingTagsRequested();
    void syncAllSavedRatingTagsRequested();
    void retryPendingRatingTagsRequested();
    void playbackProfileRequested();
    void playbackResumeRequested();
    void releaseDeviceRequested();
    // The Playback menu is opening — owners refresh the "Release device" item's
    // availability (it depends on live device-hold state).
    void playbackMenuAboutToShow();
    void currentTrackLibraryRequested();
    void currentTrackFileRequested();
    void currentTrackContextMenuRequested(QMenu &menu);
    void linkRootsRequested();
    void mpdSourceRequested();
    void mpdImportRequested();
    void listeningHistoryRequested();
    void scrobblersMenuAboutToShow();
    void backfillStartRequested(QString service);
    void backfillCancelRequested();
    void compactMenuChanged(bool compact);
    void alwaysShowTrayChanged(bool enabled);
    void listUnsupportedFilesChanged(bool show);
    void trackInfoPaneVisibleChanged(bool visible);
    void tabBarVisibleChanged(bool visible);
    void customizeTabsRequested();
    void trackInfoPaneSettingsRequested();
    void albumArtResolutionRequested();
    void artworkCacheRequested();
    void playlistMetadataDisplayRequested();
    void searchRankingRequested();
    void keybindingsRequested();
    void resetPanelOrderRequested();
    void resetViewPreferencesRequested();
    void panelOrderRequested();
    void queueViewRequested();
    void queueClearRequested();
    void queueClearPlayNextPriorityRequested();
    void queueSaveAsRequested();
    void queueRestorePreviousRequested();
    void queueMergeSavedRequested();
    void queueSavedLimitRequested();
    void playlistViewRequested();
    void playlistNewRequested();
    void playlistAddSongRequested();
    void playlistPlayRequested();
    void playlistPlayNextRequested();
    void playlistAddToQueueRequested();
    void playlistRenameRequested();
    void playlistExportRequested();
    void playlistDeleteRequested();
    void playlistMoveItemUpRequested();
    void playlistMoveItemDownRequested();
    void manageScrobblersRequested();
    void lastFmSettingsRequested();
    void scrobbleOfflineChanged(bool offline);
    void previousRequested();
    void playPauseRequested();
    void nextRequested();
    void stopRequested();
    void stopAfterMinutesRequested(int minutes);
    void stopAfterCompletionsRequested(int count);
    void stopAfterCustomRequested();
    void stopAfterCancelRequested();
    void seekRequested(qint64 positionMs);
    void volumeChanged(int volume0To100);
    void currentTrackRatingChanged(int rating0To100);
    void repeatModeChangeRequested(RepeatMode mode);
    void shuffleModeChangeRequested(ShuffleMode mode);
    void audioAnalysisStartRequested();
    void audioAnalysisCancelRequested();
    void libraryShuffleSettingsRequested();
    void radioShuffleSettingsRequested();
    void rediscoveryMixRequested();
    void deepCutsMixRequested();
    void stopRadioRequested();
    // The radio button's right-click menu is opening; MainWindow refreshes the
    // "Adventurous" checked state (it depends on live AppCore state) via
    // setRadioAdventurous before it's shown.
    void radioMenuAboutToShow();
    void radioAdventurousChanged(bool on);
    void radioAnchorModeChanged(const QString &mode);
    void radioExplorationSettingsRequested();
    void radioBatchSizeSettingsRequested();
    void radioRefillThresholdSettingsRequested();
    void radioCustomizationRequested();
    void tasteProfilesRequested();
    void genreCurationRequested();
    void analysisStatusRequested();
    void semanticAnalysisEnabledChanged(bool enabled);
    void semanticProviderSetupRequested();
    void semanticModelDownloadRequested();
    void duplicateCopiesRequested();
    // Menu-bar Radio entries; seeded from whatever is currently playing, so
    // the owner validates there IS a current track and reports otherwise.
    void startRadioFromCurrentRequested();
    void startArtistRadioFromCurrentRequested();
    void aboutRequested();

private:
    QList<QAction *> m_runtimeActions;
    QList<QWidget *> m_runtimeControls;
    void refreshTheme();
    void restyleFrame(bool force = false);
    void restyleMenuBar(bool force = false);
    void updateTransportIcons();
    void updateShuffleIcon();
    void updateRepeatIcon();
    void updateRadioIcon();
    QMenu *buildStopAfterMenu(QMenu *parentMenu, QAction **persistentCancelAction = nullptr);
    void refreshStopAfterIndicator();
    bool shouldHoldTransitionPosition(qint64 positionMs, qint64 durationMs);

    class QToolButton *m_menuButton = nullptr;
    class QToolButton *m_volumeButton = nullptr;
    QWidget *m_menuStrip = nullptr;
    class QMenuBar *m_menuBar = nullptr;
    class QToolButton *m_previous = nullptr;
    class QToolButton *m_playPause = nullptr;
    class QToolButton *m_next = nullptr;
    class QToolButton *m_shuffle = nullptr;
    class QToolButton *m_repeat = nullptr;
    class QToolButton *m_radio = nullptr;
    QMenu *m_extensionsMenu = nullptr;
    struct ExtensionMenuEntry {
        QString extension, name;
        std::variant<ExtensionDestination, ExtensionAction> entry;
        bool operator==(const ExtensionMenuEntry &) const = default;
    };
    QVector<ExtensionMenuEntry> m_extensionMenuEntries;
    class QMenu *m_radioMenu = nullptr;
    class QAction *m_radioAdventurousAction = nullptr;
    // Menu-bar mirrors of the radio indicator's session controls; kept in
    // sync with m_radioAdventurousAction by setRadioAdventurous.
    class QAction *m_radioBarAdventurousAction = nullptr;
    class QAction *m_radioPinnedAction = nullptr;
    class QAction *m_radioDriftAction = nullptr;
    class QAction *m_stopRadioAction = nullptr;
    RepeatMode m_repeatMode = RepeatMode::Off;
    ShuffleMode m_shuffleMode = ShuffleMode::Off;
    bool m_radioActive = false;
    class QAction *m_compactMenu = nullptr;
    class QAction *m_alwaysShowTray = nullptr;
    QAction *m_recoveryFolder = nullptr;
    QAction *m_legacyAdoption = nullptr;
    class QAction *m_listUnsupportedFiles = nullptr;
    class QAction *m_scanProfileActions[3] = {nullptr, nullptr, nullptr};
    class QAction *m_analysisPowerActions[3] = {nullptr, nullptr, nullptr};
    class QAction *m_showGuessedPlaceholders = nullptr;
    class QAction *m_trackInfoPaneVisible = nullptr;
    class QAction *m_showTabBar = nullptr;
    class QAction *m_scrobbleOffline = nullptr;
    class QAction *m_backfillStatusAction = nullptr;
    class QAction *m_importListenBrainzAction = nullptr;
    class QAction *m_syncLastFmAction = nullptr;
    class QAction *m_cancelBackfillAction = nullptr;
    class QAction *m_audioAnalysisRunStatusAction = nullptr;
    class QAction *m_analyzeAudioAction = nullptr;
    class QAction *m_semanticAnalysisEnabledAction = nullptr;
    class QAction *m_cancelAudioAnalysisAction = nullptr;
    class QAction *m_mergeSavedQueueAction = nullptr;
    class QAction *m_releaseDeviceAction = nullptr;
    QList<class QAction *> m_playlistViewActions;
    QLabel *m_title = nullptr;
    QLabel *m_subtitle = nullptr;
    QLabel *m_nowPlaying = nullptr;
    QWidget *m_rating = nullptr;
    class QToolButton *m_heart = nullptr;
    class QToolButton *m_dislike = nullptr;
    class QToolButton *m_personalDetails = nullptr;
    bool m_personalSelected = false;
    std::optional<PersonalControls> m_personal;
    AlbumArtView *m_albumArt = nullptr;
    QLabel *m_elapsed = nullptr;
    QLabel *m_duration = nullptr;
    QSlider *m_progress = nullptr;
    class QToolButton *m_stopAfterIndicator = nullptr;
    class QTimer *m_stopAfterDisplayTimer = nullptr;
    class QAction *m_stopAfterCancelAction = nullptr;
    PlayerCore::StopAfterStatus m_stopAfterStatus;
    QElapsedTimer m_stopAfterDisplayClock;
    qint64 m_stopAfterDisplayRemainingMs = 0;
    QElapsedTimer m_trackStartGuardTimer;
    qint64 m_lastProgressPositionMs = 0;
    qint64 m_lastProgressDurationMs = -1;
    bool m_trackStartGuardActive = false;
    bool m_hasTrack = false;
    bool m_isPlaying = false;
    bool m_usingArtFallback = true;
    bool m_themeRefreshPending = false;
    bool m_restylingFrame = false;
    bool m_restylingMenuBar = false;
};
