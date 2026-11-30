#include "ui/DenseTableDelegate.h"

#include "ui/SelectionColors.h"

#include <QApplication>
#include <QIcon>
#include <QImage>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QStyleOptionViewItem>
#include <QWidget>

#include <algorithm>

namespace {

constexpr int kCellHorizontalPadding = 6;
constexpr int kCompactCellPadding = 3;
constexpr int kSubRowHeight = 20;

QPixmap resolveCoverPixmap(const QModelIndex &index, int side, qreal dpr)
{
    const QVariant coverVar = index.data(TrackTableRoles::CoverArtRole);
    const QVariant decoVar = coverVar.isValid() ? coverVar : index.data(Qt::DecorationRole);
    if (!decoVar.isValid()) return {};

    QPixmap pm;
    if (decoVar.canConvert<QPixmap>()) {
        pm = decoVar.value<QPixmap>();
    } else if (decoVar.canConvert<QImage>()) {
        const QImage img = decoVar.value<QImage>();
        if (!img.isNull()) pm = QPixmap::fromImage(img);
    } else if (decoVar.canConvert<QIcon>()) {
        const QIcon icon = decoVar.value<QIcon>();
        if (!icon.isNull()) {
            const int px = std::max(16, static_cast<int>(std::lround(side * dpr)));
            pm = icon.pixmap(QSize(px, px));
        }
    }
    return pm;
}

void paintCoverThumbnail(QPainter *painter, const QRect &cellRect, const QPixmap &pm, const QPalette &palette)
{
    const int h = cellRect.height();
    const int pad = h <= 22 ? 2 : (h <= 28 ? 3 : 4);
    const int side = std::max(12, std::min(cellRect.width() - pad * 2, h - pad * 2));
    const QRect target(cellRect.left() + (cellRect.width() - side) / 2,
                       cellRect.top() + (h - side) / 2,
                       side, side);
    const qreal radius = std::clamp(static_cast<qreal>(side) / 7.0, 2.0, 5.0);

    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, true);
    painter->setRenderHint(QPainter::SmoothPixmapTransform, true);
    QPainterPath clip;
    clip.addRoundedRect(QRectF(target), radius, radius);
    painter->setClipPath(clip);

    if (!pm.isNull()) {
        const QSize src = pm.size();
        const int crop = std::min(src.width(), src.height());
        const QRect srcRect((src.width() - crop) / 2, (src.height() - crop) / 2, crop, crop);
        painter->drawPixmap(target, pm, srcRect);
    } else {
        QColor bg = palette.color(QPalette::WindowText);
        bg.setAlphaF(0.08f);
        painter->fillRect(target, bg);
    }
    painter->restore();
}

} // namespace

DenseTableDelegate::DenseTableDelegate(QObject *parent)
    : QStyledItemDelegate(parent)
{
}

void DenseTableDelegate::setHoveredRow(int row)
{
    m_hoveredRow = row;
}

void DenseTableDelegate::setPlayingRow(int row)
{
    m_playingRow = row;
}

void DenseTableDelegate::setRowStyle(const TrackTableRowStyle &style)
{
    m_rowStyle = style;
}

void DenseTableDelegate::setSubRowColumn(int column)
{
    m_subRowColumn = column;
}

QSize DenseTableDelegate::sizeHint(const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QSize base = QStyledItemDelegate::sizeHint(option, index);
    const QVariant subVar = index.data(TrackTableRoles::SubRowsRole);
    if (subVar.isValid() && subVar.canConvert<QVector<TrackSubRow>>()) {
        const auto subRows = subVar.value<QVector<TrackSubRow>>();
        if (!subRows.isEmpty()) {
            base.setHeight(base.height() + static_cast<int>(subRows.size()) * kSubRowHeight + 4);
        }
    }
    return base;
}

