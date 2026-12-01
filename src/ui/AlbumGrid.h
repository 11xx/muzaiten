#pragma once

#include "core/Album.h"
#include "core/MusicSort.h"
#include "search/SearchMatcher.h"

#include <QHash>
#include <QListView>
#include <QSet>
#include <QVector>

#include <list>

class ArtworkCache;
class QEvent;
class QImage;
class QMouseEvent;
class QRubberBand;
class QStandardItem;
class QTimer;
class QWheelEvent;

class AlbumGrid final : public QListView {
    Q_OBJECT

public:
    explicit AlbumGrid(QWidget *parent = nullptr);
    ~AlbumGrid() override;

    void setArtworkCache(ArtworkCache *cache);
    // freshLoad = true when loading a different artist's albums; it shows a
    // per-album loading spinner while art is fetched. Within-artist selection
    // changes and narrow rating refreshes pass false (no spinner).
    void setAlbums(const QVector<Album> &albums, bool freshLoad = false);
    void updateReleaseRating(const QString &releaseKey, int rating0To100, bool hasUserRating);
    // Drops the decoded cover thumbnails (reverting every cell to the fallback
    // art) to reclaim memory while the window is minimized; reloadArtwork()
    // re-streams visible covers when restored. Album rows, layout, and
    // selection survive untouched.
    void releaseArtwork();
    void reloadArtwork();
    // Byte cap on resident decoded cover thumbnails held on grid items.
    // Off-viewport thumbnails are evicted LRU back to the fallback icon and
    // re-requested automatically when scrolled back into view.
    static constexpr qint64 kDefaultArtworkMemoryBudgetBytes = 64LL * 1024 * 1024;
    void setArtworkMemoryBudgetBytes(qint64 bytes);
    qint64 artworkMemoryBudgetBytes() const { return m_artworkBudgetBytes; }
    qint64 residentArtworkBytes() const { return m_residentArtworkBytes; }
    int residentArtworkCount() const { return static_cast<int>(m_residentArtwork.size()); }
    // Square pixel size the grid requests covers at: its drawn art size in
    // device pixels, rounded up to the artwork size ladder.
    int artworkRequestSize() const { return m_artworkRequestSize; }
    void setSelectedAlbumTitle(const QString &albumTitle);
    void setRememberedOutlineVisible(bool visible);
    int loadingAngle() const { return m_loadingAngle; }
    QString viewSettingsJson() const;
    void applyViewSettingsJson(const QString &json);
    void resetViewSettings();
    int rowCount() const;
    int currentRow() const;
    void setCurrentRow(int row);
    bool selectAlbumTitleForDemo(const QString &albumTitle);
    void moveCurrentByGrid(int horizontal, int vertical);
    void activateCurrentAlbum();
    void addCurrentAlbumToQueue();
    void addCurrentAlbumToPlaylist();
    void playNextCurrentAlbum();
    void markCurrentAlbum();
    void markAllAlbums();
    void unmarkCurrentAlbum();
    void unmarkAllAlbums();
    QString currentAlbumTitle() const;
    QString currentAlbumKey() const;
    QStringList albumTitlesForAction() const;
    // True only when the current narrowing is a keyboard-made multi-album
    // selection — the one case meant to survive focusing the track list and
    // returning to the grid. A single album (narrowed via n / click) or a
    // mouse-made multi-selection counts as a finished interaction, so returning
    // to the grid restarts fresh and the narrowing is cleared instead.
    bool narrowingPersistsOnReturn() const;
    // When true, the context menu also offers "(don't save to playlist)" queue
    // adds (the queue is mirroring a playlist).
    void setQueueIsPlaylistSourced(bool sourced) { m_queueIsPlaylistSourced = sourced; }
    void refreshTheme();
    QVector<Search::MatchDocument> searchDocuments() const;

signals:
    void releaseRatingMenuRequested(class QMenu &menu, const QString &release, const QString &title);
    void albumSelectionToggled(const QString &albumTitle);
    void albumSelectionCleared();
    void albumSelectionNarrowRequested(const QStringList &albumTitles);
    // Lightweight "narrowing follows selection" — emitted as the cursor moves or
    // the marked set changes so the track table re-narrows live without the full
    // grid rebuild that albumSelectionNarrowRequested (n key) triggers.
    void albumNarrowFollowRequested(const QStringList &albumTitles);
    void albumAddToPlaylistRequested(const QStringList &albumTitles);
    void albumStartRadioRequested(const QString &albumTitle);
    void albumPlayNextRequested(const QString &albumTitle);
    void albumPlayReplaceRequested(const QStringList &albumTitles);
    void albumAddToQueueRequested(const QString &albumTitle);
    // "(don't save to playlist)" variants: add to the queue only, never mirroring
    // into the playlist that backs the queue.
    void albumPlayNextTemporaryRequested(const QString &albumTitle);
    void albumAddToQueueTemporaryRequested(const QString &albumTitle);
    void albumRatingChanged(const QString &albumArtistName, const QString &albumTitle, int rating0To100);
    void viewSettingsChanged();
    void artworkRequestSizeChanged(int pixelSize);

protected:
    void mouseMoveEvent(QMouseEvent *event) override;
    void mousePressEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void scrollContentsBy(int dx, int dy) override;
    bool event(QEvent *event) override;
    void changeEvent(QEvent *event) override;

private:
    QRect ratingRectForIndex(const QModelIndex &index) const;
    int gridColumnCount() const;
    void showContextMenu(const QPoint &pos);
    // Recomputes the effective cell/art sizes so a whole number of columns at the
    // configured base width fills the viewport, distributing the slack instead of
    // leaving it as right-edge whitespace (MusicBee-style).
    void recomputeEffectiveSizes();
    void applySettingsToView();
    // Re-requests every cover when the drawn size moves to another ladder step.
    void updateArtworkRequestSize();
    void applySettingsToItems();
    void applySort();
    void populateItemFromAlbum(class QStandardItem *item, const Album &album);
    void appendNextAlbumBatch();
    void loadNextAlbumArtwork();
    void onArtworkReady(const QString &token, const QImage &image, quint64 generation);
    void onArtworkMissing(const QString &token, quint64 generation);
    void clearItemLoading(int row);
    struct ResidentArtwork {
        std::list<int>::iterator lruIt;
        qint64 bytes = 0;
    };
    QPair<int, int> visibleArtworkRowRange(int extraViewportHeights = 0) const;
    bool isRowNearViewport(int row, int extraViewportHeights = 0) const;
    void touchResidentArtwork(int row);
    void touchVisibleArtwork();
    void evictArtworkToBudget(int protectedRow = -1);
    void removeResidentArtwork(int row);
    void scheduleVisibleArtworkLoad();
    QIcon fallbackIcon() const;
    void reselectMarkedAlbums();
    // Emits albumNarrowFollowRequested for the current action set (the marked
    // albums, or the lone current album when nothing is marked).
    void followNarrowToSelection();
    void setCurrentAlbumMarked(bool marked);
    void refreshRememberedOutline();
    void setCurrentRowInternal(int row, bool clearRememberedOutline);
    void applyMarkedAlbumSelection();
    void updateRubberBandSelection();
    void finishRubberBandSelection();
    void updateDragAutoscroll();
    void stopDragSelection();
    // Drag-select rubber band: the start corner is anchored in content space so
    // it tracks the items as autoscroll moves the view; setRubberBandGeometry
    // also repaints the swept region so the moving border leaves no trail.
    QRect currentDragRect() const;
    void setRubberBandGeometry(const QRect &rect);
    QString titleForRow(int row) const;

private:
    ArtworkCache *m_artworkCache = nullptr;
    QString m_selectedAlbumTitle;
    QSet<QString> m_markedAlbumTitles;
    bool m_marksFromMouse = false;
    bool m_queueIsPlaylistSourced = false;
    bool m_rememberedOutlineVisible = false;
    QVector<Album> m_sourceAlbums;  // unsorted source list from last setAlbums call
    QVector<Album> m_pendingAlbums;
    QTimer *m_populateTimer = nullptr;
    QTimer *m_artworkTimer = nullptr;
    QTimer *m_spinnerTimer = nullptr;
    QTimer *m_dragScrollTimer = nullptr;
    QRubberBand *m_rubberBand = nullptr;
    QSet<QString> m_dragBaseMarkedAlbumTitles;
    QPoint m_dragStartPos;
    QPoint m_dragCurrentPos;
    int m_dragStartScroll = 0;  // vertical scroll value when the drag began
    Qt::KeyboardModifiers m_dragModifiers = Qt::NoModifier;
    int m_shiftAnchorRow = -1;
    bool m_leftButtonPressed = false;
    bool m_dragSelecting = false;
    bool m_pressStartedOnRating = false;
    bool m_showLoading = false;
    int m_loadingCount = 0;
    int m_loadingAngle = 0;
    int m_displayItemCount = 0;  // expected final row count; drives wrap-before-stretch check
    qsizetype m_nextAlbumRow = 0;
    int m_nextArtworkRow = 0;
    int m_artworkGeneration = 0;
    std::list<int> m_artworkLru; // MRU at front, LRU at back
    QHash<int, ResidentArtwork> m_residentArtwork;
    QSet<int> m_requestedArtworkRows;
    qint64 m_residentArtworkBytes = 0;
    qint64 m_artworkBudgetBytes = kDefaultArtworkMemoryBudgetBytes;
    int m_cellWidth = 204;   // configured base (C-scroll target / persisted)
    int m_cellHeight = 292;
    int m_artSize = 176;
    int m_effectiveCellWidth = 204;  // base stretched to fill the viewport width
    int m_effectiveCellHeight = 292;
    int m_effectiveArtSize = 176;
    int m_artworkRequestSize = 192;
    int m_spacing = 6;
    int m_padding = 8;
    int m_starSize = 18;
    Qt::Alignment m_textAlignment = Qt::AlignHCenter;
    MusicSort::SortField m_sortField = MusicSort::SortField::Year;
    bool m_sortDescending = true; // newest first for Year
    bool m_sortReverseGroups = false;
    bool m_refreshingTheme = false;
    QPoint m_wheelAngleRemainder;
};
