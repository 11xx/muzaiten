#pragma once

#include "ui/TrackTableRowStyle.h"

#include <QMetaType>
#include <QString>
#include <QStyledItemDelegate>
#include <QVector>

#include <functional>

class QMenu;
class QPixmap;

void paintTableCoverThumbnail(QPainter *painter, const QRect &cellRect, const QPixmap &pixmap,
                              const QPalette &palette, ArtworkFitMode mode = ArtworkFitMode::Fit);
void appendArtworkFitModeMenu(QMenu &menu, ArtworkFitMode current,
                              std::function<void(ArtworkFitMode)> onSelected);

// Nested sub-row displayed beneath a primary track row inside the same unified
// table row surface (for future multi-row track expansions such as versions,
// credits, or grouped matches).
struct TrackSubRow {
    QString badge;
    QString primary;
    QString secondary;
};

Q_DECLARE_METATYPE(TrackSubRow)
Q_DECLARE_METATYPE(QVector<TrackSubRow>)

namespace TrackTableRoles {
inline constexpr int CoverArtRole = Qt::UserRole + 31;
inline constexpr int SubRowsRole = Qt::UserRole + 32;
inline constexpr int MutedTextRole = Qt::UserRole + 33;
inline constexpr int TitleEmphasisRole = Qt::UserRole + 34;
} // namespace TrackTableRoles

class DenseTableDelegate final : public QStyledItemDelegate {
    Q_OBJECT

public:
    explicit DenseTableDelegate(QObject *parent = nullptr);

    void setHoveredRow(int row);
    // Row backing the currently-playing track (the playlist tracklist when the
    // queue is sourced from that playlist). -1 disables the indicator.
    void setPlayingRow(int row);
    void setRowStyle(const TrackTableRowStyle &style);
    void setArtworkFitMode(ArtworkFitMode mode);
    ArtworkFitMode artworkFitMode() const { return m_artworkFitMode; }
    // Logical column index that hosts nested sub-rows when a model supplies
    // TrackTableRoles::SubRowsRole (-1 uses the first text column).
    void setSubRowColumn(int column);
    void paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const override;
    QSize sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const override;

private:
    TrackTableRowStyle m_rowStyle;
    ArtworkFitMode m_artworkFitMode = ArtworkFitMode::Fit;
    int m_hoveredRow = -1;
    int m_playingRow = -1;
    int m_subRowColumn = -1;
};