void DenseTableDelegate::paint(QPainter *painter, const QStyleOptionViewItem &option, const QModelIndex &index) const
{
    QStyleOptionViewItem opt(option);
    initStyleOption(&opt, index);

    const bool selected = opt.state & QStyle::State_Selected;
    // Row-based hover only (m_hoveredRow tracks the cursor on move and scroll);
    // never the lone cell under the pointer.
    const bool hovered = (m_hoveredRow == index.row());
    const bool playing = (m_playingRow == index.row());

    const QColor baseFill = trackTableRowBaseFill(m_rowStyle, opt, index.row());
    if (baseFill.isValid()) {
        painter->fillRect(opt.rect, baseFill);
    }

    if (selected) {
        painter->fillRect(opt.rect, m_rowStyle.enabled
                                        ? (SelectionColors::isActiveMainPanel(opt.widget) ? m_rowStyle.selected : m_rowStyle.inactiveSelected)
                                        : SelectionColors::tableSelectedFill(opt));
    } else if (playing) {
        QColor tint = m_rowStyle.enabled ? m_rowStyle.playing : SelectionColors::tablePlayingFill(opt);
        painter->fillRect(opt.rect, tint);
        if (hovered) {
            painter->fillRect(opt.rect, m_rowStyle.enabled ? m_rowStyle.hover : SelectionColors::tableHoverFill(opt));
        }
    } else if (hovered) {
        QColor hover = m_rowStyle.enabled ? m_rowStyle.hover : SelectionColors::tableHoverFill(opt);
        painter->fillRect(opt.rect, hover);
    }

    if (selected) {
        if (m_rowStyle.enabled) {
            const QColor text = SelectionColors::isActiveMainPanel(opt.widget) ? m_rowStyle.selectedText : m_rowStyle.text;
            for (const QPalette::ColorGroup group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
                opt.palette.setColor(group, QPalette::HighlightedText, text);
                opt.palette.setColor(group, QPalette::Text, text);
            }
        } else {
            SelectionColors::applyTableSelectedPalette(&opt);
        }
    } else if (m_rowStyle.enabled) {
        for (const QPalette::ColorGroup group : {QPalette::Active, QPalette::Inactive, QPalette::Disabled}) {
            opt.palette.setColor(group, QPalette::Text, m_rowStyle.text);
        }
    }

    // Suppress per-cell Qt hover/selection/focus spreadsheet chrome.
    opt.state &= ~QStyle::State_MouseOver;
    opt.state &= ~QStyle::State_Selected;
    opt.state &= ~QStyle::State_HasFocus;
    opt.features &= ~QStyleOptionViewItem::Alternate;
    opt.backgroundBrush = Qt::NoBrush;
    opt.displayAlignment = opt.displayAlignment | Qt::AlignVCenter;

    // Optional nested multi-row sub-rows inside the same track row surface.
    QVector<TrackSubRow> subRows;
    if (const QVariant subVar = index.data(TrackTableRoles::SubRowsRole);
        subVar.isValid() && subVar.canConvert<QVector<TrackSubRow>>()) {
        subRows = subVar.value<QVector<TrackSubRow>>();
    }
    const int subTotalH = subRows.isEmpty() ? 0 : static_cast<int>(subRows.size()) * kSubRowHeight + 4;
    const QRect primaryRect = subTotalH > 0 && opt.rect.height() > subTotalH + 14
        ? QRect(opt.rect.left(), opt.rect.top(), opt.rect.width(), opt.rect.height() - subTotalH)
        : opt.rect;

    // Dedicated cover art cell rendering: scales smoothly down to minimum row height.
    const bool hasCoverOnly = (index.data(TrackTableRoles::CoverArtRole).isValid()
                               || index.data(Qt::DecorationRole).isValid())
        && opt.text.isEmpty();
    if (hasCoverOnly) {
        const qreal dpr = opt.widget ? opt.widget->devicePixelRatioF() : 1.0;
        const QPixmap pm = resolveCoverPixmap(index, primaryRect.height(), dpr);
        paintCoverThumbnail(painter, primaryRect, pm, opt.palette);
        return;
    }

    if (index.data(TrackTableRoles::TitleEmphasisRole).toBool() || (playing && index.column() == 2)) {
        opt.font.setWeight(QFont::DemiBold);
    }
    if (index.data(TrackTableRoles::MutedTextRole).toBool()) {
        QColor muted = opt.palette.color(QPalette::Text);
        muted.setAlphaF(0.68f);
        opt.palette.setColor(QPalette::Text, muted);
    }

    const int hPad = primaryRect.height() <= 22 ? kCompactCellPadding : kCellHorizontalPadding;
    opt.rect = primaryRect.adjusted(hPad, 0, -hPad, 0);
    QStyledItemDelegate::paint(painter, opt, index);

    // Paint nested sub-rows under the primary band in the designated column.
    if (!subRows.isEmpty() && (m_subRowColumn < 0 || index.column() == m_subRowColumn)) {
        painter->save();
        QColor rail = opt.palette.color(QPalette::Text);
        rail.setAlphaF(0.20f);
        const int railX = opt.rect.left() + 4;
        painter->setPen(QPen(rail, 1.5));
        painter->drawLine(railX, primaryRect.bottom() + 2, railX, option.rect.bottom() - 4);

        QFont subFont = opt.font;
        subFont.setWeight(QFont::Normal);
        subFont.setPointSizeF(std::max(8.0, subFont.pointSizeF() * 0.90));
        painter->setFont(subFont);
        const QFontMetrics fm(subFont);

        QColor subPrimary = opt.palette.color(QPalette::Text);
        subPrimary.setAlphaF(0.84f);
        QColor subSecondary = opt.palette.color(QPalette::Text);
        subSecondary.setAlphaF(0.58f);

        int y = primaryRect.bottom() + 2;
        for (const TrackSubRow &sub : subRows) {
            int x = railX + 10;
            const int right = opt.rect.right();
            if (!sub.badge.isEmpty()) {
                const int bw = fm.horizontalAdvance(sub.badge) + 10;
                const QRect badgeRect(x, y + 2, bw, kSubRowHeight - 4);
                QColor badgeBg = opt.palette.color(QPalette::Highlight);
                badgeBg.setAlphaF(0.14f);
                painter->setPen(Qt::NoPen);
                painter->setBrush(badgeBg);
                painter->drawRoundedRect(badgeRect, 3, 3);
                painter->setPen(subPrimary);
                painter->drawText(badgeRect, Qt::AlignCenter, sub.badge);
                x += bw + 6;
            }
            if (!sub.primary.isEmpty() && x < right) {
                const QString text = fm.elidedText(sub.primary, Qt::ElideRight, right - x);
                painter->setPen(subPrimary);
                painter->drawText(QRect(x, y, right - x, kSubRowHeight), Qt::AlignVCenter | Qt::AlignLeft, text);
                x += fm.horizontalAdvance(text) + 8;
            }
            if (!sub.secondary.isEmpty() && x < right) {
                const QString sec = fm.elidedText(sub.secondary, Qt::ElideRight, right - x);
                painter->setPen(subSecondary);
                painter->drawText(QRect(x, y, right - x, kSubRowHeight), Qt::AlignVCenter | Qt::AlignLeft, sec);
            }
            y += kSubRowHeight;
        }
        painter->restore();
    }
}
