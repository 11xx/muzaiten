#pragma once

#include "ui/DenseTableDelegate.h"
#include "ui/NavigableTableView.h"

#include <QPixmap>
#include <QString>
#include <QVector>

class QEvent;
class QMenu;
class QMouseEvent;
class QWheelEvent;
class ResponsiveColumnLayout;

struct CatalogueTrackRow {
    int sourceIndex = -1;
    QString title;
    QString artist;
    QString album;
    QString duration;
    QString mediaKey;
    QPixmap cover;
    QVector<TrackSubRow> subRows;
    bool playable = true;
};

// Unified tracklist table for extension catalogue pages and detail views.
// Shares Muzaiten's NavigableTableView, ResponsiveColumnLayout,
// NeighborColumnResizer, header customization menu, Ctrl+wheel row density,
// and DenseTableDelegate whole-row painting (with scaling cover art and
// optional nested sub-rows).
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
    void setRowSubRows(int row, const QVector<TrackSubRow> &subRows);
    void setPlayingMediaKey(const QString &mediaKey);
    void setShowPositionColumn(bool show);
    void setShowAlbumColumn(bool show);

    int rowCount() const;
    QVector<int> selectedRows() const;
    const CatalogueTrackRow *rowAt(int row) const;
    int rowHeightValue() const;
    void setRowHeightValue(int height, bool emitChanged = false);

    QString viewSettingsJson() const;
    void applyViewSettingsJson(const QString &json);
    void resetViewSettings();

signals:
    void rowActivated(int row);
    void rowsContextMenuRequested(const QVector<int> &rows, const QPoint &globalPos);
    void selectionRowsChanged(int selectedCount);
    void viewSettingsChanged();
    void nearBottomReached();

protected:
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

    ResponsiveColumnLayout *m_columnLayout = nullptr;
    DenseTableDelegate *m_delegate = nullptr;
    int m_hoveredRow = -1;
    QString m_playingMediaKey;
    bool m_showPosition = true;
    bool m_showAlbum = false;
    bool m_applyingSettings = false;
};
