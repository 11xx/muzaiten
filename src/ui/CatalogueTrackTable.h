#pragma once

#include "ui/DenseTableDelegate.h"
#include "ui/NavigableTableView.h"
#include "ui/StarRating.h"

#include <QPersistentModelIndex>
#include <QPixmap>
#include <QString>
#include <QVector>

class QEvent;
class QMenu;
class QMouseEvent;
class QWheelEvent;
class ResponsiveColumnLayout;
class SmoothScroller;
class StarRatingDelegate;

struct CatalogueTrackRow {
    int sourceIndex = -1;
    int displayPosition = 0;
    QString title;
    QString artist;
    QString album;
    QString date;
    QString duration;
    qint64 durationMs = 0;
    QString mediaKey;
    QString ownerKey;
    QString recordingSubject;
    int rating0To100 = StarRating::unset;
    bool hasUserRating = false;
    QPixmap cover;
    QVector<TrackSubRow> subRows;
    bool playable = true;
};

// Unified tracklist table for extension catalogue pages and detail views.
// Shares Muzaiten's NavigableTableView, ResponsiveColumnLayout,
// NeighborColumnResizer, header customization menu, Ctrl+wheel row density,
// local display click-sorting, StarRatingDelegate rating editing, and
// DenseTableDelegate whole-row painting with configurable artwork display modes.
class CatalogueTrackTable final : public NavigableTableView {
    Q_OBJECT

public:
    static constexpr int kMinRowHeight = 18;
    static constexpr int kMaxRowHeight = 64;
    static constexpr int kDefaultRowHeight = 38;

    explicit CatalogueTrackTable(QWidget *parent = nullptr);

    void setRows(const QVector<CatalogueTrackRow> &rows);
    void appendRows(const QVector<CatalogueTrackRow> &rows);
    void clearRows();
    void setRowCover(int row, const QPixmap &pixmap);
    void setRowCoverBySourceIndex(int sourceIndex, const QPixmap &pixmap);
    void setRowSubRows(int row, const QVector<TrackSubRow> &subRows);
    void updateTrackRating(const QString &mediaKey, const QString &recordingSubject,
                           int rating0To100, bool hasUserRating, const QString &ownerKey = {});
    void setPlayingMediaKey(const QString &mediaKey);
    void setShowPositionColumn(bool show);
    void setShowAlbumColumn(bool show);
    void setSmoothScrollingEnabled(bool enabled);
    void setArtworkFitMode(ArtworkFitMode mode, bool emitChanged = false);
    ArtworkFitMode artworkFitMode() const;
    int sortColumn() const;
    Qt::SortOrder sortOrder() const;

    int rowCount() const;
    int visibleRowForSourceIndex(int sourceIndex) const;
    QVector<int> selectedRows() const;
    const CatalogueTrackRow *rowAt(int row) const;
    int rowHeightValue() const;
    void setRowHeightValue(int height, bool emitChanged = false);

    QString viewSettingsJson() const;
    void applyViewSettingsJson(const QString &json);
    void resetViewSettings();
    void refreshTheme();

signals:
    void rowActivated(int row);
    void rowsContextMenuRequested(const QVector<int> &rows, const QPoint &globalPos);
    void selectionRowsChanged(int selectedCount);
    void trackRatingChanged(int sourceIndex, int rating0To100);
    void viewSettingsChanged();
    void nearBottomReached();

protected:
    void changeEvent(QEvent *event) override;
    void mouseMoveEvent(QMouseEvent *event) override;
    void leaveEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;

private:
    void showHeaderMenu(const QPoint &pos);
    void showCellMenu(const QPoint &pos);
    void setHoveredRow(int row);
    void updateHoverFromCursor();
    void updatePlayingRow();
    void checkNearBottom();
    void scheduleRelayout();

    ResponsiveColumnLayout *m_columnLayout = nullptr;
    SmoothScroller *m_smoothScroller = nullptr;
    DenseTableDelegate *m_delegate = nullptr;
    StarRatingDelegate *m_ratingDelegate = nullptr;
    QPersistentModelIndex m_hoverRatingIndex;
    int m_hoveredRow = -1;
    int m_lastSortColumn = 0;
    Qt::SortOrder m_lastSortOrder = Qt::AscendingOrder;
    QString m_playingMediaKey;
    bool m_showPosition = true;
    bool m_showAlbum = false;
    bool m_applyingSettings = false;
    bool m_relayoutScheduled = false;
};
