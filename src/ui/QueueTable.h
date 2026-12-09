#pragma once

#include "extensions/ServiceRouting.h"

#include "core/AsyncResult.h"
#include "core/Track.h"
#include "runtime/CoreCommands.h"
#include "search/SearchMatcher.h"
#include "ui/KeyBindingTypes.h"
#include "ui/KeybindCatalog.h"
#include "ui/PanelBorderStyle.h"
#include "ui/TrackTableRowStyle.h"

#include <QHash>
#include <QImage>
#include <QPair>
#include <QPixmap>
#include <QPointer>
#include <QSet>
#include <QWidget>

#include <functional>
#include <optional>

class ArtworkCache;
struct ArtworkImage;
class QueueStore;
class QAbstractTableModel;
class QCheckBox;
class QLabel;
class QLineEdit;
class QMenu;
class QPushButton;
class QStyledItemDelegate;
class QTableView;
class PanelSearchBar;
class ReadFailureBanner;
class ResponsiveColumnLayout;
class StarRatingDelegate;

enum class QueueTablePreset {
    Sidebar,
    FullScreen,
};

class QueueTable final : public QWidget {
    Q_OBJECT

public:
    explicit QueueTable(QueueTablePreset preset, QWidget *parent = nullptr);

    void setQueueStore(QueueStore *store);
    void setArtworkCache(ArtworkCache *cache);
    void setExtensionArtworkFetcher(std::function<void(const Track &, std::function<void(QImage)>)> fetcher);
    void clearMissingExtensionArtwork();
    void setArtworkFitMode(ArtworkFitMode mode, bool emitChanged = false);
    ArtworkFitMode artworkFitMode() const;
    void setLoadMoreState(bool hasMore, bool loading = false, bool dynamicFeed = false);
    void setAutoplayEnabled(bool enabled);
    bool autoplayEnabled() const;
    void setServiceRouting(std::shared_ptr<const ServiceRoutingTable> routing);
    void setPickReasonResolver(std::function<QString(const QString &)> resolver);
    void setTrackFlagResolver(std::function<std::optional<bool>(const Track &, const QString &)> resolver);
    void setAnnotationLoadError(const Async::Error &error, bool refreshFailed);
    void clearAnnotationLoadError();
    bool hasAnnotationLoadError() const;
    QString viewSettingsJson() const;
    void applyViewSettingsJson(const QString &json);
    void resetViewSettings();
    QWidget *navigationWidget() const;
    int rowCount() const;
    int currentRow() const;
    void setCurrentRow(int row);
    void setCurrentRow(int row, int scrollDirection);
    void moveCurrentRow(int delta);
    // Moves the selected rows one place up (delta < 0) or down; discontiguous
    // selections gather into a single ordered block shifted in that direction.
    void moveSelectedRows(int delta);
    void moveSelectedRowsTo(int destination, int direction = 0);
    void moveSelectedRowsToTop();
    void moveSelectedRowsToBottom();
    void promoteSelectedRowsToPlayNext();
    void cutSelectedRows();
    void copySelectedRows();
    void pasteTracks();
    void deduplicateQueue();
    void undoQueueEdit();
    void redoQueueEdit();
    void activateCurrentRow();
    // Centers the playing row and makes it the cursor row.
    void revealCurrentPlaying();
    // Makes the playing row the cursor row, scrolling only when it is off screen.
    void followCurrentPlaying();
    void selectForDemo(const QString &query);
    void setNavigationScrollPadding(int rows);
    void setKeyBindingProfileName(const QString &name);
    QString keyBindingProfileName() const { return m_keyBindingProfileName; }
    void setKeyBindingOverrides(const KeyBindingOverrides &overrides);
    void setTableBorders(PanelBorderEdges edges);
    void setTableTopBorderVisible(bool visible);
    // Gates the "Unlink queue from playlist" context-menu entry, shown only while
    // the live queue is mirroring a playlist.
    void setQueueIsPlaylistSourced(bool sourced);
    void setRadioActive(bool active) { m_radioActive = active; }
    void setExtensionRadioProviders(const QVector<QPair<QString, QString>> &providers);
    void setExtensionFeedbackProviders(const QSet<QString> &extensionIds);
    void refreshTheme();

signals:
    void personalMenuRequested(class QMenu &menu, const Track &track);
    void queueCommandRequested(CoreCommand command);
    void trackActivated(int index);
    void startRadioRequested(const QVector<Track> &tracks);
    void startExtensionRadioRequested(const QString &extensionId, const Track &seedTrack);
    void extensionTrackFeedbackRequested(const QString &extensionId, const QString &itemKey, const QString &feedback);
    void openExtensionAlbumRequested(const Track &track);
    void openExtensionArtistRequested(const Track &track);
    void trackFlagChanged(const Track &track, const QString &flag, bool on);
    void trackRatingChanged(const Track &track, int rating0To100);
    void rowsMoveRequested(const QVector<int> &rows, int destinationRow);
    void rowsRemoveRequested(const QVector<int> &rows);
    void removeAllMissingTracksRequested();
    void clearRequested();
    void clearPlayNextPriorityRequested();
    void saveQueueAsRequested();
    void restorePreviousQueueRequested();
    void refreshRadioPicksBelowRequested(int row);
    void unlinkFromPlaylistRequested();
    void findFileRequested(const Track &track);
    void trackLibraryRequested(const Track &track);
    void addToPlaylistRequested(const QVector<Track> &tracks);
    void propertiesRequested(const Track &track);
    void viewSettingsChanged();
    void annotationRetryRequested();
    void loadMoreRequested();
    void autoplayToggled(bool enabled);
    void nearBottomReached();

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    void showHeaderMenu(const QPoint &pos);
    void showQueueMenu(const QPoint &pos);
    void appendQueueWideActions(QMenu &menu);
    void setHoveredRow(int row);
    void updateHoverFromCursor();
    void applyPresetDefaults();
    void applyTableFrameStyle();
    void setHeaderHeight(int height);
    bool handleKeyPress(QKeyEvent *event);
    void applyKeyBindings();
    int pageStepRows() const;
    QVector<int> selectedRowsForAction() const;
    Track currentTrackForAction() const;
    void scheduleRestoreScrollToCurrentRow();
    void restoreScrollToCurrentRowOnce();
    std::shared_ptr<const ServiceRoutingTable> m_serviceRouting;
    QPixmap coverForRow(int row, const Track &track);
    void onArtworkReady(const QString &token, const ArtworkImage &image, quint64 generation);
    void onArtworkMissing(const QString &token, quint64 generation);
    void onExtensionCoverStored(const QString &mediaPath, const QString &refKey, const QString &albumKey);
    void applyLoadMoreFooterStyle();

    QueueTablePreset m_preset = QueueTablePreset::Sidebar;
    QueueStore *m_store = nullptr;
    QPointer<ArtworkCache> m_artworkCache;
    std::function<void(const Track &, std::function<void(QImage)>)> m_extensionArtworkFetcher;
    QHash<QString, QPixmap> m_localCoverCache;
    QSet<QString> m_pendingArtTokens;
    QSet<QString> m_missingArtTokens;
    QHash<QString, QVector<int>> m_artTokenRows;
    quint64 m_artGeneration = 0;
    QWidget *m_loadMoreFooter = nullptr;
    QPushButton *m_loadMoreButton = nullptr;
    QWidget *m_autoplayBar = nullptr;
    QCheckBox *m_autoplayCheck = nullptr;
    Async::Revision m_dragRevision = 0;
    QVector<RowRef> m_dragRows;
    KeyBindingMap m_keyBindings;
    QString m_keyBindingProfileName;
    KeyBindingOverrides m_keyBindingOverrides;
    QSet<QKeySequence> m_removedKeys;
    QTableView *m_view = nullptr;
    QAbstractTableModel *m_model = nullptr;
    QStyledItemDelegate *m_itemDelegate = nullptr;
    StarRatingDelegate *m_ratingDelegate = nullptr;
    ResponsiveColumnLayout *m_columnLayout = nullptr;
    int m_hoveredRow = -1;
    int m_pendingRestoreRow = -1;
    // Rows a keyboard move placed, reselected when the reordered queue arrives.
    struct MovedRows {
        int first = -1;
        int count = 0;
        int cursor = -1;
        int direction = 0;
    };
    std::optional<MovedRows> m_movedRows;
    bool m_showPlayNextBadge = true;
    bool m_showPlayNextTitleAccent = false;
    PanelBorderEdges m_tableBorders;
    std::function<std::optional<bool>(const Track &, const QString &)> m_trackFlagResolver;
    ReadFailureBanner *m_annotationFailureBanner = nullptr;
    bool m_restoreScrollPending = false;
    bool m_restoreScrollScheduled = false;
    bool m_queueIsPlaylistSourced = false;
    bool m_radioActive = false;
    QVector<QPair<QString, QString>> m_extensionRadioProviders;
    QSet<QString> m_extensionFeedbackProviders;

    // Incremental "/" find (FullScreen preset only); null for the sidebar preset.
    PanelSearchBar *m_search = nullptr;
};
